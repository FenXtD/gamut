// SPDX-License-Identifier: Apache-2.0
#include "gamut/player/bundle.hpp"

#include "gamut/core/process.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <limits>
#include <optional>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace gamut::player {
namespace {

// Bilinear resize with area averaging when shrinking by more than 2x (box pre-pass).
render::Image resize(const render::Image& src, std::uint32_t size) {
    render::Image cur = src;
    while (cur.width >= size * 2 && cur.height >= size * 2) { // halve: box filter
        render::Image half;
        half.width = cur.width / 2;
        half.height = cur.height / 2;
        half.pixels.resize(static_cast<std::size_t>(half.width) * half.height * 4);
        for (std::uint32_t y = 0; y < half.height; ++y)
            for (std::uint32_t x = 0; x < half.width; ++x)
                for (int c = 0; c < 4; ++c) {
                    const auto at = [&](std::uint32_t sx, std::uint32_t sy) {
                        return static_cast<unsigned>(cur.pixels[(static_cast<std::size_t>(sy) * cur.width + sx) * 4 + c]);
                    };
                    half.pixels[(static_cast<std::size_t>(y) * half.width + x) * 4 + c] = static_cast<std::uint8_t>(
                        (at(2 * x, 2 * y) + at(2 * x + 1, 2 * y) + at(2 * x, 2 * y + 1) + at(2 * x + 1, 2 * y + 1) + 2) / 4);
                }
        cur = std::move(half);
    }
    // Fit the longer side, centred on a transparent square.
    render::Image dst;
    dst.width = dst.height = size;
    dst.pixels.assign(static_cast<std::size_t>(size) * size * 4, 0);
    const float scale = static_cast<float>(size) / static_cast<float>(std::max(cur.width, cur.height));
    const auto w = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(static_cast<float>(cur.width) * scale + 0.5f));
    const auto h = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(static_cast<float>(cur.height) * scale + 0.5f));
    const std::uint32_t ox = (size - std::min(w, size)) / 2, oy = (size - std::min(h, size)) / 2;
    for (std::uint32_t y = 0; y < std::min(h, size); ++y)
        for (std::uint32_t x = 0; x < std::min(w, size); ++x) {
            const float fx = std::clamp((static_cast<float>(x) + 0.5f) / scale - 0.5f, 0.0f, static_cast<float>(cur.width - 1));
            const float fy = std::clamp((static_cast<float>(y) + 0.5f) / scale - 0.5f, 0.0f, static_cast<float>(cur.height - 1));
            const auto x0 = static_cast<std::uint32_t>(fx), y0 = static_cast<std::uint32_t>(fy);
            const std::uint32_t x1 = std::min(x0 + 1, cur.width - 1), y1 = std::min(y0 + 1, cur.height - 1);
            const float tx = fx - static_cast<float>(x0), ty = fy - static_cast<float>(y0);
            for (int c = 0; c < 4; ++c) {
                const auto at = [&](std::uint32_t sx, std::uint32_t sy) {
                    return static_cast<float>(cur.pixels[(static_cast<std::size_t>(sy) * cur.width + sx) * 4 + c]);
                };
                const float top = at(x0, y0) + (at(x1, y0) - at(x0, y0)) * tx;
                const float bottom = at(x0, y1) + (at(x1, y1) - at(x0, y1)) * tx;
                dst.pixels[(static_cast<std::size_t>(y + oy) * size + x + ox) * 4 + c] =
                    static_cast<std::uint8_t>(std::clamp(top + (bottom - top) * ty + 0.5f, 0.0f, 255.0f));
            }
        }
    return dst;
}

// appimagetool's ARCH names for this build.
[[maybe_unused]] const char* build_arch() {
#if defined(__aarch64__) || defined(_M_ARM64)
    return "aarch64";
#else
    return "x86_64";
#endif
}

void put_be32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int s = 24; s >= 0; s -= 8) out.push_back(static_cast<std::uint8_t>(v >> s));
}

std::string xml_escape(std::string_view s) {
    std::string out;
    for (const char c : s) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        default: out += c;
        }
    }
    return out;
}

void put_le16(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v));
    out.push_back(static_cast<std::uint8_t>(v >> 8));
}
void put_le32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    put_le16(out, v & 0xffffu);
    put_le16(out, v >> 16);
}

