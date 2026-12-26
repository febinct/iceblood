#pragma once
#include "types.hpp"
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

namespace ibcpp {
// Linux arm64, libstdc++ C++11 ABI. FileCompressionType wraps a string and
// optional_idx wraps optional<idx_t> in both supported 2.0 releases.
struct FileFlags {
    uint64_t flags = 0;
    uint8_t lock = 0, caching = 2, sizing = 0;
    std::string compression = "uncompressed";
};

struct FileMetadata {
    int64_t file_size, last_modification_time;
    int32_t file_type;
    std::optional<uint64_t> device_id, file_id;
    std::string version_tag;
    std::optional<int64_t> cache_valid_until;
    std::unordered_map<std::string, Value> extended_file_info;
};

struct FileHandle {
    virtual ~FileHandle() = default;
    virtual uint64_t GetProgress() = 0;
    virtual std::string GetFileCompressionType() = 0;
    virtual bool CanSeek() = 0;
    virtual void Close() = 0;

    void *fs;
    std::string path;
    FileFlags flags;
    std::shared_ptr<void> logger;
    bool track_io = false; // The worker has no query profiler.

    FileHandle(void *owner, const std::string &name, FileFlags options)
        : fs(owner), path(name), flags(std::move(options)) {}
    FileHandle(const FileHandle &) = delete;
    FileHandle &operator=(const FileHandle &) = delete;
};

static_assert(sizeof(FileFlags) == 48 && sizeof(FileHandle) == 120);
static_assert(sizeof(FileMetadata) == 160 && sizeof(std::optional<FileMetadata>) == 168);

namespace file_io {
std::unique_ptr<FileHandle> open(void *fs, const std::string &path, FileFlags flags, bool microseconds = true);
int64_t read(FileHandle &, void *, int64_t);
int64_t write(FileHandle &, void *, int64_t);
void read(FileHandle &, void *, int64_t, uint64_t location);
void write(FileHandle &, void *, int64_t, uint64_t location);
bool trim(FileHandle &, uint64_t offset, uint64_t length);
FileMetadata stats(FileHandle &);
std::optional<FileMetadata> stats_if_exists(const std::string &, bool microseconds = true);
void truncate(FileHandle &, int64_t);
void sync(FileHandle &);
void abort_write(FileHandle &);
void seek(FileHandle &, uint64_t);
uint64_t position(FileHandle &);
uint8_t write_mode(FileHandle &);
bool on_disk(FileHandle &);
}
}
