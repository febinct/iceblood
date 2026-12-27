#include "filesystem.hpp"
#include "glob.hpp"
#include "client_services.hpp"
#include "context.hpp"
#include "hooks.hpp"
#include <cstdlib>
#include <algorithm>
#include <cerrno>
#include <cstring>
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
bool remote_path(Name path) {
    auto end = path.find("://");
    if (end == std::string::npos) return false;
    auto scheme = path.substr(0, end);
    for (auto &c : scheme) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    for (auto remote : {"http", "https", "ftp", "ftps", "sftp", "s3", "s3a", "s3n", "gs", "gcs",
                        "r2", "hf", "az", "azure", "abfs", "abfss", "wasb", "wasbs", "hdfs", "smb"})
        if (scheme == remote) return true;
    return false;
}

void check_path(Name path) {
    if (path.find('\0') != std::string::npos) throw std::runtime_error("NUL in file path");
    if (remote_path(path)) unsupported("remote file access");
}

// A command may itself contain spaces, quotes, glob characters and pipes.
// Only a complete line supplied by the process owner authorizes a stream.
void check_stream(Name path) {
    auto allowed = std::getenv("ICEBLOOD_EXTENSION_FILESYSTEM_PATHS");
    if (allowed && !path.empty() && path.find_first_of("\r\n") == path.npos) {
        std::string_view rest(allowed);
        while (!rest.empty()) {
            auto end = rest.find('\n');
            if (rest.substr(0, end) == path) return;
            if (end == rest.npos) break;
            rest.remove_prefix(end + 1);
        }
    }
    throw std::runtime_error("extension filesystem path not enabled by ICEBLOOD_EXTENSION_FILESYSTEM_PATHS");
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
    std::string compression;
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
        auto entry = std::make_shared<Registration>(Registration{name, std::move(fs), compression});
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
    bool has_codecs() {
        std::lock_guard<std::mutex> lock(mutex);
        return !codecs.empty();
    }
    Entry codec(std::string type, Name path, bool writing, bool local, bool probe = false) {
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
        if (it == codecs.end()) {
            if (probe) return {};
            throw std::runtime_error("unavailable file compression: " + type);
        }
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
    if (fs && info.path.find('|') != info.path.npos) check_stream(info.path);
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

namespace {
// Hook arguments and results are UTF-8. Preserve binary data and split
// multibyte characters without making any assumptions about the encoding.
constexpr size_t stream_limit = 32u << 20;
void append_hex(std::string &out, const unsigned char *buffer, size_t count) {
    const char *hex = "0123456789abcdef";
    if (count > stream_limit - out.size() / 2)
        throw std::runtime_error("extension filesystem stream exceeds 32 MiB");
    for (size_t i = 0; i < count; ++i) {
        out.push_back(hex[buffer[i] >> 4]);
        out.push_back(hex[buffer[i] & 15]);
    }
}

std::string read_stream(FileSystem &root, FileHandle &file) {
    unsigned char buffer[65536];
    std::string out;
    for (;;) {
        auto n = root.Read(file, buffer, sizeof(buffer));
        if (!n) break;
        if (n < 0 || size_t(n) > sizeof(buffer)) throw std::runtime_error("invalid extension filesystem read");
        append_hex(out, buffer, size_t(n));
    }
    return out;
}
unsigned digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    throw std::runtime_error("invalid extension filesystem bytes");
}
std::string decode_stream(Name payload) {
    if (payload.size() % 2 || payload.size() > stream_limit * 2)
        throw std::runtime_error("invalid extension filesystem stream length");
    std::string bytes(payload.size() / 2, '\0');
    for (size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = char((digit(payload[i * 2]) << 4) | digit(payload[i * 2 + 1]));
    return bytes;
}
void write_stream(FileSystem &root, FileHandle &file, std::string &bytes) {
    for (size_t at = 0; at < bytes.size();) {
        auto n = root.Write(file, bytes.data() + at, bytes.size() - at);
        if (n <= 0 || size_t(n) > bytes.size() - at)
            throw std::runtime_error("invalid extension filesystem write");
        at += size_t(n);
    }
}

// A codec wraps a file handle, not a pathname. Keep file policy, globbing,
// version pinning and final publication with the host's ordinary I/O paths.
// The package can read or write only the in-memory child through this handle.
class CodecBuffer final : public FileSystem {
    struct Child final : FileHandle {
        using FileHandle::FileHandle;
        uint64_t GetProgress() override { return static_cast<CodecBuffer *>(fs)->position; }
        std::string GetFileCompressionType() override { return "uncompressed"; }
        bool CanSeek() override { return false; }
        void Close() override { flags.flags = 0; }
    };
    size_t position = 0;
    std::string bytes;
public:
    bool CanSeek() override { return false; }
    bool OnDiskFile(FileHandle &) override { return false; }
    int64_t GetFileSize(FileHandle &) override { return int64_t(bytes.size()); }
    uint64_t SeekPosition(FileHandle &) override { return position; }
    uint8_t GetWriteMode(FileHandle &) override { return 0; } // sequential
    void FileSync(FileHandle &) override {}
    void AbortFileWrite(FileHandle &file) override { bytes.clear(); file.Close(); }

    int64_t Read(FileHandle &file, void *out, int64_t count) override {
        if (!(file.flags.flags & 1) || count < 0 || (count && !out))
            throw std::runtime_error("invalid codec input read");
        auto n = std::min(size_t(count), bytes.size() - position);
        if (n) std::memcpy(out, bytes.data() + position, n);
        position += n;
        return int64_t(n);
    }
    int64_t Write(FileHandle &file, void *in, int64_t count) override {
        if (!(file.flags.flags & 2) || count < 0 || (count && !in))
            throw std::runtime_error("invalid codec output write");
        if (size_t(count) > stream_limit - bytes.size())
            throw std::runtime_error("extension codec output exceeds 32 MiB");
        if (count) bytes.append(static_cast<char *>(in), size_t(count));
        position = bytes.size();
        return count;
    }

    std::string transform(FileSystem &root, FileSystem &codec, bool writing, std::string input) {
        FileFlags flags;
        flags.flags = writing ? 2 : 1;
        if (!writing) bytes = std::move(input);
        auto child = std::make_unique<Child>(this, "stream", flags);
        auto file = codec.OpenCompressedFile(nullptr, std::move(child), writing);
        if (!file) throw std::runtime_error("extension codec did not open stream");
        file->track_io = false;
        std::string out;
        if (writing) {
            write_stream(root, *file, input);
            // A frame may not be complete until the wrapper flushes on close.
            file->Close();
            append_hex(out, reinterpret_cast<const unsigned char *>(bytes.data()), bytes.size());
        } else {
            out = read_stream(root, *file);
            file->Close();
        }
        return out;
    }
};
}

// Resolve again after the host's policy checks. Open the selected provider
// directly, so a provider disappearing cannot turn a command into a local
// filename. Only read_text and read_blob ask for metadata on the open handle.
void publish_filesystem(Module &m) {
    auto root = std::static_pointer_cast<FileSystem>(m.files);
    if (!root) return;
    if (root->registry->has_codecs()) {
        add_hook(m, "file_codec", [root](Name action, Name key, Name payload) -> std::optional<std::string> {
            // Probe by lower-case filename or explicit type. On execution,
            // resolve the selected type again and check the provider's name.
            bool probe = action == "probe_read" || action == "probe_write";
            bool writing = action == "probe_write" || action.rfind("encode/", 0) == 0;
            auto codec = root->registry->codec(probe ? payload : key, probe ? key : "", writing, false, true);
            if (!codec) return std::nullopt;
            if (root->SubSystemIsDisabled(codec->name))
                throw std::runtime_error("disabled compression filesystem: " + codec->name);
            if (probe) return codec->compression + "/" + codec->name;
            if (action != (writing ? "encode/" : "decode/") + codec->name)
                throw std::runtime_error("extension codec changed");
            return CodecBuffer().transform(*root, *codec->fs, writing, decode_stream(payload));
        });
    }
    if (root->ListSubSystems().empty()) return;
    add_hook(m, "filesystem", [root, &m](Name action, Name path, Name payload) -> std::optional<std::string> {
        if (remote_path(path)) return std::nullopt;
        auto fs = root->route(path);
        if (!fs) return std::nullopt;
        check_stream(path);
        auto name = fs->GetName();
        if (action == "find") return name;
        const bool writing = action == "write/" + name;
        const bool metadata = action == "info/" + name;
        if (!writing && !metadata && action != "read/" + name) throw std::runtime_error("extension filesystem changed");
        std::string bytes = writing ? decode_stream(payload) : std::string{};
        Context context(m);
        auto opener = make_file_opener(m, context.client());
        FileFlags flags;
        flags.flags = writing ? 2 | 16 : 1; // WRITE | FILE_CREATE_NEW or READ
        auto file = fs->SupportsOpenFileExtended()
            ? fs->OpenFileExtended({path, {}}, flags, opener.get())
            : fs->OpenFile(path, flags, opener.get());
        if (!file) throw std::runtime_error("extension filesystem did not open stream");
        root->registry->pin(fs.get(), file->fs);
        file->track_io = false;
        if (writing) {
            write_stream(*root, *file, bytes);
            bytes.clear();
        } else {
            if (metadata) {
                auto size = root->GetFileSize(*file);
                auto modified = root->GetLastModifiedTime(*file);
                if (size < 0 || (root->legacy && (modified < INT64_MIN / 1000 || modified > INT64_MAX / 1000)))
                    throw std::runtime_error("invalid extension filesystem metadata");
                auto millis = root->legacy ? modified * 1000 : modified / 1000;
                bytes = std::to_string(size) + ":" + std::to_string(millis) + ":";
            }
            bytes += read_stream(*root, *file);
        }
        file->Close();
        return bytes;
    });
}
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
