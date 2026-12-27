#include "variant.hpp"
#include "crs.hpp"
#include <cmath>
#include <map>

namespace ibcpp {
namespace {
// A VARIANT row is four parallel fields. Links and offsets are relative to
// that row. Inside the data blob integers and floats are little-endian,
// string lengths and container bounds are unsigned variable-length words.
using Node = crs::Reader::Node;
using Values = std::vector<Value>;

void require(bool condition) {
    if (!condition) throw std::runtime_error("invalid or oversized C++ VARIANT");
}
Value integer(const LogicalType &type, uint32_t number) {
    Value value{type};
    value.data.lo = number;
    value.is_null = false;
    return value;
}
Value nested(const LogicalType &type, Values entries) {
    Value value{type};
    value.set_children(std::move(entries));
    return value;
}
Value bytes(const LogicalType &type, std::string data) {
    Value value{type};
    value.set_bytes(std::move(data));
    return value;
}

struct Builder {
    Values keys, links, values;
    std::string data;
    LogicalType key, link, value;

    explicit Builder(const LogicalType &type)
        : key(type.child(0).child()), link(type.child(1).child()), value(type.child(2).child()) {}

    void word(uint32_t number) {
        while (number >= 128) {
            data += char(128 | (number & 127));
            number >>= 7;
        }
        data += char(number);
    }
    template<class T> void number(const std::string &text) {
        T n{};
        auto end = text.data() + text.size();
        auto read = std::from_chars(text.data(), end, n);
        if (read.ec != std::errc{} || read.ptr != end)
            throw std::runtime_error("C++ VARIANT JSON number out of range");
        data.append(reinterpret_cast<const char *>(&n), sizeof(n));
    }
    void add(const Node &node) {
        auto header = [&](uint8_t tag) {
            values.push_back(nested(value, {integer(value.child(0), tag), integer(value.child(1), data.size())}));
        };
        if (node.kind == Node::Literal) {
            header(node.value == "true" ? 1 : node.value == "false" ? 2 : 0);
        } else if (node.kind == Node::Number) {
            if (node.value.find_first_of(".eE") != std::string::npos) {
                header(14);
                number<double>(node.value);
            } else if (node.value.front() == '-') {
                header(6);
                number<int64_t>(node.value);
            } else {
                header(11);
                number<uint64_t>(node.value);
            }
        } else if (node.kind == Node::String) {
            header(16);
            word(node.value.size());
            data += node.value;
        } else {
            bool object = node.kind == Node::Object;
            header(object ? 29 : 30);
            // Sort object keys and keep the last occurrence of duplicate keys.
            std::map<std::string_view, const Node *> members;
            if (object) for (auto &child : node.children) members[child.key] = &child;
            size_t count = object ? members.size() : node.children.size();
            word(count);
            if (!count) return;
            auto slot = links.size();
            word(slot);
            links.resize(slot + count);
            auto child = [&](const Node &item) {
                Value index{link.child(0)};
                if (object) {
                    index = integer(index.type, keys.size());
                    keys.push_back(bytes(key, item.key));
                }
                links[slot++] = nested(link, {index, integer(link.child(1), values.size())});
                add(item);
            };
            if (object) {
                for (auto &entry : members) child(*entry.second);
            } else {
                for (auto &entry : node.children) child(entry);
            }
        }
    }
};

struct Writer {
    const Values &keys, &links, &values;
    const std::string &data;
    std::string out;
    std::vector<bool> visited;

    explicit Writer(const Values &row)
        : keys(row.at(0).children()), links(row.at(1).children()), values(row.at(2).children()),
          data(row.at(3).bytes()), visited(values.size()) {}

