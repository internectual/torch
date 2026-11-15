#pragma once
// Render-modifier rule files: the datablock/object modification syntax shared
// with t2launch's hook (t2_hook.c render_parse_rules). One file works in both
// engines, so keep this grammar identical to the hook's.
//
//   line        := blank | '#' comment | [scope phase] (simple | conditional)
//   scope       := client | server | both          (default both)
//   phase       := connect | frame                 (default frame)
//   simple      := Selector.FieldPat = value
//   conditional := Selector.field OP value ('&' field OP value)* '?' field = value (',' field = value)*
//   Selector    := name-glob | class:class-glob    ('*' any run, '?' one char, case-insensitive)
//   OP          := = != < > <= >=
//
// A scope needs its phase (a lone scope word is invalid). A line with no scope
// is the legacy "Object.field = value" form. Object-rule files are frame-only.
#include <cctype>
#include <cstdlib>
#include <string>
#include <vector>

namespace RenderRules {

constexpr size_t kMaxRules = 128;       // across all files
constexpr size_t kMaxLine = 768;        // bytes; longer lines are skipped
constexpr size_t kMaxConditions = 4;
constexpr size_t kMaxActions = 8;
constexpr size_t kMaxName = 128;
constexpr size_t kMaxValue = 320;

enum class Scope { Client, Server, Both };
enum class Phase { Connect, Frame };

struct Condition {
    std::string field;
    std::string op;     // = != < > <= >=
    std::string value;  // unquoted
};

struct Action {
    std::string field;
    std::string value;  // unquoted
};

struct Rule {
    Scope scope = Scope::Both;
    Phase phase = Phase::Frame;
    bool classSelector = false;
    std::string selector;                // object-name or class glob
    std::string fieldPattern;            // simple rule: assigned field (may be a glob)
    std::vector<Condition> conditions;   // conditional rule when non-empty
    std::vector<Action> actions;
    int line = 0;
};

inline std::string lower(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

inline std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && isspace((unsigned char)s[a])) ++a;
    while (b > a && isspace((unsigned char)s[b - 1])) --b;
    return s.substr(a, b - a);
}

inline bool hasWildcard(const std::string& s) { return s.find_first_of("*?") != std::string::npos; }

// Case-insensitive glob: '*' matches any run, '?' one character.
inline bool globMatch(const std::string& pattern, const std::string& text) {
    size_t p = 0, t = 0, star = std::string::npos, mark = 0;
    while (t < text.size()) {
        if (p < pattern.size() && (pattern[p] == '?' ||
                                   tolower((unsigned char)pattern[p]) == tolower((unsigned char)text[t]))) {
            ++p; ++t;
        } else if (p < pattern.size() && pattern[p] == '*') {
            star = p++; mark = t;
        } else if (star != std::string::npos) {
            p = star + 1; t = ++mark;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') ++p;
    return p == pattern.size();
}

inline bool parseNumber(const std::string& s, double& out) {
    if (s.empty()) return false;
    char* end = nullptr;
    out = strtod(s.c_str(), &end);
    return end && !*end;
}

// '=' and '!=' glob-match (case-insensitive) or compare numerically; the
// ordering operators are numeric only.
inline bool conditionHolds(const std::string& current, const std::string& op, const std::string& operand) {
    double a = 0, b = 0;
    const bool numeric = parseNumber(current, a) && parseNumber(operand, b);
    if (op == "=" || op == "!=") {
        const bool equal = numeric ? a == b : globMatch(operand, current);
        return op == "=" ? equal : !equal;
    }
    if (!numeric) return false;
    if (op == "<") return a < b;
    if (op == ">") return a > b;
    if (op == "<=") return a <= b;
    if (op == ">=") return a >= b;
    return false;
}

inline std::string unquote(const std::string& v) {
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') return v.substr(1, v.size() - 2);
    return v;
}

// First occurrence of `c` outside double quotes, or npos.
inline size_t findTopLevel(const std::string& s, char c, size_t from = 0) {
    bool quoted = false;
    for (size_t i = from; i < s.size(); ++i) {
        if (s[i] == '"') quoted = !quoted;
        else if (!quoted && s[i] == c) return i;
    }
    return std::string::npos;
}

inline std::vector<std::string> splitTopLevel(const std::string& s, char sep) {
    std::vector<std::string> parts;
    size_t start = 0;
    for (;;) {
        const size_t at = findTopLevel(s, sep, start);
        parts.push_back(trim(s.substr(start, at == std::string::npos ? std::string::npos : at - start)));
        if (at == std::string::npos) break;
        start = at + 1;
    }
    return parts;
}

// Find the operator in "field OP value" outside quotes. Returns the operator
// position and length, or npos.
inline size_t findOperator(const std::string& s, std::string& op) {
    bool quoted = false;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '"') { quoted = !quoted; continue; }
        if (quoted) continue;
        const char c = s[i], n = i + 1 < s.size() ? s[i + 1] : '\0';
        if ((c == '!' || c == '<' || c == '>') && n == '=') { op = std::string(1, c) + "="; return i; }
        if (c == '=' || c == '<' || c == '>') { op = std::string(1, c); return i; }
    }
    return std::string::npos;
}

