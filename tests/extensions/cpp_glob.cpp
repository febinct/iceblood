// Call the MultiFileList virtual slots used by statically linked extension code.
#include "glob.hpp"
#include <cassert>
#include <filesystem>
#include <fstream>

using namespace ibcpp;
namespace {
using Owned = FileSystem::Opaque;
using Files = std::vector<OpenFileInfo>;
struct Count {
    uint64_t files;
    int32_t expansion;
};

template<class F> F method(void *object, size_t slot) {
    return at<F>(at<void *>(object), slot * sizeof(void *));
}

void check(void *list, const Files &expected) {
    assert(list);
    auto size = expected.size();
    assert(method<uint8_t (*)(void *)>(list, 5)(list) == size); // fixtures have 0, 1 or 2 paths
    assert(method<uint64_t (*)(void *)>(list, 6)(list) == size);
    auto count = method<Count (*)(void *, uint64_t)>(list, 7)(list, 1);
    assert(count.files == size && count.expansion == 0);
    auto display = method<Files (*)(void *, std::optional<uint64_t>)>(list, 8);
    assert(display(list, {}).size() == size);
    assert(display(list, 0).empty());
    if (size) assert(display(list, 1).at(0).path == expected[0].path && display(list, 1).size() == 1);
    auto all = method<Files (*)(void *)>(list, 4)(list);
    assert(all.size() == size);
    auto available = method<bool (*)(void *, uint64_t)>(list, 11);
    auto get = method<OpenFileInfo (*)(void *, uint64_t)>(list, 12);
    for (size_t i = 0; i < size; ++i) {
        assert(available(list, i));
        assert(all[i].path == expected[i].path && get(list, i).path == expected[i].path);
        assert(get(list, i).extended_info == expected[i].extended_info);
    }
    assert(!available(list, size) && get(list, size).path.empty());
    assert(!available(list, UINT64_MAX) && get(list, UINT64_MAX).path.empty());
}

void local(bool legacy, const std::string &dir) {
    FileSystem files({}, nullptr, true, legacy);
    assert(method<bool (*)(void *)>(&files, 63)(&files));
    using Glob = Owned (*)(void *, const std::string &, const void *, void *);
    auto glob = method<Glob>(&files, 62);
    struct Input {
        uint8_t behavior;
        bool allow_empty;
        std::string extension;
    } input{0, false, {}};
    // Empty-match policy belongs to the package's higher-level GlobFileList.
    auto none = glob(&files, dir + "/*.absent", &input, nullptr);
    check(none.get(), {});
    auto single = glob(&files, dir + "/a", &input, nullptr);
    check(single.get(), {{dir + "/a", {}}});
    auto many = glob(&files, dir + "/*", &input, nullptr);
    check(many.get(), files.Glob(dir + "/*"));
}
}

int main() {
    namespace fs = std::filesystem;
    std::string dir = fs::temp_directory_path() / "iceblood-glob-XXXXXX";
    if (!mkdtemp(dir.data())) return 1;
    std::ofstream(dir + "/a") << "a";
    std::ofstream(dir + "/b") << "b";
    local(false, dir);
    local(true, dir);
    fs::remove(dir + "/a");
    fs::remove(dir + "/b");
    fs::remove(dir);

    auto info = std::make_shared<int>(42);
    std::weak_ptr<void> retained = info;
    auto list = glob_extended({{"first", info}, {"second", {}}});
    auto copy = method<Owned (*)(void *)>(list.get(), 10)(list.get());
    info.reset();
    list.reset();
    assert(!retained.expired());
    check(copy.get(), {{"first", retained.lock()}, {"second", {}}});
    copy.reset();
    assert(retained.expired());
}
