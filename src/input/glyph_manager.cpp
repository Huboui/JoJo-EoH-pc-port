// SPDX-FileCopyrightText: Copyright 2026 JoJo EoH Standalone Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "input/glyph_manager.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <sstream>

#include <ft2build.h>
#include FT_FREETYPE_H
#include <nlohmann/json.hpp>
#include <stb_image.h>
#include <xxhash.h>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/libraries/network/steamworks_hle.h"
#include "core/memory.h"
#ifndef EOH_NO_STEAMWORKS_SDK
#include "steam/steam_api.h"
#endif

namespace Input {

namespace {

constexpr uint32_t kAtlasWidths[3] = {512, 512, 512};
constexpr uint32_t kAtlasHeights[3] = {256, 512, 128};
constexpr uint32_t kAtlasDataSizes[3] = {131072, 262144, 65536};

// ---------------------------------------------------------------------------
// Small safe big-endian / little-endian readers
// ---------------------------------------------------------------------------
inline uint16_t ReadBE16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}
inline uint32_t ReadBE32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}
inline uint64_t ReadBE64(const uint8_t* p) {
    return (static_cast<uint64_t>(ReadBE32(p)) << 32) | ReadBE32(p + 4);
}
inline uint16_t ReadLE16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}
inline uint32_t ReadLE32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
inline uint64_t ReadLE64(const uint8_t* p) {
    return static_cast<uint64_t>(ReadLE32(p)) | (static_cast<uint64_t>(ReadLE32(p + 4)) << 32);
}

std::string ToLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string ToUpperAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return s;
}

std::string Trim(std::string s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(start, end - start);
}

std::string UnquoteTomlString(std::string v) {
    v = Trim(std::move(v));
    if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') ||
                          (v.front() == '\'' && v.back() == '\''))) {
        v = v.substr(1, v.size() - 2);
    }
    return v;
}

// ---------------------------------------------------------------------------
// Minimal CRIWARE @UTF + CRILAYLA parser (read-only, bounds-checked)
// ---------------------------------------------------------------------------
std::vector<uint8_t> DecryptUtfIfNeeded(const uint8_t* data, size_t size) {
    std::vector<uint8_t> out(data, data + size);
    if (size >= 4 && std::memcmp(data, "@UTF", 4) == 0) {
        return out;
    }
    uint32_t m = 0x0000655Fu;
    constexpr uint32_t t = 0x00004115u;
    for (size_t i = 0; i < size; ++i) {
        out[i] ^= static_cast<uint8_t>(m & 0xFFu);
        m *= t;
    }
    return out;
}

struct UtfColumn {
    std::string name;
    uint8_t storage = 0;
    uint8_t type = 0;
    uint64_t const_u64 = 0;
    std::string const_str;
};

struct UtfRow {
    std::unordered_map<std::string, uint64_t> nums;
    std::unordered_map<std::string, std::string> strs;
};

size_t UtfTypeSize(uint8_t t) {
    switch (t) {
    case 0:
    case 1:
        return 1;
    case 2:
    case 3:
        return 2;
    case 4:
    case 5:
    case 8:
    case 10:
        return 4;
    case 6:
    case 7:
    case 9:
    case 11:
        return 8;
    default:
        return 0;
    }
}

