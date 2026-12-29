// Package-owned code calls nonvirtual methods on three database registries.
// Access the containers at their public ABI offsets as the package does.
#include "catalog.hpp"
#include "types.hpp"
#include <cassert>
#include <atomic>

using namespace ibcpp;
namespace {
struct Type {
    std::string name, kind, create, status, destroy, resolve, list, origin, path;
};
struct Resource {
    std::string name, type;
    Value handle;
    std::string uri, attached_type, deleter;
    Value payload;
};
struct Buffer {
    uint64_t pos, size;
    bool last;
    std::unique_ptr<char[]> data;
    uint64_t capacity;

    explicit Buffer(std::string bytes, bool last = true)
        : pos(0), size(bytes.size()), last(last), data(new char[size]), capacity(size) {
        std::memcpy(data.get(), bytes.data(), size);
    }
};
struct Encoding {
    const char *map;
    size_t count;
    std::string name;
    void (*decode)(Buffer &, char *, uint64_t &, uint64_t, char *, uint64_t &, Encoding *);
    uint64_t output, input;
};

template<class T> T &entries(void *db, size_t offset) {
    auto *registry = at<void *>(db, offset);
    assert(registry);
    return at<T>(registry, 48);
}

void translate(Buffer &in, char *out, uint64_t &pos, uint64_t cap, char *, uint64_t &, Encoding *encoding) {
    while (pos < cap && in.pos < in.size) {
        unsigned char c = in.data[in.pos++];
        assert(c < encoding->count);
        out[pos++] = encoding->map[c];
    }
}

template<bool patch> void install(void *loader) {
    auto db = at<void *>(loader);
    auto &types = entries<std::vector<Type>>(db, patch ? 1720 : 1664);
    auto &instances = entries<std::vector<Resource>>(db, patch ? 1728 : 1672);
    auto &encodings = entries<Names<Encoding>>(db, patch ? 1616 : 1560);
    assert(types.empty() && instances.empty() && encodings.size() == 3);
    types.push_back({"test", "catalog", "create_fixture", {}, "destroy_fixture", {}, {}, "extension", "db.main"});
    Value handle;
    handle.type = make_type(Module{}, IB_VARCHAR);
    handle.set_bytes("test resource handle");
    instances.push_back({"sample", types.back().name, handle, "local", "demo", types.back().destroy, handle});
    assert(encodings.emplace("map", Encoding{"abc", 3, "map", translate, 1, 1}).second);
    assert(!encodings.emplace("MAP", encodings.at("UTF-8")).second);
}

std::string convert(Encoding &encoding, Buffer &input, uint64_t capacity = 8) {
    char output[8], suffix[3];
    uint64_t pos = 0, pending = 0;
    encoding.decode(input, output, pos, capacity, suffix, pending, &encoding);
    assert(pos <= capacity && pending <= sizeof(suffix));
    if (pending) assert(pos == capacity);
    return std::string(output, pos) + std::string(suffix, pending);
}

void reject(Encoding &encoding, std::string bytes) {
    Buffer in(bytes);
    try {
        convert(encoding, in);
        assert(false);
    } catch (const std::runtime_error &) {
        assert(in.pos == 0);
    }
}

struct Handle {
    std::shared_ptr<void> block;
    void *node;
};
using Allocate = Handle (*)(void *, uint8_t, uint64_t, bool);
using Unpin = void (*)(void *, std::shared_ptr<void> &);
using Bytes = uint64_t (*)(void *);
template<class F> F method(void *obj, size_t slot) {
    return at<F>(at<void *>(obj), slot * sizeof(void *));
}

template<bool patch> void file_reads() {
    std::weak_ptr<void> manager;
    Handle read;
    {
        Module module;
        module.name = "files";
        module.version = patch ? "v2.0.1" : "v2.0.0";
        load_catalog(module, [](void *) {});
        auto &buffers = at<std::shared_ptr<void>>(module.db, patch ? 1696 : 1640);
        manager = buffers;
        auto db = buffers.get();
        auto allocate = method<Allocate>(db, 4);
        auto used = method<Bytes>(db, 13);
        auto limit = method<Bytes>(db, 14)(db);
        auto pool = method<void *(*)(void *)>(db, 36)(db);
        assert(at<std::shared_ptr<void>>(module.db, patch ? 1208 : 1152).get() == pool);
        assert(pool && method<Bytes>(pool, 2)(pool) == limit);
        assert(at<std::atomic<uint64_t>>(pool, 80) == limit);
        auto &extension_charge = at<std::atomic<int64_t>>(pool, 256 + 11 * 8);
        auto &file_charge = at<std::atomic<int64_t>>(pool, 256 + 13 * 8);
        auto &total = at<std::atomic<int64_t>>(pool, 256 + 16 * 8);
        assert(used(db) == 0 && !file_charge && !total);
        read = allocate(db, 13, 4097, true);
        auto memory = at<void *>(read.block.get(), 64);
        assert(at<void *>(memory, 16) == db && at<void *>(memory, 96) == read.node);
        at<std::atomic<uint8_t>>(memory, 128) = 2; // Uncached reads destroy the buffer on unpin.
        assert(used(db) == 8192 && at<uint64_t>(read.node, 24) >= 4097);
        auto data = at<char *>(read.node, 16);
        assert(reinterpret_cast<uintptr_t>(data) % 4096 == 0);
        std::memcpy(data + 4093, "PAR1", 4);
        auto rejects = [&](uint8_t tag, uint64_t size, bool disposable) {
            try {
                allocate(db, tag, size, disposable);
                assert(false);
            } catch (const std::runtime_error &) {
                assert(used(db) == 8192);
            }
        };
        // Package memory is reserved by byte, file buffers by page. Both
        // directions must honor the limit, and neither can refund the other.
        using Adjust = void (*)(void *, uint64_t);
        auto reserve = method<Adjust>(db, 24);
        auto release = method<Adjust>(db, 25);
        reserve(db, 0);
        release(db, 0);
        reserve(db, 582);
        reserve(db, 7);
        release(db, 1);
        assert(used(db) == 8780 && extension_charge == 588 && file_charge == 8192 && total == 8780);
        auto refuse = [&](Adjust adjust, uint64_t bytes) {
            try {
                adjust(db, bytes);
                assert(false);
            } catch (const std::runtime_error &) {
                assert(used(db) == 8780 && extension_charge == 588 && file_charge == 8192 && total == 8780);
            }
        };
        refuse(release, 589);
        refuse(reserve, limit - 8779);
        refuse(reserve, UINT64_MAX);
        reserve(db, limit - 8780);
        assert(used(db) == limit && total == static_cast<int64_t>(limit));
        try {
            allocate(db, 13, 1, true);
            assert(false);
        } catch (const std::runtime_error &) {
            assert(used(db) == limit && file_charge == 8192);
        }
        release(db, limit - 8192);
        assert(used(db) == 8192 && !extension_charge && total == 8192);
        rejects(13, 0, true);
        rejects(13, UINT64_MAX, true);
        rejects(13, limit - 4096, true); // The first read is still live.
        rejects(13, 1, false);
        rejects(0, 1, true);
        {
            auto another = allocate(db, 13, 1, true);
            assert(used(db) == 12288);
            // Even when a failed read drops its last reference before unpin,
            // the buffer must be freed and its charge returned.
        }
        assert(used(db) == 8192 && file_charge == 8192 && total == 8192);
    }
    assert(!manager.expired());
    auto memory = at<void *>(read.block.get(), 64);
    auto db = at<void *>(memory, 16);
    assert(std::memcmp(at<char *>(read.node, 16) + 4093, "PAR1", 4) == 0);
    auto retained = read.block;
    method<Unpin>(db, 12)(db, read.block);
    read.block.reset();
    assert(method<Bytes>(db, 13)(db) == 0 && !at<void *>(memory, 96));
    auto pool = method<void *(*)(void *)>(db, 36)(db);
    assert(!at<std::atomic<int64_t>>(pool, 256 + 13 * 8));
    assert(!at<std::atomic<int64_t>>(pool, 256 + 16 * 8));
    retained.reset();
    assert(manager.expired());
}

template<bool patch> void check(bool fail) {
    std::weak_ptr<void> retained;
    {
        Module m;
        m.name = "resources";
        m.version = patch ? "v2.0.1" : "v2.0.0";
        try {
            if (fail) load_catalog(m, [](void *loader) {
                install<patch>(loader);
                throw std::runtime_error("registration failed");
            });
            else load_catalog(m, install<patch>);
            assert(!fail);
        } catch (const std::runtime_error &e) {
            assert(fail && !std::strcmp(e.what(), "registration failed"));
        }
        auto &type = entries<std::vector<Type>>(m.db, patch ? 1720 : 1664).at(0);
        auto &resource = entries<std::vector<Resource>>(m.db, patch ? 1728 : 1672).at(0);
        assert(type.path == "db.main" && resource.type == type.name && resource.deleter == "destroy_fixture");
        assert(resource.handle.bytes() == "test resource handle" && resource.payload.bytes() == resource.handle.bytes());
        retained = resource.handle.info;
        assert(!retained.expired());
        if (!fail) {
            auto &map = entries<Names<Encoding>>(m.db, patch ? 1616 : 1560);
            Buffer bytes(std::string("\x02\x00\x01", 3));
            assert(convert(map.at("MaP"), bytes) == "cab");
            Buffer latin("A\xe9");
            auto &latin1 = map.at("LATIN-1");
            assert(convert(latin1, latin, 2) == "A\xc3\xa9" && latin.pos == 2);
            reject(latin1, "\x80");
            auto &wide = map.at("UTF-16");
            assert(wide.input == (patch ? 4 : 2) && wide.output == (patch ? 3 : 2));
            Buffer euro("\xac\x20", false);
            euro.size = 1;
            assert(convert(wide, euro).empty() && euro.pos == 0);
            euro.size = 2;
            assert(convert(wide, euro, 1) == "\xe2\x82\xac" && euro.pos == 2);
            reject(wide, "\xac");
            reject(wide, "\x01\xdc");
            reject(wide, "\x34\xd8\x01\x01");
            if (patch) {
                Buffer pair("\x34\xd8\x1e\xdd", false);
                pair.size = 2;
                assert(convert(wide, pair).empty() && pair.pos == 0);
                pair.size = 4;
                assert(convert(wide, pair, 1) == "\xf0\x9d\x84\x9e" && pair.pos == 4);
            } else reject(wide, "\x34\xd8\x1e\xdd");
        }
    }
    assert(retained.expired());
}
}

int main() {
    file_reads<false>();
    file_reads<true>();
    for (bool fail : {false, true}) {
        check<false>(fail);
        check<true>(fail);
    }
}
