#include "copy_lake.hpp"
#include "copy_rewrite.hpp"
#include "aliases.hpp"
#include "context.hpp"
#include "paths.hpp"
#include <cerrno>
#include <cstdlib>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ibcpp::copy {
namespace {
namespace fs = std::filesystem;

[[noreturn]] void io_error(const char *what) {
    throw std::system_error(errno, std::generic_category(), what);
}

[[noreturn]] void unsupported() {
    throw std::runtime_error("Hudi COPY requires a local unpartitioned append-only table with a clean timeline");
}

struct Stage {
    std::string dir;
    ~Stage() {
        std::error_code ignored;
        if (!dir.empty()) fs::remove_all(dir, ignored);
    }

    void create(const fs::path &parent) {
        auto pattern = (parent / ".iceblood-hudi-XXXXXX").string();
        if (!::mkdtemp(pattern.data())) io_error("cannot stage Hudi COPY");
        dir.swap(pattern);
    }
};

struct Directory {
    int fd = -1;
    ~Directory() { if (fd >= 0) ::close(fd); }

    void lock(const fs::path &path) {
        fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) throw std::runtime_error("Hudi COPY requires an existing Hudi table directory");
        if (::flock(fd, LOCK_EX | LOCK_NB)) io_error("cannot lock Hudi table for append");
    }

    bool current(const fs::path &path) const {
        struct stat original{}, latest{};
        return !::fstat(fd, &original) && !::lstat(path.c_str(), &latest) &&
               original.st_dev == latest.st_dev && original.st_ino == latest.st_ino;
    }
};

// Only the timeline is needed to check the schema and assign an instant.
// The existing Parquet files are immutable and never linked into staging.
using Metadata = std::map<fs::path, std::string>;

bool digits(const std::string &s) {
    return !s.empty() && s.find_first_not_of("0123456789") == s.npos;
}

bool instant(const fs::path &p) {
    const auto name = p.filename().string();
    const auto dot = name.find('.');
    if (dot == name.npos) return false;
    const auto id = name.substr(0, dot), suffix = name.substr(dot);
    if (suffix == ".commit") {
        const auto split = id.find('_');
        return split == id.npos ? digits(id) : digits(id.substr(0, split)) && digits(id.substr(split + 1));
    }
    return (suffix == ".commit.requested" || suffix == ".inflight") && digits(id);
}

Metadata snapshot(const fs::path &root) {
    const auto meta = root / ".hoodie";
    if (!fs::is_directory(fs::symlink_status(meta))) unsupported();
    Metadata files;
    size_t remaining = 64ULL << 20;
    for (auto &entry : fs::recursive_directory_iterator(meta)) {
        const auto rel = entry.path().lexically_relative(root);
        auto status = entry.symlink_status();
        if (fs::is_directory(status)) {
            if (rel == ".hoodie/timeline" || rel == ".hoodie/.temp" ||
                (rel.parent_path() == ".hoodie/.temp" && digits(rel.filename().string()))) continue;
            unsupported();
        }
        if (!fs::is_regular_file(status) || fs::hard_link_count(entry.path()) != 1 ||
            (rel.parent_path() != ".hoodie" && rel.parent_path() != ".hoodie/timeline") ||
            (rel != ".hoodie/hoodie.properties" && !instant(rel))) unsupported();
        auto size = entry.file_size();
        if (size > remaining || files.size() >= 65535) throw std::runtime_error("Hudi COPY timeline too large");
        remaining -= size;
        std::ifstream input(entry.path(), std::ios::binary);
        auto &bytes = files[rel];
        bytes.resize(size);
        if (!input.read(bytes.data(), size) || input.peek() != EOF || input.bad())
            throw std::runtime_error("cannot read Hudi timeline");
    }
    if (!files.count(".hoodie/hoodie.properties")) unsupported();
    for (auto &[rel, bytes] : files) {
        if (rel == ".hoodie/hoodie.properties" || rel.extension() == ".commit") continue;
        auto id = rel.filename().string();
        auto prefix = rel.parent_path() / (id.substr(0, id.find('.')) + "_");
        auto first = files.lower_bound(prefix);
        if (first == files.end() || first->first.string().find(prefix.string()) != 0 ||
            first->first.extension() != ".commit") unsupported();
    }
    return files;
}

void publish(const fs::path &from, const fs::path &to) {
    if (::renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE))
        io_error("cannot publish Hudi append");
}

// A completed commit is the sole visibility point. Stage in a private
// sibling, revalidate the base timeline and install new files exclusively,
// with the completed commit last. Never replace the table or old files.
struct Hudi final : LakeCommit {
    Directory locked;
    Stage stage;
    fs::path root;
    Metadata before;

