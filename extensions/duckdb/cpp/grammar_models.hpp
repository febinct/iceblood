#pragma once
#include "grammar_fields.hpp"

// These are clauses on a table reference, not calls on a string containing
// the table name. Keep the source (including any alias) in the inner SELECT.
inline Reply model_input(const Input &in, size_t pos, size_t end, bool use_amox) {
    if (pos >= end) return {};
    Text state;
    std::set<Text> names;
    const bool multiple = in.boundary(pos, end, ",") != end;
    while (pos < end) {
        auto comma = in.boundary(pos, end, ",");
        auto as = in.boundary(pos, comma, "as");
        if (as == pos || (as < comma && (as + 2 != comma || in.label(as + 1).empty()))) return {};
        if (!multiple) state = in.join(pos, as);
        else {
            auto key = as == comma ? field_name(in, pos, as) : in.identifier(as + 1);
            if (key.empty()) return {};
            if (!names.insert(type_key(key)).second)
                throw std::runtime_error("DECIDE: duplicate GIVEN field " + key + ", name the inputs with AS");
            if (!state.empty()) state += ", ";
            state += key + " := " + in.join(pos, as);
        }
        if (comma == end) break;
        pos = comma + 1;
        if (pos == end) return {};
    }
    if (multiple) state = "struct_pack(" + state + ")";
    if (use_amox) state = "amox_state(" + state + ")";
    return state;
}

inline Reply answer(const Input &in, size_t pos, size_t end, bool use_amox, bool choose, const Text &state) {
    if (pos >= end) return {};
    auto cut = in.boundary(pos, end, "among");
    if (cut == pos || choose != (cut < end)) return {};
    auto question = in.join(pos, cut);
    Text options;
    if (choose) {
        if (in.key(cut + 1) != "(" || in.mate[cut + 1] + 1 != end) return {};
        Text keys, values;
        std::set<Text> labels;
        size_t count = 0;
        pos = cut + 2;
        while (pos < end - 1) {
            auto key = in.label(pos++);
            if (key.empty()) return {};
            if (key == "''") throw std::runtime_error("DECIDE: an option must not be empty");
            if (!labels.insert(key).second) throw std::runtime_error("DECIDE: duplicate option " + key);
            auto comma = in.boundary(pos, end - 1, ",");
            if (comma == end - 2) return {};
            if (count++) { keys += ", "; values += ", "; }
            keys += key;
            values += comma == pos ? "NULL::VARCHAR" : in.join(pos, comma);
            pos = comma + 1;
        }
        if (count < 2) throw std::runtime_error("DECIDE: AMONG needs at least 2 options");
        options = ", map([" + keys + "], [" + values + "])";
    }
    return Text(use_amox ? "amox_" : "decision_") + (choose ? "choose(" : "yes_no(") +
           state + ", " + question + options + ")";
}

inline Reply decide_call(const Input &in, size_t start, size_t &next, bool use_amox, bool choose) {
    if (in.key(start + 1) != "(") return {};
    auto end = in.mate[start + 1], given = in.boundary(start + 2, end, "given");
    auto state = model_input(in, given + 1, end, use_amox);
    if (!state) return {};
    next = end + 1;
    return answer(in, start + 2, given, use_amox, choose, *state);
}

inline Reply decide_table(const Input &in, size_t start, size_t body, size_t end, bool use_amox) {
    auto given = in.boundary(body, end, "given");
    auto state = model_input(in, given + 1, end, use_amox);
    if (!state || given == body) return {};
    Text calls, exclude, outputs;
    std::set<Text> names;
    unsigned index = 0;
    for (auto pos = body; pos < given;) {
        auto comma = in.boundary(pos, given, ",");
        auto choose = in.key(pos) == "choose";
        if ((!choose && in.key(pos) != "ask") || comma < pos + 4 || in.key(comma - 2) != "as") return {};
        auto alias = in.identifier(comma - 1);
        if (alias.empty() || ++index > 64) return {};
        auto result = answer(in, pos + 1, comma - 2, use_amox, choose, *state);
        if (!result) return {};
        // Evaluate the model once per question, then project all its fields.
        auto ref = Text(use_amox ? "__amox_decision_" : "__decision_") + std::to_string(index - 1);
        calls += ", " + *result + " AS " + ref;
        if (!exclude.empty()) exclude += ", ";
        exclude += ref;
        auto confidence = in.identifier(comma - 1, "_confidence");
        auto probs = in.identifier(comma - 1, "_probabilities");
        for (auto &name : {alias, confidence, probs})
            if (!names.insert(type_key(name)).second)
                throw std::runtime_error("DECIDE: duplicate output column " + name);
        if (choose) {
            outputs += ", struct_extract(" + ref + ", 'choice') AS " + alias +
                       ", struct_extract(" + ref + ", 'confidence') AS " + confidence +
                       ", struct_extract(" + ref + ", 'probabilities') AS " + probs;
        } else {
            outputs += ", (" + ref + " >= 0.5) AS " + alias +
                       ", greatest(" + ref + ", 1 - " + ref + ") AS " + confidence +
                       ", CASE WHEN " + ref + " IS NULL THEN NULL::MAP(VARCHAR, DOUBLE) ELSE map(['yes','no'], [" +
                       ref + ", 1 - " + ref + "]) END AS " + probs;
        }
        pos = comma + 1;
        if (pos == given) return {};
    }
    return "(SELECT * EXCLUDE (" + exclude + ")" + outputs + " FROM (SELECT *" + calls +
           " FROM " + in.join(start, body - 2) + "))";
}

