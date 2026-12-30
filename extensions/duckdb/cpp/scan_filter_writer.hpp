#pragma once
#include "types.hpp"

// Airport serializes each pushed expression to its Flight endpoints
// request. Use the package's Serializer so that quoting and value encoding
// stay with its JSON writer. These virtual slots are shared by 2.0.x.
namespace ibcpp {
class ScanFilterWriter {
    void *writer;
    template<size_t slot, class... Args> void send(Args... args) {
        auto fn = at<void (*)(void *, Args...)>(at<void *>(writer), slot * sizeof(void *));
        fn(writer, args...);
    }
    void field(uint16_t id, const char *name) { send<2>(id, name); }
    void end() { send<3>(); }
    void begin(uint16_t id, const char *name) { field(id, name); send<6>(); }
    void finish() { send<7>(); end(); }
    void string(uint16_t id, const char *name, const std::string &value) {
        field(id, name);
        send<28, const std::string &>(value);
        end();
    }
    void number(uint16_t id, const char *name, uint64_t value) {
        field(id, name);
        send<21>(value);
        end();
    }
    void header(const char *kind, const char *op, const std::string &alias = {}) {
        string(100, "expression_class", kind);
        string(101, "type", op);
        string(102, "alias", alias);
        number(103, "query_location", UINT64_MAX);
    }
    static const char *label(uint64_t tag) {
        switch (tag) {
        case IB_BOOL: return "BOOLEAN";
        case IB_TINYINT: return "TINYINT";
        case IB_SMALLINT: return "SMALLINT";
        case IB_INTEGER: return "INTEGER";
        case IB_BIGINT: return "BIGINT";
        case IB_UTINYINT: return "UTINYINT";
        case IB_USMALLINT: return "USMALLINT";
        case IB_UINTEGER: return "UINTEGER";
        case IB_UBIGINT: return "UBIGINT";
        case IB_VARCHAR: return "VARCHAR";
        case IB_FLOAT: return "FLOAT";
        case IB_DOUBLE: return "DOUBLE";
        case IB_DATE: return "DATE";
        case IB_TIME: return "TIME";
        case IB_TIMESTAMP: return "TIMESTAMP";
        default: throw std::runtime_error("unsupported Flight predicate type");
        }
    }
    void type(const char *name, uint64_t tag) {
        begin(200, name);
        string(100, "id", label(tag));
        field(101, "type_info");
        send<12>();
        end();
        finish();
    }
public:
    void column(size_t index, const std::string &name, uint64_t tag) {
        header("BOUND_COLUMN_REF", "BOUND_COLUMN_REF", name);
        type("return_type", tag);
        begin(201, "binding");
        number(100, "table_index", 0);
        number(101, "column_index", index);
        finish();
        number(202, "depth", 0);
    }
    void constant(const Value &v, uint64_t tag) {
        header("BOUND_CONSTANT", "VALUE_CONSTANT");
        begin(200, "value");
        type("type", tag);
        field(101, "is_null");
        send<14>(false);
        end();
        field(102, "value");
        if (tag == IB_VARCHAR) send<28, const std::string &>(v.bytes());
        else if (tag == IB_BOOL) send<14>(v.data.lo != 0);
        else if (tag == IB_DOUBLE) send<26>(at<double>(&v.data));
        else if (tag == IB_FLOAT) send<25>(at<float>(&v.data));
        else if (tag == IB_UBIGINT || (tag >= IB_UTINYINT && tag <= IB_UINTEGER)) send<21>(v.data.lo);
        else send<22>(static_cast<int64_t>(v.data.lo));
        end();
        finish();
    }

    explicit ScanFilterWriter(void *serializer) : writer(serializer) {}
    template<class Column> void null_test(bool negated, const Column &ref) {
        header("BOUND_OPERATOR", negated ? "OPERATOR_IS_NOT_NULL" : "OPERATOR_IS_NULL");
        type("return_type", IB_BOOL);
        field(201, "children");
        send<8>(uint64_t(1));
        send<6>();
        ref.serialize(writer);
        send<7>();
        send<9>();
        end();
    }
};
}