// 32-bit BGRA DIB for an icon entry: BITMAPINFOHEADER (double height), bottom-up rows, then an
// all-zero AND mask (alpha decides transparency).
std::vector<std::uint8_t> icon_dib(const render::Image& img) {
    std::vector<std::uint8_t> d;
    put_le32(d, 40);
    put_le32(d, img.width);
    put_le32(d, img.height * 2);
    put_le16(d, 1);
    put_le16(d, 32);
    put_le32(d, 0);
    const std::uint32_t mask_row = ((img.width + 31) / 32) * 4;
    put_le32(d, img.width * img.height * 4 + mask_row * img.height);
    for (int i = 0; i < 4; ++i) put_le32(d, 0);
    for (std::uint32_t y = img.height; y-- > 0;)
        for (std::uint32_t x = 0; x < img.width; ++x) {
            const std::uint8_t* p = &img.pixels[(static_cast<std::size_t>(y) * img.width + x) * 4];
            d.insert(d.end(), {p[2], p[1], p[0], p[3]});
        }
    d.resize(d.size() + static_cast<std::size_t>(mask_row) * img.height, 0);
    return d;
}

} // namespace

Result<std::vector<std::uint8_t>> make_ico(const render::Image& source) {
    if (source.width == 0 || source.height == 0 || source.pixels.size() != static_cast<std::size_t>(source.width) * source.height * 4)
        return make_error(ErrorCode::InvalidArgument, "ico: empty or malformed source image");
    constexpr std::array<std::uint32_t, 6> kSizes{16, 24, 32, 48, 64, 256};
    std::vector<std::vector<std::uint8_t>> images;
    for (const std::uint32_t size : kSizes) {
        const render::Image img = resize(source, size);
        if (size == 256) {
            auto png = render::encode_png(img);
            if (!png) return std::move(png).error();
            images.push_back(std::move(png).value());
        } else {
            images.push_back(icon_dib(img));
        }
    }
    std::vector<std::uint8_t> out;
    put_le16(out, 0);
    put_le16(out, 1);
    put_le16(out, static_cast<std::uint32_t>(images.size()));
    std::uint32_t offset = 6 + 16 * static_cast<std::uint32_t>(images.size());
    for (std::size_t i = 0; i < images.size(); ++i) {
        out.push_back(static_cast<std::uint8_t>(kSizes[i] & 0xffu)); // 256 is stored as 0
        out.push_back(static_cast<std::uint8_t>(kSizes[i] & 0xffu));
        out.push_back(0);
        out.push_back(0);
        put_le16(out, 1);
        put_le16(out, 32);
        put_le32(out, static_cast<std::uint32_t>(images[i].size()));
        put_le32(out, offset);
        offset += static_cast<std::uint32_t>(images[i].size());
    }
    for (const auto& img : images) out.insert(out.end(), img.begin(), img.end());
    return out;
}

#if defined(_WIN32)
namespace {
// RT_ICON / RT_GROUP_ICON as wide resource types (the SDK macros follow UNICODE, which is off).
const LPCWSTR kRtIcon = MAKEINTRESOURCEW(3);
const LPCWSTR kRtGroupIcon = MAKEINTRESOURCEW(14);
struct OldGroup {
    std::optional<WORD> id;   // integer resource name
    std::wstring name;        // or string name
    WORD lang{0};
    std::vector<WORD> icons;  // RT_ICON ids it references
    [[nodiscard]] LPCWSTR resource_name() const { return id ? MAKEINTRESOURCEW(*id) : name.c_str(); }
};
struct Scan {
    HMODULE module{nullptr};
    std::vector<OldGroup> groups;
    LPCWSTR current{nullptr};
};
BOOL CALLBACK on_group_language(HMODULE m, LPCWSTR type, LPCWSTR name, WORD lang, LONG_PTR param) {
    auto& scan = *reinterpret_cast<Scan*>(param);
    OldGroup g;
    if (IS_INTRESOURCE(name)) g.id = static_cast<WORD>(reinterpret_cast<ULONG_PTR>(name));
    else g.name = name;
    g.lang = lang;
    if (HRSRC r = FindResourceExW(m, type, name, lang)) {
        const DWORD size = SizeofResource(m, r);
        HGLOBAL h = LoadResource(m, r);
        const auto* bytes = h ? static_cast<const std::uint8_t*>(LockResource(h)) : nullptr;
        if (bytes && size >= 6) {
            const std::size_t count = bytes[4] | (bytes[5] << 8);
            for (std::size_t i = 0; i < count && 6 + (i + 1) * 14 <= size; ++i) {
                const std::uint8_t* e = bytes + 6 + i * 14;
                g.icons.push_back(static_cast<WORD>(e[12] | (e[13] << 8)));
            }
        }
    }
    scan.groups.push_back(std::move(g));
    return TRUE;
}
BOOL CALLBACK on_group_name(HMODULE m, LPCWSTR type, LPWSTR name, LONG_PTR param) {
    EnumResourceLanguagesW(m, type, name, on_group_language, param);
    return TRUE;
}
std::string last_error_text(const char* what) { return std::format("{} failed (Windows error {})", what, GetLastError()); }
} // namespace
#endif

