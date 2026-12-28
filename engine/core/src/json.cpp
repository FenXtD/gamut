// SPDX-License-Identifier: Apache-2.0
#include "gamut/core/json.hpp"
#include "gamut/core/charconv.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <format>
#include <iterator>

namespace gamut::json {

namespace {
const std::string kEmptyString;
const Array kEmptyArray;
const Object kEmptyObject;
const Value kNull;

// SWAR scan (ADR-1005): true when any byte of `w` is '"', '\\' or a control byte (< 0x20), the
// bytes a JSON string run stops at. Each test can only report a false positive in a byte above a
// true positive (the borrow runs upward), so "any byte matches" is exact.
constexpr std::uint64_t kOnes = 0x0101010101010101ull;
constexpr std::uint64_t kHighs = 0x8080808080808080ull;
[[nodiscard]] inline bool swar_has_string_stop(std::uint64_t w) noexcept {
    const std::uint64_t q = w ^ (kOnes * 0x22u);
    const std::uint64_t b = w ^ (kOnes * 0x5Cu);
    const std::uint64_t found = ((q - kOnes) & ~q) | ((b - kOnes) & ~b) | ((w - kOnes * 0x20u) & ~w);
    return (found & kHighs) != 0;
}
[[nodiscard]] inline bool is_string_stop(unsigned char u) noexcept { return u == '"' || u == '\\' || u < 0x20; }
// Index of the first string-stop byte in [p, end), or end - p.
[[nodiscard]] inline std::size_t plain_run(const char* p, const char* end) noexcept {
    const char* s = p;
    while (end - s >= 8) {
        std::uint64_t w;
        std::memcpy(&w, s, 8);
        if (swar_has_string_stop(w)) break;
        s += 8;
    }
    while (s != end && !is_string_stop(static_cast<unsigned char>(*s))) ++s;
    return static_cast<std::size_t>(s - p);
}

// Exact powers of ten representable in a double (10^22 is the largest).
constexpr double kExactPow10[] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
                                  1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
} // namespace

Value& Value::operator=(const Value& other) {
    if (this == &other) return *this;
    type_ = other.type_;
    number_ = other.number_;
    ptr_ = other.ptr_;
    return *this;
}

// Copy-on-write: copies share storage until mutated.
void Value::ensure_unique() {
    if (!ptr_ || ptr_.use_count() == 1) return;
    switch (type_) {
    case Type::String: ptr_ = std::make_shared<std::string>(str()); break;
    case Type::Array: ptr_ = std::make_shared<Array>(arr()); break;
    case Type::Object: ptr_ = std::make_shared<Object>(obj()); break;
    default: break;
    }
}

const std::string& Value::as_string() const noexcept { return is_string() ? str() : kEmptyString; }
const Array& Value::as_array() const noexcept { return is_array() ? arr() : kEmptyArray; }
const Object& Value::as_object() const noexcept { return is_object() ? obj() : kEmptyObject; }

Array& Value::as_array() {
    if (!is_array()) *this = Value(Array{});
    ensure_unique();
    return *static_cast<Array*>(ptr_.get());
}

Object& Value::as_object() {
    if (!is_object()) *this = Value(Object{});
    ensure_unique();
    return *static_cast<Object*>(ptr_.get());
}

const Value* Value::find(std::string_view key) const noexcept {
    if (!is_object()) return nullptr;
    // Length first: std::string == string_view compares bytes before lengths, so a mismatch in
    // length (the common case for object keys) would still call memcmp.
    const std::size_t n = key.size();
    for (const auto& [k, v] : obj())
        if (k.size() == n && std::string_view(k).compare(0, n, key) == 0) return &v;
    return nullptr;
}

const Value& Value::operator[](std::string_view key) const noexcept {
    const Value* v = find(key);
    return v ? *v : kNull;
}

Value& Value::set(std::string_view key, Value value) {
    Object& obj = as_object();
    for (auto& [k, v] : obj) {
        if (k.size() == key.size() && std::char_traits<char>::compare(k.data(), key.data(), key.size()) == 0) {
            v = std::move(value);
            return v;
        }
    }
    obj.emplace_back(std::string(key), std::move(value));
    return obj.back().second;
}

const Value& Value::operator[](std::size_t index) const noexcept {
    if (!is_array() || index >= arr().size()) return kNull;
    return arr()[index];
}

Value& Value::push(Value value) {
    Array& arr = as_array();
    arr.push_back(std::move(value));
    return arr.back();
}

std::size_t Value::size() const noexcept {
    if (is_array()) return arr().size();
    if (is_object()) return obj().size();
    return 0;
}

bool operator==(const Value& a, const Value& b) {
    if (a.type_ != b.type_) return false;
    switch (a.type_) {
    case Type::Null: return true;
    case Type::Bool:
    case Type::Number: return a.number_ == b.number_;
    case Type::String: return a.ptr_ == b.ptr_ || a.str() == b.str();
    case Type::Array: return a.ptr_ == b.ptr_ || a.arr() == b.arr();
    case Type::Object: return a.ptr_ == b.ptr_ || a.obj() == b.obj();
    }
    return false;
}

namespace {

class Parser {
public:
    Parser(std::string_view text, const ParseLimits& limits) : text_(text), limits_(limits) {}

