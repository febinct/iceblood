#include "filesystem.hpp"
#include "glob.hpp"
#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <map>
#include <mutex>
#include <string_view>
#include <sys/stat.h>
#include <unordered_set>

namespace ibcpp {
namespace {
using Name = FileSystem::Name;
using System = FileSystem::System;
using Handle = FileSystem::Handle;
namespace fs = std::filesystem;

// CreateDirectoryOptions consists of a single mode byte in both releases.
constexpr uint8_t single = 0, recursive = 1;

bool create_directory_local(const fs::path &path) {
    // The default std::filesystem mode (0777) would grant extra write
    // permissions under a permissive umask. Only mkdir can report creation.
    if (::mkdir(path.c_str(), 0755) == 0) return true;
    auto error = errno;
    if (error == EEXIST && fs::is_directory(path)) return false;
    throw fs::filesystem_error("create directory", path, std::error_code(error, std::generic_category()));
}

[[noreturn]] void unsupported(const char *operation) {
    throw std::runtime_error(std::string("unsupported C++ extension filesystem operation: ") + operation);
}

// Reject network transports before asking a package about the path. Registered
// local protocols (e.g. archives) can use a scheme of their own.
void check_path(Name path) {
    if (path.find('\0') != std::string::npos) throw std::runtime_error("NUL in file path");
    auto end = path.find("://");
    if (end == std::string::npos) return;
    auto scheme = path.substr(0, end);
    for (auto &c : scheme) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    for (auto remote : {"http", "https", "ftp", "ftps", "sftp", "s3", "s3a", "s3n", "gs", "gcs",
                        "r2", "hf", "az", "azure", "abfs", "abfss", "wasb", "wasbs", "hdfs", "smb"})
        if (scheme == remote) unsupported("remote file access");
}

// A ClientData/DatabaseInstance wrapper has two additional methods. Keep
// the opener borrowed and give every local handle a database-lifetime owner.
class OpenerFileSystem final : public FileSystem {
public:
    using FileSystem::FileSystem;
    virtual FileSystem &GetFileSystem() const { return *parent; }
    virtual void *GetOpener() const { return opener; }
};

// Resolve only the path component, so an extension in a URI's host,
// query or fragment does not cause a plain file to be decoded.
std::string inferred_codec(std::string_view path, bool writing) {
    auto scheme = path.find("://");
    if (scheme != path.npos) {
        auto start = path.find_first_of("/?#", scheme + 3);
        if (start == path.npos || path[start] != '/') return {};
        path.remove_prefix(start);
        path = path.substr(0, path.find('#'));
    }
    path = path.substr(0, path.find('?'));
    auto dot = path.rfind('.');
    if (dot == path.npos) return {};
    auto suffix = path.substr(dot);
    if (suffix == ".gz" || suffix == ".gzip") return "gzip";
    if (suffix == ".zst" || suffix == ".zstd") return "zstd";
    if (writing) return {};
    if (suffix == ".bz2") return "bzip2";
    if (suffix == ".br") return "brotli";
    if (suffix == ".xz" || suffix == ".lz4" || suffix == ".lzma" || suffix == ".zip")
        return std::string(suffix.substr(1));
    return {};
}

struct Registration {
    std::string name;
    System fs;
    bool opened = false;
};
using Entry = std::shared_ptr<Registration>;
std::shared_ptr<FileSystem> borrow(const Entry &entry) {
    return {entry, entry->fs.get()};
}
}

// Take a snapshot before invoking extension code: a callback can itself use
// the registry. Unregistration retains ownership for outstanding file handles.
// Extraction instead transfers ownership, so only extract an idle entry.
struct FileRegistry {
    std::mutex mutex;
    std::vector<Entry> active, retired;
    std::map<std::string, Entry> codecs;
    std::unordered_set<std::string> disabled;