Status set_windows_executable_icon(const fs::Path& exe, std::span<const std::uint8_t> ico) {
    const auto rd16 = [&](std::size_t at) { return static_cast<std::uint32_t>(ico[at] | (ico[at + 1] << 8)); };
    const auto rd32 = [&](std::size_t at) { return rd16(at) | (rd16(at + 2) << 16); };
    if (ico.size() < 6 || rd16(0) != 0 || rd16(2) != 1 || rd16(4) == 0 || ico.size() < 6 + 16 * std::size_t{rd16(4)})
        return make_error(ErrorCode::InvalidArgument, "not an .ico file");
    const std::size_t count = rd16(4);
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t e = 6 + i * 16;
        if (std::uint64_t{rd32(e + 12)} + rd32(e + 8) > ico.size()) return make_error(ErrorCode::InvalidArgument, "truncated .ico file");
    }
#if !defined(_WIN32)
    (void)exe;
    return make_error(ErrorCode::Unsupported, "executable icons can only be changed on Windows");
#else
    Scan scan;
    scan.module = LoadLibraryExW(exe.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    if (!scan.module) return make_error(ErrorCode::IoError, last_error_text("LoadLibraryEx"));
    EnumResourceNamesW(scan.module, kRtGroupIcon, on_group_name, reinterpret_cast<LONG_PTR>(&scan));
    FreeLibrary(scan.module);
    HANDLE u = BeginUpdateResourceW(exe.c_str(), FALSE);
    if (!u) return make_error(ErrorCode::IoError, last_error_text("BeginUpdateResource"));
    bool ok = true;
    // Remove every existing icon group (all languages) and the images it uses, then add one
    // language-neutral group with the new images, under the first group's name (the one
    // Explorer shows).
    for (const OldGroup& g : scan.groups) {
        ok = ok && FALSE != UpdateResourceW(u, kRtGroupIcon, g.resource_name(), g.lang, nullptr, 0);
        for (const WORD id : g.icons) ok = ok && FALSE != UpdateResourceW(u, kRtIcon, MAKEINTRESOURCEW(id), g.lang, nullptr, 0);
    }
    const WORD lang = MAKELANGID(LANG_NEUTRAL, SUBLANG_NEUTRAL);
    std::vector<std::uint8_t> group(ico.begin(), ico.begin() + 6);
    for (std::size_t i = 0; i < count && ok; ++i) {
        const std::size_t e = 6 + i * 16;
        const auto id = static_cast<WORD>(i + 1);
        ok = FALSE != UpdateResourceW(u, kRtIcon, MAKEINTRESOURCEW(id), lang, const_cast<std::uint8_t*>(ico.data() + rd32(e + 12)), rd32(e + 8));
        group.insert(group.end(), ico.begin() + static_cast<std::ptrdiff_t>(e), ico.begin() + static_cast<std::ptrdiff_t>(e + 12));
        group.push_back(static_cast<std::uint8_t>(id));
        group.push_back(static_cast<std::uint8_t>(id >> 8));
    }
    const OldGroup* first = scan.groups.empty() ? nullptr : &scan.groups.front();
    const LPCWSTR name = first ? first->resource_name() : MAKEINTRESOURCEW(1);
    ok = ok && FALSE != UpdateResourceW(u, kRtGroupIcon, name, lang, group.data(), static_cast<DWORD>(group.size()));
    if (!ok) {
        const std::string err = last_error_text("UpdateResource");
        EndUpdateResourceW(u, TRUE);
        return make_error(ErrorCode::IoError, err);
    }
    if (!EndUpdateResourceW(u, FALSE)) return make_error(ErrorCode::IoError, last_error_text("EndUpdateResource"));
    return {};
#endif
}

