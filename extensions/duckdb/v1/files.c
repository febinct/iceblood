// Stable C API v1.5.6. An unsuccessful open is a recoverable result:
// readers probe alternate metadata files before choosing a format.
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif
#include "files.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define RETRY(result, operation) do { result = (operation); } while ((result) == -1 && errno == EINTR)

// Threads sharing a store can open and destroy distinct handles concurrently.
// Only link changes need serialization. No I/O runs under this lock.
static pthread_mutex_t links = PTHREAD_MUTEX_INITIALIZER;

void ib_duck_track(ib_duck_files *files, ib_duck_resource *item, void *object, int fd) {
    item->fd = fd;
    item->object = object;
    if (!files) return;
    pthread_mutex_lock(&links);
    item->next = files->first;
    item->prev = &files->first;
    if (item->next) item->next->prev = &item->next;
    files->first = item;
    pthread_mutex_unlock(&links);
}

void ib_duck_release(ib_duck_resource *item) {
    pthread_mutex_lock(&links);
    if (item->prev) {
        *item->prev = item->next;
        if (item->next) item->next->prev = item->prev;
    }
    pthread_mutex_unlock(&links);
    if (item->fd >= 0) close(item->fd);
    free(item->object);
}

void ib_duck_release_files(ib_duck_files *files) {
    // All callbacks for this owner have finished, including destructors.
    while (files->first) ib_duck_release(files->first);
}

typedef struct {
    struct _duckdb_file_system handle;
    ib_duck_files *files;
    ib_duck_resource resource;
    atomic_int error;
} file_system;

typedef struct {
    struct _duckdb_file_open_options handle;
    unsigned flags;
} open_options;

typedef struct {
    struct _duckdb_file_handle handle;
    ib_duck_resource resource;
    atomic_int error;
} local_file;

static duckdb_file_system client_context_get_file_system(duckdb_client_context ctx) {
    if (!ctx) return NULL;
    file_system *fs = calloc(1, sizeof(*fs));
    if (!fs) return NULL;
    fs->files = ib_duck_context_files(ctx);
    atomic_init(&fs->error, 0);
    ib_duck_track(fs->files, &fs->resource, fs, -1);
    return &fs->handle;
}

static void destroy_file_system(duckdb_file_system *fs) {
    if (!fs || !*fs) return;
    ib_duck_release(&((file_system *)*fs)->resource);
    *fs = NULL;
}

static duckdb_file_open_options create_file_open_options(void) {
    return calloc(1, sizeof(open_options));
}

static duckdb_state file_open_options_set_flag(duckdb_file_open_options h, duckdb_file_flag flag, bool value) {
    if (!h || flag < DUCKDB_FILE_FLAG_READ || flag > DUCKDB_FILE_FLAG_APPEND) return DuckDBError;
    open_options *opts = (open_options *)h;
    if (value) opts->flags |= 1u << flag;
    else opts->flags &= ~(1u << flag);
    return DuckDBSuccess;
}

static void destroy_file_open_options(duckdb_file_open_options *h) {
    if (!h) return;
    free(*h);
    *h = NULL;
}

enum { REMOTE = -1, PACKAGE = -2, NONREGULAR = -3, READ_ONLY = -4 };

static duckdb_error_data file_error(int reason) {
    switch (reason) {
    case 0: return ib_duck_empty_error();
    case REMOTE: return ib_duck_error_data(DUCKDB_ERROR_NOT_IMPLEMENTED, "remote filesystem paths are unsupported");
    case PACKAGE: return ib_duck_error_data(DUCKDB_ERROR_IO, "cannot open extension packages through the file service");
    case NONREGULAR: return ib_duck_error_data(DUCKDB_ERROR_IO, "expected a regular file");
    case READ_ONLY: return ib_duck_error_data(DUCKDB_ERROR_NOT_IMPLEMENTED, "expected read-only file options");
    default: return ib_duck_error_data(DUCKDB_ERROR_IO, strerror(reason));
    }
}

static duckdb_error_data file_system_error_data(duckdb_file_system fs) {
    return file_error(fs ? ((file_system *)fs)->error : 0);
}

static duckdb_error_data file_handle_error_data(duckdb_file_handle h) {
    return file_error(h ? ((local_file *)h)->error : 0);
}

static bool package(const char *path) {
    for (const char *p = path; (p = strchr(p, '.')); ++p)
        if (!strncasecmp(p, ".duckdb_extension", sizeof(".duckdb_extension") - 1)) return true;
    return false;
}

// Apply the same local path and descriptor checks as the v2 service.
// Validate the open descriptor too, since a link can change during open.
static int validate(int fd) {
    int rc;
    struct stat st;
    RETRY(rc, fstat(fd, &st));
    if (rc) return errno;
    if (!S_ISREG(st.st_mode)) return NONREGULAR;
    char target[PATH_MAX];
#ifdef __APPLE__
    RETRY(rc, fcntl(fd, F_GETPATH, target));
    if (rc) return errno;
#else
    char link[64];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    ssize_t n;
    RETRY(n, readlink(link, target, sizeof(target)));
    if (n < 0) return errno;
    if ((size_t)n == sizeof(target)) return ENAMETOOLONG;
    target[n] = 0;
#endif
    return package(target) ? PACKAGE : 0;
}