    Result<Value> run() {
        if (text_.size() > limits_.max_bytes) return make_error(ErrorCode::LimitExceeded, "JSON input exceeds size limit");
        Value v;
        if (!parse_value(v, 0)) return fail();
        skip_ws();
        if (pos_ != text_.size()) {
            set_error("trailing characters after JSON value");
            return fail();
        }
        return v;
    }

private:
    Error fail() const {
        std::size_t line = 1, col = 1;
        for (std::size_t i = 0; i < error_pos_ && i < text_.size(); ++i) {
            if (text_[i] == '\n') {
                ++line;
                col = 1;
            } else {
                ++col;
            }
        }
        return make_error(ErrorCode::ParseError, std::format("JSON {}:{}: {}", line, col, error_));
    }
    void set_error(const char* msg) {
        if (error_.empty()) {
            error_ = msg;
            error_pos_ = pos_;
        }
    }
    void skip_ws() {
        // Most calls land on a token directly (compact files, or after the indentation run).
        if (pos_ < text_.size() && static_cast<unsigned char>(text_[pos_]) > ' ' && text_[pos_] != '/') return;
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++pos_;
            } else if (c == '/' && pos_ + 1 < text_.size() && text_[pos_ + 1] == '/') {
                // Line comments are tolerated in hand-edited project files.
                while (pos_ < text_.size() && text_[pos_] != '\n') ++pos_;
            } else {
                break;
            }
        }
    }
    bool literal(std::string_view word) {
        if (text_.substr(pos_, word.size()) != word) {
            set_error("invalid literal");
            return false;
        }
        pos_ += word.size();
        return true;
    }

    bool parse_value(Value& out, std::size_t depth) {
        if (depth > limits_.max_depth) {
            set_error("maximum nesting depth exceeded");
            return false;
        }
        if (++value_count_ > limits_.max_values) { // each Value costs tens of bytes from as little as one
            set_error("maximum number of values exceeded");
            return false;
        }
        skip_ws();
        if (pos_ >= text_.size()) {
            set_error("unexpected end of input");
            return false;
        }
        const char c = text_[pos_];
        switch (c) {
        case 'n': out = Value(); return literal("null");
        case 't': out = Value(true); return literal("true");
        case 'f': out = Value(false); return literal("false");
        case '"': {
            if (std::string_view view; plain_string(view)) {
                out = Value(view);
                return true;
            }
            std::string s;
            if (!parse_string(s)) return false;
            out = Value(std::move(s));
            return true;
        }
        case '[': return parse_array(out, depth);
        case '{': return parse_object(out, depth);
        default: return parse_number(out);
        }
    }

