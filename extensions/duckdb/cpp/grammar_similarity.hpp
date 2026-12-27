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
        if (take("coverage") && take("kernel") && in.key(pos) != "with") return "coverage_kernel(" + args + ", NULL)";
        return {};
    }
    Reply scalar() {
        auto op = in.key(pos++);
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
            else if (take("from") && take("trees")) op = "trees_to_aas";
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
            if (in.key(pos) == "with" || in.key(pos) == "lang" || in.key(pos) == "units") return {};
            if (a_string) a = "parse_quantity(" + a + ")";
            if (in.type(second) == 2 && second + 1 == pos) b = "parse_quantity(" + b + ")";
            return "value_satisfies(" + b + ", " + a + ")";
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
        if (!take("similarity")) return {};
        auto search = take("search");
        if (!search && !take("predecessors")) return {};
        auto sql = take("sql");
        if ((!search && !take("of")) || in.key(pos) == "from") return {};
        auto input = operand();
        if (input.empty()) return {};
        Text source, top, algo, depth, movements;
        while (pos < in.end) {
            if (source.empty() && take("in")) { if ((source = table()).empty()) return {}; }
            else if (search && top.empty() && take("top")) { if ((top = operand()).empty()) return {}; }
            else if (!search && movements.empty() && take("movements")) { if ((movements = table()).empty()) return {}; }
            else if (search && algo.empty() && take("using")) {
                algo = in.key(pos++);
                if (algo == "wl") {
                    if (!take("kernel")) return {};
                    if (take("(") && (!take("depth") || (depth = operand()).empty() || !take(")"))) return {};
                } else if (algo != "jaccard" && algo != "containment") return {};
            } else return {};
        }
        Text fn = !search ? "infer_predecessors" : algo == "wl" ? "find_similar_materials_wl_kernel" :
                                                               "find_similar_materials_jaccard";
        if (search) input += ", " + (top.empty() ? "10" : top);
        if (!source.empty()) input += ", bom_table := " + literal(source);
        if (!movements.empty()) input += ", movements_table := " + literal(movements);
        if (algo == "containment") input += ", \"mode\" := 'containment'";
        if (!depth.empty()) input += ", iterations := " + depth;
        auto query = "SELECT * FROM " + fn + "(" + input + ")";
        return sql ? "SELECT " + literal(query) + " AS \"sql\"" : query;
    }
};
