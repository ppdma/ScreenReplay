// Minimal dependency-free JSON value/parser/serializer used for settings and cache files.
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace sr {

class Json {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    Json() = default;
    Json(std::nullptr_t) {}
    Json(bool v) : type_(Type::Bool), bool_(v) {}
    Json(int v) : type_(Type::Number), num_(v) {}
    Json(int64_t v) : type_(Type::Number), num_(static_cast<double>(v)) {}
    Json(uint32_t v) : type_(Type::Number), num_(v) {}
    Json(double v) : type_(Type::Number), num_(v) {}
    Json(const char* v) : type_(Type::String), str_(v ? v : "") {}
    Json(const std::string& v) : type_(Type::String), str_(v) {}
    Json(const std::wstring& v);

    static Json Object() { Json j; j.type_ = Type::Object; return j; }
    static Json Array() { Json j; j.type_ = Type::Array; return j; }
    static Json Parse(const std::string& text, std::string* err = nullptr);

    Type GetType() const { return type_; }
    bool IsNull() const { return type_ == Type::Null; }
    bool IsObject() const { return type_ == Type::Object; }
    bool IsArray() const { return type_ == Type::Array; }
    bool IsString() const { return type_ == Type::String; }

    bool AsBool(bool def = false) const { return type_ == Type::Bool ? bool_ : def; }
    double AsDouble(double def = 0.0) const { return type_ == Type::Number ? num_ : def; }
    int AsInt(int def = 0) const { return type_ == Type::Number ? static_cast<int>(num_) : def; }
    int64_t AsInt64(int64_t def = 0) const { return type_ == Type::Number ? static_cast<int64_t>(num_) : def; }
    const std::string& AsString() const { return str_; }

    // Object access.
    bool Has(const std::string& key) const;
    const Json* Find(const std::string& key) const;
    Json& operator[](const std::string& key);  // creates object if null
    const Json& At(const std::string& key) const;

    // Convenience typed getters with defaults (missing or wrong type -> default).
    bool GetBool(const std::string& key, bool def = false) const;
    int GetInt(const std::string& key, int def = 0) const;
    int64_t GetInt64(const std::string& key, int64_t def = 0) const;
    double GetDouble(const std::string& key, double def = 0.0) const;
    std::string GetString(const std::string& key, const std::string& def = "") const;

    void Set(const std::string& key, const Json& v);
    void Set(const std::string& key, bool v) { Set(key, Json(v)); }
    void Set(const std::string& key, int v) { Set(key, Json(v)); }
    void Set(const std::string& key, int64_t v) { Set(key, Json(v)); }
    void Set(const std::string& key, double v) { Set(key, Json(v)); }
    void Set(const std::string& key, const std::string& v) { Set(key, Json(v)); }
    void Set(const std::string& key, const char* v) { Set(key, Json(v)); }
    void Set(const std::string& key, const std::wstring& v) { Set(key, Json(v)); }

    // Array access.
    void Push(const Json& v);
    size_t Size() const { return type_ == Type::Array ? arr_.size() : (type_ == Type::Object ? obj_.size() : 0); }
    const Json& operator[](size_t i) const { return arr_.at(i); }
    Json& operator[](size_t i) { return arr_.at(i); }
    const std::vector<Json>& Items() const { return arr_; }
    const std::map<std::string, Json>& Members() const { return obj_; }

    std::string Dump(int indent = 2) const;

private:
    void DumpImpl(std::string& out, int indent, int depth) const;

    Type type_ = Type::Null;
    bool bool_ = false;
    double num_ = 0.0;
    std::string str_;
    std::vector<Json> arr_;
    std::map<std::string, Json> obj_;
};

}  // namespace sr
