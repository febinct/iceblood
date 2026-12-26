#include "glob.hpp"
#include <algorithm>

namespace ibcpp {
namespace {
using Files = std::vector<OpenFileInfo>;
using Owned = FileSystem::Opaque;

struct FileCount {
    uint64_t count;
    int32_t expansion; // zero means all paths have been expanded
};
static_assert(sizeof(FileCount) == 16);
static_assert(sizeof(std::optional<uint64_t>) == 16);

// MultiFileList virtual slots on Linux ARM64, 2.0.0 and 2.0.1. The package's
// nonvirtual Scan calls GetFile and stops at a default-constructed entry.
class FileList final {
    const Files files;
public:
    explicit FileList(Files paths) : files(std::move(paths)) {}
    virtual ~FileList() = default;

    // No predicate was consumed. Leave all filters with the caller.
    virtual Owned ComplexFilterPushdown(void *, const void *, void *, void *) const { return {}; }
    virtual Owned DynamicFilterPushdown(void *) const { return {}; }

    virtual Files GetAllFiles() const { return files; }
    virtual uint8_t GetExpandResult() const {
        return files.empty() ? 0 : files.size() == 1 ? 1 : 2;
    }
    virtual uint64_t GetTotalFileCount() const { return files.size(); }
    virtual FileCount GetFileCount(uint64_t) const { return {files.size(), 0}; }
    virtual Files GetDisplayFileList(std::optional<uint64_t> limit) const {
        auto count = std::min<uint64_t>(files.size(), limit.value_or(files.size()));
        return Files(files.begin(), files.begin() + count);
    }
    virtual Owned GetCardinality(void *) const { return {}; } // row count unknown
    virtual Owned Copy() const { return glob_extended(files); }
    virtual bool FileIsAvailable(uint64_t index) const { return index < files.size(); }
    virtual OpenFileInfo GetFile(uint64_t index) const {
        return index < files.size() ? files[index] : OpenFileInfo{};
    }
};
}

FileSystem::Opaque glob_extended(std::vector<OpenFileInfo> files) {
    return Owned(new FileList(std::move(files)));
}
}
