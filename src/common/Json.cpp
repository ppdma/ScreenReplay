#include "common/Json.h"

#include "common/Common.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace sr {

Json::Json(const std::wstring& v) : type_(Type::String), str_(WideToUtf8(v)) {}

namespace {

const Json kNull;

struct Parser {
    const std::string& s;
    size_t pos = 0;
    std::string err;

    void SkipWs() {
        while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) ++pos;
    }
    bool Fail(const std::string& m) {
        if (err.empty()) err = m + " at offset " + std::to_string(pos);
        return false;
    }
    bool ParseValue(Json& out, int depth) {
        if (depth > 64) return Fail("nesting too deep");
        SkipWs();
        if (pos >= s.size()) return Fail("unexpected end of input");
        const char c = s[pos];
        if (c == '{') return ParseObject(out, depth);
        if (c == '[') return ParseArray(out, depth);
        if (c == '"') {
            std::string str;
            if (!ParseString(str)) return false;
            out = Json(str);
            return true;
        }
        if (c == 't' && s.compare(pos, 4, "true") == 0) { pos += 4; out = Json(true); return true; }
        if (c == 'f' && s.compare(pos, 5, "false") == 0) { pos += 5; out = Json(false); return true; }
        if (c == 'n' && s.compare(pos, 4, "null") == 0) { pos += 4; out = Json(); return true; }
        if (c == '-' || (c >= '0' && c <= '9')) return ParseNumber(out);
        return Fail("unexpected character");
    }
    bool ParseNumber(Json& out) {
        const char* begin = s.c_str() + pos;
        char* end = nullptr;
        const double v = std::strtod(begin, &end);
        if (end == begin) return Fail("invalid number");
        pos += static_cast<size_t>(end - begin);
        out = Json(v);
        return true;
    }
    bool ParseString(std::string& out) {
        if (s[pos] != '"') return Fail("expected string");
        ++pos;
        out.clear();
        while (pos < s.size()) {
            char c = s[pos++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos >= s.size()) return Fail("bad escape");
                const char e = s[pos++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        if (pos + 4 > s.size()) return Fail("bad unicode escape");
                        unsigned code = 0;
                        for (int i = 0; i < 4; ++i) {
                            const char h = s[pos++];
                            code <<= 4;
                            if (h >= '0' && h <= '9') code |= static_cast<unsigned>(h - '0');
                            else if (h >= 'a' && h <= 'f') code |= static_cast<unsigned>(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') code |= static_cast<unsigned>(h - 'A' + 10);
                            else return Fail("bad hex digit");
                        }
                        wchar_t wc = static_cast<wchar_t>(code);
                        out += WideToUtf8(std::wstring(1, wc));
                        break;
                    }
                    default: return Fail("unknown escape");
                }
            } else {
                out.push_back(c);
            }
        }
        return Fail("unterminated string");
    }
    bool ParseArray(Json& out, int depth) {
        ++pos;
        out = Json::Array();
        SkipWs();
        if (pos < s.size() && s[pos] == ']') { ++pos; return true; }
        while (true) {
            Json v;
            if (!ParseValue(v, depth + 1)) return false;
            out.Push(v);
            SkipWs();
            if (pos >= s.size()) return Fail("unterminated array");
            if (s[pos] == ',') { ++pos; continue; }
            if (s[pos] == ']') { ++pos; return true; }
            return Fail("expected ',' or ']'");
        }
    }
    bool ParseObject(Json& out, int depth) {
        ++pos;
        out = Json::Object();
        SkipWs();
        if (pos < s.size() && s[pos] == '}') { ++pos; return true; }
        while (true) {
            SkipWs();
            if (pos >= s.size() || s[pos] != '"') return Fail("expected key string");
            std::string key;
            if (!ParseString(key)) return false;
            SkipWs();
            if (pos >= s.size() || s[pos] != ':') return Fail("expected ':'");
            ++pos;
            Json v;
            if (!ParseValue(v, depth + 1)) return false;
            out.Set(key, v);
            SkipWs();
            if (pos >= s.size()) return Fail("unterminated object");
            if (s[pos] == ',') { ++pos; continue; }
            if (s[pos] == '}') { ++pos; return true; }
            return Fail("expected ',' or '}'");
        }
    }
};

