#pragma once
#include "aliases.hpp"
#include "copy.hpp"

namespace ibcpp::copy {
// Sheets and SharePoint lower their public format to a second registered
// writer. Bitable uses its own callbacks. These destinations identify
// provider resources, including bare list names and app tokens. A local
// staging filename would identify a *different* resource.
struct Remote {
    std::string owner, format, target;
    const Format *writer = nullptr;

    const char *error() const {
        if (!writer) return "missing provider-owned C++ COPY TO writer";
        return writer->writer_error();
    }

    bool flag(Info &info, const std::string &name) const {
        auto option = info.options.extract(name);
        auto &value = option.mapped().front();
        if (value.type.id() == 10) return value.data.lo != 0;
        if (value.type.id() == 25) {
            auto text = type_key(value.bytes());
            if (text == "true" || text == "1") return true;
            if (text == "false" || text == "0") return false;
        }
        throw std::runtime_error("expected boolean for COPY option " + name);
    }

    void bind(Module &module, Info &info, void *client) const {
        if (type_key(info.format) != format)
            throw std::runtime_error("use FORMAT " + format + " for provider writes");
        if (auto reason = error()) throw std::runtime_error(reason);
        auto &options = info.options;
        for (auto &[name, values] : options) {
            if (name.compare(0, 2, "__") == 0) throw std::runtime_error("reserved COPY option " + name);
            if (values.size() != 1 || values.front().is_null) throw std::runtime_error("invalid COPY option " + name);
        }
        // The provider owns publication. No file replacement, fallback,
        // retry or output splitting by the host is safe here.
        for (auto name : {"overwrite_or_ignore", "file_extension", "file_size_bytes", "per_thread_output",
                          "partition_by", "filename_pattern", "return_files", "return_stats", "write_empty_file"})
            if (options.count(name)) throw std::runtime_error("unsupported remote COPY option " + std::string(name));
        if (options.count("use_tmp_file") && flag(info, "use_tmp_file"))
            throw std::runtime_error("USE_TMP_FILE is not supported for remote writes");
        bool sheets = owner == "gdrive";
        bool workbook = format == "excel_table" || format == "excel_range";
        if (!sheets && !workbook && options.count("overwrite"))
            throw std::runtime_error("OVERWRITE is not supported for " + format + " writes");
        if (owner == "sharepoint" && options.count("append"))
            throw std::runtime_error("APPEND is not supported for " + format + " writes");
        if (owner == "feishu_bitable") {
            if (options.count("append") && !flag(info, "append"))
                throw std::runtime_error("Bitable COPY only appends records");
        } else {
            auto prefix = "__" + owner + "_";
            auto set = [&](const std::string &name, bool enabled) {
                options[prefix + name] = {Value{make_type(module, IB_BOOL), false, {uint64_t(enabled), 0}}};
            };
            set("in_place", true);
            bool overwrite = options.count("overwrite") && flag(info, "overwrite");
            if (overwrite) set("overwrite", true);
            if (sheets) {
                bool append = options.count("append") && flag(info, "append");
                if (append && overwrite) throw std::runtime_error("OVERWRITE and APPEND exclude each other");
                if (append) set("append", true);
                if (options.count("create")) set("create", flag(info, "create"));
            }
        }
        info.format = target;
        validate_options(info, *writer, client);
    }
};

inline std::shared_ptr<Remote> remote_writer(Module &m, const std::string &name) {
    auto owner = type_key(m.owner());
    auto key = type_key(name);
    // Require both registrations from the same package. A dependency's
    // writer must never be selected solely by matching the format name.
    auto route = [&](std::string format, std::string target) -> std::shared_ptr<Remote> {
        if (key != format && key != target) return {};
        auto &registry = at<Names<std::shared_ptr<const void>>>(m.copy_state.get());
        auto found = registry.find(target);
        const Format *writer = nullptr;
        if (found != registry.end() && type_key(m.owner(m.copy_owners, found->second)) == owner)
            writer = &at<Format>(found->second.get(), callbacks);
        return std::make_shared<Remote>(Remote{owner, std::move(format), std::move(target), writer});
    };
    if (owner == "gdrive") return route("sheet_range", "__gdrive_sheet_range");
    if (owner == "sharepoint") {
        if (auto r = route("sharepoint_list", "__sharepoint_list")) return r;
        if (auto r = route("excel_table", "__sharepoint_excel_table")) return r;
        if (auto r = route("excel_range", "__sharepoint_excel_range")) return r;
        return route("onenote", "__sharepoint_onenote");
    }
    if (owner == "feishu_bitable") return route("feishu_bitable", "feishu_bitable");
    return {};
}
}
