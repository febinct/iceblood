#pragma once
#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ibcpp::crs {
// DuckDB 2.0 CoordinateReferenceSystem. A complete definition can carry a
// short identifier. Never substitute that identifier for the descriptor.
struct Definition {
    uint8_t kind;
    std::string definition, identifier;
};
static_assert(sizeof(Definition) == 72 && offsetof(Definition, definition) == 8);

// The descriptor is bounded to 4095 bytes. Read just the syntax needed to
// identify the CRS and keep nested datum/axis IDs separate from the CRS ID.
class Reader {
    struct Invalid {};
public:
    struct Node {
        enum Kind { String, Number, Keyword, Object, Array, Literal } kind;
        std::string value, key;
        std::vector<Node> children;

        const Node *member(std::string_view name, Kind expected) const {
            for (auto &child : children)
                if (child.key == name && child.kind == expected) return &child;
            return nullptr;
        }
    };

private:
    const std::string &definition;
    std::string_view input;
    size_t remaining = 262144;
    bool json;
    static bool digit(char c) { return c >= '0' && c <= '9'; }
    static bool alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
    static std::string lower(std::string s) {
        for (auto &c : s) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        return s;
    }
    char peek() const { return input.empty() ? 0 : input.front(); }
    char pop() {
        if (input.empty()) throw Invalid{};
        char c = input.front();
        input.remove_prefix(1);
        return c;
    }
    bool take(char c) {
        if (peek() != c) return false;
        input.remove_prefix(1);
        return true;
    }
    void space() {
        while (peek() == ' ' || peek() == '\t' || peek() == '\n' || peek() == '\r') pop();
    }
    uint32_t hex() {
        uint32_t code = 0;
        for (int i = 0; i < 4; ++i) {
            char c = pop();
            if (c >= 'A' && c <= 'F') c += 'a' - 'A';
            if (!digit(c) && !(c >= 'a' && c <= 'f')) throw Invalid{};
            code = 16 * code + (digit(c) ? c - '0' : c - 'a' + 10);
        }
        return code;
    }
    void unicode(std::string &out) {
        uint32_t cp = hex();
        if (cp >= 0xd800 && cp <= 0xdfff) {
            if (cp > 0xdbff || !take('\\') || !take('u')) throw Invalid{};
            auto low = hex();
            if (low < 0xdc00 || low > 0xdfff) throw Invalid{};
            cp = 0x10000 + ((cp - 0xd800) << 10) + low - 0xdc00;
        }
        if (cp < 128) { out += char(cp); return; }
        int n = cp < 0x800 ? 1 : cp < 0x10000 ? 2 : 3;
        out += char((n == 1 ? 0xc0 : n == 2 ? 0xe0 : 0xf0) | (cp >> (6 * n)));
        while (n--) out += char(0x80 | ((cp >> (6 * n)) & 63));
    }
    std::string quoted() {
        if (!take('"')) throw Invalid{};
        std::string out;
        for (;;) {
            char c = pop();
            if (c == '"') {
                if (json || !take('"')) return out;
            } else if (json && c == '\\') {
                c = pop();
                if (c == 'u') { unicode(out); continue; }
                auto i = std::string_view("\"\\/bfnrt").find(c);
                if (i == std::string_view::npos) throw Invalid{};
                c = "\"\\/\b\f\n\r\t"[i];
            } else if (json && static_cast<unsigned char>(c) < 32) throw Invalid{};
            out += c;
        }
    }
    void digits() {
        if (!digit(peek())) throw Invalid{};
        while (digit(peek())) pop();
    }
    std::string number() {
        auto before = input;
        take('-');
        if (!json || !take('0')) digits();
        if (take('.')) digits();
        if (take('e') || take('E')) {
            if (!take('-')) take('+');
            digits();
        }
        return std::string(before.substr(0, before.size() - input.size()));
    }
    Node node(unsigned depth) {
        if (depth > 64 || !remaining) throw Invalid{};
        --remaining;
        space();
        Node result{};
        char end;
        if (peek() == '"') {
            result.kind = Node::String;
            result.value = quoted();
            return result;
        }
        if (json && take('{')) {
            result.kind = Node::Object;
            end = '}';
        } else if (json && take('[')) {
            result.kind = Node::Array;
            end = ']';
        } else if (alpha(peek()) || peek() == '_') {
            while (alpha(peek()) || digit(peek()) || peek() == '_') result.value += pop();
            if (json) {
                if (result.value != "null" && result.value != "true" && result.value != "false") throw Invalid{};
                result.kind = Node::Literal;
                return result;
            }
            result.kind = Node::Keyword;
            result.value = lower(std::move(result.value));
            space();
            if (take('[')) end = ']';
            else if (take('(')) end = ')';
            else return result;
        } else {
            result.kind = Node::Number;
            result.value = number();
            return result;
        }
        space();
        if (!take(end)) {
            do {
                std::string key;
                if (result.kind == Node::Object) {
                    space();
                    key = quoted();
                    space();
                    if (!take(':')) throw Invalid{};
                }
                auto child = node(depth + 1);
                child.key = std::move(key);
                result.children.push_back(std::move(child));
                space();
            } while (take(','));
            if (!take(end)) throw Invalid{};
        }
        return result;
    }
    static std::string projjson(const Node &root) {
        auto type = root.member("type", Node::String);
        if (!type) throw Invalid{};
        auto key = lower(type->value);
        constexpr std::string_view kinds[] = {"geographiccrs", "geodeticcrs", "projectedcrs", "compoundcrs",
            "boundcrs", "verticalcrs", "engineeringcrs", "temporalcrs", "parametriccrs"};
        if (std::find(std::begin(kinds), std::end(kinds), key) == std::end(kinds)) throw Invalid{};
        auto target = key == "boundcrs" ? root.member("transformation", Node::Object) : &root;
        if (!target) throw Invalid{};
        if (auto id = target->member("id", Node::Object)) {
            if (auto auth = id->member("authority", Node::String)) {
                if (auto code = id->member("code", Node::String)) return auth->value + ":" + code->value;
                if (auto code = id->member("code", Node::Number)) {
                    if (code->value.find_first_of("eE.") == std::string::npos) return auth->value + ":" + code->value;
                }
                return auth->value;
            }
        }
        auto name = target->member("name", Node::String);
        return name ? name->value : "";
    }
    static std::string wkt(const Node &root) {
        constexpr std::string_view kinds[] = {"boundcrs", "compoundcrs", "engcrs", "engineeringcrs", "geodcrs",
            "geodeticcrs", "geogcrs", "geographiccrs", "parametriccrs", "projcrs", "projectedcrs",
            "timecrs", "vertcrs", "verticalcrs"};
        if (root.kind != Node::Keyword || std::find(std::begin(kinds), std::end(kinds), root.value) == std::end(kinds))
            throw Invalid{};
        const Node *target = &root;
        if (root.value == "boundcrs") {
            if (root.children.size() < 3 || root.children[2].kind != Node::Keyword) throw Invalid{};
            target = &root.children[2];
        }
        if (target->children.empty() || target->children[0].kind != Node::String) throw Invalid{};
        for (auto &part : target->children) {
            if (part.kind != Node::Keyword || part.value != "id" || part.children.size() < 2) continue;
            auto &auth = part.children[0], &code = part.children[1];
            if (auth.kind != Node::String) continue;
            if (code.kind == Node::String) return auth.value + ":" + code.value;
            if (code.kind == Node::Number) {
                double n;
                auto number = std::from_chars(code.value.data(), code.value.data() + code.value.size(), n);
                if (number.ec == std::errc{} && n >= 0 && n < 0x1p64)
                    return auth.value + ":" + std::to_string(static_cast<uint64_t>(n));
            }
        }
        return target->children[0].value;
    }
public:
    explicit Reader(const std::string &text) : definition(text), input(text), json(false) {}
    Node read_json() {
        json = true;
        try {
            auto result = node(0);
            space();
            if (input.empty()) return result;
        } catch (const Invalid &) {}
        throw std::runtime_error("invalid or oversized C++ VARIANT JSON");
    }
    Definition read() {
        space();
        auto text = input.substr(0, input.find_last_not_of(" \t\r\n") + 1);
        if (text.empty()) return {0, {}, {}};
        auto colon = text.find(':');
        if (colon != std::string_view::npos && std::all_of(text.begin(), text.begin() + colon, alpha) &&
            std::all_of(text.begin() + colon + 1, text.end(), [](char c) { return alpha(c) || digit(c); }))
            return {2, definition, {}};
        json = peek() == '{';
        try {
            auto root = node(0);
            space();
            if (input.empty()) return {uint8_t(json ? 3 : 4), definition, json ? projjson(root) : wkt(root)};
        } catch (const Invalid &) {
            // A user-defined SRID can be arbitrary text, including braces.
        }
        return {1, definition, {}};
    }
};
}
