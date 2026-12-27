#pragma once
#include "aliases.hpp"
#include "constants.hpp"
#include "copy_rewrite.hpp"
#include <charconv>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <string_view>

namespace ibcpp::copy {
// Optional runtime codecs. Bound intermediate storage independently of
// the number of rows and keep compressed files private until close.
class LineOutput {
    std::ofstream file;
    std::string pending;
    void *library = nullptr;
    void *gzip = nullptr;
    int (*close_gzip)(void *) = nullptr;
    int (*write_gzip)(void *, const void *, unsigned) = nullptr;
    size_t (*bound)(size_t) = nullptr;
    size_t (*compress)(void *, size_t, const void *, size_t, int) = nullptr;
    unsigned (*failed)(size_t) = nullptr;

    template<class F> void load(F &fn, const char *name) {
        fn = library ? reinterpret_cast<F>(dlsym(library, name)) : nullptr;
        if (!fn) throw std::runtime_error(std::string("COPY compression requires ") + name);
    }
    void flush() {
        if (pending.empty()) return;
        if (gzip) {
            if (write_gzip(gzip, pending.data(), pending.size()) != int(pending.size()))
                throw std::runtime_error("cannot write compressed COPY rows");
        } else {
            // Concatenated Zstandard frames decompress in order.
            std::string out(bound(pending.size()), '\0');
            auto size = compress(out.data(), out.size(), pending.data(), pending.size(), 3);
            if (failed(size)) throw std::runtime_error("cannot compress COPY rows");
            file.write(out.data(), size);
        }
        pending.clear();
    }
public:
    ~LineOutput() {
        if (gzip) close_gzip(gzip);
        if (library) dlclose(library);
    }
    void open(const std::string &path, std::string codec) {
        if (codec == "auto" || codec == "auto_detect") {
            auto ext = type_key(std::filesystem::path(path).extension().string());
            codec = ext == ".gz" || ext == ".gzip" ? "gzip" : ext == ".zst" || ext == ".zstd" ? "zstd" : "none";
        }
        if (codec == "gzip") {
            library = dlopen("libz.so.1", RTLD_NOW | RTLD_LOCAL);
            void *(*start)(const char *, const char *);
            load(start, "gzopen");
            load(write_gzip, "gzwrite");
            load(close_gzip, "gzclose");
            gzip = start(path.c_str(), "wb");
            if (!gzip) throw std::runtime_error("cannot open compressed COPY file");
            return;
        }
        if (codec == "zstd") {
            library = dlopen("libzstd.so.1", RTLD_NOW | RTLD_LOCAL);
            load(bound, "ZSTD_compressBound");
            load(compress, "ZSTD_compress");
            load(failed, "ZSTD_isError");
        } else if (codec != "none" && codec != "uncompressed") {
            throw std::runtime_error("unsupported COPY compression " + codec);
        }
        file.exceptions(std::ios::badbit | std::ios::failbit);
        file.open(path, std::ios::binary);
    }
    void append(std::string_view text) {
        if (!library) {
            file.write(text.data(), text.size());
            return;
        }
        while (!text.empty()) {
            constexpr size_t block = 256 * 1024;
            auto n = std::min(text.size(), block - pending.size());
            pending.append(text.data(), n);
            text.remove_prefix(n);
            if (pending.size() == block) flush();
        }
    }
    void close() {
        flush();
        if (!gzip) file.close();
        else if (close_gzip(std::exchange(gzip, nullptr)))
            throw std::runtime_error("cannot close compressed COPY file");
    }
};

// Equivalent of MIINT's public GFF3 line projection over the supplied
// columns. This plan generates one version row even for an empty input.
class Gff final : public Stream {
    LineOutput output;
    const Types &types;
    std::vector<size_t> fields;
    uint64_t row = 0;

