#include "paths.hpp"
#include "types.hpp"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <queue>
#include <stdexcept>
#include <string_view>

namespace ibcpp::paths {
namespace fs = std::filesystem;
namespace {
void check(const std::string &path) {
    if (path.find('\0') != std::string::npos) throw std::runtime_error("NUL byte in file path");
}

// FileOpener::TryGetCurrentSetting without a file argument occupies slot
// three in both packages. GLOBAL is zero, so the return value is not a bool.
std::string setting(void *opener, const std::string &key) {
    if (!opener) return {};
    using Lookup = uint8_t (*)(void *, const std::string &, Value &);
    auto lookup = at<Lookup>(at<void *>(opener), 3 * sizeof(void *));
    Value value;
    uint8_t scope = lookup(opener, key, value);
    if (scope == 3 || value.is_null) return {};
    if (scope > 1) throw std::runtime_error("unsupported scope for " + key);
    const auto &result = value.bytes();
    check(result);
    return result;
}

bool uri(const std::string &path) {
    auto n = path.find("://");
    return n != std::string::npos && n + 1 == path.find('/');
}

bool missing(std::error_code error) {
    return error == std::errc::no_such_file_or_directory || error == std::errc::not_a_directory ||
           error == std::errc::too_many_symbolic_link_levels;
}

fs::file_type type(const fs::path &path, bool follow = true) {
    std::error_code error;
    auto status = follow ? fs::status(path, error) : fs::symlink_status(path, error);
    if (missing(error)) return fs::file_type::not_found;
    if (error) throw fs::filesystem_error("stat", path, error);
    return status.type();
}

bool pipe(fs::file_type kind) {
    return kind == fs::file_type::fifo || kind == fs::file_type::character;
}

// Recursive wildcards must not descend through links. For ordinary listings
// follow the target to determine the is_directory argument to the callback.
template<class Visit>
bool entries(const fs::path &directory, bool recursive, Visit &&visit) {
    std::error_code error;
    fs::directory_iterator it(directory, error);
    if (missing(error)) return false;
    if (error) throw fs::filesystem_error("list directory", directory, error);
    for (const auto &entry : it) {
        auto kind = recursive ? entry.symlink_status().type() : type(entry.path());
        if (kind == fs::file_type::directory || kind == fs::file_type::regular)
            visit(entry.path().filename().string(), kind == fs::file_type::directory);
    }
    return true;
}

// 2.0.0 matched '?' and bracket expressions by byte. 2.0.1 matches
// one UTF-8 character, independent of the worker locale.
using View = std::string_view;

View take(View &text, bool legacy) {
    size_t n = 1;
    while (!legacy && n < text.size() && (text[n] & 0xc0) == 0x80) ++n;
    View first = text.substr(0, n);
    text.remove_prefix(n);
    return first;
}

bool match_one(View &pattern, View ch, bool legacy) {
    auto token = take(pattern, legacy);
    if (token != "[") return token == "?" || token == ch;
    bool negate = !pattern.empty() && pattern.front() == '!';
    if (negate) pattern.remove_prefix(1);
    bool hit = false;
    while (!pattern.empty()) {
        auto lo = take(pattern, legacy), hi = lo;
        if (pattern.size() > 1 && pattern[0] == '-' && pattern[1] != ']') {
            pattern.remove_prefix(1);
            hi = take(pattern, legacy);
        }
        if (lo <= ch && ch <= hi) hit = true;
        if (!pattern.empty() && pattern[0] == ']') {
            pattern.remove_prefix(1);
            return hit != negate;
        }
    }
    return false;
}

// Retry only the most recent '*' so that long patterns don't recurse.
bool matches(View pattern, View name, bool legacy) {
    View after_star, retry;
    while (!name.empty()) {
        if (!pattern.empty() && pattern.front() == '*') {
            pattern.remove_prefix(1);
            after_star = pattern;
            retry = name;
        } else if (!pattern.empty() && match_one(pattern, take(name, legacy), legacy)) {
            continue;
        } else {
            if (retry.empty()) return false;
            take(retry, legacy);
            name = retry;
            pattern = after_star;
        }
    }
    return pattern.find_first_not_of('*') == View::npos;
}

bool wildcard(const std::string &name) {
    return name.find_first_of("*?[") != std::string::npos;
}

using Paths = std::vector<fs::path>;

Paths search_roots(void *opener) {
    auto paths = setting(opener, "file_search_path");
    Paths roots;
    for (size_t start = 0; start < paths.size();) {
        auto comma = paths.find(',', start);
        auto root = paths.substr(start, comma - start);
        if (uri(root)) local(root, opener); // validate before normalizing away repeated slashes
        roots.emplace_back(std::move(root));
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return roots;
}

// Preserve a file: prefix supplied in a search root, but normalize the
// components after it. Filesystem operations always use the local path.
std::string joined(const fs::path &path) {
    if (path.empty()) return ".";
    std::string prefix;
    fs::path tail = path;
    if (path.native().compare(0, 6, "file:/") == 0) {
        tail = local(path.native());
        prefix = path.native().substr(0, path.native().size() - tail.native().size());
    }
    tail = tail.lexically_normal();
    if (!tail.has_filename() && tail.has_relative_path()) tail = tail.parent_path();
    return prefix + tail.string();
}

// Both packages enumerate wildcard roots with the process home. A leading
// tilde in the input pattern itself is expanded with the opener before this.
// Visit '**' in path order without retaining open directory descriptors.
Paths descend(Paths bases, bool files) {
    auto later = [](const auto &a, const auto &b) { return a.native() > b.native(); };
    std::priority_queue<fs::path, Paths, decltype(later)> pending(later, std::move(bases));
    Paths out;
    while (!pending.empty()) {
        fs::path dir = pending.top();
        pending.pop();
        entries(local(dir.native()), true, [&](const std::string &name, bool subdir) {
            if (subdir) pending.emplace(joined(dir / name));
            else if (files) out.emplace_back(joined(dir / name));
        });
        if (!files) out.push_back(std::move(dir));
    }
    return out;
}

Paths walk(const fs::path &pattern, bool directories, bool legacy, Paths bases, void *opener) {
    Paths parts;
    for (const auto &part : pattern.relative_path()) {
        if (!part.empty() && part != ".") parts.push_back(part);
    }
    if (directories) parts.emplace_back();
    if (std::count(parts.begin(), parts.end(), "**") > 1)
        throw std::runtime_error("Cannot use multiple '**' in one path");
    if (bases.empty()) bases.push_back(pattern.is_absolute() ? pattern.root_path() : ".");
    auto earlier = [](const auto &a, const auto &b) { return a.native() < b.native(); };
    std::sort(bases.begin(), bases.end(), earlier);
    for (size_t i = 0; i < parts.size(); ++i) {
        const auto &part = parts[i];
        bool last = i + 1 == parts.size();
        Paths next;
        if (part == "**") {
            next = descend(std::move(bases), last);
        } else if (!wildcard(part.native())) {
            for (const auto &base : bases) {
                auto path = joined(base / part);
                if (last) {
                    auto kind = type(local(path, opener));
                    if (kind != fs::file_type::directory && kind != fs::file_type::regular) continue;
                }
                next.emplace_back(std::move(path));
            }
        } else {
            for (const auto &base : bases) {
                entries(local(base.native()), false, [&](const std::string &name, bool dir) {
                    if (dir != last && matches(part.native(), name, legacy)) next.emplace_back(joined(base / name));
                });
            }
        }
        if (!last && part != "**") std::sort(next.begin(), next.end(), earlier);
        bases.swap(next);
        if (bases.empty()) break;
    }
    return bases;
}
}

std::string home(void *opener) {
    auto configured = setting(opener, "home_directory");
    if (!configured.empty()) return configured;
    const char *value = std::getenv("HOME");
    return value ? value : "";
}

std::string expand(const std::string &path, void *opener) {
    check(path);
    if (path.compare(0, 7, "file://") == 0) {
        auto slash = path.find('/', 7);
        if (slash == std::string::npos || (slash != 7 && path.substr(7, slash - 7) != "localhost"))
            throw std::runtime_error("file:// requires an absolute path and a local authority");
        return path.substr(slash);
    }
    if (path.compare(0, 6, "file:/") == 0) return path.substr(5);
    if (!path.empty() && path[0] == '~') {
        auto root = home(opener);
        if (root.empty()) throw std::runtime_error("cannot expand '~' without HOME");
        return root + path.substr(1);
    }
    return path;
}

std::string local(const std::string &path, void *opener) {
    auto result = expand(path, opener);
    if (uri(result)) throw std::runtime_error("remote filesystem paths are unsupported");
    return result;
}

bool absolute(const std::string &path) {
    check(path);
    return (!path.empty() && path.front() == '/') || path.compare(0, 6, "file:/") == 0 || uri(path);
}

std::string canonical(const std::string &path, bool legacy, void *opener) {
    auto name = local(path, opener);
    std::replace(name.begin(), name.end(), '\\', '/');
    // From 2.0.1, canonicalization resolves the target of dangling links too.
    auto normalized = (fs::current_path() / name).lexically_normal();
    Paths pending;
    auto prepend = [&](const fs::path &target) {
        for (auto i = target.end(); i != target.begin();) pending.push_back(*--i);
    };
    prepend(normalized);
    fs::path result;
    unsigned links = 0;
    while (!pending.empty()) {
        auto part = std::move(pending.back());
        pending.pop_back();
        if (part.empty() || part == ".") continue;
        if (part == "..") {
            result = result.parent_path();
        } else if (type(result / part, false) == fs::file_type::symlink &&
                   (!legacy || type(result / part) != fs::file_type::not_found)) {
            if (++links > 40) return normalized.string();
            prepend(fs::read_symlink(result / part));
        } else {
            result /= part;
        }
    }
    return result.string();
}

bool directory_exists(const std::string &path, void *opener) {
    return type(local(path, opener)) == fs::file_type::directory;
}

bool file_exists(const std::string &path, void *opener) {
    return type(local(path, opener)) == fs::file_type::regular;
}

bool is_pipe(const std::string &path, void *opener) {
    return pipe(type(local(path, opener)));
}

bool list(const std::string &path, const std::function<void(const std::string &, bool)> &callback,
          void *opener) {
    return entries(local(path, opener), false, callback);
}

std::vector<OpenFileInfo> glob(const std::string &path, bool legacy, void *opener) {
    auto name = local(path, opener);
    std::vector<OpenFileInfo> result;
    if (name.empty()) return result;
    Paths roots;
    bool pattern = wildcard(name);
    if (pattern) {
        if (!absolute(name)) roots = search_roots(opener);
        auto normalized = name;
        std::replace(normalized.begin(), normalized.end(), '\\', '/');
        auto paths = walk(fs::path(normalized).lexically_normal(), normalized.back() == '/', legacy, roots, opener);
        result.reserve(paths.size());
        for (auto &match : paths) result.push_back({match.string(), {}});
        if (!result.empty()) return result;
    }
    // A literal file, including one containing wildcard characters, wins in
    // the current directory. Otherwise return all hits in configured order.
    auto add = [&](const std::string &physical, const std::string &display) {
        auto kind = type(physical);
        if (kind == fs::file_type::regular || pipe(kind)) result.push_back({display, {}});
    };
    add(name, name);
    if (result.empty() && !absolute(name)) {
        if (!pattern) roots = search_roots(opener);
        for (const auto &root : roots) {
            auto candidate = joined(root / name);
            add(local(candidate, opener), candidate);
        }
    }
    return result;
}
}