    std::vector<Entry> snapshot() {
        std::lock_guard<std::mutex> lock(mutex);
        return active;
    }
    void add(System fs, std::string compression = {}) {
        if (!fs) throw std::runtime_error("null filesystem");
        auto name = fs->GetName();
        if (name.empty()) throw std::runtime_error("empty filesystem name");
        auto entry = std::make_shared<Registration>(Registration{name, std::move(fs)});
        std::lock_guard<std::mutex> lock(mutex);
        if (!compression.empty()) {
            auto &current = codecs[compression];
            if (current) retired.push_back(current);
            current = std::move(entry);
            return;
        }
        for (auto &other : active)
            if (other->name == name) throw std::runtime_error("duplicate filesystem: " + name);
        active.push_back(std::move(entry));
    }
    // A foreign handle borrows its filesystem without notifying us when the
    // handle is destroyed. Keep its provider until the registry is released.
    void pin(FileSystem *fs, void *owner = nullptr) {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto &entry : active)
            if (entry->fs.get() == fs || entry->fs.get() == owner) entry->opened = true;
    }
    Entry codec(std::string type, Name path, bool writing, bool local) {
        if (type == "uncompressed") return {};
        if (type == "auto_detect") {
            auto key = path;
            for (auto &c : key) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
            if (key.size() >= 4 && key.compare(key.size() - 4, 4, ".tmp") == 0) key.resize(key.size() - 4);
            std::vector<Entry> candidates;
            if (!local) {
                std::lock_guard<std::mutex> lock(mutex);
                for (auto &item : codecs) candidates.push_back(item.second);
            }
            for (auto &entry : candidates)
                if (entry->fs->CanHandleFile(key)) return entry;
            type = inferred_codec(key, writing);
            if (type.empty()) return {};
        }
        std::lock_guard<std::mutex> lock(mutex);
        auto it = codecs.find(type);
        if (it == codecs.end()) throw std::runtime_error("unavailable file compression: " + type);
        return it->second;
    }
    System remove(Name name, bool extract) {
        std::lock_guard<std::mutex> lock(mutex);
        if (extract && disabled.count(name)) return {};
        auto it = std::find_if(active.begin(), active.end(), [&](auto &e) { return e->name == name; });
        if (it == active.end()) {
            if (extract) return {};
            throw std::runtime_error("unknown filesystem: " + name);
        }
        System result;
        if (extract) {
            if (!it->unique() || (*it)->opened) throw std::runtime_error("filesystem in use: " + name);
            result = std::move((*it)->fs);
        } else {
            retired.push_back(*it);
        }
        active.erase(it);
        return result;
    }
};

FileSystem::FileSystem(std::shared_ptr<FileSystem> base, void *opener, bool local, bool legacy)
    : parent(std::move(base)), opener(opener), local(local), legacy(parent ? parent->legacy : legacy),
      registry(parent ? parent->registry : std::make_shared<FileRegistry>()) {
    if (parent) {
        native = local ? parent : parent->native;
    } else if (!local) {
        // Local handles can outlive their client. Share the registry without
        // a back-reference from the local provider to its owning database.
        native = std::make_shared<FileSystem>(nullptr, nullptr, true, legacy);
        native->registry = registry;
    }
}
FileSystem::~FileSystem() = default;

std::shared_ptr<void> make_filesystem(Module &m, void *opener) {
    if (!opener) return std::make_shared<FileSystem>(nullptr, nullptr, false, m.version == "v2.0.0");
    if (!m.files) throw std::runtime_error("missing database filesystem");
    return std::make_shared<OpenerFileSystem>(std::static_pointer_cast<FileSystem>(m.files), opener);
}
std::shared_ptr<void> make_local_filesystem(Module &m, void *opener) {
    if (!m.files) throw std::runtime_error("missing database filesystem");
    auto local = std::static_pointer_cast<FileSystem>(m.files)->native;
    return std::make_shared<OpenerFileSystem>(local, opener, true);
}

