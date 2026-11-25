#pragma once

#include <cctype>
#include <cstdint>
#include <iomanip>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace proj62::json {

class Value {
public:
    enum class Type { null_t, bool_t, int_t, uint_t, double_t, string_t, array_t, object_t };

    using Array = std::vector<Value>;
    using Object = std::vector<std::pair<std::string, Value>>;

    Value() = default;
    Value(std::nullptr_t) : type_(Type::null_t) {}
    Value(bool b) : type_(Type::bool_t), bool_(b) {}
    Value(int i) : type_(Type::int_t), int_(i) {}
    Value(std::int64_t i) : type_(Type::int_t), int_(i) {}
    Value(std::uint64_t u) : type_(Type::uint_t), uint_(u) {}
    Value(std::uint32_t u) : type_(Type::uint_t), uint_(u) {}
    Value(double d) : type_(Type::double_t), double_(d) {}
    Value(const char* s) : type_(Type::string_t), string_(s ? s : "") {}
    Value(std::string s) : type_(Type::string_t), string_(std::move(s)) {}
    Value(std::string_view s) : type_(Type::string_t), string_(s) {}
    Value(Array a) : type_(Type::array_t), array_(std::move(a)) {}
    Value(Object o) : type_(Type::object_t), object_(std::move(o)) {}

    static Value array() { return Value(Array{}); }
    static Value object() { return Value(Object{}); }

    Type type() const { return type_; }
    bool is_null() const { return type_ == Type::null_t; }
    bool is_bool() const { return type_ == Type::bool_t; }
    bool is_number() const {
        return type_ == Type::int_t || type_ == Type::uint_t || type_ == Type::double_t;
    }
    bool is_string() const { return type_ == Type::string_t; }
    bool is_array() const { return type_ == Type::array_t; }
    bool is_object() const { return type_ == Type::object_t; }

    bool as_bool(bool def = false) const { return is_bool() ? bool_ : def; }
    std::int64_t as_int64(std::int64_t def = 0) const {
        if (type_ == Type::int_t) return int_;
        if (type_ == Type::uint_t) return static_cast<std::int64_t>(uint_);
        if (type_ == Type::double_t) return static_cast<std::int64_t>(double_);
        return def;
    }
    std::uint64_t as_uint64(std::uint64_t def = 0) const {
        if (type_ == Type::uint_t) return uint_;
        if (type_ == Type::int_t && int_ >= 0) return static_cast<std::uint64_t>(int_);
        if (type_ == Type::double_t && double_ >= 0) return static_cast<std::uint64_t>(double_);
        return def;
    }
    const std::string& as_string() const { return string_; }
    const Array& as_array() const { return array_; }
    const Object& as_object() const { return object_; }

    void push_back(Value v) {
        if (type_ != Type::array_t) {
            type_ = Type::array_t;
            array_.clear();
        }
        array_.push_back(std::move(v));
    }

    Value& set(std::string key, Value v) {
        if (type_ != Type::object_t) {
            type_ = Type::object_t;
            object_.clear();
        }
        for (auto& [k, val] : object_) {
            if (k == key) {
                val = std::move(v);
                return val;
            }
        }
        object_.emplace_back(std::move(key), std::move(v));
        return object_.back().second;
    }

    const Value* get(std::string_view key) const {
        if (type_ != Type::object_t) return nullptr;
        for (const auto& [k, val] : object_) {
            if (k == key) return &val;
        }
        return nullptr;
    }

    std::string dump(int indent = -1) const {
        std::ostringstream os;
        write_to(os, indent, 0);
        return os.str();
    }

    static std::optional<Value> parse(std::string_view input) {
        std::size_t pos = 0;
        auto val = parse_value(input, pos);
        if (!val) return std::nullopt;
        skip_ws(input, pos);
        if (pos != input.size()) return std::nullopt;
        return val;
    }

private:
    static void escape_string(std::ostream& os, std::string_view s) {
        os << '"';
        for (unsigned char c : s) {
            switch (c) {
            case '"': os << "\\\""; break;
            case '\\': os << "\\\\"; break;
            case '\b': os << "\\b"; break;
            case '\f': os << "\\f"; break;
            case '\n': os << "\\n"; break;
            case '\r': os << "\\r"; break;
            case '\t': os << "\\t"; break;
            default:
                if (c < 0x20u) {
                    static constexpr char kHex[] = "0123456789abcdef";
                    os << "\\u00" << kHex[c >> 4] << kHex[c & 0x0fu];
                } else {
                    os << static_cast<char>(c);
                }
            }
        }
        os << '"';
    }

    static void write_indent(std::ostream& os, int indent, int depth) {
        for (int i = 0; i < indent * depth; ++i) os << ' ';
    }