namespace {

constexpr std::size_t kMaxVersionText = 1024; // UTF-16 units per version string value

// One VS_VERSIONINFO-style node: wLength, wValueLength, wType, key (UTF-16, NUL), padding to
// 32 bits, value, padding, children. `value_units` is the value length in WCHARs for text
// values and in bytes for binary ones.
struct VersionNode {
    std::vector<std::uint8_t> bytes;
    static void put16(std::vector<std::uint8_t>& b, std::uint32_t v) {
        b.push_back(static_cast<std::uint8_t>(v));
        b.push_back(static_cast<std::uint8_t>(v >> 8));
    }
    // UTF-8 to UTF-16, NUL-terminated, at most `max_units` code units before the NUL (a pair is
    // never split). Invalid bytes, overlong forms, surrogates and code points past U+10FFFF
    // become U+FFFD one byte at a time (ADR-1433): unchecked continuation bytes swallowed the
    // next character ("\xC3A") and code points past U+10FFFF overflowed the surrogate pair.
    static void put_text(std::vector<std::uint8_t>& b, std::string_view utf8, std::size_t max_units = std::numeric_limits<std::size_t>::max()) {
        std::size_t units = 0;
        for (std::size_t i = 0; i < utf8.size();) {
            const auto c = static_cast<unsigned char>(utf8[i]);
            std::uint32_t cp = c;
            std::size_t n = 1;
            if (c >= 0x80) {
                n = c >= 0xC2 && c <= 0xDF ? 2 : c >= 0xE0 && c <= 0xEF ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
                bool ok = n != 0 && i + n <= utf8.size();
                for (std::size_t k = 1; ok && k < n; ++k) ok = (static_cast<unsigned char>(utf8[i + k]) & 0xC0) == 0x80;
                if (ok) {
                    cp = n == 2 ? c & 0x1Fu : n == 3 ? c & 0x0Fu : c & 0x07u;
                    for (std::size_t k = 1; k < n; ++k) cp = (cp << 6) | (static_cast<unsigned char>(utf8[i + k]) & 0x3Fu);
                    static constexpr std::uint32_t kMin[5] = {0, 0, 0x80, 0x800, 0x10000};
                    ok = cp >= kMin[n] && cp <= 0x10FFFF && !(cp >= 0xD800 && cp <= 0xDFFF);
                }
                if (!ok) cp = 0xFFFD, n = 1;
            }
            const std::size_t need = cp >= 0x10000 ? 2 : 1;
            if (units + need > max_units) break;
            units += need;
            i += n;
            if (cp >= 0x10000) {
                cp -= 0x10000;
                put16(b, 0xD800 + (cp >> 10));
                put16(b, 0xDC00 + (cp & 0x3FF));
            } else {
                put16(b, cp);
            }
        }
        put16(b, 0);
    }
    static void pad(std::vector<std::uint8_t>& b) {
        while (b.size() % 4) b.push_back(0);
    }
    static VersionNode make(std::string_view key, std::uint16_t type, std::span<const std::uint8_t> value,
                            std::uint32_t value_units, std::span<const VersionNode> children) {
        VersionNode n;
        auto& b = n.bytes;
        put16(b, 0);
        put16(b, value_units);
        put16(b, type);
        put_text(b, key);
        pad(b);
        b.insert(b.end(), value.begin(), value.end());
        for (const VersionNode& c : children) {
            pad(b);
            b.insert(b.end(), c.bytes.begin(), c.bytes.end());
        }
        b[0] = static_cast<std::uint8_t>(b.size());
        b[1] = static_cast<std::uint8_t>(b.size() >> 8);
        return n;
    }
    static VersionNode text(std::string_view key, std::string_view value) {
        // wLength is 16 bits: eight values of at most 1024 units keep the whole resource far
        // below 64 KiB, where a long name made it wrap and export reject it (ADR-1433).
        std::vector<std::uint8_t> v;
        put_text(v, value, kMaxVersionText);
        return make(key, 1, v, static_cast<std::uint32_t>(v.size() / 2), {});
    }
};

} // namespace

