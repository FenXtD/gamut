// SPDX-License-Identifier: Apache-2.0
// Locale-independent floating-point parsing. std::from_chars for double is missing from the libc++ of the Android
// NDK (r27) and from Apple SDKs before iOS/macOS 26, so Gamut parses through these helpers on every platform
// (ADR-2617: an iOS 17 deployment target may not call std::from_chars for floating point).
#pragma once
#include <charconv>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <system_error>

namespace gamut {

// Same contract as std::from_chars(first, last, value) for double (general format): parses the longest valid
// prefix, `ptr` points past it, `ec` is invalid_argument when nothing parsed and result_out_of_range on overflow.
inline std::from_chars_result from_chars_double(const char* first, const char* last, double& value) noexcept {
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
    return std::from_chars(first, last, value);
#else
    // strtod needs a terminated string and must not see a hex prefix, "inf"/"nan" or leading whitespace, which
    // from_chars rejects. Bionic and Apple use the "C" numeric locale for strtod in apps that never call setlocale.
    char buf[128];
    const std::size_t n = static_cast<std::size_t>(last - first);
    if (n == 0 || n >= sizeof buf) return {first, std::errc::invalid_argument};
    std::memcpy(buf, first, n);
    buf[n] = '\0';
    const char* s = buf[0] == '-' ? buf + 1 : buf;
    if (!((*s >= '0' && *s <= '9') || (*s == '.' && s[1] >= '0' && s[1] <= '9'))) return {first, std::errc::invalid_argument};
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        value = buf[0] == '-' ? -0.0 : 0.0;
        return {first + (s - buf) + 1, std::errc{}};
    }
    char* end = nullptr;
    errno = 0;
    const double d = std::strtod(buf, &end);
    const char* ptr = first + (end - buf);
    if (errno == ERANGE && (d > 1.0 || d < -1.0)) return {ptr, std::errc::result_out_of_range};
    value = d;
    return {ptr, std::errc{}};
#endif
}

// The same for float: parsed as double, then range-checked. Values that underflow to zero are
// returned as zero (std::from_chars reports them as out of range).
inline std::from_chars_result from_chars_float(const char* first, const char* last, float& value) noexcept {
    double d = 0.0;
    const std::from_chars_result r = from_chars_double(first, last, d);
    if (r.ec != std::errc{}) return r;
    if (d > static_cast<double>(std::numeric_limits<float>::max()) || d < -static_cast<double>(std::numeric_limits<float>::max()))
        return {r.ptr, std::errc::result_out_of_range};
    value = static_cast<float>(d);
    return r;
}

// std::chars_format::fixed: like from_chars_float but an exponent ("1e3") is not part of the number,
// so parsing stops before the 'e'.
inline std::from_chars_result from_chars_float_fixed(const char* first, const char* last, float& value) noexcept {
    const char* stop = first;
    while (stop != last && *stop != 'e' && *stop != 'E') ++stop;
    return from_chars_float(first, stop, value);
}

} // namespace gamut
