#pragma once
// A small JSON reader/writer for the emulator's configuration (the backends list),
// its identity report and the traffic log. Objects keep insertion order so output
// matches Python's json.dumps(separators=(",", ":")).
#include "won/bytes.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace won {

class Json {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };
    Json() = default;
    Json(bool b) : type_(Type::Bool), b_(b) {}
    Json(int v) : type_(Type::Number), n_(v), i_(v), isInt_(true) {}
    Json(int64_t v) : type_(Type::Number), n_((double)v), i_(v), isInt_(true) {}
    Json(uint64_t v) : type_(Type::Number), n_((double)v), i_((int64_t)v), isInt_(true) {}
    Json(double v) : type_(Type::Number), n_(v) {}
    Json(const char* s) : type_(Type::String), s_(s) {}
    Json(const std::string& s) : type_(Type::String), s_(s) {}
    static Json array() { Json j; j.type_ = Type::Array; return j; }
    static Json object() { Json j; j.type_ = Type::Object; return j; }

    Type type() const { return type_; }
    bool isNull() const { return type_ == Type::Null; }
    bool isBool() const { return type_ == Type::Bool; }
    bool isString() const { return type_ == Type::String; }
    bool isArray() const { return type_ == Type::Array; }
    bool isObject() const { return type_ == Type::Object; }
    bool asBool() const { return b_; }
    const std::string& asString() const { return s_; }
    int64_t asInt() const { return isInt_ ? i_ : (int64_t)n_; }
    double asNumber() const { return n_; }

    // Arrays / objects.
    void push(Json v) { items_.push_back(std::move(v)); }
    void set(const std::string& key, Json v);
    const std::vector<Json>& items() const { return items_; }
    const std::vector<std::pair<std::string, Json>>& members() const { return members_; }
    const Json* find(const std::string& key) const;

    // Compact dump; throws nothing. Parse throws WonError on malformed input.
    std::string dump() const;
    static Json parse(const std::string& text);

private:
    Type type_ = Type::Null;
    bool b_ = false, isInt_ = false;
    double n_ = 0;
    int64_t i_ = 0;
    std::string s_;
    std::vector<Json> items_;
    std::vector<std::pair<std::string, Json>> members_;
    void dumpTo(std::string& out) const;
};

}  // namespace won
