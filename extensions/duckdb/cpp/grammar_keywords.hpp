#pragma once
#include "grammar_peg.hpp"
#include "constants.hpp"

namespace ibcpp::grammar::peg {
// These host transforms depend solely on the rule selected. Compile their
// finite keyword languages once, so parsing a call need only check the
// words immediately preceding its parenthesis.
struct Phrases {
    Program program;
    std::set<Text> used;
    size_t remaining = 8192;

    Phrases() {
        program.rules.emplace("castkeyword", Node(literal, "CAST"));
        program.rules.emplace("trycastkeyword", Node(literal, "TRY_CAST"));
    }

    using Words = std::vector<Text>;
    Words expand(const Node &node, unsigned depth = 0) {
        if (depth > 48 || !remaining) throw Invalid("recursive keyword rule");
        --remaining;
        if (node.kind == literal) {
            auto key = type_key(node.value);
            if (key.empty() || key.size() > 128 || (key[0] >= '0' && key[0] <= '9') ||
                key.find_first_not_of("abcdefghijklmnopqrstuvwxyz_0123456789") != key.npos)
                throw Invalid("expected a keyword");
            return {key};
        }
        if (node.kind == reference) {
            auto key = type_key(node.value);
            auto it = program.rules.find(key);
            if (it == program.rules.end()) throw Invalid("unknown keyword rule " + key);
            used.emplace(key);
            return expand(it->second, depth + 1);
        }
        if (node.kind != sequence && node.kind != choice && node.kind != optional)
            throw Invalid("unbounded keyword rule");
        Words result;
        if (node.kind == sequence) result.emplace_back();
        for (auto &part : node.items) {
            auto words = expand(part, depth + 1);
            if (node.kind == sequence) {
                Words joined;
                for (auto &prefix : result) {
                    for (auto &word : words) {
                        if (!remaining) throw Invalid("keyword expansion limit");
                        --remaining;
                        auto phrase = prefix + (prefix.empty() || word.empty() ? "" : " ") + word;
                        if (phrase.size() > 256) throw Invalid("keyword length limit");
                        joined.push_back(std::move(phrase));
                    }
                }
                result = std::move(joined);
            } else result.insert(result.end(), words.begin(), words.end());
        }
        if (node.kind == optional) result.emplace_back();
        return result;
    }

    template<class Changes, class Map> bool compile(const Changes &changes, Map &out) {
        if (changes.empty()) return false;
        for (auto &change : changes) {
            if (change.transform || change.matcher) return false;
            program.apply(change);
        }
        for (auto key : {"cast", "try_cast"}) {
            auto name = Text(key) == "cast" ? "castkeyword" : "trycastkeyword";
            auto canonical = Text(key) == "cast" ? "CAST" : "TRY_CAST";
            auto alternatives = expand(program.rules.at(name));
            // The host still accepts its original spelling before fallback.
            if (std::find(alternatives.begin(), alternatives.end(), key) == alternatives.end()) return false;
            for (auto &phrase : alternatives) {
                if (phrase == key) continue;
                if (phrase.empty() || (phrase.find(' ') == Text::npos && parser_keyword(phrase))) return false;
                auto result = out.emplace(phrase, canonical);
                if (!result.second && result.first->second != canonical) return false;
            }
        }
        for (auto &item : program.rules)
            if (item.first != "castkeyword" && item.first != "trycastkeyword" && !used.count(item.first)) return false;
        return !out.empty();
    }
};
}
