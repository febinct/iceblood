// Local regular files for the unstable C API. Positional I/O never moves
// the descriptor cursor, even when several workers share a file handle.
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif
#include "files.h"

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

typedef duckdb_v2_file_system_handle system_handle;
typedef duckdb_v2_file_open_options_handle options_handle;
typedef duckdb_v2_file_handle file_handle;
typedef duckdb_v2_error_info_handle *error_slot;
typedef DUCKDB_V2_ERROR status;

#define OK DUCKDB_V2_ERROR_NONE
#define FLAG(name) (1u << DUCKDB_V2_FILE_FLAG_##name)
#define RETRY(result, operation) do { result = (operation); } while ((result) == -1 && errno == EINTR)

typedef struct {
    struct _duckdb_v2_file_open_options handle;
    unsigned flags;
} options;

typedef struct {
    struct _duckdb_v2_file handle;
    int fd;
    unsigned flags;
} local_file;

static status invalid(error_slot err, const char *message) {
    return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, message);
}

static status failure(error_slot err, const char *operation, int reason) {
    char message[256];
    snprintf(message, sizeof(message), "%s: %s", operation, strerror(reason));
    return ib_duck_fail(err, reason == ENOENT ? DUCKDB_V2_ERROR_IO_FILE_NOT_FOUND : DUCKDB_V2_ERROR_IO_GENERAL,
                        message);
}

static status context_get_file_system(duckdb_v2_context_handle ctx, system_handle *out, error_slot err) {
    if (!ctx || !out || !(*out = ib_duck_file_system(ctx))) return ib_duck_error(err, "invalid file system context");
    return OK;
}

static status file_open_options_create(system_handle fs, options_handle *out, error_slot err) {
    if (!fs || !out) return ib_duck_error(err, "invalid file options arguments");
    *out = NULL;
    options *opts = calloc(1, sizeof(*opts));
    if (!opts) return ib_duck_fail(err, DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY, "cannot allocate file options");
    opts->handle.internal_ptr = opts;
    *out = &opts->handle;
    return OK;
}

static status file_open_options_set_flag(options_handle h, DUCKDB_V2_FILE_FLAG flag, error_slot err) {
    if (!h || flag < DUCKDB_V2_FILE_FLAG_READ || flag > DUCKDB_V2_FILE_FLAG_EXTERNAL_FILE_CACHE)
        return invalid(err, "invalid file flag");
    options *opts = h->internal_ptr;
    opts->flags |= 1u << flag;
    return OK;
}

static status file_open_options_set_value(options_handle h, const duckdb_v2_str *name,
                                          duckdb_v2_value_handle value, error_slot err) {
    if (!h || !value || !name || !name->len || !name->ptr) return invalid(err, "invalid file option");
    // Local files take metadata from the descriptor. No provider-specific
    // listing hints are consumed, so neither borrowed argument needs retaining.
    return OK;
}

static status file_open_options_destroy(options_handle *h) {
    if (h && *h) {
        free((*h)->internal_ptr);
        *h = NULL;
    }
    return OK;
}

static bool remote(const char *path) {
    const char *end = path + strcspn(path, ":/");
    return !strncmp(end, "://", 3) && strncmp(path, "file://", 7);
}

static status expand(system_handle fs, const duckdb_v2_str *path, char *out, bool local, error_slot err) {
    if (!fs || !path || !path->len || !path->ptr || path->len >= PATH_MAX || memchr(path->ptr, 0, path->len))
        return invalid(err, "invalid file path");
    const char *base = "";
    size_t skip = 0;
    if (path->ptr[0] == '~') {
        base = getenv("HOME");
        if (!base || !*base) return invalid(err, "cannot expand '~' without HOME");
        skip = 1;
    }
    size_t prefix = strlen(base), tail = path->len - skip;
    if (prefix >= PATH_MAX - tail) return invalid(err, "file path too long");
    memcpy(out, base, prefix);
    memcpy(out + prefix, path->ptr + skip, tail);
    out[prefix + tail] = 0;
    if (!strncmp(out, "file:/", 6)) {
        const char *start = out + 5;
        if (start[1] == '/') {
            start += 2;
            if (!strncmp(start, "localhost/", 10)) start += 9;
            if (*start != '/') return invalid(err, "expected a local file URI");
        }
        memmove(out, start, strlen(start) + 1);
    }
    if (local && remote(out)) return ib_duck_unsupported(err, "remote filesystem paths are unsupported");
    return OK;
}

