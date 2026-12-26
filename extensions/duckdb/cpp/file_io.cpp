#include "file_io.hpp"
#include <cerrno>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

namespace ibcpp::file_io {
namespace {
enum : uint64_t {
    READ = 1, WRITE = 2, DIRECT = 4, CREATE = 8, OVERWRITE = 16, APPEND = 32, PRIVATE = 64,
    NULL_IF_MISSING = 128, PARALLEL = 256, EXCLUSIVE = 512, NULL_IF_EXISTS = 1024,
    MULTI_CLIENT = 2048, DISABLE_LOGGING = 4096, INSTALL = 8192
};

[[noreturn]] void failure(const char *op, const std::string &path, int error = errno) {
    throw std::system_error(error, std::generic_category(), std::string(op) + " \"" + path + "\"");
}

template<class F> auto retry(F call) {
    decltype(call()) result;
    do {
        result = call();
    } while (result == -1 && errno == EINTR);
    return result;
}

struct PosixHandle final : FileHandle {
    using FileHandle::FileHandle;
    int fd = -1;
    bool microseconds = true;
    ~PosixHandle() override {
        if (fd >= 0) ::close(fd);
    }
    void Close() override {
        // On Linux close releases the descriptor even if it reports EINTR.
        if (fd >= 0 && ::close(std::exchange(fd, -1)) == -1) failure("Cannot close file", path);
    }
    uint64_t GetProgress() override {
        throw std::runtime_error("GetProgress is not implemented for local files");
    }
    std::string GetFileCompressionType() override { return flags.compression; }
    bool CanSeek() override { return fd >= 0; }
};

int descriptor(FileHandle &file) {
    auto &handle = dynamic_cast<PosixHandle &>(file);
    if (handle.fd < 0) failure("File is closed", file.path, EBADF);
    return handle.fd;
}

int32_t file_type(mode_t mode) {
    switch (mode & S_IFMT) {
    case S_IFREG: return 0;
    case S_IFDIR: return 1;
    case S_IFIFO: return 2;
    case S_IFSOCK: return 3;
    case S_IFLNK: return 4;
    case S_IFBLK: return 5;
    case S_IFCHR: return 6;
    default: return 7;
    }
}

FileMetadata metadata(const struct stat &info, bool microseconds) {
    // 2.0.0 reports whole seconds in both the timestamp and the version tag.
    auto time = __int128(info.st_mtim.tv_sec) * 1000000;
    if (microseconds) time += info.st_mtim.tv_nsec / 1000;
    if (time < INT64_MIN || time > INT64_MAX) throw std::overflow_error("File timestamp out of range");
    uint64_t tag[] = {info.st_dev, info.st_ino, uint64_t(info.st_size), uint64_t(time)};
    return {info.st_size, int64_t(time), file_type(info.st_mode), info.st_dev, info.st_ino,
            std::string(reinterpret_cast<const char *>(tag), sizeof(tag)), {}, {}};
}

struct stat inspect(FileHandle &file) {
    struct stat info;
    if (retry([&] { return ::fstat(descriptor(file), &info); }) == -1) failure("Cannot stat file", file.path);
    return info;
}

void check_package(std::string name) {
    for (char &c : name) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    if (name.find(".duckdb_extension") != std::string::npos)
        throw std::runtime_error("Extension packages are unavailable through the file service");
}

int open_mode(const FileFlags &flags) {
    auto f = flags.flags;
    bool creating = f & (CREATE | OVERWRITE);
    bool exclusive = f & (PRIVATE | EXCLUSIVE);
    if (f & INSTALL) throw std::runtime_error("Extension installation is disabled");
    if (f & ~(READ | WRITE | DIRECT | CREATE | OVERWRITE | APPEND | PRIVATE | NULL_IF_MISSING |
              PARALLEL | EXCLUSIVE | NULL_IF_EXISTS | MULTI_CLIENT | DISABLE_LOGGING))
        throw std::runtime_error("Unknown file open flags");
    if (!(f & (READ | WRITE)) || (!(f & WRITE) && (creating || (f & APPEND))) ||
        ((f & CREATE) && (f & OVERWRITE)) || (exclusive && !creating) ||
        ((f & NULL_IF_MISSING) && creating) || ((f & NULL_IF_EXISTS) && !(f & EXCLUSIVE)) ||
        flags.lock > 2 ||
        (flags.lock == 1 && !(f & READ)) || (flags.lock == 2 && !(f & WRITE)))
        throw std::runtime_error("Invalid file open flags");
    // A FIFO must not block open before we can verify the descriptor type.
    int mode = O_CLOEXEC | O_NONBLOCK | O_NOCTTY;
    mode |= !(f & WRITE) ? O_RDONLY : (f & READ) ? O_RDWR : O_WRONLY;
    if (f & DIRECT) mode |= O_DIRECT;
    // A dangling final symlink could create a package before the target
    // can be checked on the open descriptor.
    if (creating) mode |= O_CREAT | O_NOFOLLOW;
    if (exclusive) mode |= O_EXCL;
    if (f & APPEND) mode |= O_APPEND;
    return mode;
}

void check_range(uint64_t offset, uint64_t length) {
    if (offset > INT64_MAX || length > INT64_MAX - offset)
        throw std::out_of_range("File offset or length out of range");
}

int64_t transfer(FileHandle &file, void *buffer, int64_t count, bool writing, std::optional<uint64_t> at) {
    int fd = descriptor(file);
    if (count < 0 || (count && !buffer)) throw std::invalid_argument("Invalid file buffer or length");
    if (!(file.flags.flags & (writing ? WRITE : READ)))
        failure(writing ? "Cannot write file" : "Cannot read file", file.path, EBADF);
    if (at) {
        check_range(*at, count);
        // Linux pwrite with O_APPEND ignores its offset.
        if (writing && (file.flags.flags & APPEND))
            throw std::runtime_error("Cannot write at an offset in append mode");
    }
    int64_t done = 0;
    while (done < count) {
        auto bytes = static_cast<char *>(buffer) + done;
        auto size = size_t(count - done);
        auto n = retry([&] {
            if (at) return writing ? ::pwrite(fd, bytes, size, *at + done) : ::pread(fd, bytes, size, *at + done);
            return writing ? ::write(fd, bytes, size) : ::read(fd, bytes, size);
        });
        if (n < 0) failure(writing ? "Cannot write file" : "Cannot read file", file.path);
        if (n == 0) {
            if (writing) failure("Short write to file", file.path, EIO);
            if (at) throw std::runtime_error("Unexpected end of file reading \"" + file.path + "\" at offset " +
                                             std::to_string(*at + done));
            break;
        }
        done += n;
        if (!writing && !at) break;
    }
    return done;
}
}

std::unique_ptr<FileHandle> open(void *fs, const std::string &path, FileFlags flags, bool microseconds) {
    if (path.find('\0') != std::string::npos) throw std::invalid_argument("NUL in file path");
    check_package(path);
    if (flags.compression != "uncompressed")
        throw std::runtime_error("Unsupported local file compression: " + flags.compression);
    int mode = open_mode(flags);
    auto f = flags.flags;
    auto file = std::make_unique<PosixHandle>(fs, path, std::move(flags));
    file->microseconds = microseconds;
    file->fd = retry([&] { return ::open(path.c_str(), mode, (f & PRIVATE) ? 0600 : 0666); });
    if (file->fd == -1) {
        if ((errno == ENOENT && (f & NULL_IF_MISSING)) || (errno == EEXIST && (f & NULL_IF_EXISTS)))
            return nullptr;
        failure("Cannot open file", path);
    }
    auto info = inspect(*file);
    if (!S_ISREG(info.st_mode)) failure("Expected regular file", path, S_ISDIR(info.st_mode) ? EISDIR : ENOTSUP);

    // Check the actual target of a symlink using the open descriptor. Delay
    // truncation until the type, target and requested lock have all passed.
    auto link = "/proc/self/fd/" + std::to_string(file->fd);
    char target[PATH_MAX + 1];
    auto n = retry([&] { return ::readlink(link.c_str(), target, sizeof(target)); });
    if (n == -1) failure("Cannot resolve open file", path);
    if (size_t(n) == sizeof(target)) failure("Target path too long", path, ENAMETOOLONG);
    check_package(std::string(target, n));
    if (file->flags.lock) {
        struct flock lock{};
        lock.l_type = file->flags.lock == 1 ? F_RDLCK : F_WRLCK;
        lock.l_whence = SEEK_SET;
        if (retry([&] { return ::fcntl(file->fd, F_OFD_SETLK, &lock); }) == -1)
            failure("Cannot lock file", path);
    }
    if (f & OVERWRITE) truncate(*file, 0);
    return file;
}

int64_t read(FileHandle &file, void *buffer, int64_t count) {
    return transfer(file, buffer, count, false, {});
}
int64_t write(FileHandle &file, void *buffer, int64_t count) {
    return transfer(file, buffer, count, true, {});
}
void read(FileHandle &file, void *buffer, int64_t count, uint64_t offset) {
    transfer(file, buffer, count, false, offset);
}
void write(FileHandle &file, void *buffer, int64_t count, uint64_t offset) {
    transfer(file, buffer, count, true, offset);
}

bool trim(FileHandle &file, uint64_t offset, uint64_t length) {
    int fd = descriptor(file);
    check_range(offset, length);
    if (!(file.flags.flags & WRITE)) failure("Cannot trim file", file.path, EBADF);
    if (!length) return true;
    if (retry([&] { return ::fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, offset, length); }) == 0)
        return true;
    if (errno == EOPNOTSUPP || errno == ENOSYS) return false;
    failure("Cannot trim file", file.path);
}