    template<class T> T read(size_t &pos) const {
        require(pos <= data.size() && sizeof(T) <= data.size() - pos);
        T number;
        std::memcpy(&number, data.data() + pos, sizeof(number));
        pos += sizeof(number);
        return number;
    }
    uint32_t word(size_t &pos) const {
        uint32_t n = 0;
        for (unsigned shift = 0; ; shift += 7) {
            auto byte = read<uint8_t>(pos);
            require(shift < 28 || byte <= 15);
            n |= uint32_t(byte & 127) << shift;
            if (byte < 128) return n;
        }
    }
    void string(std::string_view s) {
        constexpr char hex[] = "0123456789abcdef";
        out += '"';
        for (unsigned char c : s) {
            require(out.size() < variant_json_limit);
            if (c < 32) {
                out += "\\u00";
                out += hex[c >> 4];
                out += hex[c & 15];
            } else {
                if (c == '"' || c == '\\') out += '\\';
                out += char(c);
            }
        }
        out += '"';
    }
    template<class T> void real(T number) {
        if (!std::isfinite(number)) throw std::runtime_error("nonfinite C++ VARIANT cannot be JSON");
        char buf[64];
        auto result = std::to_chars(buf, buf + sizeof(buf), number);
        require(result.ec == std::errc{});
        std::string_view text(buf, result.ptr - buf);
        out += text;
        if (text.find_first_of(".eE") == std::string_view::npos) out += ".0";
    }
    void add(uint32_t index, unsigned depth) {
        require(depth <= 64 && index < values.size() && !visited[index] && out.size() <= variant_json_limit);
        visited[index] = true;
        auto &value = values[index].children();
        require(value.size() == 2 && !value[0].is_null && !value[1].is_null);
        auto tag = uint8_t(value[0].data.lo);
        size_t pos = uint32_t(value[1].data.lo);
        require(pos <= data.size());
        switch (tag) {
        case 0: out += "null"; return;
        case 1: out += "true"; return;
        case 2: out += "false"; return;
        case 3: out += std::to_string(read<int8_t>(pos)); return;
        case 4: out += std::to_string(read<int16_t>(pos)); return;
        case 5: out += std::to_string(read<int32_t>(pos)); return;
        case 6: out += std::to_string(read<int64_t>(pos)); return;
        case 8: out += std::to_string(read<uint8_t>(pos)); return;
        case 9: out += std::to_string(read<uint16_t>(pos)); return;
        case 10: out += std::to_string(read<uint32_t>(pos)); return;
        case 11: out += std::to_string(read<uint64_t>(pos)); return;
        case 13: real(read<float>(pos)); return;
        case 14: real(read<double>(pos)); return;
        case 16: {
            auto length = word(pos);
            require(length <= data.size() - pos);
            string(std::string_view(data).substr(pos, length));
            return;
        }
        case 29: case 30: break;
        default: throw std::runtime_error("C++ VARIANT type " + std::to_string(tag) + " cannot round-trip via JSON");
        }
        auto count = word(pos);
        size_t start = count ? word(pos) : 0;
        require(start <= links.size() && count <= links.size() - start);
        bool object = tag == 29;
        out += object ? '{' : '[';
        for (size_t i = 0; i < count; ++i) {
            if (i) out += ',';
            auto &pair = links[start + i].children();
            require(pair.size() == 2 && pair[0].is_null != object && !pair[1].is_null);
            if (object) {
                auto key = uint32_t(pair[0].data.lo);
                require(key < keys.size());
                string(keys[key].bytes());
                out += ':';
            }
            add(uint32_t(pair[1].data.lo), depth + 1);
        }
        out += object ? '}' : ']';
    }
};
}

Value decode_variant(const LogicalType &type, const std::string &json) {
    require(json.size() <= variant_json_limit);
    auto root = crs::Reader(json).read_json();
    if (root.kind == Node::Literal && root.value == "null") return Value{type};
    Builder builder(type);
    builder.add(root);
    return nested(type, {nested(type.child(0), std::move(builder.keys)),
                         nested(type.child(1), std::move(builder.links)),
                         nested(type.child(2), std::move(builder.values)),
                         bytes(type.child(3), std::move(builder.data))});
}

std::string encode_variant(const Value &value) {
    Writer writer(value.children());
    writer.add(0, 0);
    require(writer.out.size() <= variant_json_limit);
    return std::move(writer.out);
}
}
