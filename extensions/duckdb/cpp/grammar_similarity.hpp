#pragma once

// Match the prefix operands and options of SIMILARITY. The package owns
// the distance functions, including their handling of NULL and empty sets.
struct Similarity {
    const Input &in;
    size_t pos;

    bool take(std::string_view k) {
        if (in.key(pos) != k) return false;
        ++pos;
        return true;
    }
    Text table() {
        auto start = pos;
        pos = in.path(pos);
        return in.qualified(start, pos);
    }
    Text operand() {
        auto start = pos;
        if (in.key(pos) == "-" || in.key(pos) == "+") ++pos;
        auto path = in.path(pos);
        auto end = in.key(path) == "(" && (in.key(path + 1) == "hashes" || in.key(path + 1) == "bands")
            ? path : in.atom(pos);
        if (end == pos) return {};
        pos = end;
        while (take("::")) {
            if (table().empty()) return {};
            while (in.key(pos) == "[" && in.key(pos + 1) == "]") pos += 2;
        }
        return in.join(start, pos);
    }
    // Top-level commas separate options. Commas inside an expression
    // belong to its arguments, list or struct literal.
    using Fields = std::vector<std::pair<Text, Text>>;
    bool options(Fields &fields) {
        if (!take("(")) return false;
        auto end = in.mate[pos - 1];
        std::map<Text, bool> seen;
        do {
            auto key = in.identifier(pos++);
            if (key.empty() || (!take("=") && !take(":=")) || !seen.emplace(type_key(key), true).second) return false;
            auto next = in.boundary(pos, end, ",");
            if (pos >= next) return false;
            fields.emplace_back(key, in.join(pos, next));
            pos = next;
        } while (take(","));
        return take(")");
    }
    Text named(const Fields &fields, bool audit) {
        Text args;
        for (auto &[key, value] : fields) {
            if (!args.empty()) args += ", ";
            args += (audit ? key.substr(1, key.size() - 2) : key) + " := " + value;
        }
        return args;
    }
    Text expressions(size_t count = 0) {
        if (!take("(")) return {};
        auto end = in.mate[pos - 1];
        Text args;
        size_t n = 0;
        do {
            auto next = in.boundary(pos, end, ",");
            if (pos >= next) return {};
            if (n++) args += ", ";
            args += in.join(pos, next);
            pos = next;
        } while (take(","));
        if (!take(")") || (count && n != count)) return {};
        return args;
    }
    Reply satisfies(Text a, Text b, bool a_string, bool b_string) {
        Text lang, units;
        while (in.key(pos) == "lang" || in.key(pos) == "units") {
            if (!a_string && !b_string) return {};
            if (take("lang")) {
                if (!lang.empty() || (lang = operand()).empty()) return {};
            } else {
                ++pos;
                if (!units.empty() || (units = table()).empty()) return {};
            }
        }
        if (!units.empty() && lang.empty()) lang = "['en', 'de']";
        Text suffix = lang.empty() ? "" : ", " + lang;
        if (!units.empty()) suffix += ", (SELECT list(u) FROM " + units + " AS u)";
        if (a_string) a = "parse_quantity(" + a + suffix + ")";
        if (b_string) b = "parse_quantity(" + b + suffix + ")";
        Text args = b + ", " + a;
        if (take("with")) {
            Fields fields;
            if (!options(fields)) return {};
            std::map<Text, Text> values;
            for (auto &[key, value] : fields) {
                auto name = type_key(key.substr(1, key.size() - 2));
                if (name != "scale" && name != "tol" && name != "soft_band" && name != "default_bound") return {};
                values.emplace(name, value);
            }
            args += ", " + (values.count("scale") ? values["scale"] : "NULL");
            if (values.count("tol") || values.count("soft_band") || values.count("default_bound")) {
                args += ", " + (values.count("tol") ? values["tol"] : "0.02");
                args += ", " + (values.count("soft_band") ? values["soft_band"] : "0.05");
                if (values.count("default_bound")) args += ", " + values["default_bound"];
            }
        }
        return "value_satisfies(" + args + ")";
    }
    Reply fuse() {
        auto named_fields = [&](Text (&slots)[3]) {
            if (!take("(")) return false;
            do {
                auto i = take("structural") ? 0 : take("textual") ? 1 : take("transactional") ? 2 : 3;
                if (i == 3 || !slots[i].empty() || (slots[i] = operand()).empty()) return false;
            } while (take(","));
            return take(")");
        };
        Text inputs[3], weights[3];
        if (!named_fields(inputs) || !take("weights")) return {};
        auto first = in.key(pos + 1);
        if (first == "structural" || first == "textual" || first == "transactional") {
            if (!named_fields(weights)) return {};
        } else {
            if (!take("(")) return {};
            auto close = in.mate[pos - 1];
            for (size_t i = 0; i < 3; ++i) {
                auto stop = in.boundary(pos, close, ",");
                if (pos >= stop) return {};
                weights[i] = in.join(pos, stop);
                pos = stop;
                if (!take(i == 2 ? ")" : ",")) return {};
            }
        }
        Text types[] = {"256", "384", "128"}, names[] = {"structural", "textual", "transactional"};
        Text args, pack;
        for (size_t i = 0; i < 3; ++i) {
            args += (inputs[i].empty() ? "NULL::FLOAT[" + types[i] + "]" : inputs[i]) + ", ";
            if (i) pack += ", ";
            pack += names[i] + " := " + (weights[i].empty() ? "0.0" : weights[i]);
        }
        return "fuse_embeddings(" + args + "struct_pack(" + pack + "))";
    }
    Reply aas_coverage() {
        auto args = expressions(4);
        if (args.empty()) return {};
        if (take("prefix")) {
            auto prefix = operand();
            if (prefix.empty()) return {};
            args += ", " + prefix;
        }
        return "coverage_result_to_aas(" + args + ")";
    }
    Reply score(Text args) {
        if (!take("using")) return {};
        bool weighted = take("weighted");
        if (take("jaccard")) return (weighted ? "weighted_jaccard(" : "jaccard_similarity(") + args + ")";
        if (take("containment")) return (weighted ? "weighted_containment(" : "containment(") + args + ")";
        if (take("tversky")) {
            if (take("(")) {
                Text alpha, beta;
                do {
                    auto slot = take("alpha") ? &alpha : take("beta") ? &beta : nullptr;
                    if (!slot || !slot->empty() || (*slot = operand()).empty()) return {};
                } while (take(","));
                if (!take(")")) return {};
                args += ", " + (alpha.empty() ? "1.0" : alpha) + ", " + (beta.empty() ? "1.0" : beta);
            }
            return (weighted ? "weighted_tversky(" : "tversky_similarity(") + args + ")";
        }
        if (weighted) return {};
        if (take("minhash")) return "minhash_similarity(" + args + ")";
        if (take("maxsim")) return "maxsim(" + args + ")";
        if (take("bhattacharyya")) return "bhattacharyya(" + args + ")";
        if (take("calibrated") && take("cosine") && take("(") && take("floor")) {
            auto floor = operand();
            if (floor.empty() || !take(")")) return {};
            return "calibrated_cosine(" + args + ", " + floor + ")";
        }
        if (take("wl") && take("kernel")) {
            if (take("(")) {
                Text depth, source;
                do {
                    if (take("depth") && depth.empty()) { if ((depth = operand()).empty()) return {}; }
                    else if (take("in") && source.empty()) { if ((source = table()).empty()) return {}; }
                    else return {};
                } while (take(","));
                if (!take(")")) return {};
                args += ", " + (depth.empty() ? "3" : depth);
                if (!source.empty()) args += ", " + literal(source);
            }
            return "wl_kernel_similarity(" + args + ")";
        }
        if (take("coverage") && take("kernel")) {
            if (!take("with")) return "coverage_kernel(" + args + ", NULL)";
            Fields fields;
            if (!options(fields)) return {};
            return "coverage_kernel(" + args + ", struct_pack(" + named(fields, false) + "))";
        }
        return {};
    }
    Reply scalar() {
        auto op = in.key(pos++);
        if (op == "fuse") return fuse();
        if (op == "tree") {
            if (take("multiset")) op = "tree_multiset";
            else if (take("from") && take("json")) op = "tree_from_json";
            else return {};
        } else if (op == "aas") {
            if (take("b64url")) op = "aas_id_b64url";
            else if (take("parse")) op = "aas_to_trees";
            else if (take("issues") && take("of")) op = "aas_issues";
            else if (take("quality") && take("of")) op = "aas_quality";
            else if (take("hierarchy") && take("of")) op = "aas_class_hierarchy";
            else if (take("from")) {
                if (take("coverage")) return aas_coverage();
                if (!take("trees")) return {};
                op = "trees_to_aas";
            }
            else return {};
        } else if (op == "lsh" && !take("bands")) return {};
        else if (op == "semantic" && !take("key")) return {};
        auto first = pos;
        auto a = operand();
        if (a.empty()) return {};
        auto a_string = in.type(first) == 2 && first + 1 == pos;
        if (op == "score" || op == "normalize" || op == "satisfies" || op == "compat") {
            if (!take(op == "score" ? "against" : op == "normalize" ? "unit" : "for")) return {};
            auto second = pos;
            auto b = operand();
            if (b.empty()) return {};
            if (op == "score") return score(a + ", " + b);
            if (op == "normalize") {
                if (take("units")) {
                    auto name = table();
                    if (name.empty()) return {};
                    b += ", (SELECT list(u) FROM " + name + " AS u)";
                }
                return "normalize_quantity(" + a + ", " + b + ")";
            }
            if (op == "compat") {
                if (!take("in")) return {};
                auto c = operand();
                if (c.empty()) return {};
                if (take("using")) {
                    auto name = table();
                    if (name.empty()) return {};
                    a += ", rules_table := " + literal(name);
                }
                return "compat_score(" + c + ", " + b + ", " + a + ")";
            }
            return satisfies(a, b, a_string, in.type(second) == 2 && second + 1 == pos);
        }
        if (op == "minhash" || op == "lsh") {
            if (!take("(") || !take(op == "lsh" ? "bands" : "hashes")) return {};
            auto count = operand();
            if (count.empty()) return {};
            if (op == "minhash" && take(",")) {
                if (!take("seed")) return {};
                auto seed = operand();
                if (seed.empty()) return {};
                count += ", " + seed;
            }
            if (!take(")")) return {};
            return (op == "lsh" ? "lsh_bands(" : "weighted_minhash(") + a + ", " + count + ")";
        }
        if (op == "semantic") {
            if (take("keep")) { if (!take("version")) return {}; a += ", true"; }
            return "semantic_key(" + a + ")";
        }
        if (op == "components") return "connected_components(" + a + ")";
        if (op == "embed") {
            if (!take("using")) return "embed_text(" + a + ")";
            auto provider = operand();
            auto config = take("config") ? operand() : "''";
            if (provider.empty() || config.empty()) return {};
            return "embedding_backend(" + a + ", " + provider + ", " + config + ")";
        }
        if (op == "quantity" || op == "tree_from_json" || op == "aas_to_trees" ||
            op == "aas_issues" || op == "aas_quality") {
            Text id, lang, units;
            const bool languages = op == "quantity" || op == "tree_from_json";
            for (;;) {
                if (op != "quantity" && take("id")) { if (!id.empty() || (id = operand()).empty()) return {}; }
                else if (languages && take("lang")) { if (!lang.empty() || (lang = operand()).empty()) return {}; }
                else if (take("units")) { if (!units.empty() || (units = table()).empty()) return {}; }
                else break;
            }
            if (op != "quantity" && (!id.empty() || !lang.empty() || !units.empty())) a += ", " + (id.empty() ? "NULL" : id);
            if (languages && (!lang.empty() || !units.empty())) a += ", " + (lang.empty() ? "['en', 'de']" : lang);
            if (!units.empty()) a += ", (SELECT list(u) FROM " + units + " AS u)";
            return (op == "quantity" ? "parse_quantity" : op) + "(" + a + ")";
        }
        if (op == "trees_to_aas" && take("catalogue")) {
            auto catalog = operand();
            if (catalog.empty()) return {};
            a += ", " + catalog;
        }
        if (op == "trees_to_aas" || op == "aas_id_b64url" || op == "aas_class_hierarchy" || op == "tree_multiset")
            return op + "(" + a + ")";
        return {};
    }

