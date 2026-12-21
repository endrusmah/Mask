// Minimal UTF-8 JSON reader/writer (see include/graph/json_lite.hpp for the guarantees).

#include "graph/json_lite.hpp"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <system_error>

namespace mask::graph::json {

// =====================================================================================
//  Value helpers
// =====================================================================================

Value Value::Bool(bool b) {
    Value v;
    v.type = Type::Bool;
    v.boolean = b;
    return v;
}

Value Value::Num(double d) {
    Value v;
    v.type = Type::Number;
    v.number = d;
    return v;
}

Value Value::Str(std::string_view s) {
    Value v;
    v.type = Type::String;
    v.str.assign(s);
    return v;
}

Value Value::Array() {
    Value v;
    v.type = Type::Array;
    return v;
}

Value Value::Object() {
    Value v;
    v.type = Type::Object;
    return v;
}

Value& Value::Add(std::string_view key, Value v) {
    type = Type::Object;
    obj.push_back(Member{std::string(key), std::move(v)});
    return obj.back().value;
}

Value& Value::Push(Value v) {
    type = Type::Array;
    arr.push_back(std::move(v));
    return arr.back();
}

const Value* Value::Find(std::string_view key) const noexcept {
    if (type != Type::Object) {
        return nullptr;
    }
    for (const Member& m : obj) {
        if (m.key == key) {
            return &m.value;
        }
    }
    return nullptr;
}

const Value* Value::At(size_t idx) const noexcept {
    if (type != Type::Array || idx >= arr.size()) {
        return nullptr;
    }
    return &arr[idx];
}

double Value::AsNum(double def) const noexcept {
    if (type == Type::Number) {
        return number;
    }
    if (type == Type::Bool) {
        return boolean ? 1.0 : 0.0;
    }
    return def;
}

bool Value::AsBool(bool def) const noexcept {
    if (type == Type::Bool) {
        return boolean;
    }
    if (type == Type::Number) {
        return number != 0.0;
    }
    return def;
}

std::string Value::AsStr(std::string_view def) const {
    if (type == Type::String) {
        return str;
    }
    return std::string(def);
}

double Value::NumOr(std::string_view key, double def) const noexcept {
    const Value* v = Find(key);
    return v != nullptr ? v->AsNum(def) : def;
}

bool Value::BoolOr(std::string_view key, bool def) const noexcept {
    const Value* v = Find(key);
    return v != nullptr ? v->AsBool(def) : def;
}

std::string Value::StrOr(std::string_view key, std::string_view def) const {
    const Value* v = Find(key);
    return v != nullptr ? v->AsStr(def) : std::string(def);
}

// =====================================================================================
//  Reader
// =====================================================================================

namespace {

void AppendUtf8(std::string& out, uint32_t cp) {
    if (cp > 0x10FFFFU || (cp >= 0xD800U && cp <= 0xDFFFU)) {
        cp = 0xFFFDU;
    }
    if (cp < 0x80U) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800U) {
        out.push_back(static_cast<char>(0xC0U | (cp >> 6)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp < 0x10000U) {
        out.push_back(static_cast<char>(0xE0U | (cp >> 12)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else {
        out.push_back(static_cast<char>(0xF0U | (cp >> 18)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 12) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    }
}

class Reader {
public:
    Reader(std::string_view text, const ParseLimits& limits) noexcept : s_(text), limits_(limits) {}

    bool Run(Value& out) {
        if (s_.size() >= 3U && static_cast<unsigned char>(s_[0]) == 0xEFU &&
            static_cast<unsigned char>(s_[1]) == 0xBBU && static_cast<unsigned char>(s_[2]) == 0xBFU) {
            pos_ = 3U;
        }
        SkipWs();
        if (!ParseValue(out, 0)) {
            return false;
        }
        SkipWs();
        if (pos_ != s_.size()) {
            return Fail("trailing characters");
        }
        return true;
    }

    [[nodiscard]] const std::string& Error() const noexcept { return error_; }

private:
    bool Fail(const char* what) {
        if (error_.empty()) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "%s at offset %zu", what, pos_);
            error_ = buf;
        }
        return false;
    }

    void SkipWs() noexcept {
        while (pos_ < s_.size()) {
            const char c = s_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool Literal(std::string_view word) noexcept {
        if (s_.substr(pos_, word.size()) == word) {
            pos_ += word.size();
            return true;
        }
        return false;
    }

    bool ParseValue(Value& out, int depth) {
        if (++elements_ > limits_.maxElements) {
            return Fail("too many elements");
        }
        if (pos_ >= s_.size()) {
            return Fail("unexpected end");
        }
        const char c = s_[pos_];
        switch (c) {
        case '{': return ParseObject(out, depth + 1);
        case '[': return ParseArray(out, depth + 1);
        case '"':
            out.type = Type::String;
            return ParseString(out.str);
        case 't':
            if (Literal("true")) { out = Value::Bool(true); return true; }
            return Fail("invalid literal");
        case 'f':
            if (Literal("false")) { out = Value::Bool(false); return true; }
            return Fail("invalid literal");
        case 'n':
            if (Literal("null")) { out = Value{}; return true; }
            return Fail("invalid literal");
        default:
            if (c == '-' || (c >= '0' && c <= '9')) {
                return ParseNumber(out);
            }
            return Fail("unexpected character");
        }
    }

    bool ParseObject(Value& out, int depth) {
        if (depth > limits_.maxDepth) {
            return Fail("nesting too deep");
        }
        out = Value::Object();
        ++pos_; // '{'
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            return true;
        }
        for (;;) {
            SkipWs();
            if (pos_ >= s_.size() || s_[pos_] != '"') {
                return Fail("expected member name");
            }
            Member m;
            if (!ParseString(m.key)) {
                return false;
            }
            SkipWs();
            if (pos_ >= s_.size() || s_[pos_] != ':') {
                return Fail("expected ':'");
            }
            ++pos_;
            SkipWs();
            if (!ParseValue(m.value, depth)) {
                return false;
            }
            out.obj.push_back(std::move(m));
            SkipWs();
            if (pos_ >= s_.size()) {
                return Fail("unterminated object");
            }
            if (s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (s_[pos_] == '}') {
                ++pos_;
                return true;
            }
            return Fail("expected ',' or '}'");
        }
    }

    bool ParseArray(Value& out, int depth) {
        if (depth > limits_.maxDepth) {
            return Fail("nesting too deep");
        }
        out = Value::Array();
        ++pos_; // '['
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            return true;
        }
        for (;;) {
            SkipWs();
            Value v;
            if (!ParseValue(v, depth)) {
                return false;
            }
            out.arr.push_back(std::move(v));
            SkipWs();
            if (pos_ >= s_.size()) {
                return Fail("unterminated array");
            }
            if (s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (s_[pos_] == ']') {
                ++pos_;
                return true;
            }
            return Fail("expected ',' or ']'");
        }
    }

    bool Hex4(uint32_t& out) noexcept {
        if (pos_ + 4U > s_.size()) {
            return false;
        }
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s_[pos_++];
            v <<= 4;
            if (c >= '0' && c <= '9') {
                v |= static_cast<uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                v |= static_cast<uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                v |= static_cast<uint32_t>(c - 'A' + 10);
            } else {
                return false;
            }
        }
        out = v;
        return true;
    }

    // Copies one raw (non-escape) UTF-8 sequence starting at pos_, replacing invalid bytes.
    void CopyUtf8Char(std::string& out) {
        const auto b0 = static_cast<unsigned char>(s_[pos_]);
        int len = 0;
        uint32_t cp = 0;
        uint32_t minCp = 0;
        if (b0 < 0x80U) {
            out.push_back(static_cast<char>(b0));
            ++pos_;
            return;
        }
        if ((b0 & 0xE0U) == 0xC0U) { len = 2; cp = b0 & 0x1FU; minCp = 0x80U; }
        else if ((b0 & 0xF0U) == 0xE0U) { len = 3; cp = b0 & 0x0FU; minCp = 0x800U; }
        else if ((b0 & 0xF8U) == 0xF0U) { len = 4; cp = b0 & 0x07U; minCp = 0x10000U; }
        else {
            AppendUtf8(out, 0xFFFDU);
            ++pos_;
            return;
        }
        if (pos_ + static_cast<size_t>(len) > s_.size()) {
            AppendUtf8(out, 0xFFFDU);
            ++pos_;
            return;
        }
        for (int i = 1; i < len; ++i) {
            const auto b = static_cast<unsigned char>(s_[pos_ + static_cast<size_t>(i)]);
            if ((b & 0xC0U) != 0x80U) {
                AppendUtf8(out, 0xFFFDU);
                ++pos_;
                return;
            }
            cp = (cp << 6) | (b & 0x3FU);
        }
        if (cp < minCp || cp > 0x10FFFFU || (cp >= 0xD800U && cp <= 0xDFFFU)) {
            AppendUtf8(out, 0xFFFDU);
            pos_ += static_cast<size_t>(len);
            return;
        }
        out.append(s_.substr(pos_, static_cast<size_t>(len)));
        pos_ += static_cast<size_t>(len);
    }

    bool ParseString(std::string& out) {
        ++pos_; // opening quote
        out.clear();
        while (pos_ < s_.size()) {
            const char c = s_[pos_];
            if (c == '"') {
                ++pos_;
                return true;
            }
            if (static_cast<unsigned char>(c) < 0x20U) {
                return Fail("control character in string");
            }
            if (c != '\\') {
                CopyUtf8Char(out);
                continue;
            }
            ++pos_;
            if (pos_ >= s_.size()) {
                break;
            }
            const char e = s_[pos_++];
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
                uint32_t cp = 0;
                if (!Hex4(cp)) {
                    return Fail("invalid \\u escape");
                }
                if (cp >= 0xD800U && cp <= 0xDBFFU) {
                    // High surrogate: expect a low surrogate escape next.
                    uint32_t lo = 0;
                    const size_t save = pos_;
                    if (pos_ + 1U < s_.size() && s_[pos_] == '\\' && s_[pos_ + 1U] == 'u') {
                        pos_ += 2U;
                        if (Hex4(lo) && lo >= 0xDC00U && lo <= 0xDFFFU) {
                            cp = 0x10000U + ((cp - 0xD800U) << 10) + (lo - 0xDC00U);
                        } else {
                            pos_ = save;
                            cp = 0xFFFDU;
                        }
                    } else {
                        cp = 0xFFFDU;
                    }
                }
                AppendUtf8(out, cp);
                break;
            }
            default:
                return Fail("invalid escape");
            }
        }
        return Fail("unterminated string");
    }

    bool ParseNumber(Value& out) {
        const size_t start = pos_;
        if (s_[pos_] == '-') {
            ++pos_;
        }
        if (pos_ >= s_.size()) {
            return Fail("invalid number");
        }
        if (s_[pos_] == '0') {
            ++pos_;
        } else if (s_[pos_] >= '1' && s_[pos_] <= '9') {
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') { ++pos_; }
        } else {
            return Fail("invalid number");
        }
        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            const size_t fracStart = pos_;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') { ++pos_; }
            if (pos_ == fracStart) {
                return Fail("invalid number");
            }
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) {
                ++pos_;
            }
            const size_t expStart = pos_;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') { ++pos_; }
            if (pos_ == expStart) {
                return Fail("invalid number");
            }
        }
        double d = 0.0;
        const char* first = s_.data() + start;
        const char* last = s_.data() + pos_;
        const auto res = std::from_chars(first, last, d);
        if (res.ec == std::errc::result_out_of_range) {
            // Underflow to zero is harmless; overflow is rejected.
            if (std::fabs(d) > 1.0) {
                return Fail("number out of range");
            }
            d = 0.0;
        } else if (res.ec != std::errc{} || res.ptr != last || !std::isfinite(d)) {
            return Fail("invalid number");
        }
        out = Value::Num(d);
        return true;
    }

    std::string_view  s_;
    const ParseLimits& limits_;
    size_t            pos_{0};
    size_t            elements_{0};
    std::string       error_{};
};

// =====================================================================================
//  Writer
// =====================================================================================

void AppendNumber(std::string& out, double d) {
    if (!std::isfinite(d)) {
        out.push_back('0');
        return;
    }
    if (d == 0.0) {
        out.push_back('0'); // Also normalizes -0
        return;
    }
    char buf[40];
    const auto res = std::to_chars(buf, buf + sizeof(buf), d);
    if (res.ec != std::errc{}) {
        out.push_back('0');
        return;
    }
    out.append(buf, res.ptr);
}

void Indent(std::string& out, int level) {
    out.push_back('\n');
    out.append(static_cast<size_t>(level) * 2U, ' ');
}

bool IsScalarArray(const Value& v) noexcept {
    for (const Value& e : v.arr) {
        if (e.type == Type::Array || e.type == Type::Object) {
            return false;
        }
    }
    return v.arr.size() <= 8U;
}

void WriteValue(std::string& out, const Value& v, bool pretty, int level) {
    switch (v.type) {
    case Type::Null: out += "null"; return;
    case Type::Bool: out += v.boolean ? "true" : "false"; return;
    case Type::Number: AppendNumber(out, v.number); return;
    case Type::String: AppendQuoted(out, v.str); return;
    case Type::Array: {
        if (v.arr.empty()) {
            out += "[]";
            return;
        }
        // Short scalar arrays ("from": [3, 0]) stay on one line for readability.
        const bool inlineArr = !pretty || IsScalarArray(v);
        out.push_back('[');
        for (size_t i = 0; i < v.arr.size(); ++i) {
            if (i > 0) {
                out.push_back(',');
                if (pretty && inlineArr) {
                    out.push_back(' ');
                }
            }
            if (!inlineArr) {
                Indent(out, level + 1);
            }
            WriteValue(out, v.arr[i], pretty, level + 1);
        }
        if (!inlineArr) {
            Indent(out, level);
        }
        out.push_back(']');
        return;
    }
    case Type::Object: {
        if (v.obj.empty()) {
            out += "{}";
            return;
        }
        out.push_back('{');
        for (size_t i = 0; i < v.obj.size(); ++i) {
            if (i > 0) {
                out.push_back(',');
            }
            if (pretty) {
                Indent(out, level + 1);
            }
            AppendQuoted(out, v.obj[i].key);
            out += pretty ? ": " : ":";
            WriteValue(out, v.obj[i].value, pretty, level + 1);
        }
        if (pretty) {
            Indent(out, level);
        }
        out.push_back('}');
        return;
    }
    }
}

} // namespace

void AppendQuoted(std::string& out, std::string_view s) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    out.push_back('"');
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        default:
            if (c < 0x20U) {
                out += "\\u00";
                out.push_back(kHex[c >> 4]);
                out.push_back(kHex[c & 0x0FU]);
            } else {
                out.push_back(ch);
            }
            break;
        }
    }
    out.push_back('"');
}

bool Parse(std::string_view text, Value& out, std::string* error, const ParseLimits& limits) {
    if (text.size() > limits.maxBytes) {
        if (error != nullptr) {
            *error = "input too large";
        }
        return false;
    }
    Reader r(text, limits);
    Value tmp;
    if (!r.Run(tmp)) {
        if (error != nullptr) {
            *error = r.Error();
        }
        return false;
    }
    out = std::move(tmp);
    return true;
}

std::string Write(const Value& v, bool pretty) {
    std::string out;
    out.reserve(4096);
    WriteValue(out, v, pretty, 0);
    if (pretty) {
        out.push_back('\n');
    }
    return out;
}

} // namespace mask::graph::json