static status file_system_path_is_remote(system_handle fs, const duckdb_v2_str *path, bool *out, error_slot err) {
    if (!out) return ib_duck_error(err, "missing path result");
    char name[PATH_MAX];
    status code = expand(fs, path, name, false, err);
    if (!code) *out = remote(name);
    return code;
}

static status file_system_path_exists(system_handle fs, const duckdb_v2_str *path, bool *out, error_slot err) {
    if (!out) return ib_duck_error(err, "missing path result");
    char name[PATH_MAX];
    status code = expand(fs, path, name, true, err);
    if (code) return code;
    struct stat info;
    int rc;
    RETRY(rc, stat(name, &info));
    if (rc && errno != ENOENT && errno != ENOTDIR) return failure(err, "cannot stat file", errno);
    *out = !rc && S_ISREG(info.st_mode);
    return OK;
}

static status emit(duckdb_v2_text_sink_fn callback, const char *name, void *user, error_slot err) {
    ib_duck_error_slot slot = {0};
    duckdb_v2_error_info_handle inner = ib_duck_begin(&slot);
    callback(&(duckdb_v2_str){name, strlen(name)}, user, &inner);
    return ib_duck_propagate(err, &inner);
}

static status file_system_path_expand(system_handle fs, const duckdb_v2_str *path, duckdb_v2_text_sink_fn sink,
                                      void *user, error_slot err) {
    if (!sink) return ib_duck_error(err, "missing path callback");
    char name[PATH_MAX];
    status code = expand(fs, path, name, false, err);
    return code ? code : emit(sink, name, user, err);
}

static status file_system_path_glob(system_handle fs, const duckdb_v2_str *path,
                                    duckdb_v2_file_system_path_glob_callback_fn callback, void *user, error_slot err) {
    if (!callback) return ib_duck_error(err, "missing glob callback");
    char name[PATH_MAX];
    status code = expand(fs, path, name, true, err);
    if (code) return code;
    if (strstr(name, "**")) return ib_duck_unsupported(err, "recursive file globs are unsupported");
    glob_t matches = {0};
    int rc = glob(name, GLOB_NOSORT, NULL, &matches);
    if (rc && rc != GLOB_NOMATCH) code = ib_duck_fail(err, DUCKDB_V2_ERROR_IO_GENERAL, "file glob failed");
    for (size_t i = 0; !code && i < matches.gl_pathc; ++i) {
        const char *match = matches.gl_pathv[i];
        struct stat info;
        int result;
        RETRY(result, stat(match, &info));
        if (!result && S_ISREG(info.st_mode)) code = emit(callback, match, user, err);
    }
    globfree(&matches);
    return code;
}

static bool package(const char *path) {
    for (const char *p = path; (p = strchr(p, '.')); ++p)
        if (!strncasecmp(p, ".duckdb_extension", sizeof(".duckdb_extension") - 1)) return true;
    return false;
}

// Check the open target before truncating it. A symlink may point to an
// extension package even if its own name looks like an ordinary data file.
static status validate(int fd, error_slot err) {
    struct stat info;
    int rc;
    RETRY(rc, fstat(fd, &info));
    if (rc) return failure(err, "cannot stat file", errno);
    if (!S_ISREG(info.st_mode)) return invalid(err, "expected a regular file");
    char target[PATH_MAX];
#ifdef __APPLE__
    RETRY(rc, fcntl(fd, F_GETPATH, target));
    if (rc) return failure(err, "cannot resolve file", errno);
#else
    char link[64];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    ssize_t n;
    RETRY(n, readlink(link, target, sizeof(target)));
    if (n < 0) return failure(err, "cannot resolve file", errno);
    if ((size_t)n == sizeof(target)) return invalid(err, "file target too long");
    target[n] = 0;
#endif
    if (package(target)) return invalid(err, "cannot open extension packages through the file service");
    return OK;
}