void FileSystem::RegisterSubSystem(System fs) { registry->add(std::move(fs)); }
void FileSystem::RegisterCompressionFilesystem(std::unique_ptr<CompressionFileSystem> fs) {
    if (!fs) throw std::runtime_error("null compression filesystem");
    auto type = fs->GetCompressionType();
    if (type.empty() || type == "uncompressed" || type == "auto_detect")
        throw std::runtime_error("invalid filesystem compression type");
    registry->add(std::move(fs), std::move(type));
}
void FileSystem::UnregisterSubSystem(Name name) { registry->remove(name, false); }
System FileSystem::ExtractSubSystem(Name name) { return registry->remove(name, true); }
FileSystem::Names FileSystem::ListSubSystems() {
    Names names;
    for (auto &entry : registry->snapshot()) names.push_back(entry->name);
    return names;
}
void FileSystem::SetDisabledFileSystems(const Names &names) {
    std::unordered_set<std::string> next(names.begin(), names.end());
    std::lock_guard<std::mutex> lock(registry->mutex);
    for (auto &name : registry->disabled)
        if (!next.count(name)) throw std::runtime_error("cannot enable disabled filesystem: " + name);
    registry->disabled.swap(next);
}
bool FileSystem::SubSystemIsDisabled(Name name) {
    std::lock_guard<std::mutex> lock(registry->mutex);
    return registry->disabled.count(name) != 0;
}
std::shared_ptr<FileSystem> FileSystem::find(Name path) {
    check_path(path);
    if (local) return {};
    std::shared_ptr<FileSystem> result;
    for (auto &entry : registry->snapshot()) {
        if (!entry->fs->CanHandleFile(path)) continue;
        if (entry->fs->IsManuallySet()) return borrow(entry);
        result = borrow(entry);
    }
    return result;
}
bool FileSystem::IsDisabledForPath(Name path) {
    auto fs = find(path);
    return SubSystemIsDisabled(fs ? fs->GetName() : "LocalFileSystem");
}
std::shared_ptr<FileSystem> FileSystem::route(Name path) {
    auto fs = find(path);
    if (SubSystemIsDisabled(fs ? fs->GetName() : "LocalFileSystem"))
        throw std::runtime_error("filesystem disabled for path: " + path);
    return fs;
}
void *FileSystem::effective(void *given) const { return opener ? opener : given; }

Handle FileSystem::OpenFile(Name path, FileFlags flags, void *given) {
    return OpenFileExtended({path, {}}, std::move(flags), given);
}
Handle FileSystem::OpenFileExtended(const OpenFileInfo &info, FileFlags flags, void *given) {
    if (flags.flags & (1u << 13)) unsupported("extension installation");
    auto fs = route(info.path);
    auto source = effective(given);
    const bool writing = flags.flags & 2;
    const bool multi_client = flags.flags & (1u << 11);
    // Resolve before opening the base file: a missing codec must not create
    // or truncate anything, or be delegated to a provider as a raw read.
    auto codec = registry->codec(flags.compression, info.path, writing, local);
    if (codec) {
        if (local) unsupported("compression on a local-only filesystem");
        if (SubSystemIsDisabled(codec->name))
            throw std::runtime_error("disabled compression filesystem: " + codec->name);
    }
    flags.compression = "uncompressed";
    Handle file;
    if (fs && fs->SupportsOpenFileExtended()) {
        file = fs->OpenFileExtended(info, std::move(flags), source);
    } else if (fs) {
        file = fs->OpenFile(info.path, std::move(flags), source);
    } else {
        file = file_io::open(native ? native.get() : this, paths::local(info.path, source), std::move(flags), !legacy);
    }
    if (!file) return {};
    if (fs) registry->pin(fs.get(), file->fs);
    // Packages would otherwise count I/O in a DuckDB query profiler.
    file->track_io = false;
    if (codec) {
        // FileOpener::TryGetClientContext is slot 4 in both releases.
        void *client = nullptr;
        if (source && !multi_client)
            client = at<void *(*)(void *)>(at<void *>(source), 4 * sizeof(void *))(source);
        file = codec->fs->OpenCompressedFile(client, std::move(file), writing);
        if (file) file->track_io = false;
    }
    return file;
}
bool FileSystem::SupportsOpenFileExtended() const { return true; }
bool FileSystem::DirectoryExists(Name path, void *given) {
    auto fs = route(path);
    return fs ? fs->DirectoryExists(path, effective(given)) : paths::directory_exists(path, effective(given));
}
void FileSystem::CreateDirectory(Name path, void *given) {
    CreateDirectoryExtended(path, single, given);
}
bool FileSystem::CreateDirectoryExtended(Name path, const uint8_t &mode, void *given) {
    if (mode != single && mode != recursive) throw std::runtime_error("unknown directory creation mode");
    auto source = effective(given);
    if (auto provider = route(path)) return provider->CreateDirectoryExtended(path, mode, source);
    fs::path target = paths::local(path, source);
    if (mode == single) return create_directory_local(target);

    fs::path prefix;
    bool created = false;
    for (const auto &part : target.lexically_normal()) {
        if (part.empty()) continue;
        prefix /= part;
        created = !fs::is_directory(prefix) && create_directory_local(prefix);
    }
    return created;
}
void FileSystem::CreateDirectoriesRecursive(Name path, void *given) {
    CreateDirectoryExtended(path, recursive, given);
}
bool FileSystem::FileExists(Name path, void *given) {
    auto fs = route(path);
    return fs ? fs->FileExists(path, effective(given)) : paths::file_exists(path, effective(given));
}
bool FileSystem::IsPipe(Name path, void *given) {
    auto fs = route(path);
    return fs ? fs->IsPipe(path, effective(given)) : paths::is_pipe(path, effective(given));
}
std::optional<FileMetadata> FileSystem::GetStatsIfExists(const OpenFileInfo &info, void *given) {
    auto fs = route(info.path);
    if (fs) return fs->GetStatsIfExists(info, effective(given));
    return file_io::stats_if_exists(paths::local(info.path, effective(given)), !legacy);
}
bool FileSystem::ListFiles(Name path, const List &list, void *given) {
    auto fs = route(path);
    return fs ? fs->ListFiles(path, list, effective(given)) : paths::list(path, list, effective(given));
}
std::vector<OpenFileInfo> FileSystem::Glob(Name path, void *given) {
    auto fs = route(path);
    return fs ? fs->Glob(path, effective(given)) : paths::glob(path, legacy, effective(given));
}
std::string FileSystem::CanonicalizePath(Name path, void *given) {
    auto fs = route(path);
    return fs ? fs->CanonicalizePath(path, effective(given)) : paths::canonical(path, legacy, effective(given));
}
std::string FileSystem::GetHomeDirectory() { return paths::home(opener); }
std::string FileSystem::ExpandPath(Name path) { return paths::expand(path, opener); }
std::string FileSystem::PathSeparator(Name path) {
    auto fs = route(path);
    return fs ? fs->PathSeparator(path) : "/";
}
bool FileSystem::IsPathAbsolute(Name path) { return paths::absolute(path); }
std::string FileSystem::GetName() const {
    if (opener) return "OpenerFileSystem - " + parent->GetName();
    return local ? "LocalFileSystem" : "VirtualFileSystem";
}
bool FileSystem::IsLocalFileSystem() const { return local; }
bool FileSystem::CanHandleFile(Name) { return false; }
bool FileSystem::IsManuallySet() { return false; }
bool FileSystem::CanSeek() { return true; }