std::vector<std::uint8_t> make_windows_version_info(const WindowsVersionInfo& info) {
    // Numeric version: up to four dot-separated numbers from the start of the text.
    std::array<std::uint32_t, 4> num{};
    {
        std::size_t part = 0;
        for (std::size_t i = 0; i < info.version.size() && part < 4;) {
            if (!std::isdigit(static_cast<unsigned char>(info.version[i]))) break;
            std::uint32_t v = 0;
            while (i < info.version.size() && std::isdigit(static_cast<unsigned char>(info.version[i])))
                v = std::min<std::uint32_t>(65535, v * 10 + static_cast<std::uint32_t>(info.version[i++] - '0'));
            num[part++] = v;
            if (i < info.version.size() && info.version[i] == '.') ++i;
            else break;
        }
    }
    std::vector<std::uint8_t> fixed;
    const auto put32 = [&](std::uint32_t v) {
        VersionNode::put16(fixed, v & 0xFFFF);
        VersionNode::put16(fixed, v >> 16);
    };
    const std::uint32_t ms = (num[0] << 16) | num[1], ls = (num[2] << 16) | num[3];
    put32(0xFEEF04BD); // signature
    put32(0x00010000); // structure version
    put32(ms);         // file version
    put32(ls);
    put32(ms);         // product version
    put32(ls);
    put32(0x3F);       // file flags mask
    put32(0);          // file flags
    put32(0x00040004); // VOS_NT_WINDOWS32
    put32(1);          // VFT_APP
    put32(0);          // subtype
    put32(0);          // date
    put32(0);
    std::vector<VersionNode> strings;
    const auto add = [&](std::string_view key, std::string_view value) {
        if (!value.empty()) strings.push_back(VersionNode::text(key, value));
    };
    std::string internal = info.original_filename;
    if (internal.size() > 4 && internal.ends_with(".exe")) internal.resize(internal.size() - 4);
    add("CompanyName", info.company_name);
    add("FileDescription", info.product_name);
    add("FileVersion", info.version);
    add("InternalName", internal);
    add("LegalCopyright", info.copyright);
    add("OriginalFilename", info.original_filename);
    add("ProductName", info.product_name);
    add("ProductVersion", info.version);
    const VersionNode table = VersionNode::make("040904B0", 1, {}, 0, strings);
    const VersionNode string_info = VersionNode::make("StringFileInfo", 1, {}, 0, std::span(&table, 1));
    const std::array<std::uint8_t, 4> translation{0x09, 0x04, 0xB0, 0x04}; // US English, Unicode
    const VersionNode var = VersionNode::make("Translation", 0, translation, 4, {});
    const VersionNode var_info = VersionNode::make("VarFileInfo", 1, {}, 0, std::span(&var, 1));
    const std::array<VersionNode, 2> children{string_info, var_info};
    return VersionNode::make("VS_VERSION_INFO", 0, fixed, static_cast<std::uint32_t>(fixed.size()), children).bytes;
}

#if defined(_WIN32)
namespace {
BOOL CALLBACK on_version_lang(HMODULE, LPCWSTR, LPCWSTR, WORD lang, LONG_PTR param) {
    reinterpret_cast<std::vector<WORD>*>(param)->push_back(lang);
    return TRUE;
}
} // namespace
#endif

