// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "gamut/core/result.hpp"

#include <cstdint>
#include <map>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gamut::json {

class Value;
using Array = std::vector<Value>;
// Objects preserve insertion order so serialized files are deterministic and diff-friendly.
using Object = std::vector<std::pair<std::string, Value>>;

enum class Type : std::uint8_t { Null, Bool, Number, String, Array, Object };

class Value {
public:
    Value() = default;
    Value(std::nullptr_t) {}
    Value(bool b) : type_(Type::Bool), number_(b ? 1.0 : 0.0) {}
    Value(int v) : type_(Type::Number), number_(v) {}
    Value(std::int64_t v) : type_(Type::Number), number_(static_cast<double>(v)) {}
    Value(std::uint64_t v) : type_(Type::Number), number_(static_cast<double>(v)) {}
    Value(std::uint32_t v) : type_(Type::Number), number_(v) {}
    Value(double v) : type_(Type::Number), number_(v) {}
    Value(float v) : type_(Type::Number), number_(v) {}
    Value(const char* s) : type_(Type::String), ptr_(std::make_shared<std::string>(s)) {}
    Value(std::string s) : type_(Type::String), ptr_(std::make_shared<std::string>(std::move(s))) {}
    Value(std::string_view s) : type_(Type::String), ptr_(std::make_shared<std::string>(s)) {}
    Value(Array a) : type_(Type::Array), ptr_(std::make_shared<Array>(std::move(a))) {}
    Value(Object o) : type_(Type::Object), ptr_(std::make_shared<Object>(std::move(o))) {}

    Value(const Value& other) { *this = other; }
    Value& operator=(const Value& other);
    Value(Value&&) noexcept = default;
    Value& operator=(Value&&) noexcept = default;

    static Value array() { return Value(Array{}); }
    static Value object() { return Value(Object{}); }

    [[nodiscard]] Type type() const noexcept { return type_; }
    [[nodiscard]] bool is_null() const noexcept { return type_ == Type::Null; }
    [[nodiscard]] bool is_bool() const noexcept { return type_ == Type::Bool; }
    [[nodiscard]] bool is_number() const noexcept { return type_ == Type::Number; }
    [[nodiscard]] bool is_string() const noexcept { return type_ == Type::String; }
    [[nodiscard]] bool is_array() const noexcept { return type_ == Type::Array; }
    [[nodiscard]] bool is_object() const noexcept { return type_ == Type::Object; }

    [[nodiscard]] bool as_bool(bool fallback = false) const noexcept { return is_bool() ? number_ != 0.0 : fallback; }
    [[nodiscard]] double as_number(double fallback = 0.0) const noexcept { return is_number() ? number_ : fallback; }
    // Rounds to the nearest float; finite numbers beyond the float range (1e300 in a document)
    // become +/-infinity rather than undefined behaviour, so `std::isfinite(v.as_float())`
    // validators (ADR-1318) still reject them (ADR-1941). NaN stays NaN; non-numbers give
    // `fallback`.
    [[nodiscard]] float as_float(float fallback = 0.0f) const noexcept {
        if (!is_number()) return fallback;
        constexpr double kMax = static_cast<double>(std::numeric_limits<float>::max());
        if (number_ > kMax) return std::numeric_limits<float>::infinity();
        if (number_ < -kMax) return -std::numeric_limits<float>::infinity();
        return static_cast<float>(number_);
    }
    // Truncates toward zero and saturates to the int64 range (documents can hold 1e300); NaN
    // and non-numbers give `fallback`.
    [[nodiscard]] std::int64_t as_int(std::int64_t fallback = 0) const noexcept {
        if (!is_number() || number_ != number_) return fallback;
        if (number_ >= 9223372036854775807.0) return INT64_MAX;
        if (number_ <= -9223372036854775808.0) return INT64_MIN;
        return static_cast<std::int64_t>(number_);
    }
    [[nodiscard]] const std::string& as_string() const noexcept;
    [[nodiscard]] std::string as_string_or(std::string_view fallback) const {
        return is_string() ? *static_cast<const std::string*>(ptr_.get()) : std::string(fallback);
    }

    [[nodiscard]] const Array& as_array() const noexcept;
    [[nodiscard]] Array& as_array();
    [[nodiscard]] const Object& as_object() const noexcept;
    [[nodiscard]] Object& as_object();

    // Object access. find() returns nullptr when missing or not an object.
    [[nodiscard]] const Value* find(std::string_view key) const noexcept;
    [[nodiscard]] const Value& operator[](std::string_view key) const noexcept;
    // Inserts or replaces; converts a null value into an object.
    Value& set(std::string_view key, Value value);
    // Array access.
    [[nodiscard]] const Value& operator[](std::size_t index) const noexcept;
    Value& push(Value value);
    [[nodiscard]] std::size_t size() const noexcept;

    friend bool operator==(const Value& a, const Value& b);

private:
    void ensure_unique();
    [[nodiscard]] const std::string& str() const noexcept { return *static_cast<const std::string*>(ptr_.get()); }
    [[nodiscard]] const Array& arr() const noexcept { return *static_cast<const Array*>(ptr_.get()); }
    [[nodiscard]] const Object& obj() const noexcept { return *static_cast<const Object*>(ptr_.get()); }
    // 32 bytes: the type, a number (bools are 0 or 1) and one shared pointer to the string, array
    // or object. Copies share that storage until one of them is mutated (copy-on-write).
    Type type_{Type::Null};
    double number_{0.0};
    std::shared_ptr<void> ptr_;
};

struct ParseLimits {
    std::size_t max_depth{256};
    std::size_t max_bytes{256u * 1024u * 1024u};
    std::size_t max_string_bytes{64u * 1024u * 1024u};
    // Values of any kind (array elements, object members, the root). A Value takes tens of bytes
    // in memory from as little as one byte of input ("[0,0,..."), so the byte limit alone lets a
    // 256 MiB file allocate several GiB; 16M values of at most 32 bytes stay near 512 MiB.
    std::size_t max_values{16u * 1024u * 1024u};
};

[[nodiscard]] Result<Value> parse(std::string_view text, const ParseLimits& limits = {});
[[nodiscard]] std::string stringify(const Value& value, bool pretty = true);

// For fs::write_safely / fs::read_with_recovery: accepts text that parses as a JSON object whose
// "format" is `format` (any object when `format` is empty), so torn or foreign files are rejected.
[[nodiscard]] std::function<Status(std::string_view)> document_validator(std::string format = {});

} // namespace gamut::json