static int open_local(const char *path, int *fd) {
    char name[PATH_MAX];
    if (!path || !*path || !ib_duck_utf8(path, strlen(path))) return EINVAL;
    if (!strncmp(path, "file:/", 6)) {
        path += 5;
        if (path[1] == '/') {
            path += 2;
            if (!strncmp(path, "localhost/", 10)) path += 9;
            if (*path != '/') return REMOTE;
        }
    } else if (!strncmp(path + strcspn(path, ":/"), "://", 3)) return REMOTE;
    if (*path == '~' && (!path[1] || path[1] == '/')) {
        const char *home = getenv("HOME");
        if (!home || !*home) return EINVAL;
        int n = snprintf(name, sizeof(name), "%s%s", home, path + 1);
        if (n < 0 || (size_t)n >= sizeof(name)) return ENAMETOOLONG;
        path = name;
    }
    if (package(path)) return PACKAGE;
    RETRY(*fd, open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY));
    if (*fd < 0) return errno;
    int reason = validate(*fd);
    if (reason) close(*fd);
    return reason;
}

static duckdb_state file_system_open(duckdb_file_system h, const char *path, duckdb_file_open_options opts,
                                     duckdb_file_handle *out) {
    if (out) *out = NULL;
    if (!h) return DuckDBError;
    file_system *fs = (file_system *)h;
    int fd;
    int reason;
    if (!out || !opts) reason = EINVAL;
    else if (((open_options *)opts)->flags != (1u << DUCKDB_FILE_FLAG_READ)) reason = READ_ONLY;
    else reason = open_local(path, &fd);
    if (reason) {
        fs->error = reason;
        return DuckDBError;
    }
    local_file *file = calloc(1, sizeof(*file));
    if (!file) {
        close(fd);
        fs->error = ENOMEM;
        return DuckDBError;
    }
    atomic_init(&file->error, 0);
    ib_duck_track(fs->files, &file->resource, file, fd);
    *out = &file->handle;
    return DuckDBSuccess;
}

static void destroy_file_handle(duckdb_file_handle *h) {
    if (!h || !*h) return;
    ib_duck_release(&((local_file *)*h)->resource);
    *h = NULL;
}

static duckdb_state file_handle_close(duckdb_file_handle h) {
    if (!h) return DuckDBError;
    local_file *file = (local_file *)h;
    int fd = file->resource.fd;
    file->resource.fd = -1;
    if (fd < 0 || !close(fd)) return DuckDBSuccess;
    file->error = errno;
    return DuckDBError;
}

static int64_t file_handle_read(duckdb_file_handle h, void *buffer, int64_t size) {
    if (!h || !buffer || size < 0) return -1;
    local_file *file = (local_file *)h;
    ssize_t n;
    RETRY(n, read(file->resource.fd, buffer, (size_t)size));
    if (n < 0) file->error = errno;
    return n;
}

static int64_t file_handle_size(duckdb_file_handle h) {
    if (!h) return -1;
    local_file *file = (local_file *)h;
    struct stat st;
    int rc;
    RETRY(rc, fstat(file->resource.fd, &st));
    if (!rc) return st.st_size;
    file->error = errno;
    return -1;
}

static int64_t position(duckdb_file_handle h, int64_t offset, int origin) {
    if (!h || offset < 0) return -1;
    local_file *file = (local_file *)h;
    off_t pos;
    RETRY(pos, lseek(file->resource.fd, offset, origin));
    if (pos < 0) file->error = errno;
    return pos;
}

static int64_t file_handle_tell(duckdb_file_handle h) {
    return position(h, 0, SEEK_CUR);
}

static duckdb_state file_handle_seek(duckdb_file_handle h, int64_t offset) {
    return position(h, offset, SEEK_SET) < 0 ? DuckDBError : DuckDBSuccess;
}

void ib_duck_files_api(duckdb_ext_api_v1 *api) {
#define INSTALL(name) api->duckdb_##name = name
    INSTALL(client_context_get_file_system);
    INSTALL(destroy_file_system);
    INSTALL(create_file_open_options);
    INSTALL(file_open_options_set_flag);
    INSTALL(destroy_file_open_options);
    INSTALL(file_system_open);
    INSTALL(file_system_error_data);
    INSTALL(file_handle_error_data);
    INSTALL(destroy_file_handle);
    INSTALL(file_handle_close);
    INSTALL(file_handle_read);
    INSTALL(file_handle_size);
    INSTALL(file_handle_tell);
    INSTALL(file_handle_seek);
#undef INSTALL
}
