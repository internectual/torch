#include "won/won_json.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace won {

void Json::set(const std::string& key, Json v) {
    for (auto& m : members_)
        if (m.first == key) {
            m.second = std::move(v);
            return;
        }
    members_.emplace_back(key, std::move(v));
}

const Json* Json::find(const std::string& key) const {
    for (const auto& m : members_)
        if (m.first == key) return &m.second;
    return nullptr;
}

static void dumpString(const std::string& s, std::string& out) {
    out += '"';
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char b[8];
                snprintf(b, sizeof b, "\\u%04x", c);
                out += b;
            } else if (c < 0x80) {
                out += (char)c;
            } else {
                // Python's ensure_ascii escapes everything beyond ASCII as \uXXXX.
                uint32_t cp = c;
                size_t extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
                cp &= c >= 0xF0 ? 0x07 : c >= 0xE0 ? 0x0F : 0x1F;
                for (size_t k = 0; k < extra && i + 1 < s.size(); ++k) cp = (cp << 6) | ((unsigned char)s[++i] & 0x3F);
                char b[16];
                if (cp >= 0x10000) {
                    cp -= 0x10000;
                    snprintf(b, sizeof b, "\\u%04x\\u%04x", 0xD800 + (cp >> 10), 0xDC00 + (cp & 0x3FF));
                } else {
                    snprintf(b, sizeof b, "\\u%04x", cp);
                }
                out += b;
            }
        }
    }
    out += '"';
}

void Json::dumpTo(std::string& out) const {
    switch (type_) {
    case Type::Null: out += "null"; break;
    case Type::Bool: out += b_ ? "true" : "false"; break;
    case Type::Number: {
        char b[40];
        if (isInt_) snprintf(b, sizeof b, "%lld", (long long)i_);
        else snprintf(b, sizeof b, "%.17g", n_);
        out += b;
        break;
    }
    case Type::String: dumpString(s_, out); break;
    case Type::Array:
        out += '[';
        for (size_t i = 0; i < items_.size(); ++i) {
            if (i) out += ',';
            items_[i].dumpTo(out);
        }
        out += ']';
        break;
    case Type::Object:
        out += '{';
        for (size_t i = 0; i < members_.size(); ++i) {
            if (i) out += ',';
            dumpString(members_[i].first, out);
            out += ':';
            members_[i].second.dumpTo(out);
        }
        out += '}';
        break;
    }
}

std::string Json::dump() const {
    std::string out;
    dumpTo(out);
    return out;
}

namespace {
struct Parser {
    const std::string& t;
    size_t i = 0;
    explicit Parser(const std::string& text) : t(text) {}
    [[noreturn]] void fail(const char* m) { throw WonError(std::string("invalid JSON: ") + m); }
    void ws() { while (i < t.size() && isspace((unsigned char)t[i])) ++i; }
    bool eat(char c) {
        ws();
        if (i < t.size() && t[i] == c) { ++i; return true; }
        return false;
    }
    std::string str() {
        std::string out;
        if (!eat('"')) fail("string expected");
        while (i < t.size() && t[i] != '"') {
            if (t[i] == '\\') {
                if (++i >= t.size()) fail("bad escape");
                switch (t[i]) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'u': {
                    if (i + 4 >= t.size()) fail("bad \\u");
                    uint32_t cp = (uint32_t)strtoul(t.substr(i + 1, 4).c_str(), nullptr, 16);
                    i += 4;
                    if (cp >= 0xD800 && cp < 0xDC00 && i + 6 < t.size() && t[i + 1] == '\\' && t[i + 2] == 'u') {
                        uint32_t lo = (uint32_t)strtoul(t.substr(i + 3, 4).c_str(), nullptr, 16);
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        i += 6;
                    }
                    if (cp < 0x80) out += (char)cp;
                    else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3F)); }
                    else if (cp < 0x10000) {
                        out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F));
                    } else {
                        out += (char)(0xF0 | (cp >> 18)); out += (char)(0x80 | ((cp >> 12) & 0x3F));
                        out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F));
                    }
                    break;
                }
                default: out += t[i]; break;
                }
                ++i;
            } else {
                out += t[i++];
            }
        }
        if (i >= t.size()) fail("unterminated string");
        ++i;
        return out;
    }
    Json value() {
        ws();
        if (i >= t.size()) fail("unexpected end");
        char c = t[i];
        if (c == '"') return Json(str());
        if (c == '{') {
            ++i;
            Json o = Json::object();
            if (eat('}')) return o;
            for (;;) {
                ws();
                std::string k = str();
                if (!eat(':')) fail("':' expected");
                o.set(k, value());
                if (eat(',')) continue;
                if (eat('}')) return o;
                fail("',' or '}' expected");
            }
        }
        if (c == '[') {
            ++i;
            Json a = Json::array();
            if (eat(']')) return a;
            for (;;) {
                a.push(value());
                if (eat(',')) continue;
                if (eat(']')) return a;
                fail("',' or ']' expected");
            }
        }
        if (t.compare(i, 4, "true") == 0) { i += 4; return Json(true); }
        if (t.compare(i, 5, "false") == 0) { i += 5; return Json(false); }
        if (t.compare(i, 4, "null") == 0) { i += 4; return Json(); }
        size_t j = i;
        while (j < t.size() && (isdigit((unsigned char)t[j]) || strchr("+-.eE", t[j]))) ++j;
        if (j == i) fail("unexpected character");
        const std::string num = t.substr(i, j - i);
        i = j;
        if (num.find_first_of(".eE") == std::string::npos) return Json((int64_t)atoll(num.c_str()));
        return Json(atof(num.c_str()));
    }
};
}  // namespace

Json Json::parse(const std::string& text) {
    Parser p(text);
    Json v = p.value();
    p.ws();
    if (p.i != text.size()) p.fail("trailing data");
    return v;
}

}  // namespace won
