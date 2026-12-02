#pragma once

#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace cutefish_kakao {

class Json
{
public:
    enum class Type {
        Null,
        Bool,
        Int,
        Double,
        String,
        Array,
        Object,
    };

    using Array = std::vector<Json>;
    using Object = std::map<std::string, Json>;

    Json() : m_data(nullptr) {}
    Json(std::nullptr_t) : m_data(nullptr) {}
    Json(bool v) : m_data(v) {}
    Json(int v) : m_data(static_cast<int64_t>(v)) {}
    Json(int64_t v) : m_data(v) {}
    Json(double v) : m_data(v) {}
    Json(const char* v) : m_data(v ? std::string(v) : std::string()) {}
    Json(std::string v) : m_data(std::move(v)) {}
    Json(Array v) : m_data(std::move(v)) {}
    Json(Object v) : m_data(std::move(v)) {}

    static Json array() { return Json(Array{}); }
    static Json object() { return Json(Object{}); }

    Type type() const
    {
        if (std::holds_alternative<std::nullptr_t>(m_data)) return Type::Null;
        if (std::holds_alternative<bool>(m_data)) return Type::Bool;
        if (std::holds_alternative<int64_t>(m_data)) return Type::Int;
        if (std::holds_alternative<double>(m_data)) return Type::Double;
        if (std::holds_alternative<std::string>(m_data)) return Type::String;
        if (std::holds_alternative<Array>(m_data)) return Type::Array;
        return Type::Object;
    }

    bool isNull() const { return type() == Type::Null; }
    bool isBool() const { return type() == Type::Bool; }
    bool isNumber() const { return type() == Type::Int || type() == Type::Double; }
    bool isString() const { return type() == Type::String; }
    bool isArray() const { return type() == Type::Array; }
    bool isObject() const { return type() == Type::Object; }

    bool asBool(bool def = false) const
    {
        if (const auto* b = std::get_if<bool>(&m_data)) return *b;
        if (const auto* i = std::get_if<int64_t>(&m_data)) return *i != 0;
        return def;
    }

    int64_t asInt64(int64_t def = 0) const
    {
        if (const auto* i = std::get_if<int64_t>(&m_data)) return *i;
        if (const auto* d = std::get_if<double>(&m_data)) return static_cast<int64_t>(*d);
        if (const auto* b = std::get_if<bool>(&m_data)) return *b ? 1 : 0;
        return def;
    }

    int asInt(int def = 0) const { return static_cast<int>(asInt64(def)); }

    double asDouble(double def = 0.0) const
    {
        if (const auto* d = std::get_if<double>(&m_data)) return *d;
        if (const auto* i = std::get_if<int64_t>(&m_data)) return static_cast<double>(*i);
        return def;
    }

    std::string asString(const std::string& def = {}) const
    {
        if (const auto* s = std::get_if<std::string>(&m_data)) return *s;
        return def;
    }

    const Array& asArray() const
    {
        static const Array empty;
        if (const auto* a = std::get_if<Array>(&m_data)) return *a;
        return empty;
    }

    const Object& asObject() const
    {
        static const Object empty;
        if (const auto* o = std::get_if<Object>(&m_data)) return *o;
        return empty;
    }

    Array& mutableArray()
    {
        if (!isArray()) m_data = Array{};
        return std::get<Array>(m_data);
    }

    Object& mutableObject()
    {
        if (!isObject()) m_data = Object{};
        return std::get<Object>(m_data);
    }

    void push_back(Json v) { mutableArray().push_back(std::move(v)); }

    void set(const std::string& k, Json v) { mutableObject()[k] = std::move(v); }

    bool has(const std::string& k) const
    {
        if (const auto* o = std::get_if<Object>(&m_data)) {
            return o->find(k) != o->end();
        }
        return false;
    }

    const Json& at(const std::string& k) const
    {
        static const Json nullJson;
        if (const auto* o = std::get_if<Object>(&m_data)) {
            auto it = o->find(k);
            if (it != o->end()) return it->second;
        }
        return nullJson;
    }

    std::string dump() const
    {
        std::string out;
        serialize(out);
        return out;
    }

    static bool parse(const std::string& input, Json& out)
    {
        size_t pos = 0;
        skipWs(input, pos);
        if (!parseValue(input, pos, out, 0)) return false;
        skipWs(input, pos);
        return pos == input.size();
    }

    static Json parseOrNull(const std::string& input)
    {
        Json out;
        if (parse(input, out)) return out;
        return Json();
    }

private:
    std::variant<std::nullptr_t, bool, int64_t, double, std::string, Array, Object> m_data;