std::vector<UtfRow> ParseUtfTable(const uint8_t* raw, size_t size) {
    std::vector<UtfRow> rows;
    if (size < 32) {
        return rows;
    }
    const auto buf = DecryptUtfIfNeeded(raw, size);
    if (buf.size() < 32 || std::memcmp(buf.data(), "@UTF", 4) != 0) {
        return rows;
    }
    constexpr size_t base = 8;
    const uint32_t rows_off = ReadBE32(buf.data() + 8);
    const uint32_t strs_off = ReadBE32(buf.data() + 12);
    const uint16_t num_cols = ReadBE16(buf.data() + 24);
    const uint16_t row_len = ReadBE16(buf.data() + 26);
    const uint32_t num_rows = ReadBE32(buf.data() + 28);
    const size_t str_base = base + strs_off;
    const size_t rows_start = base + rows_off;
    if (str_base >= buf.size() || rows_start > buf.size()) {
        return rows;
    }

    auto read_str = [&](uint32_t off) -> std::string {
        const size_t start = str_base + off;
        if (start >= buf.size()) {
            return {};
        }
        size_t end = start;
        while (end < buf.size() && buf[end] != 0) {
            ++end;
        }
        return std::string(reinterpret_cast<const char*>(buf.data() + start), end - start);
    };

    size_t pos = 32;
    std::vector<UtfColumn> cols;
    cols.reserve(num_cols);
    for (uint16_t c = 0; c < num_cols; ++c) {
        if (pos + 5 > buf.size()) {
            return {};
        }
        UtfColumn col{};
        const uint8_t flags = buf[pos++];
        col.storage = (flags >> 4) & 0xFu;
        col.type = flags & 0xFu;
        col.name = read_str(ReadBE32(buf.data() + pos));
        pos += 4;
        if (col.storage == 3) {
            const size_t sz = UtfTypeSize(col.type);
            if (pos + sz > buf.size()) {
                return {};
            }
            if (col.type == 10) {
                col.const_str = read_str(ReadBE32(buf.data() + pos));
            } else if (sz == 1) {
                col.const_u64 = buf[pos];
            } else if (sz == 2) {
                col.const_u64 = ReadBE16(buf.data() + pos);
            } else if (sz == 4) {
                col.const_u64 = ReadBE32(buf.data() + pos);
            } else if (sz == 8) {
                col.const_u64 = ReadBE64(buf.data() + pos);
            }
            pos += sz;
        }
        cols.push_back(std::move(col));
    }

    if (num_rows > 100000) {
        return {};
    }
    rows.reserve(num_rows);
    for (uint32_t r = 0; r < num_rows; ++r) {
        size_t rp = rows_start + static_cast<size_t>(r) * row_len;
        if (rp + row_len > buf.size()) {
            break;
        }
        UtfRow row{};
        for (const auto& col : cols) {
            if (col.storage == 5) {
                const size_t sz = UtfTypeSize(col.type);
                if (rp + sz > buf.size()) {
                    return rows;
                }
                if (col.type == 10) {
                    row.strs[col.name] = read_str(ReadBE32(buf.data() + rp));
                } else if (sz == 1) {
                    row.nums[col.name] = buf[rp];
                } else if (sz == 2) {
                    row.nums[col.name] = ReadBE16(buf.data() + rp);
                } else if (sz == 4) {
                    row.nums[col.name] = ReadBE32(buf.data() + rp);
                } else if (sz == 8) {
                    row.nums[col.name] = ReadBE64(buf.data() + rp);
                }
                rp += sz;
            } else if (col.storage == 3) {
                if (col.type == 10) {
                    row.strs[col.name] = col.const_str;
                } else {
                    row.nums[col.name] = col.const_u64;
                }
            }
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

std::vector<uint8_t> DecompressCrilayla(const std::vector<uint8_t>& data) {
    if (data.size() < 16 || std::memcmp(data.data(), "CRILAYLA", 8) != 0) {
        return data;
    }
    const uint32_t uncomp_size = ReadLE32(data.data() + 8);
    const uint32_t header_off = ReadLE32(data.data() + 12);
    const size_t src_end = 16ull + header_off;
    if (uncomp_size > 16u * 1024u * 1024u || src_end + 0x100 > data.size()) {
        return {};
    }

    const size_t dst_end = 0x100ull + uncomp_size;
    std::vector<uint8_t> out(dst_end, 0);
    std::memcpy(out.data(), data.data() + src_end, 0x100);

    uint32_t bit_pool = 0;
    int bits_left = 0;
    int64_t src_pos = static_cast<int64_t>(src_end) - 1;
    auto get_bits = [&](int n) -> uint32_t {
        while (bits_left < n) {
            bit_pool <<= 8;
            if (src_pos >= 16) {
                bit_pool |= data[static_cast<size_t>(src_pos--)];
            }
            bits_left += 8;
        }
        bits_left -= n;
        const uint32_t val = (bit_pool >> bits_left) & ((1u << n) - 1u);
        bit_pool &= (1u << bits_left) - 1u;
        return val;
    };

    size_t bytes_out = 0;
    while (bytes_out < uncomp_size) {
        if (get_bits(1) == 1) {
            int64_t backref =
                static_cast<int64_t>(dst_end - bytes_out) + static_cast<int64_t>(get_bits(13)) + 3;
            size_t len = 3;
            static constexpr int kLevels[4] = {2, 3, 5, 8};
            bool cont = true;
            for (int bits : kLevels) {
                const uint32_t v = get_bits(bits);
                len += v;
                if (v != ((1u << bits) - 1u)) {
                    cont = false;
                    break;
                }
            }
            if (cont) {
                while (true) {
                    const uint32_t v = get_bits(8);
                    len += v;
                    if (v != 255) {
                        break;
                    }
                }
            }
            for (size_t i = 0; i < len && bytes_out < uncomp_size; ++i) {
                if (backref - 1 < 0 || static_cast<size_t>(backref - 1) >= out.size()) {
                    return {};
                }
                out[dst_end - bytes_out - 1] = out[static_cast<size_t>(backref - 1)];
                --backref;
                ++bytes_out;
            }
        } else {
            out[dst_end - bytes_out - 1] = static_cast<uint8_t>(get_bits(8));
            ++bytes_out;
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// Fast 2D RGBA SDF drawing helpers for fallback & custom keycap icons
// ---------------------------------------------------------------------------
inline void BlendPixel(GlyphImage& img, int x, int y, uint8_t r, uint8_t g, uint8_t b, float a) {
    if (x < 0 || y < 0 || x >= img.width || y >= img.height || a <= 0.0f) {
        return;
    }
    a = std::clamp(a, 0.0f, 1.0f);
    uint8_t* p = img.rgba.data() + (static_cast<size_t>(y) * img.width + x) * 4;
    const float da = p[3] / 255.0f;
    const float oa = a + da * (1.0f - a);
    if (oa <= 1e-5f) {
        return;
    }
    p[0] = static_cast<uint8_t>(std::clamp((r * a + p[0] * da * (1.0f - a)) / oa, 0.0f, 255.0f));
    p[1] = static_cast<uint8_t>(std::clamp((g * a + p[1] * da * (1.0f - a)) / oa, 0.0f, 255.0f));
    p[2] = static_cast<uint8_t>(std::clamp((b * a + p[2] * da * (1.0f - a)) / oa, 0.0f, 255.0f));
    p[3] = static_cast<uint8_t>(std::clamp(oa * 255.0f, 0.0f, 255.0f));
}

float SdfRoundedBox(float px, float py, float cx, float cy, float hx, float hy, float r) {
    const float dx = std::fabs(px - cx) - hx + r;
    const float dy = std::fabs(py - cy) - hy + r;
    const float ox = std::max(dx, 0.0f);
    const float oy = std::max(dy, 0.0f);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(dx, dy), 0.0f) - r;
}

void DrawRoundedRect(GlyphImage& img, float x0, float y0, float x1, float y1, float radius,
                     uint8_t fill_r, uint8_t fill_g, uint8_t fill_b, float fill_a,
                     uint8_t border_r, uint8_t border_g, uint8_t border_b, float border_w) {
    const float cx = (x0 + x1) * 0.5f;
    const float cy = (y0 + y1) * 0.5f;
    const float hx = (x1 - x0) * 0.5f;
    const float hy = (y1 - y0) * 0.5f;
    const int minx = std::max(0, static_cast<int>(std::floor(x0 - 2.0f)));
    const int maxx = std::min(img.width - 1, static_cast<int>(std::ceil(x1 + 2.0f)));
    const int miny = std::max(0, static_cast<int>(std::floor(y0 - 2.0f)));
    const int maxy = std::min(img.height - 1, static_cast<int>(std::ceil(y1 + 2.0f)));
    for (int y = miny; y <= maxy; ++y) {
        for (int x = minx; x <= maxx; ++x) {
            const float d = SdfRoundedBox(x + 0.5f, y + 0.5f, cx, cy, hx, hy, radius);
            const float outer_a = std::clamp(0.5f - d, 0.0f, 1.0f);
            if (outer_a <= 0.0f) {
                continue;
            }
            if (border_w > 0.0f) {
                const float inner_a = std::clamp(0.5f - (d + border_w), 0.0f, 1.0f);
                const float edge_a = std::max(0.0f, outer_a - inner_a);
                BlendPixel(img, x, y, border_r, border_g, border_b, edge_a);
                BlendPixel(img, x, y, fill_r, fill_g, fill_b, inner_a * fill_a);
            } else {
                BlendPixel(img, x, y, fill_r, fill_g, fill_b, outer_a * fill_a);
            }
        }
    }
}

void DrawCircle(GlyphImage& img, float cx, float cy, float r,
                uint8_t fr, uint8_t fg, uint8_t fb, float fa,
                uint8_t br, uint8_t bg, uint8_t bb, float bw) {
    const int minx = std::max(0, static_cast<int>(std::floor(cx - r - 2.0f)));
    const int maxx = std::min(img.width - 1, static_cast<int>(std::ceil(cx + r + 2.0f)));
    const int miny = std::max(0, static_cast<int>(std::floor(cy - r - 2.0f)));
    const int maxy = std::min(img.height - 1, static_cast<int>(std::ceil(cy + r + 2.0f)));
    for (int y = miny; y <= maxy; ++y) {
        for (int x = minx; x <= maxx; ++x) {
            const float dx = (x + 0.5f) - cx;
            const float dy = (y + 0.5f) - cy;
            const float d = std::sqrt(dx * dx + dy * dy) - r;
            const float outer_a = std::clamp(0.5f - d, 0.0f, 1.0f);
            if (outer_a <= 0.0f) {
                continue;
            }
            if (bw > 0.0f) {
                const float inner_a = std::clamp(0.5f - (d + bw), 0.0f, 1.0f);
                BlendPixel(img, x, y, br, bg, bb, std::max(0.0f, outer_a - inner_a));
                BlendPixel(img, x, y, fr, fg, fb, inner_a * fa);
            } else {
                BlendPixel(img, x, y, fr, fg, fb, outer_a * fa);
            }
        }
    }
}

void DrawTriangleArrow(GlyphImage& img, float cx, float cy, float sz, int dir,
                       uint8_t r, uint8_t g, uint8_t b, float a = 1.0f) {
    // dir: 0=up, 1=right, 2=down, 3=left
    auto p_in = [&](float px, float py) -> bool {
        float lx = px - cx;
        float ly = py - cy;
        if (dir == 1) { float t = lx; lx = -ly; ly = t; }
        else if (dir == 2) { ly = -ly; }
        else if (dir == 3) { float t = lx; lx = ly; ly = -t; }
        // Upright triangle: tip (0, -sz), base (-sz, +sz*0.75) to (+sz, +sz*0.75)
        const float ty = (ly + sz) / (1.75f * sz);
        if (ty < 0.0f || ty > 1.0f) return false;
        return std::fabs(lx) <= ty * sz;
    };
    const int minx = std::max(0, static_cast<int>(cx - sz - 2));
    const int maxx = std::min(img.width - 1, static_cast<int>(cx + sz + 2));
    const int miny = std::max(0, static_cast<int>(cy - sz - 2));
    const int maxy = std::min(img.height - 1, static_cast<int>(cy + sz + 2));
    for (int y = miny; y <= maxy; ++y) {
        for (int x = minx; x <= maxx; ++x) {
            int hits = 0;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    if (p_in(x + 0.25f + sx * 0.5f, y + 0.25f + sy * 0.5f)) {
                        ++hits;
                    }
                }
            }
            if (hits > 0) {
                BlendPixel(img, x, y, r, g, b, a * (hits * 0.25f));
            }
        }
    }
}

// Minimal built-in 5x7 uppercase bitmap font fallback (used if FreeType fails to load a font)
void DrawBitmapFallbackText(GlyphImage& img, const std::string& text,
                            float cx, float cy, int pixel_h,
                            uint8_t r, uint8_t g, uint8_t b) {
    auto glyph_rows = [](char c) -> std::array<uint8_t, 7> {
        switch (std::toupper(static_cast<unsigned char>(c))) {
        case 'A': return {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11};
        case 'B': return {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E};
        case 'C': return {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E};
        case 'D': return {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E};
        case 'E': return {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F};
        case 'F': return {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10};
        case 'G': return {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F};
        case 'H': return {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11};
        case 'I': return {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E};
        case 'J': return {0x07, 0x02, 0x02, 0x02, 0x12, 0x12, 0x0C};
        case 'K': return {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11};
        case 'L': return {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F};
        case 'M': return {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11};
        case 'N': return {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11};
        case 'O': return {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E};
        case 'P': return {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10};
        case 'Q': return {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D};
        case 'R': return {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11};
        case 'S': return {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E};
        case 'T': return {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04};
        case 'U': return {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E};
        case 'V': return {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04};
        case 'W': return {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11};
        case 'X': return {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11};
        case 'Y': return {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04};
        case 'Z': return {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F};
        case '0': return {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E};
        case '1': return {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E};
        case '2': return {0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F};
        case '3': return {0x1E, 0x01, 0x01, 0x0E, 0x01, 0x01, 0x1E};
        case '4': return {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02};
        case '5': return {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E};
        case '6': return {0x0E, 0x10, 0x1E, 0x11, 0x11, 0x11, 0x0E};
        case '7': return {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08};
        case '8': return {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E};
        case '9': return {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C};
        case '+': return {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00};
        case '-': return {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00};
        case '*': return {0x00, 0x15, 0x0E, 0x1F, 0x0E, 0x15, 0x00};
        case '/': return {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10};
        case '.': return {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C};
        case ',': return {0x00, 0x00, 0x00, 0x00, 0x04, 0x04, 0x08};
        case ';': return {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x08};
        case '=': return {0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00};
        default:  return {0x0E, 0x11, 0x01, 0x06, 0x04, 0x00, 0x04};
        }
    };
    const int scale = std::max(2, pixel_h / 7);
    const int adv = 6 * scale;
    const int total_w = static_cast<int>(text.size()) * adv - scale;
    const int total_h = 7 * scale;
    const int x0 = static_cast<int>(std::round(cx - total_w * 0.5f));
    const int y0 = static_cast<int>(std::round(cy - total_h * 0.5f));
    for (size_t i = 0; i < text.size(); ++i) {
        const auto rows = glyph_rows(text[i]);
        const int gx = x0 + static_cast<int>(i) * adv;
        for (int ry = 0; ry < 7; ++ry) {
            for (int rx = 0; rx < 5; ++rx) {
                if (rows[ry] & (1u << (4 - rx))) {
                    for (int sy = 0; sy < scale; ++sy) {
                        for (int sx = 0; sx < scale; ++sx) {
                            BlendPixel(img, gx + rx * scale + sx + 1, y0 + ry * scale + sy + 1,
                                       0, 0, 0, 0.7f);
                            BlendPixel(img, gx + rx * scale + sx, y0 + ry * scale + sy,
                                       r, g, b, 1.0f);
                        }
                    }
                }
            }
        }
    }
}

void DrawTextCentered(FT_Face face, GlyphImage& img, const std::string& text,
                      float cx, float cy, int pixel_h,
                      uint8_t r, uint8_t g, uint8_t b) {
    if (text.empty()) {
        return;
    }
    if (!face) {
        DrawBitmapFallbackText(img, text, cx, cy, pixel_h, r, g, b);
        return;
    }
    FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(std::max(10, pixel_h)));
    int total_w = 0;
    int max_asc = 0;
    int max_desc = 0;
    for (unsigned char ch : text) {
        if (FT_Load_Char(face, ch, FT_LOAD_RENDER) == 0) {
            total_w += (face->glyph->advance.x >> 6);
            max_asc = std::max(max_asc, face->glyph->bitmap_top);
            max_desc = std::max(max_desc, static_cast<int>(face->glyph->bitmap.rows) - face->glyph->bitmap_top);
        }
    }
    int pen_x = static_cast<int>(std::round(cx - total_w * 0.5f));
    int baseline = static_cast<int>(std::round(cy + (max_asc - max_desc) * 0.5f));
    for (unsigned char ch : text) {
        if (FT_Load_Char(face, ch, FT_LOAD_RENDER) != 0) {
            continue;
        }
        const auto& bmp = face->glyph->bitmap;
        const int gx = pen_x + face->glyph->bitmap_left;
        const int gy = baseline - face->glyph->bitmap_top;
        for (unsigned int by = 0; by < bmp.rows; ++by) {
            for (unsigned int bx = 0; bx < bmp.width; ++bx) {
                const uint8_t cov = bmp.buffer[by * static_cast<size_t>(std::abs(bmp.pitch)) + bx];
                if (cov > 0) {
                    // Subtle dark shadow for contrast
                    BlendPixel(img, gx + static_cast<int>(bx) + 1, gy + static_cast<int>(by) + 1,
                               0, 0, 0, (cov / 255.0f) * 0.7f);
                    BlendPixel(img, gx + static_cast<int>(bx), gy + static_cast<int>(by),
                               r, g, b, cov / 255.0f);
                }
            }
        }
        pen_x += (face->glyph->advance.x >> 6);
    }
}

void DrawRingSymbol(GlyphImage& img, float cx, float cy, float r, float thick,
                    uint8_t cr, uint8_t cg, uint8_t cb) {
    const int minx = std::max(0, static_cast<int>(cx - r - thick - 2));
    const int maxx = std::min(img.width - 1, static_cast<int>(cx + r + thick + 2));
    const int miny = std::max(0, static_cast<int>(cy - r - thick - 2));
    const int maxy = std::min(img.height - 1, static_cast<int>(cy + r + thick + 2));
    for (int y = miny; y <= maxy; ++y) {
        for (int x = minx; x <= maxx; ++x) {
            const float d = std::fabs(std::hypot((x + 0.5f) - cx, (y + 0.5f) - cy) - r) - thick * 0.5f;
            BlendPixel(img, x, y, cr, cg, cb, std::clamp(0.5f - d, 0.0f, 1.0f));
        }
    }
}

void DrawCrossSymbol(GlyphImage& img, float cx, float cy, float arm, float thick,
                     uint8_t cr, uint8_t cg, uint8_t cb) {
    const int minx = std::max(0, static_cast<int>(cx - arm - thick - 2));
    const int maxx = std::min(img.width - 1, static_cast<int>(cx + arm + thick + 2));
    const int miny = std::max(0, static_cast<int>(cy - arm - thick - 2));
    const int maxy = std::min(img.height - 1, static_cast<int>(cy + arm + thick + 2));
    for (int y = miny; y <= maxy; ++y) {
        for (int x = minx; x <= maxx; ++x) {
            const float px = (x + 0.5f) - cx;
            const float py = (y + 0.5f) - cy;
            const float d1 = std::fabs(px - py) * 0.70710678f - thick * 0.5f;
            const float d2 = std::fabs(px + py) * 0.70710678f - thick * 0.5f;
            const float box = std::max(std::fabs(px), std::fabs(py)) - arm;
            const float d = std::max(std::min(d1, d2), box);
            BlendPixel(img, x, y, cr, cg, cb, std::clamp(0.5f - d, 0.0f, 1.0f));
        }
    }
}

void DrawSquareSymbol(GlyphImage& img, float cx, float cy, float half, float thick,
                      uint8_t cr, uint8_t cg, uint8_t cb) {
    const int minx = std::max(0, static_cast<int>(cx - half - thick - 2));
    const int maxx = std::min(img.width - 1, static_cast<int>(cx + half + thick + 2));
    const int miny = std::max(0, static_cast<int>(cy - half - thick - 2));
    const int maxy = std::min(img.height - 1, static_cast<int>(cy + half + thick + 2));
    for (int y = miny; y <= maxy; ++y) {
        for (int x = minx; x <= maxx; ++x) {
            const float dx = std::fabs((x + 0.5f) - cx);
            const float dy = std::fabs((y + 0.5f) - cy);
            const float outer = std::max(dx, dy) - half;
            const float inner = (half - thick) - std::max(dx, dy);
            BlendPixel(img, x, y, cr, cg, cb, std::clamp(0.5f - std::max(outer, inner), 0.0f, 1.0f));
        }
    }
}

void DrawHollowTriangleSymbol(GlyphImage& img, float cx, float cy, float r, float thick,
                              uint8_t cr, uint8_t cg, uint8_t cb) {
    auto seg_dist = [](float px, float py, float ax, float ay, float bx, float by) {
        const float abx = bx - ax, aby = by - ay;
        const float t = std::clamp(((px - ax) * abx + (py - ay) * aby) / (abx * abx + aby * aby), 0.0f, 1.0f);
        return std::hypot(px - (ax + abx * t), py - (ay + aby * t));
    };
    const float ax = cx, ay = cy - r;
    const float bx = cx - r * 0.92f, by = cy + r * 0.72f;
    const float dx = cx + r * 0.92f, dy = cy + r * 0.72f;
    const int minx = std::max(0, static_cast<int>(bx - thick - 2));
    const int maxx = std::min(img.width - 1, static_cast<int>(dx + thick + 2));
    const int miny = std::max(0, static_cast<int>(ay - thick - 2));
    const int maxy = std::min(img.height - 1, static_cast<int>(by + thick + 2));
    for (int y = miny; y <= maxy; ++y) {
        for (int x = minx; x <= maxx; ++x) {
            const float px = x + 0.5f, py = y + 0.5f;
            const float d = std::min({seg_dist(px, py, ax, ay, bx, by),
                                      seg_dist(px, py, bx, by, dx, dy),
                                      seg_dist(px, py, dx, dy, ax, ay)}) - thick * 0.5f;
            BlendPixel(img, x, y, cr, cg, cb, std::clamp(0.5f - d, 0.0f, 1.0f));
        }
    }
}

// ---------------------------------------------------------------------------
// Sprite rectangles measured directly from CUSA04909 cmn_button00.xfbin
// ---------------------------------------------------------------------------
struct Rect {
    int x, y, w, h;
};

constexpr Rect kAtlas0Rects[14] = {
    {1, 3, 89, 88},     // 0 Circle
    {93, 3, 89, 88},    // 1 Cross
    {184, 3, 89, 88},   // 2 Triangle
    {276, 3, 89, 88},   // 3 Square
    {415, 3, 96, 93},   // 4 DPad Up/Down
    {2, 106, 98, 66},   // 5 L1
    {102, 106, 98, 66}, // 6 R1
    {207, 106, 86, 68}, // 7 L2
    {307, 106, 86, 68}, // 8 R2
    {415, 102, 96, 93}, // 9 DPad Left/Right
    {0, 178, 98, 76},   // 10 Options
    {102, 178, 94, 76}, // 11 Share
    {205, 209, 43, 44}, // 12 Plus (keep untouched!)
    {294, 189, 105, 64},// 13 Touchpad
};

constexpr Rect kAtlas1R3Rect{152, 388, 46, 32};

} // namespace

// ---------------------------------------------------------------------------
// GlyphManager implementation
// ---------------------------------------------------------------------------
GlyphManager& GlyphManager::Instance() {
    static GlyphManager inst;
    return inst;
}

GlyphManager::GlyphManager() {
    m_config.keybindings = DefaultKeybindings();
}

GlyphManager::~GlyphManager() {
    ShutdownSteamInput();
    std::scoped_lock lk(m_mutex);
    if (m_ft_face) {
        FT_Done_Face(static_cast<FT_Face>(m_ft_face));
        m_ft_face = nullptr;
    }
    if (m_ft_library) {
        FT_Done_FreeType(static_cast<FT_Library>(m_ft_library));
        m_ft_library = nullptr;
    }
}

std::map<std::string, std::string> GlyphManager::DefaultKeybindings() {
    return {
        {"cross", "n"},
        {"circle", "b"},
        {"square", "v"},
        {"triangle", "c"},
        {"l1", "q"},
        {"r1", "u"},
        {"l2", "e"},
        {"r2", "o"},
        {"l3", "x"},
        {"r3", "m"},
        {"options", "enter"},
        {"touchpad", "space"},
        {"pad_up", "up"},
        {"pad_down", "down"},
        {"pad_left", "left"},
        {"pad_right", "right"},
        {"axis_left_x_minus", "a"},
        {"axis_left_x_plus", "d"},
        {"axis_left_y_minus", "w"},
        {"axis_left_y_plus", "s"},
        {"axis_right_x_minus", "j"},
        {"axis_right_x_plus", "l"},
        {"axis_right_y_minus", "i"},
        {"axis_right_y_plus", "k"},
    };
}

std::string GlyphManager::NormalizeBindingKeyName(const std::string& raw) {
    std::string k = ToLowerAscii(Trim(raw));
    if (k == "return") return "enter";
    if (k == "lmb" || k == "mouse_left" || k == "mouseleft") return "leftbutton";
    if (k == "rmb" || k == "mouse_right" || k == "mouseright") return "rightbutton";
    if (k == "mmb" || k == "mouse_middle" || k == "mousemiddle") return "middlebutton";
    if (k == "mouse4" || k == "m4" || k == "x1") return "sidebuttonback";
    if (k == "mouse5" || k == "m5" || k == "x2") return "sidebuttonforward";
    if (k == "mwheelup" || k == "wheel_up" || k == "scrollup") return "mousewheelup";
    if (k == "mwheeldown" || k == "wheel_down" || k == "scrolldown") return "mousewheeldown";
    if (k == "kpmultiply" || k == "kp_multiply" || k == "numpad_multiply") return "kpasterisk";
    if (k == "kpdivide" || k == "kp_divide" || k == "numpad_divide") return "kpslash";
    if (k == "kpadd" || k == "kp_add" || k == "numpad_add") return "kpplus";
    if (k == "kpsubtract" || k == "kp_subtract" || k == "numpad_subtract") return "kpminus";
    if (k == "kpdecimal" || k == "kp_decimal" || k == "kpdot" || k == "numpad_decimal") return "kpperiod";
    if (k == "kp_enter" || k == "numpad_enter") return "kpenter";
    if (k.size() == 7 && k.rfind("numpad", 0) == 0 && std::isdigit(static_cast<unsigned char>(k[6]))) {
        return std::string("kp") + k[6];
    }
    if (k.size() == 4 && k.rfind("kp_", 0) == 0 && std::isdigit(static_cast<unsigned char>(k[3]))) {
        return std::string("kp") + k[3];
    }
    if (k == "esc") return "escape";
    if (k == "ctrl") return "lctrl";
    if (k == "shift") return "lshift";
    if (k == "alt") return "lalt";
    return k;
}

std::string GlyphManager::FormatKeycapLabel(const std::string& normalized_key) {
    const std::string k = NormalizeBindingKeyName(normalized_key);
    if (k == "leftbutton") return "LMB";
    if (k == "rightbutton") return "RMB";
    if (k == "middlebutton") return "MMB";
    if (k == "sidebuttonback") return "M4";
    if (k == "sidebuttonforward") return "M5";
    if (k == "mousewheelup") return "MWU";
    if (k == "mousewheeldown") return "MWD";
    if (k == "mousewheelleft") return "MWL";
    if (k == "mousewheelright") return "MWR";
    if (k.size() == 3 && k.rfind("kp", 0) == 0 && std::isdigit(static_cast<unsigned char>(k[2]))) {
        return std::string("KP") + k[2];
    }
    if (k == "kpplus") return "KP+";
    if (k == "kpminus") return "KP-";
    if (k == "kpasterisk") return "KP*";
    if (k == "kpslash") return "KP/";
    if (k == "kpperiod") return "KP.";
    if (k == "kpcomma") return "KP,";
    if (k == "kpequals") return "KP=";
    if (k == "kpenter") return "KPE";
    if (k == "space") return "SPC";
    if (k == "enter") return "ENT";
    if (k == "escape") return "ESC";
    if (k == "backspace") return "BSP";
    if (k == "tab") return "TAB";
    if (k == "lshift") return "SHF";
    if (k == "rshift") return "RSH";
    if (k == "lctrl") return "CTL";
    if (k == "rctrl") return "RCT";
    if (k == "lalt") return "ALT";
    if (k == "ralt") return "RAL";
    if (k == "capslock") return "CAP";
    if (k == "up") return "UP";
    if (k == "down") return "DN";
    if (k == "left") return "LT";
    if (k == "right") return "RT";
    if (k.size() == 1) return ToUpperAscii(k);
    if (k.size() > 4) return ToUpperAscii(k.substr(0, 4));
    return ToUpperAscii(k);
}

bool GlyphManager::LoadLauncherConfig(const std::filesystem::path& exe_dir, bool sync_input_ini) {
    std::scoped_lock lk(m_mutex);
    m_exe_dir = exe_dir;

    // Pick the newest config across launcher_config.toml and launcher_config.json
    // (covers both EoH_Launcher.exe TOML and legacy JoJoLauncher JSON seamlessly).
    std::filesystem::path toml_path = exe_dir / "launcher_config.toml";
    if (!std::filesystem::exists(toml_path)) {
        toml_path = std::filesystem::current_path() / "launcher_config.toml";
    }
    std::filesystem::path json_path = exe_dir / "launcher_config.json";
    if (!std::filesystem::exists(json_path)) {
        json_path = std::filesystem::current_path() / "launcher_config.json";
    }
    if (!std::filesystem::exists(json_path)) {
        const auto appdata_json =
            Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "launcher_config.json";
        if (std::filesystem::exists(appdata_json)) {
            json_path = appdata_json;
        }
    }

    const bool has_toml = std::filesystem::exists(toml_path);
    const bool has_json = std::filesystem::exists(json_path);
    bool prefer_toml = has_toml;
    if (has_toml && has_json) {
        std::error_code ec1, ec2;
        const auto t_toml = std::filesystem::last_write_time(toml_path, ec1);
        const auto t_json = std::filesystem::last_write_time(json_path, ec2);
        if (!ec1 && !ec2 && t_json > t_toml) {
            prefer_toml = false;
        }
    }

    bool loaded = false;
    if (prefer_toml) {
        std::ifstream f(toml_path);
        if (f.is_open()) {
            std::string section;
            std::string line;
            while (std::getline(f, line)) {
                // Strip trailing CR and full-line comments
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                const std::string trimmed = Trim(line);
                if (trimmed.empty() || trimmed[0] == '#') {
                    continue;
                }
                if (trimmed.front() == '[' && trimmed.back() == ']') {
                    section = ToLowerAscii(Trim(trimmed.substr(1, trimmed.size() - 2)));
                    continue;
                }
                const size_t eq = trimmed.find('=');
                if (eq == std::string::npos) {
                    continue;
                }
                const std::string key = ToLowerAscii(Trim(trimmed.substr(0, eq)));
                std::string val = Trim(trimmed.substr(eq + 1));
                // Strip inline comment outside quotes
                bool in_q = false;
                char qc = 0;
                for (size_t i = 0; i < val.size(); ++i) {
                    const char ch = val[i];
                    if ((ch == '"' || ch == '\'') && !in_q) {
                        in_q = true;
                        qc = ch;
                    } else if (in_q && ch == qc) {
                        in_q = false;
                    } else if (!in_q && ch == '#') {
                        val = Trim(val.substr(0, i));
                        break;
                    }
                }
                const std::string sval = UnquoteTomlString(val);
                const bool bval = (ToLowerAscii(sval) == "true" || sval == "1");

                if (section == "general") {
                    if (key == "play_mode") {
                        m_config.play_mode = (ToLowerAscii(sval).find("online") != std::string::npos)
                                                 ? PlayMode::Online
                                                 : PlayMode::Offline;
                    } else if (key == "close_launcher_on_launch") {
                        m_config.close_launcher_on_launch = bval;
                    } else if (key == "enable_discord_rpc") {
                        m_config.enable_discord_rpc = bval;
                    } else if (key == "game_language") {
                        m_config.game_language = sval;
                    }
                } else if (section == "display") {
                    if (key == "display_mode") m_config.display_mode = sval;
                    else if (key == "aspect_ratio") m_config.aspect_ratio = sval;
                    else if (key == "render_resolution") m_config.render_resolution = sval;
                    else if (key == "fsr_enabled") m_config.fsr_enabled = bval;
                    else if (key == "rcas_enabled") m_config.rcas_enabled = bval;
                    else if (key == "disk_pipeline_cache") m_config.disk_pipeline_cache = bval;
                    else if (key == "high_cpu_priority") m_config.high_cpu_priority = bval;
                    else if (key == "enable_60fps") m_config.enable_60fps = bval;
                    else if (key == "enable_custom_textures") m_config.enable_custom_textures = bval;
                } else if (section == "optiscaler") {
                    if (key == "backend") m_config.optiscaler_backend = sval;
                    else if (key == "quality") m_config.optiscaler_quality = sval;
                } else if (section == "controls") {
                    if (key == "active_input_device") m_config.active_input_device = sval;
                    else if (key == "prompt_style") m_config.prompt_style = sval;
                    else if (key == "enable_mouse_camera") m_config.enable_mouse_camera = bval;
                    else if (key == "mouse_sensitivity") {
                        try {
                            m_config.mouse_sensitivity = std::clamp(std::stof(sval), 0.1f, 5.0f);
                        } catch (...) {
                        }
                    }
                } else if (section == "controls.keybindings") {
                    m_config.keybindings[key] = NormalizeBindingKeyName(sval);
                }
            }
            loaded = true;
            LOG_INFO(Input, "[GlyphManager] Loaded config from {}", toml_path.string());
        }
    } else if (has_json) {
        // Fallback / newer legacy launcher_config.json
        if (std::filesystem::exists(json_path)) {
            try {
                std::ifstream f(json_path);
                nlohmann::json j;
                f >> j;
                if (j.contains("display")) {
                    const auto& d = j["display"];
                    m_config.display_mode = d.value("display_mode", m_config.display_mode);
                    m_config.aspect_ratio = d.value("aspect_ratio", m_config.aspect_ratio);
                    m_config.render_resolution = d.value("render_resolution", m_config.render_resolution);
                    m_config.fsr_enabled = d.value("fsr_enabled", m_config.fsr_enabled);
                    m_config.rcas_enabled = d.value("rcas_enabled", m_config.rcas_enabled);
                    m_config.disk_pipeline_cache = d.value("disk_pipeline_cache", m_config.disk_pipeline_cache);
                    m_config.high_cpu_priority = d.value("high_cpu_priority", m_config.high_cpu_priority);
                    m_config.enable_60fps = d.value("enable_60fps", m_config.enable_60fps);
                    m_config.enable_custom_textures = d.value("enable_custom_textures", m_config.enable_custom_textures);
                }
                if (j.contains("optiscaler")) {
                    const auto& o = j["optiscaler"];
                    m_config.optiscaler_backend = o.value("backend", m_config.optiscaler_backend);
                    m_config.optiscaler_quality = o.value("quality", m_config.optiscaler_quality);
                }
                if (j.contains("controls")) {
                    const auto& c = j["controls"];
                    m_config.active_input_device = c.value("active_input_device", m_config.active_input_device);
                    m_config.prompt_style = c.value("prompt_style", m_config.prompt_style);
                    m_config.enable_mouse_camera = c.value("enable_mouse_camera", m_config.enable_mouse_camera);
                    m_config.mouse_sensitivity = std::clamp(
                        c.value("mouse_sensitivity", m_config.mouse_sensitivity), 0.1f, 5.0f);
                    if (c.contains("keybindings") && c["keybindings"].is_object()) {
                        for (auto& [k, v] : c["keybindings"].items()) {
                            m_config.keybindings[k] = NormalizeBindingKeyName(v.get<std::string>());
                        }
                    }
                }
                if (j.contains("general")) {
                    const auto& g = j["general"];
                    m_config.close_launcher_on_launch = g.value("close_launcher_on_launch", true);
                    m_config.enable_discord_rpc = g.value("enable_discord_rpc", true);
                    m_config.game_language = g.value("game_language", m_config.game_language);
                }
                loaded = true;
                LOG_INFO(Input, "[GlyphManager] Loaded legacy config from {}", json_path.string());
            } catch (const std::exception& e) {
                LOG_WARNING(Input, "[GlyphManager] Failed parsing launcher_config.json: {}", e.what());
            }
        }
    }

    // Apply initial active device & prompt style lock
    const std::string dev_lower = ToLowerAscii(m_config.active_input_device);
    const std::string style_lower = ToLowerAscii(m_config.prompt_style);
    const bool want_kbm = (dev_lower.find("keyboard") != std::string::npos) ||
                          (style_lower.find("keyboard") != std::string::npos);
    if (want_kbm) {
        m_active_device.store(ActivePromptDevice::KeyboardMouse, std::memory_order_release);
    } else {
        m_active_device.store(ActivePromptDevice::Controller, std::memory_order_release);
    }

    m_prompt_style_locked = false;
    if (style_lower.find("keyboard") != std::string::npos ||
        (want_kbm && (style_lower.empty() || style_lower.find("auto") != std::string::npos))) {
        m_active_device.store(ActivePromptDevice::KeyboardMouse, std::memory_order_release);
        m_prompt_style_locked = true;
    } else if (style_lower.find("xbox") != std::string::npos) {
        m_controller_kind.store(ControllerGlyphKind::Xbox, std::memory_order_release);
        m_prompt_style_locked = true;
    } else if (style_lower.find("switch") != std::string::npos) {
        m_controller_kind.store(ControllerGlyphKind::Switch, std::memory_order_release);
        m_prompt_style_locked = true;
    } else if (style_lower.find("deck") != std::string::npos) {
        m_controller_kind.store(ControllerGlyphKind::SteamDeck, std::memory_order_release);
        m_prompt_style_locked = true;
    } else if (style_lower.find("ps5") != std::string::npos || style_lower.find("dualsense") != std::string::npos) {
        m_controller_kind.store(ControllerGlyphKind::PlayStation5, std::memory_order_release);
        m_prompt_style_locked = true;
    } else if (style_lower.find("playstation") != std::string::npos || style_lower.find("ps4") != std::string::npos) {
        m_controller_kind.store(ControllerGlyphKind::PlayStation4, std::memory_order_release);
        m_prompt_style_locked = true;
    }

    if (sync_input_ini) {
        SyncInputConfigFiles(m_config, exe_dir);
    }

    m_last_device_switch = std::chrono::steady_clock::now();
    // Kick off atlas signature read strictly from local game_data CPK (read-only, any EoH region)
    LoadOriginalAtlasSignatures(exe_dir / "game_data");
    RebuildGlyphsAndAtlasesIfNeeded(true);
    return loaded;
}

void GlyphManager::SyncInputConfigFiles(const LauncherConfigData& cfg,
                                        const std::filesystem::path& exe_dir) {
    const auto input_dir = Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "input_config";
    std::error_code ec;
    std::filesystem::create_directories(input_dir, ec);

    std::stringstream ss;
    ss << "# JoJo's Bizarre Adventure: Eyes of Heaven (Multi-Region) Input Configuration\n";
    ss << "# Synced automatically from launcher_config.toml\n\n";
    for (const auto& [btn, raw_key] : cfg.keybindings) {
        const std::string key = NormalizeBindingKeyName(raw_key);
        if (btn == "touchpad") {
            ss << "touchpad_center = " << key << "\n";
        } else {
            ss << btn << " = " << key << "\n";
        }
    }
    if (cfg.enable_mouse_camera) {
        const float sens = std::clamp(cfg.mouse_sensitivity, 0.1f, 5.0f);
        ss << "\n# Mouse Camera (Mouse -> Right Stick)\n";
        ss << "mouse_to_joystick = right\n";
        ss << "mouse_movement_params = 0.35, " << sens << ", 0.125\n";
    }
    ss << "\n# Standard Controller mappings\n";
    ss << "triangle = triangle\ncross = cross\nsquare = square\ncircle = circle\n";
    ss << "l1 = l1\nl2 = l2\nl3 = l3\nr1 = r1\nr2 = r2\nr3 = r3\n";
    ss << "options = options\ntouchpad_center = back\n";
    ss << "pad_up = pad_up\npad_down = pad_down\npad_left = pad_left\npad_right = pad_right\n";
    ss << "axis_left_x = axis_left_x\naxis_left_y = axis_left_y\n";
    ss << "axis_right_x = axis_right_x\naxis_right_y = axis_right_y\n";
    ss << "analog_deadzone = leftjoystick, 5, 127\n";
    ss << "analog_deadzone = rightjoystick, 5, 127\n";

    // Write to all known EoH region Title IDs + default.ini + any detected game_data/CUSA* folder
    std::vector<std::string> targets = {
        "CUSA04909.ini", "CUSA03027.ini", "CUSA02631.ini", "CUSA04897.ini", "default.ini",
    };
    auto add_detected_cusa = [&](const std::filesystem::path& gd_root) {
        std::error_code dir_ec;
        if (!std::filesystem::exists(gd_root, dir_ec) || !std::filesystem::is_directory(gd_root, dir_ec)) {
            return;
        }
        for (const auto& entry : std::filesystem::directory_iterator(gd_root, dir_ec)) {
            if (!entry.is_directory(dir_ec)) {
                continue;
            }
            const std::string fname = entry.path().filename().string();
            const std::string upper = ToUpperAscii(fname);
            if (upper.rfind("CUSA", 0) == 0 && upper.size() >= 9) {
                const std::string ini_name = upper + ".ini";
                if (std::find(targets.begin(), targets.end(), ini_name) == targets.end()) {
                    targets.push_back(ini_name);
                }
            }
        }
    };
    add_detected_cusa(exe_dir / "game_data");
    add_detected_cusa(std::filesystem::current_path() / "game_data");

    const std::string content = ss.str();
    for (const auto& name : targets) {
        std::ofstream f(input_dir / name, std::ios::trunc);
        if (f.is_open()) {
            f << content;
        }
    }
}

void GlyphManager::InitializeSteamInput() {
    auto& steam = Libraries::Network::SteamworksHLE::Instance();
    if (steam.IsOfflineMode() || !steam.IsActive()) {
        return;
    }
    // Intentionally do NOT call SteamInput()->Init(true) under Spacewar (AppID 480):
    // activating Spacewar's Steam Input action manifest causes Steam to hijack/suppress
    // XInput & SDL3 gamepad input for Xbox/Steam Input controllers (GitHub Issue #2).
    // GlyphManager already provides full SDL3 controller detection + built-in glyph rendering.
    LOG_INFO(Input, "[GlyphManager] Skipping SteamInput()->Init() (AppID 480 compatibility); using SDL3 controller detection & built-in glyphs.");
}

void GlyphManager::ShutdownSteamInput() {
    if (!m_steam_input_initialized.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
#ifndef EOH_NO_STEAMWORKS_SDK
    if (SteamInput()) {
        SteamInput()->Shutdown();
    }
#endif
    LOG_INFO(Input, "[GlyphManager] Steam Input API shut down.");
}

void GlyphManager::PollSteamInputLocked() {
#ifdef EOH_NO_STEAMWORKS_SDK
    return;
#else
    if (!m_steam_input_initialized.load(std::memory_order_acquire) || !SteamInput()) {
        return;
    }
    SteamInput()->RunFrame();

    InputHandle_t handles[STEAM_INPUT_MAX_COUNT]{};
    int count = SteamInput()->GetConnectedControllers(handles);
    InputHandle_t handle = 0;
    if (count > 0) {
        handle = handles[0];
    } else {
        handle = SteamInput()->GetControllerForGamepadIndex(0);
    }
    if (handle == 0) {
        return;
    }

    const bool handle_changed = (handle != m_active_steam_handle);
    m_active_steam_handle = handle;

    if (!m_prompt_style_locked) {
        const ESteamInputType st = SteamInput()->GetInputTypeForHandle(handle);
        ControllerGlyphKind detected = ControllerGlyphKind::Unknown;
        switch (st) {
        case k_ESteamInputType_PS4Controller:
        case k_ESteamInputType_PS3Controller:
            detected = ControllerGlyphKind::PlayStation4;
            break;
        case k_ESteamInputType_PS5Controller:
            detected = ControllerGlyphKind::PlayStation5;
            break;
        case k_ESteamInputType_XBox360Controller:
        case k_ESteamInputType_XBoxOneController:
            detected = ControllerGlyphKind::Xbox;
            break;
        case k_ESteamInputType_SwitchProController:
        case k_ESteamInputType_SwitchJoyConPair:
        case k_ESteamInputType_SwitchJoyConSingle:
            detected = ControllerGlyphKind::Switch;
            break;
        case k_ESteamInputType_SteamDeckController:
        case k_ESteamInputType_SteamController:
        case k_ESteamInputType_SteamOSHandheld:
            detected = ControllerGlyphKind::SteamDeck;
            break;
        default:
            break;
        }
        if (detected != ControllerGlyphKind::Unknown &&
            detected != m_controller_kind.load(std::memory_order_acquire)) {
            m_controller_kind.store(detected, std::memory_order_release);
            LOG_INFO(Input, "[GlyphManager] Steam Input detected controller type={}",
                     static_cast<int>(detected));
        }
    }

    if (handle_changed) {
        m_steam_glyph_valid.fill(false);
        for (int i = 0; i < static_cast<int>(PromptButton::Count); ++i) {
            const auto btn = static_cast<PromptButton>(i);
            if (auto img = FetchSteamInputGlyphLocked(btn)) {
                m_steam_glyph_cache[i] = std::move(*img);
                m_steam_glyph_valid[i] = true;
            }
        }
    }
#endif
}

void GlyphManager::UpdateControllerKindFromSDLLocked(SDL_Gamepad* pad) {
    if (!pad || m_prompt_style_locked) {
        return;
    }
    const SDL_GamepadType type = SDL_GetGamepadType(pad);
    const Uint16 vendor = SDL_GetGamepadVendor(pad);
    ControllerGlyphKind kind = ControllerGlyphKind::PlayStation4;
    if (vendor == 0x28DE) {
        kind = ControllerGlyphKind::SteamDeck;
    } else {
        switch (type) {
        case SDL_GAMEPAD_TYPE_PS5:
            kind = ControllerGlyphKind::PlayStation5;
            break;
        case SDL_GAMEPAD_TYPE_PS4:
        case SDL_GAMEPAD_TYPE_PS3:
            kind = ControllerGlyphKind::PlayStation4;
            break;
        case SDL_GAMEPAD_TYPE_XBOX360:
        case SDL_GAMEPAD_TYPE_XBOXONE:
            kind = ControllerGlyphKind::Xbox;
            break;
        case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
        case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
        case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
        case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
            kind = ControllerGlyphKind::Switch;
            break;
        default:
            kind = ControllerGlyphKind::Xbox;
            break;
        }
    }
    if (m_controller_kind.load(std::memory_order_acquire) != kind) {
        m_controller_kind.store(kind, std::memory_order_release);
        LOG_INFO(Input, "[GlyphManager] SDL3 detected controller type={} (vendor={:#06x})",
                 static_cast<int>(kind), vendor);
    }
}

void GlyphManager::NotifyGamepadConnected(SDL_Gamepad* pad) {
    std::scoped_lock lk(m_mutex);
    if (!m_steam_input_initialized.load(std::memory_order_acquire)) {
        UpdateControllerKindFromSDLLocked(pad);
    } else {
        PollSteamInputLocked();
    }
    RebuildGlyphsAndAtlasesIfNeeded(false);
}

void GlyphManager::NotifyGamepadDisconnected() {
    std::scoped_lock lk(m_mutex);
    m_active_steam_handle = 0;
    m_steam_glyph_valid.fill(false);
}

void GlyphManager::NotifyControllerInput(bool is_strong_input) {
    if (!is_strong_input || m_prompt_style_locked) {
        return;
    }
    // Strictly respect launcher selection unless sustained strong input occurs after cooldown
    const auto now = std::chrono::steady_clock::now();
    std::scoped_lock lk(m_mutex);
    if (m_active_device.load(std::memory_order_acquire) != ActivePromptDevice::Controller &&
        (now - m_last_device_switch) >= std::chrono::milliseconds(1200)) {
        m_active_device.store(ActivePromptDevice::Controller, std::memory_order_release);
        m_last_device_switch = now;
        LOG_INFO(Input, "[GlyphManager] Active prompt device switched to Controller");
        RebuildGlyphsAndAtlasesIfNeeded(false);
    }
}

void GlyphManager::NotifyKeyboardMouseInput() {
    if (m_prompt_style_locked) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    std::scoped_lock lk(m_mutex);
    if (m_active_device.load(std::memory_order_acquire) != ActivePromptDevice::KeyboardMouse &&
        (now - m_last_device_switch) >= std::chrono::milliseconds(1200)) {
        m_active_device.store(ActivePromptDevice::KeyboardMouse, std::memory_order_release);
        m_last_device_switch = now;
        LOG_INFO(Input, "[GlyphManager] Active prompt device switched to Keyboard & Mouse");
        RebuildGlyphsAndAtlasesIfNeeded(false);
    }
}

void GlyphManager::Update() {
    const auto now = std::chrono::steady_clock::now();
    if (!m_steam_input_initialized.load(std::memory_order_acquire)) {
        return;
    }
    std::unique_lock lk(m_mutex, std::try_to_lock);
    if (!lk.owns_lock()) {
        return;
    }
    if (now - m_last_steam_poll >= std::chrono::milliseconds(250)) {
        m_last_steam_poll = now;
        PollSteamInputLocked();
        RebuildGlyphsAndAtlasesIfNeeded(false);
    }
}

std::optional<GlyphImage> GlyphManager::FetchSteamInputGlyphLocked(PromptButton btn) {
#ifdef EOH_NO_STEAMWORKS_SDK
    (void)btn;
    return std::nullopt;
#else
    if (!m_steam_input_initialized.load(std::memory_order_acquire) || !SteamInput() ||
        m_active_steam_handle == 0) {
        return std::nullopt;
    }

    // Try Steam Input Digital Action Origins first (if an action set manifest is configured)
    static constexpr const char* kActionNames[static_cast<size_t>(PromptButton::Count)] = {
        "circle", "cross", "triangle", "square", "l1", "r1", "l2", "r2", "l3", "r3",
        "options", "share", "touchpad", "dpad_neutral", "dpad_up", "dpad_right",
        "dpad_down", "dpad_left", "dpad_ud", "dpad_lr",
    };

    EInputActionOrigin origin = k_EInputActionOrigin_None;
    const InputActionSetHandle_t setHandle = SteamInput()->GetActionSetHandle("Gameplay");
    if (setHandle != 0) {
        const InputDigitalActionHandle_t act =
            SteamInput()->GetDigitalActionHandle(kActionNames[static_cast<size_t>(btn)]);
        if (act != 0) {
            EInputActionOrigin origins[STEAM_INPUT_MAX_ORIGINS]{};
            if (SteamInput()->GetDigitalActionOrigins(m_active_steam_handle, setHandle, act, origins) > 0) {
                origin = origins[0];
            }
        }
    }

    // Fallback to GetActionOriginFromXboxOrigin (standard for non-VDF / Spacewar AppID 480 games!)
    if (origin == k_EInputActionOrigin_None) {
        EXboxOrigin xbox = k_EXboxOrigin_Count;
        switch (btn) {
        case PromptButton::Cross:     xbox = k_EXboxOrigin_A; break;
        case PromptButton::Circle:    xbox = k_EXboxOrigin_B; break;
        case PromptButton::Square:    xbox = k_EXboxOrigin_X; break;
        case PromptButton::Triangle:  xbox = k_EXboxOrigin_Y; break;
        case PromptButton::L1:        xbox = k_EXboxOrigin_LeftBumper; break;
        case PromptButton::R1:        xbox = k_EXboxOrigin_RightBumper; break;
        case PromptButton::L2:        xbox = k_EXboxOrigin_LeftTrigger_Pull; break;
        case PromptButton::R2:        xbox = k_EXboxOrigin_RightTrigger_Pull; break;
        case PromptButton::L3:        xbox = k_EXboxOrigin_LeftStick_Click; break;
        case PromptButton::R3:        xbox = k_EXboxOrigin_RightStick_Click; break;
        case PromptButton::Options:   xbox = k_EXboxOrigin_Menu; break;
        case PromptButton::Share:
        case PromptButton::TouchPad:  xbox = k_EXboxOrigin_View; break;
        case PromptButton::DPadUp:    xbox = k_EXboxOrigin_DPad_North; break;
        case PromptButton::DPadDown:  xbox = k_EXboxOrigin_DPad_South; break;
        case PromptButton::DPadLeft:  xbox = k_EXboxOrigin_DPad_West; break;
        case PromptButton::DPadRight: xbox = k_EXboxOrigin_DPad_East; break;
        default: break;
        }
        if (xbox != k_EXboxOrigin_Count) {
            origin = SteamInput()->GetActionOriginFromXboxOrigin(m_active_steam_handle, xbox);
        }
    }

    // If user explicitly locked a prompt style in launcher, translate the origin to that device type
    if (m_prompt_style_locked && origin != k_EInputActionOrigin_None) {
        ESteamInputType dest = k_ESteamInputType_Unknown;
        switch (m_controller_kind.load(std::memory_order_acquire)) {
        case ControllerGlyphKind::PlayStation4: dest = k_ESteamInputType_PS4Controller; break;
        case ControllerGlyphKind::PlayStation5: dest = k_ESteamInputType_PS5Controller; break;
        case ControllerGlyphKind::Xbox:         dest = k_ESteamInputType_XBoxOneController; break;
        case ControllerGlyphKind::Switch:       dest = k_ESteamInputType_SwitchProController; break;
        case ControllerGlyphKind::SteamDeck:    dest = k_ESteamInputType_SteamDeckController; break;
        default: break;
        }
        if (dest != k_ESteamInputType_Unknown) {
            const auto translated = SteamInput()->TranslateActionOrigin(dest, origin);
            if (translated != k_EInputActionOrigin_None) {
                origin = translated;
            }
        }
    }

    if (origin == k_EInputActionOrigin_None) {
        return std::nullopt;
    }
    const char* png_path = SteamInput()->GetGlyphPNGForActionOrigin(
        origin, k_ESteamInputGlyphSize_Medium, ESteamInputGlyphStyle_Knockout);
    if (!png_path || png_path[0] == '\0') {
        return std::nullopt;
    }

    std::ifstream png_file(png_path, std::ios::binary);
    if (!png_file.is_open()) {
        return std::nullopt;
    }
    std::vector<uint8_t> png_bytes((std::istreambuf_iterator<char>(png_file)),
                                   std::istreambuf_iterator<char>());
    if (png_bytes.empty()) {
        return std::nullopt;
    }
    int w = 0, h = 0, comp = 0;
    unsigned char* pixels = stbi_load_from_memory(
        png_bytes.data(), static_cast<int>(png_bytes.size()), &w, &h, &comp, 4);
    if (!pixels || w <= 0 || h <= 0) {
        if (pixels) stbi_image_free(pixels);
        return std::nullopt;
    }
    GlyphImage img;
    img.width = w;
    img.height = h;
    img.rgba.assign(pixels, pixels + static_cast<size_t>(w) * h * 4);
    stbi_image_free(pixels);
    return img;
#endif
}

void GlyphManager::EnsureFreeTypeLoadedLocked() {
    if (m_ft_attempted) {
        return;
    }
    m_ft_attempted = true;
    FT_Library lib = nullptr;
    if (FT_Init_FreeType(&lib) != 0) {
        LOG_WARNING(Input, "[GlyphManager] FT_Init_FreeType failed");
        return;
    }
    m_ft_library = lib;

    const char* font_candidates[] = {
#ifdef _WIN32
        "C:\\Windows\\Fonts\\segoeuib.ttf",
        "C:\\Windows\\Fonts\\arialbd.ttf",
        "C:\\Windows\\Fonts\\calibrib.ttf",
        "C:\\Windows\\Fonts\\consolab.ttf",
        "C:\\Windows\\Fonts\\segoeui.ttf",
#else
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Bold.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf",
        "/usr/share/fonts/noto/NotoSans-Bold.ttf",
        "/usr/share/fonts/truetype/freefont/FreeSansBold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
#endif
    };
    for (const char* path : font_candidates) {
        if (std::filesystem::exists(path)) {
            FT_Face face = nullptr;
            if (FT_New_Face(lib, path, 0, &face) == 0) {
                m_ft_face = face;
                LOG_INFO(Input, "[GlyphManager] Loaded system bold font for keycap glyphs: {}", path);
                return;
            }
        }
    }
    LOG_WARNING(Input, "[GlyphManager] No system bold font found for keycap glyph rendering.");
}

GlyphImage GlyphManager::RenderKeycapGlyph(const std::string& key_name, bool accent_gold,
                                           int canvas_w, int canvas_h) {
    EnsureFreeTypeLoadedLocked();
    GlyphImage img;
    img.width = std::max(64, canvas_w);
    img.height = std::max(64, canvas_h);
    img.rgba.assign(static_cast<size_t>(img.width) * img.height * 4, 0);

    const std::string norm = NormalizeBindingKeyName(key_name);
    const std::string label = FormatKeycapLabel(norm);

    const uint8_t br = accent_gold ? 245 : 225;
    const uint8_t bg = accent_gold ? 196 : 228;
    const uint8_t bb = accent_gold ? 72 : 238;

    const float w = static_cast<float>(img.width);
    const float h = static_cast<float>(img.height);
    const float pad_x = (label.size() >= 3 || img.width > img.height) ? 6.0f : 12.0f;
    const float pad_y = 12.0f;
    // Drop shadow lip
    DrawRoundedRect(img, pad_x, pad_y + 8.0f, w - pad_x, h - pad_y + 6.0f, 18.0f,
                    12, 10, 18, 0.96f, 12, 10, 18, 0.0f);
    // Main keycap body
    DrawRoundedRect(img, pad_x, pad_y, w - pad_x, h - pad_y, 18.0f,
                    32, 28, 44, 0.98f, br, bg, bb, 5.5f);
    // Inner subtle highlight
    DrawRoundedRect(img, pad_x + 8.0f, pad_y + 7.0f, w - pad_x - 8.0f, h - pad_y - 12.0f,
                    12.0f, 48, 42, 66, 0.55f, 0, 0, 0, 0.0f);

    const float cx = w * 0.5f;
    const float cy = h * 0.5f - 2.0f;
    if (norm == "up") {
        DrawTriangleArrow(img, cx, cy, 24.0f, 0, br, bg, bb);
    } else if (norm == "right") {
        DrawTriangleArrow(img, cx, cy, 24.0f, 1, br, bg, bb);
    } else if (norm == "down") {
        DrawTriangleArrow(img, cx, cy + 2.0f, 24.0f, 2, br, bg, bb);
    } else if (norm == "left") {
        DrawTriangleArrow(img, cx, cy, 24.0f, 3, br, bg, bb);
    } else {
        const float wide_boost = (img.width > img.height) ? 1.25f : 1.0f;
        int base_h = (label.size() == 1) ? 62 : (label.size() == 2) ? 50 : (label.size() == 3) ? 42 : 34;
        int px_h = std::min(static_cast<int>(h * 0.58f), static_cast<int>(base_h * wide_boost));
        DrawTextCentered(static_cast<FT_Face>(m_ft_face), img, label, cx, cy, px_h,
                         255, 255, 255);
    }
    return img;
}

GlyphImage GlyphManager::RenderDPadKeycapGlyph(const std::string& up_k, const std::string& down_k,
                                               const std::string& left_k, const std::string& right_k,
                                               int highlight_dir) {
    EnsureFreeTypeLoadedLocked();
    GlyphImage img;
    img.width = 128;
    img.height = 128;
    img.rgba.assign(128 * 128 * 4, 0);

    auto draw_mini = [&](float cx, float cy, const std::string& k, bool hi) {
        const float hs = 20.0f;
        const uint8_t fr = hi ? 210 : 34;
        const uint8_t fg = hi ? 56 : 30;
        const uint8_t fb = hi ? 56 : 46;
        const uint8_t br = hi ? 255 : 210;
        const uint8_t bg = hi ? 220 : 215;
        const uint8_t bb = hi ? 150 : 225;
        DrawRoundedRect(img, cx - hs, cy - hs, cx + hs, cy + hs, 7.0f,
                        fr, fg, fb, 0.98f, br, bg, bb, 2.5f);
        const std::string norm = NormalizeBindingKeyName(k);
        if (norm == "up") DrawTriangleArrow(img, cx, cy, 9.0f, 0, 255, 255, 255);
        else if (norm == "right") DrawTriangleArrow(img, cx, cy, 9.0f, 1, 255, 255, 255);
        else if (norm == "down") DrawTriangleArrow(img, cx, cy, 9.0f, 2, 255, 255, 255);
        else if (norm == "left") DrawTriangleArrow(img, cx, cy, 9.0f, 3, 255, 255, 255);
        else {
            std::string lbl = FormatKeycapLabel(norm);
            if (lbl.size() > 2) lbl.resize(2);
            DrawTextCentered(static_cast<FT_Face>(m_ft_face), img, lbl, cx, cy,
                             lbl.size() == 1 ? 22 : 16, 255, 255, 255);
        }
    };

    const bool hi_u = (highlight_dir == 0 || highlight_dir == 4);
    const bool hi_r = (highlight_dir == 1 || highlight_dir == 5);
    const bool hi_d = (highlight_dir == 2 || highlight_dir == 4);
    const bool hi_l = (highlight_dir == 3 || highlight_dir == 5);
    draw_mini(64.0f, 24.0f, up_k, hi_u);
    draw_mini(104.0f, 64.0f, right_k, hi_r);
    draw_mini(64.0f, 104.0f, down_k, hi_d);
    draw_mini(24.0f, 64.0f, left_k, hi_l);
    return img;
}

GlyphImage GlyphManager::RenderControllerFallbackGlyph(ControllerGlyphKind kind, PromptButton btn) {
    EnsureFreeTypeLoadedLocked();
    GlyphImage img;
    img.width = 128;
    img.height = 128;
    img.rgba.assign(128 * 128 * 4, 0);

    FT_Face face = static_cast<FT_Face>(m_ft_face);

    const bool is_xbox = (kind == ControllerGlyphKind::Xbox || kind == ControllerGlyphKind::Unknown);
    const bool is_switch = (kind == ControllerGlyphKind::Switch);
    const bool is_deck = (kind == ControllerGlyphKind::SteamDeck);

    // Face buttons
    if (btn == PromptButton::Cross || btn == PromptButton::Circle ||
        btn == PromptButton::Square || btn == PromptButton::Triangle) {
        if (kind == ControllerGlyphKind::PlayStation4 || kind == ControllerGlyphKind::PlayStation5) {
            DrawCircle(img, 64.0f, 64.0f, 54.0f, 28, 28, 34, 0.98f, 245, 245, 250, 5.0f);
            if (btn == PromptButton::Circle)   DrawRingSymbol(img, 64, 64, 30, 8.5f, 232, 72, 76);
            if (btn == PromptButton::Cross)    DrawCrossSymbol(img, 64, 64, 28, 8.5f, 120, 165, 255);
            if (btn == PromptButton::Triangle) DrawHollowTriangleSymbol(img, 64, 64, 30, 8.5f, 70, 214, 180);
            if (btn == PromptButton::Square)   DrawSquareSymbol(img, 64, 64, 26, 8.5f, 226, 126, 198);
            return img;
        }
        const char* lbl = "A";
        uint8_t fr = 34, fg = 152, fb = 68;
        if (is_switch) {
            if (btn == PromptButton::Cross)    { lbl = "B"; fr = 40; fg = 40; fb = 48; }
            if (btn == PromptButton::Circle)   { lbl = "A"; fr = 40; fg = 40; fb = 48; }
            if (btn == PromptButton::Square)   { lbl = "Y"; fr = 40; fg = 40; fb = 48; }
            if (btn == PromptButton::Triangle) { lbl = "X"; fr = 40; fg = 40; fb = 48; }
        } else if (is_deck) {
            if (btn == PromptButton::Cross)    { lbl = "A"; fr = 34; fg = 36; fb = 42; }
            if (btn == PromptButton::Circle)   { lbl = "B"; fr = 34; fg = 36; fb = 42; }
            if (btn == PromptButton::Square)   { lbl = "X"; fr = 34; fg = 36; fb = 42; }
            if (btn == PromptButton::Triangle) { lbl = "Y"; fr = 34; fg = 36; fb = 42; }
        } else { // Xbox
            if (btn == PromptButton::Cross)    { lbl = "A"; fr = 36; fg = 166; fb = 66; }
            if (btn == PromptButton::Circle)   { lbl = "B"; fr = 206; fg = 48; fb = 48; }
            if (btn == PromptButton::Square)   { lbl = "X"; fr = 38; fg = 114; fb = 216; }
            if (btn == PromptButton::Triangle) { lbl = "Y"; fr = 224; fg = 176; fb = 28; }
        }
        DrawCircle(img, 64.0f, 64.0f, 54.0f, fr, fg, fb, 0.98f, 245, 245, 250, 5.5f);
        DrawTextCentered(face, img, lbl, 64.0f, 62.0f, 66, 255, 255, 255);
        return img;
    }

    // Shoulders / triggers / stick / menu / view
    std::string lbl;
    switch (btn) {
    case PromptButton::L1: lbl = is_switch ? "L" : (is_xbox ? "LB" : "L1"); break;
    case PromptButton::R1: lbl = is_switch ? "R" : (is_xbox ? "RB" : "R1"); break;
    case PromptButton::L2: lbl = is_switch ? "ZL" : (is_xbox ? "LT" : "L2"); break;
    case PromptButton::R2: lbl = is_switch ? "ZR" : (is_xbox ? "RT" : "R2"); break;
    case PromptButton::L3: lbl = is_xbox ? "LS" : "L3"; break;
    case PromptButton::R3: lbl = is_xbox ? "RS" : "R3"; break;
    case PromptButton::Options: lbl = is_switch ? "+" : (is_xbox || is_deck ? "MENU" : "OPT"); break;
    case PromptButton::Share:
    case PromptButton::TouchPad: lbl = is_switch ? "-" : (is_xbox || is_deck ? "VIEW" : "PAD"); break;
    default: lbl = ""; break;
    }
    if (!lbl.empty()) {
        const float px = (lbl.size() >= 4) ? 6.0f : 10.0f;
        DrawRoundedRect(img, px, 22.0f, 128.0f - px, 106.0f, 22.0f,
                        32, 32, 40, 0.98f, 242, 242, 248, 5.0f);
        const int fh = (lbl.size() == 1) ? 56 : (lbl.size() == 2) ? 48 : (lbl.size() == 3) ? 38 : 30;
        DrawTextCentered(face, img, lbl, 64.0f, 64.0f, fh, 255, 255, 255);
        return img;
    }

    // D-pad variants (neutral/U/R/D/L)
    const int hi = (btn == PromptButton::DPadUp) ? 0 :
                   (btn == PromptButton::DPadRight) ? 1 :
                   (btn == PromptButton::DPadDown) ? 2 :
                   (btn == PromptButton::DPadLeft) ? 3 : -1;
    DrawRoundedRect(img, 46.0f, 10.0f, 82.0f, 118.0f, 10.0f, 34, 34, 42, 0.98f, 230, 230, 238, 4.0f);
    DrawRoundedRect(img, 10.0f, 46.0f, 118.0f, 82.0f, 10.0f, 34, 34, 42, 0.98f, 230, 230, 238, 4.0f);
    if (hi == 0) DrawRoundedRect(img, 48.0f, 12.0f, 80.0f, 50.0f, 8.0f, 210, 56, 56, 1.0f, 255, 210, 120, 2.0f);
    if (hi == 1) DrawRoundedRect(img, 78.0f, 48.0f, 116.0f, 80.0f, 8.0f, 210, 56, 56, 1.0f, 255, 210, 120, 2.0f);
    if (hi == 2) DrawRoundedRect(img, 48.0f, 78.0f, 80.0f, 116.0f, 8.0f, 210, 56, 56, 1.0f, 255, 210, 120, 2.0f);
    if (hi == 3) DrawRoundedRect(img, 12.0f, 48.0f, 50.0f, 80.0f, 8.0f, 210, 56, 56, 1.0f, 255, 210, 120, 2.0f);
    return img;
}

void GlyphManager::ClearRect(GlyphImage& dst, int rx, int ry, int rw, int rh) {
    const int x0 = std::max(0, rx);
    const int y0 = std::max(0, ry);
    const int x1 = std::min(dst.width, rx + rw);
    const int y1 = std::min(dst.height, ry + rh);
    for (int y = y0; y < y1; ++y) {
        std::memset(dst.rgba.data() + (static_cast<size_t>(y) * dst.width + x0) * 4,
                    0, static_cast<size_t>(x1 - x0) * 4);
    }
}

void GlyphManager::BlitCentered(GlyphImage& dst, const GlyphImage& src, int rx, int ry, int rw, int rh) {
    if (src.width <= 0 || src.height <= 0 || src.rgba.empty() || rw <= 0 || rh <= 0) {
        return;
    }
    const float scale = std::min(static_cast<float>(rw) / src.width, static_cast<float>(rh) / src.height);
    const int dw = std::max(1, static_cast<int>(std::round(src.width * scale)));
    const int dh = std::max(1, static_cast<int>(std::round(src.height * scale)));
    const int ox = rx + (rw - dw) / 2;
    const int oy = ry + (rh - dh) / 2;

    for (int y = 0; y < dh; ++y) {
        const int dy = oy + y;
        if (dy < 0 || dy >= dst.height) continue;
        const float sy = (y + 0.5f) / scale - 0.5f;
        const int y0 = std::clamp(static_cast<int>(std::floor(sy)), 0, src.height - 1);
        const int y1 = std::clamp(y0 + 1, 0, src.height - 1);
        const float fy = std::clamp(sy - y0, 0.0f, 1.0f);
        for (int x = 0; x < dw; ++x) {
            const int dx = ox + x;
            if (dx < 0 || dx >= dst.width) continue;
            const float sx = (x + 0.5f) / scale - 0.5f;
            const int x0 = std::clamp(static_cast<int>(std::floor(sx)), 0, src.width - 1);
            const int x1 = std::clamp(x0 + 1, 0, src.width - 1);
            const float fx = std::clamp(sx - x0, 0.0f, 1.0f);

            auto sample = [&](int ix, int iy) -> const uint8_t* {
                return src.rgba.data() + (static_cast<size_t>(iy) * src.width + ix) * 4;
            };
            const uint8_t* p00 = sample(x0, y0);
            const uint8_t* p10 = sample(x1, y0);
            const uint8_t* p01 = sample(x0, y1);
            const uint8_t* p11 = sample(x1, y1);

            float out_c[4]{};
            for (int c = 0; c < 4; ++c) {
                const float top = p00[c] * (1.0f - fx) + p10[c] * fx;
                const float bot = p01[c] * (1.0f - fx) + p11[c] * fx;
                out_c[c] = top * (1.0f - fy) + bot * fy;
            }
            if (out_c[3] > 1.0f) {
                BlendPixel(dst, dx, dy,
                           static_cast<uint8_t>(std::clamp(out_c[0], 0.0f, 255.0f)),
                           static_cast<uint8_t>(std::clamp(out_c[1], 0.0f, 255.0f)),
                           static_cast<uint8_t>(std::clamp(out_c[2], 0.0f, 255.0f)),
                           out_c[3] / 255.0f);
            }
        }
    }
}

void GlyphManager::EncodeBC3(const GlyphImage& src, std::vector<u8>& out_bc3) {
    const int bw = src.width / 4;
    const int bh = src.height / 4;
    out_bc3.resize(static_cast<size_t>(bw) * bh * 16);

    auto pack565 = [](int r, int g, int b) -> uint16_t {
        return static_cast<uint16_t>(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
    };

    size_t pos = 0;
    for (int by = 0; by < bh; ++by) {
        for (int bx = 0; bx < bw; ++bx) {
            uint8_t px[16][4];
            uint8_t a_min = 255, a_max = 0;
            int min_lum = 1 << 30, max_lum = -1;
            int r_min = 255, g_min = 255, b_min = 255;
            int r_max = 0, g_max = 0, b_max = 0;
            bool any_opaque = false;

            for (int py = 0; py < 4; ++py) {
                for (int px_i = 0; px_i < 4; ++px_i) {
                    const int i = py * 4 + px_i;
                    const uint8_t* p = src.rgba.data() +
                                       (static_cast<size_t>(by * 4 + py) * src.width + (bx * 4 + px_i)) * 4;
                    px[i][0] = p[0]; px[i][1] = p[1]; px[i][2] = p[2]; px[i][3] = p[3];
                    a_min = std::min(a_min, p[3]);
                    a_max = std::max(a_max, p[3]);
                    if (p[3] > 8) {
                        any_opaque = true;
                        // Pick actual darkest & brightest opaque pixels (preserves gold/color hue!)
                        const int lum = 3 * static_cast<int>(p[0]) + 6 * static_cast<int>(p[1]) +
                                        static_cast<int>(p[2]);
                        if (lum < min_lum) {
                            min_lum = lum;
                            r_min = p[0]; g_min = p[1]; b_min = p[2];
                        }
                        if (lum > max_lum) {
                            max_lum = lum;
                            r_max = p[0]; g_max = p[1]; b_max = p[2];
                        }
                    }
                }
            }

            uint8_t* block = out_bc3.data() + pos;
            pos += 16;
            if (!any_opaque) {
                std::memset(block, 0, 16);
                continue;
            }

            // Alpha block (DXT5 8-byte interpolated alpha)
            block[0] = a_max;
            block[1] = a_min;
            uint64_t abits = 0;
            if (a_max > a_min) {
                int pal[8];
                pal[0] = a_max;
                pal[1] = a_min;
                for (int k = 0; k < 6; ++k) {
                    pal[2 + k] = ((6 - k) * a_max + (1 + k) * a_min) / 7;
                }
                for (int i = 0; i < 16; ++i) {
                    int best = 0;
                    int best_d = std::abs(static_cast<int>(px[i][3]) - pal[0]);
                    for (int k = 1; k < 8; ++k) {
                        const int d = std::abs(static_cast<int>(px[i][3]) - pal[k]);
                        if (d < best_d) { best_d = d; best = k; }
                    }
                    abits |= (static_cast<uint64_t>(best) << (i * 3));
                }
            }
            for (int k = 0; k < 6; ++k) {
                block[2 + k] = static_cast<uint8_t>((abits >> (k * 8)) & 0xFFu);
            }

            // Color block (DXT1 4-color interpolation)
            uint16_t c0 = pack565(r_max, g_max, b_max);
            uint16_t c1 = pack565(r_min, g_min, b_min);
            if (c0 < c1) std::swap(c0, c1);
            int rgb[4][3];
            rgb[0][0] = ((c0 >> 11) & 31) * 255 / 31;
            rgb[0][1] = ((c0 >> 5) & 63) * 255 / 63;
            rgb[0][2] = (c0 & 31) * 255 / 31;
            rgb[1][0] = ((c1 >> 11) & 31) * 255 / 31;
            rgb[1][1] = ((c1 >> 5) & 63) * 255 / 63;
            rgb[1][2] = (c1 & 31) * 255 / 31;
            for (int ch = 0; ch < 3; ++ch) {
                rgb[2][ch] = (2 * rgb[0][ch] + rgb[1][ch]) / 3;
                rgb[3][ch] = (rgb[0][ch] + 2 * rgb[1][ch]) / 3;
            }
            uint32_t cbits = 0;
            if (c0 != c1) {
                for (int i = 0; i < 16; ++i) {
                    int best = 0;
                    int best_d = 1 << 30;
                    for (int k = 0; k < 4; ++k) {
                        const int dr = static_cast<int>(px[i][0]) - rgb[k][0];
                        const int dg = static_cast<int>(px[i][1]) - rgb[k][1];
                        const int db = static_cast<int>(px[i][2]) - rgb[k][2];
                        const int d = dr * dr + dg * dg + db * db;
                        if (d < best_d) { best_d = d; best = k; }
                    }
                    cbits |= (static_cast<uint32_t>(best) << (i * 2));
                }
            }
            std::memcpy(block + 8, &c0, 2);
            std::memcpy(block + 10, &c1, 2);
            std::memcpy(block + 12, &cbits, 4);
        }
    }
}

GlyphImage GlyphManager::DecodeBC3(const u8* bc3, int w, int h) {
    GlyphImage img;
    img.width = w;
    img.height = h;
    img.rgba.resize(static_cast<size_t>(w) * h * 4, 0);
    const int bw = w / 4;
    const int bh = h / 4;
    size_t pos = 0;
    for (int by = 0; by < bh; ++by) {
        for (int bx = 0; bx < bw; ++bx) {
            const uint8_t* blk = bc3 + pos;
            pos += 16;
            const int a0 = blk[0], a1 = blk[1];
            uint64_t abits = 0;
            for (int k = 0; k < 6; ++k) abits |= (static_cast<uint64_t>(blk[2 + k]) << (k * 8));
            int alphas[8] = {a0, a1, 0, 0, 0, 0, 0, 0};
            if (a0 > a1) {
                for (int k = 0; k < 6; ++k) alphas[2 + k] = ((6 - k) * a0 + (1 + k) * a1) / 7;
            } else {
                for (int k = 0; k < 4; ++k) alphas[2 + k] = ((4 - k) * a0 + (1 + k) * a1) / 5;
                alphas[6] = 0; alphas[7] = 255;
            }
            const uint16_t c0 = ReadLE16(blk + 8);
            const uint16_t c1 = ReadLE16(blk + 10);
            const uint32_t cbits = ReadLE32(blk + 12);
            const int r0 = ((c0 >> 11) & 31) * 255 / 31;
            const int g0 = ((c0 >> 5) & 63) * 255 / 63;
            const int b0 = (c0 & 31) * 255 / 31;
            const int r1 = ((c1 >> 11) & 31) * 255 / 31;
            const int g1 = ((c1 >> 5) & 63) * 255 / 63;
            const int b1 = (c1 & 31) * 255 / 31;
            const int cols[4][3] = {
                {r0, g0, b0},
                {r1, g1, b1},
                {(2 * r0 + r1) / 3, (2 * g0 + g1) / 3, (2 * b0 + b1) / 3},
                {(r0 + 2 * r1) / 3, (g0 + 2 * g1) / 3, (b0 + 2 * b1) / 3},
            };
            for (int py = 0; py < 4; ++py) {
                for (int px = 0; px < 4; ++px) {
                    const int i = py * 4 + px;
                    const int ai = static_cast<int>((abits >> (i * 3)) & 7u);
                    const int ci = static_cast<int>((cbits >> (i * 2)) & 3u);
                    uint8_t* dst = img.rgba.data() +
                                   (static_cast<size_t>(by * 4 + py) * w + (bx * 4 + px)) * 4;
                    dst[0] = static_cast<uint8_t>(cols[ci][0]);
                    dst[1] = static_cast<uint8_t>(cols[ci][1]);
                    dst[2] = static_cast<uint8_t>(cols[ci][2]);
                    dst[3] = static_cast<uint8_t>(alphas[ai]);
                }
            }
        }
    }
    return img;
}

BlockMultisetHash GlyphManager::ComputeBlockMultisetHash(const u8* data, size_t size) {
    BlockMultisetHash out{};
    const size_t nblocks = size / 16;
    for (size_t i = 0; i < nblocks; ++i) {
        const uint64_t h = XXH3_64bits(data + i * 16, 16);
        out.sum += h;
        out.xorsum ^= h;
    }
    return out;
}

void GlyphManager::LoadOriginalAtlasSignatures(const std::filesystem::path& game_dir) {
    if (m_atlases_attempted.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    // Locate dataRegion0.cpk inside ANY detected game_data/CUSA* folder (multi-region support)
    std::filesystem::path cpk_path;
    auto try_find_cpk_in_root = [&](const std::filesystem::path& root) -> std::filesystem::path {
        std::error_code ec;
        if (root.empty() || !std::filesystem::exists(root, ec)) {
            return {};
        }
        // Direct match if caller passed a specific CUSA* directory
        const auto direct = root / "data" / "sim" / "dataRegion0.cpk";
        if (std::filesystem::exists(direct, ec)) {
            return direct;
        }
        // Check known EoH regions first in deterministic order
        for (const char* region : {"CUSA04909", "CUSA03027", "CUSA02631", "CUSA04897"}) {
            const auto p = root / region / "data" / "sim" / "dataRegion0.cpk";
            if (std::filesystem::exists(p, ec)) {
                return p;
            }
        }
        // Fallback: scan any CUSA* subdirectory
        if (std::filesystem::is_directory(root, ec)) {
            for (const auto& entry : std::filesystem::directory_iterator(root, ec)) {
                if (!entry.is_directory(ec)) {
                    continue;
                }
                const std::string upper = ToUpperAscii(entry.path().filename().string());
                if (upper.rfind("CUSA", 0) == 0) {
                    const auto p = entry.path() / "data" / "sim" / "dataRegion0.cpk";
                    if (std::filesystem::exists(p, ec)) {
                        return p;
                    }
                }
            }
        }
        return {};
    };

    cpk_path = try_find_cpk_in_root(game_dir);
    if (cpk_path.empty()) {
        cpk_path = try_find_cpk_in_root(std::filesystem::current_path() / "game_data");
    }
    if (cpk_path.empty() || !std::filesystem::exists(cpk_path)) {
        LOG_WARNING(Input, "[GlyphManager] dataRegion0.cpk not found in any game_data/CUSA* folder; dynamic atlas hook inactive.");
        return;
    }
    LOG_INFO(Input, "[GlyphManager] Using button atlas CPK: {}", cpk_path.string());

    std::ifstream f(cpk_path, std::ios::binary);
    if (!f.is_open()) {
        return;
    }
    uint8_t hdr[16]{};
    f.read(reinterpret_cast<char*>(hdr), 16);
    if (!f || std::memcmp(hdr, "CPK ", 4) != 0) {
        return;
    }
    const uint64_t pkt_sz = ReadLE64(hdr + 8);
    if (pkt_sz > 1024 * 1024) {
        return;
    }
    std::vector<uint8_t> cpk_utf(pkt_sz);
    f.read(reinterpret_cast<char*>(cpk_utf.data()), static_cast<std::streamsize>(pkt_sz));
    const auto info_rows = ParseUtfTable(cpk_utf.data(), cpk_utf.size());
    if (info_rows.empty()) {
        return;
    }
    const uint64_t toc_off = info_rows[0].nums.count("TocOffset") ? info_rows[0].nums.at("TocOffset") : 0;
    const uint64_t content_off = info_rows[0].nums.count("ContentOffset") ? info_rows[0].nums.at("ContentOffset") : 0;
    if (toc_off == 0) {
        return;
    }

    f.seekg(static_cast<std::streamoff>(toc_off));
    uint8_t thdr[16]{};
    f.read(reinterpret_cast<char*>(thdr), 16);
    if (!f || std::memcmp(thdr, "TOC ", 4) != 0) {
        return;
    }
    const uint64_t tpkt_sz = ReadLE64(thdr + 8);
    if (tpkt_sz > 8 * 1024 * 1024) {
        return;
    }
    std::vector<uint8_t> toc_utf(tpkt_sz);
    f.read(reinterpret_cast<char*>(toc_utf.data()), static_cast<std::streamsize>(tpkt_sz));
    const auto entries = ParseUtfTable(toc_utf.data(), toc_utf.size());
    const uint64_t base_off = (content_off != 0 && content_off < toc_off) ? content_off : toc_off;

    uint64_t target_off = 0;
    uint64_t target_sz = 0;
    for (const auto& e : entries) {
        const auto d_it = e.strs.find("DirName");
        const auto n_it = e.strs.find("FileName");
        if (d_it == e.strs.end() || n_it == e.strs.end()) continue;
        const std::string full = d_it->second + "/" + n_it->second;
        if (full == "data/ui_hi/cmn/PS4/cmn_button00.xfbin" ||
            (target_sz == 0 && full == "data/ui/cmn/PS4/cmn_button00.xfbin")) {
            target_off = base_off + (e.nums.count("FileOffset") ? e.nums.at("FileOffset") : 0);
            target_sz = e.nums.count("FileSize") ? e.nums.at("FileSize") : 0;
            if (full == "data/ui_hi/cmn/PS4/cmn_button00.xfbin") break;
        }
    }
    if (target_sz == 0 || target_sz > 8 * 1024 * 1024) {
        LOG_WARNING(Input, "[GlyphManager] cmn_button00.xfbin entry not found in dataRegion0.cpk");
        return;
    }

    std::vector<uint8_t> raw(target_sz);
    f.seekg(static_cast<std::streamoff>(target_off));
    f.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(target_sz));
    const auto dec = DecompressCrilayla(raw);
    if (dec.size() < 0x100) {
        return;
    }

    int found = 0;
    for (size_t pos = 0; pos + 0x50 <= dec.size() && found < 3; ++pos) {
        if (std::memcmp(dec.data() + pos, "NTP3", 4) != 0) {
            continue;
        }
        const size_t nh = pos + 16;
        if (nh + 0x50 > dec.size()) break;
        const uint32_t data_sz = ReadBE32(dec.data() + nh + 8);
        const uint16_t hdr_sz = ReadBE16(dec.data() + nh + 12);
        const uint16_t w = ReadBE16(dec.data() + nh + 20);
        const uint16_t h = ReadBE16(dec.data() + nh + 22);
        const size_t pix_off = nh + hdr_sz;
        if (pix_off + data_sz > dec.size()) continue;
        if (w != kAtlasWidths[found] || h != kAtlasHeights[found] || data_sz != kAtlasDataSizes[found]) {
            continue;
        }
        auto& a = m_atlases[found];
        a.width = w;
        a.height = h;
        a.data_size = data_sz;
        a.hash = ComputeBlockMultisetHash(dec.data() + pix_off, data_sz);
        a.original_rgba = DecodeBC3(dec.data() + pix_off, w, h);
        LOG_INFO(Input, "[GlyphManager] Indexed button atlas {} ({}x{}, hash={:#018x}/{:#018x})",
                 found, w, h, a.hash.sum, a.hash.xorsum);
        ++found;
        pos = pix_off + data_sz - 1;
    }
    if (found == 3) {
        m_atlases_loaded.store(true, std::memory_order_release);
    }
}

bool GlyphManager::IsAtlasMatchingEnabled() const noexcept {
    return m_atlases_loaded.load(std::memory_order_acquire);
}

int GlyphManager::MatchButtonAtlas(u32 width, u32 height, u32 guest_size, const u8* backing_bytes) {
    if (!m_atlases_loaded.load(std::memory_order_acquire) || !backing_bytes) {
        return -1;
    }
    for (int i = 0; i < 3; ++i) {
        if (width == kAtlasWidths[i] && height == kAtlasHeights[i] &&
            guest_size == kAtlasDataSizes[i]) {
            const auto h = ComputeBlockMultisetHash(backing_bytes, guest_size);
            if (h == m_atlases[i].hash) {
                return i;
            }
        }
    }
    return -1;
}

int GlyphManager::MatchButtonAtlasFromPages(u32 width, u32 height, u32 guest_size, u64 virtual_addr) {
    if (!m_atlases_loaded.load(std::memory_order_acquire)) {
        return -1;
    }
    int candidate = -1;
    for (int i = 0; i < 3; ++i) {
        if (width == kAtlasWidths[i] && height == kAtlasHeights[i] &&
            guest_size == kAtlasDataSizes[i]) {
            candidate = i;
            break;
        }
    }
    if (candidate < 0) {
        return -1;
    }

    // Gather backing memory safely without faulting
    const auto& backing_pages = Core::Memory::Instance()->GetAddressSpace().BackingPages();
    BlockMultisetHash h{};
    u64 addr = virtual_addr;
    size_t remaining = guest_size;
    u8 tmp_blk[16]{};
    size_t carry = 0;
    while (remaining > 0) {
        const u64 page = addr >> Core::GUEST_PAGE_BITS;
        const u64 off = addr & (Core::GUEST_PAGE_SIZE - 1);
        const size_t chunk = std::min<size_t>(Core::GUEST_PAGE_SIZE - off, remaining);
        const auto* entry = backing_pages.find(page);
        if (!entry || !*entry) {
            return -1;
        }
        const u8* ptr = *entry + off;
        size_t pos = 0;
        if (carry > 0) {
            const size_t need = std::min(16 - carry, chunk);
            std::memcpy(tmp_blk + carry, ptr, need);
            carry += need;
            pos += need;
            if (carry == 16) {
                const uint64_t bh = XXH3_64bits(tmp_blk, 16);
                h.sum += bh;
                h.xorsum ^= bh;
                carry = 0;
            }
        }
        while (pos + 16 <= chunk) {
            const uint64_t bh = XXH3_64bits(ptr + pos, 16);
            h.sum += bh;
            h.xorsum ^= bh;
            pos += 16;
        }
        if (pos < chunk) {
            carry = chunk - pos;
            std::memcpy(tmp_blk, ptr + pos, carry);
        }
        addr += chunk;
        remaining -= chunk;
    }
    if (h == m_atlases[candidate].hash) {
        LOG_INFO(Input, "[GlyphManager] Matched live button atlas {} at guest_addr={:#x}",
                 candidate, virtual_addr);
        return candidate;
    }
    return -1;
}

bool GlyphManager::GetAtlasBC3(int atlas_id, std::vector<u8>& out_bc3, u32& out_w, u32& out_h) {
    if (atlas_id < 0 || atlas_id >= 3) {
        return false;
    }
    std::scoped_lock lk(m_mutex);
    const auto& a = m_atlases[atlas_id];
    if (!a.has_replacement || a.current_bc3.empty()) {
        return false;
    }
    out_bc3 = a.current_bc3;
    out_w = static_cast<u32>(a.width);
    out_h = static_cast<u32>(a.height);
    return true;
}

void GlyphManager::RebuildGlyphsAndAtlasesIfNeeded(bool force) {
    if (!m_atlases_loaded.load(std::memory_order_acquire)) {
        return;
    }
    const auto dev = m_active_device.load(std::memory_order_acquire);
    const auto kind = m_controller_kind.load(std::memory_order_acquire);
    const bool using_steam = (m_active_steam_handle != 0 && m_steam_glyph_valid[static_cast<size_t>(PromptButton::Cross)]);

    if (!force && dev == m_last_built_device && kind == m_last_built_controller &&
        using_steam == m_last_built_used_steam_input && m_config.keybindings == m_last_built_bindings) {
        return;
    }
    m_last_built_device = dev;
    m_last_built_controller = kind;
    m_last_built_used_steam_input = using_steam;
    m_last_built_bindings = m_config.keybindings;

    auto get_key = [&](const std::string& action, const std::string& fallback) -> std::string {
        auto it = m_config.keybindings.find(action);
        return (it != m_config.keybindings.end() && !it->second.empty()) ? it->second : fallback;
    };

    // For authentic DualShock 4 offline without Steam Input PNGs, keep original high-res PS4 atlas!
    const bool keep_native_ps4 = (dev == ActivePromptDevice::Controller &&
                                  kind == ControllerGlyphKind::PlayStation4 && !using_steam);

    if (keep_native_ps4) {
        for (auto& a : m_atlases) {
            a.has_replacement = false;
            a.current_bc3.clear();
        }
        m_generation.fetch_add(1, std::memory_order_release);
        LOG_INFO(Input, "[GlyphManager] Active prompts: Native PS4 atlas");
        return;
    }

    auto resolve_glyph = [&](PromptButton btn, int slot_w = 128, int slot_h = 128) -> GlyphImage {
        if (dev == ActivePromptDevice::KeyboardMouse) {
            const bool is_wide_slot = (slot_w > slot_h + 16);
            const int cw = is_wide_slot ? 192 : 128;
            const int ch = 128;
            switch (btn) {
            case PromptButton::Circle:   return RenderKeycapGlyph(get_key("circle", "b"), true, cw, ch);
            case PromptButton::Cross:    return RenderKeycapGlyph(get_key("cross", "n"), true, cw, ch);
            case PromptButton::Triangle: return RenderKeycapGlyph(get_key("triangle", "c"), true, cw, ch);
            case PromptButton::Square:   return RenderKeycapGlyph(get_key("square", "v"), true, cw, ch);
            case PromptButton::L1:       return RenderKeycapGlyph(get_key("l1", "q"), false, cw, ch);
            case PromptButton::R1:       return RenderKeycapGlyph(get_key("r1", "u"), false, cw, ch);
            case PromptButton::L2:       return RenderKeycapGlyph(get_key("l2", "e"), false, cw, ch);
            case PromptButton::R2:       return RenderKeycapGlyph(get_key("r2", "o"), false, cw, ch);
            case PromptButton::L3:       return RenderKeycapGlyph(get_key("l3", "x"), false, cw, ch);
            case PromptButton::R3:       return RenderKeycapGlyph(get_key("r3", "m"), false, cw, ch);
            case PromptButton::Options:  return RenderKeycapGlyph(get_key("options", "enter"), false, cw, ch);
            case PromptButton::Share:
            case PromptButton::TouchPad: return RenderKeycapGlyph(get_key("touchpad", "space"), false, cw, ch);
            case PromptButton::DPadNeutral:
                return RenderDPadKeycapGlyph(get_key("pad_up", "up"), get_key("pad_down", "down"),
                                             get_key("pad_left", "left"), get_key("pad_right", "right"), -1);
            case PromptButton::DPadUp:
                return RenderDPadKeycapGlyph(get_key("pad_up", "up"), get_key("pad_down", "down"),
                                             get_key("pad_left", "left"), get_key("pad_right", "right"), 0);
            case PromptButton::DPadRight:
                return RenderDPadKeycapGlyph(get_key("pad_up", "up"), get_key("pad_down", "down"),
                                             get_key("pad_left", "left"), get_key("pad_right", "right"), 1);
            case PromptButton::DPadDown:
                return RenderDPadKeycapGlyph(get_key("pad_up", "up"), get_key("pad_down", "down"),
                                             get_key("pad_left", "left"), get_key("pad_right", "right"), 2);
            case PromptButton::DPadLeft:
                return RenderDPadKeycapGlyph(get_key("pad_up", "up"), get_key("pad_down", "down"),
                                             get_key("pad_left", "left"), get_key("pad_right", "right"), 3);
            case PromptButton::DPadUpDown:
                return RenderDPadKeycapGlyph(get_key("pad_up", "up"), get_key("pad_down", "down"),
                                             get_key("pad_left", "left"), get_key("pad_right", "right"), 4);
            case PromptButton::DPadLeftRight:
                return RenderDPadKeycapGlyph(get_key("pad_up", "up"), get_key("pad_down", "down"),
                                             get_key("pad_left", "left"), get_key("pad_right", "right"), 5);
            default: break;
            }
        }
        const size_t idx = static_cast<size_t>(btn);
        if (m_steam_glyph_valid[idx]) {
            return m_steam_glyph_cache[idx];
        }
        return RenderControllerFallbackGlyph(kind, btn);
    };

    // Compose Atlas 0 (512x256: Circle, Cross, Triangle, Square, L1, R1, L2, R2, Options, Share, Touchpad, DPad U/D & L/R)
    {
        auto& a0 = m_atlases[0];
        if (!a0.original_rgba.rgba.empty()) {
            GlyphImage composed = a0.original_rgba;
            auto swap_slot = [&](int slot_idx, PromptButton btn) {
                const Rect& rc = kAtlas0Rects[slot_idx];
                ClearRect(composed, rc.x, rc.y, rc.w, rc.h);
                BlitCentered(composed, resolve_glyph(btn, rc.w, rc.h), rc.x, rc.y, rc.w, rc.h);
            };
            swap_slot(0, PromptButton::Circle);
            swap_slot(1, PromptButton::Cross);
            swap_slot(2, PromptButton::Triangle);
            swap_slot(3, PromptButton::Square);
            swap_slot(5, PromptButton::L1);
            swap_slot(6, PromptButton::R1);
            swap_slot(7, PromptButton::L2);
            swap_slot(8, PromptButton::R2);
            swap_slot(10, PromptButton::Options);
            swap_slot(11, PromptButton::Share);
            swap_slot(13, PromptButton::TouchPad);
            if (dev == ActivePromptDevice::KeyboardMouse) {
                swap_slot(4, PromptButton::DPadUpDown);
                swap_slot(9, PromptButton::DPadLeftRight);
            }
            EncodeBC3(composed, a0.current_bc3);
            a0.has_replacement = true;
        }
    }

    // Compose Atlas 1 (512x512: R3 badge only, preserve stick tilt animations)
    {
        auto& a1 = m_atlases[1];
        if (!a1.original_rgba.rgba.empty()) {
            GlyphImage composed = a1.original_rgba;
            ClearRect(composed, kAtlas1R3Rect.x, kAtlas1R3Rect.y, kAtlas1R3Rect.w, kAtlas1R3Rect.h);
            BlitCentered(composed, resolve_glyph(PromptButton::R3, kAtlas1R3Rect.w, kAtlas1R3Rect.h),
                         kAtlas1R3Rect.x, kAtlas1R3Rect.y, kAtlas1R3Rect.w, kAtlas1R3Rect.h);
            EncodeBC3(composed, a1.current_bc3);
            a1.has_replacement = true;
        }
    }

    // Compose Atlas 2 (512x128: 5 D-Pad highlight variants)
    {
        auto& a2 = m_atlases[2];
        if (!a2.original_rgba.rgba.empty()) {
            GlyphImage composed = a2.original_rgba;
            const PromptButton dpad_btns[5] = {
                PromptButton::DPadNeutral,
                PromptButton::DPadUp,
                PromptButton::DPadRight,
                PromptButton::DPadDown,
                PromptButton::DPadLeft,
            };
            const int xs[5] = {0, 102, 204, 307, 409};
            const int ws[5] = {102, 102, 103, 102, 103};
            if (dev == ActivePromptDevice::KeyboardMouse) {
                for (int i = 0; i < 5; ++i) {
                    ClearRect(composed, xs[i], 0, ws[i], 128);
                    BlitCentered(composed, resolve_glyph(dpad_btns[i]), xs[i] + 2, 12, ws[i] - 4, 104);
                }
                EncodeBC3(composed, a2.current_bc3);
                a2.has_replacement = true;
            } else {
                a2.has_replacement = false;
                a2.current_bc3.clear();
            }
        }
    }

    m_generation.fetch_add(1, std::memory_order_release);
    LOG_INFO(Input, "[GlyphManager] Rebuilt button prompt atlases (device={}, controllerKind={}, steamInput={}, gen={})",
             dev == ActivePromptDevice::KeyboardMouse ? "KeyboardMouse" : "Controller",
             static_cast<int>(kind), using_steam, m_generation.load(std::memory_order_relaxed));
}

} // namespace Input