static status file_system_open(system_handle fs, const duckdb_v2_str *path, options_handle h, file_handle *out,
                               error_slot err) {
    if (!out) return ib_duck_error(err, "missing file handle result");
    *out = NULL;
    if (!h) return ib_duck_error(err, "missing file open options");
    unsigned flags = ((options *)h->internal_ptr)->flags;
    bool reading = flags & FLAG(READ), writing = flags & FLAG(WRITE);
    bool create = flags & FLAG(CREATE), truncate = flags & FLAG(CREATE_NEW);
    bool exclusive = flags & FLAG(EXCLUSIVE_CREATE), append = flags & FLAG(APPEND);
    if ((!reading && !writing) || (!writing && (create || truncate || append)) || (truncate && create) ||
        (exclusive && !create) || (writing && (flags & FLAG(EXTERNAL_FILE_CACHE))))
        return invalid(err, "invalid file open flags");
    char name[PATH_MAX];
    status code = expand(fs, path, name, true, err);
    if (code) return code;
    if (package(name)) return invalid(err, "cannot open extension packages through the file service");
    local_file *file = malloc(sizeof(*file));
    if (!file) return ib_duck_fail(err, DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY, "cannot allocate file handle");
    // O_NONBLOCK lets us reject a FIFO without waiting for another opener.
    int mode = O_CLOEXEC | O_NONBLOCK | O_NOCTTY | (reading ? (writing ? O_RDWR : O_RDONLY) : O_WRONLY);
    if (create || truncate) mode |= O_CREAT;
    if (exclusive) mode |= O_EXCL;
    if (append) mode |= O_APPEND;
    RETRY(file->fd, open(name, mode, 0666));
    if (file->fd < 0) code = failure(err, "cannot open file", errno);
    else code = validate(file->fd, err);
    if (!code && truncate) {
        int rc;
        RETRY(rc, ftruncate(file->fd, 0));
        if (rc) code = failure(err, "cannot truncate file", errno);
    }
    if (code) {
        if (file->fd >= 0) close(file->fd);
        free(file);
        return code;
    }
    file->handle.internal_ptr = file;
    file->flags = flags;
    *out = &file->handle;
    return OK;
}

static status transfer(file_handle h, void *buffer, idx_t len, idx_t *count, idx_t offset, bool writing, error_slot err) {
    if (!h || !buffer) return ib_duck_error(err, "missing file or buffer");
    local_file *file = h->internal_ptr;
    if (file->fd < 0) return invalid(err, "file is closed");
    if (writing && !(file->flags & FLAG(WRITE))) return invalid(err, "file is not writable");
    if (!writing && !(file->flags & FLAG(READ))) return invalid(err, "file is not readable");
    if (offset > INT64_MAX || len > INT64_MAX - offset) return invalid(err, "invalid file I/O range");
    // Linux ignores pwrite's offset on an O_APPEND descriptor.
    if (writing && !count && (file->flags & FLAG(APPEND))) return invalid(err, "positional write in append mode");
    idx_t done = 0;
    while (done < len) {
        char *bytes = (char *)buffer + done;
        size_t size = len - done;
        ssize_t n;
        if (count) {
            RETRY(n, writing ? write(file->fd, bytes, size) : read(file->fd, bytes, size));
        } else {
            RETRY(n, writing ? pwrite(file->fd, bytes, size, offset + done)
                             : pread(file->fd, bytes, size, offset + done));
        }
        if (n < 0) return failure(err, writing ? "cannot write file" : "cannot read file", errno);
        if (!n) {
            if (writing) return failure(err, "short write", EIO);
            if (!count) return ib_duck_fail(err, DUCKDB_V2_ERROR_IO_EOF, "unexpected end of file");
            break;
        }
        done += n;
        if (count && !writing) break;
    }
    if (count) *count = done;
    return OK;
}