    bool parse_number(Value& out) {
        const std::size_t start = pos_;
        if (pos_ < text_.size() && text_[pos_] == '-') ++pos_;
        if (pos_ >= text_.size() || !(text_[pos_] >= '0' && text_[pos_] <= '9')) {
            set_error("invalid value");
            return false;
        }
        // Fast path (ADR-1005): `-?digits(.digits)?` with at most 19 significant digits whose value
        // fits in 2^53 and at most 22 fraction digits is exact as an integer divided by an exact power
        // of ten, which IEEE division rounds correctly: bit-identical to from_chars. Anything else
        // (exponents, long mantissas, malformed text) takes the general path below.
        {
            const char* const begin = text_.data();
            std::size_t p = pos_;
            const bool negative = begin[start] == '-';
            std::uint64_t mantissa = 0;
            int digits = 0;
            while (p < text_.size() && begin[p] >= '0' && begin[p] <= '9') {
                mantissa = mantissa * 10 + static_cast<std::uint64_t>(begin[p] - '0');
                ++digits;
                ++p;
            }
            int fraction = 0;
            bool ok = digits <= 19;
            if (ok && p < text_.size() && begin[p] == '.') {
                ++p;
                while (p < text_.size() && begin[p] >= '0' && begin[p] <= '9') {
                    mantissa = mantissa * 10 + static_cast<std::uint64_t>(begin[p] - '0');
                    ++fraction;
                    ++p;
                }
                ok = fraction > 0 && digits + fraction <= 19 && fraction <= 22;
            }
            if (ok && mantissa <= (std::uint64_t{1} << 53)) {
                const char next = p < text_.size() ? begin[p] : ' ';
                const bool more = (next >= '0' && next <= '9') || next == '.' || next == 'e' || next == 'E' ||
                                  next == '+' || next == '-';
                if (!more) {
                    double d = static_cast<double>(mantissa);
                    if (fraction > 0) d /= kExactPow10[fraction];
                    pos_ = p;
                    out = Value(negative ? -d : d);
                    return true;
                }
            }
        }
        while (pos_ < text_.size()) {
            const char ch = text_[pos_];
            if ((ch >= '0' && ch <= '9') || ch == '.' || ch == 'e' || ch == 'E' || ch == '+' || ch == '-')
                ++pos_;
            else
                break;
        }
        double d = 0.0;
        const auto res = gamut::from_chars_double(text_.data() + start, text_.data() + pos_, d);
        if (res.ec != std::errc() || res.ptr != text_.data() + pos_ || !std::isfinite(d)) {
            pos_ = start;
            set_error("invalid number");
            return false;
        }
        out = Value(d);
        return true;
    }

    static void append_utf8(std::string& s, std::uint32_t cp) {
        if (cp < 0x80) {
            s += static_cast<char>(cp);
        } else if (cp < 0x800) {
            s += static_cast<char>(0xC0 | (cp >> 6));
            s += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            s += static_cast<char>(0xE0 | (cp >> 12));
            s += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            s += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            s += static_cast<char>(0xF0 | (cp >> 18));
            s += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            s += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            s += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    bool parse_hex4(std::uint32_t& cp) {
        if (pos_ + 4 > text_.size()) {
            set_error("truncated unicode escape");
            return false;
        }
        cp = 0;
        for (int i = 0; i < 4; ++i) {
            const char h = text_[pos_++];
            cp <<= 4;
            if (h >= '0' && h <= '9') cp |= static_cast<std::uint32_t>(h - '0');
            else if (h >= 'a' && h <= 'f') cp |= static_cast<std::uint32_t>(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F') cp |= static_cast<std::uint32_t>(h - 'A' + 10);
            else {
                set_error("invalid unicode escape");
                return false;
            }
        }
        return true;
    }

    // Fast path for a string without escapes (nearly all keys and values): `pos_` is at the opening
    // quote; on success `out` views the characters and `pos_` is past the closing quote. Callers
    // construct their std::string once from the view instead of growing it.
    bool plain_string(std::string_view& out) {
        const std::size_t begin = pos_ + 1;
        const std::size_t len = plain_run(text_.data() + begin, text_.data() + text_.size());
        const std::size_t close = begin + len;
        if (close >= text_.size() || text_[close] != '"' || len > limits_.max_string_bytes) return false;
        out = text_.substr(begin, len);
        pos_ = close + 1;
        return true;
    }

    bool parse_string(std::string& out) {
        ++pos_; // opening quote
        while (true) {
            if (pos_ >= text_.size()) {
                set_error("unterminated string");
                return false;
            }
            if (out.size() > limits_.max_string_bytes) {
                set_error("string exceeds size limit");
                return false;
            }
            // Copy the run of plain characters up to the next quote, backslash or control byte at once.
            const std::size_t run = pos_ + plain_run(text_.data() + pos_, text_.data() + text_.size());
            if (run != pos_) {
                out.append(text_.data() + pos_, run - pos_);
                pos_ = run;
                continue; // re-checks the end of input and the size limit
            }
            const char c = text_[pos_++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) {
                set_error("control character in string");
                return false;
            }
            if (c != '\\') {
                out += c;
                continue;
            }
            if (pos_ >= text_.size()) {
                set_error("unterminated escape");
                return false;
            }
            const char e = text_[pos_++];
            switch (e) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                std::uint32_t cp = 0;
                if (!parse_hex4(cp)) return false;
                // A low surrogate with no high surrogate before it would decode to invalid UTF-8
                // (ADR-1393), so it is rejected like an unpaired high surrogate.
                if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    set_error("unpaired surrogate");
                    return false;
                }
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    std::uint32_t lo = 0;
                    if (pos_ + 2 > text_.size() || text_[pos_] != '\\' || text_[pos_ + 1] != 'u') {
                        set_error("unpaired surrogate");
                        return false;
                    }
                    pos_ += 2;
                    if (!parse_hex4(lo) || lo < 0xDC00 || lo > 0xDFFF) {
                        set_error("invalid surrogate pair");
                        return false;
                    }
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                append_utf8(out, cp);
                break;
            }
            default: set_error("invalid escape"); return false;
            }
        }
    }