FileMetadata stats(FileHandle &file) {
    return metadata(inspect(file), dynamic_cast<PosixHandle &>(file).microseconds);
}

std::optional<FileMetadata> stats_if_exists(const std::string &path, bool microseconds) {
    if (path.find('\0') != std::string::npos) throw std::invalid_argument("NUL in file path");
    struct stat info;
    if (retry([&] { return ::stat(path.c_str(), &info); }) == 0) return metadata(info, microseconds);
    if (errno == ENOENT || errno == ENOTDIR) return {};
    failure("Cannot stat file", path);
}

void truncate(FileHandle &file, int64_t size) {
    int fd = descriptor(file);
    if (!(file.flags.flags & WRITE)) failure("Cannot truncate file", file.path, EBADF);
    if (size < 0 || size > inspect(file).st_size) throw std::out_of_range("Invalid truncate size");
    if (retry([&] { return ::ftruncate(fd, size); }) == -1) failure("Cannot truncate file", file.path);
}

void sync(FileHandle &file) {
    int fd = descriptor(file);
    if (retry([&] { return ::fsync(fd); }) == -1) failure("Cannot sync file", file.path);
}

void abort_write(FileHandle &file) {
    // Only an explicit exclusive create grants ownership of the pathname.
    // Keep the original inode alive while checking for a replacement.
    int fd = dynamic_cast<PosixHandle &>(file).fd;
    int error = 0;
    if (fd >= 0 && (file.flags.flags & EXCLUSIVE)) {
        struct stat opened, current;
        if (retry([&] { return ::fstat(fd, &opened); }) == -1) {
            error = errno;
        } else if (retry([&] { return ::lstat(file.path.c_str(), &current); }) == -1) {
            if (errno != ENOENT) error = errno;
        } else if (opened.st_dev == current.st_dev && opened.st_ino == current.st_ino) {
            if (::unlink(file.path.c_str()) == -1 && errno != ENOENT) error = errno;
        }
    }
    file.Close();
    if (error) failure("Cannot abort file write", file.path, error);
}

void seek(FileHandle &file, uint64_t offset) {
    int fd = descriptor(file);
    check_range(offset, 0);
    if (retry([&] { return ::lseek(fd, offset, SEEK_SET); }) == -1) failure("Cannot seek file", file.path);
}

uint64_t position(FileHandle &file) {
    int fd = descriptor(file);
    auto offset = retry([&] { return ::lseek(fd, 0, SEEK_CUR); });
    if (offset == -1) failure("Cannot get position of file", file.path);
    return offset;
}

uint8_t write_mode(FileHandle &file) {
    return file.flags.flags & APPEND ? 0 : 2; // sequential, positional
}

bool on_disk(FileHandle &file) {
    return file.CanSeek(); // Only regular files are admitted.
}
}