Status set_windows_executable_version(const fs::Path& exe, std::span<const std::uint8_t> resource) {
    if (resource.size() < 6 || static_cast<std::size_t>(resource[0] | (resource[1] << 8)) != resource.size())
        return make_error(ErrorCode::InvalidArgument, "not a version resource");
#if !defined(_WIN32)
    (void)exe;
    return make_error(ErrorCode::Unsupported, "executable version information can only be changed on Windows");
#else
    std::vector<WORD> langs;
    if (HMODULE m = LoadLibraryExW(exe.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE)) {
        EnumResourceLanguagesW(m, MAKEINTRESOURCEW(16), MAKEINTRESOURCEW(1), on_version_lang, reinterpret_cast<LONG_PTR>(&langs));
        FreeLibrary(m);
    } else {
        return make_error(ErrorCode::IoError, last_error_text("LoadLibraryEx"));
    }
    HANDLE u = BeginUpdateResourceW(exe.c_str(), FALSE);
    if (!u) return make_error(ErrorCode::IoError, last_error_text("BeginUpdateResource"));
    const WORD us = MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US);
    bool ok = true;
    for (const WORD lang : langs)
        if (lang != us) ok = ok && FALSE != UpdateResourceW(u, MAKEINTRESOURCEW(16), MAKEINTRESOURCEW(1), lang, nullptr, 0);
    ok = ok && FALSE != UpdateResourceW(u, MAKEINTRESOURCEW(16), MAKEINTRESOURCEW(1), us, const_cast<std::uint8_t*>(resource.data()),
                                        static_cast<DWORD>(resource.size()));
    if (!ok) {
        const std::string err = last_error_text("UpdateResource");
        EndUpdateResourceW(u, TRUE);
        return make_error(ErrorCode::IoError, err);
    }
    if (!EndUpdateResourceW(u, FALSE)) return make_error(ErrorCode::IoError, last_error_text("EndUpdateResource"));
    return {};
#endif
}

Result<std::string> find_appimagetool() {
    if (const char* env = std::getenv("GAMUT_APPIMAGETOOL"); env && *env) return std::string(env);
    for (const char* name : {"appimagetool", "appimagetool-x86_64.AppImage", "appimagetool-aarch64.AppImage"})
        if (auto found = process::find_executable(name)) return std::move(found).value();
    return make_error(ErrorCode::NotFound, "--bundle appimage needs appimagetool (https://github.com/AppImage/appimagetool/releases) "
                                           "on PATH or GAMUT_APPIMAGETOOL set to it; --bundle none writes a plain folder");
}

std::string linux_desktop_entry(std::string_view display_name, std::string_view executable) {
    // Desktop entry values cannot contain newlines; Name is free text, Exec/Icon are our base name.
    std::string name;
    for (const char c : display_name) name += (c == '\n' || c == '\r') ? ' ' : c;
    return std::format("[Desktop Entry]\nType=Application\nName={}\nExec={}\nIcon={}\nCategories=Game;\nTerminal=false\n", name,
                       executable, executable);
}

Status build_appimage(const std::string& tool, const fs::Path& app_dir, std::string_view executable, std::string_view display_name,
                      const render::Image& icon, const fs::Path& out_file) {
    const std::string exe(executable);
    GAMUT_TRY_STATUS(fs::write_text_atomic(app_dir / "AppRun", "#!/bin/sh\n# Gamut game launcher (ADR-0439)\nHERE=\"$(dirname \"$(readlink -f \"$0\")\")\"\n"
                                                                "exec \"$HERE/usr/bin/" + exe + "\" \"$@\"\n"));
    std::error_code ec;
    std::filesystem::permissions(app_dir / "AppRun", std::filesystem::perms::owner_all | std::filesystem::perms::group_read |
                                                         std::filesystem::perms::group_exec | std::filesystem::perms::others_read |
                                                         std::filesystem::perms::others_exec, ec);
    GAMUT_TRY_STATUS(fs::write_text_atomic(app_dir / (exe + ".desktop"), linux_desktop_entry(display_name, exe)));
    auto png = render::encode_png(resize(icon, 256));
    if (!png) return std::move(png).error();
    GAMUT_TRY_STATUS(fs::write_atomic(app_dir / (exe + ".png"), *png));
    GAMUT_TRY_STATUS(fs::write_atomic(app_dir / ".DirIcon", *png));
    // AppImage tools need FUSE unless told to extract themselves (containers, CI).
#if !defined(_WIN32)
    ::setenv("APPIMAGE_EXTRACT_AND_RUN", "1", 0);
    ::setenv("ARCH", build_arch(), 0);
#endif
    std::filesystem::remove(out_file, ec);
    process::LaunchOptions lo;
    lo.args = {tool, "--no-appstream", app_dir.string(), out_file.string()};
    auto child = process::ChildProcess::spawn(lo);
    if (!child) return std::move(child).error();
    (*child)->close_stdin();
    // Drain stdout so a chatty tool cannot block on a full pipe.
    while (true) {
        auto line = (*child)->read_line(-1);
        if (!line) break;
    }
    const auto code = (*child)->wait(-1);
    if (!code || *code != 0 || !std::filesystem::is_regular_file(out_file, ec))
        return make_error(ErrorCode::IoError, "appimagetool failed (exit " + (code ? std::to_string(*code) : std::string("?")) + "); the AppDir is kept in " + app_dir.string());
    std::filesystem::permissions(out_file, std::filesystem::perms::owner_exec | std::filesystem::perms::group_exec |
                                               std::filesystem::perms::others_exec, std::filesystem::perm_options::add, ec);
    return {};
}