inline bool validField(const std::string& f, bool allowGlob) {
    if (f.empty() || f.size() > kMaxName) return false;
    if (allowGlob && hasWildcard(f)) {
        for (char c : f)
            if (!(isalnum((unsigned char)c) || c == '_' || c == '*' || c == '?')) return false;
        return true;
    }
    if (!(isalpha((unsigned char)f[0]) || f[0] == '_')) return false;
    for (char c : f)
        if (!(isalnum((unsigned char)c) || c == '_')) return false;
    return true;
}

// "name.field" -> {name, field}: split at the last '.'.
inline bool splitObjectField(const std::string& s, std::string& object, std::string& field) {
    const size_t dot = s.rfind('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 >= s.size()) return false;
    object = trim(s.substr(0, dot));
    field = trim(s.substr(dot + 1));
    return !object.empty() && !field.empty();
}

// Parse one line. Returns 1 for a rule, 0 for blank/comment, -1 for invalid.
// frameOnly rejects connect-phase lines (the object-rules file).
inline int parseLine(const std::string& raw, bool frameOnly, Rule& rule) {
    if (raw.size() > kMaxLine) return -1;
    std::string line = trim(raw);
    if (line.empty() || line[0] == '#') return 0;
    rule = Rule{};

    // Optional "scope phase" prefix.
    std::string rest = line;
    const size_t sp = line.find_first_of(" \t");
    if (sp != std::string::npos) {
        const std::string w1 = lower(line.substr(0, sp));
        if (w1 == "client" || w1 == "server" || w1 == "both") {
            rest = trim(line.substr(sp));
            const size_t sp2 = rest.find_first_of(" \t");
            if (sp2 == std::string::npos) return -1;
            const std::string w2 = lower(rest.substr(0, sp2));
            if (w2 != "connect" && w2 != "frame") return -1;
            rule.scope = w1 == "client" ? Scope::Client : w1 == "server" ? Scope::Server : Scope::Both;
            rule.phase = w2 == "connect" ? Phase::Connect : Phase::Frame;
            rest = trim(rest.substr(sp2));
        }
    }
    if (frameOnly && rule.phase == Phase::Connect) return -1;

    auto setSelector = [&](const std::string& objectPart) {
        if (lower(objectPart.substr(0, 6)) == "class:") {
            rule.classSelector = true;
            rule.selector = trim(objectPart.substr(6));
        } else {
            rule.selector = objectPart;
        }
        return !rule.selector.empty() && rule.selector.size() <= kMaxName;
    };

    const size_t question = findTopLevel(rest, '?');
    if (question == std::string::npos) {
        std::string op;
        const size_t at = findOperator(rest, op);
        if (at == std::string::npos || op != "=") return -1;
        std::string object, field;
        if (!splitObjectField(trim(rest.substr(0, at)), object, field)) return -1;
        std::string value = trim(rest.substr(at + 1));
        if (!setSelector(object) || !validField(field, true) || value.empty() || value.size() > kMaxValue) return -1;
        rule.fieldPattern = field;
        rule.actions.push_back({field, unquote(value)});
        return 1;
    }

    // Conditional: conditions '?' actions.
    const auto clauses = splitTopLevel(rest.substr(0, question), '&');
    if (clauses.empty() || clauses.size() > kMaxConditions) return -1;
    for (size_t i = 0; i < clauses.size(); ++i) {
        std::string op;
        const size_t at = findOperator(clauses[i], op);
        if (at == std::string::npos) return -1;
        std::string lhs = trim(clauses[i].substr(0, at));
        std::string value = trim(clauses[i].substr(at + op.size()));
        std::string field = lhs;
        if (i == 0) {
            std::string object;
            if (!splitObjectField(lhs, object, field) || !setSelector(object)) return -1;
        }
        if (!validField(field, false) || value.size() > kMaxValue) return -1;
        rule.conditions.push_back({field, op, unquote(value)});
    }
    const auto actions = splitTopLevel(rest.substr(question + 1), ',');
    if (actions.empty() || actions.size() > kMaxActions) return -1;
    for (const auto& a : actions) {
        const size_t eq = findTopLevel(a, '=');
        if (eq == std::string::npos) return -1;
        const std::string field = trim(a.substr(0, eq)), value = trim(a.substr(eq + 1));
        if (!validField(field, false) || value.empty() || value.size() > kMaxValue) return -1;
        rule.actions.push_back({field, unquote(value)});
    }
    rule.fieldPattern = rule.conditions.front().field;
    return 1;
}

// Parse a whole file's text, appending to `rules` (stops at kMaxRules). Returns
// the number of invalid lines; their 1-based numbers go to `badLines` if given.
inline int parseText(const std::string& text, bool frameOnly, std::vector<Rule>& rules,
                     std::vector<int>* badLines = nullptr) {
    int bad = 0, number = 0;
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();
        ++number;
        Rule rule;
        const int result = parseLine(text.substr(start, end - start), frameOnly, rule);
        if (result < 0) { ++bad; if (badLines) badLines->push_back(number); }
        else if (result > 0 && rules.size() < kMaxRules) { rule.line = number; rules.push_back(rule); }
        if (end == text.size()) break;
        start = end + 1;
    }
    return bad;
}

}  // namespace RenderRules