inline Reply forecast(const Input &in, size_t start, size_t body, size_t end, bool table) {
    auto order = in.boundary(body, end, "order");
    if (order <= body || order + 2 >= end || in.key(order + 1) != "by") return {};
    auto part = in.boundary(body, order, "partition");
    if (part == body) return {};
    Text names, keys, groups;
    if (part < order) {
        if (!table || in.key(part + 1) != "by" || part + 2 >= order) return {};
        for (auto pos = part + 2; pos < order;) {
            auto comma = in.boundary(pos, order, ",");
            if (comma == pos || comma + 1 == order) return {};
            auto key = field_name(in, pos, comma, true);
            if (key.empty()) return {};
            keys += in.join(pos, comma) + " AS " + key + ", ";
            names += key + ", ";
            pos = comma + 1;
        }
        groups = " GROUP BY " + in.join(part + 2, order);
    }
    auto option = [&](size_t pos) {
        return in.until(pos, end, {"horizon", "every", "using", "with"});
    };
    auto pos = option(order + 2);
    auto time_end = pos;
    if (time_end >= order + 4 && in.key(time_end - 2) == "nulls" &&
        (in.key(time_end - 1) == "first" || in.key(time_end - 1) == "last")) time_end -= 2;
    if (time_end > order + 2 && in.key(time_end - 1) == "desc")
        throw std::runtime_error("TIMESTRAL_FORECAST requires ascending ORDER BY");
    if (time_end > order + 2 && in.key(time_end - 1) == "asc") --time_end;
    if (time_end == order + 2 || in.boundary(order + 2, time_end, ",") != time_end) return {};
    Text horizon, every, model;
    bool history = false;
    while (pos < end) {
        auto key = in.key(pos++);
        if (key == "with" && in.key(pos) == "history") {
            if (!table) throw std::runtime_error("WITH HISTORY requires FROM ... TIMESTRAL_FORECAST");
            if (history) throw std::runtime_error("TIMESTRAL_FORECAST: repeated WITH HISTORY");
            history = true;
            ++pos;
            continue;
        }
        if (key == "using" && in.key(pos++) != "model") return {};
        auto slot = key == "horizon" ? &horizon : key == "every" ? &every : key == "using" ? &model : nullptr;
        if (!slot || pos >= end) return {};
        if (!slot->empty()) throw std::runtime_error("TIMESTRAL_FORECAST: repeated " + key);
        auto stop = option(pos);
        if (stop == pos) return {};
        *slot = in.join(pos, stop);
        pos = stop;
    }
    if (horizon.empty()) throw std::runtime_error("TIMESTRAL_FORECAST requires HORIZON");
    auto time = in.join(order + 2, time_end), value = in.join(body, part);
    auto call = "timestral_forecast(" + time + ", " + value + ", " + horizon;
    if (!model.empty() || !every.empty()) {
        call += ", struct_pack(";
        if (!model.empty()) call += "model := " + model;
        if (!model.empty() && !every.empty()) call += ", ";
        if (!every.empty()) call += "every := " + every;
        call += ")";
    }
    call += ")";
    if (!table) return call;
    auto from = " FROM " + in.join(start, body - 2);
    auto aggregate = "(SELECT " + keys + call + " AS __timestral_forecast" + from + groups + ")";
    auto rows = "SELECT " + names + "unnest(__timestral_forecast, recursive := true)";
    if (!history) return "(" + rows + " FROM " + aggregate + ")";
    auto time_name = in.path(order + 2) == time_end ? in.tokens[time_end - 1].text : "ts";
    auto field = type_key(time_name);
    if (field.size() > 1 && field.front() == '"' && field.back() == '"') field = field.substr(1, field.size() - 2);
    // The aggregate renames a timestamp that collides with any of the
    // forecast fields. History must use that same name for UNION BY NAME.
    const Text forecast_fields = ", forecast, q01, q05, q10, q15, q20, q25, q30, q35, q40, q45, q50, q55, q60, q65,"
                                 " q70, q75, q80, q85, q90, q95, q99, ";
    if (field.find(',') == Text::npos && forecast_fields.find(", " + field + ", ") != Text::npos) time_name = "ts";
    auto value_name = in.path(body) == part ? in.tokens[part - 1].text : "\"value\"";
    auto past = "SELECT " + keys + time + " AS " + time_name + ", " + value + " AS " + value_name +
                ", false AS is_forecast" + from;
    return "(SELECT " + names + time_name + ", " + value_name + forecast_fields +
           "is_forecast FROM (" + past + " UNION ALL BY NAME " +
           rows + ", true AS is_forecast FROM " + aggregate + "))";
}