Result<std::vector<std::uint8_t>> make_icns(const render::Image& source) {
    if (source.width == 0 || source.height == 0 || source.pixels.size() != static_cast<std::size_t>(source.width) * source.height * 4)
        return make_error(ErrorCode::InvalidArgument, "icns: empty or malformed source image");
    // PNG-compressed members (macOS 10.7+).
    constexpr std::array<std::pair<const char*, std::uint32_t>, 6> kTypes{
        {{"icp4", 16}, {"icp5", 32}, {"icp6", 64}, {"ic07", 128}, {"ic08", 256}, {"ic09", 512}}};
    std::vector<std::uint8_t> body;
    for (const auto& [type, size] : kTypes) {
        auto png = render::encode_png(resize(source, size));
        if (!png) return std::move(png).error();
        body.insert(body.end(), type, type + 4);
        put_be32(body, static_cast<std::uint32_t>(png->size() + 8));
        body.insert(body.end(), png->begin(), png->end());
    }
    std::vector<std::uint8_t> out{'i', 'c', 'n', 's'};
    put_be32(out, static_cast<std::uint32_t>(body.size() + 8));
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

std::string bundle_identifier(std::string_view game_name) {
    std::string id;
    for (const char ch : game_name) {
        const auto c = static_cast<unsigned char>(ch);
        if (std::isalnum(c)) id += static_cast<char>(std::tolower(c));
        else if (!id.empty() && id.back() != '-') id += '-';
    }
    while (!id.empty() && id.back() == '-') id.pop_back();
    return "io.gamut.game." + (id.empty() ? std::string("game") : id);
}

std::string macos_info_plist(std::string_view display_name, std::string_view executable, std::string_view identifier,
                             std::string_view icon_file, std::string_view version) {
    return std::format(R"(<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleDevelopmentRegion</key><string>en</string>
  <key>CFBundleDisplayName</key><string>{0}</string>
  <key>CFBundleName</key><string>{0}</string>
  <key>CFBundleExecutable</key><string>{1}</string>
  <key>CFBundleIdentifier</key><string>{2}</string>
  <key>CFBundleIconFile</key><string>{3}</string>
  <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>{4}</string>
  <key>CFBundleVersion</key><string>{4}</string>
  <key>LSApplicationCategoryType</key><string>public.app-category.games</string>
  <key>LSMinimumSystemVersion</key><string>11.0</string>
  <key>NSHighResolutionCapable</key><true/>
  <key>NSMicrophoneUsageDescription</key><string>This game can use the microphone for voice input.</string>
</dict>
</plist>
)",
                       xml_escape(display_name), xml_escape(executable), xml_escape(identifier), xml_escape(icon_file),
                       xml_escape(version));
}

fs::Path default_game_folder(const fs::Path& executable_dir) {
    std::error_code ec;
    const fs::Path beside = executable_dir / "game";
    if (std::filesystem::is_directory(beside, ec)) return beside;
    if (executable_dir.filename() == "MacOS" && executable_dir.parent_path().filename() == "Contents") {
        const fs::Path resources = executable_dir.parent_path() / "Resources" / "game";
        if (std::filesystem::is_directory(resources, ec)) return resources;
    }
    return beside;
}

} // namespace gamut::player
