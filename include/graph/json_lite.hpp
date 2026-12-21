#pragma once

// Minimal, dependency-free UTF-8 JSON DOM + reader/writer used by graph persistence and the
// graph clipboard.
//
// Reader guarantees (safe on untrusted input):
// - Input size, nesting depth and total element count are bounded (ParseLimits).
// - Strict RFC 8259 grammar (no comments, no trailing commas); an optional UTF-8 BOM is skipped.
// - \uXXXX escapes (including surrogate pairs) are decoded to UTF-8; invalid UTF-8 bytes and lone
//   surrogates are replaced with U+FFFD, so every string in the DOM is valid UTF-8.
// - Numbers are parsed with std::from_chars; values that overflow a double are rejected.
// - Never throws on malformed text (allocation failure aside): Parse returns false + a reason.
//
// Writer: shortest round-trip number formatting (std::to_chars), non-finite numbers are written
// as 0, strings are escaped minimally (control characters as \u00XX), output is UTF-8 without BOM.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mask::graph::json {

enum class Type : uint8_t { Null = 0, Bool, Number, String, Array, Object };

struct Member;

struct Value {
    Type                type{Type::Null};
    bool                boolean{false};
    double              number{0.0};
    std::string         str{};
    std::vector<Value>  arr{};
    std::vector<Member> obj{};

    // ---- Construction helpers ---------------------------------------------------------
    static Value Null() { return Value{}; }
    static Value Bool(bool b);
    static Value Num(double d);
    static Value Str(std::string_view s);
    static Value Array();
    static Value Object();

    /// Object: appends a member (no duplicate check). Returns the inserted value.
    Value& Add(std::string_view key, Value v);
    /// Array: appends an element.
    Value& Push(Value v);

    // ---- Queries (safe on any type) -----------------------------------------------------
    [[nodiscard]] bool IsNull() const noexcept { return type == Type::Null; }
    [[nodiscard]] bool IsBool() const noexcept { return type == Type::Bool; }
    [[nodiscard]] bool IsNum() const noexcept { return type == Type::Number; }
    [[nodiscard]] bool IsStr() const noexcept { return type == Type::String; }
    [[nodiscard]] bool IsArr() const noexcept { return type == Type::Array; }
    [[nodiscard]] bool IsObj() const noexcept { return type == Type::Object; }

    /// Object member lookup (first match), nullptr when absent or not an object.
    [[nodiscard]] const Value* Find(std::string_view key) const noexcept;
    /// Array element, nullptr when out of range or not an array.
    [[nodiscard]] const Value* At(size_t idx) const noexcept;

    /// Number (or bool as 0/1) else `def`.
    [[nodiscard]] double AsNum(double def = 0.0) const noexcept;
    /// Bool (or number != 0) else `def`.
    [[nodiscard]] bool AsBool(bool def = false) const noexcept;
    /// String else `def`.
    [[nodiscard]] std::string AsStr(std::string_view def = {}) const;

    // Member shortcuts: Find(key) then As*.
    [[nodiscard]] double      NumOr(std::string_view key, double def) const noexcept;
    [[nodiscard]] bool        BoolOr(std::string_view key, bool def) const noexcept;
    [[nodiscard]] std::string StrOr(std::string_view key, std::string_view def) const;
};

struct Member {
    std::string key{};
    Value       value{};
};

struct ParseLimits {
    size_t maxBytes{8U * 1024U * 1024U};
    int    maxDepth{64};
    size_t maxElements{2U * 1024U * 1024U}; // Values of any type, across the whole document
};

/// Parses a complete JSON document (trailing whitespace only). On failure `out` is left in an
/// unspecified-but-valid state and `error` (when non-null) gets a short reason with the offset.
[[nodiscard]] bool Parse(std::string_view text, Value& out, std::string* error = nullptr,
                         const ParseLimits& limits = {});

/// Serializes `v`. `pretty` uses 2-space indentation and "\n" line breaks.
[[nodiscard]] std::string Write(const Value& v, bool pretty);

/// Escapes and quotes a UTF-8 string as a JSON string literal.
void AppendQuoted(std::string& out, std::string_view s);

} // namespace mask::graph::json
