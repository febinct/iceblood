#pragma once
#include "abi.hpp"
#include "file_io.hpp"
#include "paths.hpp"
#include <functional>
#include <optional>

namespace ibcpp {
class CompressionFileSystem;
struct FileRegistry;

// Linux ARM64, 2.0.0 and 2.0.1. The slots, including unused operations, are
// part of the binary interface. Only call virtual methods on foreign objects.
class FileSystem {
public:
    using Handle = std::unique_ptr<FileHandle>;
    using System = std::unique_ptr<FileSystem>;
    using Opaque = std::unique_ptr<void, Destroy>;
    using Name = const std::string &;
    using List = std::function<void(Name, bool)>;
    using ExtendedList = std::function<void(OpenFileInfo &)>;
    using Names = std::vector<std::string>;

    explicit FileSystem(std::shared_ptr<FileSystem> parent = {}, void *opener = nullptr,
                        bool local = false, bool legacy = false);
    virtual ~FileSystem();
    virtual Handle OpenFile(Name, FileFlags, void * = nullptr);
    virtual Opaque MemoryMapFile(const OpenFileInfo &, FileFlags, const void *, void * = nullptr);
    virtual void Read(FileHandle &, void *, int64_t, uint64_t);
    virtual void Write(FileHandle &, void *, int64_t, uint64_t);
    virtual int64_t Read(FileHandle &, void *, int64_t);
    virtual int64_t Write(FileHandle &, void *, int64_t);
    virtual bool Trim(FileHandle &, uint64_t, uint64_t);
    virtual int64_t GetFileSize(FileHandle &);
    virtual int64_t GetLastModifiedTime(FileHandle &);
    virtual std::string GetVersionTag(FileHandle &);
    virtual std::optional<int64_t> GetCacheValidUntil(FileHandle &);
    virtual int32_t GetFileType(FileHandle &);
    virtual FileMetadata Stats(FileHandle &);
    virtual std::optional<FileMetadata> GetStatsIfExists(const OpenFileInfo &, void * = nullptr);
    virtual void Truncate(FileHandle &, int64_t);
    virtual bool DirectoryExists(Name, void * = nullptr);
    virtual void CreateDirectory(Name, void * = nullptr);
    virtual bool CreateDirectoryExtended(Name, const uint8_t &, void * = nullptr);
    virtual void CreateDirectoriesRecursive(Name, void * = nullptr);
    virtual void RemoveDirectory(Name, void * = nullptr);
    virtual bool RemoveDirectoryExtended(Name, const uint8_t &, void * = nullptr);
    virtual bool ListFiles(Name, const List &, void * = nullptr);
    virtual void MoveFile(Name, Name, void * = nullptr);
    virtual bool FileExists(Name, void * = nullptr);
    virtual bool IsPipe(Name, void * = nullptr);
    virtual void RemoveFile(Name, void * = nullptr);
    virtual bool TryRemoveFile(Name, void * = nullptr);
    virtual void RemoveFiles(const Names &, void * = nullptr);
    virtual void FileSync(FileHandle &);
    virtual void AbortFileWrite(FileHandle &);
    virtual std::string GetHomeDirectory();
    virtual std::string ExpandPath(Name);
    virtual std::string PathSeparator(Name);
    virtual bool IsPathAbsolute(Name);
    virtual std::vector<OpenFileInfo> Glob(Name, void * = nullptr);
    virtual void RegisterSubSystem(System);
    virtual void RegisterCompressionFilesystem(std::unique_ptr<CompressionFileSystem>);
    virtual void UnregisterSubSystem(Name);
    virtual System ExtractSubSystem(Name);
    virtual Names ListSubSystems();
    virtual bool CanHandleFile(Name);
    virtual void Seek(FileHandle &, uint64_t);
    virtual void Reset(FileHandle &);
    virtual uint64_t SeekPosition(FileHandle &);
    virtual bool IsManuallySet();
    virtual uint8_t GetWriteMode(FileHandle &);
    virtual bool CanSeek();
    virtual bool OnDiskFile(FileHandle &);
    virtual bool TryGetNetworkThroughput(FileHandle &, void *);
    virtual Handle OpenCompressedFile(void *, Handle, bool);
    virtual bool IsLocalFileSystem() const;
    virtual std::string GetName() const;
    virtual void SetDisabledFileSystems(const Names &);
    virtual bool SubSystemIsDisabled(Name);
    virtual bool IsDisabledForPath(Name);
    virtual std::string CanonicalizePath(Name, void * = nullptr);
    virtual Handle OpenFileExtended(const OpenFileInfo &, FileFlags, void * = nullptr);
    virtual bool SupportsOpenFileExtended() const;
    virtual bool ListFilesExtended(Name, const ExtendedList &, void *);
    virtual bool SupportsListFilesExtended() const;
    virtual Opaque GlobFilesExtended(Name, const void *, void *);
    virtual bool SupportsGlobExtended() const;

protected:
    std::shared_ptr<FileSystem> parent;
    void *opener;
private:
    friend void publish_filesystem(Module &);
    friend std::shared_ptr<void> make_local_filesystem(Module &, void *);
    const bool local, legacy;
    std::shared_ptr<FileSystem> native;
    std::shared_ptr<FileRegistry> registry;
    std::shared_ptr<FileSystem> find(Name);
    std::shared_ptr<FileSystem> route(Name);
    void *effective(void *) const;
};

class CompressionFileSystem : public FileSystem {
public:
    virtual std::string GetCompressionType() = 0;
};

void publish_filesystem(Module &);
std::shared_ptr<void> make_filesystem(Module &, void *opener = nullptr);
std::shared_ptr<void> make_local_filesystem(Module &, void *opener);
}
