#pragma once

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace la {

// Minimal self-contained JSON value: parser, dumper, no external deps.
class Json {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    Json() = default;
    Json(std::nullptr_t) {}
    Json(bool b) : type_(Type::Bool), bool_(b) {}
    Json(int n) : type_(Type::Number), num_(n) {}
    Json(long long n) : type_(Type::Number), num_(static_cast<double>(n)) {}
    Json(double n) : type_(Type::Number), num_(n) {}
    Json(const char* s) : type_(Type::String), str_(s) {}
    Json(std::string s) : type_(Type::String), str_(std::move(s)) {}

    static Json array() { Json j; j.type_ = Type::Array; return j; }
    static Json object() { Json j; j.type_ = Type::Object; return j; }

    Type type() const { return type_; }
    bool is_null() const { return type_ == Type::Null; }
    bool is_bool() const { return type_ == Type::Bool; }
    bool is_number() const { return type_ == Type::Number; }
    bool is_string() const { return type_ == Type::String; }
    bool is_array() const { return type_ == Type::Array; }
    bool is_object() const { return type_ == Type::Object; }

    bool as_bool(bool def = false) const { return is_bool() ? bool_ : def; }
    double as_number(double def = 0.0) const { return is_number() ? num_ : def; }
    long long as_int(long long def = 0) const { return is_number() ? static_cast<long long>(num_) : def; }
    const std::string& as_string() const {
        static const std::string empty;
        return is_string() ? str_ : empty;
    }

    std::size_t size() const {
        if (is_array()) return arr_.size();
        if (is_object()) return obj_.size();
        return 0;
    }

    const Json& at(std::size_t i) const {
        static const Json null;
        if (!is_array() || i >= arr_.size()) return null;
        return arr_[i];
    }

    Json& push_back(Json v) {
        type_ = Type::Array;
        arr_.push_back(std::move(v));
        return arr_.back();
    }

    bool contains(const std::string& key) const {
        if (!is_object()) return false;
        for (const auto& kv : obj_)
            if (kv.first == key) return true;
        return false;
    }

    const Json& at(const std::string& key) const {
        static const Json null;
        if (!is_object()) return null;
        for (const auto& kv : obj_)
            if (kv.first == key) return kv.second;
        return null;
    }

    Json& set(const std::string& key, Json v) {
        type_ = Type::Object;
        for (auto& kv : obj_)
            if (kv.first == key) {
                kv.second = std::move(v);
                return kv.second;
            }
        obj_.emplace_back(key, std::move(v));
        return obj_.back().second;
    }

    const std::vector<std::pair<std::string, Json>>& items() const { return obj_; }
    const std::vector<Json>& entries() const { return arr_; }

    std::string dump(int indent = -1) const;

    // Throws std::runtime_error on malformed input.
    static Json parse(const std::string& text);

private:
    Type type_ = Type::Null;
    bool bool_ = false;
    double num_ = 0.0;
    std::string str_;
    std::vector<Json> arr_;
    std::vector<std::pair<std::string, Json>> obj_;
};

}  // namespace la