    void write_to(std::ostream& os, int indent, int depth) const {
        switch (type_) {
        case Type::null_t: os << "null"; break;
        case Type::bool_t: os << (bool_ ? "true" : "false"); break;
        case Type::int_t: os << int_; break;
        case Type::uint_t: os << uint_; break;
        case Type::double_t: os << double_; break;
        case Type::string_t: escape_string(os, string_); break;
        case Type::array_t:
            os << '[';
            if (!array_.empty()) {
                for (std::size_t i = 0; i < array_.size(); ++i) {
                    if (i > 0) os << ',';
                    if (indent >= 0) {
                        os << '\n';
                        write_indent(os, indent, depth + 1);
                    }
                    array_[i].write_to(os, indent, depth + 1);
                }
                if (indent >= 0) {
                    os << '\n';
                    write_indent(os, indent, depth);
                }
            }
            os << ']';
            break;
        case Type::object_t:
            os << '{';
            if (!object_.empty()) {
                for (std::size_t i = 0; i < object_.size(); ++i) {
                    if (i > 0) os << ',';
                    if (indent >= 0) {
                        os << '\n';
                        write_indent(os, indent, depth + 1);
                    }
                    escape_string(os, object_[i].first);
                    os << (indent >= 0 ? ": " : ":");
                    object_[i].second.write_to(os, indent, depth + 1);
                }
                if (indent >= 0) {
                    os << '\n';
                    write_indent(os, indent, depth);
                }
            }
            os << '}';
            break;
        }
    }

    static void skip_ws(std::string_view s, std::size_t& pos) {
        while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) ++pos;
    }

    static std::optional<std::string> parse_string(std::string_view s, std::size_t& pos) {
        if (pos >= s.size() || s[pos] != '"') return std::nullopt;
        ++pos;
        std::string out;
        while (pos < s.size()) {
            const char c = s[pos++];
            if (c == '"') return out;
            if (c == '\\') {
                if (pos >= s.size()) return std::nullopt;
                const char esc = s[pos++];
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
                    if (pos + 4 > s.size()) return std::nullopt;
                    std::uint32_t cp = 0;
                    for (int k = 0; k < 4; ++k) {
                        const char h = s[pos++];
                        cp <<= 4;
                        if (h >= '0' && h <= '9') cp |= static_cast<std::uint32_t>(h - '0');
                        else if (h >= 'a' && h <= 'f') cp |= static_cast<std::uint32_t>(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') cp |= static_cast<std::uint32_t>(h - 'A' + 10);
                        else return std::nullopt;
                    }
                    if (cp <= 0x7Fu) {
                        out.push_back(static_cast<char>(cp));
                    } else if (cp <= 0x7FFu) {
                        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
                        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                    } else {
                        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
                        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                    }
                    break;
                }
                default: return std::nullopt;
                }
            } else {
                out.push_back(c);
            }
        }
        return std::nullopt;
    }

    static std::optional<Value> parse_value(std::string_view s, std::size_t& pos) {
        skip_ws(s, pos);
        if (pos >= s.size()) return std::nullopt;
        const char c = s[pos];
        if (c == '"') {
            auto str = parse_string(s, pos);
            if (!str) return std::nullopt;
            return Value(std::move(*str));
        }
        if (c == '{') {
            ++pos;
            Object obj;
            skip_ws(s, pos);
            if (pos < s.size() && s[pos] == '}') {
                ++pos;
                return Value(std::move(obj));
            }
            while (pos < s.size()) {
                skip_ws(s, pos);
                auto key = parse_string(s, pos);
                if (!key) return std::nullopt;
                skip_ws(s, pos);
                if (pos >= s.size() || s[pos] != ':') return std::nullopt;
                ++pos;
                auto val = parse_value(s, pos);
                if (!val) return std::nullopt;
                obj.emplace_back(std::move(*key), std::move(*val));
                skip_ws(s, pos);
                if (pos < s.size() && s[pos] == ',') {
                    ++pos;
                    continue;
                }
                if (pos < s.size() && s[pos] == '}') {
                    ++pos;
                    return Value(std::move(obj));
                }
                return std::nullopt;
            }
            return std::nullopt;
        }
        if (c == '[') {
            ++pos;
            Array arr;
            skip_ws(s, pos);
            if (pos < s.size() && s[pos] == ']') {
                ++pos;
                return Value(std::move(arr));
            }
            while (pos < s.size()) {
                auto val = parse_value(s, pos);
                if (!val) return std::nullopt;
                arr.push_back(std::move(*val));
                skip_ws(s, pos);
                if (pos < s.size() && s[pos] == ',') {
                    ++pos;
                    continue;
                }
                if (pos < s.size() && s[pos] == ']') {
                    ++pos;
                    return Value(std::move(arr));
                }
                return std::nullopt;
            }
            return std::nullopt;
        }
        if (s.substr(pos, 4) == "true") {
            pos += 4;
            return Value(true);
        }
        if (s.substr(pos, 5) == "false") {
            pos += 5;
            return Value(false);
        }
        if (s.substr(pos, 4) == "null") {
            pos += 4;
            return Value(nullptr);
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            const std::size_t start = pos;
            bool negative = false;
            if (s[pos] == '-') {
                negative = true;
                ++pos;
            }
            while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
            bool is_float = false;
            if (pos < s.size() && s[pos] == '.') {
                is_float = true;
                ++pos;
                while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
            }
            if (pos < s.size() && (s[pos] == 'e' || s[pos] == 'E')) {
                is_float = true;
                ++pos;
                if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) ++pos;
                while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
            }
            const std::string token(s.substr(start, pos - start));
            try {
                if (is_float) return Value(std::stod(token));
                if (negative) return Value(static_cast<std::int64_t>(std::stoll(token)));
                return Value(static_cast<std::uint64_t>(std::stoull(token)));
            } catch (...) {
                return std::nullopt;
            }
        }
        return std::nullopt;
    }

    Type type_ = Type::null_t;
    bool bool_ = false;
    std::int64_t int_ = 0;
    std::uint64_t uint_ = 0;
    double double_ = 0.0;
    std::string string_;
    Array array_;
    Object object_;
};

} // namespace proj62::json