    Reply select(bool audit, const Text &fn, const Text &args) {
        if (pos != in.end) return {};
        auto query = "SELECT * FROM " + fn + "(" + args + ")";
        return audit ? "SELECT " + literal(query) + " AS \"sql\"" : query;
    }
    Reply movements() {
        bool audit = take("sql");
        if (!take("from")) return {};
        auto source = table();
        if (source.empty()) return {};
        Text days, minimum;
        while (pos < in.end) {
            if (days.empty() && take("window")) {
                if ((days = operand()).empty() || !take("days")) return {};
            } else if (minimum.empty() && take("min") && take("quantity")) {
                if ((minimum = operand()).empty()) return {};
            } else return {};
        }
        Text args = literal(source);
        if (!minimum.empty() && days.empty()) days = "365";
        if (!days.empty()) args += ", " + days;
        if (!minimum.empty()) args += ", " + minimum;
        return select(audit, "filter_recent_movements", args);
    }
    Reply bom() {
        bool audit = take("sql");
        if (take("components")) {
            Text args;
            if (take("from")) {
                auto name = table();
                if (name.empty()) return {};
                args = literal(name);
            }
            if (take("for")) {
                auto ids = expressions();
                if (ids.empty()) return {};
                if (args.empty()) args = "'bom_items'";
                args += ", [" + ids + "]";
            }
            return select(audit, "aggregate_material_components", args);
        }
        if (take("convert")) {
            auto name = table();
            if (name.empty()) return {};
            if (take(",")) {
                auto components = table();
                if (components.empty() || !take("to") || !take("items")) return {};
                return select(audit, "bom_to_items", literal(name) + ", " + literal(components));
            }
            if (!take("to")) return {};
            Text fn = take("materials") ? "items_to_materials" : take("header") ? "items_to_bom_header" :
                      take("components") ? "items_to_bom_component" : "";
            if (fn.empty()) return {};
            auto args = literal(name);
            if (fn != "items_to_bom_component" && take("source")) {
                auto system = operand();
                if (system.empty()) return {};
                args += ", " + system;
            }
            return select(audit, fn, args);
        }
        auto op = in.key(pos++);
        if (op == "where" && !take("used")) return {};
        auto args = operand();
        if (args.empty()) return {};
        Text depth, source;
        if (op == "neighborhood" || op == "fingerprint") {
            while (pos < in.end) {
                if (source.empty() && take("in")) { if ((source = table()).empty()) return {}; }
                else if (depth.empty() && take("depth")) { if ((depth = operand()).empty()) return {}; }
                else return {};
            }
            args += ", " + (depth.empty() ? "3" : depth);
            if (source.empty() && op == "fingerprint") source = "bom_items";
            if (!source.empty()) args += ", " + literal(source);
            return select(audit, op == "neighborhood" ? "bom_dfs_neighborhood" : "wl_fingerprint", args);
        }
        if (op == "common") {
            if (!take("and")) return {};
            auto other = operand();
            if (other.empty()) return {};
            args += ", " + other;
        } else if (op != "where" && op != "explode") return {};
        while (pos < in.end) {
            if (source.empty() && take("from")) {
                auto header = table();
                if (header.empty() || !take(",")) return {};
                auto components = table();
                if (components.empty()) return {};
                source = ", " + literal(header) + ", " + literal(components);
            } else if (op == "explode" && depth.empty() && take("depth")) {
                if ((depth = operand()).empty()) return {};
            } else return {};
        }
        if (op == "explode" && depth != "1") args += ", " + (depth.empty() ? "10" : depth);
        Text fn = op == "where" ? "bom_where_used" : op == "common" ? "bom_common_components" :
                  depth == "1" ? "bom_explosion_1level" : "bom_explosion_multilevel";
        return select(audit, fn, args + source);
    }