    // Arrays and objects collect their elements on a scratch stack shared by every nesting level
    // and are then moved into a vector of exactly the right size, instead of growing each one.
    bool parse_array(Value& out, std::size_t depth) {
        ++pos_;
        const std::size_t base = values_.size();
        Array arr;
        skip_ws();
        if (pos_ < text_.size() && text_[pos_] == ']') {
            ++pos_;
            out = Value(std::move(arr));
            return true;
        }
        while (true) {
            Value v;
            if (!parse_value(v, depth + 1)) return false;
            values_.push_back(std::move(v));
            skip_ws();
            if (pos_ >= text_.size()) {
                set_error("unterminated array");
                return false;
            }
            const char c = text_[pos_++];
            if (c == ']') break;
            if (c != ',') {
                --pos_;
                set_error("expected ',' or ']'");
                return false;
            }
        }
        arr.reserve(values_.size() - base);
        std::move(values_.begin() + static_cast<std::ptrdiff_t>(base), values_.end(), std::back_inserter(arr));
        values_.resize(base);
        out = Value(std::move(arr));
        return true;
    }

    bool parse_object(Value& out, std::size_t depth) {
        ++pos_;
        const std::size_t base = members_.size();
        Object obj;
        skip_ws();
        if (pos_ < text_.size() && text_[pos_] == '}') {
            ++pos_;
            out = Value(std::move(obj));
            return true;
        }
        while (true) {
            skip_ws();
            if (pos_ >= text_.size() || text_[pos_] != '"') {
                set_error("expected object key");
                return false;
            }
            std::string key;
            if (std::string_view view; plain_string(view)) key = std::string(view);
            else if (!parse_string(key)) return false;
            skip_ws();
            if (pos_ >= text_.size() || text_[pos_] != ':') {
                set_error("expected ':'");
                return false;
            }
            ++pos_;
            Value v;
            if (!parse_value(v, depth + 1)) return false;
            members_.emplace_back(std::move(key), std::move(v));
            skip_ws();
            if (pos_ >= text_.size()) {
                set_error("unterminated object");
                return false;
            }
            const char c = text_[pos_++];
            if (c == '}') break;
            if (c != ',') {
                --pos_;
                set_error("expected ',' or '}'");
                return false;
            }
        }
        obj.reserve(members_.size() - base);
        std::move(members_.begin() + static_cast<std::ptrdiff_t>(base), members_.end(), std::back_inserter(obj));
        members_.resize(base);
        out = Value(std::move(obj));
        return true;
    }

    std::string_view text_;
    ParseLimits limits_;
    std::vector<Value> values_;
    Object members_;
    std::size_t pos_{0};
    std::size_t value_count_{0}; // parsed so far, against ParseLimits::max_values
    std::string error_;
    std::size_t error_pos_{0};
};

// Output buffer for stringify (ADR-1102): a std::string grown geometrically and filled through
// a raw pointer, so each token is one bounds check and a store or memcpy instead of a
// std::string append (and a strlen for literals).
class Writer {
public:
    // Room for `k` more bytes at the returned pointer; commit them with advance().
    char* room(std::size_t k) {
        if (k > buf_.size() - n_) [[unlikely]] buf_.resize(std::max(buf_.size() * 2, n_ + k + 4096));
        return buf_.data() + n_;
    }
    void advance(std::size_t k) noexcept { n_ += k; }
    void put(char c) {
        *room(1) = c;
        ++n_;
    }
    void put(const char* p, std::size_t k) {
        std::memcpy(room(k), p, k);
        n_ += k;
    }
    template <std::size_t N>
    void lit(const char (&s)[N]) {
        put(s, N - 1);
    }
    void newline(int level) {
        const std::size_t k = 1 + static_cast<std::size_t>(level) * 2;
        char* d = room(k);
        d[0] = '\n';
        std::memset(d + 1, ' ', k - 1);
        n_ += k;
    }
    std::string finish() && {
        buf_.resize(n_);
        return std::move(buf_);
    }

private:
    std::string buf_;
    std::size_t n_{0};
};