std::string Escape(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 8);
    for (unsigned char c : in) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

}  // namespace

Json Json::Parse(const std::string& text, std::string* err) {
    Parser p{text, 0, {}};
    Json out;
    p.SkipWs();
    if (!p.ParseValue(out, 0)) {
        if (err) *err = p.err;
        return Json();
    }
    p.SkipWs();
    if (p.pos != text.size()) {
        if (err) *err = "trailing characters at offset " + std::to_string(p.pos);
        return Json();
    }
    return out;
}

bool Json::Has(const std::string& key) const {
    return type_ == Type::Object && obj_.count(key) > 0;
}

const Json* Json::Find(const std::string& key) const {
    if (type_ != Type::Object) return nullptr;
    auto it = obj_.find(key);
    return it == obj_.end() ? nullptr : &it->second;
}

Json& Json::operator[](const std::string& key) {
    if (type_ != Type::Object) {
        type_ = Type::Object;
        obj_.clear();
    }
    return obj_[key];
}

const Json& Json::At(const std::string& key) const {
    const Json* j = Find(key);
    return j ? *j : kNull;
}

bool Json::GetBool(const std::string& key, bool def) const {
    const Json* j = Find(key);
    return j && j->type_ == Type::Bool ? j->bool_ : def;
}
int Json::GetInt(const std::string& key, int def) const {
    const Json* j = Find(key);
    return j && j->type_ == Type::Number ? static_cast<int>(j->num_) : def;
}
int64_t Json::GetInt64(const std::string& key, int64_t def) const {
    const Json* j = Find(key);
    return j && j->type_ == Type::Number ? static_cast<int64_t>(j->num_) : def;
}
double Json::GetDouble(const std::string& key, double def) const {
    const Json* j = Find(key);
    return j && j->type_ == Type::Number ? j->num_ : def;
}
std::string Json::GetString(const std::string& key, const std::string& def) const {
    const Json* j = Find(key);
    return j && j->type_ == Type::String ? j->str_ : def;
}

void Json::Set(const std::string& key, const Json& v) {
    if (type_ != Type::Object) {
        type_ = Type::Object;
        obj_.clear();
    }
    obj_[key] = v;
}

void Json::Push(const Json& v) {
    if (type_ != Type::Array) {
        type_ = Type::Array;
        arr_.clear();
    }
    arr_.push_back(v);
}

std::string Json::Dump(int indent) const {
    std::string out;
    DumpImpl(out, indent, 0);
    return out;
}

void Json::DumpImpl(std::string& out, int indent, int depth) const {
    auto nl = [&](int d) {
        if (indent > 0) {
            out.push_back('\n');
            out.append(static_cast<size_t>(indent * d), ' ');
        }
    };
    switch (type_) {
        case Type::Null: out += "null"; break;
        case Type::Bool: out += bool_ ? "true" : "false"; break;
        case Type::Number: {
            char buf[64];
            if (std::isfinite(num_) && num_ == std::floor(num_) && std::fabs(num_) < 9.0e15) {
                std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(num_));
            } else if (std::isfinite(num_)) {
                std::snprintf(buf, sizeof(buf), "%.10g", num_);
            } else {
                std::snprintf(buf, sizeof(buf), "0");
            }
            out += buf;
            break;
        }
        case Type::String: out.push_back('"'); out += Escape(str_); out.push_back('"'); break;
        case Type::Array: {
            if (arr_.empty()) { out += "[]"; break; }
            out.push_back('[');
            for (size_t i = 0; i < arr_.size(); ++i) {
                if (i) out.push_back(',');
                nl(depth + 1);
                arr_[i].DumpImpl(out, indent, depth + 1);
            }
            nl(depth);
            out.push_back(']');
            break;
        }
        case Type::Object: {
            if (obj_.empty()) { out += "{}"; break; }
            out.push_back('{');
            bool first = true;
            for (const auto& kv : obj_) {
                if (!first) out.push_back(',');
                first = false;
                nl(depth + 1);
                out.push_back('"');
                out += Escape(kv.first);
                out += "\":";
                if (indent > 0) out.push_back(' ');
                kv.second.DumpImpl(out, indent, depth + 1);
            }
            nl(depth);
            out.push_back('}');
            break;
        }
    }
}

}  // namespace sr