    Reply statement() {
        if (take("show")) {
            if (!take("similarity") || pos + 1 != in.end) return {};
            if (take("units")) return "SELECT * FROM quantity_units()";
            if (take("statistics")) return "SELECT * FROM check_statistics_freshness()";
            if (take("status"))
                return "SELECT check_anofox_forecast_available() AS anofox_forecast_available, "
                       "check_duckpgq_available() AS duckpgq_available, "
                       "(SELECT count(*) > 0 FROM duckdb_extensions() WHERE extension_name = 'vss' AND loaded) AS vss_loaded, "
                       "f.stat_count, f.max_samples, f.current_version, f.last_updated, f.is_fresh, "
                       "(SELECT count(*) FROM quantity_units()) AS builtin_unit_count FROM check_statistics_freshness() f";
            return {};
        }
        auto prefix = take("similarity");
        if (take("bom")) return bom();
        if (!prefix) return {};
        if (take("movements")) return movements();
        auto search = take("search");
        auto analogs = !search && take("analogs");
        if (!search && !analogs && !take("predecessors")) return {};
        auto sql = take("sql");
        auto of = !search && take("of");
        auto batch = take("from");
        if (!search && !of && !batch) return {};
        auto input = batch ? table() : operand();
        if (input.empty()) return {};
        Fields fields;
        Text source, top, algo, depth, movements;
        while (pos < in.end) {
            if (source.empty() && take("in")) { if ((source = table()).empty()) return {}; }
            else if ((search || analogs) && top.empty() && take("top")) { if ((top = operand()).empty()) return {}; }
            else if (!search && movements.empty() && take("movements")) { if ((movements = table()).empty()) return {}; }
            else if (fields.empty() && take("with")) { if (!options(fields)) return {}; }
            else if (search && algo.empty() && take("using")) {
                algo = in.key(pos++);
                if (algo == "wl") {
                    if (!take("kernel")) return {};
                    if (take("(") && (!take("depth") || (depth = operand()).empty() || !take(")"))) return {};
                } else if (algo != "jaccard" && algo != "containment") return {};
            } else return {};
        }
        Text fn = analogs ? "cold_start_analogs" : !search ? "infer_predecessors" :
                  algo == "wl" ? "find_similar_materials_wl_kernel" : "find_similar_materials_jaccard";
        Text args = batch ? "" : input;
        auto append = [&](const Text &arg) {
            if (!args.empty()) args += ", ";
            args += arg;
        };
        if (search || analogs) append(top.empty() ? (analogs ? "5" : "10") : top);
        if (batch) append("materials_table := " + literal(input));
        if (!source.empty()) append("bom_table := " + literal(source));
        if (!movements.empty()) append("movements_table := " + literal(movements));
        if (algo == "containment") append(sql ? "mode := 'containment'" : "\"mode\" := 'containment'");
        if (!depth.empty()) append("iterations := " + depth);
        if (!fields.empty()) append(named(fields, sql));
        return select(sql, fn, args);
    }
};