    explicit Hudi(Info &info) {
        if (!info.options.empty()) throw std::runtime_error("Hudi COPY supports only FORMAT HUDI");
        if (!info.path.empty() && info.path.front() == '~') unsupported();
        auto path = paths::local(info.path);
        if (path.empty() || path.front() == '~' || path.find(':') < path.find('/') ||
            path.compare(0, 2, "//") == 0 || path.compare(0, 4, "/vsi") == 0) unsupported();
        root = fs::absolute(path);
        while (!root.has_filename() && root != root.root_path()) root = root.parent_path();
        if (!root.has_filename() || root.filename() == "." || root.filename() == "..") unsupported();
        locked.lock(root);
        before = snapshot(root);
        stage.create(root.parent_path());
        for (auto &[rel, bytes] : before) {
            auto dest = fs::path(stage.dir) / rel;
            fs::create_directories(dest.parent_path());
            std::ofstream out(dest, std::ios::binary);
            out.exceptions(std::ios::failbit | std::ios::badbit);
            out.write(bytes.data(), bytes.size());
            out.close();
        }
        info.path = stage.dir;
    }

    void commit() override {
        auto after = snapshot(stage.dir);
        for (auto &[key, bytes] : before) {
            auto it = after.find(key);
            if (it == after.end() || it->second != bytes) unsupported();
            after.erase(it);
        }
        std::vector<fs::path> added;
        fs::path completed;
        for (auto &[key, bytes] : after) {
            if (key.extension() == ".commit") {
                if (!completed.empty() || bytes.empty()) unsupported();
                completed = key;
            } else added.push_back(key);
        }
        const auto markers = added.size();
        for (auto &entry : fs::directory_iterator(stage.dir)) {
            if (entry.path().filename() == ".hoodie") continue;
            if (!fs::is_regular_file(entry.symlink_status()) || entry.path().extension() != ".parquet" ||
                fs::hard_link_count(entry.path()) != 1 || !entry.file_size()) unsupported();
            added.push_back(entry.path().filename());
        }
        if (!rows && added.empty() && completed.empty()) return;
        if (!rows || completed.empty() || markers == added.size()) unsupported();
        added.push_back(completed);
        if (!locked.current(root) || before != snapshot(root))
            throw std::runtime_error("Hudi timeline changed during COPY");
        const auto timeline = root / ".hoodie/timeline";
        bool created = false;
        size_t done = 0;
        try {
            if (completed.parent_path() == ".hoodie/timeline") created = fs::create_directory(timeline);
            for (const auto &rel : added) {
                if (rel.has_parent_path() && rel.parent_path() != completed.parent_path()) unsupported();
                publish(fs::path(stage.dir) / rel, root / rel);
                ++done;
            }
        } catch (...) {
            std::error_code ignored;
            while (done) fs::remove(root / added[--done], ignored);
            if (created) fs::remove(timeline, ignored);
            throw;
        }
    }
};
}

bool lake_writer(Module &m, const Format &source, const std::string &key) {
    if (key != "hudi" && key != "duckport_iceberg") return false;
    if (!source.plan || source.writer_error() || source.select) return false;
    const std::string owner = key == "hudi" ? "hudi" : "duckport";
    if (!m.libraries) return m.name == owner;
    Dl_info plan{}, bind{};
    return dladdr(source.plan, &plan) && plan.dli_fname &&
           dladdr(reinterpret_cast<void *>(source.bind), &bind) && plan.dli_fbase == bind.dli_fbase &&
           fs::path(plan.dli_fname).filename() == owner + ".duckdb_extension";
}

std::string bind_lake(Module &m, const Format &source, const std::string &name, const std::string &path, Options opts) {
    Context context(m, Context::Role::bind);
    Info info;
    info.path = path;
    info.format = name;
    info.options = std::move(opts);
    validate_options(info, source, context.client());
    if (type_key(name) == "hudi") {
        if (!info.options.empty()) throw std::runtime_error("Hudi COPY supports only FORMAT HUDI");
        return "@hudi";
    }
    return "@iceberg";
}

bool open_lake(Module &m, const Format &source, Info &info, Plan &plan) {
    auto key = type_key(info.format);
    if (!lake_writer(m, source, key)) return false;
    if (key != "hudi") throw std::runtime_error("DuckPort Iceberg COPY requires a staged REST catalog plan");
    plan.lake = std::make_unique<Hudi>(info);
    return true;
}
}
