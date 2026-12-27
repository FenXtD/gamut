// SPDX-License-Identifier: Apache-2.0
// Floating-point heightmap formats (ADR-1278): OpenEXR (scanline and tiled, NONE / RLE / ZIPS /
// ZIP / PIZ / PXR24), baseline TIFF and GeoTIFF (8/16/32-bit integer, 16/32/64-bit float, strips or
// tiles, none / PackBits / LZW / Deflate, horizontal and floating-point predictors, GDAL no-data),
// PFM and raw 32-bit float. Written from the public specifications (OpenEXR file layout and
// technical introduction, TIFF 6.0, Adobe Photoshop TIFF technical note 3, Paul Debevec's PFM).
// Untrusted input: every offset, count and size is checked before it is used.
#include "heightmap_formats.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <string>

namespace gamut::terrain::detail {
namespace {
Error bad(std::string message) { return make_error(ErrorCode::ParseError, "heightmap: " + std::move(message)); }
Error unsupported(std::string message) { return make_error(ErrorCode::Unsupported, "heightmap: " + std::move(message)); }

constexpr std::uint64_t kMaxPixels = std::uint64_t{kMaxHeightmapSize} * kMaxHeightmapSize;

Status check_size(std::uint64_t w, std::uint64_t h) {
    if (w < 2 || h < 2 || w > kMaxHeightmapSize || h > kMaxHeightmapSize)
        return bad(std::format("{} x {} is outside 2..{}", w, h, kMaxHeightmapSize));
    return {};
}

float bits_to_float(std::uint32_t u) noexcept { return std::bit_cast<float>(u); }
std::uint32_t float_bits(float f) noexcept { return std::bit_cast<std::uint32_t>(f); }

// Bounds-checked little- or big-endian reader over the whole file.
struct Reader {
    std::span<const std::uint8_t> b;
    bool big{false};
    [[nodiscard]] bool has(std::uint64_t off, std::uint64_t n) const noexcept { return off <= b.size() && n <= b.size() - off; }
    [[nodiscard]] std::uint64_t un(std::uint64_t off, unsigned n) const noexcept {
        std::uint64_t v = 0;
        for (unsigned i = 0; i < n; ++i) {
            const std::uint64_t byte = b[off + i];
            v |= big ? byte << (8 * (n - 1 - i)) : byte << (8 * i);
        }
        return v;
    }
};

void put_le(std::vector<std::uint8_t>& out, std::uint64_t v, unsigned n) {
    for (unsigned i = 0; i < n; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
void set_le(std::vector<std::uint8_t>& out, std::size_t at, std::uint64_t v, unsigned n) {
    for (unsigned i = 0; i < n; ++i) out[at + i] = static_cast<std::uint8_t>(v >> (8 * i));
}

// ---------------------------------------------------------------------------------------------
// OpenEXR
// ---------------------------------------------------------------------------------------------
enum ExrCompression : std::uint8_t { kNone = 0, kRle = 1, kZips = 2, kZip = 3, kPiz = 4, kPxr24 = 5, kB44 = 6, kB44a = 7, kDwaa = 8, kDwab = 9 };

struct ExrChannel {
    std::string name;
    std::uint32_t type{0}; // 0 uint, 1 half, 2 float
    std::int32_t xs{1}, ys{1};
    [[nodiscard]] std::uint32_t bytes() const noexcept { return type == 1 ? 2u : 4u; }
};

// The ZIP/RLE predictor and byte interleave: undo the delta, then put the two halves back
// together (first half of the buffer holds the even bytes).
void exr_unpredict(std::vector<std::uint8_t>& t) {
    for (std::size_t i = 1; i < t.size(); ++i) t[i] = static_cast<std::uint8_t>(t[i - 1] + t[i] - 128);
    std::vector<std::uint8_t> out(t.size());
    const std::size_t half = (t.size() + 1) / 2;
    for (std::size_t i = 0; i < t.size(); ++i) out[i] = (i % 2 == 0) ? t[i / 2] : t[half + i / 2];
    t.swap(out);
}

void exr_predict(std::vector<std::uint8_t>& raw) {
    std::vector<std::uint8_t> t(raw.size());
    const std::size_t half = (raw.size() + 1) / 2;
    for (std::size_t i = 0; i < raw.size(); ++i) (i % 2 == 0 ? t[i / 2] : t[half + i / 2]) = raw[i];
    for (std::size_t i = t.size(); i-- > 1;) t[i] = static_cast<std::uint8_t>(t[i] - t[i - 1] + 128);
    raw.swap(t);
}

Result<std::vector<std::uint8_t>> exr_rle(std::span<const std::uint8_t> in, std::size_t expected) {
    std::vector<std::uint8_t> out;
    out.reserve(expected);
    std::size_t i = 0;
    while (i < in.size()) {
        const auto count = static_cast<std::int8_t>(in[i++]);
        if (count < 0) {
            const auto n = static_cast<std::size_t>(-count);
            if (i + n > in.size() || out.size() + n > expected) return bad("EXR: RLE run past the block");
            out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(i), in.begin() + static_cast<std::ptrdiff_t>(i + n));
            i += n;
        } else {
            const auto n = static_cast<std::size_t>(count) + 1;
            if (i >= in.size() || out.size() + n > expected) return bad("EXR: RLE run past the block");
            out.insert(out.end(), n, in[i++]);
        }
    }
    if (out.size() != expected) return bad("EXR: RLE block has the wrong size");
    return out;
}

// PIZ: a wavelet transform of 16-bit words, Huffman coded after a bitmap of the words used.
// Follows the OpenEXR reference layout (ImfPizCompressor, ImfHuf, ImfWav).
constexpr int kHufEncBits = 16, kHufDecBits = 14;
constexpr std::uint32_t kHufEncSize = (1u << kHufEncBits) + 1, kHufDecSize = 1u << kHufDecBits, kHufDecMask = kHufDecSize - 1;
constexpr int kShortZeroCodeRun = 59, kLongZeroCodeRun = 63, kShortestLongRun = 2 + kLongZeroCodeRun - kShortZeroCodeRun;

struct HufDec {
    int len{0}, lit{0};
    std::vector<std::uint32_t> p; // long codes
};

struct BitIn {
    std::span<const std::uint8_t> b;
    std::size_t pos{0};
    std::uint64_t c{0};
    int lc{0};
    bool get(int n, std::uint64_t& v) {
        while (lc < n) {
            if (pos >= b.size()) return false;
            c = (c << 8) | b[pos++];
            lc += 8;
        }
        lc -= n;
        v = (c >> lc) & ((std::uint64_t{1} << n) - 1);
        return true;
    }
};

std::uint64_t huf_length(std::uint64_t code) { return code & 63; }
std::uint64_t huf_code(std::uint64_t code) { return code >> 6; }

void huf_canonical(std::vector<std::uint64_t>& hcode) {
    std::array<std::uint64_t, 59> n{};
    for (std::uint32_t i = 0; i < kHufEncSize; ++i) ++n[hcode[i]];
    std::uint64_t c = 0;
    for (int i = 58; i > 0; --i) {
        const std::uint64_t nc = (c + n[i]) >> 1;
        n[i] = c;
        c = nc;
    }
    for (std::uint32_t i = 0; i < kHufEncSize; ++i) {
        const std::uint64_t l = hcode[i];
        if (l > 0) hcode[i] = l | (n[l]++ << 6);
    }
}

Result<std::vector<std::uint16_t>> huf_uncompress(std::span<const std::uint8_t> in, std::size_t nraw) {
    if (in.size() < 20) return bad("EXR: PIZ Huffman header is truncated");
    const auto rd = [&](std::size_t o) {
        return std::uint32_t{in[o]} | (std::uint32_t{in[o + 1]} << 8) | (std::uint32_t{in[o + 2]} << 16) | (std::uint32_t{in[o + 3]} << 24);
    };
    const std::uint32_t im = rd(0), iM = rd(4), nbits = rd(12);
    if (im >= kHufEncSize || iM >= kHufEncSize) return bad("EXR: PIZ Huffman table range is invalid");
    std::span<const std::uint8_t> rest = in.subspan(20);
    // Code lengths, run-length packed with 6-bit symbols.
    std::vector<std::uint64_t> hcode(kHufEncSize, 0);
    BitIn bi{rest};
    for (std::uint32_t i = im; i <= iM; ++i) {
        std::uint64_t l = 0;
        if (!bi.get(6, l)) return bad("EXR: PIZ Huffman table is truncated");
        hcode[i] = l;
        if (l == kLongZeroCodeRun) {
            std::uint64_t z = 0;
            if (!bi.get(8, z)) return bad("EXR: PIZ Huffman table is truncated");
            const std::uint64_t run = z + kShortestLongRun;
            if (i + run > iM + 1) return bad("EXR: PIZ Huffman table run is too long");
            for (std::uint64_t k = 0; k < run; ++k) hcode[i++] = 0;
            --i;
        } else if (l >= kShortZeroCodeRun) {
            const std::uint64_t run = l - kShortZeroCodeRun + 2;
            if (i + run > iM + 1) return bad("EXR: PIZ Huffman table run is too long");
            for (std::uint64_t k = 0; k < run; ++k) hcode[i++] = 0;
            --i;
        }
    }
    huf_canonical(hcode);
    const std::size_t table_bytes = bi.pos;
    if (nbits > 8 * (rest.size() - table_bytes)) return bad("EXR: PIZ Huffman data is truncated");
    // Decoding table.
    std::vector<HufDec> dec(kHufDecSize);
    for (std::uint32_t i = im; i <= iM; ++i) {
        const std::uint64_t c = huf_code(hcode[i]);
        const int l = static_cast<int>(huf_length(hcode[i]));
        if (l == 0) continue;
        if (c >> l) return bad("EXR: PIZ Huffman code is invalid");
        if (l > kHufDecBits) {
            HufDec& d = dec[(c >> (l - kHufDecBits)) & kHufDecMask];
            if (d.len) return bad("EXR: PIZ Huffman table is invalid");
            d.p.push_back(i);
            ++d.lit;
        } else {
            const std::uint64_t first = c << (kHufDecBits - l);
            const std::uint64_t count = std::uint64_t{1} << (kHufDecBits - l);
            for (std::uint64_t k = 0; k < count; ++k) {
                HufDec& d = dec[first + k];
                if (d.len || !d.p.empty()) return bad("EXR: PIZ Huffman table is invalid");
                d.len = l;
                d.lit = static_cast<int>(i);
            }
        }
    }
    // Decode (ImfHuf hufDecode): iM is the run-length code; the 8 bits after it repeat the
    // previous word that many times.
    std::vector<std::uint16_t> out;
    out.reserve(nraw);
    const std::span<const std::uint8_t> data = rest.subspan(table_bytes, std::min<std::size_t>((std::size_t{nbits} + 7) / 8, rest.size() - table_bytes));
    std::uint64_t c = 0;
    int lc = 0;
    std::size_t pos = 0;
    const auto get_char = [&] {
        c = (c << 8) | data[pos++];
        lc += 8;
    };
    const auto emit = [&](std::uint32_t sym) -> Status {
        if (sym == iM) {
            if (lc < 8) {
                if (pos >= data.size()) return bad("EXR: PIZ Huffman run is truncated");
                get_char();
            }
            lc -= 8;
            const auto cs = static_cast<std::uint32_t>((c >> lc) & 0xff);
            if (out.empty() || out.size() + cs > nraw) return bad("EXR: PIZ Huffman run is invalid");
            const std::uint16_t prev = out.back();
            out.insert(out.end(), cs, prev);
        } else {
            if (out.size() >= nraw) return bad("EXR: PIZ Huffman data is too long");
            out.push_back(static_cast<std::uint16_t>(sym));
        }
        return {};
    };
    while (pos < data.size()) {
        get_char();
        while (lc >= kHufDecBits) {
            const HufDec& d = dec[(c >> (lc - kHufDecBits)) & kHufDecMask];
            if (d.len) {
                lc -= d.len;
                if (auto st = emit(static_cast<std::uint32_t>(d.lit)); !st) return st.error();
                continue;
            }
            if (d.p.empty()) return bad("EXR: PIZ Huffman code is invalid");
            bool found = false;
            for (const std::uint32_t sym : d.p) {
                const int l = static_cast<int>(huf_length(hcode[sym]));
                while (lc < l && pos < data.size()) get_char();
                if (lc >= l && huf_code(hcode[sym]) == ((c >> (lc - l)) & ((std::uint64_t{1} << l) - 1))) {
                    lc -= l;
                    if (auto st = emit(sym); !st) return st.error();
                    found = true;
                    break;
                }
            }
            if (!found) return bad("EXR: PIZ Huffman code is invalid");
        }
    }
    // The last, short codes: drop the padding bits of the final byte.
    const int pad = static_cast<int>((8 - nbits) & 7);
    c >>= pad;
    lc -= pad;
    while (lc > 0) {
        const HufDec& d = dec[(c << (kHufDecBits - lc)) & kHufDecMask];
        if (!d.len || d.len > lc) return bad("EXR: PIZ Huffman data ends inside a code");
        lc -= d.len;
        if (auto st = emit(static_cast<std::uint32_t>(d.lit)); !st) return st.error();
    }
    if (out.size() != nraw) return bad("EXR: PIZ Huffman data has the wrong length");
    return out;
}

// 2D Haar-like wavelet decode (14-bit and 16-bit variants), in place.
constexpr int kNBits = 16, kAOffset = 1 << (kNBits - 1), kModMask = (1 << kNBits) - 1;
void wdec14(std::uint16_t l, std::uint16_t h, std::uint16_t& a, std::uint16_t& b) {
    const auto ls = static_cast<std::int16_t>(l), hs = static_cast<std::int16_t>(h);
    const int hi = hs;
    const int ai = ls + (hi & 1) + (hi >> 1);
    a = static_cast<std::uint16_t>(static_cast<std::int16_t>(ai));
    b = static_cast<std::uint16_t>(static_cast<std::int16_t>(ai - hi));
}
void wdec16(std::uint16_t l, std::uint16_t h, std::uint16_t& a, std::uint16_t& b) {
    const int m = l, d = h;
    const int bb = (m - (d >> 1)) & kModMask;
    const int aa = (d + bb - kAOffset) & kModMask;
    b = static_cast<std::uint16_t>(bb);
    a = static_cast<std::uint16_t>(aa);
}
void wav2_decode(std::uint16_t* in, int nx, int ox, int ny, int oy, std::uint16_t mx) {
    const bool w14 = mx < (1 << 14);
    const int n = std::min(nx, ny);
    int p = 1, p2;
    while (p <= n) p <<= 1;
    p >>= 1;
    p2 = p;
    p >>= 1;
    while (p >= 1) {
        std::uint16_t* py = in;
        std::uint16_t* ey = in + oy * (ny - p2);
        const int oy1 = oy * p, oy2 = oy * p2, ox1 = ox * p, ox2 = ox * p2;
        std::uint16_t i00, i01, i10, i11;
        for (; py <= ey; py += oy2) {
            std::uint16_t* px = py;
            std::uint16_t* ex = py + ox * (nx - p2);
            for (; px <= ex; px += ox2) {
                std::uint16_t* p01 = px + ox1;
                std::uint16_t* p10 = px + oy1;
                std::uint16_t* p11 = p10 + ox1;
                if (w14) {
                    wdec14(*px, *p10, i00, i10);
                    wdec14(*p01, *p11, i01, i11);
                    wdec14(i00, i01, *px, *p01);
                    wdec14(i10, i11, *p10, *p11);
                } else {
                    wdec16(*px, *p10, i00, i10);
                    wdec16(*p01, *p11, i01, i11);
                    wdec16(i00, i01, *px, *p01);
                    wdec16(i10, i11, *p10, *p11);
                }
            }
            if (nx & p) {
                std::uint16_t* p10 = px + oy1;
                if (w14) wdec14(*px, *p10, i00, *p10);
                else wdec16(*px, *p10, i00, *p10);
                *px = i00;
            }
        }
        if (ny & p) {
            std::uint16_t* px = py;
            std::uint16_t* ex = py + ox * (nx - p2);
            for (; px <= ex; px += ox2) {
                std::uint16_t* p01 = px + ox1;
                if (w14) wdec14(*px, *p01, i00, *p01);
                else wdec16(*px, *p01, i00, *p01);
                *px = i00;
            }
        }
        p2 = p;
        p >>= 1;
    }
}

Result<std::vector<std::uint8_t>> exr_piz(std::span<const std::uint8_t> in, std::size_t expected, const std::vector<ExrChannel>& chans,
                                          std::uint32_t width, std::uint32_t rows) {
    if (in.size() < 4) return bad("EXR: PIZ block is truncated");
    const std::uint16_t min_nz = static_cast<std::uint16_t>(in[0] | (in[1] << 8));
    const std::uint16_t max_nz = static_cast<std::uint16_t>(in[2] | (in[3] << 8));
    std::size_t pos = 4;
    std::array<std::uint8_t, 8192> bitmap{};
    if (max_nz >= 8192) return bad("EXR: PIZ bitmap is invalid");
    if (min_nz <= max_nz) {
        const std::size_t n = std::size_t{max_nz} - min_nz + 1;
        if (pos + n > in.size()) return bad("EXR: PIZ bitmap is truncated");
        std::memcpy(bitmap.data() + min_nz, in.data() + pos, n);
        pos += n;
    }
    // Reverse lookup: compact code -> 16-bit word.
    std::vector<std::uint16_t> lut(65536, 0);
    std::uint32_t k = 0;
    for (std::uint32_t i = 0; i < 65536; ++i)
        if (i == 0 || (bitmap[i >> 3] & (1u << (i & 7)))) lut[k++] = static_cast<std::uint16_t>(i);
    const auto max_value = static_cast<std::uint16_t>(k - 1);
    if (pos + 4 > in.size()) return bad("EXR: PIZ block is truncated");
    const std::uint32_t len = std::uint32_t{in[pos]} | (std::uint32_t{in[pos + 1]} << 8) | (std::uint32_t{in[pos + 2]} << 16) |
                              (std::uint32_t{in[pos + 3]} << 24);
    pos += 4;
    if (len > in.size() - pos) return bad("EXR: PIZ Huffman data is truncated");
    if (expected % 2 != 0) return bad("EXR: PIZ block has an odd size");
    auto words = huf_uncompress(in.subspan(pos, len), expected / 2);
    if (!words) return words.error();
    // Wavelet decode per channel (each 16-bit word plane: a channel of 4-byte samples is two).
    std::size_t at = 0;
    for (const ExrChannel& ch : chans) {
        const int planes = static_cast<int>(ch.bytes() / 2);
        const std::size_t n = std::size_t{width} * rows * static_cast<std::size_t>(planes);
        if (at + n > words->size()) return bad("EXR: PIZ channel data is truncated");
        for (int pl = 0; pl < planes; ++pl)
            wav2_decode(words->data() + at + static_cast<std::size_t>(pl), static_cast<int>(width), planes,
                        static_cast<int>(rows), static_cast<int>(width) * planes, max_value);
        at += n;
    }
    for (std::uint16_t& w : *words) w = lut[w];
    // Words are grouped by channel (all rows); EXR blocks are by row, then channel.
    std::vector<std::uint8_t> out(expected);
    std::vector<std::size_t> chan_start(chans.size());
    std::size_t acc = 0;
    for (std::size_t c = 0; c < chans.size(); ++c) {
        chan_start[c] = acc;
        acc += std::size_t{width} * rows * (chans[c].bytes() / 2);
    }
    std::size_t o = 0;
    for (std::uint32_t y = 0; y < rows; ++y)
        for (std::size_t c = 0; c < chans.size(); ++c) {
            const std::size_t per_row = std::size_t{width} * (chans[c].bytes() / 2);
            const std::uint16_t* src = words->data() + chan_start[c] + std::size_t{y} * per_row;
            for (std::size_t i = 0; i < per_row; ++i) {
                out[o++] = static_cast<std::uint8_t>(src[i] & 0xff);
                out[o++] = static_cast<std::uint8_t>(src[i] >> 8);
            }
        }
    return out;
}

Result<std::vector<std::uint8_t>> exr_pxr24(std::span<const std::uint8_t> in, std::size_t expected, const std::vector<ExrChannel>& chans,
                                            std::uint32_t width, std::uint32_t rows) {
    std::size_t packed = 0;
    for (const ExrChannel& ch : chans) packed += std::size_t{width} * rows * (ch.type == 1 ? 2u : ch.type == 2 ? 3u : 4u);
    auto t = inflate_zlib(in, packed);
    if (!t) return t.error();
    std::vector<std::uint8_t> out(expected);
    std::size_t src = 0, o = 0;
    for (std::uint32_t y = 0; y < rows; ++y)
        for (const ExrChannel& ch : chans) {
            const unsigned planes = ch.type == 1 ? 2u : ch.type == 2 ? 3u : 4u;
            const std::uint8_t* p[4] = {};
            for (unsigned k = 0; k < planes; ++k) p[k] = t->data() + src + std::size_t{k} * width;
            src += std::size_t{planes} * width;
            std::uint32_t pixel = 0;
            for (std::uint32_t x = 0; x < width; ++x) {
                std::uint32_t diff = 0;
                if (ch.type == 1) diff = (std::uint32_t{p[0][x]} << 8) | p[1][x];
                else if (ch.type == 2) diff = (std::uint32_t{p[0][x]} << 24) | (std::uint32_t{p[1][x]} << 16) | (std::uint32_t{p[2][x]} << 8);
                else diff = (std::uint32_t{p[0][x]} << 24) | (std::uint32_t{p[1][x]} << 16) | (std::uint32_t{p[2][x]} << 8) | p[3][x];
                pixel += diff;
                const std::uint32_t v = ch.type == 1 ? (pixel & 0xffff) : pixel;
                for (unsigned k = 0; k < ch.bytes(); ++k) out[o++] = static_cast<std::uint8_t>(v >> (8 * k));
            }
        }
    return out;
}

Result<std::vector<std::uint8_t>> exr_block(std::span<const std::uint8_t> data, std::uint8_t compression, std::size_t expected,
                                            const std::vector<ExrChannel>& chans, std::uint32_t width, std::uint32_t rows) {
    if (data.size() == expected) return std::vector<std::uint8_t>(data.begin(), data.end()); // stored raw
    switch (compression) {
    case kNone: return bad("EXR: uncompressed block has the wrong size");
    case kRle: {
        auto t = exr_rle(data, expected);
        if (!t) return t;
        exr_unpredict(*t);
        return t;
    }
    case kZips:
    case kZip: {
        auto t = inflate_zlib(data, expected);
        if (!t) return t;
        exr_unpredict(*t);
        return t;
    }
    case kPiz: return exr_piz(data, expected, chans, width, rows);
    case kPxr24: return exr_pxr24(data, expected, chans, width, rows);
    default: return unsupported("EXR: B44 and DWA compression are not supported; save with ZIP, PIZ or no compression");
    }
}

std::uint32_t exr_lines_per_block(std::uint8_t c) noexcept {
    switch (c) {
    case kZip:
    case kPxr24: return 16;
    case kPiz:
    case kB44:
    case kB44a:
    case kDwaa: return 32;
    case kDwab: return 256;
    default: return 1;
    }
}

// ---------------------------------------------------------------------------------------------
// TIFF
// ---------------------------------------------------------------------------------------------
Result<std::vector<std::uint8_t>> tiff_packbits(std::span<const std::uint8_t> in, std::size_t expected) {
    std::vector<std::uint8_t> out;
    out.reserve(expected);
    std::size_t i = 0;
    while (i < in.size() && out.size() < expected) {
        const auto n = static_cast<std::int8_t>(in[i++]);
        if (n >= 0) {
            const auto len = static_cast<std::size_t>(n) + 1;
            if (i + len > in.size()) return bad("TIFF: PackBits literal past the strip");
            out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(i), in.begin() + static_cast<std::ptrdiff_t>(i + len));
            i += len;
        } else if (n != -128) {
            const auto len = static_cast<std::size_t>(1 - n);
            if (i >= in.size()) return bad("TIFF: PackBits run past the strip");
            out.insert(out.end(), len, in[i++]);
        }
    }
    if (out.size() < expected) return bad("TIFF: PackBits strip is short");
    out.resize(expected);
    return out;
}

// TIFF LZW: MSB-first codes of 9..12 bits, Clear 256, EndOfInformation 257, early change.
Result<std::vector<std::uint8_t>> tiff_lzw(std::span<const std::uint8_t> in, std::size_t expected) {
    std::vector<std::uint8_t> out;
    out.reserve(expected);
    struct Entry { std::uint16_t prefix; std::uint8_t suffix, first; std::uint32_t len; };
    std::vector<Entry> table(4096);
    for (std::uint32_t i = 0; i < 256; ++i) table[i] = {0xffff, static_cast<std::uint8_t>(i), static_cast<std::uint8_t>(i), 1};
    std::uint32_t next = 258, width = 9;
    std::int32_t prev = -1;
    std::uint64_t acc = 0;
    int bits = 0;
    std::size_t pos = 0;
    std::vector<std::uint8_t> tmp;
    const auto put = [&](std::uint32_t code) {
        const Entry& e = table[code];
        tmp.resize(e.len);
        std::uint32_t c = code;
        for (std::uint32_t k = e.len; k-- > 0;) {
            tmp[k] = table[c].suffix;
            c = table[c].prefix;
        }
        out.insert(out.end(), tmp.begin(), tmp.end());
    };
    while (out.size() < expected) {
        while (bits < static_cast<int>(width)) {
            if (pos >= in.size()) return out.size() >= expected ? Result<std::vector<std::uint8_t>>(std::move(out)) : bad("TIFF: LZW strip is short");
            acc = (acc << 8) | in[pos++];
            bits += 8;
        }
        bits -= static_cast<int>(width);
        const auto code = static_cast<std::uint32_t>((acc >> bits) & ((1u << width) - 1));
        if (code == 256) {
            next = 258;
            width = 9;
            prev = -1;
            continue;
        }
        if (code == 257) break;
        if (prev < 0) {
            if (code > 255) return bad("TIFF: LZW stream starts with an unknown code");
            put(code);
            prev = static_cast<std::int32_t>(code);
            continue;
        }
        if (next >= 4096) return bad("TIFF: LZW table overflow");
        if (code < next) {
            put(code);
            table[next] = {static_cast<std::uint16_t>(prev), table[code].first, table[prev].first, table[prev].len + 1};
        } else if (code == next) {
            table[next] = {static_cast<std::uint16_t>(prev), table[prev].first, table[prev].first, table[prev].len + 1};
            put(code);
        } else {
            return bad("TIFF: LZW code is out of range");
        }
        ++next;
        prev = static_cast<std::int32_t>(code);
        if (next + 1 >= (1u << width) && width < 12) ++width; // early change
    }
    if (out.size() < expected) return bad("TIFF: LZW strip is short");
    out.resize(expected);
    return out;
}

std::vector<std::uint64_t> tiff_values(const Reader& r, std::uint64_t entry, bool& ok) {
    const auto type = static_cast<std::uint32_t>(r.un(entry + 2, 2));
    const std::uint64_t count = r.un(entry + 4, 4);
    unsigned size = 0;
    switch (type) {
    case 1:
    case 2:
    case 6:
    case 7: size = 1; break;
    case 3:
    case 8: size = 2; break;
    case 4:
    case 9:
    case 11: size = 4; break;
    case 12:
    case 16:
    case 17: size = 8; break;
    default: size = 0;
    }
    std::vector<std::uint64_t> v;
    if (size == 0 || count > (std::uint64_t{1} << 26)) return v;
    std::uint64_t off = entry + 8;
    if (count * size > 4) off = r.un(entry + 8, 4);
    if (!r.has(off, count * size)) {
        ok = false;
        return v;
    }
    v.reserve(count);
    for (std::uint64_t i = 0; i < count; ++i) v.push_back(r.un(off + i * size, size));
    return v;
}

std::string tiff_ascii(const Reader& r, std::uint64_t entry) {
    const std::uint64_t count = r.un(entry + 4, 4);
    if (count == 0 || count > 4096) return {};
    std::uint64_t off = entry + 8;
    if (count > 4) off = r.un(entry + 8, 4);
    if (!r.has(off, count)) return {};
    std::string s(reinterpret_cast<const char*>(r.b.data() + off), count);
    while (!s.empty() && (s.back() == '\0' || s.back() == ' ')) s.pop_back();
    return s;
}
} // namespace

float half_to_float(std::uint16_t h) noexcept {
    const std::uint32_t sign = (std::uint32_t{h} & 0x8000u) << 16;
    std::uint32_t exp = (h >> 10) & 0x1f;
    std::uint32_t mant = h & 0x3ffu;
    if (exp == 0) {
        if (mant == 0) return bits_to_float(sign);
        while (!(mant & 0x400u)) {
            mant <<= 1;
            --exp;
        }
        ++exp;
        mant &= 0x3ffu;
    } else if (exp == 31) {
        return bits_to_float(sign | 0x7f800000u | (mant << 13));
    }
    return bits_to_float(sign | ((exp + 112) << 23) | (mant << 13));
}

bool looks_like_exr(std::span<const std::uint8_t> b) noexcept {
    return b.size() >= 8 && b[0] == 0x76 && b[1] == 0x2f && b[2] == 0x31 && b[3] == 0x01;
}
bool looks_like_tiff(std::span<const std::uint8_t> b) noexcept {
    return b.size() >= 8 && ((b[0] == 'I' && b[1] == 'I' && b[2] == 42 && b[3] == 0) || (b[0] == 'M' && b[1] == 'M' && b[2] == 0 && b[3] == 42) ||
                             (b[0] == 'I' && b[1] == 'I' && b[2] == 43 && b[3] == 0) || (b[0] == 'M' && b[1] == 'M' && b[2] == 0 && b[3] == 43));
}
bool looks_like_pfm(std::span<const std::uint8_t> b) noexcept {
    return b.size() >= 3 && b[0] == 'P' && (b[1] == 'f' || b[1] == 'F') && (b[2] == '\n' || b[2] == '\r' || b[2] == ' ');
}

Result<HeightImage> decode_exr(std::span<const std::uint8_t> bytes) {
    const Reader r{bytes, false};
    if (!looks_like_exr(bytes)) return bad("not an OpenEXR file");
    const auto version = static_cast<std::uint32_t>(r.un(4, 4));
    if ((version & 0xff) != 2) return unsupported(std::format("EXR: version {} is not supported", version & 0xff));
    const bool tiled = version & 0x200u, long_names = version & 0x400u, deep = version & 0x800u, multipart = version & 0x1000u;
    (void)long_names;
    if (deep) return unsupported("EXR: deep images are not heightmaps");
    if (multipart) return unsupported("EXR: multi-part files are not supported; save a single-part image");
    std::size_t pos = 8;
    std::vector<ExrChannel> chans;
    int compression = -1;
    std::int32_t xmin = 0, ymin = 0, xmax = -1, ymax = -1;
    std::uint32_t tile_x = 0, tile_y = 0;
    bool have_window = false;
    const auto read_str = [&](std::string& s) -> bool {
        const std::size_t start = pos;
        while (pos < bytes.size() && bytes[pos] != 0 && pos - start < 256) ++pos;
        if (pos >= bytes.size() || bytes[pos] != 0) return false;
        s.assign(reinterpret_cast<const char*>(bytes.data() + start), pos - start);
        ++pos;
        return true;
    };
    for (;;) {
        std::string name, type;
        if (!read_str(name)) return bad("EXR: header is truncated");
        if (name.empty()) break;
        if (!read_str(type) || !r.has(pos, 4)) return bad("EXR: header is truncated");
        const auto size = static_cast<std::uint32_t>(r.un(pos, 4));
        pos += 4;
        if (!r.has(pos, size)) return bad("EXR: header attribute is truncated");
        const std::size_t end = pos + size;
        if (name == "channels" && type == "chlist") {
            std::size_t p = pos;
            while (p < end && bytes[p] != 0) {
                ExrChannel ch;
                const std::size_t s = p;
                while (p < end && bytes[p] != 0) ++p;
                if (p >= end) return bad("EXR: channel list is truncated");
                ch.name.assign(reinterpret_cast<const char*>(bytes.data() + s), p - s);
                ++p;
                if (p + 16 > end) return bad("EXR: channel list is truncated");
                ch.type = static_cast<std::uint32_t>(r.un(p, 4));
                ch.xs = static_cast<std::int32_t>(r.un(p + 8, 4));
                ch.ys = static_cast<std::int32_t>(r.un(p + 12, 4));
                p += 16;
                if (ch.type > 2) return bad("EXR: unknown channel type");
                chans.push_back(std::move(ch));
                if (chans.size() > 1024) return bad("EXR: too many channels");
            }
        } else if (name == "compression" && type == "compression" && size >= 1) {
            compression = bytes[pos];
        } else if (name == "dataWindow" && type == "box2i" && size >= 16) {
            xmin = static_cast<std::int32_t>(r.un(pos, 4));
            ymin = static_cast<std::int32_t>(r.un(pos + 4, 4));
            xmax = static_cast<std::int32_t>(r.un(pos + 8, 4));
            ymax = static_cast<std::int32_t>(r.un(pos + 12, 4));
            have_window = true;
        } else if (name == "tiles" && type == "tiledesc" && size >= 9) {
            tile_x = static_cast<std::uint32_t>(r.un(pos, 4));
            tile_y = static_cast<std::uint32_t>(r.un(pos + 4, 4));
        }
        pos = end;
    }
    if (chans.empty() || compression < 0 || !have_window) return bad("EXR: header lacks channels, compression or dataWindow");
    if (compression > kDwab) return bad("EXR: unknown compression");
    const std::int64_t w64 = std::int64_t{xmax} - xmin + 1, h64 = std::int64_t{ymax} - ymin + 1;
    if (w64 <= 0 || h64 <= 0) return bad("EXR: data window is empty");
    if (auto st = check_size(static_cast<std::uint64_t>(w64), static_cast<std::uint64_t>(h64)); !st) return st.error();
    const auto width = static_cast<std::uint32_t>(w64), height = static_cast<std::uint32_t>(h64);
    for (const ExrChannel& ch : chans)
        if (ch.xs != 1 || ch.ys != 1) return unsupported("EXR: subsampled channels are not supported");
    // Height channel: Y, else R, else Z (depth), else the first; channels are stored sorted by name.
    std::size_t pick = 0;
    bool found = false;
    for (const char* want : {"Y", "R", "Z", "height", "elevation"})
        for (std::size_t i = 0; i < chans.size() && !found; ++i)
            if (chans[i].name == want) {
                pick = i;
                found = true;
            }
    HeightImage img;
    img.width = width;
    img.height = height;
    img.values.assign(std::size_t{width} * height, std::numeric_limits<float>::quiet_NaN());
    const auto store = [&](const std::vector<std::uint8_t>& block, std::uint32_t bw, std::uint32_t rows, std::int64_t x0, std::int64_t y0) {
        std::size_t o = 0;
        for (std::uint32_t y = 0; y < rows; ++y)
            for (std::size_t c = 0; c < chans.size(); ++c) {
                const std::uint32_t nb = chans[c].bytes();
                if (c == pick) {
                    const std::int64_t iy = y0 + y;
                    for (std::uint32_t x = 0; x < bw; ++x) {
                        const std::int64_t ix = x0 + x;
                        const std::size_t s = o + std::size_t{x} * nb;
                        float v = 0;
                        if (chans[c].type == 1) v = half_to_float(static_cast<std::uint16_t>(block[s] | (block[s + 1] << 8)));
                        else {
                            const std::uint32_t u = std::uint32_t{block[s]} | (std::uint32_t{block[s + 1]} << 8) |
                                                    (std::uint32_t{block[s + 2]} << 16) | (std::uint32_t{block[s + 3]} << 24);
                            v = chans[c].type == 2 ? bits_to_float(u) : static_cast<float>(u);
                        }
                        if (ix >= 0 && iy >= 0 && ix < width && iy < height) img.values[static_cast<std::size_t>(iy) * width + static_cast<std::size_t>(ix)] = v;
                    }
                }
                o += std::size_t{bw} * nb;
            }
    };
    std::size_t pixel_bytes = 0;
    for (const ExrChannel& ch : chans) pixel_bytes += ch.bytes();
    if (!tiled) {
        const std::uint32_t lpb = exr_lines_per_block(static_cast<std::uint8_t>(compression));
        const std::uint64_t blocks = (std::uint64_t{height} + lpb - 1) / lpb;
        if (!r.has(pos, blocks * 8)) return bad("EXR: offset table is truncated");
        for (std::uint64_t i = 0; i < blocks; ++i) {
            const std::uint64_t off = r.un(pos + i * 8, 8);
            if (!r.has(off, 8)) return bad("EXR: scanline block offset is out of range");
            const auto y = static_cast<std::int32_t>(r.un(off, 4));
            const auto size = static_cast<std::uint32_t>(r.un(off + 4, 4));
            if (!r.has(off + 8, size)) return bad("EXR: scanline block is truncated");
            const std::int64_t row0 = std::int64_t{y} - ymin;
            if (row0 < 0 || row0 >= height || row0 % lpb != 0) return bad("EXR: scanline block has a bad y");
            const auto rows = static_cast<std::uint32_t>(std::min<std::int64_t>(lpb, height - row0));
            const std::size_t expected = std::size_t{width} * rows * pixel_bytes;
            auto block = exr_block(bytes.subspan(off + 8, size), static_cast<std::uint8_t>(compression), expected, chans, width, rows);
            if (!block) return block.error();
            store(*block, width, rows, 0, row0);
        }
    } else {
        if (tile_x == 0 || tile_y == 0 || tile_x > kMaxHeightmapSize || tile_y > kMaxHeightmapSize) return bad("EXR: tile description is invalid");
        const std::uint64_t tx = (width + tile_x - 1) / tile_x, ty = (height + tile_y - 1) / tile_y;
        const std::uint64_t tiles = tx * ty; // level 0 tiles come first in the offset table
        if (!r.has(pos, tiles * 8)) return bad("EXR: offset table is truncated");
        for (std::uint64_t i = 0; i < tiles; ++i) {
            const std::uint64_t off = r.un(pos + i * 8, 8);
            if (!r.has(off, 20)) return bad("EXR: tile offset is out of range");
            const auto cx = static_cast<std::int32_t>(r.un(off, 4)), cy = static_cast<std::int32_t>(r.un(off + 4, 4));
            const auto lx = static_cast<std::int32_t>(r.un(off + 8, 4)), ly = static_cast<std::int32_t>(r.un(off + 12, 4));
            const auto size = static_cast<std::uint32_t>(r.un(off + 16, 4));
            if (lx != 0 || ly != 0) continue;
            if (cx < 0 || cy < 0 || static_cast<std::uint64_t>(cx) >= tx || static_cast<std::uint64_t>(cy) >= ty) return bad("EXR: tile coordinates are out of range");
            if (!r.has(off + 20, size)) return bad("EXR: tile is truncated");
            const std::uint64_t x0 = std::uint64_t{static_cast<std::uint32_t>(cx)} * tile_x, y0 = std::uint64_t{static_cast<std::uint32_t>(cy)} * tile_y;
            const auto bw = static_cast<std::uint32_t>(std::min<std::uint64_t>(tile_x, width - x0));
            const auto rows = static_cast<std::uint32_t>(std::min<std::uint64_t>(tile_y, height - y0));
            const std::size_t expected = std::size_t{bw} * rows * pixel_bytes;
            auto block = exr_block(bytes.subspan(off + 20, size), static_cast<std::uint8_t>(compression), expected, chans, bw, rows);
            if (!block) return block.error();
            store(*block, bw, rows, static_cast<std::int64_t>(x0), static_cast<std::int64_t>(y0));
        }
    }
    return img;
}

Result<HeightImage> decode_tiff(std::span<const std::uint8_t> bytes) {
    if (!looks_like_tiff(bytes)) return bad("not a TIFF file");
    Reader r{bytes, bytes[0] == 'M'};
    if (r.un(2, 2) == 43) return unsupported("TIFF: BigTIFF is not supported; save a classic TIFF (under 4 GB)");
    const std::uint64_t ifd = r.un(4, 4);
    if (!r.has(ifd, 2)) return bad("TIFF: first directory is out of range");
    const std::uint64_t n = r.un(ifd, 2);
    if (!r.has(ifd + 2, n * 12)) return bad("TIFF: directory is truncated");
    std::uint64_t width = 0, height = 0, compression = 1, spp = 1, rows_per_strip = 0, planar = 1, predictor = 1, tile_w = 0, tile_h = 0,
                  photometric = 1;
    std::vector<std::uint64_t> bps{1}, fmt{1}, offsets, counts;
    std::string nodata;
    bool ok = true;
    for (std::uint64_t i = 0; i < n; ++i) {
        const std::uint64_t e = ifd + 2 + i * 12;
        const auto tag = static_cast<std::uint32_t>(r.un(e, 2));
        if (tag == 42113) {
            nodata = tiff_ascii(r, e);
            continue;
        }
        const auto v = tiff_values(r, e, ok);
        if (!ok) return bad("TIFF: a tag points past the end of the file");
        if (v.empty()) continue;
        switch (tag) {
        case 256: width = v[0]; break;
        case 257: height = v[0]; break;
        case 258: bps = v; break;
        case 259: compression = v[0]; break;
        case 262: photometric = v[0]; break;
        case 273: offsets = v; break;
        case 277: spp = v[0]; break;
        case 278: rows_per_strip = v[0]; break;
        case 279: counts = v; break;
        case 284: planar = v[0]; break;
        case 317: predictor = v[0]; break;
        case 322: tile_w = v[0]; break;
        case 323: tile_h = v[0]; break;
        case 324: offsets = v; break;
        case 325: counts = v; break;
        case 339: fmt = v; break;
        default: break;
        }
    }
    if (auto st = check_size(width, height); !st) return st.error();
    if (spp == 0 || spp > 16) return bad("TIFF: unsupported samples per pixel");
    if (photometric == 3) return unsupported("TIFF: palette images are not heightmaps");
    const std::uint64_t bits = bps[0];
    const std::uint64_t format = fmt[0];
    for (const std::uint64_t b : bps)
        if (b != bits) return unsupported("TIFF: samples of different bit depths are not supported");
    const bool is_float = format == 3, is_signed = format == 2;
    if (format != 1 && format != 2 && format != 3 && format != 4) return unsupported("TIFF: unknown sample format");
    if (is_float ? (bits != 16 && bits != 32 && bits != 64) : (bits != 8 && bits != 16 && bits != 32))
        return unsupported(std::format("TIFF: {}-bit {} samples are not supported", bits, is_float ? "float" : "integer"));
    if (compression != 1 && compression != 5 && compression != 8 && compression != 32946 && compression != 32773)
        return unsupported(std::format("TIFF: compression {} is not supported (use none, LZW, Deflate or PackBits)", compression));
    if (predictor != 1 && predictor != 2 && predictor != 3) return unsupported("TIFF: unknown predictor");
    if (predictor == 3 && !is_float) return bad("TIFF: the floating-point predictor needs float samples");
    const bool tiles = tile_w > 0 && tile_h > 0;
    if (tiles && (tile_w > kMaxHeightmapSize || tile_h > kMaxHeightmapSize || tile_w % 16 || tile_h % 16)) return bad("TIFF: tile size is invalid");
    if (!tiles && rows_per_strip == 0) rows_per_strip = height;
    rows_per_strip = std::min(rows_per_strip, height);
    const std::uint64_t bytes_per_sample = bits / 8;
    const std::uint64_t samples_per_pixel_in_chunk = planar == 2 ? 1 : spp;
    const std::uint64_t across = tiles ? (width + tile_w - 1) / tile_w : 1;
    const std::uint64_t down = tiles ? (height + tile_h - 1) / tile_h : (height + rows_per_strip - 1) / rows_per_strip;
    const std::uint64_t chunks = across * down; // of the first plane
    if (offsets.size() < chunks || counts.size() < chunks) return bad("TIFF: strip or tile tables are short");
    const std::uint64_t cw = tiles ? tile_w : width;
    const std::uint64_t row_bytes = cw * samples_per_pixel_in_chunk * bytes_per_sample;
    HeightImage img;
    img.width = static_cast<std::uint32_t>(width);
    img.height = static_cast<std::uint32_t>(height);
    const bool as_u16 = !is_float && !is_signed && bits <= 16;
    if (as_u16) img.samples.assign(width * height, 0);
    else img.values.assign(width * height, std::numeric_limits<float>::quiet_NaN());
    double nodata_value = std::numeric_limits<double>::quiet_NaN();
    if (!nodata.empty()) {
        char* end = nullptr;
        nodata_value = std::strtod(nodata.c_str(), &end);
        if (end == nodata.c_str()) nodata_value = std::numeric_limits<double>::quiet_NaN();
    }
    for (std::uint64_t ci = 0; ci < chunks; ++ci) {
        const std::uint64_t ch = tiles ? tile_h : std::min(rows_per_strip, height - (ci * rows_per_strip));
        const std::uint64_t expected = row_bytes * ch;
        if (!r.has(offsets[ci], counts[ci])) return bad("TIFF: a strip or tile is past the end of the file");
        const auto in = bytes.subspan(offsets[ci], counts[ci]);
        Result<std::vector<std::uint8_t>> data = std::vector<std::uint8_t>{};
        if (compression == 1) {
            if (in.size() < expected) return bad("TIFF: an uncompressed strip is short");
            data = std::vector<std::uint8_t>(in.begin(), in.begin() + static_cast<std::ptrdiff_t>(expected));
        } else if (compression == 5) data = tiff_lzw(in, expected);
        else if (compression == 32773) data = tiff_packbits(in, expected);
        else data = inflate_zlib(in, expected);
        if (!data) return data.error();
        std::vector<std::uint8_t>& d = *data;
        const std::uint64_t per_row = cw * samples_per_pixel_in_chunk;
        // Predictors work on rows of the chunk.
        for (std::uint64_t y = 0; y < ch; ++y) {
            std::uint8_t* row = d.data() + y * row_bytes;
            if (predictor == 2) {
                const std::uint64_t s = samples_per_pixel_in_chunk;
                if (bits == 8) {
                    for (std::uint64_t i = s; i < per_row; ++i) row[i] = static_cast<std::uint8_t>(row[i] + row[i - s]);
                } else {
                    const auto nb = static_cast<unsigned>(bytes_per_sample);
                    const Reader rr{std::span<const std::uint8_t>(row, row_bytes), r.big};
                    std::vector<std::uint64_t> vals(per_row);
                    for (std::uint64_t i = 0; i < per_row; ++i) vals[i] = rr.un(i * nb, nb);
                    const std::uint64_t mask = nb == 8 ? ~0ull : (std::uint64_t{1} << (8 * nb)) - 1;
                    for (std::uint64_t i = s; i < per_row; ++i) vals[i] = (vals[i] + vals[i - s]) & mask;
                    for (std::uint64_t i = 0; i < per_row; ++i)
                        for (unsigned k = 0; k < nb; ++k)
                            row[i * nb + k] = static_cast<std::uint8_t>(r.big ? vals[i] >> (8 * (nb - 1 - k)) : vals[i] >> (8 * k));
                }
            } else if (predictor == 3) {
                const std::uint64_t s = samples_per_pixel_in_chunk;
                for (std::uint64_t i = s; i < row_bytes; ++i) row[i] = static_cast<std::uint8_t>(row[i] + row[i - s]);
                // Bytes are planes, most significant first; rebuild samples in the file's order.
                std::vector<std::uint8_t> tmp(row, row + row_bytes);
                const auto nb = static_cast<unsigned>(bytes_per_sample);
                for (std::uint64_t i = 0; i < per_row; ++i)
                    for (unsigned k = 0; k < nb; ++k) {
                        const std::uint8_t byte = tmp[k * per_row + i]; // k = 0 is the most significant
                        row[i * nb + (r.big ? k : nb - 1 - k)] = byte;
                    }
            }
        }
        const Reader rd{std::span<const std::uint8_t>(d), r.big};
        const std::uint64_t x0 = tiles ? (ci % across) * tile_w : 0;
        const std::uint64_t y0 = tiles ? (ci / across) * tile_h : ci * rows_per_strip;
        for (std::uint64_t y = 0; y < ch && y0 + y < height; ++y)
            for (std::uint64_t x = 0; x < cw && x0 + x < width; ++x) {
                const std::uint64_t s = (y * cw + x) * samples_per_pixel_in_chunk * bytes_per_sample;
                const std::uint64_t u = rd.un(s, static_cast<unsigned>(bytes_per_sample));
                const std::size_t at = static_cast<std::size_t>((y0 + y) * width + x0 + x);
                if (as_u16) {
                    img.samples[at] = bits == 8 ? static_cast<std::uint16_t>(u * 257) : static_cast<std::uint16_t>(u);
                    continue;
                }
                double v = 0;
                if (is_float) {
                    if (bits == 16) v = half_to_float(static_cast<std::uint16_t>(u));
                    else if (bits == 32) v = bits_to_float(static_cast<std::uint32_t>(u));
                    else v = std::bit_cast<double>(u);
                } else if (is_signed) {
                    if (bits == 8) v = static_cast<std::int8_t>(u);
                    else if (bits == 16) v = static_cast<std::int16_t>(u);
                    else v = static_cast<std::int32_t>(u);
                } else v = static_cast<double>(u);
                if (!std::isnan(nodata_value) && v == nodata_value) v = std::numeric_limits<double>::quiet_NaN();
                img.values[at] = static_cast<float>(v);
            }
    }
    return img;
}

Result<HeightImage> decode_pfm(std::span<const std::uint8_t> bytes) {
    if (!looks_like_pfm(bytes)) return bad("not a PFM file");
    const int channels = bytes[1] == 'F' ? 3 : 1;
    std::size_t pos = 2;
    std::array<std::string, 3> tok;
    for (std::string& t : tok) {
        while (pos < bytes.size() && std::isspace(bytes[pos])) ++pos;
        while (pos < bytes.size() && !std::isspace(bytes[pos]) && t.size() < 32) t.push_back(static_cast<char>(bytes[pos++]));
        if (t.empty()) return bad("PFM: header is truncated");
    }
    if (pos >= bytes.size() || !std::isspace(bytes[pos])) return bad("PFM: header is malformed");
    ++pos; // exactly one whitespace byte before the data
    char* end = nullptr;
    const unsigned long long w = std::strtoull(tok[0].c_str(), &end, 10);
    if (*end) return bad("PFM: width is not a number");
    const unsigned long long h = std::strtoull(tok[1].c_str(), &end, 10);
    if (*end) return bad("PFM: height is not a number");
    const double scale = std::strtod(tok[2].c_str(), &end);
    if (*end || !std::isfinite(scale) || scale == 0) return bad("PFM: scale is invalid");
    if (auto st = check_size(w, h); !st) return st.error();
    const std::uint64_t need = w * h * static_cast<std::uint64_t>(channels) * 4;
    if (bytes.size() - pos < need) return bad("PFM: pixel data is truncated");
    const Reader r{bytes, scale > 0};
    HeightImage img;
    img.width = static_cast<std::uint32_t>(w);
    img.height = static_cast<std::uint32_t>(h);
    img.values.resize(w * h);
    // PFM stores the bottom row first; HeightImage row 0 is the top row like PNG.
    for (std::uint64_t y = 0; y < h; ++y)
        for (std::uint64_t x = 0; x < w; ++x) {
            const std::uint64_t s = pos + ((h - 1 - y) * w + x) * static_cast<std::uint64_t>(channels) * 4;
            img.values[y * w + x] = bits_to_float(static_cast<std::uint32_t>(r.un(s, 4)));
        }
    return img;
}

Result<HeightImage> decode_raw(std::span<const std::uint8_t> bytes, std::uint32_t bytes_per_sample, std::uint32_t width) {
    const char* what = bytes_per_sample == 2 ? "16-bit" : "32-bit float";
    if (bytes.size() % bytes_per_sample != 0)
        return bad(std::format("a {} raw file is a whole number of {}-byte samples", what, bytes_per_sample));
    const std::size_t samples = bytes.size() / bytes_per_sample;
    std::uint64_t w = width, h = 0;
    if (width == 0) {
        const auto side = static_cast<std::uint64_t>(std::llround(std::sqrt(static_cast<double>(samples))));
        if (side * side != samples)
            return bad(std::format("{} samples is not a square; give the width of a non-square {} raw heightmap", samples, what));
        w = h = side;
    } else {
        if (samples % width != 0) return bad(std::format("{} samples is not a whole number of {}-sample rows", samples, width));
        h = samples / width;
    }
    if (auto st = check_size(w, h); !st) return st.error();
    HeightImage img;
    img.width = static_cast<std::uint32_t>(w);
    img.height = static_cast<std::uint32_t>(h);
    const Reader r{bytes, false};
    if (bytes_per_sample == 2) {
        img.samples.resize(samples);
        for (std::size_t i = 0; i < samples; ++i) img.samples[i] = static_cast<std::uint16_t>(r.un(2 * i, 2));
    } else {
        img.values.resize(samples);
        for (std::size_t i = 0; i < samples; ++i) img.values[i] = bits_to_float(static_cast<std::uint32_t>(r.un(4 * i, 4)));
    }
    return img;
}

std::vector<std::uint8_t> encode_raw32(std::span<const float> values) {
    std::vector<std::uint8_t> out;
    out.reserve(values.size() * 4);
    for (const float v : values) put_le(out, float_bits(v), 4);
    return out;
}

std::vector<std::uint8_t> encode_pfm(std::span<const float> values, std::uint32_t width, std::uint32_t height) {
    const std::string header = std::format("Pf\n{} {}\n-1.0\n", width, height);
    std::vector<std::uint8_t> out(header.begin(), header.end());
    out.reserve(out.size() + values.size() * 4);
    for (std::uint32_t y = height; y-- > 0;)
        for (std::uint32_t x = 0; x < width; ++x) put_le(out, float_bits(values[std::size_t{y} * width + x]), 4);
    return out;
}

std::vector<std::uint8_t> encode_exr(std::span<const float> values, std::uint32_t width, std::uint32_t height) {
    // Scanline, one FLOAT channel "Y", ZIP compression (16 lines per block).
    std::vector<std::uint8_t> out = {0x76, 0x2f, 0x31, 0x01, 2, 0, 0, 0};
    const auto attr = [&](const char* name, const char* type, const std::vector<std::uint8_t>& value) {
        out.insert(out.end(), name, name + std::strlen(name) + 1);
        out.insert(out.end(), type, type + std::strlen(type) + 1);
        put_le(out, value.size(), 4);
        out.insert(out.end(), value.begin(), value.end());
    };
    std::vector<std::uint8_t> v;
    v = {'Y', 0};
    put_le(v, 2, 4);              // FLOAT
    v.insert(v.end(), {0, 0, 0, 0}); // pLinear, reserved
    put_le(v, 1, 4);
    put_le(v, 1, 4);
    v.push_back(0);
    attr("channels", "chlist", v);
    attr("compression", "compression", {kZip});
    v.clear();
    put_le(v, 0, 4);
    put_le(v, 0, 4);
    put_le(v, width - 1, 4);
    put_le(v, height - 1, 4);
    attr("dataWindow", "box2i", v);
    attr("displayWindow", "box2i", v);
    attr("lineOrder", "lineOrder", {0});
    v.clear();
    put_le(v, float_bits(1.0f), 4);
    attr("pixelAspectRatio", "float", v);
    v.clear();
    put_le(v, 0, 4);
    put_le(v, 0, 4);
    attr("screenWindowCenter", "v2f", v);
    v.clear();
    put_le(v, float_bits(1.0f), 4);
    attr("screenWindowWidth", "float", v);
    out.push_back(0);
    const std::uint32_t lpb = 16, blocks = (height + lpb - 1) / lpb;
    const std::size_t table = out.size();
    out.resize(out.size() + std::size_t{blocks} * 8);
    for (std::uint32_t b = 0; b < blocks; ++b) {
        const std::uint32_t y0 = b * lpb, rows = std::min(lpb, height - y0);
        std::vector<std::uint8_t> raw;
        raw.reserve(std::size_t{rows} * width * 4);
        for (std::uint32_t y = y0; y < y0 + rows; ++y)
            for (std::uint32_t x = 0; x < width; ++x) put_le(raw, float_bits(values[std::size_t{y} * width + x]), 4);
        const std::size_t raw_size = raw.size();
        std::vector<std::uint8_t> packed = raw;
        exr_predict(packed);
        std::vector<std::uint8_t> z = deflate_zlib(packed);
        if (z.empty()) return {};
        const std::vector<std::uint8_t>& chunk = z.size() < raw_size ? z : raw;
        set_le(out, table + std::size_t{b} * 8, out.size(), 8);
        put_le(out, y0, 4);
        put_le(out, chunk.size(), 4);
        out.insert(out.end(), chunk.begin(), chunk.end());
    }
    return out;
}

std::vector<std::uint8_t> encode_tiff(std::span<const float> values, std::uint32_t width, std::uint32_t height) {
    // Little-endian, 32-bit float, one sample, Deflate with the floating-point predictor, strips
    // of 64 rows (what GDAL and Photoshop read).
    const std::uint32_t rps = 64, strips = (height + rps - 1) / rps;
    std::vector<std::vector<std::uint8_t>> data(strips);
    for (std::uint32_t s = 0; s < strips; ++s) {
        const std::uint32_t y0 = s * rps, rows = std::min(rps, height - y0);
        std::vector<std::uint8_t> raw(std::size_t{rows} * width * 4);
        for (std::uint32_t y = 0; y < rows; ++y) {
            std::uint8_t* row = raw.data() + std::size_t{y} * width * 4;
            for (std::uint32_t x = 0; x < width; ++x) {
                const std::uint32_t u = float_bits(values[std::size_t{y0 + y} * width + x]);
                for (unsigned k = 0; k < 4; ++k) row[std::size_t{k} * width + x] = static_cast<std::uint8_t>(u >> (8 * (3 - k)));
            }
            for (std::size_t i = std::size_t{width} * 4; i-- > 1;) row[i] = static_cast<std::uint8_t>(row[i] - row[i - 1]);
        }
        data[s] = deflate_zlib(raw);
        if (data[s].empty()) return {};
    }
    std::vector<std::uint8_t> out = {'I', 'I', 42, 0, 0, 0, 0, 0};
    std::vector<std::uint32_t> offs(strips), lens(strips);
    for (std::uint32_t s = 0; s < strips; ++s) {
        offs[s] = static_cast<std::uint32_t>(out.size());
        lens[s] = static_cast<std::uint32_t>(data[s].size());
        out.insert(out.end(), data[s].begin(), data[s].end());
        if (out.size() % 2) out.push_back(0);
    }
    const auto array = [&](const std::vector<std::uint32_t>& a) {
        const auto at = static_cast<std::uint32_t>(out.size());
        for (const std::uint32_t x : a) put_le(out, x, 4);
        return at;
    };
    const std::uint32_t off_at = strips > 1 ? array(offs) : offs[0];
    const std::uint32_t len_at = strips > 1 ? array(lens) : lens[0];
    const auto ifd = static_cast<std::uint32_t>(out.size());
    set_le(out, 4, ifd, 4);
    struct Tag { std::uint16_t tag, type; std::uint32_t count, value; };
    const Tag tags[] = {{256, 4, 1, width},     {257, 4, 1, height},        {258, 3, 1, 32},         {259, 3, 1, 8},
                        {262, 3, 1, 1},         {273, 4, strips, off_at},   {277, 3, 1, 1},          {278, 4, 1, rps},
                        {279, 4, strips, len_at}, {284, 3, 1, 1},           {317, 3, 1, 3},          {339, 3, 1, 3}};
    put_le(out, std::size(tags), 2);
    for (const Tag& t : tags) {
        put_le(out, t.tag, 2);
        put_le(out, t.type, 2);
        put_le(out, t.count, 4);
        put_le(out, t.value, 4); // SHORT values sit in the low bytes, little endian
    }
    put_le(out, 0, 4);
    return out;
}

} // namespace gamut::terrain::detail