void write_string(Writer& out, const std::string& s) {
    const char* p = s.data();
    const char* const end = p + s.size();
    const std::size_t run = plain_run(p, end);
    if (run == s.size()) [[likely]] { // nothing to escape: quote and copy in one step
        char* d = out.room(s.size() + 2);
        d[0] = '"';
        if (!s.empty()) std::memcpy(d + 1, p, s.size());
        d[s.size() + 1] = '"';
        out.advance(s.size() + 2);
        return;
    }
    out.put('"');
    const char* plain = p; // start of the run of characters that need no escaping
    p += run;              // first character that needs escaping
    while (p != end) {
        out.put(plain, static_cast<std::size_t>(p - plain));
        switch (const char c = *p) {
        case '"': out.lit("\\\""); break;
        case '\\': out.lit("\\\\"); break;
        case '\n': out.lit("\\n"); break;
        case '\r': out.lit("\\r"); break;
        case '\t': out.lit("\\t"); break;
        case '\b': out.lit("\\b"); break;
        case '\f': out.lit("\\f"); break;
        default: {
            static constexpr char kHex[] = "0123456789abcdef";
            const auto u = static_cast<unsigned char>(c);
            const char esc[6] = {'\\', 'u', '0', '0', kHex[u >> 4], kHex[u & 0xF]};
            out.put(esc, 6);
        }
        }
        plain = ++p;
        p += plain_run(p, end);
    }
    out.put(plain, static_cast<std::size_t>(end - plain));
    out.put('"');
}

void write_number(Writer& out, double d) {
    // JSON has no NaN or infinity; writing to_chars' "nan"/"inf" made the whole document
    // unreadable. Write null, as JSON.stringify does, so readers fall back per field (ADR-1388).
    if (!std::isfinite(d)) {
        out.lit("null");
        return;
    }
    char* buf = out.room(64);
    if (std::floor(d) == d && std::fabs(d) < 9.007199254740992e15) {
        const auto res = std::to_chars(buf, buf + 24, static_cast<std::int64_t>(d));
        out.advance(static_cast<std::size_t>(res.ptr - buf));
    } else {
        // Shortest round-trip representation.
        const auto res = std::to_chars(buf, buf + 64, d);
        out.advance(static_cast<std::size_t>(res.ptr - buf));
    }
}

void write_value(Writer& out, const Value& v, bool pretty, int indent) {
    switch (v.type()) {
    case Type::Null: out.lit("null"); break;
    case Type::Bool:
        if (v.as_bool()) out.lit("true");
        else out.lit("false");
        break;
    case Type::Number: write_number(out, v.as_number()); break;
    case Type::String: write_string(out, v.as_string()); break;
    case Type::Array: {
        const Array& arr = v.as_array();
        if (arr.empty()) {
            out.lit("[]");
            break;
        }
        // Short numeric arrays (vectors, colors, matrices) stay on one line.
        bool compact = arr.size() <= 16;
        for (const auto& e : arr) compact = compact && e.is_number();
        out.put('[');
        if (compact) {
            for (std::size_t i = 0; i < arr.size(); ++i) {
                if (i) {
                    if (pretty) out.lit(", ");
                    else out.put(',');
                }
                write_number(out, arr[i].as_number());
            }
        } else {
            for (std::size_t i = 0; i < arr.size(); ++i) {
                if (i) out.put(',');
                if (pretty) out.newline(indent + 1);
                write_value(out, arr[i], pretty, indent + 1);
            }
            if (pretty) out.newline(indent);
        }
        out.put(']');
        break;
    }
    case Type::Object: {
        const Object& obj = v.as_object();
        if (obj.empty()) {
            out.lit("{}");
            break;
        }
        out.put('{');
        for (std::size_t i = 0; i < obj.size(); ++i) {
            if (i) out.put(',');
            if (pretty) out.newline(indent + 1);
            write_string(out, obj[i].first);
            if (pretty) out.lit(": ");
            else out.put(':');
            write_value(out, obj[i].second, pretty, indent + 1);
        }
        if (pretty) out.newline(indent);
        out.put('}');
        break;
    }
    }
}

} // namespace

Result<Value> parse(std::string_view text, const ParseLimits& limits) { return Parser(text, limits).run(); }

std::string stringify(const Value& value, bool pretty) {
    Writer out;
    write_value(out, value, pretty, 0);
    if (pretty) out.put('\n');
    return std::move(out).finish();
}

std::function<Status(std::string_view)> document_validator(std::string format) {
    return [format = std::move(format)](std::string_view text) -> Status {
        auto doc = parse(text);
        if (!doc) return std::move(doc).error();
        if (!doc->is_object()) return make_error(ErrorCode::ParseError, "not a JSON object");
        if (!format.empty() && (*doc)["format"].as_string_or("") != format)
            return make_error(ErrorCode::ParseError, "not a " + format + " document");
        return {};
    };
}

} // namespace gamut::json