static status file_read(file_handle h, void *buffer, idx_t len, idx_t *count, error_slot err) {
    if (!count) return ib_duck_error(err, "missing file read count");
    return transfer(h, buffer, len, count, 0, false, err);
}

static status file_write(file_handle h, const void *buffer, idx_t len, idx_t *count, error_slot err) {
    if (!count) return ib_duck_error(err, "missing file write count");
    return transfer(h, (void *)buffer, len, count, 0, true, err);
}

static status file_read_at(file_handle h, void *buffer, idx_t len, idx_t offset, error_slot err) {
    return transfer(h, buffer, len, NULL, offset, false, err);
}

static status file_write_at(file_handle h, const void *buffer, idx_t len, idx_t offset, error_slot err) {
    return transfer(h, (void *)buffer, len, NULL, offset, true, err);
}

static status file_seek(file_handle h, idx_t position, error_slot err) {
    if (!h || position > INT64_MAX) return invalid(err, "invalid file seek");
    local_file *file = h->internal_ptr;
    off_t pos;
    RETRY(pos, lseek(file->fd, position, SEEK_SET));
    return pos < 0 ? failure(err, "cannot seek file", errno) : OK;
}

static status file_tell(file_handle h, idx_t *out, error_slot err) {
    if (!h || !out) return ib_duck_error(err, "invalid file tell arguments");
    local_file *file = h->internal_ptr;
    off_t pos;
    RETRY(pos, lseek(file->fd, 0, SEEK_CUR));
    if (pos < 0) return failure(err, "cannot get file position", errno);
    *out = pos;
    return OK;
}

static status file_size(file_handle h, idx_t *out, error_slot err) {
    if (!h || !out) return ib_duck_error(err, "invalid file size arguments");
    local_file *file = h->internal_ptr;
    struct stat info;
    int rc;
    RETRY(rc, fstat(file->fd, &info));
    if (rc) return failure(err, "cannot get file size", errno);
    *out = info.st_size;
    return OK;
}

static status file_sync(file_handle h, error_slot err) {
    if (!h) return ib_duck_error(err, "missing file handle");
    local_file *file = h->internal_ptr;
    int rc;
    RETRY(rc, fsync(file->fd));
    return rc ? failure(err, "cannot sync file", errno) : OK;
}

static status file_close(file_handle h, error_slot err) {
    if (!h) return ib_duck_error(err, "missing file handle");
    local_file *file = h->internal_ptr;
    int fd = file->fd;
    file->fd = -1;
    if (fd >= 0 && close(fd)) return failure(err, "cannot close file", errno);
    return OK;
}

static status file_destroy(file_handle *h) {
    if (!h || !*h) return OK;
    status code = file_close(*h, NULL);
    free((*h)->internal_ptr);
    *h = NULL;
    return code;
}

void ib_duck_files_api(duckdb_ext_api_v2 *api) {
#define INSTALL(name) api->duckdb_v2_##name = name
    INSTALL(context_get_file_system);
    INSTALL(file_open_options_create);
    INSTALL(file_open_options_set_flag);
    INSTALL(file_open_options_set_value);
    INSTALL(file_open_options_destroy);
    INSTALL(file_system_open);
    INSTALL(file_system_path_expand);
    INSTALL(file_system_path_exists);
    INSTALL(file_system_path_is_remote);
    INSTALL(file_system_path_glob);
    INSTALL(file_read);
    INSTALL(file_read_at);
    INSTALL(file_write);
    INSTALL(file_write_at);
    INSTALL(file_size);
    INSTALL(file_seek);
    INSTALL(file_tell);
    INSTALL(file_sync);
    INSTALL(file_close);
    INSTALL(file_destroy);
#undef INSTALL
}