    [[noreturn]] void error(const std::string &why) const {
        throw std::runtime_error("COPY FORMAT GFF: " + why + " (row " + std::to_string(row) + ")");
    }
    static bool control(unsigned char c) { return c < 32 || c == 127; }
    std::string text(const Value &v, const std::string &name, bool first = false) const {
        if (v.is_null) error("NULL " + name);
        auto s = render_scalar(v);
        if (s.empty()) error("empty " + name);
        if (std::any_of(s.begin(), s.end(), control)) error(name + " has a control character");
        if (first && s.front() == '#') error(name + " starts with '#'");
        return s;
    }
    static bool integral(uint8_t id) {
        return (id >= 11 && id <= 14) || (id >= 28 && id <= 31) || id == 49 || id == 50;
    }
    static void encode(std::string &out, const std::string &s) {
        constexpr char hex[] = "0123456789ABCDEF";
        for (unsigned char c : s) {
            if (control(c) || c == '%' || c == ';' || c == '=' || c == '&' || c == ',') {
                out += '%';
                out += hex[c >> 4];
                out += hex[c & 15];
            } else out += char(c);
        }
    }
    std::string attributes(const Value &v) const {
        if (v.is_null) return ".";
        if (v.type.id() == 25) {
            auto &s = v.bytes();
            if (std::any_of(s.begin(), s.end(), control)) error("attributes text has a control character");
            return s.empty() ? "." : s;
        }
        if (v.type.id() != 102) error("attributes must be MAP(VARCHAR, VARCHAR) or VARCHAR");
        auto &entries = v.children();
        if (entries.empty()) return ".";
        std::string result;
        for (size_t i = 0; i < entries.size(); ++i) {
            auto &entry = entries[i].children();
            if (entry.size() != 2 || entry[0].is_null) error("invalid attributes map entry");
            auto key = render_scalar(entry[0]);
            if (entries.size() == 1 && key.empty() && entry[1].is_null) return ".";
            if (i) result += ';';
            encode(result, key);
            if (!entry[1].is_null) {
                result += '=';
                encode(result, render_scalar(entry[1]));
            }
        }
        return result;
    }
    std::string score(const Value &v) const {
        if (v.is_null) return ".";
        auto id = v.type.id();
        if (id == 23) return render_scalar(v);
        Value number{make_type(Module{}, IB_DOUBLE), false};
        double value;
        if (id == 22) value = at<float>(&v.data);
        else {
            if (!integral(id) && id != 21) error("score must be a number");
            auto s = render_scalar(v);
            auto end = s.data() + s.size();
            auto read = std::from_chars(s.data(), end, value);
            if (read.ec != std::errc{} || read.ptr != end) error("score must be a number");
        }
        std::memcpy(&number.data, &value, sizeof(value));
        return render_scalar(number);
    }
    std::string position(const Value &v, const std::string &name) const {
        if (!integral(v.type.id())) error(name + " must be an integer");
        auto s = render_scalar(v);
        if (v.is_null || s.front() == '-' || s == "0") error(name + " must be at least 1");
        if (v.type.id() == 49 && (v.data.hi >> 63)) error(name + " exceeds HUGEINT");
        return s;
    }
public:
    Gff(const Info &info, const Columns &names, const Types &types) : types(types) {
        std::string codec = "auto";
        for (auto &[key, values] : info.options) {
            const auto &v = values.at(0);
            if (v.type.id() != 25) throw std::runtime_error("expected text for COPY FORMAT GFF option " + key);
            if (type_key(key) == "compression") codec = type_key(v.bytes());
            else if (type_key(key) == "dialect") {
                if (type_key(v.bytes()) != "gff3") throw std::runtime_error("COPY FORMAT GFF supports only DIALECT 'gff3'");
            } else throw std::runtime_error("unsupported COPY FORMAT GFF option " + key);
        }
        Names<size_t> index;
        for (size_t i = 0; i < names.size(); ++i) index.emplace(names[i], i);
        for (std::string name : {"seqid", "source", "type", "position", "stop_position", "score", "strand", "phase", "attributes"}) {
            auto it = index.find(name);
            if (it == index.end()) throw std::runtime_error("COPY FORMAT GFF: the query has no " + name + " column");
            fields.push_back(it->second);
        }
        output.open(info.path, codec);
        output.append("##gff-version 3\n");
    }
    void write(ib_call &call) override {
        for (size_t i = 0; i < call.count; ++i) {
            ++row;
            auto get = [&](size_t k) { return make_value(types[fields[k]], call.args[fields[k]], i); };
            auto seqid = text(get(0), "seqid", true);
            auto source = text(get(1), "source");
            auto type = text(get(2), "type");
            auto start = position(get(3), "position");
            auto stop = position(get(4), "stop_position");
            if (stop.size() < start.size() || (stop.size() == start.size() && stop <= start))
                error("stop_position must be greater than position");
            // Convert the exclusive upper bound without narrowing a HUGEINT.
            size_t j = stop.size();
            while (stop[--j] == '0') stop[j] = '9';
            --stop[j];
            if (stop.front() == '0') stop.erase(0, 1);
            auto strand = get(6);
            auto sign = strand.is_null ? "." : render_scalar(strand);
            if (sign != "." && sign != "?" && sign != "+" && sign != "-") error("invalid strand");
            auto phase = get(7);
            if (!phase.is_null && !integral(phase.type.id())) error("phase must be an integer");
            auto frame = phase.is_null ? "." : render_scalar(phase);
            if (frame != "." && frame != "0" && frame != "1" && frame != "2") error("invalid phase");
            output.append(seqid + '\t' + source + '\t' + type + '\t' + start + '\t' + stop + '\t' +
                          score(get(5)) + '\t' + sign + '\t' + frame + '\t' + attributes(get(8)) + '\n');
        }
    }
    void finish() override { output.close(); }
};
}