    static void appendUtf8(std::string& out, uint32_t cp)
    {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0x10FFFF) {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    static void escapeString(std::string& out, const std::string& s)
    {
        out.push_back('"');
        for (unsigned char c : s) {
            switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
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
        out.push_back('"');
    }

    void serialize(std::string& out) const
    {
        switch (type()) {
        case Type::Null:
            out += "null";
            break;
        case Type::Bool:
            out += std::get<bool>(m_data) ? "true" : "false";
            break;
        case Type::Int:
            out += std::to_string(std::get<int64_t>(m_data));
            break;
        case Type::Double: {
            std::ostringstream oss;
            oss << std::get<double>(m_data);
            out += oss.str();
            break;
        }
        case Type::String:
            escapeString(out, std::get<std::string>(m_data));
            break;
        case Type::Array: {
            const auto& arr = std::get<Array>(m_data);
            out.push_back('[');
            for (size_t i = 0; i < arr.size(); ++i) {
                if (i > 0) out.push_back(',');
                arr[i].serialize(out);
            }
            out.push_back(']');
            break;
        }
        case Type::Object: {
            const auto& obj = std::get<Object>(m_data);
            out.push_back('{');
            bool first = true;
            for (const auto& [k, v] : obj) {
                if (!first) out.push_back(',');
                first = false;
                escapeString(out, k);
                out.push_back(':');
                v.serialize(out);
            }
            out.push_back('}');
            break;
        }
        }
    }

    static void skipWs(const std::string& s, size_t& pos)
    {
        while (pos < s.size()) {
            char c = s[pos];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos;
            } else {
                break;
            }
        }
    }

    static bool parseHex4(const std::string& s, size_t& pos, uint32_t& code)
    {
        if (pos + 4 > s.size()) return false;
        code = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s[pos++];
            code <<= 4;
            if (c >= '0' && c <= '9') code |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') code |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') code |= static_cast<uint32_t>(c - 'A' + 10);
            else return false;
        }
        return true;
    }

    static bool parseStringRaw(const std::string& s, size_t& pos, std::string& out)
    {
        if (pos >= s.size() || s[pos] != '"') return false;
        ++pos;
        out.clear();
        while (pos < s.size()) {
            char c = s[pos++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return false;
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (pos >= s.size()) return false;
            char esc = s[pos++];
            switch (esc) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': {
                uint32_t cp = 0;
                if (!parseHex4(s, pos, cp)) return false;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (pos + 2 <= s.size() && s[pos] == '\\' && s[pos + 1] == 'u') {
                        pos += 2;
                        uint32_t low = 0;
                        if (!parseHex4(s, pos, low)) return false;
                        if (low >= 0xDC00 && low <= 0xDFFF) {
                            uint32_t full = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                            appendUtf8(out, full);
                            break;
                        }
                    }
                    return false;
                }
                appendUtf8(out, cp);
                break;
            }
            default:
                return false;
            }
        }
        return false;
    }

    static bool parseNumber(const std::string& s, size_t& pos, Json& out)
    {
        size_t start = pos;
        if (s[pos] == '-') ++pos;
        if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos]))) return false;
        if (s[pos] == '0') {
            ++pos;
        } else {
            while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
        }
        bool isFloat = false;
        if (pos < s.size() && s[pos] == '.') {
            isFloat = true;
            ++pos;
            if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos]))) return false;
            while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
        }
        if (pos < s.size() && (s[pos] == 'e' || s[pos] == 'E')) {
            isFloat = true;
            ++pos;
            if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) ++pos;
            if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos]))) return false;
            while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
        }
        std::string token = s.substr(start, pos - start);
        if (!isFloat) {
            char* endp = nullptr;
            errno = 0;
            long long val = std::strtoll(token.c_str(), &endp, 10);
            if (errno == 0 && endp == token.c_str() + token.size()) {
                out = Json(static_cast<int64_t>(val));
                return true;
            }
        }
        char* endp = nullptr;
        double d = std::strtod(token.c_str(), &endp);
        if (endp != token.c_str() + token.size()) return false;
        out = Json(d);
        return true;
    }

    static bool parseValue(const std::string& s, size_t& pos, Json& out, int depth)
    {
        if (depth > 256 || pos >= s.size()) return false;
        char c = s[pos];
        if (c == 'n' && s.compare(pos, 4, "null") == 0) {
            pos += 4;
            out = Json(nullptr);
            return true;
        }
        if (c == 't' && s.compare(pos, 4, "true") == 0) {
            pos += 4;
            out = Json(true);
            return true;
        }
        if (c == 'f' && s.compare(pos, 5, "false") == 0) {
            pos += 5;
            out = Json(false);
            return true;
        }
        if (c == '"') {
            std::string str;
            if (!parseStringRaw(s, pos, str)) return false;
            out = Json(std::move(str));
            return true;
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            return parseNumber(s, pos, out);
        }
        if (c == '[') {
            ++pos;
            skipWs(s, pos);
            Array arr;
            if (pos < s.size() && s[pos] == ']') {
                ++pos;
                out = Json(std::move(arr));
                return true;
            }
            while (pos < s.size()) {
                Json item;
                if (!parseValue(s, pos, item, depth + 1)) return false;
                arr.push_back(std::move(item));
                skipWs(s, pos);
                if (pos < s.size() && s[pos] == ',') {
                    ++pos;
                    skipWs(s, pos);
                    continue;
                }
                if (pos < s.size() && s[pos] == ']') {
                    ++pos;
                    out = Json(std::move(arr));
                    return true;
                }
                return false;
            }
            return false;
        }
        if (c == '{') {
            ++pos;
            skipWs(s, pos);
            Object obj;
            if (pos < s.size() && s[pos] == '}') {
                ++pos;
                out = Json(std::move(obj));
                return true;
            }
            while (pos < s.size()) {
                std::string key;
                if (!parseStringRaw(s, pos, key)) return false;
                skipWs(s, pos);
                if (pos >= s.size() || s[pos] != ':') return false;
                ++pos;
                skipWs(s, pos);
                Json val;
                if (!parseValue(s, pos, val, depth + 1)) return false;
                obj[std::move(key)] = std::move(val);
                skipWs(s, pos);
                if (pos < s.size() && s[pos] == ',') {
                    ++pos;
                    skipWs(s, pos);
                    continue;
                }
                if (pos < s.size() && s[pos] == '}') {
                    ++pos;
                    out = Json(std::move(obj));
                    return true;
                }
                return false;
            }
            return false;
        }
        return false;
    }
};

} // namespace cutefish_kakao
