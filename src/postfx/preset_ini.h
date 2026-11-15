#pragma once
// ReShade preset .ini reader/writer. Keeps every section and key in file order
// so a third-party preset round-trips unchanged.
//
//   PreprocessorDefinitions=A=1,B=2
//   Techniques=Tint@Tint.fx,Bloom@Bloom.fx
//   TechniqueSorting=Bloom@Bloom.fx,Tint@Tint.fx
//   [Tint.fx]
//   Strength=0.5
//   Color=1.0,0.5,0.2
#include <cctype>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace PostFx {

struct PresetSection {
    std::string name;  // "" for the top-level keys before the first [section]
    std::vector<std::pair<std::string, std::string>> entries;
};

class Preset {
public:
    std::vector<PresetSection> sections;

    static std::string trim(const std::string& s) {
        size_t a = 0, b = s.size();
        while (a < b && isspace((unsigned char)s[a])) ++a;
        while (b > a && isspace((unsigned char)s[b - 1])) --b;
        return s.substr(a, b - a);
    }

    static std::vector<std::string> splitList(const std::string& s) {
        std::vector<std::string> out;
        size_t start = 0;
        for (;;) {
            const size_t at = s.find(',', start);
            const std::string item = trim(s.substr(start, at == std::string::npos ? std::string::npos : at - start));
            if (!item.empty()) out.push_back(item);
            if (at == std::string::npos) break;
            start = at + 1;
        }
        return out;
    }

    static Preset parse(const std::string& text) {
        Preset preset;
        preset.sections.push_back({});
        size_t start = 0;
        while (start <= text.size()) {
            size_t end = text.find('\n', start);
            if (end == std::string::npos) end = text.size();
            const std::string line = trim(text.substr(start, end - start));
            start = end + 1;
            if (line.empty() || line[0] == ';' || line[0] == '#') continue;
            if (line.front() == '[' && line.back() == ']') {
                preset.sections.push_back({trim(line.substr(1, line.size() - 2)), {}});
                continue;
            }
            const size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            preset.sections.back().entries.emplace_back(trim(line.substr(0, eq)), trim(line.substr(eq + 1)));
        }
        return preset;
    }

    std::string serialize() const {
        std::string out;
        for (const auto& section : sections) {
            if (!section.name.empty()) out += "[" + section.name + "]\n";
            for (const auto& [key, value] : section.entries) out += key + "=" + value + "\n";
        }
        return out;
    }

    const PresetSection* find(const std::string& name) const {
        for (const auto& s : sections)
            if (s.name == name) return &s;
        return nullptr;
    }

    std::string get(const std::string& section, const std::string& key, const std::string& fallback = "") const {
        if (const PresetSection* s = find(section))
            for (const auto& [k, v] : s->entries)
                if (k == key) return v;
        return fallback;
    }

    void set(const std::string& section, const std::string& key, const std::string& value) {
        PresetSection* target = nullptr;
        for (auto& s : sections)
            if (s.name == section) { target = &s; break; }
        if (!target) { sections.push_back({section, {}}); target = &sections.back(); }
        for (auto& [k, v] : target->entries)
            if (k == key) { v = value; return; }
        target->entries.emplace_back(key, value);
    }

    // "Name@File.fx" entries from Techniques=.
    std::vector<std::string> techniques() const { return splitList(get("", "Techniques")); }
    std::vector<std::string> techniqueSorting() const { return splitList(get("", "TechniqueSorting")); }

    // PreprocessorDefinitions=A=1,B -> {{"A","1"},{"B",""}}.
    std::vector<std::pair<std::string, std::string>> definitions() const {
        std::vector<std::pair<std::string, std::string>> out;
        for (const auto& item : splitList(get("", "PreprocessorDefinitions"))) {
            const size_t eq = item.find('=');
            if (eq == std::string::npos) out.emplace_back(item, "");
            else out.emplace_back(trim(item.substr(0, eq)), trim(item.substr(eq + 1)));
        }
        return out;
    }

    static std::vector<float> parseFloats(const std::string& value) {
        std::vector<float> out;
        for (const auto& item : splitList(value)) out.push_back(strtof(item.c_str(), nullptr));
        return out;
    }
    static std::vector<int> parseInts(const std::string& value) {
        std::vector<int> out;
        for (const auto& item : splitList(value)) out.push_back(atoi(item.c_str()));
        return out;
    }
};

}  // namespace PostFx
