// Exercise the slots used by packaged extensions, independently of the adapter's method order.
#include "catalog.hpp"
#include "context.hpp"
#include "filesystem.hpp"
#include "hooks.hpp"
#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sys/stat.h>

using namespace ibcpp;
namespace {
namespace fs = std::filesystem;
using Path = const std::string &;
using Handle = std::unique_ptr<FileHandle>;
using Subsystem = std::unique_ptr<FileSystem>;
using Exists = bool (*)(void *, Path, void *);
using CreateDirectory = void (*)(void *, Path, void *);
using CreateExtended = bool (*)(void *, Path, const uint8_t &, void *);
using Transfer = int64_t (*)(void *, FileHandle &, void *, int64_t);
using Positioned = void (*)(void *, FileHandle &, void *, int64_t, uint64_t);
constexpr uint64_t read_flag = 1, write_flag = 2, create = 8, overwrite = 16, private_file = 64;
constexpr uint64_t missing_ok = 128, exclusive = 512, exists_ok = 1024, install = 8192;

template<class T> T method(void *object, size_t slot) {
    return at<T>(at<void *>(object), slot * sizeof(void *));
}

template<class Error = std::runtime_error, class F> void fails(F &&fn) {
    try {
        fn();
    } catch (const Error &e) {
        assert(*e.what());
        return;
    }
    assert(false);
}

Handle open_file(void *files, Path path, uint64_t mode, Path compression = "uncompressed", uint8_t lock = 0) {
    FileFlags flags{};
    flags.flags = mode;
    flags.lock = lock;
    flags.compression = compression;
    using Open = Handle (*)(void *, Path, FileFlags, void *);
    return method<Open>(files, 2)(files, path, flags, nullptr);
}

void write_file(void *files, Path path) {
    auto file = open_file(files, path, write_flag | create);
    auto *owner = at<void *>(file.get(), 8);
    assert(method<bool (*)(void *)>(owner, 52)(owner));
    char data[] = "aXcdef!";
    assert(method<Transfer>(owner, 7)(owner, *file, data, 7) == 7);
    char replacement = 'b';
    method<Positioned>(owner, 5)(owner, *file, &replacement, 1, 1);
    assert(method<uint64_t (*)(void *, FileHandle &)>(owner, 45)(owner, *file) == 7);
    method<void (*)(void *, FileHandle &, int64_t)>(owner, 16)(owner, *file, 6);
    method<void (*)(void *, FileHandle &)>(owner, 30)(owner, *file);
    file.reset();
    std::string result;
    std::ifstream(path) >> result;
    assert(result == "abcdef");
}

// Observe the kernel descriptor, including when a caller relies on the deleting destructor.
bool has_descriptor(Path path) {
    for (const auto &entry : fs::directory_iterator("/proc/self/fd"))
        if (fs::read_symlink(entry) == path) return true;
    return false;
}

void read_file(void *files, Path path, bool patch) {
    auto file = open_file(files, path, read_flag);
    assert(file && has_descriptor(path));
    auto *owner = at<void *>(file.get(), 8);
    assert(owner && at<std::string>(file.get(), 16) == path);
    assert(method<bool (*)(void *)>(owner, 52)(owner));
    assert(at<uint64_t>(file.get(), 48) & read_flag);
    assert(!at<bool>(file.get(), 112)); // no query I/O profiler
    assert(method<std::string (*)(void *)>(file.get(), 3)(file.get()) == "uncompressed");
    assert(method<bool (*)(void *)>(file.get(), 4)(file.get()));

    struct stat st{};
    assert(stat(path.c_str(), &st) == 0);
    auto info = method<FileMetadata (*)(void *, FileHandle &)>(owner, 14)(owner, *file);
    assert(info.file_size == 6 && info.file_type == 0);
    assert(info.file_id == st.st_ino && info.device_id == st.st_dev);
    auto us = st.st_mtim.tv_sec * 1000000 + (patch ? st.st_mtim.tv_nsec / 1000 : 0);
    assert(info.last_modification_time == us);
    uint64_t fields[] = {st.st_dev, st.st_ino, uint64_t(st.st_size), uint64_t(us)};
    std::string tag(reinterpret_cast<const char *>(fields), sizeof(fields));
    assert(info.version_tag == tag);
    assert(method<std::string (*)(void *, FileHandle &)>(owner, 11)(owner, *file) == tag);
    using Stats = std::optional<FileMetadata> (*)(void *, const OpenFileInfo &, void *);
    auto stats = method<Stats>(files, 15);
    auto by_name = stats(files, {path, {}}, nullptr);
    assert(by_name && by_name->file_id == info.file_id && by_name->version_tag == tag);
    assert(!stats(files, {path + ".absent", {}}, nullptr));

    char buf[8]{};
    auto read = method<Transfer>(owner, 6);
    auto read_at = method<Positioned>(owner, 4);
    auto seek = method<void (*)(void *, FileHandle &, uint64_t)>(owner, 43);
    auto position = method<uint64_t (*)(void *, FileHandle &)>(owner, 45);
    assert(read(owner, *file, buf, 2) == 2 && !std::memcmp(buf, "ab", 2));
    read_at(owner, *file, buf, 2, 4);
    assert(!std::memcmp(buf, "ef", 2) && position(owner, *file) == 2);
    fails([&] { read_at(owner, *file, buf, 2, 5); });
    assert(position(owner, *file) == 2);
    seek(owner, *file, 3);
    assert(read(owner, *file, buf, 8) == 3 && !std::memcmp(buf, "def", 3));
    assert(read(owner, *file, buf, 1) == 0);
    method<void (*)(void *, FileHandle &)>(owner, 44)(owner, *file);
    assert(position(owner, *file) == 0);
    fails<std::invalid_argument>([&] { read(owner, *file, buf, -1); });
    fails<std::out_of_range>([&] { seek(owner, *file, UINT64_MAX); });
    fails([&] { method<Transfer>(owner, 7)(owner, *file, buf, 1); });
    auto close = method<void (*)(void *)>(file.get(), 5);
    close(file.get());
    assert(!has_descriptor(path));
    fails([&] { read(owner, *file, buf, 1); });
    close(file.get());
    auto other = open_file(files, "file://" + path, read_flag);
    file.reset();
    assert(has_descriptor(path));
    other.reset();
    assert(!has_descriptor(path));
}

void paths(void *files, Path dir, Path path, bool patch) {
    auto exists = method<Exists>(files, 25);
    assert(exists(files, "file://" + path, nullptr));
    assert(!exists(files, dir + "/absent", nullptr));
    assert(method<Exists>(files, 17)(files, dir, nullptr));
    using List = bool (*)(void *, Path, const std::function<void(Path, bool)> &, void *);
    std::map<std::string, bool> entries;
    auto collect = [&](Path name, bool directory) { assert(entries.emplace(name, directory).second); };
    assert(method<List>(files, 23)(files, dir, collect, nullptr));
    assert(entries.size() == 2 && entries.at("sub") && !entries.at("a.txt"));

    using Glob = std::vector<OpenFileInfo> (*)(void *, Path, void *);
    auto glob = method<Glob>(files, 36);
    auto matches = glob(files, "file://" + dir + "/**/*.txt", nullptr);
    std::vector<std::string> names;
    for (const auto &match : matches) names.push_back(match.path);
    std::sort(names.begin(), names.end());
    assert(names == std::vector<std::string>({path, dir + "/sub/b.txt"}));
    assert(glob(files, dir + "/none-*.txt", nullptr).empty());
    // '?' consumes one UTF-8 code point in 2.0.1, one byte in 2.0.0.
    assert(glob(files, dir + "/sub/?.csv", nullptr).size() == (patch ? 1 : 0));
    assert(glob(files, dir + "/sub/??.csv", nullptr).size() == (patch ? 0 : 1));
    fails([&] { glob(files, dir + "/**/**/*.txt", nullptr); });
    using Canonical = std::string (*)(void *, Path, void *);
    auto canonical = method<Canonical>(files, 57);
    assert(canonical(files, dir + "/sub/../absent", nullptr) == dir + "/absent");
    assert(canonical(files, dir + "/sub/link", nullptr) == dir + (patch ? "/absent" : "/sub/link"));
}

void search_paths(Module &m, void *client, void *files, Path dir, bool patch) {
    auto z = dir + "/z", sub = dir + "/sub";
    fs::create_directory(z);
    std::ofstream(z + "/a.txt") << "shadow";
    std::ofstream(z + "/data.bin") << "z";
    std::ofstream(sub + "/data.bin") << "s";
    auto cwd = fs::current_path();
    fs::current_path(dir);

    // Set session options through the same LocalUserSettings slots as a package.
    using Slots = std::vector<std::pair<bool, Value>>;
    auto &settings = at<Slots>(client, patch ? 368 : 344);
    auto set = [&](size_t id, Path text) {
        if (settings.size() <= id) settings.resize(id + 1);
        auto &setting = settings[id];
        setting.first = true;
        setting.second.type = make_type(m, IB_VARCHAR);
        setting.second.set_bytes(text);
    };
    set(patch ? 90 : 88, sub);
    set(patch ? 85 : 83, z + "," + sub);
    assert(method<std::string (*)(void *)>(files, 32)(files) == sub);
    assert(method<std::string (*)(void *, Path)>(files, 33)(files, "~/b.txt") == sub + "/b.txt");
    assert(open_file(files, "~/b.txt", read_flag));
    method<CreateDirectory>(files, 18)(files, "~/cache", nullptr);
    method<CreateDirectory>(files, 20)(files, "~/cache/one/two", nullptr);
    assert(fs::is_directory(sub + "/cache/one/two"));
    fs::remove(sub + "/cache/one/two");
    fs::remove(sub + "/cache/one");
    fs::remove(sub + "/cache");
    assert(!method<Exists>(files, 25)(files, "data.bin", nullptr));
    auto glob = method<std::vector<OpenFileInfo> (*)(void *, Path, void *)>(files, 36);
    auto local = glob(files, "a.txt", nullptr);
    assert(local.size() == 1 && local[0].path == "a.txt");
    auto literal = glob(files, "data.bin", nullptr);
    assert(literal.size() == 2 && literal[0].path == z + "/data.bin" && literal[1].path == sub + "/data.bin");
    auto wildcard = glob(files, "*.bin", nullptr);
    assert(wildcard.size() == 2 && wildcard[0].path == sub + "/data.bin" && wildcard[1].path == z + "/data.bin");

    fs::current_path(cwd);
    fs::remove(sub + "/data.bin");
    fs::remove(z + "/data.bin");
    fs::remove(z + "/a.txt");
    fs::remove(z);
}

void errors(void *files, Path path) {
    assert(!open_file(files, path + ".absent", read_flag | missing_ok));
    fails([&] { open_file(files, path + ".absent", read_flag); });
    fails([&] { open_file(files, path + '\0' + "tail", read_flag); });
    fails([&] { open_file(files, "file://invalid" + path, read_flag); });
    fails([&] { open_file(files, "https://example.invalid/test", read_flag); });
    fails([&] { open_file(files, path, read_flag | overwrite); });
    fails([&] { open_file(files, path, write_flag | create | missing_ok); });
    fails([&] { open_file(files, path, write_flag | create | private_file | exists_ok); });
    fails([&] { open_file(files, path, write_flag | create | overwrite); });
    fails([&] { open_file(files, path, write_flag | install | overwrite); });
    fails([&] { open_file(files, path + ".duckdb_extension", write_flag | create); });
    // The conflicting writer must acquire its lock before truncating the file.
    auto writer = open_file(files, path, write_flag, "uncompressed", 2);
    fails<std::system_error>([&] { open_file(files, path, write_flag | overwrite, "uncompressed", 2); });
    assert(fs::file_size(path) == 6 && !fs::exists(path + ".duckdb_extension"));
}

void directories(void *files, void *local, Path dir, Path file) {
    auto single = method<CreateDirectory>(files, 18);
    auto extended = method<CreateExtended>(files, 19);
    auto recursive = method<CreateDirectory>(local, 20);
    auto path = dir + "/new";
    fails([&] { single(files, path + "/child", nullptr); });
    fails([&] { single(files, file, nullptr); });
    fails([&] { recursive(local, file + "/child", nullptr); });
    fails([&] { single(files, path + '\0' + "tail", nullptr); });
    fails([&] { recursive(local, "file://remote" + path, nullptr); });
    fails([&] { recursive(local, "s3://bucket/prefix", nullptr); });
    fails([&] { extended(files, path, 2, nullptr); });
    assert(!fs::exists(path));
    single(files, "file://localhost" + path, nullptr);
    assert(fs::is_directory(path));
    single(files, path, nullptr);
    assert(!extended(files, path, 0, nullptr));
    assert(extended(files, path + "/one", 0, nullptr));
    assert(extended(files, path + "/unused/../two/three/", 1, nullptr));
    assert(!extended(files, path + "/two/three", 1, nullptr));
    assert(!fs::exists(path + "/unused") && fs::is_directory(path + "/two/three"));
    fs::remove(path + "/two/three");
    fs::remove(path + "/two");
    fs::remove(path + "/one");
    recursive(local, "file://" + path + "/child/leaf/", nullptr);
    recursive(local, path + "/child/leaf", nullptr);
    assert(fs::is_directory(path + "/child/leaf"));
    fs::remove(path + "/child/leaf");
    fs::remove(path + "/child");
    fs::remove(path);
}

void abort_writes(void *files, Path existing) {
    auto abort_write = method<void (*)(void *, FileHandle &)>(files, 31);
    auto writer = open_file(files, existing, write_flag | create);
    abort_write(files, *writer);
    assert(!has_descriptor(existing) && fs::file_size(existing) == 6);

    auto path = existing + ".partial";
    writer = open_file(files, path, write_flag | create | exclusive);
    assert(!open_file(files, path, write_flag | create | exclusive | exists_ok));
    abort_write(files, *writer);
    assert(!has_descriptor(path) && !fs::exists(path));

    // A new file at the same name must survive abort of the original writer.
    writer = open_file(files, path, write_flag | create | exclusive);
    fs::remove(path);
    std::ofstream(path) << "replacement";
    abort_write(files, *writer);
    assert(fs::file_size(path) == 11);
    fs::remove(path);
}

struct Provider : FileSystem {
    int &destroyed;
    std::vector<uint8_t> modes;
    explicit Provider(int &count) : destroyed(count) {}
    ~Provider() override { ++destroyed; }
    std::string GetName() const override { return "fixture"; }
    bool CanHandleFile(Path path) override { return path == "fixture://test"; }
    bool FileExists(Path path, void *opener) override {
        assert(opener && path == "fixture://test");
        return true;
    }
    bool CreateDirectoryExtended(Path path, const uint8_t &mode, void *opener) override {
        assert(opener && path == "fixture://test");
        modes.push_back(mode);
        return mode == 1;
    }
};

struct Route : FileSystem {
    std::string name, backing;
    bool manual;
    int opens = 0;
    Route(Path name, Path backing, bool manual) : name(name), backing(backing), manual(manual) {}
    std::string GetName() const override { return name; }
    bool IsManuallySet() override { return manual; }
    bool CanHandleFile(Path path) override { return path.rfind("route://", 0) == 0; }
    Handle OpenFileExtended(const OpenFileInfo &, FileFlags flags, void *opener) override {
        ++opens;
        assert(opener && flags.compression == "uncompressed");
        auto result = file_io::open(this, backing, flags);
        result->track_io = true; // default for a package-owned handle
        return result;
    }
};

struct Codec : CompressionFileSystem {
    int opens = 0;
    void *client = nullptr;
    std::string GetCompressionType() override { return "fixture"; }
    std::string GetName() const override { return "FixtureCodec"; }
    bool CanHandleFile(Path path) override { return path == "route://host/data.fixture"; }
    Handle OpenCompressedFile(void *query, Handle input, bool writing) override {
        assert(input && input->flags.compression == "uncompressed" && !writing);
        assert(!input->track_io);
        client = query;
        ++opens;
        input->fs = this;
        input->track_io = true;
        return input;
    }
};

void routing(void *root, void *files, void *client_files, void *client, Path path) {
    auto add = [&](Path name, bool manual) {
        auto provider = std::make_unique<Route>(name, path, manual);
        auto *installed = provider.get();
        method<void (*)(void *, Subsystem)>(root, 37)(root, std::move(provider));
        return installed;
    };
    auto extract = method<Subsystem (*)(void *, Path)>(root, 40);
    auto remove = method<void (*)(void *, Path)>(root, 39);
    auto size = method<int64_t (*)(void *, FileHandle &)>(files, 9);

    // The last automatic match wins. A manual match takes precedence immediately.
    auto *first = add("first", false);
    auto *second = add("second", false);
    auto file = open_file(files, "route://host/data", read_flag);
    assert(file->fs == second && !file->track_io && !first->opens);
    fails([&] { extract(root, "second"); });
    remove(root, "second");
    assert(!extract(root, "second") && size(files, *file) == 6);
    file.reset();
    auto *manual = add("manual", true);
    add("other", true);
    add("last", false);
    file = open_file(client_files, "route://host/data", read_flag);
    assert(file->fs == manual && manual->opens == 1);
    file.reset();

    // Missing codecs must fail before a provider can open or truncate the file.
    fails([&] { open_file(files, "route://host/data", read_flag, "fixture"); });
    fails([&] { open_file(files, "route://host/data.Gz.tmp", read_flag, "auto_detect"); });
    assert(manual->opens == 1);
    auto codec = std::make_unique<Codec>();
    auto *installed = codec.get();
    using Register = void (*)(void *, std::unique_ptr<CompressionFileSystem>);
    method<Register>(root, 38)(root, std::move(codec));
    assert(!extract(root, "FixtureCodec"));
    auto decoded = open_file(client_files, "route://Host/Data.FiXTURE.TMP", read_flag, "auto_detect");
    assert(decoded->fs == installed && !decoded->track_io);
    assert(installed->opens == 1 && installed->client == client);
    assert(!extract(root, "FixtureCodec") && size(files, *decoded) == 6);
    constexpr uint64_t multi_client = 1u << 11;
    assert(open_file(client_files, path, read_flag | multi_client, "fixture"));
    assert(installed->opens == 2 && !installed->client);
    assert(open_file(files, path, read_flag, "fixture"));
    assert(installed->opens == 3 && !installed->client);
}

void codec_only(bool patch) {
    Module module;
    module.name = "codec_test";
    module.version = patch ? "v2.0.1" : "v2.0.0";
    load_catalog(module, [](void *) {});
    auto root = std::static_pointer_cast<FileSystem>(module.files);
    root->RegisterCompressionFilesystem(std::make_unique<Codec>());
    assert(root->ListSubSystems().empty());
    publish_filesystem(module);
    auto &fn = module.functions.back();
    assert(fn->desc.kind == IB_HOOK && fn->name == "file_codec");
    auto &hook = *static_cast<Hook *>(fn->data.get());
    assert(hook("probe_read", "route://HOST/Data.FIXTURE.tmp", "auto_detect") == "fixture/FixtureCodec");
    assert(hook("probe_write", "unrelated", "fixture") == "fixture/FixtureCodec");
    assert(!hook("probe_read", "data.bz2", "auto_detect"));
    assert(!hook("probe_write", "data.gz", "gzip"));
    assert(!hook("probe_read", "route://host/data.fixture", "uncompressed"));
    fails([&] { hook("decode/other", "fixture", "00"); });
    fails([&] { hook("decode/FixtureCodec", "fixture", "gg"); });
    root->SetDisabledFileSystems({"FixtureCodec"});
    fails([&] { hook("probe_read", "data", "fixture"); });
    fails([&] { hook("encode/FixtureCodec", "fixture", "00"); });
}

struct ShortIO final : Route {
    using Route::Route;
    int64_t Read(FileHandle &file, void *data, int64_t size) override {
        return file_io::read(file, data, std::min<int64_t>(size, 2));
    }
    int64_t Write(FileHandle &file, void *data, int64_t size) override {
        return file_io::write(file, data, std::min<int64_t>(size, 2));
    }
};

void streams(bool patch, Path dir) {
    Module module;
    module.name = "stream_test";
    module.version = patch ? "v2.0.1" : "v2.0.0";
    load_catalog(module, [](void *) {});
    auto root = std::static_pointer_cast<FileSystem>(module.files);
    auto path = dir + "/stream";
    auto provider = std::make_unique<ShortIO>("stream", path, true);
    auto installed = provider.get();
    root->RegisterSubSystem(std::move(provider));
    publish_filesystem(module);
    auto &fn = module.functions.back();
    assert(fn->desc.kind == IB_HOOK && fn->name == "filesystem");
    auto &hook = *static_cast<Hook *>(fn->data.get());
    const char *access = "ICEBLOOD_EXTENSION_FILESYSTEM_PATHS";
    unsetenv(access);
    assert(!hook("find", path, "") && !hook("find", "s3://bucket/path", ""));
    fails([&] { hook("find", "route://test", ""); });
    fails([&] { hook("write/stream", "route://test", "00"); });
    assert(!installed->opens && !fs::exists(path));
    setenv(access, "route://test\nroute://test2", 1);
    assert(hook("find", "route://test", "") == "stream");
    fails([&] { hook("find", "route://tes", ""); });
    fails([&] { hook("find", "route://test\nroute://test2", ""); });
    fails([&] { hook("write/other", "route://test", "00"); });
    fails([&] { hook("write/stream", "route://test", "gg"); });
    assert(!installed->opens && !fs::exists(path));
    assert(hook("write/stream", "route://test2", "6100ff0102") == "");
    assert(installed->opens == 1 && !has_descriptor(path));
    assert(hook("read/stream", "route://test", "") == "6100ff0102");
    assert(installed->opens == 2 && !has_descriptor(path));
    auto info = hook("info/stream", "route://test", "");
    assert(info && info->find("5:") == 0 && info->substr(info->rfind(':')) == ":6100ff0102");
    root->SetDisabledFileSystems({"stream"});
    fails([&] { hook("read/stream", "route://test", ""); });
    assert(installed->opens == 3);
    unsetenv(access);
    fs::remove(path);
}

void check(bool patch, Path dir) {
    int destroyed = 0;
    {
        Module module;
        module.name = "filesystem_test";
        module.version = patch ? "v2.0.1" : "v2.0.0";
        load_catalog(module, [](void *) {});
        auto *root = module.files.get();
        auto *files = at<void *>(module.db, patch ? 1864 : 1808);
        auto *local = at<void *>(module.db, patch ? 1872 : 1816);
        assert(root && files && local);
        auto path = dir + "/a.txt";
        write_file(files, path);
        errors(files, path);
        abort_writes(files, path);
        Context context(module);
        auto *client_data = at<void *>(context.client(), patch ? 576 : 552);
        auto *client_files = at<void *>(client_data, 144);
        assert(client_files);
        read_file(client_files, path, patch);
        paths(files, dir, path, patch);
        directories(files, local, dir, path);
        assert(method<Exists>(local, 25)(local, path, nullptr));

        // A provider is installed on DBConfig, then reached through the database's opener.
        auto add = method<void (*)(void *, Subsystem)>(root, 37);
        auto extract = method<Subsystem (*)(void *, Path)>(root, 40);
        add(root, std::make_unique<Provider>(destroyed));
        assert(method<Exists>(files, 25)(files, "fixture://test", nullptr));
        assert(method<Exists>(client_files, 25)(client_files, "fixture://test", nullptr));
        method<CreateDirectory>(files, 18)(files, "fixture://test", nullptr);
        method<CreateDirectory>(client_files, 20)(client_files, "fixture://test", nullptr);
        assert(method<CreateExtended>(files, 19)(files, "fixture://test", 1, nullptr));
        auto owned = extract(root, "fixture");
        assert(owned && !extract(root, "fixture") && destroyed == 0);
        assert(static_cast<Provider *>(owned.get())->modes == std::vector<uint8_t>({0, 1, 1}));
        owned.reset();
        assert(destroyed == 1);
        add(root, std::make_unique<Provider>(destroyed));
        method<void (*)(void *, Path)>(root, 39)(root, "fixture");
        // Unregistration hides the provider but preserves pointers on open handles.
        assert(!extract(root, "fixture") && destroyed == 1);
        add(root, std::make_unique<Provider>(destroyed));
        auto disable = method<void (*)(void *, const std::vector<std::string> &)>(root, 54);
        disable(root, {"fixture"});
        assert(method<bool (*)(void *, Path)>(files, 55)(files, "fixture"));
        assert(method<bool (*)(void *, Path)>(files, 56)(files, "fixture://test"));
        fails([&] { method<Exists>(client_files, 25)(client_files, "fixture://test", nullptr); });
        fails([&] { method<CreateDirectory>(client_files, 18)(client_files, "fixture://test", nullptr); });
        assert(!extract(root, "fixture"));
        fails([&] { disable(root, {}); });

        routing(root, files, client_files, context.client(), path);
        search_paths(module, context.client(), client_files, dir, patch);
        disable(root, {"fixture", "LocalFileSystem"});
        fails([&] { method<CreateDirectory>(local, 20)(local, dir + "/disabled/leaf", nullptr); });
        assert(!fs::exists(dir + "/disabled"));
    }
    assert(destroyed == 3);
    fs::remove(dir + "/a.txt");
}
}

int main() {
    std::string dir = fs::absolute(fs::temp_directory_path()) / "iceblood-files-XXXXXX";
    if (!mkdtemp(dir.data())) return 1;
    fs::create_directory(dir + "/sub");
    std::ofstream(dir + "/sub/b.txt") << "b";
    std::ofstream(dir + "/sub/ü.csv") << "c";
    fs::create_symlink("../absent", dir + "/sub/link");
    check(false, dir);
    check(true, dir);
    codec_only(false);
    codec_only(true);
    streams(false, dir);
    streams(true, dir);
    fs::remove(dir + "/sub/link");
    fs::remove(dir + "/sub/ü.csv");
    fs::remove(dir + "/sub/b.txt");
    fs::remove(dir + "/sub");
    fs::remove(dir);
}