// A handle opened by an extension retains that filesystem as its owner.
// Dispatch through it even if a client later calls the database wrapper.
static FileSystem *owner(FileHandle &file) {
    if (!file.fs) throw std::runtime_error("missing file handle owner");
    return static_cast<FileSystem *>(file.fs);
}
void FileSystem::Read(FileHandle &file, void *buffer, int64_t count, uint64_t location) {
    if (auto fs = owner(file); fs != this) return fs->Read(file, buffer, count, location);
    file_io::read(file, buffer, count, location);
}
void FileSystem::Write(FileHandle &file, void *buffer, int64_t count, uint64_t location) {
    if (auto fs = owner(file); fs != this) return fs->Write(file, buffer, count, location);
    file_io::write(file, buffer, count, location);
}
int64_t FileSystem::Read(FileHandle &file, void *buffer, int64_t count) {
    if (auto fs = owner(file); fs != this) return fs->Read(file, buffer, count);
    return file_io::read(file, buffer, count);
}
int64_t FileSystem::Write(FileHandle &file, void *buffer, int64_t count) {
    if (auto fs = owner(file); fs != this) return fs->Write(file, buffer, count);
    return file_io::write(file, buffer, count);
}
bool FileSystem::Trim(FileHandle &file, uint64_t offset, uint64_t length) {
    if (auto fs = owner(file); fs != this) return fs->Trim(file, offset, length);
    return file_io::trim(file, offset, length);
}
void FileSystem::Truncate(FileHandle &file, int64_t size) {
    if (auto fs = owner(file); fs != this) return fs->Truncate(file, size);
    file_io::truncate(file, size);
}
void FileSystem::FileSync(FileHandle &file) {
    if (auto fs = owner(file); fs != this) return fs->FileSync(file);
    file_io::sync(file);
}
void FileSystem::AbortFileWrite(FileHandle &file) {
    if (auto fs = owner(file); fs != this) return fs->AbortFileWrite(file);
    file_io::abort_write(file);
}
void FileSystem::Seek(FileHandle &file, uint64_t offset) {
    if (auto fs = owner(file); fs != this) return fs->Seek(file, offset);
    file_io::seek(file, offset);
}
void FileSystem::Reset(FileHandle &file) {
    if (auto fs = owner(file); fs != this) return fs->Reset(file);
    file_io::seek(file, 0);
}
uint64_t FileSystem::SeekPosition(FileHandle &file) {
    if (auto fs = owner(file); fs != this) return fs->SeekPosition(file);
    return file_io::position(file);
}
uint8_t FileSystem::GetWriteMode(FileHandle &file) {
    if (auto fs = owner(file); fs != this) return fs->GetWriteMode(file);
    return file_io::write_mode(file);
}
bool FileSystem::OnDiskFile(FileHandle &file) {
    if (auto fs = owner(file); fs != this) return fs->OnDiskFile(file);
    return file_io::on_disk(file);
}
bool FileSystem::TryGetNetworkThroughput(FileHandle &file, void *out) {
    if (auto fs = owner(file); fs != this) return fs->TryGetNetworkThroughput(file, out);
    return false;
}
FileMetadata FileSystem::Stats(FileHandle &file) {
    if (auto fs = owner(file); fs != this) return fs->Stats(file);
    return file_io::stats(file);
}
int64_t FileSystem::GetFileSize(FileHandle &file) {
    if (auto fs = owner(file); fs != this) return fs->GetFileSize(file);
    return file_io::stats(file).file_size;
}
int64_t FileSystem::GetLastModifiedTime(FileHandle &file) {
    if (auto fs = owner(file); fs != this) return fs->GetLastModifiedTime(file);
    return file_io::stats(file).last_modification_time;
}
std::string FileSystem::GetVersionTag(FileHandle &file) {
    if (auto fs = owner(file); fs != this) return fs->GetVersionTag(file);
    return file_io::stats(file).version_tag;
}
std::optional<int64_t> FileSystem::GetCacheValidUntil(FileHandle &file) {
    if (auto fs = owner(file); fs != this) return fs->GetCacheValidUntil(file);
    return std::nullopt;
}
int32_t FileSystem::GetFileType(FileHandle &file) {
    if (auto fs = owner(file); fs != this) return fs->GetFileType(file);
    return file_io::stats(file).file_type;
}

