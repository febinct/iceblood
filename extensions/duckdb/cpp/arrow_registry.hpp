#pragma once
#include "types.hpp"
#include <mutex>
#include <unordered_map>

namespace ibcpp {
// DBConfig::{Has,Get,Register}ArrowExtension execute inside the package.
// Even probing an unregistered type inserts an empty vector. Own both indexes
// and release shared type data while the package code is still mapped.
class ArrowRegistry {
    struct Metadata {
        std::string name, vendor, type, format;
        bool operator==(const Metadata &m) const {
            return name == m.name && vendor == m.vendor && type == m.type;
        }
    };
    struct Type {
        std::string alias;
        uint8_t id;
        bool operator==(const Type &t) const { return id == t.id && alias == t.alias; }
    };

    struct StringInfo {
        virtual ~StringInfo() = default;
        uint8_t kind = 3, size = 0;
        uint64_t fixed = 0;
    };
    struct ArrowType {
        std::shared_ptr<void> extension;
        LogicalType type;
        std::unique_ptr<ArrowType> dictionary;
        bool run_end = false;
        std::unique_ptr<StringInfo> info = std::make_unique<StringInfo>();
        std::string error;
        bool unsupported = false;
    };
    static_assert(sizeof(StringInfo) == 24 && sizeof(ArrowType) == 88);

    // Incoming WKB is unvalidated. Keep the physical BLOB for SQL's
    // ST_GeomFromWKB, including the package's offset width or binary view.
    static std::unique_ptr<ArrowType> binary(void *, const void *schema, const void *) {
        std::string format = at<const char *>(schema);
        auto result = std::make_unique<ArrowType>();
        result->type = make_type(Module{}, IB_BLOB);
        if (format == "Z") result->info->size = 2;
        else if (format == "vz") result->info->size = 3;
        else if (format != "z") throw std::runtime_error("unsupported GeoArrow WKB storage");
        return result;
    }

    struct Extension {
        void *populate_schema;
        decltype(&binary) get_type;
        Metadata metadata;
        std::shared_ptr<void> data;
    };
    struct Data {
        void *from_arrow, *to_arrow;
        LogicalType logical, storage;
    };
    // Only the initial GEOMETRY and geoarrow.wkb keys are inserted here.
    // Both 2.0 ABIs use these values for xor(hash(60::utinyint), hash(''))
    // and hash('geoarrow.wkb'). All subsequent operations use the package's
    // own hashers. noexcept selects the same non-caching libstdc++ nodes.
    struct InitialHash {
        size_t operator()(const Type &) const noexcept { return UINT64_C(14005978183522990695); }
        size_t operator()(const Metadata &) const noexcept { return UINT64_C(3160150403026635739); }
    };
    static_assert(sizeof(Metadata) == 128 && sizeof(Extension) == 160 && sizeof(Type) == 40 && sizeof(Data) == 32);
    std::mutex lock;
    std::unordered_map<Metadata, Extension, InitialHash> extensions;
    std::unordered_map<Type, std::vector<Metadata>, InitialHash> by_type;

public:
    ArrowRegistry() {
        // The adapter supplies normalized WKB. The Arrow binary appender
        // consumes the same string lanes directly, without a conversion.
        Module m;
        auto geometry = make_type(m, m.shape(IB_GEOMETRY, {{"", IB_BLOB}}));
        auto data = std::make_shared<Data>(Data{nullptr, nullptr, geometry, make_type(m, IB_BLOB)});
        Metadata key{"geoarrow.wkb", "", "", "z"};
        extensions.emplace(key, Extension{nullptr, binary, key, data});
        by_type.emplace(Type{"", geometry.id()}, std::vector<Metadata>{key});
    }
};
static_assert(sizeof(ArrowRegistry) == 160);
}