// The package owns the Value factories used for extended listings.
bool FileSystem::SupportsListFilesExtended() const { return false; }
bool FileSystem::SupportsGlobExtended() const { return true; }
bool FileSystem::ListFilesExtended(Name, const ExtendedList &, void *) { unsupported("extended listing"); }
FileSystem::Opaque FileSystem::GlobFilesExtended(Name path, const void *input, void *given) {
    auto fs = route(path);
    auto source = effective(given);
    if (fs && fs->SupportsGlobExtended()) {
        auto result = fs->GlobFilesExtended(path, input, source);
        if (result) registry->pin(fs.get());
        return result;
    }
    return glob_extended(fs ? fs->Glob(path, source) : paths::glob(path, legacy, source));
}
FileSystem::Opaque FileSystem::MemoryMapFile(const OpenFileInfo &, FileFlags, const void *, void *) {
    unsupported("memory mapping");
}
Handle FileSystem::OpenCompressedFile(void *, Handle, bool) { unsupported("compression without a codec"); }
void FileSystem::RemoveDirectory(Name, void *) { unsupported("remove directory"); }
bool FileSystem::RemoveDirectoryExtended(Name, const uint8_t &, void *) { unsupported("remove directory"); }
void FileSystem::MoveFile(Name, Name, void *) { unsupported("move file"); }
void FileSystem::RemoveFile(Name, void *) { unsupported("remove file"); }
bool FileSystem::TryRemoveFile(Name, void *) { unsupported("remove file"); }
void FileSystem::RemoveFiles(const Names &, void *) { unsupported("remove files"); }
}
