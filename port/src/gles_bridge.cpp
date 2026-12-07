#include "gles_bridge.h"

#include <windows.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/eglext_angle.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <GLES3/gl3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

#include "rg_etc1.h"

namespace {

constexpr GLenum kGlTextureMaxAnisotropyExt = 0x84FE;
constexpr GLenum kGlMaxTextureMaxAnisotropyExt = 0x84FF;
constexpr GLenum kGlRgbS3tcDxt1Ext = 0x83F0;
constexpr GLenum kGlRgbaS3tcDxt1Ext = 0x83F1;
constexpr GLenum kGlRgbaS3tcDxt3Ext = 0x83F2;
constexpr GLenum kGlRgbaS3tcDxt5Ext = 0x83F3;
constexpr GLenum kGlRgbPvrtc4BppImg = 0x8C00;
constexpr GLenum kGlRgbPvrtc2BppImg = 0x8C01;
constexpr GLenum kGlRgbaPvrtc4BppImg = 0x8C02;
constexpr GLenum kGlRgbaPvrtc2BppImg = 0x8C03;
constexpr GLenum kGlAtcRgbAmd = 0x8C92;
constexpr GLenum kGlAtcRgbaExplicitAmd = 0x8C93;
constexpr GLenum kGlAtcRgbaInterpolatedAmd = 0x87EE;
constexpr GLenum kGlEtc1Rgb8Oes = 0x8D64;

inline bool IsAtcFormat(GLenum fmt) {
    return fmt == kGlAtcRgbAmd || fmt == kGlAtcRgbaExplicitAmd || fmt == kGlAtcRgbaInterpolatedAmd;
}
inline bool IsDxtFormat(GLenum fmt) {
    return fmt == kGlRgbS3tcDxt1Ext || fmt == kGlRgbaS3tcDxt1Ext ||
           fmt == kGlRgbaS3tcDxt3Ext || fmt == kGlRgbaS3tcDxt5Ext;
}
inline bool IsPvrtcFormat(GLenum fmt) {
    return fmt == kGlRgbPvrtc4BppImg || fmt == kGlRgbPvrtc2BppImg ||
           fmt == kGlRgbaPvrtc4BppImg || fmt == kGlRgbaPvrtc2BppImg;
}
inline uint32_t ReadU32Le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
inline uint8_t Expand5To8(int v) { return static_cast<uint8_t>((v << 3) | (v >> 2)); }
inline uint8_t Expand6To8(int v) { return static_cast<uint8_t>((v << 2) | (v >> 4)); }
inline uint8_t Expand4To5(int v) { return static_cast<uint8_t>((v << 1) | (v >> 3)); }

inline uint8_t ClampU8(int v) {
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

inline uint32_t PackRgba32(uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    return (r & 0xFFu) | ((g & 0xFFu) << 8) | ((b & 0xFFu) << 16) | ((a & 0xFFu) << 24);
}

inline uint32_t PackRgb24(uint32_t r, uint32_t g, uint32_t b) {
    return (r & 0xFFu) | ((g & 0xFFu) << 8) | ((b & 0xFFu) << 16);
}

// Exact integer division helpers for bounded inputs (verified bit-identical across full range).
inline uint32_t Div3Exact(uint32_t x) { return (x * 21846u) >> 16; } // exact for x in 0..766
inline uint32_t Div5Exact(uint32_t x) { return (x * 13108u) >> 16; } // exact for x in 0..1275
inline uint32_t Div7Exact(uint32_t x) { return (x * 9363u) >> 16; }  // exact for x in 0..1785

inline void BuildDxtPalette(const uint8_t* blk, bool four_color_only, bool punch_through_alpha, uint32_t pal[4]) {
    const uint16_t c0 = static_cast<uint16_t>(blk[0] | (blk[1] << 8));
    const uint16_t c1 = static_cast<uint16_t>(blk[2] | (blk[3] << 8));

    const uint32_t r0 = Expand5To8((c0 >> 11) & 0x1F);
    const uint32_t g0 = Expand6To8((c0 >> 5) & 0x3F);
    const uint32_t b0 = Expand5To8(c0 & 0x1F);
    const uint32_t r1 = Expand5To8((c1 >> 11) & 0x1F);
    const uint32_t g1 = Expand6To8((c1 >> 5) & 0x3F);
    const uint32_t b1 = Expand5To8(c1 & 0x1F);

    pal[0] = PackRgba32(r0, g0, b0, 255);
    pal[1] = PackRgba32(r1, g1, b1, 255);
    if (four_color_only || c0 > c1) {
        pal[2] = PackRgba32(Div3Exact(2 * r0 + r1 + 1), Div3Exact(2 * g0 + g1 + 1), Div3Exact(2 * b0 + b1 + 1), 255);
        pal[3] = PackRgba32(Div3Exact(r0 + 2 * r1 + 1), Div3Exact(g0 + 2 * g1 + 1), Div3Exact(b0 + 2 * b1 + 1), 255);
    } else {
        pal[2] = PackRgba32((r0 + r1) >> 1, (g0 + g1) >> 1, (b0 + b1) >> 1, 255);
        pal[3] = punch_through_alpha ? 0u : 0xFF000000u;
    }
}

inline void BuildDxtPaletteNoAlpha(const uint8_t* blk, uint32_t pal[4]) {
    const uint16_t c0 = static_cast<uint16_t>(blk[0] | (blk[1] << 8));
    const uint16_t c1 = static_cast<uint16_t>(blk[2] | (blk[3] << 8));

    const uint32_t r0 = Expand5To8((c0 >> 11) & 0x1F);
    const uint32_t g0 = Expand6To8((c0 >> 5) & 0x3F);
    const uint32_t b0 = Expand5To8(c0 & 0x1F);
    const uint32_t r1 = Expand5To8((c1 >> 11) & 0x1F);
    const uint32_t g1 = Expand6To8((c1 >> 5) & 0x3F);
    const uint32_t b1 = Expand5To8(c1 & 0x1F);

    pal[0] = PackRgb24(r0, g0, b0);
    pal[1] = PackRgb24(r1, g1, b1);
    pal[2] = PackRgb24(Div3Exact(2 * r0 + r1 + 1), Div3Exact(2 * g0 + g1 + 1), Div3Exact(2 * b0 + b1 + 1));
    pal[3] = PackRgb24(Div3Exact(r0 + 2 * r1 + 1), Div3Exact(g0 + 2 * g1 + 1), Div3Exact(b0 + 2 * b1 + 1));
}

struct PvrtcColor {
    uint8_t r, g, b, a;
};

uint32_t PvrtcTwiddleUV(uint32_t x_size, uint32_t y_size, uint32_t x_pos, uint32_t y_pos) {
    uint32_t min_dim = x_size;
    uint32_t max_val = y_pos;
    if (y_size < x_size) {
        min_dim = y_size;
        max_val = x_pos;
    }
    uint32_t twiddled = 0;
    uint32_t src_bit = 1;
    uint32_t dst_bit = 1;
    uint32_t shift_count = 0;
    while (src_bit < min_dim) {
        if (y_pos & src_bit) twiddled |= dst_bit;
        if (x_pos & src_bit) twiddled |= (dst_bit << 1);
        src_bit <<= 1;
        dst_bit <<= 2;
        ++shift_count;
    }
    max_val >>= shift_count;
    twiddled |= (max_val << (2u * shift_count));
    return twiddled;
}

PvrtcColor PvrtcUnpackColorA(uint32_t cd) {
    if (cd & 0x8000u) {
        int r5 = static_cast<int>((cd >> 10) & 0x1Fu);
        int g5 = static_cast<int>((cd >> 5) & 0x1Fu);
        int b4 = static_cast<int>((cd >> 1) & 0x0Fu);
        int b5 = Expand4To5(b4);
        return {Expand5To8(r5), Expand5To8(g5), Expand5To8(b5), 255};
    }
    int a3 = static_cast<int>((cd >> 12) & 0x07u);
    int r4 = static_cast<int>((cd >> 8) & 0x0Fu);
    int g4 = static_cast<int>((cd >> 4) & 0x0Fu);
    int b3 = static_cast<int>((cd >> 1) & 0x07u);
    int a4 = a3 << 1;
    int b5 = (b3 << 2) | (b3 >> 1);
    return {
        Expand5To8(Expand4To5(r4)),
        Expand5To8(Expand4To5(g4)),
        Expand5To8(b5),
        static_cast<uint8_t>((a4 << 4) | a4)
    };
}

PvrtcColor PvrtcUnpackColorB(uint32_t cd) {
    if (cd & 0x80000000u) {
        int r5 = static_cast<int>((cd >> 26) & 0x1Fu);
        int g5 = static_cast<int>((cd >> 21) & 0x1Fu);
        int b5 = static_cast<int>((cd >> 16) & 0x1Fu);
        return {Expand5To8(r5), Expand5To8(g5), Expand5To8(b5), 255};
    }
    int a3 = static_cast<int>((cd >> 28) & 0x07u);
    int r4 = static_cast<int>((cd >> 24) & 0x0Fu);
    int g4 = static_cast<int>((cd >> 20) & 0x0Fu);
    int b4 = static_cast<int>((cd >> 16) & 0x0Fu);
    int a4 = a3 << 1;
    return {
        Expand5To8(Expand4To5(r4)),
        Expand5To8(Expand4To5(g4)),
        Expand5To8(Expand4To5(b4)),
        static_cast<uint8_t>((a4 << 4) | a4)
    };
}

bool DecodePvrtc1ToRgba(GLenum fmt, int w, int h, const uint8_t* src, int image_size, std::vector<uint8_t>& out_rgba) {
    if (!src || w <= 0 || h <= 0) return false;
    const bool is_2bpp = (fmt == kGlRgbPvrtc2BppImg || fmt == kGlRgbaPvrtc2BppImg);
    const bool force_opaque = (fmt == kGlRgbPvrtc4BppImg || fmt == kGlRgbPvrtc2BppImg);
    const int blk_w = is_2bpp ? 8 : 4;
    const int blk_h = 4;
    const int min_w = is_2bpp ? 16 : 8;
    const int min_h = 8;

    const int eff_w = std::max(w, min_w);
    const int eff_h = std::max(h, min_h);
    const int num_x = std::max(2, (eff_w + blk_w - 1) / blk_w);
    const int num_y = std::max(2, (eff_h + blk_h - 1) / blk_h);
    const size_t total_blocks = static_cast<size_t>(num_x) * static_cast<size_t>(num_y);
    if (image_size < static_cast<int>(total_blocks * 8)) return false;

    const int grid_w = num_x * blk_w;
    const int grid_h = num_y * blk_h;

    std::vector<PvrtcColor> col_a(total_blocks);
    std::vector<PvrtcColor> col_b(total_blocks);
    std::vector<uint8_t> mod_w(static_cast<size_t>(grid_w) * grid_h, 0);
    std::vector<uint8_t> mod_flag(static_cast<size_t>(grid_w) * grid_h, 0);
    // mod_flag: 0=direct, 1=punch-through(alpha=0), 2=avg4(2bpp checker), 3=avgH(2bpp), 4=avgV(2bpp)

    static constexpr uint8_t kStd4[4] = {0, 3, 5, 8};
    static constexpr uint8_t kPunch4[4] = {0, 4, 4, 8};

    for (int by = 0; by < num_y; ++by) {
        for (int bx = 0; bx < num_x; ++bx) {
            const uint32_t tw = PvrtcTwiddleUV(static_cast<uint32_t>(num_x), static_cast<uint32_t>(num_y),
                                               static_cast<uint32_t>(bx), static_cast<uint32_t>(by));
            if (tw >= total_blocks) return false;
            const uint8_t* pkt = src + static_cast<size_t>(tw) * 8;
            const uint32_t mod_bits = ReadU32Le(pkt);
            const uint32_t col_bits = ReadU32Le(pkt + 4);
            const size_t bidx = static_cast<size_t>(by) * num_x + bx;
            col_a[bidx] = PvrtcUnpackColorA(col_bits);
            col_b[bidx] = PvrtcUnpackColorB(col_bits);
            const uint32_t mode = col_bits & 1u;

            if (!is_2bpp) {
                uint32_t mb = mod_bits;
                for (int py = 0; py < 4; ++py) {
                    const size_t row_off = static_cast<size_t>(by * 4 + py) * grid_w + bx * 4;
                    for (int px = 0; px < 4; ++px) {
                        const uint32_t code = mb & 3u;
                        mb >>= 2;
                        if (mode == 0) {
                            mod_w[row_off + px] = kStd4[code];
                        } else {
                            mod_w[row_off + px] = kPunch4[code];
                            if (code == 2) mod_flag[row_off + px] = 1;
                        }
                    }
                }
            } else if (mode == 0) {
                uint32_t mb = mod_bits;
                for (int py = 0; py < 4; ++py) {
                    const size_t row_off = static_cast<size_t>(by * 4 + py) * grid_w + bx * 8;
                    for (int px = 0; px < 8; ++px) {
                        mod_w[row_off + px] = (mb & 1u) ? 8 : 0;
                        mb >>= 1;
                    }
                }
            } else {
                const bool hv_mode = (mod_bits & 1u) != 0;
                const bool vert_mode = (mod_bits & (1u << 20)) != 0;
                const uint8_t odd_flag = hv_mode ? (vert_mode ? 4 : 3) : 2;
                uint32_t mb = mod_bits;
                for (int py = 0; py < 4; ++py) {
                    const size_t row_off = static_cast<size_t>(by * 4 + py) * grid_w + bx * 8;
                    for (int px = 0; px < 8; ++px) {
                        if (((px ^ py) & 1) == 0) {
                            const uint32_t code = mb & 3u;
                            mb >>= 2;
                            if (px == 0 && py == 0) {
                                mod_w[row_off + px] = (code & 2u) ? 8 : 0;
                            } else if (hv_mode && px == 4 && py == 2) {
                                mod_w[row_off + px] = (code & 2u) ? 8 : 0;
                            } else {
                                mod_w[row_off + px] = kStd4[code];
                            }
                        } else {
                            mod_flag[row_off + px] = odd_flag;
                        }
                    }
                }
            }
        }
    }

    auto floor_div = [](int a, int b) -> int {
        int q = a / b;
        int r = a % b;
        if (r < 0) --q;
        return q;
    };
    auto wrap = [](int v, int m) -> int {
        int r = v % m;
        return r < 0 ? r + m : r;
    };

    const int half_w = blk_w / 2;
    const int half_h = blk_h / 2;
    const int area_shift = is_2bpp ? 5 : 4;

    out_rgba.resize(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        const int y_adj = y - half_h;
        const int by0 = wrap(floor_div(y_adj, blk_h), num_y);
        const int by1 = (by0 + 1) % num_y;
        const int wy = y_adj - floor_div(y_adj, blk_h) * blk_h;
        const int inv_wy = blk_h - wy;

        for (int x = 0; x < w; ++x) {
            const int x_adj = x - half_w;
            const int bx0 = wrap(floor_div(x_adj, blk_w), num_x);
            const int bx1 = (bx0 + 1) % num_x;
            const int wx = x_adj - floor_div(x_adj, blk_w) * blk_w;
            const int inv_wx = blk_w - wx;

            const int w00 = inv_wx * inv_wy;
            const int w10 = wx * inv_wy;
            const int w01 = inv_wx * wy;
            const int w11 = wx * wy;

            const size_t i00 = static_cast<size_t>(by0) * num_x + bx0;
            const size_t i10 = static_cast<size_t>(by0) * num_x + bx1;
            const size_t i01 = static_cast<size_t>(by1) * num_x + bx0;
            const size_t i11 = static_cast<size_t>(by1) * num_x + bx1;

            auto interp = [&](const std::vector<PvrtcColor>& tbl, int& r, int& g, int& b, int& a) {
                r = (tbl[i00].r * w00 + tbl[i10].r * w10 + tbl[i01].r * w01 + tbl[i11].r * w11) >> area_shift;
                g = (tbl[i00].g * w00 + tbl[i10].g * w10 + tbl[i01].g * w01 + tbl[i11].g * w11) >> area_shift;
                b = (tbl[i00].b * w00 + tbl[i10].b * w10 + tbl[i01].b * w01 + tbl[i11].b * w11) >> area_shift;
                a = (tbl[i00].a * w00 + tbl[i10].a * w10 + tbl[i01].a * w01 + tbl[i11].a * w11) >> area_shift;
            };

            int ar, ag, ab, aa, br, bg, bb, ba;
            interp(col_a, ar, ag, ab, aa);
            interp(col_b, br, bg, bb, ba);

            const size_t pidx = static_cast<size_t>(y) * grid_w + x;
            const uint8_t fl = mod_flag[pidx];
            int mw = mod_w[pidx];
            if (fl >= 2) {
                const int xl = wrap(x - 1, grid_w);
                const int xr = wrap(x + 1, grid_w);
                const int yu = wrap(y - 1, grid_h);
                const int yd = wrap(y + 1, grid_h);
                const int wl = mod_w[static_cast<size_t>(y) * grid_w + xl];
                const int wr = mod_w[static_cast<size_t>(y) * grid_w + xr];
                const int wu = mod_w[static_cast<size_t>(yu) * grid_w + x];
                const int wd = mod_w[static_cast<size_t>(yd) * grid_w + x];
                if (fl == 2)      mw = (wl + wr + wu + wd + 2) / 4;
                else if (fl == 3) mw = (wl + wr + 1) / 2;
                else              mw = (wu + wd + 1) / 2;
            }

            const int inv_m = 8 - mw;
            uint8_t* dst = out_rgba.data() + (static_cast<size_t>(y) * w + x) * 4;
            dst[0] = static_cast<uint8_t>((ar * inv_m + br * mw) / 8);
            dst[1] = static_cast<uint8_t>((ag * inv_m + bg * mw) / 8);
            dst[2] = static_cast<uint8_t>((ab * inv_m + bb * mw) / 8);
            if (force_opaque) {
                dst[3] = 255;
            } else if (fl == 1) {
                dst[3] = 0;
            } else {
                dst[3] = static_cast<uint8_t>((aa * inv_m + ba * mw) / 8);
            }
        }
    }
    return true;
}

static constexpr uint32_t kAlpha4To32[16] = {
    0x00000000u, 0x11000000u, 0x22000000u, 0x33000000u,
    0x44000000u, 0x55000000u, 0x66000000u, 0x77000000u,
    0x88000000u, 0x99000000u, 0xAA000000u, 0xBB000000u,
    0xCC000000u, 0xDD000000u, 0xEE000000u, 0xFF000000u,
};

inline void BuildAtcPalette(const uint8_t* blk, uint32_t alpha_mask, uint32_t pal[4]) {
    const uint16_t c0 = static_cast<uint16_t>(blk[0] | (blk[1] << 8));
    const uint16_t c1 = static_cast<uint16_t>(blk[2] | (blk[3] << 8));

    const int r0 = Expand5To8((c0 >> 10) & 0x1F);
    const int g0 = Expand5To8((c0 >> 5)  & 0x1F);
    const int b0 = Expand5To8(c0 & 0x1F);

    const int r1 = Expand5To8((c1 >> 11) & 0x1F);
    const int g1 = Expand6To8((c1 >> 5)  & 0x3F);
    const int b1 = Expand5To8(c1 & 0x1F);

    if ((c0 & 0x8000u) == 0) {
        pal[0] = PackRgb24(static_cast<uint32_t>(r0), static_cast<uint32_t>(g0), static_cast<uint32_t>(b0)) | alpha_mask;
        pal[1] = PackRgb24(static_cast<uint32_t>((5 * r0 + 3 * r1) >> 3),
                           static_cast<uint32_t>((5 * g0 + 3 * g1) >> 3),
                           static_cast<uint32_t>((5 * b0 + 3 * b1) >> 3)) | alpha_mask;
        pal[2] = PackRgb24(static_cast<uint32_t>((3 * r0 + 5 * r1) >> 3),
                           static_cast<uint32_t>((3 * g0 + 5 * g1) >> 3),
                           static_cast<uint32_t>((3 * b0 + 5 * b1) >> 3)) | alpha_mask;
        pal[3] = PackRgb24(static_cast<uint32_t>(r1), static_cast<uint32_t>(g1), static_cast<uint32_t>(b1)) | alpha_mask;
    } else {
        pal[0] = alpha_mask;
        pal[1] = PackRgb24(ClampU8(r0 - (r1 >> 2)),
                           ClampU8(g0 - (g1 >> 2)),
                           ClampU8(b0 - (b1 >> 2))) | alpha_mask;
        pal[2] = PackRgb24(static_cast<uint32_t>(r0), static_cast<uint32_t>(g0), static_cast<uint32_t>(b0)) | alpha_mask;
        pal[3] = PackRgb24(static_cast<uint32_t>(r1), static_cast<uint32_t>(g1), static_cast<uint32_t>(b1)) | alpha_mask;
    }
}

inline void BuildInterpAlphaPalette(const uint8_t* blk, uint32_t apal[8]) {
    const uint32_t a0 = blk[0];
    const uint32_t a1 = blk[1];
    apal[0] = a0 << 24;
    apal[1] = a1 << 24;
    if (a0 > a1) {
        apal[2] = Div7Exact(6u * a0 + 1u * a1) << 24;
        apal[3] = Div7Exact(5u * a0 + 2u * a1) << 24;
        apal[4] = Div7Exact(4u * a0 + 3u * a1) << 24;
        apal[5] = Div7Exact(3u * a0 + 4u * a1) << 24;
        apal[6] = Div7Exact(2u * a0 + 5u * a1) << 24;
        apal[7] = Div7Exact(1u * a0 + 6u * a1) << 24;
    } else {
        apal[2] = Div5Exact(4u * a0 + 1u * a1) << 24;
        apal[3] = Div5Exact(3u * a0 + 2u * a1) << 24;
        apal[4] = Div5Exact(2u * a0 + 3u * a1) << 24;
        apal[5] = Div5Exact(1u * a0 + 4u * a1) << 24;
        apal[6] = 0u;
        apal[7] = 0xFF000000u;
    }
}

inline uint64_t ReadU48Le(const uint8_t* p) {
    uint64_t v = 0;
    std::memcpy(&v, p, 6);
    return v;
}

inline void StoreBlock4x4Clipped(uint32_t* base, int w, int h, int bx, int by, const uint32_t pix[16]) {
    const int x0 = bx * 4;
    const int y0 = by * 4;
    const int max_py = std::min(4, h - y0);
    const int max_px = std::min(4, w - x0);
    for (int py = 0; py < max_py; ++py) {
        uint32_t* row = base + static_cast<size_t>(y0 + py) * w + x0;
        const uint32_t* src_row = pix + py * 4;
        for (int px = 0; px < max_px; ++px) {
            row[px] = src_row[px];
        }
    }
}

bool DecodeCompressedToRgba(GLenum fmt, int w, int h, const uint8_t* src, int image_size, std::vector<uint8_t>& out_rgba) {
    if (!src || w <= 0 || h <= 0) return false;
    if (IsPvrtcFormat(fmt)) {
        return DecodePvrtc1ToRgba(fmt, w, h, src, image_size, out_rgba);
    }
    if (!IsAtcFormat(fmt) && !IsDxtFormat(fmt) && fmt != kGlEtc1Rgb8Oes) {
        return false;
    }

    const int bw = (w + 3) / 4;
    const int bh = (h + 3) / 4;
    const size_t blk_bytes = (fmt == kGlAtcRgbAmd || fmt == kGlEtc1Rgb8Oes ||
                              fmt == kGlRgbS3tcDxt1Ext || fmt == kGlRgbaS3tcDxt1Ext) ? 8 : 16;
    if (image_size < static_cast<int>(static_cast<size_t>(bw) * bh * blk_bytes)) return false;

    out_rgba.resize(static_cast<size_t>(w) * h * 4);
    auto* dst32 = reinterpret_cast<uint32_t*>(out_rgba.data());
    const int full_bw = w >> 2;
    const int full_bh = h >> 2;
    const size_t stride = static_cast<size_t>(w);

    if (fmt == kGlAtcRgbAmd) {
        for (int by = 0; by < bh; ++by) {
            const uint8_t* blk_row = src + static_cast<size_t>(by) * bw * 8;
            if (by < full_bh) {
                uint32_t* r0 = dst32 + static_cast<size_t>(by * 4) * stride;
                uint32_t* r1 = r0 + stride;
                uint32_t* r2 = r1 + stride;
                uint32_t* r3 = r2 + stride;
                for (int bx = 0; bx < full_bw; ++bx) {
                    const uint8_t* blk = blk_row + static_cast<size_t>(bx) * 8;
                    uint32_t pal[4];
                    BuildAtcPalette(blk, 0xFF000000u, pal);
                    uint32_t idx = ReadU32Le(blk + 4);
                    const int x0 = bx * 4;
                    r0[x0 + 0] = pal[idx & 3u]; idx >>= 2;
                    r0[x0 + 1] = pal[idx & 3u]; idx >>= 2;
                    r0[x0 + 2] = pal[idx & 3u]; idx >>= 2;
                    r0[x0 + 3] = pal[idx & 3u]; idx >>= 2;
                    r1[x0 + 0] = pal[idx & 3u]; idx >>= 2;
                    r1[x0 + 1] = pal[idx & 3u]; idx >>= 2;
                    r1[x0 + 2] = pal[idx & 3u]; idx >>= 2;
                    r1[x0 + 3] = pal[idx & 3u]; idx >>= 2;
                    r2[x0 + 0] = pal[idx & 3u]; idx >>= 2;
                    r2[x0 + 1] = pal[idx & 3u]; idx >>= 2;
                    r2[x0 + 2] = pal[idx & 3u]; idx >>= 2;
                    r2[x0 + 3] = pal[idx & 3u]; idx >>= 2;
                    r3[x0 + 0] = pal[idx & 3u]; idx >>= 2;
                    r3[x0 + 1] = pal[idx & 3u]; idx >>= 2;
                    r3[x0 + 2] = pal[idx & 3u]; idx >>= 2;
                    r3[x0 + 3] = pal[idx & 3u];
                }
            }
            for (int bx = (by < full_bh ? full_bw : 0); bx < bw; ++bx) {
                const uint8_t* blk = blk_row + static_cast<size_t>(bx) * 8;
                uint32_t pal[4];
                BuildAtcPalette(blk, 0xFF000000u, pal);
                uint32_t idx = ReadU32Le(blk + 4);
                uint32_t pix[16];
                for (int i = 0; i < 16; ++i) { pix[i] = pal[idx & 3u]; idx >>= 2; }
                StoreBlock4x4Clipped(dst32, w, h, bx, by, pix);
            }
        }
        return true;
    }

    if (fmt == kGlAtcRgbaExplicitAmd) {
        for (int by = 0; by < bh; ++by) {
            const uint8_t* blk_row = src + static_cast<size_t>(by) * bw * 16;
            if (by < full_bh) {
                uint32_t* r0 = dst32 + static_cast<size_t>(by * 4) * stride;
                uint32_t* r1 = r0 + stride;
                uint32_t* r2 = r1 + stride;
                uint32_t* r3 = r2 + stride;
                for (int bx = 0; bx < full_bw; ++bx) {
                    const uint8_t* blk = blk_row + static_cast<size_t>(bx) * 16;
                    uint64_t abits = 0;
                    std::memcpy(&abits, blk, 8);
                    uint32_t pal[4];
                    BuildAtcPalette(blk + 8, 0u, pal);
                    uint32_t idx = ReadU32Le(blk + 12);
                    const int x0 = bx * 4;
                    r0[x0 + 0] = pal[idx & 3u] | kAlpha4To32[abits & 0xFu]; idx >>= 2; abits >>= 4;
                    r0[x0 + 1] = pal[idx & 3u] | kAlpha4To32[abits & 0xFu]; idx >>= 2; abits >>= 4;
                    r0[x0 + 2] = pal[idx & 3u] | kAlpha4To32[abits & 0xFu]; idx >>= 2; abits >>= 4;
                    r0[x0 + 3] = pal[idx & 3u] | kAlpha4To32[abits & 0xFu]; idx >>= 2; abits >>= 4;
                    r1[x0 + 0] = pal[idx & 3u] | kAlpha4To32[abits & 0xFu]; idx >>= 2; abits >>= 4;
                    r1[x0 + 1] = pal[idx & 3u] | kAlpha4To32[abits & 0xFu]; idx >>= 2; abits >>= 4;
                    r1[x0 + 2] = pal[idx & 3u] | kAlpha4To32[abits & 0xFu]; idx >>= 2; abits >>= 4;
                    r1[x0 + 3] = pal[idx & 3u] | kAlpha4To32[abits & 0xFu]; idx >>= 2; abits >>= 4;
                    r2[x0 + 0] = pal[idx & 3u] | kAlpha4To32[abits & 0xFu]; idx >>= 2; abits >>= 4;
                    r2[x0 + 1] = pal[idx & 3u] | kAlpha4To32[abits & 0xFu]; idx >>= 2; abits >>= 4;
                    r2[x0 + 2] = pal[idx & 3u] | kAlpha4To32[abits & 0xFu]; idx >>= 2; abits >>= 4;
                    r2[x0 + 3] = pal[idx & 3u] | kAlpha4To32[abits & 0xFu]; idx >>= 2; abits >>= 4;
                    r3[x0 + 0] = pal[idx & 3u] | kAlpha4To32[abits & 0xFu]; idx >>= 2; abits >>= 4;
                    r3[x0 + 1] = pal[idx & 3u] | kAlpha4To32[abits & 0xFu]; idx >>= 2; abits >>= 4;
                    r3[x0 + 2] = pal[idx & 3u] | kAlpha4To32[abits & 0xFu]; idx >>= 2; abits >>= 4;
                    r3[x0 + 3] = pal[idx & 3u] | kAlpha4To32[abits & 0xFu];
                }
            }
            for (int bx = (by < full_bh ? full_bw : 0); bx < bw; ++bx) {
                const uint8_t* blk = blk_row + static_cast<size_t>(bx) * 16;
                uint64_t abits = 0;
                std::memcpy(&abits, blk, 8);
                uint32_t pal[4];
                BuildAtcPalette(blk + 8, 0u, pal);
                uint32_t idx = ReadU32Le(blk + 12);
                uint32_t pix[16];
                for (int i = 0; i < 16; ++i) {
                    pix[i] = pal[idx & 3u] | kAlpha4To32[abits & 0xFu];
                    idx >>= 2;
                    abits >>= 4;
                }
                StoreBlock4x4Clipped(dst32, w, h, bx, by, pix);
            }
        }
        return true;
    }

    if (fmt == kGlAtcRgbaInterpolatedAmd) {
        for (int by = 0; by < bh; ++by) {
            const uint8_t* blk_row = src + static_cast<size_t>(by) * bw * 16;
            if (by < full_bh) {
                uint32_t* r0 = dst32 + static_cast<size_t>(by * 4) * stride;
                uint32_t* r1 = r0 + stride;
                uint32_t* r2 = r1 + stride;
                uint32_t* r3 = r2 + stride;
                for (int bx = 0; bx < full_bw; ++bx) {
                    const uint8_t* blk = blk_row + static_cast<size_t>(bx) * 16;
                    uint32_t apal[8];
                    BuildInterpAlphaPalette(blk, apal);
                    uint64_t abits = ReadU48Le(blk + 2);
                    uint32_t pal[4];
                    BuildAtcPalette(blk + 8, 0u, pal);
                    uint32_t idx = ReadU32Le(blk + 12);
                    const int x0 = bx * 4;
                    r0[x0 + 0] = pal[idx & 3u] | apal[abits & 7u]; idx >>= 2; abits >>= 3;
                    r0[x0 + 1] = pal[idx & 3u] | apal[abits & 7u]; idx >>= 2; abits >>= 3;
                    r0[x0 + 2] = pal[idx & 3u] | apal[abits & 7u]; idx >>= 2; abits >>= 3;
                    r0[x0 + 3] = pal[idx & 3u] | apal[abits & 7u]; idx >>= 2; abits >>= 3;
                    r1[x0 + 0] = pal[idx & 3u] | apal[abits & 7u]; idx >>= 2; abits >>= 3;
                    r1[x0 + 1] = pal[idx & 3u] | apal[abits & 7u]; idx >>= 2; abits >>= 3;
                    r1[x0 + 2] = pal[idx & 3u] | apal[abits & 7u]; idx >>= 2; abits >>= 3;
                    r1[x0 + 3] = pal[idx & 3u] | apal[abits & 7u]; idx >>= 2; abits >>= 3;
                    r2[x0 + 0] = pal[idx & 3u] | apal[abits & 7u]; idx >>= 2; abits >>= 3;
                    r2[x0 + 1] = pal[idx & 3u] | apal[abits & 7u]; idx >>= 2; abits >>= 3;
                    r2[x0 + 2] = pal[idx & 3u] | apal[abits & 7u]; idx >>= 2; abits >>= 3;
                    r2[x0 + 3] = pal[idx & 3u] | apal[abits & 7u]; idx >>= 2; abits >>= 3;
                    r3[x0 + 0] = pal[idx & 3u] | apal[abits & 7u]; idx >>= 2; abits >>= 3;
                    r3[x0 + 1] = pal[idx & 3u] | apal[abits & 7u]; idx >>= 2; abits >>= 3;
                    r3[x0 + 2] = pal[idx & 3u] | apal[abits & 7u]; idx >>= 2; abits >>= 3;
                    r3[x0 + 3] = pal[idx & 3u] | apal[abits & 7u];
                }
            }
            for (int bx = (by < full_bh ? full_bw : 0); bx < bw; ++bx) {
                const uint8_t* blk = blk_row + static_cast<size_t>(bx) * 16;
                uint32_t apal[8];
                BuildInterpAlphaPalette(blk, apal);
                uint64_t abits = ReadU48Le(blk + 2);
                uint32_t pal[4];
                BuildAtcPalette(blk + 8, 0u, pal);
                uint32_t idx = ReadU32Le(blk + 12);
                uint32_t pix[16];
                for (int i = 0; i < 16; ++i) {
                    pix[i] = pal[idx & 3u] | apal[abits & 7u];
                    idx >>= 2;
                    abits >>= 3;
                }
                StoreBlock4x4Clipped(dst32, w, h, bx, by, pix);
            }
        }
        return true;
    }

    if (fmt == kGlEtc1Rgb8Oes) {
        for (int by = 0; by < bh; ++by) {
            const uint8_t* blk_row = src + static_cast<size_t>(by) * bw * 8;
            for (int bx = 0; bx < bw; ++bx) {
                const uint8_t* blk = blk_row + static_cast<size_t>(bx) * 8;
                uint32_t pixels[16];
                rg_etc1::unpack_etc1_block(blk, pixels, false);
                for (int i = 0; i < 16; ++i) pixels[i] |= 0xFF000000u;
                if (by < full_bh && bx < full_bw) {
                    uint32_t* r0 = dst32 + static_cast<size_t>(by * 4) * stride + bx * 4;
                    std::memcpy(r0,              pixels + 0,  16);
                    std::memcpy(r0 + stride,     pixels + 4,  16);
                    std::memcpy(r0 + stride * 2, pixels + 8,  16);
                    std::memcpy(r0 + stride * 3, pixels + 12, 16);
                } else {
                    StoreBlock4x4Clipped(dst32, w, h, bx, by, pixels);
                }
            }
        }
        return true;
    }

    // DXT1 / DXT3 / DXT5
    const bool is_dxt1 = (fmt == kGlRgbS3tcDxt1Ext || fmt == kGlRgbaS3tcDxt1Ext);
    const bool punch = (fmt == kGlRgbaS3tcDxt1Ext);
    const bool is_dxt3 = (fmt == kGlRgbaS3tcDxt3Ext);
    for (int by = 0; by < bh; ++by) {
        const uint8_t* blk_row = src + static_cast<size_t>(by) * bw * blk_bytes;
        for (int bx = 0; bx < bw; ++bx) {
            const uint8_t* blk = blk_row + static_cast<size_t>(bx) * blk_bytes;
            uint32_t pix[16];
            if (is_dxt1) {
                uint32_t pal[4];
                BuildDxtPalette(blk, false, punch, pal);
                uint32_t idx = ReadU32Le(blk + 4);
                for (int i = 0; i < 16; ++i) { pix[i] = pal[idx & 3u]; idx >>= 2; }
            } else if (is_dxt3) {
                uint64_t abits = 0;
                std::memcpy(&abits, blk, 8);
                uint32_t pal[4];
                BuildDxtPaletteNoAlpha(blk + 8, pal);
                uint32_t idx = ReadU32Le(blk + 12);
                for (int i = 0; i < 16; ++i) {
                    pix[i] = pal[idx & 3u] | kAlpha4To32[abits & 0xFu];
                    idx >>= 2;
                    abits >>= 4;
                }
            } else {
                uint32_t apal[8];
                BuildInterpAlphaPalette(blk, apal);
                uint64_t abits = ReadU48Le(blk + 2);
                uint32_t pal[4];
                BuildDxtPaletteNoAlpha(blk + 8, pal);
                uint32_t idx = ReadU32Le(blk + 12);
                for (int i = 0; i < 16; ++i) {
                    pix[i] = pal[idx & 3u] | apal[abits & 7u];
                    idx >>= 2;
                    abits >>= 3;
                }
            }
            if (by < full_bh && bx < full_bw) {
                uint32_t* r0 = dst32 + static_cast<size_t>(by * 4) * stride + bx * 4;
                std::memcpy(r0,              pix + 0,  16);
                std::memcpy(r0 + stride,     pix + 4,  16);
                std::memcpy(r0 + stride * 2, pix + 8,  16);
                std::memcpy(r0 + stride * 3, pix + 12, 16);
            } else {
                StoreBlock4x4Clipped(dst32, w, h, bx, by, pix);
            }
        }
    }
    return true;
}

// Persistent ANGLE EGL_ANDROID_blob_cache backing store.
struct AngleBlobCacheStore {
    static constexpr char kMagic[8] = {'R', 'R', '3', 'S', 'C', '0', '0', '1'};
    static constexpr size_t kMaxBytes = 64u * 1024u * 1024u;

    std::mutex mtx;
    std::filesystem::path file_path;
    std::string meta;
    std::unordered_map<std::string, std::vector<uint8_t>> entries;
    size_t total_bytes = 0;
    bool active = false;
    bool dirty = false;
    uint64_t last_write_ms = 0;
    size_t hits = 0;
    size_t stores = 0;

    static uint64_t NowMs() {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    void AttachAndLoad(const std::filesystem::path& path) {
        std::lock_guard<std::mutex> lk(mtx);
        file_path = path;
        meta.clear();
        entries.clear();
        total_bytes = 0;
        active = !path.empty();
        dirty = false;
        last_write_ms = 0;
        hits = 0;
        stores = 0;
        if (!active) return;

        std::ifstream in(path, std::ios::binary);
        if (!in.is_open()) return;
        char magic[8]{};
        in.read(magic, 8);
        if (in.gcount() != 8 || std::memcmp(magic, kMagic, 8) != 0) return;

        uint32_t meta_len = 0;
        in.read(reinterpret_cast<char*>(&meta_len), 4);
        if (!in.good() || meta_len > 4096u) return;
        meta.resize(meta_len);
        if (meta_len > 0) {
            in.read(meta.data(), static_cast<std::streamsize>(meta_len));
            if (!in.good()) { meta.clear(); return; }
        }

        uint32_t count = 0;
        in.read(reinterpret_cast<char*>(&count), 4);
        if (!in.good() || count > 100000u) return;
        entries.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t klen = 0, vlen = 0;
            in.read(reinterpret_cast<char*>(&klen), 4);
            in.read(reinterpret_cast<char*>(&vlen), 4);
            if (!in.good() || klen == 0 || klen > 4096u || vlen == 0 || vlen > 16u * 1024u * 1024u) {
                entries.clear();
                total_bytes = 0;
                return;
            }
            if (total_bytes + klen + vlen > kMaxBytes) break;
            std::string key(klen, '\0');
            std::vector<uint8_t> val(vlen);
            in.read(key.data(), static_cast<std::streamsize>(klen));
            in.read(reinterpret_cast<char*>(val.data()), static_cast<std::streamsize>(vlen));
            if (!in.good()) {
                entries.clear();
                total_bytes = 0;
                return;
            }
            total_bytes += klen + vlen;
            entries.emplace(std::move(key), std::move(val));
        }
    }

    void ValidateMeta(const std::string& expected_meta) {
        std::lock_guard<std::mutex> lk(mtx);
        if (!active) return;
        if (meta != expected_meta) {
            if (!entries.empty()) {
                entries.clear();
                total_bytes = 0;
                dirty = true;
            }
            meta = expected_meta;
        }
    }

    void Flush(bool detach_after) {
        std::filesystem::path dst_path;
        std::string snap_meta;
        std::vector<std::pair<std::string, std::vector<uint8_t>>> snap;
        {
            std::lock_guard<std::mutex> lk(mtx);
            const bool should_write = active && dirty && !file_path.empty() && !meta.empty();
            if (should_write) {
                dst_path = file_path;
                snap_meta = meta;
                snap.reserve(entries.size());
                for (const auto& kv : entries) {
                    snap.emplace_back(kv.first, kv.second);
                }
                dirty = false;
            }
            if (detach_after) {
                active = false;
                entries.clear();
                total_bytes = 0;
                file_path.clear();
                meta.clear();
                dirty = false;
            }
        }
        if (dst_path.empty()) return;

        std::error_code ec;
        if (dst_path.has_parent_path()) {
            std::filesystem::create_directories(dst_path.parent_path(), ec);
        }
        auto tmp_path = dst_path;
        tmp_path += L".tmp";
        {
            std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
            if (!out.is_open()) return;
            out.write(kMagic, 8);
            uint32_t mlen = static_cast<uint32_t>(snap_meta.size());
            out.write(reinterpret_cast<const char*>(&mlen), 4);
            if (mlen > 0) out.write(snap_meta.data(), static_cast<std::streamsize>(mlen));
            uint32_t count = static_cast<uint32_t>(snap.size());
            out.write(reinterpret_cast<const char*>(&count), 4);
            for (const auto& [k, v] : snap) {
                uint32_t kl = static_cast<uint32_t>(k.size());
                uint32_t vl = static_cast<uint32_t>(v.size());
                out.write(reinterpret_cast<const char*>(&kl), 4);
                out.write(reinterpret_cast<const char*>(&vl), 4);
                out.write(k.data(), static_cast<std::streamsize>(kl));
                out.write(reinterpret_cast<const char*>(v.data()), static_cast<std::streamsize>(vl));
            }
            out.flush();
            if (!out.good()) {
                out.close();
                std::filesystem::remove(tmp_path, ec);
                return;
            }
        }
        if (!MoveFileExW(tmp_path.c_str(), dst_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            std::filesystem::remove(tmp_path, ec);
        }
    }

    void MaybePeriodicFlush() {
        bool ready = false;
        {
            std::lock_guard<std::mutex> lk(mtx);
            if (active && dirty && !entries.empty() && last_write_ms > 0) {
                if (NowMs() - last_write_ms >= 3000ULL) {
                    ready = true;
                }
            }
        }
        if (ready) Flush(false);
    }
};

AngleBlobCacheStore g_blob_cache;

void AngleBlobSet(const void* key, EGLsizeiANDROID keySize, const void* value, EGLsizeiANDROID valueSize) {
    if (!key || !value || keySize <= 0 || valueSize <= 0 || keySize > 4096 || valueSize > 16 * 1024 * 1024) return;
    std::lock_guard<std::mutex> lk(g_blob_cache.mtx);
    if (!g_blob_cache.active) return;
    std::string k(static_cast<const char*>(key), static_cast<size_t>(keySize));
    auto it = g_blob_cache.entries.find(k);
    if (it != g_blob_cache.entries.end()) {
        g_blob_cache.total_bytes -= (k.size() + it->second.size());
    }
    if (g_blob_cache.total_bytes + k.size() + static_cast<size_t>(valueSize) > AngleBlobCacheStore::kMaxBytes) {
        return;
    }
    std::vector<uint8_t> v(static_cast<size_t>(valueSize));
    std::memcpy(v.data(), value, static_cast<size_t>(valueSize));
    g_blob_cache.total_bytes += k.size() + v.size();
    g_blob_cache.entries[std::move(k)] = std::move(v);
    g_blob_cache.dirty = true;
    g_blob_cache.last_write_ms = AngleBlobCacheStore::NowMs();
    ++g_blob_cache.stores;
}

EGLsizeiANDROID AngleBlobGet(const void* key, EGLsizeiANDROID keySize, void* value, EGLsizeiANDROID valueSize) {
    if (!key || keySize <= 0 || keySize > 4096) return 0;
    std::lock_guard<std::mutex> lk(g_blob_cache.mtx);
    if (!g_blob_cache.active) return 0;
    std::string k(static_cast<const char*>(key), static_cast<size_t>(keySize));
    auto it = g_blob_cache.entries.find(k);
    if (it == g_blob_cache.entries.end()) return 0;
    const size_t sz = it->second.size();
    if (value && valueSize >= static_cast<EGLsizeiANDROID>(sz)) {
        std::memcpy(value, it->second.data(), sz);
        ++g_blob_cache.hits;
    }
    return static_cast<EGLsizeiANDROID>(sz);
}

template <typename T>
T* Ptr(uint64_t v) {
    return reinterpret_cast<T*>(static_cast<uintptr_t>(v));
}

template <typename T>
const T* CPtr(uint64_t v) {
    return reinterpret_cast<const T*>(static_cast<uintptr_t>(v));
}

constexpr uint32_t kGuestEglDisplay32 = 0x7E000001u;
std::mutex g_sync_handle_mtx;
std::unordered_map<uint32_t, void*> g_sync_handles;
uint32_t g_next_sync_handle = 0x7E100001u;

uint64_t WrapSyncHandle(const CpuContext& c, void* ptr) {
    if (!ptr) return 0;
    if (!c.IsArm32()) return reinterpret_cast<uint64_t>(ptr);
    std::lock_guard<std::mutex> lk(g_sync_handle_mtx);
    uint32_t h = g_next_sync_handle++;
    g_sync_handles[h] = ptr;
    return h;
}

void* UnwrapSyncHandle(const CpuContext& c, uint64_t h) {
    if (!h) return nullptr;
    if (!c.IsArm32()) return reinterpret_cast<void*>(static_cast<uintptr_t>(h));
    std::lock_guard<std::mutex> lk(g_sync_handle_mtx);
    auto it = g_sync_handles.find(static_cast<uint32_t>(h));
    return it != g_sync_handles.end() ? it->second : nullptr;
}

void RemoveSyncHandle(const CpuContext& c, uint64_t h) {
    if (!c.IsArm32() || !h) return;
    std::lock_guard<std::mutex> lk(g_sync_handle_mtx);
    g_sync_handles.erase(static_cast<uint32_t>(h));
}

EGLDisplay ResolveEglDisplay(const CpuContext& c, uint64_t raw, void* default_dpy) {
    if (!raw || (c.IsArm32() && raw == kGuestEglDisplay32)) {
        return static_cast<EGLDisplay>(default_dpy);
    }
    return reinterpret_cast<EGLDisplay>(static_cast<uintptr_t>(raw));
}

} // namespace

GlesBridge::GlesBridge(CpuRuntime& cpu) : cpu_(cpu) {}

bool GlesBridge::DecodeCompressedTextureToRgba(uint32_t gl_format, int width, int height,
                                               const uint8_t* src, int image_size,
                                               std::vector<uint8_t>& out_rgba) {
    return DecodeCompressedToRgba(static_cast<GLenum>(gl_format), width, height, src, image_size, out_rgba);
}

bool GlesBridge::LooksLikeNormalMapRgba(const uint8_t* rgba, int width, int height) {
    if (!rgba || width < 8 || height < 8) return false;
    const int gx = 8;
    const int gy = 8;
    int total = 0;
    int b_high = 0;
    int unit_ok = 0;
    int64_t sum_r = 0, sum_g = 0, sum_b = 0;
    for (int j = 0; j < gy; ++j) {
        const int y = ((j * 2 + 1) * height) / (gy * 2);
        for (int i = 0; i < gx; ++i) {
            const int x = ((i * 2 + 1) * width) / (gx * 2);
            const uint8_t* p = rgba + (static_cast<size_t>(y) * width + x) * 4;
            const int r = p[0], g = p[1], b = p[2];
            sum_r += r;
            sum_g += g;
            sum_b += b;
            if (b >= 128) ++b_high;
            const float nx = (static_cast<float>(r) - 127.5f) * (1.0f / 127.5f);
            const float ny = (static_cast<float>(g) - 127.5f) * (1.0f / 127.5f);
            const float nz = (static_cast<float>(b) - 127.5f) * (1.0f / 127.5f);
            const float len2 = nx * nx + ny * ny + nz * nz;
            if (nz >= 0.0f && len2 >= 0.72f && len2 <= 1.28f) ++unit_ok;
            ++total;
        }
    }
    if (total <= 0) return false;
    const int avg_r = static_cast<int>(sum_r / total);
    const int avg_g = static_cast<int>(sum_g / total);
    const int avg_b = static_cast<int>(sum_b / total);
    return b_high * 100 >= total * 90 &&
           unit_ok * 100 >= total * 81 &&
           avg_b >= 195 &&
           avg_r >= 96 && avg_r <= 160 &&
           avg_g >= 96 && avg_g <= 160;
}

GlesBridge::~GlesBridge() {
    Shutdown();
}

bool GlesBridge::Init(HWND hwnd, int width, int height, const PcConfig& cfg, int fixed_render_h) {
    hwnd_ = hwnd;
    cfg_ = cfg;
    window_w_ = std::max(1, width);
    window_h_ = std::max(1, height);
    float scale = std::clamp(cfg_.render_scale, 0.25f, 4.0f);
    if (fixed_render_h > 0) {
        double aspect = std::max(1.0, static_cast<double>(window_w_) / std::max(1, window_h_));
        int max_h = std::min(4080, static_cast<int>(std::floor(4096.0 / aspect)) & ~1);
        fixed_render_h_ = std::clamp(static_cast<int>(std::lround(fixed_render_h * scale)) & ~1,
                                     360, std::max(360, max_h));
        render_h_ = fixed_render_h_;
        const int min_rw = std::min(render_h_ + 16, 4096);
        render_w_ = std::clamp(static_cast<int>(std::lround(render_h_ * aspect)) & ~1,
                               min_rw, 4096);
    } else {
        fixed_render_h_ = 0;
        render_w_ = std::max(2, static_cast<int>(std::lround(window_w_ * scale)) & ~1);
        render_h_ = std::max(2, static_cast<int>(std::lround(window_h_ * scale)) & ~1);
    }

    hdc_ = GetDC(hwnd_);
    if (!hdc_) {
        std::fprintf(stderr, "[GLES] GetDC failed\n");
        return false;
    }

    EGLDisplay dpy = EGL_NO_DISPLAY;
    auto get_platform_dpy = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
        eglGetProcAddress("eglGetPlatformDisplayEXT"));
    if (get_platform_dpy) {
        const EGLint dpy_attribs_hp[] = {
            EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE,
            EGL_PLATFORM_ANGLE_MAX_VERSION_MAJOR_ANGLE, EGL_DONT_CARE,
            EGL_PLATFORM_ANGLE_MAX_VERSION_MINOR_ANGLE, EGL_DONT_CARE,
            EGL_POWER_PREFERENCE_ANGLE, EGL_HIGH_POWER_ANGLE,
            EGL_NONE
        };
        dpy = get_platform_dpy(EGL_PLATFORM_ANGLE_ANGLE, reinterpret_cast<void*>(hdc_), dpy_attribs_hp);
        if (dpy == EGL_NO_DISPLAY) {
            const EGLint dpy_attribs[] = {
                EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE,
                EGL_PLATFORM_ANGLE_MAX_VERSION_MAJOR_ANGLE, EGL_DONT_CARE,
                EGL_PLATFORM_ANGLE_MAX_VERSION_MINOR_ANGLE, EGL_DONT_CARE,
                EGL_NONE
            };
            dpy = get_platform_dpy(EGL_PLATFORM_ANGLE_ANGLE, reinterpret_cast<void*>(hdc_), dpy_attribs);
        }
    }
    if (dpy == EGL_NO_DISPLAY) {
        dpy = eglGetDisplay(hdc_);
    }
    if (dpy == EGL_NO_DISPLAY) {
        std::fprintf(stderr, "[GLES] eglGetDisplay failed (err=0x%x)\n", eglGetError());
        return false;
    }

    EGLint major = 0, minor = 0;
    if (!eglInitialize(dpy, &major, &minor)) {
        std::fprintf(stderr, "[GLES] eglInitialize failed (err=0x%x)\n", eglGetError());
        return false;
    }

    // Wire ANGLE's EGL_ANDROID_blob_cache to disk so compiled D3D11 shaders survive restarts.
    shader_cache_attached_ = false;
    if (!shader_cache_path_.empty()) {
        const char* egl_exts = eglQueryString(dpy, EGL_EXTENSIONS);
        auto set_blob_funcs = reinterpret_cast<PFNEGLSETBLOBCACHEFUNCSANDROIDPROC>(
            eglGetProcAddress("eglSetBlobCacheFuncsANDROID"));
        if (egl_exts && std::strstr(egl_exts, "EGL_ANDROID_blob_cache") && set_blob_funcs) {
            g_blob_cache.AttachAndLoad(shader_cache_path_);
            set_blob_funcs(dpy, &AngleBlobSet, &AngleBlobGet);
            shader_cache_attached_ = true;
        }
    }

    auto choose_cfg = [&](int samples, EGLConfig& out_cfg) -> bool {
        std::vector<EGLint> attrs = {
            EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
            EGL_RED_SIZE, 8,
            EGL_GREEN_SIZE, 8,
            EGL_BLUE_SIZE, 8,
            EGL_ALPHA_SIZE, 8,
            EGL_DEPTH_SIZE, 24,
            EGL_STENCIL_SIZE, 8,
        };
        if (samples > 1) {
            attrs.push_back(EGL_SAMPLE_BUFFERS);
            attrs.push_back(1);
            attrs.push_back(EGL_SAMPLES);
            attrs.push_back(samples);
        }
        attrs.push_back(EGL_NONE);
        EGLint num_cfg = 0;
        return eglChooseConfig(dpy, attrs.data(), &out_cfg, 1, &num_cfg) && num_cfg > 0;
    };

    EGLConfig egl_cfg = nullptr;
    if (!choose_cfg(0, egl_cfg)) {
        std::fprintf(stderr, "[GLES] eglChooseConfig failed (err=0x%x)\n", eglGetError());
        return false;
    }

    const EGLint surf_attribs[] = { EGL_NONE };
    EGLSurface surf = eglCreateWindowSurface(dpy, egl_cfg, hwnd_, surf_attribs);
    if (surf == EGL_NO_SURFACE) {
        std::fprintf(stderr, "[GLES] eglCreateWindowSurface failed (err=0x%x)\n", eglGetError());
        return false;
    }

    const char* egl_exts_all = eglQueryString(dpy, EGL_EXTENSIONS);
    const bool has_no_error_ext =
        !IsVerboseLogging() && egl_exts_all &&
        std::strstr(egl_exts_all, "EGL_KHR_create_context_no_error") != nullptr;

    EGLContext ctx = EGL_NO_CONTEXT;
    if (has_no_error_ext) {
        const EGLint ctx_attribs_noerr[] = {
            EGL_CONTEXT_CLIENT_VERSION, 2,
            EGL_CONTEXT_OPENGL_NO_ERROR_KHR, EGL_TRUE,
            EGL_NONE
        };
        ctx = eglCreateContext(dpy, egl_cfg, EGL_NO_CONTEXT, ctx_attribs_noerr);
    }
    if (ctx == EGL_NO_CONTEXT) {
        const EGLint ctx_attribs[] = {
            EGL_CONTEXT_CLIENT_VERSION, 2,
            EGL_NONE
        };
        ctx = eglCreateContext(dpy, egl_cfg, EGL_NO_CONTEXT, ctx_attribs);
    }
    if (ctx == EGL_NO_CONTEXT) {
        std::fprintf(stderr, "[GLES] eglCreateContext failed (err=0x%x)\n", eglGetError());
        return false;
    }

    if (!eglMakeCurrent(dpy, surf, surf, ctx)) {
        std::fprintf(stderr, "[GLES] eglMakeCurrent failed (err=0x%x)\n", eglGetError());
        return false;
    }

    display_ = dpy;
    surface_ = surf;
    context_ = ctx;

    eglSwapInterval(dpy, cfg_.vsync ? 1 : 0);

    auto safe_str = [](const GLubyte* s) { return s ? std::string(reinterpret_cast<const char*>(s)) : std::string(); };
    gl_vendor_ = safe_str(glGetString(GL_VENDOR));
    gl_renderer_ = safe_str(glGetString(GL_RENDERER));
    gl_version_ = safe_str(glGetString(GL_VERSION));
    gl_extensions_ = safe_str(glGetString(GL_EXTENSIONS));
    guest_unpack_align_ = 4;

    if (shader_cache_attached_) {
        g_blob_cache.ValidateMeta(gl_renderer_ + "|" + gl_version_);
    }

    // Curate guest GL_EXTENSIONS so RR3's IsTextureFormatForThisGpu (priority: PVRTC > ATC > DXT > ETC1)
    // selects the exact compressed texture pack present in the user's .depot!
    host_supports_s3tc_ =
        (gl_extensions_.find("GL_EXT_texture_compression_s3tc") != std::string::npos) ||
        (gl_extensions_.find("GL_EXT_texture_compression_dxt1") != std::string::npos &&
         gl_extensions_.find("GL_ANGLE_texture_compression_dxt3") != std::string::npos &&
         gl_extensions_.find("GL_ANGLE_texture_compression_dxt5") != std::string::npos);
    cpu_decoded_dxt_tex_.clear();
    enhanced_mip_tex_.clear();
    upscaled_2x_tex_.clear();
    tex_up_init_failed_ = false;
    tex_enhanced_count_ = 0;
    {
        const bool keep_dxt = (target_gpu_format_ == DepotGpuFormat::Dxt);
        std::istringstream iss(gl_extensions_);
        std::string tok;
        std::string curated;
        while (iss >> tok) {
            if (tok.find("texture_compression_bptc") != std::string::npos ||
                tok.find("texture_compression_rgtc") != std::string::npos ||
                tok.find("texture_compression_astc") != std::string::npos ||
                tok.find("texture_compression_pvrtc") != std::string::npos ||
                tok.find("compressed_ATC") != std::string::npos ||
                tok.find("compressed_ETC") != std::string::npos) {
                continue;
            }
            if (!keep_dxt &&
                (tok.find("texture_compression_dxt") != std::string::npos ||
                 tok.find("texture_compression_s3tc") != std::string::npos)) {
                continue;
            }
            if (cpu_.IsArm32() &&
                (tok.find("mapbuffer") != std::string::npos ||
                 tok.find("map_buffer_range") != std::string::npos)) {
                continue;
            }
            if (!curated.empty()) curated.push_back(' ');
            curated += tok;
        }
        switch (target_gpu_format_) {
            case DepotGpuFormat::Pvrtc:
                curated += " GL_IMG_texture_compression_pvrtc GL_OES_compressed_ETC1_RGB8_texture";
                break;
            case DepotGpuFormat::Atc:
                curated += " GL_AMD_compressed_ATC_texture GL_OES_compressed_ETC1_RGB8_texture";
                break;
            case DepotGpuFormat::Dxt:
                if (curated.find("GL_EXT_texture_compression_s3tc") == std::string::npos) {
                    curated += " GL_EXT_texture_compression_s3tc";
                }
                if (curated.find("GL_EXT_texture_compression_dxt1") == std::string::npos) {
                    curated += " GL_EXT_texture_compression_dxt1";
                }
                if (curated.find("GL_ANGLE_texture_compression_dxt3") == std::string::npos) {
                    curated += " GL_ANGLE_texture_compression_dxt3";
                }
                if (curated.find("GL_ANGLE_texture_compression_dxt5") == std::string::npos) {
                    curated += " GL_ANGLE_texture_compression_dxt5";
                }
                curated += " GL_OES_compressed_ETC1_RGB8_texture";
                break;
            case DepotGpuFormat::Etc:
                // Expose ONLY ETC1 (no PVRTC, ATC, or S3TC/DXT) so RR3 selects Mali .etc.dds.z assets.
                curated += " GL_OES_compressed_ETC1_RGB8_texture";
                break;
        }
        guest_extensions_ = std::move(curated);
    }

    if (gl_extensions_.find("GL_EXT_texture_filter_anisotropic") != std::string::npos) {
        glGetFloatv(kGlMaxTextureMaxAnisotropyExt, &max_anisotropy_);
        if (cfg_.anisotropy > 1) {
            applied_anisotropy_ = std::min(static_cast<float>(cfg_.anisotropy), max_anisotropy_);
        }
    }

    if (NeedsScaleFbo()) {
        RebuildScaleFbo();
    }

    const AntiAliasingMode aa = EffectiveAaMode();
    std::fprintf(stdout, "[GLES] ANGLE EGL %d.%d ready: %s | %s | %s (aniso=%.0fx/%.0fx, scale=%.2f -> %dx%d, filter=%s%s%s%s%s%s)\n",
                 major, minor, gl_vendor_.c_str(), gl_renderer_.c_str(), gl_version_.c_str(),
                 applied_anisotropy_, max_anisotropy_, scale, render_w_, render_h_,
                 ScalingFilterToString(cfg_.scaling_filter),
                 cfg_.texture_upscale != TextureUpscaleMode::Off
                     ? (", tex=" + std::string(TextureUpscaleModeToString(cfg_.texture_upscale))).c_str()
                     : "",
                 applied_msaa_samples_ >= 2 ? (", msaa=" + std::to_string(applied_msaa_samples_) + "x").c_str() : "",
                 aa != AntiAliasingMode::Off ? (aa == AntiAliasingMode::Smaa ? ", aa=smaa" : ", aa=fxaa") : "",
                 cfg_.sharpen > 0.001f ? ", cas=on" : "",
                 cfg_.tonemap != TonemapMode::Off ? (cfg_.tonemap == TonemapMode::Aces ? ", tm=aces" : ", tm=filmic") : "");
    return true;
}

AntiAliasingMode GlesBridge::EffectiveAaMode() const {
    if (cfg_.aa_mode != AntiAliasingMode::Off) return cfg_.aa_mode;
    return cfg_.fxaa ? AntiAliasingMode::Fxaa : AntiAliasingMode::Off;
}

bool GlesBridge::NeedsScaleFbo() const {
    const float scale = std::clamp(cfg_.render_scale, 0.25f, 4.0f);
    return fixed_render_h_ > 0 || std::fabs(scale - 1.0f) >= 0.01f ||
           cfg_.msaa_samples >= 2 ||
           EffectiveAaMode() != AntiAliasingMode::Off ||
           cfg_.scaling_filter != ScalingFilter::Bilinear ||
           cfg_.sharpen > 0.001f ||
           std::fabs(cfg_.gamma - 1.0f) > 0.005f ||
           std::fabs(cfg_.contrast - 1.0f) > 0.005f ||
           std::fabs(cfg_.vibrance) > 0.005f ||
           cfg_.tonemap != TonemapMode::Off;
}

void GlesBridge::FlushShaderCache() {
    if (shader_cache_attached_) {
        g_blob_cache.Flush(false);
    }
}

void GlesBridge::Shutdown() {
    if (shader_cache_attached_) {
        g_blob_cache.Flush(true);
        shader_cache_attached_ = false;
    }
    if (display_) {
        DestroyVideoResources();
        DestroyTexUpscaleResources();
        DestroyOverlay();
        DestroyScaleFbo();
        EGLDisplay dpy = static_cast<EGLDisplay>(display_);
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (context_) eglDestroyContext(dpy, static_cast<EGLContext>(context_));
        if (surface_) eglDestroySurface(dpy, static_cast<EGLSurface>(surface_));
        eglTerminate(dpy);
        display_ = nullptr;
        surface_ = nullptr;
        context_ = nullptr;
    }
    if (hdc_ && hwnd_) {
        ReleaseDC(hwnd_, hdc_);
        hdc_ = nullptr;
    }
}

void GlesBridge::DestroyScaleFbo() {
    if (msaa_fbo_) { glDeleteFramebuffers(1, &msaa_fbo_); msaa_fbo_ = 0; }
    if (msaa_color_rb_) { glDeleteRenderbuffers(1, &msaa_color_rb_); msaa_color_rb_ = 0; }
    if (msaa_depth_rb_) { glDeleteRenderbuffers(1, &msaa_depth_rb_); msaa_depth_rb_ = 0; }
    applied_msaa_samples_ = 0;
    if (scale_fbo_) { glDeleteFramebuffers(1, &scale_fbo_); scale_fbo_ = 0; }
    if (scale_color_tex_) { glDeleteTextures(1, &scale_color_tex_); scale_color_tex_ = 0; }
    if (scale_depth_rb_) { glDeleteRenderbuffers(1, &scale_depth_rb_); scale_depth_rb_ = 0; }
    if (pp_fbo_) { glDeleteFramebuffers(1, &pp_fbo_); pp_fbo_ = 0; }
    if (pp_color_tex_) { glDeleteTextures(1, &pp_color_tex_); pp_color_tex_ = 0; }
    if (smaa_edges_fbo_) { glDeleteFramebuffers(1, &smaa_edges_fbo_); smaa_edges_fbo_ = 0; }
    if (smaa_edges_tex_) { glDeleteTextures(1, &smaa_edges_tex_); smaa_edges_tex_ = 0; }
    if (smaa_weights_fbo_) { glDeleteFramebuffers(1, &smaa_weights_fbo_); smaa_weights_fbo_ = 0; }
    if (smaa_weights_tex_) { glDeleteTextures(1, &smaa_weights_tex_); smaa_weights_tex_ = 0; }
    if (fxaa_prog_) { glDeleteProgram(fxaa_prog_); fxaa_prog_ = 0; }
    if (smaa_edge_prog_) { glDeleteProgram(smaa_edge_prog_); smaa_edge_prog_ = 0; }
    if (smaa_weight_prog_) { glDeleteProgram(smaa_weight_prog_); smaa_weight_prog_ = 0; }
    if (smaa_blend_prog_) { glDeleteProgram(smaa_blend_prog_); smaa_blend_prog_ = 0; }
    if (blit_prog_) { glDeleteProgram(blit_prog_); blit_prog_ = 0; }
    if (blit_vbo_) { glDeleteBuffers(1, &blit_vbo_); blit_vbo_ = 0; }
    fxaa_u_tex_ = -1;
    fxaa_u_texel_ = -1;
    smaa_edge_u_tex_ = -1;
    smaa_edge_u_texel_ = -1;
    smaa_weight_u_edges_ = -1;
    smaa_weight_u_texel_ = -1;
    smaa_blend_u_tex_ = -1;
    smaa_blend_u_weights_ = -1;
    smaa_blend_u_texel_ = -1;
    blit_u_tex_ = -1;
    blit_u_texel_ = -1;
    blit_u_src_size_ = -1;
    blit_u_scale_filter_ = -1;
    blit_u_sharpen_ = -1;
    blit_u_gamma_ = -1;
    blit_u_contrast_ = -1;
    blit_u_vibrance_ = -1;
    blit_u_tonemap_ = -1;
}

void GlesBridge::ResolveMsaaFbo() {
    if (!msaa_fbo_ || !scale_fbo_) return;
    using FnBlitFb = void(GL_APIENTRY*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
    static auto fn_blit = []() -> FnBlitFb {
        auto p = reinterpret_cast<FnBlitFb>(eglGetProcAddress("glBlitFramebuffer"));
        if (!p) p = reinterpret_cast<FnBlitFb>(eglGetProcAddress("glBlitFramebufferANGLE"));
        return p;
    }();
    if (!fn_blit) return;
    GLint prev_fbo = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
    GLboolean prev_scissor = glIsEnabled(GL_SCISSOR_TEST);
    if (prev_scissor) glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(0x8CA8 /* GL_READ_FRAMEBUFFER */, msaa_fbo_);
    glBindFramebuffer(0x8CA9 /* GL_DRAW_FRAMEBUFFER */, scale_fbo_);
    fn_blit(0, 0, render_w_, render_h_, 0, 0, render_w_, render_h_, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    if (prev_scissor) glEnable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prev_fbo));
}

void GlesBridge::RebuildScaleFbo() {
    if (msaa_fbo_) {
        glDeleteFramebuffers(1, &msaa_fbo_); msaa_fbo_ = 0;
        glDeleteRenderbuffers(1, &msaa_color_rb_); msaa_color_rb_ = 0;
        glDeleteRenderbuffers(1, &msaa_depth_rb_); msaa_depth_rb_ = 0;
    }
    applied_msaa_samples_ = 0;
    if (scale_fbo_) {
        glDeleteFramebuffers(1, &scale_fbo_); scale_fbo_ = 0;
        glDeleteTextures(1, &scale_color_tex_); scale_color_tex_ = 0;
        glDeleteRenderbuffers(1, &scale_depth_rb_); scale_depth_rb_ = 0;
    }
    if (pp_fbo_) {
        glDeleteFramebuffers(1, &pp_fbo_); pp_fbo_ = 0;
        glDeleteTextures(1, &pp_color_tex_); pp_color_tex_ = 0;
    }
    if (smaa_edges_fbo_) {
        glDeleteFramebuffers(1, &smaa_edges_fbo_); smaa_edges_fbo_ = 0;
        glDeleteTextures(1, &smaa_edges_tex_); smaa_edges_tex_ = 0;
    }
    if (smaa_weights_fbo_) {
        glDeleteFramebuffers(1, &smaa_weights_fbo_); smaa_weights_fbo_ = 0;
        glDeleteTextures(1, &smaa_weights_tex_); smaa_weights_tex_ = 0;
    }
    GLint prev_fbo = 0, prev_tex = 0, prev_rb = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &prev_rb);

    auto make_color_fbo = [&](uint32_t& out_fbo, uint32_t& out_tex) -> bool {
        glGenTextures(1, &out_tex);
        glBindTexture(GL_TEXTURE_2D, out_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, render_w_, render_h_, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenFramebuffers(1, &out_fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, out_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, out_tex, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            glDeleteFramebuffers(1, &out_fbo); out_fbo = 0;
            glDeleteTextures(1, &out_tex); out_tex = 0;
            return false;
        }
        return true;
    };

    glGenTextures(1, &scale_color_tex_);
    glBindTexture(GL_TEXTURE_2D, scale_color_tex_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, render_w_, render_h_, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenRenderbuffers(1, &scale_depth_rb_);
    glBindRenderbuffer(GL_RENDERBUFFER, scale_depth_rb_);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8_OES, render_w_, render_h_);

    glGenFramebuffers(1, &scale_fbo_);
    glBindFramebuffer(GL_FRAMEBUFFER, scale_fbo_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, scale_color_tex_, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, scale_depth_rb_);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, scale_depth_rb_);

    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        std::fprintf(stderr, "[GLES] Supersample FBO incomplete (0x%x); falling back to 1.0x\n", status);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        DestroyScaleFbo();
        render_w_ = window_w_;
        render_h_ = window_h_;
    } else {
        // Optional hardware MSAA render FBO (resolved into scale_fbo_ before post-FX/blit).
        if (cfg_.msaa_samples >= 2) {
            using FnRbMsaa = void(GL_APIENTRY*)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
            using FnBlitFb = void(GL_APIENTRY*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
            static auto fn_rb_msaa = []() -> FnRbMsaa {
                auto p = reinterpret_cast<FnRbMsaa>(eglGetProcAddress("glRenderbufferStorageMultisample"));
                if (!p) p = reinterpret_cast<FnRbMsaa>(eglGetProcAddress("glRenderbufferStorageMultisampleANGLE"));
                return p;
            }();
            static auto fn_blit = []() -> FnBlitFb {
                auto p = reinterpret_cast<FnBlitFb>(eglGetProcAddress("glBlitFramebuffer"));
                if (!p) p = reinterpret_cast<FnBlitFb>(eglGetProcAddress("glBlitFramebufferANGLE"));
                return p;
            }();
            if (fn_rb_msaa && fn_blit) {
                GLint max_s = 0;
                glGetIntegerv(0x8D57 /* GL_MAX_SAMPLES */, &max_s);
                if (max_s < 2) max_s = 8;
                const int want = std::min(cfg_.msaa_samples, max_s);
                const int candidates[] = {want, 4, 2};
                for (int s : candidates) {
                    if (s < 2 || s > want) continue;
                    glGenRenderbuffers(1, &msaa_color_rb_);
                    glBindRenderbuffer(GL_RENDERBUFFER, msaa_color_rb_);
                    fn_rb_msaa(GL_RENDERBUFFER, s, 0x8058 /* GL_RGBA8_OES */, render_w_, render_h_);
                    glGenRenderbuffers(1, &msaa_depth_rb_);
                    glBindRenderbuffer(GL_RENDERBUFFER, msaa_depth_rb_);
                    fn_rb_msaa(GL_RENDERBUFFER, s, GL_DEPTH24_STENCIL8_OES, render_w_, render_h_);
                    glGenFramebuffers(1, &msaa_fbo_);
                    glBindFramebuffer(GL_FRAMEBUFFER, msaa_fbo_);
                    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, msaa_color_rb_);
                    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, msaa_depth_rb_);
                    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, msaa_depth_rb_);
                    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
                        applied_msaa_samples_ = s;
                        break;
                    }
                    glDeleteFramebuffers(1, &msaa_fbo_); msaa_fbo_ = 0;
                    glDeleteRenderbuffers(1, &msaa_color_rb_); msaa_color_rb_ = 0;
                    glDeleteRenderbuffers(1, &msaa_depth_rb_); msaa_depth_rb_ = 0;
                }
                glBindFramebuffer(GL_FRAMEBUFFER, ActiveDefaultFbo());
            }
        }

        const AntiAliasingMode aa = EffectiveAaMode();
        // Intermediate post-process FBO isolates FXAA/SMAA from CAS/scaling so sharpening reads post-AA neighbors.
        if (aa != AntiAliasingMode::Off) {
            make_color_fbo(pp_fbo_, pp_color_tex_);
            if (aa == AntiAliasingMode::Smaa) {
                if (!make_color_fbo(smaa_edges_fbo_, smaa_edges_tex_) ||
                    !make_color_fbo(smaa_weights_fbo_, smaa_weights_tex_)) {
                    if (smaa_edges_fbo_) { glDeleteFramebuffers(1, &smaa_edges_fbo_); smaa_edges_fbo_ = 0; }
                    if (smaa_edges_tex_) { glDeleteTextures(1, &smaa_edges_tex_); smaa_edges_tex_ = 0; }
                    if (smaa_weights_fbo_) { glDeleteFramebuffers(1, &smaa_weights_fbo_); smaa_weights_fbo_ = 0; }
                    if (smaa_weights_tex_) { glDeleteTextures(1, &smaa_weights_tex_); smaa_weights_tex_ = 0; }
                }
            }
            glBindFramebuffer(GL_FRAMEBUFFER, ActiveDefaultFbo());
        }

        auto compile_prog = [](const char* vs_src, const char* fs_src, const char* label) -> GLuint {
            GLuint vs = glCreateShader(GL_VERTEX_SHADER);
            glShaderSource(vs, 1, &vs_src, nullptr);
            glCompileShader(vs);
            GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
            glShaderSource(fs, 1, &fs_src, nullptr);
            glCompileShader(fs);
            GLint fs_ok = 0;
            glGetShaderiv(fs, GL_COMPILE_STATUS, &fs_ok);
            if (!fs_ok) {
                char log[512]{};
                glGetShaderInfoLog(fs, sizeof(log), nullptr, log);
                std::fprintf(stderr, "[GLES] %s FS compile failed: %s\n", label, log);
            }
            GLuint prog = glCreateProgram();
            glAttachShader(prog, vs);
            glAttachShader(prog, fs);
            glBindAttribLocation(prog, 0, "aPos");
            glLinkProgram(prog);
            GLint linked = 0;
            glGetProgramiv(prog, GL_LINK_STATUS, &linked);
            if (!linked) {
                char log[512]{};
                glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
                std::fprintf(stderr, "[GLES] %s shader link failed: %s\n", label, log);
            }
            glDeleteShader(vs);
            glDeleteShader(fs);
            return prog;
        };

        static const char* kVs =
            "attribute vec2 aPos;\n"
            "varying vec2 vUv;\n"
            "void main() { vUv = aPos * 0.5 + 0.5; gl_Position = vec4(aPos, 0.0, 1.0); }\n";

        if (aa == AntiAliasingMode::Fxaa && !fxaa_prog_) {
            // Tuned FXAA 3.11 edge-search shader: inspects N/S/E/W first and limits subpixel smear
            // so 3D edges smooth cleanly without chewing up thin 1px UI text.
            static const char* kFxaaFs =
                "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
                "precision highp float;\n"
                "#else\n"
                "precision mediump float;\n"
                "#endif\n"
                "varying vec2 vUv;\n"
                "uniform sampler2D uTex;\n"
                "uniform vec2 uTexelSize;\n"
                "float luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }\n"
                "void main() {\n"
                "    vec4 base = texture2D(uTex, vUv);\n"
                "    float lumaM = luma(base.rgb);\n"
                "    float lumaN = luma(texture2D(uTex, vUv + vec2(0.0, -uTexelSize.y)).rgb);\n"
                "    float lumaS = luma(texture2D(uTex, vUv + vec2(0.0,  uTexelSize.y)).rgb);\n"
                "    float lumaW = luma(texture2D(uTex, vUv + vec2(-uTexelSize.x, 0.0)).rgb);\n"
                "    float lumaE = luma(texture2D(uTex, vUv + vec2( uTexelSize.x, 0.0)).rgb);\n"
                "    float lumaMin = min(lumaM, min(min(lumaN, lumaS), min(lumaW, lumaE)));\n"
                "    float lumaMax = max(lumaM, max(max(lumaN, lumaS), max(lumaW, lumaE)));\n"
                "    float lumaRange = lumaMax - lumaMin;\n"
                "    if (lumaRange < max(0.0625, lumaMax * 0.166)) {\n"
                "        gl_FragColor = base;\n"
                "        return;\n"
                "    }\n"
                "    float lumaNW = luma(texture2D(uTex, vUv + vec2(-uTexelSize.x, -uTexelSize.y)).rgb);\n"
                "    float lumaNE = luma(texture2D(uTex, vUv + vec2( uTexelSize.x, -uTexelSize.y)).rgb);\n"
                "    float lumaSW = luma(texture2D(uTex, vUv + vec2(-uTexelSize.x,  uTexelSize.y)).rgb);\n"
                "    float lumaSE = luma(texture2D(uTex, vUv + vec2( uTexelSize.x,  uTexelSize.y)).rgb);\n"
                "    float lumaNS = lumaN + lumaS;\n"
                "    float lumaWE = lumaW + lumaE;\n"
                "    float lumaNWSW = lumaNW + lumaSW;\n"
                "    float lumaNESE = lumaNE + lumaSE;\n"
                "    float lumaNWNE = lumaNW + lumaNE;\n"
                "    float lumaSWSE = lumaSW + lumaSE;\n"
                "    float edgeHorz = abs(-2.0 * lumaW + lumaNWSW) + abs(-2.0 * lumaM + lumaNS) * 2.0 + abs(-2.0 * lumaE + lumaNESE);\n"
                "    float edgeVert = abs(-2.0 * lumaN + lumaNWNE) + abs(-2.0 * lumaM + lumaWE) * 2.0 + abs(-2.0 * lumaS + lumaSWSE);\n"
                "    bool isHorz = (edgeHorz >= edgeVert);\n"
                "    float luma1 = isHorz ? lumaN : lumaW;\n"
                "    float luma2 = isHorz ? lumaS : lumaE;\n"
                "    float grad1 = abs(luma1 - lumaM);\n"
                "    float grad2 = abs(luma2 - lumaM);\n"
                "    bool is1Steepest = (grad1 >= grad2);\n"
                "    float gradScaled = 0.25 * max(grad1, grad2);\n"
                "    float stepLen = isHorz ? uTexelSize.y : uTexelSize.x;\n"
                "    float lumaLocalAvg = 0.0;\n"
                "    if (is1Steepest) {\n"
                "        stepLen = -stepLen;\n"
                "        lumaLocalAvg = 0.5 * (luma1 + lumaM);\n"
                "    } else {\n"
                "        lumaLocalAvg = 0.5 * (luma2 + lumaM);\n"
                "    }\n"
                "    vec2 curUv = vUv;\n"
                "    if (isHorz) curUv.y += stepLen * 0.5;\n"
                "    else        curUv.x += stepLen * 0.5;\n"
                "    vec2 offset = isHorz ? vec2(uTexelSize.x, 0.0) : vec2(0.0, uTexelSize.y);\n"
                "    vec2 uv1 = curUv - offset;\n"
                "    vec2 uv2 = curUv + offset;\n"
                "    float end1 = luma(texture2D(uTex, uv1).rgb) - lumaLocalAvg;\n"
                "    float end2 = luma(texture2D(uTex, uv2).rgb) - lumaLocalAvg;\n"
                "    bool reached1 = abs(end1) >= gradScaled;\n"
                "    bool reached2 = abs(end2) >= gradScaled;\n"
                "    for (int i = 0; i < 4; ++i) {\n"
                "        if (!reached1) {\n"
                "            uv1 -= offset * 1.5;\n"
                "            end1 = luma(texture2D(uTex, uv1).rgb) - lumaLocalAvg;\n"
                "            reached1 = abs(end1) >= gradScaled;\n"
                "        }\n"
                "        if (!reached2) {\n"
                "            uv2 += offset * 1.5;\n"
                "            end2 = luma(texture2D(uTex, uv2).rgb) - lumaLocalAvg;\n"
                "            reached2 = abs(end2) >= gradScaled;\n"
                "        }\n"
                "    }\n"
                "    float dist1 = isHorz ? (vUv.x - uv1.x) : (vUv.y - uv1.y);\n"
                "    float dist2 = isHorz ? (uv2.x - vUv.x) : (uv2.y - vUv.y);\n"
                "    bool isMLower = lumaM < lumaLocalAvg;\n"
                "    bool good1 = (end1 < 0.0) != isMLower;\n"
                "    bool good2 = (end2 < 0.0) != isMLower;\n"
                "    bool use1 = (dist1 < dist2) || (dist1 == dist2 && good1 && !good2);\n"
                "    float distFinal = use1 ? dist1 : dist2;\n"
                "    float edgeLen = max(dist1 + dist2, 0.0001);\n"
                "    bool goodSpan = use1 ? good1 : good2;\n"
                "    float pixelOffset = goodSpan ? (-distFinal / edgeLen + 0.5) : 0.0;\n"
                "    float lumaAvg = (2.0 * (lumaNS + lumaWE) + lumaNWSW + lumaNESE) / 12.0;\n"
                "    float subpix = clamp(abs(lumaAvg - lumaM) / lumaRange, 0.0, 1.0);\n"
                "    float subpixOff = (-2.0 * subpix + 3.0) * subpix * subpix;\n"
                "    bool isThinStroke = (lumaM > max(luma1, luma2) + 0.15) || (lumaM < min(luma1, luma2) - 0.15);\n"
                "    subpixOff = subpixOff * subpixOff * (isThinStroke ? 0.10 : 0.65);\n"
                "    float finalOff = max(pixelOffset, subpixOff);\n"
                "    vec2 finalUv = vUv;\n"
                "    if (isHorz) finalUv.y += finalOff * stepLen;\n"
                "    else        finalUv.x += finalOff * stepLen;\n"
                "    gl_FragColor = vec4(texture2D(uTex, finalUv).rgb, base.a);\n"
                "}\n";
            fxaa_prog_ = compile_prog(kVs, kFxaaFs, "FXAA");
            fxaa_u_tex_ = glGetUniformLocation(fxaa_prog_, "uTex");
            fxaa_u_texel_ = glGetUniformLocation(fxaa_prog_, "uTexelSize");
        }

        if (aa == AntiAliasingMode::Smaa && !smaa_edge_prog_) {
            // SMAA 1x Pass 1: Color edge detection with local contrast adaptation (preserves crisp UI fonts).
            static const char* kSmaaEdgeFs =
                "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
                "precision highp float;\n"
                "#else\n"
                "precision mediump float;\n"
                "#endif\n"
                "varying vec2 vUv;\n"
                "uniform sampler2D uTex;\n"
                "uniform vec2 uTexelSize;\n"
                "float maxCh(vec3 v) { return max(v.r, max(v.g, v.b)); }\n"
                "void main() {\n"
                "    vec3 c  = texture2D(uTex, vUv).rgb;\n"
                "    vec3 cL = texture2D(uTex, vUv + vec2(-uTexelSize.x, 0.0)).rgb;\n"
                "    vec3 cT = texture2D(uTex, vUv + vec2(0.0, -uTexelSize.y)).rgb;\n"
                "    float dL = maxCh(abs(c - cL));\n"
                "    float dT = maxCh(abs(c - cT));\n"
                "    vec2 edges = step(vec2(0.08), vec2(dL, dT));\n"
                "    if (edges.x + edges.y < 0.5) { gl_FragColor = vec4(0.0, 0.0, 0.0, 1.0); return; }\n"
                "    vec3 cR  = texture2D(uTex, vUv + vec2( uTexelSize.x, 0.0)).rgb;\n"
                "    vec3 cB  = texture2D(uTex, vUv + vec2(0.0,  uTexelSize.y)).rgb;\n"
                "    vec3 cLL = texture2D(uTex, vUv + vec2(-2.0 * uTexelSize.x, 0.0)).rgb;\n"
                "    vec3 cTT = texture2D(uTex, vUv + vec2(0.0, -2.0 * uTexelSize.y)).rgb;\n"
                "    float maxD = max(max(dL, dT), max(maxCh(abs(c - cR)), maxCh(abs(c - cB))));\n"
                "    maxD = max(maxD, max(maxCh(abs(cL - cLL)), maxCh(abs(cT - cTT))));\n"
                "    edges *= step(vec2(0.5 * maxD), vec2(dL, dT));\n"
                "    gl_FragColor = vec4(edges.x, edges.y, 0.0, 1.0);\n"
                "}\n";

            // SMAA 1x Pass 2: Morphological edge-length search + analytic trapezoid coverage weights.
            static const char* kSmaaWeightFs =
                "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
                "precision highp float;\n"
                "#else\n"
                "precision mediump float;\n"
                "#endif\n"
                "varying vec2 vUv;\n"
                "uniform sampler2D uEdges;\n"
                "uniform vec2 uTexelSize;\n"
                "vec2 smaaArea(float d1, float d2, float e1, float e2) {\n"
                "    float len = d1 + d2 + 1.0;\n"
                "    float wPos = 0.0;\n"
                "    float wNeg = 0.0;\n"
                "    if (abs(e1) > 0.5 && abs(e2) < 0.5) {\n"
                "        float a = max(0.0, 0.5 * (1.0 - (d1 + 0.5) / len));\n"
                "        if (e1 > 0.0) wPos = a; else wNeg = a;\n"
                "    } else if (abs(e2) > 0.5 && abs(e1) < 0.5) {\n"
                "        float a = max(0.0, 0.5 * (1.0 - (d2 + 0.5) / len));\n"
                "        if (e2 > 0.0) wPos = a; else wNeg = a;\n"
                "    } else if (e1 * e2 < -0.5) {\n"
                "        float p = (d1 + 0.5) / len;\n"
                "        if (len <= 1.5) {\n"
                "            wPos = 0.25;\n"
                "            wNeg = 0.25;\n"
                "        } else if (p < 0.5) {\n"
                "            float a = 0.5 - p;\n"
                "            if (e1 > 0.0) wPos = a; else wNeg = a;\n"
                "        } else {\n"
                "            float a = p - 0.5;\n"
                "            if (e2 > 0.0) wPos = a; else wNeg = a;\n"
                "        }\n"
                "    }\n"
                "    return vec2(wPos, wNeg);\n"
                "}\n"
                "void main() {\n"
                "    vec2 e = texture2D(uEdges, vUv).rg;\n"
                "    vec4 w = vec4(0.0);\n"
                "    if (e.g > 0.5) {\n"
                "        float dL = 0.0; float dR = 0.0;\n"
                "        for (int i = 1; i <= 12; ++i) {\n"
                "            if (texture2D(uEdges, vUv + vec2(-float(i) * uTexelSize.x, 0.0)).g > 0.5) dL = float(i);\n"
                "            else break;\n"
                "        }\n"
                "        for (int i = 1; i <= 12; ++i) {\n"
                "            if (texture2D(uEdges, vUv + vec2( float(i) * uTexelSize.x, 0.0)).g > 0.5) dR = float(i);\n"
                "            else break;\n"
                "        }\n"
                "        float leftUp   = texture2D(uEdges, vUv + vec2(-dL * uTexelSize.x, -uTexelSize.y)).r;\n"
                "        float leftDn   = texture2D(uEdges, vUv + vec2(-dL * uTexelSize.x,  0.0)).r;\n"
                "        float rightUp  = texture2D(uEdges, vUv + vec2((dR + 1.0) * uTexelSize.x, -uTexelSize.y)).r;\n"
                "        float rightDn  = texture2D(uEdges, vUv + vec2((dR + 1.0) * uTexelSize.x,  0.0)).r;\n"
                "        float c1 = (leftUp > 0.5 ? 1.0 : 0.0) - (leftDn > 0.5 ? 1.0 : 0.0);\n"
                "        float c2 = (rightUp > 0.5 ? 1.0 : 0.0) - (rightDn > 0.5 ? 1.0 : 0.0);\n"
                "        w.rg = smaaArea(dL, dR, c1, c2);\n"
                "    }\n"
                "    if (e.r > 0.5) {\n"
                "        float dU = 0.0; float dD = 0.0;\n"
                "        for (int i = 1; i <= 12; ++i) {\n"
                "            if (texture2D(uEdges, vUv + vec2(0.0, -float(i) * uTexelSize.y)).r > 0.5) dU = float(i);\n"
                "            else break;\n"
                "        }\n"
                "        for (int i = 1; i <= 12; ++i) {\n"
                "            if (texture2D(uEdges, vUv + vec2(0.0,  float(i) * uTexelSize.y)).r > 0.5) dD = float(i);\n"
                "            else break;\n"
                "        }\n"
                "        float upLeft   = texture2D(uEdges, vUv + vec2(-uTexelSize.x, -dU * uTexelSize.y)).g;\n"
                "        float upRight  = texture2D(uEdges, vUv + vec2( 0.0,          -dU * uTexelSize.y)).g;\n"
                "        float dnLeft   = texture2D(uEdges, vUv + vec2(-uTexelSize.x, (dD + 1.0) * uTexelSize.y)).g;\n"
                "        float dnRight  = texture2D(uEdges, vUv + vec2( 0.0,          (dD + 1.0) * uTexelSize.y)).g;\n"
                "        float c1 = (upLeft > 0.5 ? 1.0 : 0.0) - (upRight > 0.5 ? 1.0 : 0.0);\n"
                "        float c2 = (dnLeft > 0.5 ? 1.0 : 0.0) - (dnRight > 0.5 ? 1.0 : 0.0);\n"
                "        w.ba = smaaArea(dU, dD, c1, c2);\n"
                "    }\n"
                "    gl_FragColor = w;\n"
                "}\n";

            // SMAA 1x Pass 3: Neighborhood blending along dominant morphological edge axis.
            static const char* kSmaaBlendFs =
                "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
                "precision highp float;\n"
                "#else\n"
                "precision mediump float;\n"
                "#endif\n"
                "varying vec2 vUv;\n"
                "uniform sampler2D uTex;\n"
                "uniform sampler2D uWeights;\n"
                "uniform vec2 uTexelSize;\n"
                "void main() {\n"
                "    vec4 wSelf  = texture2D(uWeights, vUv);\n"
                "    float wR    = texture2D(uWeights, vUv + vec2(uTexelSize.x, 0.0)).a;\n"
                "    float wB    = texture2D(uWeights, vUv + vec2(0.0, uTexelSize.y)).g;\n"
                "    vec4 a = vec4(wR, wB, wSelf.b, wSelf.r);\n"
                "    if (dot(a, vec4(1.0)) < 0.0001) {\n"
                "        gl_FragColor = texture2D(uTex, vUv);\n"
                "        return;\n"
                "    }\n"
                "    bool horz = max(a.x, a.z) > max(a.y, a.w);\n"
                "    vec2 off1 = horz ? vec2(a.x, 0.0) : vec2(0.0, a.y);\n"
                "    vec2 off2 = horz ? vec2(-a.z, 0.0) : vec2(0.0, -a.w);\n"
                "    vec2 blendW = horz ? vec2(a.x, a.z) : vec2(a.y, a.w);\n"
                "    float sumW = max(blendW.x + blendW.y, 0.0001);\n"
                "    blendW /= sumW;\n"
                "    vec4 c1 = texture2D(uTex, vUv + off1 * uTexelSize);\n"
                "    vec4 c2 = texture2D(uTex, vUv + off2 * uTexelSize);\n"
                "    gl_FragColor = c1 * blendW.x + c2 * blendW.y;\n"
                "}\n";

            smaa_edge_prog_ = compile_prog(kVs, kSmaaEdgeFs, "SMAA Edge");
            smaa_edge_u_tex_ = glGetUniformLocation(smaa_edge_prog_, "uTex");
            smaa_edge_u_texel_ = glGetUniformLocation(smaa_edge_prog_, "uTexelSize");

            smaa_weight_prog_ = compile_prog(kVs, kSmaaWeightFs, "SMAA Weight");
            smaa_weight_u_edges_ = glGetUniformLocation(smaa_weight_prog_, "uEdges");
            smaa_weight_u_texel_ = glGetUniformLocation(smaa_weight_prog_, "uTexelSize");

            smaa_blend_prog_ = compile_prog(kVs, kSmaaBlendFs, "SMAA Blend");
            smaa_blend_u_tex_ = glGetUniformLocation(smaa_blend_prog_, "uTex");
            smaa_blend_u_weights_ = glGetUniformLocation(smaa_blend_prog_, "uWeights");
            smaa_blend_u_texel_ = glGetUniformLocation(smaa_blend_prog_, "uTexelSize");
        }

        if (!blit_prog_) {
            static const char* kFs =
                "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
                "precision highp float;\n"
                "#else\n"
                "precision mediump float;\n"
                "#endif\n"
                "varying vec2 vUv;\n"
                "uniform sampler2D uTex;\n"
                "uniform vec2 uTexelSize;\n"
                "uniform vec2 uSrcSize;\n"
                "uniform float uScaleFilter;\n"
                "uniform float uSharpen;\n"
                "uniform float uGamma;\n"
                "uniform float uContrast;\n"
                "uniform float uVibrance;\n"
                "uniform float uTonemap;\n"
                "float luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }\n"
                "vec4 catmullRomW(float f) {\n"
                "    float f2 = f * f;\n"
                "    float f3 = f2 * f;\n"
                "    return vec4(\n"
                "        -0.5 * f3 + f2 - 0.5 * f,\n"
                "         1.5 * f3 - 2.5 * f2 + 1.0,\n"
                "        -1.5 * f3 + 2.0 * f2 + 0.5 * f,\n"
                "         0.5 * f3 - 0.5 * f2);\n"
                "}\n"
                "float lanczos2W(float x) {\n"
                "    float ax = abs(x);\n"
                "    if (ax < 0.0001) return 1.0;\n"
                "    if (ax >= 2.0) return 0.0;\n"
                "    float px = 3.14159265 * ax;\n"
                "    return (sin(px) / px) * (sin(0.5 * px) / (0.5 * px));\n"
                "}\n"
                "vec3 sample4x4(vec2 uv, bool useLanczos) {\n"
                "    vec2 pos = uv * uSrcSize - 0.5;\n"
                "    vec2 base = floor(pos);\n"
                "    vec2 f = pos - base;\n"
                "    vec4 wx = useLanczos\n"
                "        ? vec4(lanczos2W(f.x + 1.0), lanczos2W(f.x), lanczos2W(1.0 - f.x), lanczos2W(2.0 - f.x))\n"
                "        : catmullRomW(f.x);\n"
                "    vec4 wy = useLanczos\n"
                "        ? vec4(lanczos2W(f.y + 1.0), lanczos2W(f.y), lanczos2W(1.0 - f.y), lanczos2W(2.0 - f.y))\n"
                "        : catmullRomW(f.y);\n"
                "    vec3 acc = vec3(0.0);\n"
                "    float wSum = 0.0;\n"
                "    vec3 minC = vec3(1.0);\n"
                "    vec3 maxC = vec3(0.0);\n"
                "    for (int j = 0; j < 4; ++j) {\n"
                "        float wj = (j == 0) ? wy.x : ((j == 1) ? wy.y : ((j == 2) ? wy.z : wy.w));\n"
                "        float sy = clamp((base.y + float(j) - 0.5) * uTexelSize.y, 0.5 * uTexelSize.y, 1.0 - 0.5 * uTexelSize.y);\n"
                "        for (int i = 0; i < 4; ++i) {\n"
                "            float wi = (i == 0) ? wx.x : ((i == 1) ? wx.y : ((i == 2) ? wx.z : wx.w));\n"
                "            float sx = clamp((base.x + float(i) - 0.5) * uTexelSize.x, 0.5 * uTexelSize.x, 1.0 - 0.5 * uTexelSize.x);\n"
                "            vec3 tap = texture2D(uTex, vec2(sx, sy)).rgb;\n"
                "            float w = wi * wj;\n"
                "            acc += tap * w;\n"
                "            wSum += w;\n"
                "            if ((i == 1 || i == 2) && (j == 1 || j == 2)) {\n"
                "                minC = min(minC, tap);\n"
                "                maxC = max(maxC, tap);\n"
                "            }\n"
                "        }\n"
                "    }\n"
                "    return clamp(acc / max(wSum, 0.0001), minC, maxC);\n"
                "}\n"
                "void fsrAccumDir(inout vec2 dir, inout float len, vec2 pp, float lB, float lD, float lE, float lF, float lH, float w) {\n"
                "    float dc = lF - lD;\n"
                "    float lX = max(abs(lF - lE), abs(lE - lD));\n"
                "    float dirX = dc;\n"
                "    float lenX = (lX > 0.0001) ? clamp(abs(dc) / lX, 0.0, 1.0) : 0.0;\n"
                "    float dy = lH - lB;\n"
                "    float lY = max(abs(lH - lE), abs(lE - lB));\n"
                "    float dirY = dy;\n"
                "    float lenY = (lY > 0.0001) ? clamp(abs(dy) / lY, 0.0, 1.0) : 0.0;\n"
                "    dir += vec2(dirX, dirY) * w;\n"
                "    len += (lenX * lenX + lenY * lenY) * 0.5 * w;\n"
                "}\n"
                "void fsrTap(inout vec3 aC, inout float aW, vec2 off, vec2 dir, vec2 len2, float lob, float clp, vec3 c) {\n"
                "    vec2 v = vec2(dot(off, dir), dot(off, vec2(-dir.y, dir.x))) * len2;\n"
                "    float d2 = min(dot(v, v), clp);\n"
                "    float wB = 0.4 * d2 - 1.0;\n"
                "    float wA = lob * d2 - 1.0;\n"
                "    wB *= wB; wA *= wA;\n"
                "    wB = 1.5625 * wB - 0.5625;\n"
                "    float w = wB * wA;\n"
                "    aC += c * w;\n"
                "    aW += w;\n"
                "}\n"
                "vec3 sampleFsrEasu(vec2 uv) {\n"
                "    vec2 pp = uv * uSrcSize - 0.5;\n"
                "    vec2 fp = floor(pp);\n"
                "    vec2 f = pp - fp;\n"
                "    vec2 p0 = (fp + 0.5) * uTexelSize;\n"
                "    vec3 b = texture2D(uTex, p0 + vec2( 0.0, -1.0) * uTexelSize).rgb;\n"
                "    vec3 c = texture2D(uTex, p0 + vec2( 1.0, -1.0) * uTexelSize).rgb;\n"
                "    vec3 e = texture2D(uTex, p0 + vec2(-1.0,  0.0) * uTexelSize).rgb;\n"
                "    vec3 F = texture2D(uTex, p0).rgb;\n"
                "    vec3 g = texture2D(uTex, p0 + vec2( 1.0,  0.0) * uTexelSize).rgb;\n"
                "    vec3 h = texture2D(uTex, p0 + vec2( 2.0,  0.0) * uTexelSize).rgb;\n"
                "    vec3 i = texture2D(uTex, p0 + vec2(-1.0,  1.0) * uTexelSize).rgb;\n"
                "    vec3 j = texture2D(uTex, p0 + vec2( 0.0,  1.0) * uTexelSize).rgb;\n"
                "    vec3 k = texture2D(uTex, p0 + vec2( 1.0,  1.0) * uTexelSize).rgb;\n"
                "    vec3 l = texture2D(uTex, p0 + vec2( 2.0,  1.0) * uTexelSize).rgb;\n"
                "    vec3 n = texture2D(uTex, p0 + vec2( 0.0,  2.0) * uTexelSize).rgb;\n"
                "    vec3 o = texture2D(uTex, p0 + vec2( 1.0,  2.0) * uTexelSize).rgb;\n"
                "    float bL = luma(b), cL = luma(c), eL = luma(e), fL = luma(F);\n"
                "    float gL = luma(g), hL = luma(h), iL = luma(i), jL = luma(j);\n"
                "    float kL = luma(k), lL = luma(l), nL = luma(n), oL = luma(o);\n"
                "    vec2 dir = vec2(0.0);\n"
                "    float len = 0.0;\n"
                "    fsrAccumDir(dir, len, f, bL, eL, fL, gL, jL, (1.0 - f.x) * (1.0 - f.y));\n"
                "    fsrAccumDir(dir, len, f, cL, fL, gL, hL, kL, f.x * (1.0 - f.y));\n"
                "    fsrAccumDir(dir, len, f, fL, iL, jL, kL, nL, (1.0 - f.x) * f.y);\n"
                "    fsrAccumDir(dir, len, f, gL, jL, kL, lL, oL, f.x * f.y);\n"
                "    float dirR = dot(dir, dir);\n"
                "    if (dirR < 0.00001) { dir = vec2(1.0, 0.0); } else { dir *= inversesqrt(dirR); }\n"
                "    len = clamp(len, 0.0, 1.0);\n"
                "    float stretch = (dir.x * dir.x + dir.y * dir.y) / max(abs(dir.x), abs(dir.y));\n"
                "    vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);\n"
                "    float lob = 0.5 + (0.29 - 0.5) * len;\n"
                "    float clp = 1.0 / lob;\n"
                "    vec3 min4 = min(min(F, g), min(j, k));\n"
                "    vec3 max4 = max(max(F, g), max(j, k));\n"
                "    vec3 aC = vec3(0.0); float aW = 0.0;\n"
                "    fsrTap(aC, aW, vec2( 0.0, -1.0) - f, dir, len2, lob, clp, b);\n"
                "    fsrTap(aC, aW, vec2( 1.0, -1.0) - f, dir, len2, lob, clp, c);\n"
                "    fsrTap(aC, aW, vec2(-1.0,  0.0) - f, dir, len2, lob, clp, e);\n"
                "    fsrTap(aC, aW, vec2( 0.0,  0.0) - f, dir, len2, lob, clp, F);\n"
                "    fsrTap(aC, aW, vec2( 1.0,  0.0) - f, dir, len2, lob, clp, g);\n"
                "    fsrTap(aC, aW, vec2( 2.0,  0.0) - f, dir, len2, lob, clp, h);\n"
                "    fsrTap(aC, aW, vec2(-1.0,  1.0) - f, dir, len2, lob, clp, i);\n"
                "    fsrTap(aC, aW, vec2( 0.0,  1.0) - f, dir, len2, lob, clp, j);\n"
                "    fsrTap(aC, aW, vec2( 1.0,  1.0) - f, dir, len2, lob, clp, k);\n"
                "    fsrTap(aC, aW, vec2( 2.0,  1.0) - f, dir, len2, lob, clp, l);\n"
                "    fsrTap(aC, aW, vec2( 0.0,  2.0) - f, dir, len2, lob, clp, n);\n"
                "    fsrTap(aC, aW, vec2( 1.0,  2.0) - f, dir, len2, lob, clp, o);\n"
                "    return clamp(aC / max(aW, 0.0001), min4, max4);\n"
                "}\n"
                "vec3 applySharpen(vec2 uv, vec3 baseCol, float strength, bool useRcas) {\n"
                "    vec3 c0 = texture2D(uTex, uv).rgb;\n"
                "    vec3 n  = texture2D(uTex, uv + vec2( 0.0, -1.0) * uTexelSize).rgb;\n"
                "    vec3 s  = texture2D(uTex, uv + vec2( 0.0,  1.0) * uTexelSize).rgb;\n"
                "    vec3 e  = texture2D(uTex, uv + vec2( 1.0,  0.0) * uTexelSize).rgb;\n"
                "    vec3 w  = texture2D(uTex, uv + vec2(-1.0,  0.0) * uTexelSize).rgb;\n"
                "    if (useRcas) {\n"
                "        float bL = luma(n), dL = luma(w), eL = luma(c0), fL = luma(e), hL = luma(s);\n"
                "        float nz = clamp(abs(0.25 * (bL + dL + fL + hL) - eL) / max(max(max(bL, dL), max(eL, max(fL, hL))) - min(min(bL, dL), min(eL, min(fL, hL))), 0.0001), 0.0, 1.0);\n"
                "        float mn4 = min(min(bL, dL), min(fL, hL));\n"
                "        float mx4 = max(max(bL, dL), max(fL, hL));\n"
                "        float hitMin = min(mn4, eL) / max(4.0 * mx4, 0.0001);\n"
                "        float hitMax = (1.0 - max(mx4, eL)) / max(4.0 * mn4 - 4.0, -4.0);\n"
                "        float lobe = max(-hitMin, hitMax);\n"
                "        float sharp = clamp(lobe, -0.18, 0.0) * strength * (1.0 - 0.5 * nz);\n"
                "        vec3 rcasC = clamp((c0 + (n + s + e + w) * sharp) / (1.0 + 4.0 * sharp), 0.0, 1.0);\n"
                "        return clamp(baseCol + (rcasC - c0), 0.0, 1.0);\n"
                "    }\n"
                "    vec3 mn = min(c0, min(min(n, s), min(e, w)));\n"
                "    vec3 mx = max(c0, max(max(n, s), max(e, w)));\n"
                "    vec3 amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, vec3(0.0001)), 0.0, 1.0));\n"
                "    vec3 weight = amp * (-0.125 * strength);\n"
                "    vec3 casC = clamp((c0 + (n + s + e + w) * weight) / (1.0 + 4.0 * weight), 0.0, 1.0);\n"
                "    return clamp(baseCol + (casC - c0), 0.0, 1.0);\n"
                "}\n"
                "vec3 tonemapAces(vec3 c) {\n"
                "    vec3 x = pow(max(c, vec3(0.0)), vec3(2.2)) * 1.15;\n"
                "    x = clamp((x * (2.51 * x + 0.03)) / (x * (2.43 * x + 0.59) + 0.14), 0.0, 1.0);\n"
                "    return pow(x, vec3(1.0 / 2.2));\n"
                "}\n"
                "vec3 tonemapFilmic(vec3 c) {\n"
                "    vec3 x = pow(max(c, vec3(0.0)), vec3(2.2)) * 2.2;\n"
                "    vec3 curr = ((x * (0.15 * x + 0.05) + 0.004) / (x * (0.15 * x + 0.50) + 0.06)) - 0.02 / 0.30;\n"
                "    float w = 2.6;\n"
                "    float ws = 1.0 / (((w * (0.15 * w + 0.05) + 0.004) / (w * (0.15 * w + 0.50) + 0.06)) - 0.02 / 0.30);\n"
                "    return pow(clamp(curr * ws, 0.0, 1.0), vec3(1.0 / 2.2));\n"
                "}\n"
                "void main() {\n"
                "    vec4 base = texture2D(uTex, vUv);\n"
                "    vec3 col = base.rgb;\n"
                "    if (uScaleFilter > 0.5 && uScaleFilter < 1.5) {\n"
                "        col = sample4x4(vUv, false);\n"
                "    } else if (uScaleFilter > 1.5 && uScaleFilter < 2.5) {\n"
                "        col = sample4x4(vUv, true);\n"
                "    } else if (uScaleFilter > 2.5 && uScaleFilter < 3.5) {\n"
                "        col = sampleFsrEasu(vUv);\n"
                "    }\n"
                "    if (uSharpen > 0.001) {\n"
                "        bool useRcas = (uScaleFilter > 2.5 && uScaleFilter < 3.5);\n"
                "        col = applySharpen(vUv, col, uSharpen, useRcas);\n"
                "    }\n"
                "    if (abs(uContrast - 1.0) > 0.001) {\n"
                "        col = clamp((col - 0.5) * uContrast + 0.5, 0.0, 1.0);\n"
                "    }\n"
                "    if (abs(uVibrance) > 0.001) {\n"
                "        float l = luma(col);\n"
                "        float mx = max(col.r, max(col.g, col.b));\n"
                "        float mn = min(col.r, min(col.g, col.b));\n"
                "        float sat = mx - mn;\n"
                "        float coeff = uVibrance * (1.0 - sat * step(0.0, uVibrance));\n"
                "        col = clamp(mix(vec3(l), col, 1.0 + coeff), 0.0, 1.0);\n"
                "    }\n"
                "    if (uTonemap > 0.5) {\n"
                "        col = (uTonemap < 1.5) ? tonemapAces(col) : tonemapFilmic(col);\n"
                "    }\n"
                "    if (abs(uGamma - 1.0) > 0.001) {\n"
                "        vec3 invG = vec3(1.0 / max(uGamma, 0.25));\n"
                "        col = pow(max(col, vec3(0.000001)), invG) * step(vec3(0.00001), col);\n"
                "    }\n"
                "    gl_FragColor = vec4(col, base.a);\n"
                "}\n";
            blit_prog_ = compile_prog(kVs, kFs, "Post-process blit");
            blit_u_tex_ = glGetUniformLocation(blit_prog_, "uTex");
            blit_u_texel_ = glGetUniformLocation(blit_prog_, "uTexelSize");
            blit_u_src_size_ = glGetUniformLocation(blit_prog_, "uSrcSize");
            blit_u_scale_filter_ = glGetUniformLocation(blit_prog_, "uScaleFilter");
            blit_u_sharpen_ = glGetUniformLocation(blit_prog_, "uSharpen");
            blit_u_gamma_ = glGetUniformLocation(blit_prog_, "uGamma");
            blit_u_contrast_ = glGetUniformLocation(blit_prog_, "uContrast");
            blit_u_vibrance_ = glGetUniformLocation(blit_prog_, "uVibrance");
            blit_u_tonemap_ = glGetUniformLocation(blit_prog_, "uTonemap");
        }

        if (!blit_vbo_) {
            static const float kQuad[8] = { -1.f, -1.f,  1.f, -1.f,  -1.f, 1.f,  1.f, 1.f };
            GLint prev_buf = 0;
            glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev_buf);
            glGenBuffers(1, &blit_vbo_);
            glBindBuffer(GL_ARRAY_BUFFER, blit_vbo_);
            glBufferData(GL_ARRAY_BUFFER, sizeof(kQuad), kQuad, GL_STATIC_DRAW);
            glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prev_buf));
        }
    }

    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_tex));
    glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(prev_rb));
    glBindFramebuffer(GL_FRAMEBUFFER, ActiveDefaultFbo() ? ActiveDefaultFbo() : static_cast<GLuint>(prev_fbo));
}

void GlesBridge::GetPresentRect(int& out_x, int& out_y, int& out_w, int& out_h) const {
    int ww = std::max(1, window_w_);
    int wh = std::max(1, window_h_);
    int rw = std::max(1, render_w_);
    int rh = std::max(1, render_h_);
    double win_aspect = static_cast<double>(ww) / wh;
    double ren_aspect = static_cast<double>(rw) / rh;
    if (std::fabs(win_aspect - ren_aspect) < 0.015) {
        out_x = 0; out_y = 0; out_w = ww; out_h = wh;
        return;
    }
    if (win_aspect > ren_aspect) {
        out_h = wh;
        out_w = std::clamp(static_cast<int>(std::lround(wh * ren_aspect)), 1, ww);
        out_x = (ww - out_w) / 2;
        out_y = 0;
    } else {
        out_w = ww;
        out_h = std::clamp(static_cast<int>(std::lround(ww / ren_aspect)), 1, wh);
        out_x = 0;
        out_y = (wh - out_h) / 2;
    }
}

void GlesBridge::BlitScaleFboToBackbuffer() {
    if (!scale_fbo_ || !blit_prog_) return;

    // Keep backbuffer dimensions synced to live Win32 client area on resize/fullscreen switches.
    RECT client_rc{};
    if (hwnd_ && GetClientRect(hwnd_, &client_rc)) {
        int cw = client_rc.right - client_rc.left;
        int ch = client_rc.bottom - client_rc.top;
        if (cw > 0 && ch > 0) {
            window_w_ = cw;
            window_h_ = ch;
        }
    }

    // Save state touched by fullscreen blit (including OES VAO, Vertex Attrib 0, and instancing divisor!)
    static auto fn_bind_vao = reinterpret_cast<PFNGLBINDVERTEXARRAYOESPROC>(eglGetProcAddress("glBindVertexArrayOES"));
    static auto fn_attrib_div = reinterpret_cast<void(GL_APIENTRY*)(GLuint, GLuint)>(
        eglGetProcAddress("glVertexAttribDivisorANGLE"));
    GLint prev_vao = 0;
    if (fn_bind_vao) {
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING_OES, &prev_vao);
        if (prev_vao != 0) fn_bind_vao(0);
    }

    GLint prev_fbo = 0, prev_prog = 0, prev_tex = 0, prev_act = 0, prev_abuf = 0;
    GLint prev_vp[4] = {};
    GLfloat prev_clear[4] = {};
    GLint prev_va0_enabled = 0, prev_va0_size = 4, prev_va0_type = GL_FLOAT;
    GLint prev_va0_norm = 0, prev_va0_stride = 0, prev_va0_buf = 0, prev_va0_div = 0;
    void* prev_va0_ptr = nullptr;
    GLboolean prev_scissor = glIsEnabled(GL_SCISSOR_TEST);
    GLboolean prev_depth = glIsEnabled(GL_DEPTH_TEST);
    GLboolean prev_blend = glIsEnabled(GL_BLEND);
    GLboolean prev_cull = glIsEnabled(GL_CULL_FACE);
    GLboolean prev_stencil = glIsEnabled(GL_STENCIL_TEST);
    GLboolean prev_cmask[4] = {1, 1, 1, 1};
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
    glGetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_act);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev_abuf);
    glGetIntegerv(GL_VIEWPORT, prev_vp);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, prev_clear);
    glGetBooleanv(GL_COLOR_WRITEMASK, prev_cmask);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &prev_va0_enabled);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_SIZE, &prev_va0_size);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_TYPE, &prev_va0_type);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &prev_va0_norm);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &prev_va0_stride);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &prev_va0_buf);
    glGetVertexAttribPointerv(0, GL_VERTEX_ATTRIB_ARRAY_POINTER, &prev_va0_ptr);
    if (fn_attrib_div) {
        glGetVertexAttribiv(0, 0x88FE /* GL_VERTEX_ATTRIB_ARRAY_DIVISOR_ANGLE */, &prev_va0_div);
    }

    GLint prev_tex1 = 0;
    glActiveTexture(GL_TEXTURE1);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex1);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);

    int vx = 0, vy = 0, vw = window_w_, vh = window_h_;
    GetPresentRect(vx, vy, vw, vh);

    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

    // Resolve multisampled hardware MSAA FBO into single-sampled scale_color_tex_ first.
    if (msaa_fbo_) {
        ResolveMsaaFbo();
    }

    glBindBuffer(GL_ARRAY_BUFFER, blit_vbo_);
    glEnableVertexAttribArray(0);
    if (fn_attrib_div && prev_va0_div != 0) fn_attrib_div(0, 0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);

    const float texel_x = 1.0f / static_cast<float>(std::max(1, render_w_));
    const float texel_y = 1.0f / static_cast<float>(std::max(1, render_h_));

    // Pass 1: Post-process AA (FXAA or 3-pass SMAA 1x) into intermediate pp_fbo_.
    const AntiAliasingMode aa = EffectiveAaMode();
    GLuint src_tex = scale_color_tex_;
    if (aa == AntiAliasingMode::Fxaa && pp_fbo_ && fxaa_prog_) {
        glBindFramebuffer(GL_FRAMEBUFFER, pp_fbo_);
        glViewport(0, 0, render_w_, render_h_);
        glUseProgram(fxaa_prog_);
        glBindTexture(GL_TEXTURE_2D, scale_color_tex_);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        if (fxaa_u_tex_ >= 0) glUniform1i(fxaa_u_tex_, 0);
        if (fxaa_u_texel_ >= 0) glUniform2f(fxaa_u_texel_, texel_x, texel_y);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        src_tex = pp_color_tex_;
    } else if (aa == AntiAliasingMode::Smaa && pp_fbo_ && smaa_edges_fbo_ && smaa_weights_fbo_ &&
               smaa_edge_prog_ && smaa_weight_prog_ && smaa_blend_prog_) {
        glViewport(0, 0, render_w_, render_h_);
        // SMAA Pass 1: Edges
        glBindFramebuffer(GL_FRAMEBUFFER, smaa_edges_fbo_);
        glUseProgram(smaa_edge_prog_);
        glBindTexture(GL_TEXTURE_2D, scale_color_tex_);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        if (smaa_edge_u_tex_ >= 0) glUniform1i(smaa_edge_u_tex_, 0);
        if (smaa_edge_u_texel_ >= 0) glUniform2f(smaa_edge_u_texel_, texel_x, texel_y);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        // SMAA Pass 2: Morphological weights
        glBindFramebuffer(GL_FRAMEBUFFER, smaa_weights_fbo_);
        glUseProgram(smaa_weight_prog_);
        glBindTexture(GL_TEXTURE_2D, smaa_edges_tex_);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        if (smaa_weight_u_edges_ >= 0) glUniform1i(smaa_weight_u_edges_, 0);
        if (smaa_weight_u_texel_ >= 0) glUniform2f(smaa_weight_u_texel_, texel_x, texel_y);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        // SMAA Pass 3: Neighborhood blend into pp_fbo_
        glBindFramebuffer(GL_FRAMEBUFFER, pp_fbo_);
        glUseProgram(smaa_blend_prog_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, scale_color_tex_);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, smaa_weights_tex_);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        if (smaa_blend_u_tex_ >= 0) glUniform1i(smaa_blend_u_tex_, 0);
        if (smaa_blend_u_weights_ >= 0) glUniform1i(smaa_blend_u_weights_, 1);
        if (smaa_blend_u_texel_ >= 0) glUniform2f(smaa_blend_u_texel_, texel_x, texel_y);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glActiveTexture(GL_TEXTURE0);
        src_tex = pp_color_tex_;
    }

    // Pass 2: Scaling filter, CAS/RCAS sharpening, contrast, vibrance, tonemap, and gamma to backbuffer.
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (vx > 0 || vy > 0 || vw < window_w_ || vh < window_h_) {
        glViewport(0, 0, window_w_, window_h_);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glClearColor(prev_clear[0], prev_clear[1], prev_clear[2], prev_clear[3]);
    }
    glViewport(vx, vy, vw, vh);

    glUseProgram(blit_prog_);
    glBindTexture(GL_TEXTURE_2D, src_tex);
    const GLint filter_mode = (cfg_.scaling_filter == ScalingFilter::Nearest) ? GL_NEAREST : GL_LINEAR;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter_mode);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter_mode);
    if (blit_u_tex_ >= 0) glUniform1i(blit_u_tex_, 0);
    if (blit_u_texel_ >= 0) glUniform2f(blit_u_texel_, texel_x, texel_y);
    if (blit_u_src_size_ >= 0) glUniform2f(blit_u_src_size_, static_cast<float>(std::max(1, render_w_)), static_cast<float>(std::max(1, render_h_)));
    if (blit_u_scale_filter_ >= 0) glUniform1f(blit_u_scale_filter_, static_cast<float>(static_cast<int>(cfg_.scaling_filter)));
    if (blit_u_sharpen_ >= 0) glUniform1f(blit_u_sharpen_, std::clamp(cfg_.sharpen, 0.0f, 1.0f));
    if (blit_u_gamma_ >= 0) glUniform1f(blit_u_gamma_, std::clamp(cfg_.gamma, 0.50f, 1.80f));
    if (blit_u_contrast_ >= 0) glUniform1f(blit_u_contrast_, std::clamp(cfg_.contrast, 0.50f, 1.50f));
    if (blit_u_vibrance_ >= 0) glUniform1f(blit_u_vibrance_, std::clamp(cfg_.vibrance, -0.50f, 1.0f));
    if (blit_u_tonemap_ >= 0) glUniform1f(blit_u_tonemap_, static_cast<float>(static_cast<int>(cfg_.tonemap)));
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    // Restore Vertex Attrib 0, VAO, and GL state
    if (fn_attrib_div && prev_va0_div != 0) fn_attrib_div(0, static_cast<GLuint>(prev_va0_div));
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prev_va0_buf));
    glVertexAttribPointer(0, prev_va0_size, static_cast<GLenum>(prev_va0_type),
                          static_cast<GLboolean>(prev_va0_norm), prev_va0_stride, prev_va0_ptr);
    if (!prev_va0_enabled) glDisableVertexAttribArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prev_abuf));
    if (fn_bind_vao && prev_vao != 0) fn_bind_vao(static_cast<GLuint>(prev_vao));

    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_tex1));
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_tex));
    glActiveTexture(static_cast<GLenum>(prev_act));
    glUseProgram(static_cast<GLuint>(prev_prog));
    glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
    glColorMask(prev_cmask[0], prev_cmask[1], prev_cmask[2], prev_cmask[3]);
    if (prev_scissor) glEnable(GL_SCISSOR_TEST);
    if (prev_depth) glEnable(GL_DEPTH_TEST);
    if (prev_blend) glEnable(GL_BLEND);
    if (prev_cull) glEnable(GL_CULL_FACE);
    if (prev_stencil) glEnable(GL_STENCIL_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prev_fbo));
}

bool GlesBridge::Resize(int window_w, int window_h) {
    if (window_w <= 0 || window_h <= 0) return false;
    window_w_ = window_w;
    window_h_ = window_h;
    if (fixed_render_h_ > 0) {
        // Keep UI/render height anchored to fixed_render_h_, capping height if ultrawide/4K would
        // exceed the 4096px width limit so the aspect ratio stays exact with zero black bars.
        double aspect = std::max(1.0, static_cast<double>(window_w_) / std::max(1, window_h_));
        int max_h = std::min(4080, static_cast<int>(std::floor(4096.0 / aspect)) & ~1);
        int new_rh = std::clamp(fixed_render_h_, 360, std::max(360, max_h));
        int min_rw = std::min(new_rh + 16, 4096);
        int new_rw = std::clamp(static_cast<int>(std::lround(new_rh * aspect)) & ~1,
                                min_rw, 4096);
        if (std::abs(new_rw - render_w_) < 4 && new_rh == render_h_) {
            return false;
        }
        render_w_ = new_rw;
        render_h_ = new_rh;
        if (context_) {
            RebuildScaleFbo();
        }
        return true;
    }
    float scale = std::clamp(cfg_.render_scale, 0.25f, 4.0f);
    int new_rw = std::max(2, static_cast<int>(std::lround(window_w_ * scale)) & ~1);
    int new_rh = std::max(2, static_cast<int>(std::lround(window_h_ * scale)) & ~1);
    bool changed = (new_rw != render_w_ || new_rh != render_h_);
    render_w_ = new_rw;
    render_h_ = new_rh;
    if (NeedsScaleFbo() && context_) {
        RebuildScaleFbo();
    }
    return changed;
}

void GlesBridge::SetVsync(bool enabled) {
    cfg_.vsync = enabled;
    if (display_) {
        eglSwapInterval(static_cast<EGLDisplay>(display_), enabled ? 1 : 0);
    }
}

void GlesBridge::SetOverlayText(const std::string& text) {
    if (text == overlay_text_) return;
    overlay_text_ = text;
    overlay_dirty_ = true;
}

void GlesBridge::SetInputTelemetry(bool visible, float steer, float throttle, float brake) {
    steer = std::clamp(steer, -1.0f, 1.0f);
    throttle = std::clamp(throttle, 0.0f, 1.0f);
    brake = std::clamp(brake, 0.0f, 1.0f);
    const bool changed = (visible != telemetry_visible_) ||
                         (visible && (std::fabs(steer - telemetry_steer_) > 0.005f ||
                                      std::fabs(throttle - telemetry_throttle_) > 0.005f ||
                                      std::fabs(brake - telemetry_brake_) > 0.005f));
    telemetry_visible_ = visible;
    telemetry_steer_ = steer;
    telemetry_throttle_ = throttle;
    telemetry_brake_ = brake;
    if (changed && visible) {
        telemetry_dirty_ = true;
    }
}

void GlesBridge::DestroyOverlay() {
    if (overlay_tex_) { glDeleteTextures(1, &overlay_tex_); overlay_tex_ = 0; }
    if (telemetry_tex_) { glDeleteTextures(1, &telemetry_tex_); telemetry_tex_ = 0; }
    if (overlay_prog_) { glDeleteProgram(overlay_prog_); overlay_prog_ = 0; }
    if (overlay_vbo_) { glDeleteBuffers(1, &overlay_vbo_); overlay_vbo_ = 0; }
    overlay_tex_w_ = 0;
    overlay_tex_h_ = 0;
    overlay_last_scale_ = 0;
    telemetry_tex_w_ = 0;
    telemetry_tex_h_ = 0;
    telemetry_last_scale_ = 0;
}

namespace {

// Compact 5x7 bitmap font (7 rows, bit 4 = left .. bit 0 = right) for the in-game overlay.
const uint8_t* LookupOverlayGlyph5x7(char c) {
    static constexpr uint8_t kBlank[7]   = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    static constexpr uint8_t kDigits[10][7] = {
        {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, // 0
        {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}, // 1
        {0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F}, // 2
        {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}, // 3
        {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, // 4
        {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}, // 5
        {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, // 6
        {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}, // 7
        {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, // 8
        {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}, // 9
    };
    static constexpr uint8_t kUpper[26][7] = {
        {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, // A
        {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}, // B
        {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}, // C
        {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C}, // D
        {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}, // E
        {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}, // F
        {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}, // G
        {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, // H
        {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, // I
        {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C}, // J
        {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}, // K
        {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}, // L
        {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}, // M
        {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11}, // N
        {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, // O
        {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}, // P
        {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}, // Q
        {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}, // R
        {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}, // S
        {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}, // T
        {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, // U
        {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}, // V
        {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11}, // W
        {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}, // X
        {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}, // Y
        {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}, // Z
    };
    static constexpr uint8_t kLower[26][7] = {
        {0x00, 0x00, 0x0E, 0x01, 0x0F, 0x11, 0x0F}, // a
        {0x10, 0x10, 0x1E, 0x11, 0x11, 0x11, 0x1E}, // b
        {0x00, 0x00, 0x0E, 0x10, 0x10, 0x10, 0x0E}, // c
        {0x01, 0x01, 0x0F, 0x11, 0x11, 0x11, 0x0F}, // d
        {0x00, 0x00, 0x0E, 0x11, 0x1F, 0x10, 0x0E}, // e
        {0x06, 0x08, 0x1C, 0x08, 0x08, 0x08, 0x08}, // f
        {0x00, 0x00, 0x0F, 0x11, 0x0F, 0x01, 0x0E}, // g
        {0x10, 0x10, 0x1E, 0x11, 0x11, 0x11, 0x11}, // h
        {0x04, 0x00, 0x0C, 0x04, 0x04, 0x04, 0x0E}, // i
        {0x02, 0x00, 0x06, 0x02, 0x02, 0x12, 0x0C}, // j
        {0x10, 0x10, 0x12, 0x14, 0x18, 0x14, 0x12}, // k
        {0x0C, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, // l
        {0x00, 0x00, 0x1A, 0x15, 0x15, 0x11, 0x11}, // m
        {0x00, 0x00, 0x1E, 0x11, 0x11, 0x11, 0x11}, // n
        {0x00, 0x00, 0x0E, 0x11, 0x11, 0x11, 0x0E}, // o
        {0x00, 0x00, 0x1E, 0x11, 0x1E, 0x10, 0x10}, // p
        {0x00, 0x00, 0x0F, 0x11, 0x0F, 0x01, 0x01}, // q
        {0x00, 0x00, 0x16, 0x19, 0x10, 0x10, 0x10}, // r
        {0x00, 0x00, 0x0F, 0x10, 0x0E, 0x01, 0x1E}, // s
        {0x08, 0x08, 0x1C, 0x08, 0x08, 0x09, 0x06}, // t
        {0x00, 0x00, 0x11, 0x11, 0x11, 0x13, 0x0D}, // u
        {0x00, 0x00, 0x11, 0x11, 0x11, 0x0A, 0x04}, // v
        {0x00, 0x00, 0x11, 0x11, 0x15, 0x15, 0x0A}, // w
        {0x00, 0x00, 0x11, 0x0A, 0x04, 0x0A, 0x11}, // x
        {0x00, 0x00, 0x11, 0x11, 0x0F, 0x01, 0x0E}, // y
        {0x00, 0x00, 0x1F, 0x02, 0x04, 0x08, 0x1F}, // z
    };
    static constexpr uint8_t kDot[7]     = {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C};
    static constexpr uint8_t kComma[7]   = {0x00, 0x00, 0x00, 0x00, 0x04, 0x04, 0x08};
    static constexpr uint8_t kColon[7]   = {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00};
    static constexpr uint8_t kPipe[7]    = {0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04};
    static constexpr uint8_t kPercent[7] = {0x19, 0x19, 0x02, 0x04, 0x08, 0x13, 0x13};
    static constexpr uint8_t kSlash[7]   = {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10};
    static constexpr uint8_t kMinus[7]   = {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00};
    static constexpr uint8_t kPlus[7]    = {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00};
    static constexpr uint8_t kUnder[7]   = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F};
    static constexpr uint8_t kLParen[7]  = {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02};
    static constexpr uint8_t kRParen[7]  = {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08};

    if (c >= '0' && c <= '9') return kDigits[c - '0'];
    if (c >= 'A' && c <= 'Z') return kUpper[c - 'A'];
    if (c >= 'a' && c <= 'z') return kLower[c - 'a'];
    switch (c) {
        case '.': return kDot;
        case ',': return kComma;
        case ':': return kColon;
        case '|': return kPipe;
        case '%': return kPercent;
        case '/': return kSlash;
        case '-': return kMinus;
        case '+': return kPlus;
        case '_': return kUnder;
        case '(': return kLParen;
        case ')': return kRParen;
        default:  return kBlank;
    }
}

void RasterizeOverlayPill(const std::string& text, int scale,
                          std::vector<uint8_t>& out_rgba, int& out_w, int& out_h) {
    // Split into lines on '\n' so the same pill can hold one or two lines.
    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) {
            lines.push_back(text.substr(pos));
            break;
        }
        lines.push_back(text.substr(pos, nl - pos));
        pos = nl + 1;
    }
    if (lines.empty()) {
        out_rgba.clear();
        out_w = out_h = 0;
        return;
    }

    size_t max_chars = 0;
    for (const auto& ln : lines) max_chars = std::max(max_chars, ln.size());
    if (max_chars == 0) {
        out_rgba.clear();
        out_w = out_h = 0;
        return;
    }

    const int char_adv = 6 * scale;
    const int glyph_h = 7 * scale;
    const int line_gap = 4 * scale;
    const int pad_x = 8 * scale;
    const int pad_y = 5 * scale;

    out_w = pad_x * 2 + static_cast<int>(max_chars) * char_adv - scale;
    out_h = pad_y * 2 + static_cast<int>(lines.size()) * glyph_h +
            static_cast<int>(lines.size() - 1) * line_gap;
    out_rgba.assign(static_cast<size_t>(out_w) * out_h * 4, 0);

    auto set_px = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        if (x < 0 || y < 0 || x >= out_w || y >= out_h) return;
        uint8_t* p = out_rgba.data() + (static_cast<size_t>(y) * out_w + x) * 4;
        p[0] = r; p[1] = g; p[2] = b; p[3] = a;
    };

    // Rounded pill background with subtle 1px border.
    const int radius = std::min(6, std::min(out_w, out_h) / 3);
    for (int y = 0; y < out_h; ++y) {
        for (int x = 0; x < out_w; ++x) {
            int dx = 0, dy = 0;
            if (x < radius) dx = radius - x;
            else if (x >= out_w - radius) dx = x - (out_w - 1 - radius);
            if (y < radius) dy = radius - y;
            else if (y >= out_h - radius) dy = y - (out_h - 1 - radius);
            const int d2 = dx * dx + dy * dy;
            if (d2 > radius * radius) continue;
            const bool border = (x == 0 || y == 0 || x == out_w - 1 || y == out_h - 1 ||
                                 (dx > 0 && dy > 0 && d2 >= (radius - 1) * (radius - 1)));
            if (border) {
                set_px(x, y, 255, 255, 255, 48);
            } else {
                set_px(x, y, 10, 14, 22, 198);
            }
        }
    }

    for (size_t li = 0; li < lines.size(); ++li) {
        const std::string& ln = lines[li];
        const int base_y = pad_y + static_cast<int>(li) * (glyph_h + line_gap);
        for (size_t ci = 0; ci < ln.size(); ++ci) {
            const char ch = ln[ci];
            const uint8_t* rows = LookupOverlayGlyph5x7(ch);
            const int base_x = pad_x + static_cast<int>(ci) * char_adv;
            const bool is_sep = (ch == '|');
            const uint8_t cr = is_sep ? 140 : 244;
            const uint8_t cg = is_sep ? 152 : 248;
            const uint8_t cb = is_sep ? 170 : 255;

            for (int pass = 0; pass < 2; ++pass) {
                const int off = (pass == 0) ? 1 : 0;
                const uint8_t pr = (pass == 0) ? 0 : cr;
                const uint8_t pg = (pass == 0) ? 0 : cg;
                const uint8_t pb = (pass == 0) ? 0 : cb;
                const uint8_t pa = (pass == 0) ? 210 : 255;
                for (int ry = 0; ry < 7; ++ry) {
                    const uint8_t bits = rows[ry];
                    for (int rx = 0; rx < 5; ++rx) {
                        if ((bits & (1u << (4 - rx))) == 0) continue;
                        for (int sy = 0; sy < scale; ++sy) {
                            for (int sx = 0; sx < scale; ++sx) {
                                set_px(base_x + rx * scale + sx + off,
                                       base_y + ry * scale + sy + off, pr, pg, pb, pa);
                            }
                        }
                    }
                }
            }
        }
    }
}

void RasterizeTelemetryPill(float steer, float throttle, float brake, int scale,
                            std::vector<uint8_t>& out_rgba, int& out_w, int& out_h) {
    out_w = 96 * scale;
    out_h = 22 * scale;
    out_rgba.assign(static_cast<size_t>(out_w) * out_h * 4, 0);

    auto set_px = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        if (x < 0 || y < 0 || x >= out_w || y >= out_h) return;
        uint8_t* p = out_rgba.data() + (static_cast<size_t>(y) * out_w + x) * 4;
        p[0] = r; p[1] = g; p[2] = b; p[3] = a;
    };
    auto fill_rect = [&](int x0, int y0, int x1, int y1, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        for (int y = std::max(0, y0); y < std::min(out_h, y1); ++y) {
            for (int x = std::max(0, x0); x < std::min(out_w, x1); ++x) {
                set_px(x, y, r, g, b, a);
            }
        }
    };

    const int radius = std::min(6 * scale / 2, out_h / 3);
    for (int y = 0; y < out_h; ++y) {
        for (int x = 0; x < out_w; ++x) {
            int dx = 0, dy = 0;
            if (x < radius) dx = radius - x;
            else if (x >= out_w - radius) dx = x - (out_w - 1 - radius);
            if (y < radius) dy = radius - y;
            else if (y >= out_h - radius) dy = y - (out_h - 1 - radius);
            const int d2 = dx * dx + dy * dy;
            if (d2 > radius * radius) continue;
            const bool border = (x == 0 || y == 0 || x == out_w - 1 || y == out_h - 1 ||
                                 (dx > 0 && dy > 0 && d2 >= (radius - 1) * (radius - 1)));
            if (border) set_px(x, y, 255, 255, 255, 48);
            else set_px(x, y, 10, 14, 22, 204);
        }
    }

    // Horizontal center-zero steering bar.
    const int sx0 = 8 * scale, sx1 = 64 * scale;
    const int sy0 = 7 * scale, sy1 = 15 * scale;
    const int scx = (sx0 + sx1) / 2;
    fill_rect(sx0, sy0, sx1, sy1, 255, 255, 255, 34);
    const int steer_px = static_cast<int>(std::lround(std::clamp(steer, -1.0f, 1.0f) * static_cast<float>(scx - sx0)));
    if (steer_px > 0) {
        fill_rect(scx, sy0, scx + steer_px, sy1, 56, 189, 248, 255);
    } else if (steer_px < 0) {
        fill_rect(scx + steer_px, sy0, scx, sy1, 56, 189, 248, 255);
    }
    fill_rect(scx - std::max(1, scale / 2), sy0 - scale, scx + std::max(1, scale / 2), sy1 + scale, 244, 248, 255, 220);

    // Vertical brake (red) and throttle (green) pedal bars filling bottom-up.
    const int py0 = 4 * scale, py1 = 18 * scale;
    const int ph = py1 - py0;
    const int bx0 = 71 * scale, bx1 = 78 * scale;
    const int tx0 = 82 * scale, tx1 = 89 * scale;
    fill_rect(bx0, py0, bx1, py1, 255, 255, 255, 34);
    fill_rect(tx0, py0, tx1, py1, 255, 255, 255, 34);

    const int bh = static_cast<int>(std::lround(std::clamp(brake, 0.0f, 1.0f) * static_cast<float>(ph)));
    if (bh > 0) fill_rect(bx0, py1 - bh, bx1, py1, 239, 68, 68, 255);

    const int th = static_cast<int>(std::lround(std::clamp(throttle, 0.0f, 1.0f) * static_cast<float>(ph)));
    if (th > 0) fill_rect(tx0, py1 - th, tx1, py1, 34, 197, 94, 255);
}

} // namespace

void GlesBridge::DrawOverlayToBackbuffer() {
    if (!context_ || (overlay_text_.empty() && !telemetry_visible_)) return;

    RECT client_rc{};
    if (hwnd_ && GetClientRect(hwnd_, &client_rc)) {
        const int cw = client_rc.right - client_rc.left;
        const int ch = client_rc.bottom - client_rc.top;
        if (cw > 0 && ch > 0) {
            window_w_ = cw;
            window_h_ = ch;
        }
    }
    if (window_w_ <= 0 || window_h_ <= 0) return;

    const int scale = (window_h_ >= 1440) ? 3 : 2;
    if (scale != overlay_last_scale_) {
        overlay_dirty_ = true;
    }
    if (scale != telemetry_last_scale_) {
        telemetry_dirty_ = true;
    }

    static auto fn_bind_vao = reinterpret_cast<PFNGLBINDVERTEXARRAYOESPROC>(eglGetProcAddress("glBindVertexArrayOES"));
    static auto fn_attrib_div = reinterpret_cast<void(GL_APIENTRY*)(GLuint, GLuint)>(
        eglGetProcAddress("glVertexAttribDivisorANGLE"));
    GLint prev_vao = 0;
    if (fn_bind_vao) {
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING_OES, &prev_vao);
        if (prev_vao != 0) fn_bind_vao(0);
    }

    GLint prev_fbo = 0, prev_prog = 0, prev_tex = 0, prev_act = 0, prev_abuf = 0, prev_unpack = 4;
    GLint prev_vp[4] = {};
    GLint prev_va0_enabled = 0, prev_va0_size = 4, prev_va0_type = GL_FLOAT;
    GLint prev_va0_norm = 0, prev_va0_stride = 0, prev_va0_buf = 0, prev_va0_div = 0;
    void* prev_va0_ptr = nullptr;
    GLint prev_src_rgb = GL_ONE, prev_dst_rgb = GL_ZERO, prev_src_a = GL_ONE, prev_dst_a = GL_ZERO;
    GLint prev_eq_rgb = GL_FUNC_ADD, prev_eq_a = GL_FUNC_ADD;
    GLboolean prev_scissor = glIsEnabled(GL_SCISSOR_TEST);
    GLboolean prev_depth = glIsEnabled(GL_DEPTH_TEST);
    GLboolean prev_blend = glIsEnabled(GL_BLEND);
    GLboolean prev_cull = glIsEnabled(GL_CULL_FACE);
    GLboolean prev_stencil = glIsEnabled(GL_STENCIL_TEST);
    GLboolean prev_cmask[4] = {1, 1, 1, 1};

    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
    glGetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_act);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev_abuf);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &prev_unpack);
    glGetIntegerv(GL_VIEWPORT, prev_vp);
    glGetBooleanv(GL_COLOR_WRITEMASK, prev_cmask);
    glGetIntegerv(GL_BLEND_SRC_RGB, &prev_src_rgb);
    glGetIntegerv(GL_BLEND_DST_RGB, &prev_dst_rgb);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &prev_src_a);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &prev_dst_a);
    glGetIntegerv(GL_BLEND_EQUATION_RGB, &prev_eq_rgb);
    glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &prev_eq_a);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &prev_va0_enabled);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_SIZE, &prev_va0_size);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_TYPE, &prev_va0_type);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &prev_va0_norm);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &prev_va0_stride);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &prev_va0_buf);
    glGetVertexAttribPointerv(0, GL_VERTEX_ATTRIB_ARRAY_POINTER, &prev_va0_ptr);
    if (fn_attrib_div) {
        glGetVertexAttribiv(0, 0x88FE /* GL_VERTEX_ATTRIB_ARRAY_DIVISOR_ANGLE */, &prev_va0_div);
    }

    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);

    if (!overlay_prog_) {
        static const char* kVs =
            "attribute vec2 aPos;\n"
            "varying vec2 vUv;\n"
            "void main() { vUv = vec2(aPos.x * 0.5 + 0.5, 0.5 - aPos.y * 0.5); gl_Position = vec4(aPos, 0.0, 1.0); }\n";
        static const char* kFs =
            "precision mediump float;\n"
            "varying vec2 vUv;\n"
            "uniform sampler2D uTex;\n"
            "void main() { gl_FragColor = texture2D(uTex, vUv); }\n";
        GLuint vs = glCreateShader(GL_VERTEX_SHADER);
        glShaderSource(vs, 1, &kVs, nullptr);
        glCompileShader(vs);
        GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
        glShaderSource(fs, 1, &kFs, nullptr);
        glCompileShader(fs);
        overlay_prog_ = glCreateProgram();
        glAttachShader(overlay_prog_, vs);
        glAttachShader(overlay_prog_, fs);
        glBindAttribLocation(overlay_prog_, 0, "aPos");
        glLinkProgram(overlay_prog_);
        glDeleteShader(vs);
        glDeleteShader(fs);

        static const float kQuad[8] = { -1.f, -1.f,  1.f, -1.f,  -1.f, 1.f,  1.f, 1.f };
        glGenBuffers(1, &overlay_vbo_);
        glBindBuffer(GL_ARRAY_BUFFER, overlay_vbo_);
        glBufferData(GL_ARRAY_BUFFER, sizeof(kQuad), kQuad, GL_STATIC_DRAW);
    }

    if (!overlay_text_.empty()) {
        if (!overlay_tex_) {
            glGenTextures(1, &overlay_tex_);
            glBindTexture(GL_TEXTURE_2D, overlay_tex_);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            overlay_dirty_ = true;
        }
        if (overlay_dirty_) {
            std::vector<uint8_t> rgba;
            int tw = 0, th = 0;
            RasterizeOverlayPill(overlay_text_, scale, rgba, tw, th);
            overlay_tex_w_ = tw;
            overlay_tex_h_ = th;
            overlay_last_scale_ = scale;
            overlay_dirty_ = false;
            if (tw > 0 && th > 0) {
                glBindTexture(GL_TEXTURE_2D, overlay_tex_);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tw, th, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
                glPixelStorei(GL_UNPACK_ALIGNMENT, prev_unpack);
            }
        }
    }

    if (telemetry_visible_) {
        if (!telemetry_tex_) {
            glGenTextures(1, &telemetry_tex_);
            glBindTexture(GL_TEXTURE_2D, telemetry_tex_);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            telemetry_dirty_ = true;
        }
        if (telemetry_dirty_) {
            std::vector<uint8_t> rgba;
            int tw = 0, th = 0;
            RasterizeTelemetryPill(telemetry_steer_, telemetry_throttle_, telemetry_brake_, scale, rgba, tw, th);
            telemetry_tex_w_ = tw;
            telemetry_tex_h_ = th;
            telemetry_last_scale_ = scale;
            telemetry_dirty_ = false;
            if (tw > 0 && th > 0) {
                glBindTexture(GL_TEXTURE_2D, telemetry_tex_);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tw, th, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
                glPixelStorei(GL_UNPACK_ALIGNMENT, prev_unpack);
            }
        }
    }

    const bool draw_text = !overlay_text_.empty() && overlay_tex_w_ > 0 && overlay_tex_h_ > 0;
    const bool draw_tel = telemetry_visible_ && telemetry_tex_w_ > 0 && telemetry_tex_h_ > 0;
    if (draw_text || draw_tel) {
        const int margin = (scale >= 3) ? 18 : 12;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_STENCIL_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glEnable(GL_BLEND);
        glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
        glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

        glUseProgram(overlay_prog_);
        glUniform1i(glGetUniformLocation(overlay_prog_, "uTex"), 0);
        glBindBuffer(GL_ARRAY_BUFFER, overlay_vbo_);
        glEnableVertexAttribArray(0);
        if (fn_attrib_div) fn_attrib_div(0, 0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);

        if (draw_text) {
            const int vp_x = margin;
            const int vp_y = std::max(0, window_h_ - margin - overlay_tex_h_);
            glViewport(vp_x, vp_y, overlay_tex_w_, overlay_tex_h_);
            glBindTexture(GL_TEXTURE_2D, overlay_tex_);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
        if (draw_tel) {
            const int vp_x = std::max(0, (window_w_ - telemetry_tex_w_) / 2);
            const int vp_y = margin;
            glViewport(vp_x, vp_y, telemetry_tex_w_, telemetry_tex_h_);
            glBindTexture(GL_TEXTURE_2D, telemetry_tex_);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
    }

    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prev_va0_buf));
    glVertexAttribPointer(0, prev_va0_size, static_cast<GLenum>(prev_va0_type),
                          static_cast<GLboolean>(prev_va0_norm), prev_va0_stride, prev_va0_ptr);
    if (!prev_va0_enabled) glDisableVertexAttribArray(0);
    if (fn_attrib_div) fn_attrib_div(0, static_cast<GLuint>(prev_va0_div));
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prev_abuf));
    if (fn_bind_vao && prev_vao != 0) fn_bind_vao(static_cast<GLuint>(prev_vao));

    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_tex));
    glActiveTexture(static_cast<GLenum>(prev_act));
    glUseProgram(static_cast<GLuint>(prev_prog));
    glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
    glColorMask(prev_cmask[0], prev_cmask[1], prev_cmask[2], prev_cmask[3]);
    glBlendEquationSeparate(static_cast<GLenum>(prev_eq_rgb), static_cast<GLenum>(prev_eq_a));
    glBlendFuncSeparate(static_cast<GLenum>(prev_src_rgb), static_cast<GLenum>(prev_dst_rgb),
                        static_cast<GLenum>(prev_src_a), static_cast<GLenum>(prev_dst_a));
    if (prev_scissor) glEnable(GL_SCISSOR_TEST);
    if (prev_depth) glEnable(GL_DEPTH_TEST);
    if (prev_blend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    if (prev_cull) glEnable(GL_CULL_FACE);
    if (prev_stencil) glEnable(GL_STENCIL_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prev_fbo));
}

void GlesBridge::SwapBuffers() {
    if (!display_ || !surface_) return;
    if (scale_fbo_) {
        BlitScaleFboToBackbuffer();
    }
    if (!overlay_text_.empty() || telemetry_visible_) {
        DrawOverlayToBackbuffer();
    }
    eglSwapBuffers(static_cast<EGLDisplay>(display_), static_cast<EGLSurface>(surface_));
    ++swap_count_;
    if (shader_cache_attached_ && (swap_count_ & 63u) == 0u) {
        g_blob_cache.MaybePeriodicFlush();
    }
    if (ActiveDefaultFbo()) {
        glBindFramebuffer(GL_FRAMEBUFFER, ActiveDefaultFbo());
    }
}

bool GlesBridge::ReadPixelsRgba(std::vector<uint8_t>& out_rgba, int& out_w, int& out_h,
                                bool from_backbuffer, bool include_overlay) {
    if (!context_) return false;
    GLint prev_fbo = 0, prev_pack = 4;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
    glGetIntegerv(GL_PACK_ALIGNMENT, &prev_pack);
    if (from_backbuffer) {
        if (scale_fbo_) {
            BlitScaleFboToBackbuffer();
        }
        if (include_overlay && (!overlay_text_.empty() || telemetry_visible_)) {
            DrawOverlayToBackbuffer();
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        out_w = window_w_;
        out_h = window_h_;
    } else {
        if (msaa_fbo_) {
            ResolveMsaaFbo();
        }
        glBindFramebuffer(GL_FRAMEBUFFER, scale_fbo_ ? scale_fbo_ : 0);
        out_w = scale_fbo_ ? render_w_ : window_w_;
        out_h = scale_fbo_ ? render_h_ : window_h_;
    }
    std::vector<uint8_t> raw(static_cast<size_t>(out_w) * out_h * 4);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, out_w, out_h, GL_RGBA, GL_UNSIGNED_BYTE, raw.data());
    glPixelStorei(GL_PACK_ALIGNMENT, prev_pack);
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prev_fbo));

    // Flip vertically from GL bottom-left to standard top-left image
    out_rgba.resize(raw.size());
    const size_t stride = static_cast<size_t>(out_w) * 4;
    for (int y = 0; y < out_h; ++y) {
        std::memcpy(out_rgba.data() + static_cast<size_t>(y) * stride,
                    raw.data() + static_cast<size_t>(out_h - 1 - y) * stride,
                    stride);
    }
    return true;
}

uint32_t GlesBridge::UploadRgbaTexture(const void* pixels, int img_w, int img_h, int tex_w, int tex_h, bool flip_y) {
    if (!context_ || !pixels || img_w <= 0 || img_h <= 0) return 0;
    if (tex_w < img_w) tex_w = img_w;
    if (tex_h < img_h) tex_h = img_h;

    std::vector<uint8_t> buf(static_cast<size_t>(tex_w) * tex_h * 4, 0);
    const auto* src = static_cast<const uint8_t*>(pixels);
    for (int y = 0; y < img_h; ++y) {
        int dst_y = flip_y ? (img_h - 1 - y) : y;
        std::memcpy(buf.data() + static_cast<size_t>(dst_y) * tex_w * 4,
                    src + static_cast<size_t>(y) * img_w * 4,
                    static_cast<size_t>(img_w) * 4);
    }

    GLint prev_tex = 0, prev_unpack = 4;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &prev_unpack);
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tex_w, tex_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf.data());
    glPixelStorei(GL_UNPACK_ALIGNMENT, prev_unpack);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_tex));
    return tex;
}

void GlesBridge::DestroyVideoResources() {
    if (video_tex_) { glDeleteTextures(1, &video_tex_); video_tex_ = 0; }
    if (video_prog_) { glDeleteProgram(video_prog_); video_prog_ = 0; }
    if (video_vbo_) { glDeleteBuffers(1, &video_vbo_); video_vbo_ = 0; }
    video_u_tex_ = -1;
    video_tex_w_ = 0;
    video_tex_h_ = 0;
}

void GlesBridge::PresentBgraFrame(const uint8_t* bgra, int width, int height) {
    if (!display_ || !surface_ || !context_ || !bgra || width <= 0 || height <= 0) return;

    if (!video_prog_) {
        static const char* kVs =
            "attribute vec2 aPos;\n"
            "varying vec2 vUv;\n"
            "void main() {\n"
            "    vUv = vec2(aPos.x * 0.5 + 0.5, 0.5 - aPos.y * 0.5);\n"
            "    gl_Position = vec4(aPos, 0.0, 1.0);\n"
            "}\n";
        static const char* kFs =
            "precision mediump float;\n"
            "varying vec2 vUv;\n"
            "uniform sampler2D uTex;\n"
            "void main() {\n"
            "    vec4 c = texture2D(uTex, vUv);\n"
            "    gl_FragColor = vec4(c.b, c.g, c.r, 1.0);\n"
            "}\n";
        auto comp = [](GLenum t, const char* s) -> GLuint {
            GLuint sh = glCreateShader(t);
            glShaderSource(sh, 1, &s, nullptr);
            glCompileShader(sh);
            GLint ok = 0;
            glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
            if (!ok) { glDeleteShader(sh); return 0; }
            return sh;
        };
        GLuint vs = comp(GL_VERTEX_SHADER, kVs);
        GLuint fs = comp(GL_FRAGMENT_SHADER, kFs);
        if (vs && fs) {
            GLuint prog = glCreateProgram();
            glAttachShader(prog, vs);
            glAttachShader(prog, fs);
            glBindAttribLocation(prog, 0, "aPos");
            glLinkProgram(prog);
            GLint ok = 0;
            glGetProgramiv(prog, GL_LINK_STATUS, &ok);
            if (ok) {
                video_prog_ = prog;
                video_u_tex_ = glGetUniformLocation(prog, "uTex");
            } else {
                glDeleteProgram(prog);
            }
        }
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        if (!video_prog_) return;
    }
    if (!video_tex_) glGenTextures(1, &video_tex_);
    if (!video_vbo_) {
        GLint prev_ab = 0;
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev_ab);
        static const float kQuad[8] = { -1.f, -1.f,  1.f, -1.f,  -1.f, 1.f,  1.f, 1.f };
        glGenBuffers(1, &video_vbo_);
        glBindBuffer(GL_ARRAY_BUFFER, video_vbo_);
        glBufferData(GL_ARRAY_BUFFER, sizeof(kQuad), kQuad, GL_STATIC_DRAW);
        glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prev_ab));
    }

    static auto fn_bind_vao = reinterpret_cast<PFNGLBINDVERTEXARRAYOESPROC>(eglGetProcAddress("glBindVertexArrayOES"));
    static auto fn_attrib_div = reinterpret_cast<void(GL_APIENTRY*)(GLuint, GLuint)>(
        eglGetProcAddress("glVertexAttribDivisorANGLE"));
    GLint prev_vao = 0;
    if (fn_bind_vao) {
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING_OES, &prev_vao);
        if (prev_vao != 0) fn_bind_vao(0);
    }

    GLint prev_fbo = 0, prev_prog = 0, prev_tex0 = 0, prev_act = 0, prev_abuf = 0;
    GLint prev_vp[4] = {};
    GLfloat prev_cc[4] = {};
    GLint prev_va0_en = 0, prev_va0_sz = 4, prev_va0_ty = GL_FLOAT;
    GLint prev_va0_norm = 0, prev_va0_st = 0, prev_va0_buf = 0, prev_va0_div = 0;
    void* prev_va0_ptr = nullptr;
    GLboolean prev_sc = glIsEnabled(GL_SCISSOR_TEST);
    GLboolean prev_dp = glIsEnabled(GL_DEPTH_TEST);
    GLboolean prev_bl = glIsEnabled(GL_BLEND);
    GLboolean prev_cu = glIsEnabled(GL_CULL_FACE);
    GLboolean prev_st = glIsEnabled(GL_STENCIL_TEST);
    GLboolean prev_cm[4] = {1, 1, 1, 1};
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
    glGetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_act);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev_abuf);
    glGetIntegerv(GL_VIEWPORT, prev_vp);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, prev_cc);
    glGetBooleanv(GL_COLOR_WRITEMASK, prev_cm);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &prev_va0_en);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_SIZE, &prev_va0_sz);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_TYPE, &prev_va0_ty);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &prev_va0_norm);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &prev_va0_st);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &prev_va0_buf);
    glGetVertexAttribPointerv(0, GL_VERTEX_ATTRIB_ARRAY_POINTER, &prev_va0_ptr);
    if (fn_attrib_div) glGetVertexAttribiv(0, 0x88FE, &prev_va0_div);

    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex0);
    glBindTexture(GL_TEXTURE_2D, video_tex_);
    const bool need_align = (guest_unpack_align_ > 4 && (width & 1) != 0);
    if (need_align) glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (video_tex_w_ != width || video_tex_h_ != height) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, bgra);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        video_tex_w_ = width;
        video_tex_h_ = height;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, bgra);
    }
    if (need_align) glPixelStorei(GL_UNPACK_ALIGNMENT, guest_unpack_align_);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(0, 0, window_w_, window_h_);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    // Aspect-preserving letterbox rect
    const double win_aspect = (window_h_ > 0) ? (static_cast<double>(window_w_) / window_h_) : 1.0;
    const double vid_aspect = static_cast<double>(width) / height;
    int vx = 0, vy = 0, vw = window_w_, vh = window_h_;
    if (win_aspect > vid_aspect) {
        vw = std::max(1, static_cast<int>(std::lround(window_h_ * vid_aspect)));
        vx = (window_w_ - vw) / 2;
    } else {
        vh = std::max(1, static_cast<int>(std::lround(window_w_ / vid_aspect)));
        vy = (window_h_ - vh) / 2;
    }
    glViewport(vx, vy, vw, vh);
    glUseProgram(video_prog_);
    if (video_u_tex_ >= 0) glUniform1i(video_u_tex_, 0);
    glBindBuffer(GL_ARRAY_BUFFER, video_vbo_);
    glEnableVertexAttribArray(0);
    if (fn_attrib_div && prev_va0_div != 0) fn_attrib_div(0, 0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    eglSwapBuffers(static_cast<EGLDisplay>(display_), static_cast<EGLSurface>(surface_));

    // Restore full guest GL state
    if (fn_attrib_div && prev_va0_div != 0) fn_attrib_div(0, static_cast<GLuint>(prev_va0_div));
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prev_va0_buf));
    glVertexAttribPointer(0, prev_va0_sz, static_cast<GLenum>(prev_va0_ty),
                          static_cast<GLboolean>(prev_va0_norm), prev_va0_st, prev_va0_ptr);
    if (!prev_va0_en) glDisableVertexAttribArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prev_abuf));
    if (fn_bind_vao && prev_vao != 0) fn_bind_vao(static_cast<GLuint>(prev_vao));
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_tex0));
    glActiveTexture(static_cast<GLenum>(prev_act));
    glUseProgram(static_cast<GLuint>(prev_prog));
    glClearColor(prev_cc[0], prev_cc[1], prev_cc[2], prev_cc[3]);
    glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
    glColorMask(prev_cm[0], prev_cm[1], prev_cm[2], prev_cm[3]);
    if (prev_sc) glEnable(GL_SCISSOR_TEST);
    if (prev_dp) glEnable(GL_DEPTH_TEST);
    if (prev_bl) glEnable(GL_BLEND);
    if (prev_cu) glEnable(GL_CULL_FACE);
    if (prev_st) glEnable(GL_STENCIL_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prev_fbo));
}

void GlesBridge::DestroyTexUpscaleResources() {
    if (tex_up_fbo_) { glDeleteFramebuffers(1, &tex_up_fbo_); tex_up_fbo_ = 0; }
    if (tex_up_src_) { glDeleteTextures(1, &tex_up_src_); tex_up_src_ = 0; }
    if (tex_up_vbo_) { glDeleteBuffers(1, &tex_up_vbo_); tex_up_vbo_ = 0; }
    if (tex_up_prog_) { glDeleteProgram(tex_up_prog_); tex_up_prog_ = 0; }
    tex_up_u_tex_ = -1;
    tex_up_u_src_size_ = -1;
    tex_up_u_inv_src_size_ = -1;
    tex_up_u_mode_ = -1;
    enhanced_mip_tex_.clear();
    upscaled_2x_tex_.clear();
}

bool GlesBridge::EnsureTexUpscaleResources() {
    if (tex_up_prog_ && tex_up_fbo_ && tex_up_src_ && tex_up_vbo_) return true;
    if (tex_up_init_failed_ || !context_) return false;

    static const char* kVs =
        "attribute vec2 aPos;\n"
        "varying vec2 vUv;\n"
        "void main() {\n"
        "    vUv = aPos * 0.5 + 0.5;\n"
        "    gl_Position = vec4(aPos, 0.0, 1.0);\n"
        "}\n";

    // GPU load-time texture enhancer:
    //   mode 0 = Sharpen 1x (alpha-safe anti-ringing adaptive detail sharpen)
    //   mode 1 = 2x Crisp (alpha-weighted 4x4 Catmull-Rom bicubic + anti-ringing detail sharpen)
    //   mode 2 = 2x Smooth (anisotropic edge-directed EASU-style Lanczos2 + micro-sharpen)
    //   mode 3 = 2x xBR (contour-directed xBR-LV2 with 90-deg corner preservation + anti-ringing detail)
    static const char* kFs =
        "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
        "precision highp float;\n"
        "#else\n"
        "precision mediump float;\n"
        "#endif\n"
        "varying vec2 vUv;\n"
        "uniform sampler2D uTex;\n"
        "uniform vec2 uSrcSize;\n"
        "uniform vec2 uInvSrcSize;\n"
        "uniform float uMode;\n"
        "float luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }\n"
        "float xbrDf(vec4 a, vec4 b) {\n"
        "    vec3 d = a.rgb - b.rgb;\n"
        "    float dy = abs(dot(d, vec3(0.299, 0.587, 0.114)));\n"
        "    float du = abs(dot(d, vec3(-0.147, -0.289, 0.436)));\n"
        "    float dv = abs(dot(d, vec3(0.615, -0.515, -0.100)));\n"
        "    return dy * 48.0 + du * 7.0 + dv * 6.0 + abs(a.a - b.a) * 64.0;\n"
        "}\n"
        "vec4 fetchTexel(vec2 tc) {\n"
        "    return texture2D(uTex, (tc + 0.5) * uInvSrcSize);\n"
        "}\n"
        "vec4 catmullRomW(float f) {\n"
        "    float f2 = f * f;\n"
        "    float f3 = f2 * f;\n"
        "    return vec4(\n"
        "        -0.5 * f3 + f2 - 0.5 * f,\n"
        "         1.5 * f3 - 2.5 * f2 + 1.0,\n"
        "        -1.5 * f3 + 2.0 * f2 + 0.5 * f,\n"
        "         0.5 * f3 - 0.5 * f2\n"
        "    );\n"
        "}\n"
        "void easuDirSet(inout vec2 dir, inout float len, float w, float lA, float lB, float lC, float lD, float lE) {\n"
        "    float dc = lD - lC;\n"
        "    float cb = lC - lB;\n"
        "    float lenX = max(abs(dc), abs(cb));\n"
        "    lenX = (lenX > 0.0001) ? (1.0 / lenX) : 0.0;\n"
        "    float dirX = lD - lB;\n"
        "    dir.x += dirX * w;\n"
        "    lenX = clamp(abs(dirX) * lenX, 0.0, 1.0);\n"
        "    lenX *= lenX;\n"
        "    len += lenX * w;\n"
        "    float ec = lE - lC;\n"
        "    float ca = lC - lA;\n"
        "    float lenY = max(abs(ec), abs(ca));\n"
        "    lenY = (lenY > 0.0001) ? (1.0 / lenY) : 0.0;\n"
        "    float dirY = lE - lA;\n"
        "    dir.y += dirY * w;\n"
        "    lenY = clamp(abs(dirY) * lenY, 0.0, 1.0);\n"
        "    lenY *= lenY;\n"
        "    len += lenY * w;\n"
        "}\n"
        "void easuTap(inout vec3 aC, inout float aW, vec2 off, vec2 dir, vec2 len2, float lob, float clp, vec4 col) {\n"
        "    vec2 v;\n"
        "    v.x = off.x * dir.x + off.y * dir.y;\n"
        "    v.y = off.x * (-dir.y) + off.y * dir.x;\n"
        "    v *= len2;\n"
        "    float d2 = min(dot(v, v), clp);\n"
        "    float wB = 0.4 * d2 - 1.0;\n"
        "    float wA = lob * d2 - 1.0;\n"
        "    wB *= wB;\n"
        "    wA *= wA;\n"
        "    wB = 1.5625 * wB - 0.5625;\n"
        "    float w = wB * wA * max(col.a, 0.004);\n"
        "    aC += col.rgb * w;\n"
        "    aW += w;\n"
        "}\n"
        "void main() {\n"
        "    if (uMode < 0.5) {\n"
        "        // Mode 0: 1x alpha-protected anti-ringing adaptive detail sharpen\n"
        "        vec2 tc = floor(vUv * uSrcSize);\n"
        "        vec4 c  = fetchTexel(tc);\n"
        "        vec4 n  = fetchTexel(tc + vec2( 0.0, -1.0));\n"
        "        vec4 s  = fetchTexel(tc + vec2( 0.0,  1.0));\n"
        "        vec4 w  = fetchTexel(tc + vec2(-1.0,  0.0));\n"
        "        vec4 e  = fetchTexel(tc + vec2( 1.0,  0.0));\n"
        "        vec4 nw = fetchTexel(tc + vec2(-1.0, -1.0));\n"
        "        vec4 ne = fetchTexel(tc + vec2( 1.0, -1.0));\n"
        "        vec4 sw = fetchTexel(tc + vec2(-1.0,  1.0));\n"
        "        vec4 se = fetchTexel(tc + vec2( 1.0,  1.0));\n"
        "        float minA = min(c.a, min(min(n.a, s.a), min(w.a, e.a)));\n"
        "        float maxA = max(c.a, max(max(n.a, s.a), max(w.a, e.a)));\n"
        "        float aGuard = 1.0 - smoothstep(0.05, 0.25, maxA - minA);\n"
        "        vec3 mn = min(c.rgb, min(min(n.rgb, s.rgb), min(w.rgb, e.rgb)));\n"
        "        vec3 mx = max(c.rgb, max(max(n.rgb, s.rgb), max(w.rgb, e.rgb)));\n"
        "        float contrast = luma(mx) - luma(mn);\n"
        "        float adaptive = mix(0.95, 0.38, smoothstep(0.14, 0.72, contrast));\n"
        "        vec3 blur = (n.rgb + s.rgb + w.rgb + e.rgb) * 0.16 + (nw.rgb + ne.rgb + sw.rgb + se.rgb) * 0.09;\n"
        "        vec3 sharp = c.rgb + (c.rgb - blur) * (0.85 * adaptive * aGuard);\n"
        "        sharp = clamp(sharp, mn - vec3(0.015), mx + vec3(0.015));\n"
        "        gl_FragColor = vec4(clamp(sharp, 0.0, 1.0), c.a);\n"
        "        return;\n"
        "    }\n"
        "    if (uMode > 2.5) {\n"
        "        // Mode 3: 2x xBR (quadrant-symmetric xBR-LV2 contour reconstruction + crisp detail base)\n"
        "        vec2 uvTex = vUv * uSrcSize;\n"
        "        vec2 tc = floor(uvTex);\n"
        "        vec2 fp = uvTex - tc;\n"
        "        float sx = (fp.x < 0.5) ? -1.0 : 1.0;\n"
        "        float sy = (fp.y < 0.5) ? -1.0 : 1.0;\n"
        "        vec2 ox = vec2(sx, 0.0);\n"
        "        vec2 oy = vec2(0.0, sy);\n"
        "        vec4 E  = fetchTexel(tc);\n"
        "        vec4 B  = fetchTexel(tc - oy);\n"
        "        vec4 D  = fetchTexel(tc - ox);\n"
        "        vec4 F  = fetchTexel(tc + ox);\n"
        "        vec4 H  = fetchTexel(tc + oy);\n"
        "        vec4 A  = fetchTexel(tc - ox - oy);\n"
        "        vec4 C  = fetchTexel(tc + ox - oy);\n"
        "        vec4 G  = fetchTexel(tc - ox + oy);\n"
        "        vec4 I  = fetchTexel(tc + ox + oy);\n"
        "        vec4 F4 = fetchTexel(tc + 2.0 * ox);\n"
        "        vec4 H5 = fetchTexel(tc + 2.0 * oy);\n"
        "        vec4 I4 = fetchTexel(tc + 2.0 * ox + oy);\n"
        "        vec4 I5 = fetchTexel(tc + ox + 2.0 * oy);\n"
        "        vec3 min4 = min(min(E.rgb, F.rgb), min(H.rgb, I.rgb));\n"
        "        vec3 max4 = max(max(E.rgb, F.rgb), max(H.rgb, I.rgb));\n"
        "        float minA = min(min(E.a, F.a), min(H.a, I.a));\n"
        "        float maxA = max(max(E.a, F.a), max(H.a, I.a));\n"
        "        float aGuard = 1.0 - smoothstep(0.05, 0.25, maxA - minA);\n"
        "        float outA = (9.0 * E.a + 3.0 * F.a + 3.0 * H.a + I.a) * 0.0625;\n"
        "        // Alpha-weighted crisp base for smooth gradients, asphalt & carbon weave\n"
        "        float wE = 9.0 * max(E.a, 0.004);\n"
        "        float wF = 3.0 * max(F.a, 0.004);\n"
        "        float wH = 3.0 * max(H.a, 0.004);\n"
        "        float wI = 1.0 * max(I.a, 0.004);\n"
        "        vec3 bilin = (E.rgb * wE + F.rgb * wF + H.rgb * wH + I.rgb * wI) / (wE + wF + wH + wI);\n"
        "        vec3 blur3 = (E.rgb * 4.0 + (B.rgb + D.rgb + F.rgb + H.rgb) * 2.0 + (A.rgb + C.rgb + G.rgb + I.rgb)) * 0.0625;\n"
        "        float contrast = luma(max4) - luma(min4);\n"
        "        float adaptive = mix(0.95, 0.42, smoothstep(0.14, 0.72, contrast));\n"
        "        vec3 baseCol = mix(bilin, E.rgb, 0.22);\n"
        "        baseCol = baseCol + (baseCol - blur3) * (0.78 * adaptive * aGuard);\n"
        "        baseCol = clamp(baseCol, min4 - vec3(0.02), max4 + vec3(0.02));\n"
        "        // Hyllian xBR-LV2 diagonal & 2:1 slope contour weights\n"
        "        float dEF = xbrDf(E, F);\n"
        "        float dEH = xbrDf(E, H);\n"
        "        float dEI = xbrDf(E, I);\n"
        "        float dHF = xbrDf(H, F);\n"
        "        float e = xbrDf(E, C) + xbrDf(E, G) + xbrDf(I, H5) + xbrDf(I, F4) + 4.0 * dHF;\n"
        "        float i = xbrDf(H, D) + xbrDf(H, I5) + xbrDf(F, I4) + xbrDf(F, B) + 4.0 * dEI;\n"
        "        float edgeMargin = (i - e) / max(i + e, 0.001);\n"
        "        float minEdgeD = min(dEF, dEH);\n"
        "        float maxEdgeD = max(dEF, dEH);\n"
        "        // Corner-C guard: preserve sharp 90-deg box corners while smoothing diagonal/curved contours\n"
        "        float dEC = xbrDf(E, C);\n"
        "        float dEG = xbrDf(E, G);\n"
        "        float cornerAllow = 1.0 - smoothstep(0.65, 1.05, min(dEC, dEG) / max(maxEdgeD, 0.001));\n"
        "        float edgeStr = smoothstep(0.08, 0.34, edgeMargin) * smoothstep(1.5, 5.2, minEdgeD) * cornerAllow;\n"
        "        // 1:2 shallow & 2:1 steep slope refinement\n"
        "        float ke = xbrDf(F, G);\n"
        "        float ki = xbrDf(H, C);\n"
        "        float shallow = smoothstep(0.10, 0.45, (ki - 1.65 * ke) / max(ki + ke, 0.001)) * smoothstep(1.5, 4.5, dEG);\n"
        "        float steep   = smoothstep(0.10, 0.45, (ke - 1.65 * ki) / max(ki + ke, 0.001)) * smoothstep(1.5, 4.5, dEC);\n"
        "        float fx = mix(0.56, 0.84, max(shallow, steep));\n"
        "        vec3 px = mix(F.rgb, H.rgb, smoothstep(-1.5, 1.5, dEF - dEH));\n"
        "        vec3 xbrCol = mix(E.rgb, px, fx);\n"
        "        // Side continuation for 1:2 / 2:1 slopes entering adjacent quadrant\n"
        "        float dED = xbrDf(E, D);\n"
        "        float dEB = xbrDf(E, B);\n"
        "        float sideH = smoothstep(1.5, 5.0, min(dEH, dED)) * (1.0 - smoothstep(0.20, 0.55, max(xbrDf(H, D), xbrDf(H, I)) / max(dEH, 0.001))) * (1.0 - smoothstep(0.25, 0.65, dEF / max(dEH, 0.001)));\n"
        "        float sideF = smoothstep(1.5, 5.0, min(dEF, dEB)) * (1.0 - smoothstep(0.20, 0.55, max(xbrDf(F, B), xbrDf(F, I)) / max(dEF, 0.001))) * (1.0 - smoothstep(0.25, 0.65, dEH / max(dEF, 0.001)));\n"
        "        vec3 sideCol = baseCol;\n"
        "        if (sideH > sideF && sideH > 0.01) {\n"
        "            sideCol = mix(baseCol, H.rgb, 0.36 * sideH * aGuard);\n"
        "        } else if (sideF > 0.01) {\n"
        "            sideCol = mix(baseCol, F.rgb, 0.36 * sideF * aGuard);\n"
        "        }\n"
        "        vec3 col = mix(sideCol, xbrCol, edgeStr * aGuard);\n"
        "        col = clamp(col, min4 - vec3(0.02), max4 + vec3(0.02));\n"
        "        gl_FragColor = vec4(clamp(col, 0.0, 1.0), clamp(outA, 0.0, 1.0));\n"
        "        return;\n"
        "    }\n"
        "    vec2 pos = vUv * uSrcSize - 0.5;\n"
        "    vec2 p0 = floor(pos);\n"
        "    vec2 f = pos - p0;\n"
        "    vec4 tf = fetchTexel(p0 + vec2(0.0, 0.0));\n"
        "    vec4 tg = fetchTexel(p0 + vec2(1.0, 0.0));\n"
        "    vec4 tj = fetchTexel(p0 + vec2(0.0, 1.0));\n"
        "    vec4 tk = fetchTexel(p0 + vec2(1.0, 1.0));\n"
        "    vec3 min4 = min(min(tf.rgb, tg.rgb), min(tj.rgb, tk.rgb));\n"
        "    vec3 max4 = max(max(tf.rgb, tg.rgb), max(tj.rgb, tk.rgb));\n"
        "    float minA = min(min(tf.a, tg.a), min(tj.a, tk.a));\n"
        "    float maxA = max(max(tf.a, tg.a), max(tj.a, tk.a));\n"
        "    float aGuard = 1.0 - smoothstep(0.05, 0.25, maxA - minA);\n"
        "    float outA = mix(mix(tf.a, tg.a, f.x), mix(tj.a, tk.a, f.x), f.y);\n"
        "    if (uMode < 1.5) {\n"
        "        // Mode 1: 2x Crisp (alpha-weighted 4x4 Catmull-Rom bicubic + anti-ringing local detail lift)\n"
        "        vec4 wx = catmullRomW(f.x);\n"
        "        vec4 wy = catmullRomW(f.y);\n"
        "        vec3 accRgb = vec3(0.0);\n"
        "        float accW = 0.0;\n"
        "        vec3 wideRgb = vec3(0.0);\n"
        "        float wideW = 0.0;\n"
        "        for (int j = -1; j <= 2; ++j) {\n"
        "            float ky = (j == -1) ? wy.x : ((j == 0) ? wy.y : ((j == 1) ? wy.z : wy.w));\n"
        "            float dy = float(j) - f.y;\n"
        "            for (int i = -1; i <= 2; ++i) {\n"
        "                float kx = (i == -1) ? wx.x : ((i == 0) ? wx.y : ((i == 1) ? wx.z : wx.w));\n"
        "                vec4 s = fetchTexel(p0 + vec2(float(i), float(j)));\n"
        "                float a = max(s.a, 0.004);\n"
        "                float w = kx * ky * a;\n"
        "                accRgb += s.rgb * w;\n"
        "                accW += w;\n"
        "                float dx = float(i) - f.x;\n"
        "                float gw = exp(-0.55 * (dx * dx + dy * dy)) * a;\n"
        "                wideRgb += s.rgb * gw;\n"
        "                wideW += gw;\n"
        "            }\n"
        "        }\n"
        "        vec3 bilin = mix(mix(tf.rgb, tg.rgb, f.x), mix(tj.rgb, tk.rgb, f.x), f.y);\n"
        "        vec3 col = (abs(accW) > 0.0001) ? (accRgb / accW) : bilin;\n"
        "        vec3 wideBlur = (wideW > 0.0001) ? (wideRgb / wideW) : bilin;\n"
        "        float contrast = luma(max4) - luma(min4);\n"
        "        float adaptive = mix(1.05, 0.45, smoothstep(0.14, 0.72, contrast));\n"
        "        col = col + (col - wideBlur) * (0.95 * adaptive * aGuard);\n"
        "        col = clamp(col, min4 - vec3(0.02), max4 + vec3(0.02));\n"
        "        gl_FragColor = vec4(clamp(col, 0.0, 1.0), clamp(outA, 0.0, 1.0));\n"
        "        return;\n"
        "    }\n"
        "    // Mode 2: 2x Smooth (edge-directed anisotropic EASU Lanczos2 + subtle local detail lift)\n"
        "    vec4 tb = fetchTexel(p0 + vec2( 0.0, -1.0));\n"
        "    vec4 tc = fetchTexel(p0 + vec2( 1.0, -1.0));\n"
        "    vec4 te = fetchTexel(p0 + vec2(-1.0,  0.0));\n"
        "    vec4 th = fetchTexel(p0 + vec2( 2.0,  0.0));\n"
        "    vec4 ti = fetchTexel(p0 + vec2(-1.0,  1.0));\n"
        "    vec4 tl = fetchTexel(p0 + vec2( 2.0,  1.0));\n"
        "    vec4 tn = fetchTexel(p0 + vec2( 0.0,  2.0));\n"
        "    vec4 to = fetchTexel(p0 + vec2( 1.0,  2.0));\n"
        "    float lb = luma(tb.rgb), lc = luma(tc.rgb);\n"
        "    float le = luma(te.rgb), lf = luma(tf.rgb), lg = luma(tg.rgb), lh = luma(th.rgb);\n"
        "    float li = luma(ti.rgb), lj = luma(tj.rgb), lk = luma(tk.rgb), ll = luma(tl.rgb);\n"
        "    float ln = luma(tn.rgb), lo = luma(to.rgb);\n"
        "    vec2 dir = vec2(0.0);\n"
        "    float len = 0.0;\n"
        "    easuDirSet(dir, len, (1.0 - f.x) * (1.0 - f.y), lb, le, lf, lg, lj);\n"
        "    easuDirSet(dir, len, f.x * (1.0 - f.y),         lc, lf, lg, lh, lk);\n"
        "    easuDirSet(dir, len, (1.0 - f.x) * f.y,         lf, li, lj, lk, ln);\n"
        "    easuDirSet(dir, len, f.x * f.y,                 lg, lj, lk, ll, lo);\n"
        "    float dirR = dot(dir, dir);\n"
        "    if (dirR < 0.00003) {\n"
        "        dir = vec2(1.0, 0.0);\n"
        "    } else {\n"
        "        dir *= inversesqrt(dirR);\n"
        "    }\n"
        "    len = len * 0.5;\n"
        "    len *= len;\n"
        "    float stretch = 1.0 / max(abs(dir.x), abs(dir.y));\n"
        "    vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);\n"
        "    float lob = 0.5 + (0.29 - 0.5) * len;\n"
        "    float clp = 1.0 / lob;\n"
        "    vec3 aC = vec3(0.0);\n"
        "    float aW = 0.0;\n"
        "    easuTap(aC, aW, vec2( 0.0, -1.0) - f, dir, len2, lob, clp, tb);\n"
        "    easuTap(aC, aW, vec2( 1.0, -1.0) - f, dir, len2, lob, clp, tc);\n"
        "    easuTap(aC, aW, vec2(-1.0,  0.0) - f, dir, len2, lob, clp, te);\n"
        "    easuTap(aC, aW, vec2( 0.0,  0.0) - f, dir, len2, lob, clp, tf);\n"
        "    easuTap(aC, aW, vec2( 1.0,  0.0) - f, dir, len2, lob, clp, tg);\n"
        "    easuTap(aC, aW, vec2( 2.0,  0.0) - f, dir, len2, lob, clp, th);\n"
        "    easuTap(aC, aW, vec2(-1.0,  1.0) - f, dir, len2, lob, clp, ti);\n"
        "    easuTap(aC, aW, vec2( 0.0,  1.0) - f, dir, len2, lob, clp, tj);\n"
        "    easuTap(aC, aW, vec2( 1.0,  1.0) - f, dir, len2, lob, clp, tk);\n"
        "    easuTap(aC, aW, vec2( 2.0,  1.0) - f, dir, len2, lob, clp, tl);\n"
        "    easuTap(aC, aW, vec2( 0.0,  2.0) - f, dir, len2, lob, clp, tn);\n"
        "    easuTap(aC, aW, vec2( 1.0,  2.0) - f, dir, len2, lob, clp, to);\n"
        "    vec3 bilin = mix(mix(tf.rgb, tg.rgb, f.x), mix(tj.rgb, tk.rgb, f.x), f.y);\n"
        "    vec3 col = (abs(aW) > 0.0001) ? (aC / aW) : bilin;\n"
        "    vec3 ringBlur = (tb.rgb + tc.rgb + te.rgb + th.rgb + ti.rgb + tl.rgb + tn.rgb + to.rgb) * 0.0625 +\n"
        "                    (tf.rgb + tg.rgb + tj.rgb + tk.rgb) * 0.125;\n"
        "    float contrast = luma(max4) - luma(min4);\n"
        "    float adaptive = mix(0.85, 0.35, smoothstep(0.14, 0.72, contrast));\n"
        "    col = col + (col - ringBlur) * (0.65 * adaptive * aGuard);\n"
        "    col = clamp(col, min4 - vec3(0.015), max4 + vec3(0.015));\n"
        "    gl_FragColor = vec4(clamp(col, 0.0, 1.0), clamp(outA, 0.0, 1.0));\n"
        "}\n";

    auto compile_sh = [](GLenum type, const char* src) -> GLuint {
        GLuint sh = glCreateShader(type);
        glShaderSource(sh, 1, &src, nullptr);
        glCompileShader(sh);
        GLint ok = 0;
        glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[512]{};
            glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
            std::fprintf(stderr, "[GLES] TexUpscale shader compile failed: %s\n", log);
            glDeleteShader(sh);
            return 0;
        }
        return sh;
    };

    GLuint vs = compile_sh(GL_VERTEX_SHADER, kVs);
    GLuint fs = compile_sh(GL_FRAGMENT_SHADER, kFs);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        tex_up_init_failed_ = true;
        return false;
    }
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glBindAttribLocation(prog, 0, "aPos");
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512]{};
        glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
        std::fprintf(stderr, "[GLES] TexUpscale program link failed: %s\n", log);
        glDeleteProgram(prog);
        tex_up_init_failed_ = true;
        return false;
    }

    tex_up_prog_ = prog;
    tex_up_u_tex_ = glGetUniformLocation(prog, "uTex");
    tex_up_u_src_size_ = glGetUniformLocation(prog, "uSrcSize");
    tex_up_u_inv_src_size_ = glGetUniformLocation(prog, "uInvSrcSize");
    tex_up_u_mode_ = glGetUniformLocation(prog, "uMode");

    glGenFramebuffers(1, &tex_up_fbo_);
    glGenTextures(1, &tex_up_src_);
    GLint prev_buf = 0;
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev_buf);
    static const float kQuad[8] = { -1.f, -1.f,  1.f, -1.f,  -1.f, 1.f,  1.f, 1.f };
    glGenBuffers(1, &tex_up_vbo_);
    glBindBuffer(GL_ARRAY_BUFFER, tex_up_vbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(kQuad), kQuad, GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prev_buf));
    return true;
}

bool GlesBridge::EnhanceTexture2DOnGpu(uint32_t dst_tex, int src_w, int src_h, int out_w, int out_h,
                                       int mode, const uint8_t* src_rgba, bool gen_mips) {
    if (!dst_tex || !src_rgba || src_w <= 0 || src_h <= 0 || out_w <= 0 || out_h <= 0) return false;
    if (!EnsureTexUpscaleResources()) return false;

    static auto fn_bind_vao = reinterpret_cast<PFNGLBINDVERTEXARRAYOESPROC>(eglGetProcAddress("glBindVertexArrayOES"));
    static auto fn_attrib_div = reinterpret_cast<void(GL_APIENTRY*)(GLuint, GLuint)>(
        eglGetProcAddress("glVertexAttribDivisorANGLE"));
    GLint prev_vao = 0;
    if (fn_bind_vao) {
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING_OES, &prev_vao);
        if (prev_vao != 0) fn_bind_vao(0);
    }

    GLint prev_fbo = 0, prev_prog = 0, prev_tex0 = 0, prev_act = 0, prev_abuf = 0;
    GLint prev_vp[4] = {};
    GLint prev_va0_enabled = 0, prev_va0_size = 4, prev_va0_type = GL_FLOAT;
    GLint prev_va0_norm = 0, prev_va0_stride = 0, prev_va0_buf = 0, prev_va0_div = 0;
    void* prev_va0_ptr = nullptr;
    GLboolean prev_scissor = glIsEnabled(GL_SCISSOR_TEST);
    GLboolean prev_depth = glIsEnabled(GL_DEPTH_TEST);
    GLboolean prev_blend = glIsEnabled(GL_BLEND);
    GLboolean prev_cull = glIsEnabled(GL_CULL_FACE);
    GLboolean prev_stencil = glIsEnabled(GL_STENCIL_TEST);
    GLboolean prev_cmask[4] = {1, 1, 1, 1};
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
    glGetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_act);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev_abuf);
    glGetIntegerv(GL_VIEWPORT, prev_vp);
    glGetBooleanv(GL_COLOR_WRITEMASK, prev_cmask);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &prev_va0_enabled);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_SIZE, &prev_va0_size);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_TYPE, &prev_va0_type);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &prev_va0_norm);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &prev_va0_stride);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &prev_va0_buf);
    glGetVertexAttribPointerv(0, GL_VERTEX_ATTRIB_ARRAY_POINTER, &prev_va0_ptr);
    if (fn_attrib_div) {
        glGetVertexAttribiv(0, 0x88FE /* GL_VERTEX_ATTRIB_ARRAY_DIVISOR_ANGLE */, &prev_va0_div);
    }

    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex0);

    // 1. Allocate destination level 0 storage on dst_tex (zero CPU copy).
    glBindTexture(GL_TEXTURE_2D, dst_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, out_w, out_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

    // 2. Upload source RGBA pixels into scratch texture (1x PCIe bandwidth).
    glBindTexture(GL_TEXTURE_2D, tex_up_src_);
    const bool need_align = (guest_unpack_align_ > 4 && (src_w & 1) != 0);
    if (need_align) glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, src_w, src_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, src_rgba);
    if (need_align) glPixelStorei(GL_UNPACK_ALIGNMENT, guest_unpack_align_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    // 3. Render upscaled/sharpened texture into dst_tex via tex_up_fbo_.
    glBindFramebuffer(GL_FRAMEBUFFER, tex_up_fbo_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst_tex, 0);
    const bool ok = (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    if (ok) {
        glViewport(0, 0, out_w, out_h);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_CULL_FACE);
        glDisable(GL_STENCIL_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

        glUseProgram(tex_up_prog_);
        if (tex_up_u_tex_ >= 0) glUniform1i(tex_up_u_tex_, 0);
        if (tex_up_u_src_size_ >= 0) glUniform2f(tex_up_u_src_size_, static_cast<float>(src_w), static_cast<float>(src_h));
        if (tex_up_u_inv_src_size_ >= 0) glUniform2f(tex_up_u_inv_src_size_, 1.0f / static_cast<float>(src_w), 1.0f / static_cast<float>(src_h));
        if (tex_up_u_mode_ >= 0) glUniform1f(tex_up_u_mode_, static_cast<float>(mode));

        glBindBuffer(GL_ARRAY_BUFFER, tex_up_vbo_);
        glEnableVertexAttribArray(0);
        if (fn_attrib_div && prev_va0_div != 0) fn_attrib_div(0, 0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);

    // 4. Restore guest GL state cleanly.
    if (fn_attrib_div && prev_va0_div != 0) fn_attrib_div(0, static_cast<GLuint>(prev_va0_div));
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prev_va0_buf));
    glVertexAttribPointer(0, prev_va0_size, static_cast<GLenum>(prev_va0_type),
                          static_cast<GLboolean>(prev_va0_norm), prev_va0_stride, prev_va0_ptr);
    if (!prev_va0_enabled) glDisableVertexAttribArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prev_abuf));
    if (fn_bind_vao && prev_vao != 0) fn_bind_vao(static_cast<GLuint>(prev_vao));

    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_tex0));
    glActiveTexture(static_cast<GLenum>(prev_act));
    glUseProgram(static_cast<GLuint>(prev_prog));
    glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
    glColorMask(prev_cmask[0], prev_cmask[1], prev_cmask[2], prev_cmask[3]);
    if (prev_scissor) glEnable(GL_SCISSOR_TEST);
    if (prev_depth) glEnable(GL_DEPTH_TEST);
    if (prev_blend) glEnable(GL_BLEND);
    if (prev_cull) glEnable(GL_CULL_FACE);
    if (prev_stencil) glEnable(GL_STENCIL_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prev_fbo));

    // 5. Generate full sharp mip chain on GPU for POT textures.
    if (ok) {
        if (gen_mips) {
            glGenerateMipmap(GL_TEXTURE_2D);
        }
        ++tex_enhanced_count_;
    }
    return ok;
}

uint64_t GlesBridge::WrapDynamicProc(const char* name) {
    if (!name || !*name) return 0;
    std::lock_guard<std::mutex> lk(proc_mtx_);

    if (auto it = static_stubs_.find(name); it != static_stubs_.end()) {
        return it->second;
    }
    if (auto it = dynamic_stubs_.find(name); it != dynamic_stubs_.end()) {
        return it->second;
    }

    auto raw = eglGetProcAddress(name);
    if (!raw) {
        dynamic_stubs_[name] = 0;
        return 0;
    }

    auto reg = [&](SvcHandlerFn fn) -> uint64_t {
        uint64_t stub = cpu_.AllocateSvcStub(std::string("dyn:") + name, std::move(fn));
        dynamic_stubs_[name] = stub;
        return stub;
    };

    std::string nm(name);

    // ---- OES Vertex Array Object ----
    if (nm == "glBindVertexArrayOES" || nm == "glBindVertexArray") {
        auto f = reinterpret_cast<PFNGLBINDVERTEXARRAYOESPROC>(raw);
        return reg([f](CpuContext& c) { f(c.GetW(0)); });
    }
    if (nm == "glGenVertexArraysOES" || nm == "glGenVertexArrays") {
        auto f = reinterpret_cast<PFNGLGENVERTEXARRAYSOESPROC>(raw);
        return reg([f](CpuContext& c) { f(static_cast<GLsizei>(c.GetW(0)), Ptr<GLuint>(c.GetX(1))); });
    }
    if (nm == "glDeleteVertexArraysOES" || nm == "glDeleteVertexArrays") {
        auto f = reinterpret_cast<PFNGLDELETEVERTEXARRAYSOESPROC>(raw);
        return reg([f](CpuContext& c) { f(static_cast<GLsizei>(c.GetW(0)), CPtr<GLuint>(c.GetX(1))); });
    }
    if (nm == "glIsVertexArrayOES" || nm == "glIsVertexArray") {
        auto f = reinterpret_cast<PFNGLISVERTEXARRAYOESPROC>(raw);
        return reg([f](CpuContext& c) { c.SetW(0, f(c.GetW(0))); });
    }

    // ---- MapBuffer / MapBufferRange ----
    if (nm == "glMapBufferOES" || nm == "glMapBufferARB") {
        if (cpu_.IsArm32()) { dynamic_stubs_[name] = 0; return 0; }
        auto f = reinterpret_cast<PFNGLMAPBUFFEROESPROC>(raw);
        return reg([f](CpuContext& c) { c.SetX(0, reinterpret_cast<uint64_t>(f(c.GetW(0), c.GetW(1)))); });
    }
    if (nm == "glUnmapBufferOES" || nm == "glUnmapBuffer" || nm == "glUnmapBufferARB") {
        if (cpu_.IsArm32()) { dynamic_stubs_[name] = 0; return 0; }
        auto f = reinterpret_cast<PFNGLUNMAPBUFFEROESPROC>(raw);
        return reg([f](CpuContext& c) { c.SetW(0, f(c.GetW(0))); });
    }
    if (nm == "glMapBufferRangeEXT" || nm == "glMapBufferRange") {
        if (cpu_.IsArm32()) { dynamic_stubs_[name] = 0; return 0; }
        auto f = reinterpret_cast<PFNGLMAPBUFFERRANGEEXTPROC>(raw);
        return reg([f](CpuContext& c) {
            void* p = f(c.GetW(0), static_cast<GLintptr>(c.GetX(1)),
                        static_cast<GLsizeiptr>(c.GetX(2)), c.GetW(3));
            c.SetX(0, reinterpret_cast<uint64_t>(p));
        });
    }
    if (nm == "glFlushMappedBufferRangeEXT" || nm == "glFlushMappedBufferRange") {
        if (cpu_.IsArm32()) { dynamic_stubs_[name] = 0; return 0; }
        auto f = reinterpret_cast<PFNGLFLUSHMAPPEDBUFFERRANGEEXTPROC>(raw);
        return reg([f](CpuContext& c) {
            f(c.GetW(0), static_cast<GLintptr>(c.GetX(1)), static_cast<GLsizeiptr>(c.GetX(2)));
        });
    }

    // ---- BlitFramebuffer / Multisample / Discard / Invalidate ----
    if (nm == "glBlitFramebuffer" || nm == "glBlitFramebufferANGLE" ||
        nm == "glBlitFramebufferNV" || nm == "glBlitFramebufferEXT") {
        auto f = reinterpret_cast<PFNGLBLITFRAMEBUFFERANGLEPROC>(raw);
        return reg([f](CpuContext& c) {
            f(static_cast<GLint>(c.GetW(0)), static_cast<GLint>(c.GetW(1)),
              static_cast<GLint>(c.GetW(2)), static_cast<GLint>(c.GetW(3)),
              static_cast<GLint>(c.GetW(4)), static_cast<GLint>(c.GetW(5)),
              static_cast<GLint>(c.GetW(6)), static_cast<GLint>(c.GetW(7)),
              static_cast<GLbitfield>(c.ReadStackU64(0)),
              static_cast<GLenum>(c.ReadStackU64(1)));
        });
    }
    if (nm == "glRenderbufferStorageMultisample" || nm == "glRenderbufferStorageMultisampleANGLE" ||
        nm == "glRenderbufferStorageMultisampleEXT" || nm == "glRenderbufferStorageMultisampleIMG" ||
        nm == "glRenderbufferStorageMultisampleNV" || nm == "glRenderbufferStorageMultisampleAPPLE") {
        auto f = reinterpret_cast<PFNGLRENDERBUFFERSTORAGEMULTISAMPLEANGLEPROC>(raw);
        return reg([f](CpuContext& c) {
            f(c.GetW(0), static_cast<GLsizei>(c.GetW(1)), c.GetW(2),
              static_cast<GLsizei>(c.GetW(3)), static_cast<GLsizei>(c.GetW(4)));
        });
    }
    if (nm == "glFramebufferTexture2DMultisampleEXT" || nm == "glFramebufferTexture2DMultisampleIMG") {
        auto f = reinterpret_cast<PFNGLFRAMEBUFFERTEXTURE2DMULTISAMPLEEXTPROC>(raw);
        return reg([f](CpuContext& c) {
            f(c.GetW(0), c.GetW(1), c.GetW(2), c.GetW(3),
              static_cast<GLint>(c.GetW(4)), static_cast<GLsizei>(c.GetW(5)));
        });
    }
    if (nm == "glDiscardFramebufferEXT" || nm == "glInvalidateFramebuffer") {
        auto f = reinterpret_cast<PFNGLDISCARDFRAMEBUFFEREXTPROC>(raw);
        return reg([this, f](CpuContext& c) {
            GLenum target = c.GetW(0);
            GLsizei n = static_cast<GLsizei>(c.GetW(1));
            const GLenum* att = CPtr<GLenum>(c.GetX(2));
            if (ActiveDefaultFbo() != 0 && att && n > 0 && n <= 8) {
                GLint cur_fb = 0;
                glGetIntegerv(GL_FRAMEBUFFER_BINDING, &cur_fb);
                if (static_cast<GLuint>(cur_fb) == ActiveDefaultFbo()) {
                    GLenum mapped[8]{};
                    for (GLsizei i = 0; i < n; ++i) {
                        if (att[i] == GL_COLOR_EXT) mapped[i] = GL_COLOR_ATTACHMENT0;
                        else if (att[i] == GL_DEPTH_EXT) mapped[i] = GL_DEPTH_ATTACHMENT;
                        else if (att[i] == GL_STENCIL_EXT) mapped[i] = GL_STENCIL_ATTACHMENT;
                        else mapped[i] = att[i];
                    }
                    f(target, n, mapped);
                    return;
                }
            }
            f(target, n, att);
        });
    }
    if (nm == "glInvalidateSubFramebuffer") {
        auto f = reinterpret_cast<PFNGLINVALIDATESUBFRAMEBUFFERPROC>(raw);
        return reg([f](CpuContext& c) {
            f(c.GetW(0), static_cast<GLsizei>(c.GetW(1)), CPtr<GLenum>(c.GetX(2)),
              static_cast<GLint>(c.GetW(3)), static_cast<GLint>(c.GetW(4)),
              static_cast<GLsizei>(c.GetW(5)), static_cast<GLsizei>(c.GetW(6)));
        });
    }

    // ---- Instanced drawing ----
    if (nm == "glDrawArraysInstanced" || nm == "glDrawArraysInstancedANGLE" ||
        nm == "glDrawArraysInstancedEXT" || nm == "glDrawArraysInstancedNV") {
        auto f = reinterpret_cast<PFNGLDRAWARRAYSINSTANCEDANGLEPROC>(raw);
        return reg([this, f](CpuContext& c) {
            ++draw_calls_;
            f(c.GetW(0), static_cast<GLint>(c.GetW(1)), static_cast<GLsizei>(c.GetW(2)),
              static_cast<GLsizei>(c.GetW(3)));
        });
    }
    if (nm == "glDrawElementsInstanced" || nm == "glDrawElementsInstancedANGLE" ||
        nm == "glDrawElementsInstancedEXT" || nm == "glDrawElementsInstancedNV") {
        auto f = reinterpret_cast<PFNGLDRAWELEMENTSINSTANCEDANGLEPROC>(raw);
        return reg([this, f](CpuContext& c) {
            ++draw_calls_;
            f(c.GetW(0), static_cast<GLsizei>(c.GetW(1)), c.GetW(2),
              CPtr<void>(c.GetX(3)), static_cast<GLsizei>(c.GetW(4)));
        });
    }
    if (nm == "glVertexAttribDivisor" || nm == "glVertexAttribDivisorANGLE" ||
        nm == "glVertexAttribDivisorEXT" || nm == "glVertexAttribDivisorNV") {
        auto f = reinterpret_cast<PFNGLVERTEXATTRIBDIVISORANGLEPROC>(raw);
        return reg([f](CpuContext& c) { f(c.GetW(0), c.GetW(1)); });
    }

    // ---- TexStorage / DrawBuffers / ProgramBinary ----
    if (nm == "glTexStorage2DEXT" || nm == "glTexStorage2D") {
        auto f = reinterpret_cast<PFNGLTEXSTORAGE2DEXTPROC>(raw);
        return reg([f](CpuContext& c) {
            f(c.GetW(0), static_cast<GLsizei>(c.GetW(1)), c.GetW(2),
              static_cast<GLsizei>(c.GetW(3)), static_cast<GLsizei>(c.GetW(4)));
        });
    }
    if (nm == "glDrawBuffersEXT" || nm == "glDrawBuffers" || nm == "glDrawBuffersNV") {
        auto f = reinterpret_cast<PFNGLDRAWBUFFERSEXTPROC>(raw);
        return reg([f](CpuContext& c) { f(static_cast<GLsizei>(c.GetW(0)), CPtr<GLenum>(c.GetX(1))); });
    }
    if (nm == "glGetProgramBinaryOES" || nm == "glGetProgramBinary") {
        auto f = reinterpret_cast<PFNGLGETPROGRAMBINARYOESPROC>(raw);
        return reg([f](CpuContext& c) {
            f(c.GetW(0), static_cast<GLsizei>(c.GetW(1)), Ptr<GLsizei>(c.GetX(2)),
              Ptr<GLenum>(c.GetX(3)), Ptr<void>(c.GetX(4)));
        });
    }
    if (nm == "glProgramBinaryOES" || nm == "glProgramBinary") {
        auto f = reinterpret_cast<PFNGLPROGRAMBINARYOESPROC>(raw);
        return reg([f](CpuContext& c) {
            f(c.GetW(0), c.GetW(1), CPtr<void>(c.GetX(2)), static_cast<GLint>(c.GetW(3)));
        });
    }

    // ---- Sync objects (GL & EGL) ----
    if (nm == "glFenceSync" || nm == "glFenceSyncAPPLE") {
        auto f = reinterpret_cast<PFNGLFENCESYNCPROC>(raw);
        return reg([f](CpuContext& c) {
            c.SetX(0, WrapSyncHandle(c, f(c.GetW(0), c.GetW(1))));
        });
    }
    if (nm == "glDeleteSync" || nm == "glDeleteSyncAPPLE") {
        auto f = reinterpret_cast<PFNGLDELETESYNCPROC>(raw);
        return reg([f](CpuContext& c) {
            uint64_t h = c.GetX(0);
            f(static_cast<GLsync>(UnwrapSyncHandle(c, h)));
            RemoveSyncHandle(c, h);
        });
    }
    if (nm == "glClientWaitSync" || nm == "glClientWaitSyncAPPLE") {
        auto f = reinterpret_cast<PFNGLCLIENTWAITSYNCPROC>(raw);
        return reg([f](CpuContext& c) {
            auto a = c.Args();
            GLsync s = static_cast<GLsync>(UnwrapSyncHandle(c, a.NextPtr()));
            GLbitfield flags = a.NextU32();
            GLuint64 timeout = a.NextU64();
            c.SetW(0, f(s, flags, timeout));
        });
    }
    if (nm == "glWaitSync" || nm == "glWaitSyncAPPLE") {
        auto f = reinterpret_cast<PFNGLWAITSYNCPROC>(raw);
        return reg([f](CpuContext& c) {
            auto a = c.Args();
            GLsync s = static_cast<GLsync>(UnwrapSyncHandle(c, a.NextPtr()));
            GLbitfield flags = a.NextU32();
            GLuint64 timeout = a.NextU64();
            f(s, flags, timeout);
        });
    }
    if (nm == "eglCreateSyncKHR") {
        auto f = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(raw);
        return reg([this, f](CpuContext& c) {
            EGLDisplay dpy = ResolveEglDisplay(c, c.GetX(0), display_);
            c.SetX(0, WrapSyncHandle(c, f(dpy, c.GetW(1), CPtr<EGLint>(c.GetX(2)))));
        });
    }
    if (nm == "eglDestroySyncKHR") {
        auto f = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(raw);
        return reg([this, f](CpuContext& c) {
            EGLDisplay dpy = ResolveEglDisplay(c, c.GetX(0), display_);
            uint64_t h = c.GetX(1);
            EGLBoolean r = f(dpy, UnwrapSyncHandle(c, h));
            RemoveSyncHandle(c, h);
            c.SetW(0, r);
        });
    }
    if (nm == "eglClientWaitSyncKHR") {
        auto f = reinterpret_cast<PFNEGLCLIENTWAITSYNCKHRPROC>(raw);
        return reg([this, f](CpuContext& c) {
            auto a = c.Args();
            EGLDisplay dpy = ResolveEglDisplay(c, a.NextPtr(), display_);
            EGLSyncKHR s = UnwrapSyncHandle(c, a.NextPtr());
            EGLint flags = static_cast<EGLint>(a.NextU32());
            EGLTimeKHR timeout = a.NextU64();
            c.SetW(0, static_cast<uint32_t>(f(dpy, s, flags, timeout)));
        });
    }

    // ---- Debug markers (safe no-ops or forward) ----
    if (nm == "glInsertEventMarkerEXT" || nm == "glPushGroupMarkerEXT" || nm == "glPopGroupMarkerEXT") {
        return reg([](CpuContext&) {});
    }

    // ---- Queries ----
    if (nm == "glGenQueriesEXT" || nm == "glGenQueries") {
        auto f = reinterpret_cast<PFNGLGENQUERIESEXTPROC>(raw);
        return reg([f](CpuContext& c) { f(static_cast<GLsizei>(c.GetW(0)), Ptr<GLuint>(c.GetX(1))); });
    }
    if (nm == "glDeleteQueriesEXT" || nm == "glDeleteQueries") {
        auto f = reinterpret_cast<PFNGLDELETEQUERIESEXTPROC>(raw);
        return reg([f](CpuContext& c) { f(static_cast<GLsizei>(c.GetW(0)), CPtr<GLuint>(c.GetX(1))); });
    }
    if (nm == "glBeginQueryEXT" || nm == "glBeginQuery") {
        auto f = reinterpret_cast<PFNGLBEGINQUERYEXTPROC>(raw);
        return reg([f](CpuContext& c) { f(c.GetW(0), c.GetW(1)); });
    }
    if (nm == "glEndQueryEXT" || nm == "glEndQuery") {
        auto f = reinterpret_cast<PFNGLENDQUERYEXTPROC>(raw);
        return reg([f](CpuContext& c) { f(c.GetW(0)); });
    }
    if (nm == "glGetQueryObjectuivEXT" || nm == "glGetQueryObjectuiv") {
        auto f = reinterpret_cast<PFNGLGETQUERYOBJECTUIVEXTPROC>(raw);
        return reg([f](CpuContext& c) { f(c.GetW(0), c.GetW(1), Ptr<GLuint>(c.GetX(2))); });
    }
    if (nm == "glGetStringi") {
        auto f = reinterpret_cast<PFNGLGETSTRINGIPROC>(raw);
        return reg([this, f](CpuContext& c) {
            const char* s = reinterpret_cast<const char*>(f(c.GetW(0), c.GetW(1)));
            c.SetX(0, s ? cpu_.InternGuestString(s) : 0);
        });
    }

    if (IsVerboseLogging()) {
        std::fprintf(stderr, "[GLES] Unwrapped eglGetProcAddress('%s') -> returning NULL\n", name);
    }
    dynamic_stubs_[name] = 0;
    return 0;
}

void GlesBridge::RegisterSymbols(ElfLoader& loader) {
    auto fn = [&](const std::string& name, SvcHandlerFn handler) {
        uint64_t addr = loader.RegisterHostFunction(name, std::move(handler));
        static_stubs_[name] = addr;
    };

    // ---- 3 EGL symbols ----
    fn("eglGetDisplay", [this](CpuContext& c) {
        if (c.IsArm32()) {
            c.SetX(0, display_ ? static_cast<uint64_t>(kGuestEglDisplay32) : 0ULL);
        } else {
            c.SetX(0, reinterpret_cast<uint64_t>(display_));
        }
    });
    fn("eglQueryString", [this](CpuContext& c) {
        EGLDisplay dpy = ResolveEglDisplay(c, c.GetX(0), display_);
        const char* s = eglQueryString(dpy, static_cast<EGLint>(c.GetW(1)));
        c.SetX(0, s ? cpu_.InternGuestString(s) : 0ULL);
    });
    fn("eglGetProcAddress", [this](CpuContext& c) {
        const char* name = CPtr<char>(c.GetX(0));
        c.SetX(0, WrapDynamicProc(name));
    });

    // ---- All 142 GLES 2.0 core symbols ----
    fn("glActiveTexture", [](CpuContext& c) { glActiveTexture(c.GetW(0)); });
    fn("glAttachShader", [](CpuContext& c) { glAttachShader(c.GetW(0), c.GetW(1)); });
    fn("glBindAttribLocation", [](CpuContext& c) { glBindAttribLocation(c.GetW(0), c.GetW(1), CPtr<GLchar>(c.GetX(2))); });
    fn("glBindBuffer", [](CpuContext& c) { glBindBuffer(c.GetW(0), c.GetW(1)); });
    fn("glBindFramebuffer", [this](CpuContext& c) {
        GLuint fb = c.GetW(1);
        if (fb == 0 && ActiveDefaultFbo() != 0) fb = ActiveDefaultFbo();
        glBindFramebuffer(c.GetW(0), fb);
    });
    fn("glBindRenderbuffer", [](CpuContext& c) { glBindRenderbuffer(c.GetW(0), c.GetW(1)); });
    fn("glBindTexture", [](CpuContext& c) { glBindTexture(c.GetW(0), c.GetW(1)); });
    fn("glBlendColor", [](CpuContext& c) { glBlendColor(c.GetS(0), c.GetS(1), c.GetS(2), c.GetS(3)); });
    fn("glBlendEquation", [](CpuContext& c) { glBlendEquation(c.GetW(0)); });
    fn("glBlendEquationSeparate", [](CpuContext& c) { glBlendEquationSeparate(c.GetW(0), c.GetW(1)); });
    fn("glBlendFunc", [](CpuContext& c) { glBlendFunc(c.GetW(0), c.GetW(1)); });
    fn("glBlendFuncSeparate", [](CpuContext& c) { glBlendFuncSeparate(c.GetW(0), c.GetW(1), c.GetW(2), c.GetW(3)); });
    fn("glBufferData", [](CpuContext& c) {
        glBufferData(c.GetW(0), static_cast<GLsizeiptr>(c.GetX(1)), CPtr<void>(c.GetX(2)), c.GetW(3));
    });
    fn("glBufferSubData", [](CpuContext& c) {
        glBufferSubData(c.GetW(0), static_cast<GLintptr>(c.GetX(1)), static_cast<GLsizeiptr>(c.GetX(2)), CPtr<void>(c.GetX(3)));
    });
    fn("glCheckFramebufferStatus", [](CpuContext& c) { c.SetW(0, glCheckFramebufferStatus(c.GetW(0))); });
    fn("glClear", [](CpuContext& c) { glClear(c.GetW(0)); });
    fn("glClearColor", [](CpuContext& c) { glClearColor(c.GetS(0), c.GetS(1), c.GetS(2), c.GetS(3)); });
    fn("glClearDepthf", [](CpuContext& c) { glClearDepthf(c.GetS(0)); });
    fn("glClearStencil", [](CpuContext& c) { glClearStencil(static_cast<GLint>(c.GetW(0))); });
    fn("glColorMask", [](CpuContext& c) {
        glColorMask(static_cast<GLboolean>(c.GetW(0)), static_cast<GLboolean>(c.GetW(1)),
                    static_cast<GLboolean>(c.GetW(2)), static_cast<GLboolean>(c.GetW(3)));
    });
    fn("glCompileShader", [](CpuContext& c) {
        GLuint sh = c.GetW(0);
        glCompileShader(sh);
        if (IsVerboseLogging()) {
            GLint ok = 1;
            glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
            static int s_err_count = 0;
            if (!ok && s_err_count < 16) {
                ++s_err_count;
                char log[512]{};
                glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
                std::fprintf(stderr, "[GLES] Shader %u compile FAILED: %s\n", sh, log);
            }
        }
    });
    fn("glCompressedTexImage2D", [this](CpuContext& c) {
        GLenum target = c.GetW(0);
        GLint level = static_cast<GLint>(c.GetW(1));
        GLenum fmt = c.GetW(2);
        GLsizei w = static_cast<GLsizei>(c.GetW(3));
        GLsizei h = static_cast<GLsizei>(c.GetW(4));
        GLint border = static_cast<GLint>(c.GetW(5));
        GLsizei img_sz = static_cast<GLsizei>(c.GetW(6));
        const void* data = CPtr<void>(c.GetX(7));

        const bool upscale_enabled = (cfg_.texture_upscale != TextureUpscaleMode::Off && target == GL_TEXTURE_2D);
        uint32_t bound_tex = 0;
        if (upscale_enabled || IsDxtFormat(fmt)) {
            GLint bound = 0;
            glGetIntegerv(target == GL_TEXTURE_2D ? GL_TEXTURE_BINDING_2D : GL_TEXTURE_BINDING_CUBE_MAP, &bound);
            bound_tex = static_cast<uint32_t>(bound);
        }

        if (upscale_enabled && bound_tex != 0) {
            if (level > 0 && enhanced_mip_tex_.count(bound_tex) > 0) {
                // Full mipmap chain already generated on GPU from the enhanced level-0 texture.
                return;
            }
            if (level == 0) {
                enhanced_mip_tex_.erase(bound_tex);
                upscaled_2x_tex_.erase(bound_tex);
            }
        }

        bool decode_cpu = IsAtcFormat(fmt) || fmt == kGlEtc1Rgb8Oes || IsPvrtcFormat(fmt);
        if (IsDxtFormat(fmt)) {
            if (!host_supports_s3tc_ || (level == 0 && ((w & 3) != 0 || (h & 3) != 0)) ||
                (level > 0 && cpu_decoded_dxt_tex_.count(bound_tex) > 0) ||
                (upscale_enabled && level == 0 && w >= 64 && h >= 64 && w <= 2048 && h <= 2048)) {
                decode_cpu = true;
                if (bound_tex != 0) cpu_decoded_dxt_tex_.insert(bound_tex);
            } else if (level == 0 && bound_tex != 0) {
                cpu_decoded_dxt_tex_.erase(bound_tex);
            }
        }
        if (decode_cpu) {
            if (DecodeCompressedToRgba(fmt, w, h, static_cast<const uint8_t*>(data), img_sz, decode_scratch_)) {
                if (upscale_enabled && level == 0 && bound_tex != 0 &&
                    w >= 64 && h >= 64 && w <= 2048 && h <= 2048 &&
                    !LooksLikeNormalMapRgba(decode_scratch_.data(), w, h)) {
                    const bool is_pot = ((w & (w - 1)) == 0) && ((h & (h - 1)) == 0);
                    const bool want_2x =
                        (cfg_.texture_upscale == TextureUpscaleMode::Crisp2x ||
                         cfg_.texture_upscale == TextureUpscaleMode::Smooth2x ||
                         cfg_.texture_upscale == TextureUpscaleMode::Xbr2x) &&
                        is_pot && w <= 1024 && h <= 1024;
                    const int out_w = want_2x ? (w * 2) : w;
                    const int out_h = want_2x ? (h * 2) : h;
                    const int gpu_mode = !want_2x
                                             ? 0
                                             : (cfg_.texture_upscale == TextureUpscaleMode::Xbr2x
                                                    ? 3
                                                    : (cfg_.texture_upscale == TextureUpscaleMode::Smooth2x ? 2 : 1));
                    if (EnhanceTexture2DOnGpu(bound_tex, w, h, out_w, out_h, gpu_mode, decode_scratch_.data(), is_pot)) {
                        if (is_pot) enhanced_mip_tex_.insert(bound_tex);
                        if (want_2x) upscaled_2x_tex_.insert(bound_tex);
                        return;
                    }
                }
                const bool need_align = (guest_unpack_align_ > 4 && (w & 1) != 0);
                if (need_align) glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                glTexImage2D(target, level, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, decode_scratch_.data());
                if (need_align) glPixelStorei(GL_UNPACK_ALIGNMENT, guest_unpack_align_);
                return;
            }
        }
        glCompressedTexImage2D(target, level, fmt, w, h, border, img_sz, data);
    });
    fn("glCompressedTexSubImage2D", [this](CpuContext& c) {
        GLenum target = c.GetW(0);
        GLint level = static_cast<GLint>(c.GetW(1));
        GLint xoff = static_cast<GLint>(c.GetW(2));
        GLint yoff = static_cast<GLint>(c.GetW(3));
        GLsizei w = static_cast<GLsizei>(c.GetW(4));
        GLsizei h = static_cast<GLsizei>(c.GetW(5));
        GLenum fmt = c.GetW(6);
        GLsizei img_sz = static_cast<GLsizei>(c.GetW(7));
        const void* data = CPtr<void>(c.ReadStackU64(0));

        if (cfg_.texture_upscale != TextureUpscaleMode::Off && target == GL_TEXTURE_2D && level > 0) {
            GLint bound = 0;
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
            if (enhanced_mip_tex_.count(static_cast<uint32_t>(bound)) > 0) return;
        }

        bool decode_cpu = IsAtcFormat(fmt) || fmt == kGlEtc1Rgb8Oes || IsPvrtcFormat(fmt);
        if (IsDxtFormat(fmt)) {
            GLint bound = 0;
            glGetIntegerv(target == GL_TEXTURE_2D ? GL_TEXTURE_BINDING_2D : GL_TEXTURE_BINDING_CUBE_MAP, &bound);
            if (!host_supports_s3tc_ || cpu_decoded_dxt_tex_.count(static_cast<uint32_t>(bound)) > 0) {
                decode_cpu = true;
            }
        }
        if (decode_cpu) {
            if (DecodeCompressedToRgba(fmt, w, h, static_cast<const uint8_t*>(data), img_sz, decode_scratch_)) {
                const bool need_align = (guest_unpack_align_ > 4 && (w & 1) != 0);
                if (need_align) glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                glTexSubImage2D(target, level, xoff, yoff, w, h, GL_RGBA, GL_UNSIGNED_BYTE, decode_scratch_.data());
                if (need_align) glPixelStorei(GL_UNPACK_ALIGNMENT, guest_unpack_align_);
                return;
            }
        }
        glCompressedTexSubImage2D(target, level, xoff, yoff, w, h, fmt, img_sz, data);
    });
    fn("glCopyTexImage2D", [this](CpuContext& c) {
        GLint cur_fb = 0;
        const bool resolve = (msaa_fbo_ != 0) && (glGetIntegerv(GL_FRAMEBUFFER_BINDING, &cur_fb), static_cast<GLuint>(cur_fb) == msaa_fbo_);
        if (resolve) { ResolveMsaaFbo(); glBindFramebuffer(GL_FRAMEBUFFER, scale_fbo_); }
        glCopyTexImage2D(c.GetW(0), static_cast<GLint>(c.GetW(1)), c.GetW(2),
                         static_cast<GLint>(c.GetW(3)), static_cast<GLint>(c.GetW(4)),
                         static_cast<GLsizei>(c.GetW(5)), static_cast<GLsizei>(c.GetW(6)),
                         static_cast<GLint>(c.GetW(7)));
        if (resolve) glBindFramebuffer(GL_FRAMEBUFFER, msaa_fbo_);
    });
    fn("glCopyTexSubImage2D", [this](CpuContext& c) {
        GLint cur_fb = 0;
        const bool resolve = (msaa_fbo_ != 0) && (glGetIntegerv(GL_FRAMEBUFFER_BINDING, &cur_fb), static_cast<GLuint>(cur_fb) == msaa_fbo_);
        if (resolve) { ResolveMsaaFbo(); glBindFramebuffer(GL_FRAMEBUFFER, scale_fbo_); }
        glCopyTexSubImage2D(c.GetW(0), static_cast<GLint>(c.GetW(1)),
                            static_cast<GLint>(c.GetW(2)), static_cast<GLint>(c.GetW(3)),
                            static_cast<GLint>(c.GetW(4)), static_cast<GLint>(c.GetW(5)),
                            static_cast<GLsizei>(c.GetW(6)), static_cast<GLsizei>(c.GetW(7)));
        if (resolve) glBindFramebuffer(GL_FRAMEBUFFER, msaa_fbo_);
    });
    fn("glCreateProgram", [](CpuContext& c) { c.SetW(0, glCreateProgram()); });
    fn("glCreateShader", [](CpuContext& c) { c.SetW(0, glCreateShader(c.GetW(0))); });
    fn("glCullFace", [](CpuContext& c) { glCullFace(c.GetW(0)); });
    fn("glDeleteBuffers", [](CpuContext& c) { glDeleteBuffers(static_cast<GLsizei>(c.GetW(0)), CPtr<GLuint>(c.GetX(1))); });
    fn("glDeleteFramebuffers", [this](CpuContext& c) {
        glDeleteFramebuffers(static_cast<GLsizei>(c.GetW(0)), CPtr<GLuint>(c.GetX(1)));
        if (ActiveDefaultFbo() != 0) {
            // Deleting the currently bound FBO implicitly binds real backbuffer 0; keep internal FBO active.
            GLint cur_fbo = 0;
            glGetIntegerv(GL_FRAMEBUFFER_BINDING, &cur_fbo);
            if (cur_fbo == 0) glBindFramebuffer(GL_FRAMEBUFFER, ActiveDefaultFbo());
        }
    });
    fn("glDeleteProgram", [](CpuContext& c) { glDeleteProgram(c.GetW(0)); });
    fn("glDeleteRenderbuffers", [](CpuContext& c) { glDeleteRenderbuffers(static_cast<GLsizei>(c.GetW(0)), CPtr<GLuint>(c.GetX(1))); });
    fn("glDeleteShader", [](CpuContext& c) { glDeleteShader(c.GetW(0)); });
    fn("glDeleteTextures", [this](CpuContext& c) {
        GLsizei n = static_cast<GLsizei>(c.GetW(0));
        const GLuint* ids = CPtr<GLuint>(c.GetX(1));
        if (ids && n > 0) {
            for (GLsizei i = 0; i < n; ++i) {
                const GLuint id = ids[i];
                if (!cpu_decoded_dxt_tex_.empty()) cpu_decoded_dxt_tex_.erase(id);
                if (!enhanced_mip_tex_.empty()) enhanced_mip_tex_.erase(id);
                if (!upscaled_2x_tex_.empty()) upscaled_2x_tex_.erase(id);
            }
        }
        glDeleteTextures(n, ids);
    });
    fn("glDepthFunc", [](CpuContext& c) { glDepthFunc(c.GetW(0)); });
    fn("glDepthMask", [](CpuContext& c) { glDepthMask(static_cast<GLboolean>(c.GetW(0))); });
    fn("glDepthRangef", [](CpuContext& c) { glDepthRangef(c.GetS(0), c.GetS(1)); });
    fn("glDetachShader", [](CpuContext& c) { glDetachShader(c.GetW(0), c.GetW(1)); });
    fn("glDisable", [](CpuContext& c) { glDisable(c.GetW(0)); });
    fn("glDisableVertexAttribArray", [](CpuContext& c) { glDisableVertexAttribArray(c.GetW(0)); });
    fn("glDrawArrays", [this](CpuContext& c) {
        ++draw_calls_;
        glDrawArrays(c.GetW(0), static_cast<GLint>(c.GetW(1)), static_cast<GLsizei>(c.GetW(2)));
    });
    fn("glDrawElements", [this](CpuContext& c) {
        ++draw_calls_;
        glDrawElements(c.GetW(0), static_cast<GLsizei>(c.GetW(1)), c.GetW(2), CPtr<void>(c.GetX(3)));
    });
    fn("glEnable", [](CpuContext& c) { glEnable(c.GetW(0)); });
    fn("glEnableVertexAttribArray", [](CpuContext& c) { glEnableVertexAttribArray(c.GetW(0)); });
    fn("glFinish", [](CpuContext&) { glFinish(); });
    fn("glFlush", [](CpuContext&) { glFlush(); });
    fn("glFramebufferRenderbuffer", [](CpuContext& c) {
        glFramebufferRenderbuffer(c.GetW(0), c.GetW(1), c.GetW(2), c.GetW(3));
    });
    fn("glFramebufferTexture2D", [](CpuContext& c) {
        glFramebufferTexture2D(c.GetW(0), c.GetW(1), c.GetW(2), c.GetW(3), static_cast<GLint>(c.GetW(4)));
    });
    fn("glFrontFace", [](CpuContext& c) { glFrontFace(c.GetW(0)); });
    fn("glGenBuffers", [](CpuContext& c) { glGenBuffers(static_cast<GLsizei>(c.GetW(0)), Ptr<GLuint>(c.GetX(1))); });
    fn("glGenFramebuffers", [](CpuContext& c) { glGenFramebuffers(static_cast<GLsizei>(c.GetW(0)), Ptr<GLuint>(c.GetX(1))); });
    fn("glGenRenderbuffers", [](CpuContext& c) { glGenRenderbuffers(static_cast<GLsizei>(c.GetW(0)), Ptr<GLuint>(c.GetX(1))); });
    fn("glGenTextures", [](CpuContext& c) { glGenTextures(static_cast<GLsizei>(c.GetW(0)), Ptr<GLuint>(c.GetX(1))); });
    fn("glGenerateMipmap", [](CpuContext& c) { glGenerateMipmap(c.GetW(0)); });
    fn("glGetActiveAttrib", [](CpuContext& c) {
        glGetActiveAttrib(c.GetW(0), c.GetW(1), static_cast<GLsizei>(c.GetW(2)),
                          Ptr<GLsizei>(c.GetX(3)), Ptr<GLint>(c.GetX(4)),
                          Ptr<GLenum>(c.GetX(5)), Ptr<GLchar>(c.GetX(6)));
    });
    fn("glGetActiveUniform", [](CpuContext& c) {
        glGetActiveUniform(c.GetW(0), c.GetW(1), static_cast<GLsizei>(c.GetW(2)),
                           Ptr<GLsizei>(c.GetX(3)), Ptr<GLint>(c.GetX(4)),
                           Ptr<GLenum>(c.GetX(5)), Ptr<GLchar>(c.GetX(6)));
    });
    fn("glGetAttachedShaders", [](CpuContext& c) {
        glGetAttachedShaders(c.GetW(0), static_cast<GLsizei>(c.GetW(1)),
                             Ptr<GLsizei>(c.GetX(2)), Ptr<GLuint>(c.GetX(3)));
    });
    fn("glGetAttribLocation", [](CpuContext& c) {
        c.SetW(0, static_cast<uint32_t>(glGetAttribLocation(c.GetW(0), CPtr<GLchar>(c.GetX(1)))));
    });
    fn("glGetBooleanv", [](CpuContext& c) { glGetBooleanv(c.GetW(0), Ptr<GLboolean>(c.GetX(1))); });
    fn("glGetBufferParameteriv", [](CpuContext& c) { glGetBufferParameteriv(c.GetW(0), c.GetW(1), Ptr<GLint>(c.GetX(2))); });
    fn("glGetError", [](CpuContext& c) { c.SetW(0, glGetError()); });
    fn("glGetFloatv", [](CpuContext& c) { glGetFloatv(c.GetW(0), Ptr<GLfloat>(c.GetX(1))); });
    fn("glGetFramebufferAttachmentParameteriv", [](CpuContext& c) {
        glGetFramebufferAttachmentParameteriv(c.GetW(0), c.GetW(1), c.GetW(2), Ptr<GLint>(c.GetX(3)));
    });
    fn("glGetIntegerv", [this](CpuContext& c) {
        GLenum pname = c.GetW(0);
        GLint* params = Ptr<GLint>(c.GetX(1));
        glGetIntegerv(pname, params);
        if (pname == GL_FRAMEBUFFER_BINDING && ActiveDefaultFbo() != 0 && params && static_cast<GLuint>(*params) == ActiveDefaultFbo()) {
            *params = 0; // hide internal supersample/MSAA FBO from guest
        }
    });
    fn("glGetProgramInfoLog", [](CpuContext& c) {
        glGetProgramInfoLog(c.GetW(0), static_cast<GLsizei>(c.GetW(1)),
                            Ptr<GLsizei>(c.GetX(2)), Ptr<GLchar>(c.GetX(3)));
    });
    fn("glGetProgramiv", [](CpuContext& c) { glGetProgramiv(c.GetW(0), c.GetW(1), Ptr<GLint>(c.GetX(2))); });
    fn("glGetRenderbufferParameteriv", [](CpuContext& c) {
        glGetRenderbufferParameteriv(c.GetW(0), c.GetW(1), Ptr<GLint>(c.GetX(2)));
    });
    fn("glGetShaderInfoLog", [](CpuContext& c) {
        glGetShaderInfoLog(c.GetW(0), static_cast<GLsizei>(c.GetW(1)),
                           Ptr<GLsizei>(c.GetX(2)), Ptr<GLchar>(c.GetX(3)));
    });
    fn("glGetShaderPrecisionFormat", [](CpuContext& c) {
        glGetShaderPrecisionFormat(c.GetW(0), c.GetW(1), Ptr<GLint>(c.GetX(2)), Ptr<GLint>(c.GetX(3)));
    });
    fn("glGetShaderSource", [](CpuContext& c) {
        glGetShaderSource(c.GetW(0), static_cast<GLsizei>(c.GetW(1)),
                          Ptr<GLsizei>(c.GetX(2)), Ptr<GLchar>(c.GetX(3)));
    });
    fn("glGetShaderiv", [](CpuContext& c) { glGetShaderiv(c.GetW(0), c.GetW(1), Ptr<GLint>(c.GetX(2))); });
    fn("glGetString", [this](CpuContext& c) {
        GLenum name = c.GetW(0);
        if (name == GL_RENDERER && !renderer_override_.empty()) {
            c.SetX(0, cpu_.InternGuestString(renderer_override_.c_str()));
            return;
        }
        if (name == GL_VERSION) {
            c.SetX(0, cpu_.InternGuestString("OpenGL ES 2.0 (ANGLE D3D11)"));
            return;
        }
        if (name == GL_EXTENSIONS && !guest_extensions_.empty()) {
            c.SetX(0, cpu_.InternGuestString(guest_extensions_.c_str()));
            return;
        }
        const char* s = reinterpret_cast<const char*>(glGetString(name));
        c.SetX(0, s ? cpu_.InternGuestString(s) : 0ULL);
    });
    fn("glGetTexParameterfv", [](CpuContext& c) { glGetTexParameterfv(c.GetW(0), c.GetW(1), Ptr<GLfloat>(c.GetX(2))); });
    fn("glGetTexParameteriv", [](CpuContext& c) { glGetTexParameteriv(c.GetW(0), c.GetW(1), Ptr<GLint>(c.GetX(2))); });
    fn("glGetUniformLocation", [](CpuContext& c) {
        c.SetW(0, static_cast<uint32_t>(glGetUniformLocation(c.GetW(0), CPtr<GLchar>(c.GetX(1)))));
    });
    fn("glGetUniformfv", [](CpuContext& c) { glGetUniformfv(c.GetW(0), static_cast<GLint>(c.GetW(1)), Ptr<GLfloat>(c.GetX(2))); });
    fn("glGetUniformiv", [](CpuContext& c) { glGetUniformiv(c.GetW(0), static_cast<GLint>(c.GetW(1)), Ptr<GLint>(c.GetX(2))); });
    fn("glGetVertexAttribPointerv", [](CpuContext& c) {
        void* out = nullptr;
        glGetVertexAttribPointerv(c.GetW(0), c.GetW(1), &out);
        c.WritePtr(c.GetX(2), reinterpret_cast<uint64_t>(out));
    });
    fn("glGetVertexAttribfv", [](CpuContext& c) { glGetVertexAttribfv(c.GetW(0), c.GetW(1), Ptr<GLfloat>(c.GetX(2))); });
    fn("glGetVertexAttribiv", [](CpuContext& c) { glGetVertexAttribiv(c.GetW(0), c.GetW(1), Ptr<GLint>(c.GetX(2))); });
    fn("glHint", [](CpuContext& c) { glHint(c.GetW(0), c.GetW(1)); });
    fn("glIsBuffer", [](CpuContext& c) { c.SetW(0, glIsBuffer(c.GetW(0))); });
    fn("glIsEnabled", [](CpuContext& c) { c.SetW(0, glIsEnabled(c.GetW(0))); });
    fn("glIsFramebuffer", [](CpuContext& c) { c.SetW(0, glIsFramebuffer(c.GetW(0))); });
    fn("glIsProgram", [](CpuContext& c) { c.SetW(0, glIsProgram(c.GetW(0))); });
    fn("glIsRenderbuffer", [](CpuContext& c) { c.SetW(0, glIsRenderbuffer(c.GetW(0))); });
    fn("glIsShader", [](CpuContext& c) { c.SetW(0, glIsShader(c.GetW(0))); });
    fn("glIsTexture", [](CpuContext& c) { c.SetW(0, glIsTexture(c.GetW(0))); });
    fn("glLineWidth", [](CpuContext& c) { glLineWidth(c.GetS(0)); });
    fn("glLinkProgram", [](CpuContext& c) {
        GLuint prog = c.GetW(0);
        glLinkProgram(prog);
        if (IsVerboseLogging()) {
            GLint ok = 1;
            glGetProgramiv(prog, GL_LINK_STATUS, &ok);
            static int s_err_count = 0;
            if (!ok && s_err_count < 16) {
                ++s_err_count;
                char log[512]{};
                glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
                std::fprintf(stderr, "[GLES] Program %u link FAILED: %s\n", prog, log);
            }
        }
    });
    fn("glPixelStorei", [this](CpuContext& c) {
        GLenum pname = c.GetW(0);
        GLint param = static_cast<GLint>(c.GetW(1));
        if (pname == GL_UNPACK_ALIGNMENT) {
            guest_unpack_align_ = param;
        }
        glPixelStorei(pname, param);
    });
    fn("glPolygonOffset", [](CpuContext& c) { glPolygonOffset(c.GetS(0), c.GetS(1)); });
    fn("glReadPixels", [this](CpuContext& c) {
        GLint cur_fb = 0;
        const bool resolve = (msaa_fbo_ != 0) && (glGetIntegerv(GL_FRAMEBUFFER_BINDING, &cur_fb), static_cast<GLuint>(cur_fb) == msaa_fbo_);
        if (resolve) { ResolveMsaaFbo(); glBindFramebuffer(GL_FRAMEBUFFER, scale_fbo_); }
        glReadPixels(static_cast<GLint>(c.GetW(0)), static_cast<GLint>(c.GetW(1)),
                     static_cast<GLsizei>(c.GetW(2)), static_cast<GLsizei>(c.GetW(3)),
                     c.GetW(4), c.GetW(5), Ptr<void>(c.GetX(6)));
        if (resolve) glBindFramebuffer(GL_FRAMEBUFFER, msaa_fbo_);
    });
    fn("glReleaseShaderCompiler", [](CpuContext&) { glReleaseShaderCompiler(); });
    fn("glRenderbufferStorage", [](CpuContext& c) {
        glRenderbufferStorage(c.GetW(0), c.GetW(1), static_cast<GLsizei>(c.GetW(2)), static_cast<GLsizei>(c.GetW(3)));
    });
    fn("glSampleCoverage", [](CpuContext& c) {
        auto a = c.Args();
        GLfloat val = a.NextF32();
        GLboolean inv = static_cast<GLboolean>(a.NextU32());
        glSampleCoverage(val, inv);
    });
    fn("glScissor", [](CpuContext& c) {
        glScissor(static_cast<GLint>(c.GetW(0)), static_cast<GLint>(c.GetW(1)),
                  static_cast<GLsizei>(c.GetW(2)), static_cast<GLsizei>(c.GetW(3)));
    });
    fn("glShaderBinary", [](CpuContext& c) {
        glShaderBinary(static_cast<GLsizei>(c.GetW(0)), CPtr<GLuint>(c.GetX(1)),
                       c.GetW(2), CPtr<void>(c.GetX(3)), static_cast<GLsizei>(c.GetW(4)));
    });
    fn("glShaderSource", [](CpuContext& c) {
        GLuint sh = c.GetW(0);
        GLsizei count = static_cast<GLsizei>(c.GetW(1));
        uint64_t str_arr = c.GetX(2);
        const GLint* lengths = CPtr<GLint>(c.GetX(3));
        if (c.IsArm32() && str_arr && count > 0) {
            std::vector<const GLchar*> ptrs(static_cast<size_t>(count));
            for (GLsizei i = 0; i < count; ++i) {
                ptrs[static_cast<size_t>(i)] = CPtr<GLchar>(c.ReadPtr(str_arr + static_cast<uint64_t>(i) * 4));
            }
            glShaderSource(sh, count, ptrs.data(), lengths);
            return;
        }
        glShaderSource(sh, count, CPtr<const GLchar*>(str_arr), lengths);
    });
    fn("glStencilFunc", [](CpuContext& c) {
        glStencilFunc(c.GetW(0), static_cast<GLint>(c.GetW(1)), c.GetW(2));
    });
    fn("glStencilFuncSeparate", [](CpuContext& c) {
        glStencilFuncSeparate(c.GetW(0), c.GetW(1), static_cast<GLint>(c.GetW(2)), c.GetW(3));
    });
    fn("glStencilMask", [](CpuContext& c) { glStencilMask(c.GetW(0)); });
    fn("glStencilMaskSeparate", [](CpuContext& c) { glStencilMaskSeparate(c.GetW(0), c.GetW(1)); });
    fn("glStencilOp", [](CpuContext& c) { glStencilOp(c.GetW(0), c.GetW(1), c.GetW(2)); });
    fn("glStencilOpSeparate", [](CpuContext& c) { glStencilOpSeparate(c.GetW(0), c.GetW(1), c.GetW(2), c.GetW(3)); });
    fn("glTexImage2D", [this](CpuContext& c) {
        GLenum target = c.GetW(0);
        GLint level = static_cast<GLint>(c.GetW(1));
        if (target == GL_TEXTURE_2D && level == 0 && (!enhanced_mip_tex_.empty() || !upscaled_2x_tex_.empty())) {
            GLint bound = 0;
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
            if (bound != 0) {
                enhanced_mip_tex_.erase(static_cast<uint32_t>(bound));
                upscaled_2x_tex_.erase(static_cast<uint32_t>(bound));
            }
        }
        glTexImage2D(target, level, static_cast<GLint>(c.GetW(2)),
                     static_cast<GLsizei>(c.GetW(3)), static_cast<GLsizei>(c.GetW(4)),
                     static_cast<GLint>(c.GetW(5)), c.GetW(6), c.GetW(7),
                     CPtr<void>(c.ReadStackU64(0)));
    });
    fn("glTexParameterf", [this](CpuContext& c) {
        auto a = c.Args();
        GLenum target = a.NextU32();
        GLenum pname = a.NextU32();
        GLfloat param = a.NextF32();
        if (pname == kGlTextureMaxAnisotropyExt && applied_anisotropy_ > param) {
            param = applied_anisotropy_;
        }
        glTexParameterf(target, pname, param);
    });
    fn("glTexParameterfv", [](CpuContext& c) { glTexParameterfv(c.GetW(0), c.GetW(1), CPtr<GLfloat>(c.GetX(2))); });
    fn("glTexParameteri", [this](CpuContext& c) {
        GLenum target = c.GetW(0), pname = c.GetW(1);
        GLint param = static_cast<GLint>(c.GetW(2));
        glTexParameteri(target, pname, param);
        if (target == GL_TEXTURE_2D && pname == GL_TEXTURE_MIN_FILTER && applied_anisotropy_ > 1.0f &&
            (param == GL_LINEAR_MIPMAP_LINEAR || param == GL_LINEAR_MIPMAP_NEAREST || param == GL_NEAREST_MIPMAP_LINEAR)) {
            glTexParameterf(GL_TEXTURE_2D, kGlTextureMaxAnisotropyExt, applied_anisotropy_);
        }
    });
    fn("glTexParameteriv", [](CpuContext& c) { glTexParameteriv(c.GetW(0), c.GetW(1), CPtr<GLint>(c.GetX(2))); });
    fn("glTexSubImage2D", [](CpuContext& c) {
        glTexSubImage2D(c.GetW(0), static_cast<GLint>(c.GetW(1)),
                        static_cast<GLint>(c.GetW(2)), static_cast<GLint>(c.GetW(3)),
                        static_cast<GLsizei>(c.GetW(4)), static_cast<GLsizei>(c.GetW(5)),
                        c.GetW(6), c.GetW(7), CPtr<void>(c.ReadStackU64(0)));
    });

    // ---- Uniforms ----
    fn("glUniform1f", [](CpuContext& c) {
        auto a = c.Args();
        GLint loc = static_cast<GLint>(a.NextU32());
        glUniform1f(loc, a.NextF32());
    });
    fn("glUniform1fv", [](CpuContext& c) { glUniform1fv(static_cast<GLint>(c.GetW(0)), static_cast<GLsizei>(c.GetW(1)), CPtr<GLfloat>(c.GetX(2))); });
    fn("glUniform1i", [](CpuContext& c) { glUniform1i(static_cast<GLint>(c.GetW(0)), static_cast<GLint>(c.GetW(1))); });
    fn("glUniform1iv", [](CpuContext& c) { glUniform1iv(static_cast<GLint>(c.GetW(0)), static_cast<GLsizei>(c.GetW(1)), CPtr<GLint>(c.GetX(2))); });
    fn("glUniform2f", [](CpuContext& c) {
        auto a = c.Args();
        GLint loc = static_cast<GLint>(a.NextU32());
        GLfloat v0 = a.NextF32(), v1 = a.NextF32();
        glUniform2f(loc, v0, v1);
    });
    fn("glUniform2fv", [](CpuContext& c) { glUniform2fv(static_cast<GLint>(c.GetW(0)), static_cast<GLsizei>(c.GetW(1)), CPtr<GLfloat>(c.GetX(2))); });
    fn("glUniform2i", [](CpuContext& c) { glUniform2i(static_cast<GLint>(c.GetW(0)), static_cast<GLint>(c.GetW(1)), static_cast<GLint>(c.GetW(2))); });
    fn("glUniform2iv", [](CpuContext& c) { glUniform2iv(static_cast<GLint>(c.GetW(0)), static_cast<GLsizei>(c.GetW(1)), CPtr<GLint>(c.GetX(2))); });
    fn("glUniform3f", [](CpuContext& c) {
        auto a = c.Args();
        GLint loc = static_cast<GLint>(a.NextU32());
        GLfloat v0 = a.NextF32(), v1 = a.NextF32(), v2 = a.NextF32();
        glUniform3f(loc, v0, v1, v2);
    });
    fn("glUniform3fv", [](CpuContext& c) { glUniform3fv(static_cast<GLint>(c.GetW(0)), static_cast<GLsizei>(c.GetW(1)), CPtr<GLfloat>(c.GetX(2))); });
    fn("glUniform3i", [](CpuContext& c) { glUniform3i(static_cast<GLint>(c.GetW(0)), static_cast<GLint>(c.GetW(1)), static_cast<GLint>(c.GetW(2)), static_cast<GLint>(c.GetW(3))); });
    fn("glUniform3iv", [](CpuContext& c) { glUniform3iv(static_cast<GLint>(c.GetW(0)), static_cast<GLsizei>(c.GetW(1)), CPtr<GLint>(c.GetX(2))); });
    fn("glUniform4f", [](CpuContext& c) {
        auto a = c.Args();
        GLint loc = static_cast<GLint>(a.NextU32());
        GLfloat v0 = a.NextF32(), v1 = a.NextF32(), v2 = a.NextF32(), v3 = a.NextF32();
        glUniform4f(loc, v0, v1, v2, v3);
    });
    fn("glUniform4fv", [](CpuContext& c) { glUniform4fv(static_cast<GLint>(c.GetW(0)), static_cast<GLsizei>(c.GetW(1)), CPtr<GLfloat>(c.GetX(2))); });
    fn("glUniform4i", [](CpuContext& c) {
        glUniform4i(static_cast<GLint>(c.GetW(0)), static_cast<GLint>(c.GetW(1)),
                    static_cast<GLint>(c.GetW(2)), static_cast<GLint>(c.GetW(3)), static_cast<GLint>(c.GetW(4)));
    });
    fn("glUniform4iv", [](CpuContext& c) { glUniform4iv(static_cast<GLint>(c.GetW(0)), static_cast<GLsizei>(c.GetW(1)), CPtr<GLint>(c.GetX(2))); });
    fn("glUniformMatrix2fv", [](CpuContext& c) {
        glUniformMatrix2fv(static_cast<GLint>(c.GetW(0)), static_cast<GLsizei>(c.GetW(1)),
                           static_cast<GLboolean>(c.GetW(2)), CPtr<GLfloat>(c.GetX(3)));
    });
    fn("glUniformMatrix3fv", [](CpuContext& c) {
        glUniformMatrix3fv(static_cast<GLint>(c.GetW(0)), static_cast<GLsizei>(c.GetW(1)),
                           static_cast<GLboolean>(c.GetW(2)), CPtr<GLfloat>(c.GetX(3)));
    });
    fn("glUniformMatrix4fv", [](CpuContext& c) {
        glUniformMatrix4fv(static_cast<GLint>(c.GetW(0)), static_cast<GLsizei>(c.GetW(1)),
                           static_cast<GLboolean>(c.GetW(2)), CPtr<GLfloat>(c.GetX(3)));
    });

    fn("glUseProgram", [](CpuContext& c) { glUseProgram(c.GetW(0)); });
    fn("glValidateProgram", [](CpuContext& c) { glValidateProgram(c.GetW(0)); });
    fn("glVertexAttrib1f", [](CpuContext& c) {
        auto a = c.Args();
        GLuint idx = a.NextU32();
        glVertexAttrib1f(idx, a.NextF32());
    });
    fn("glVertexAttrib1fv", [](CpuContext& c) { glVertexAttrib1fv(c.GetW(0), CPtr<GLfloat>(c.GetX(1))); });
    fn("glVertexAttrib2f", [](CpuContext& c) {
        auto a = c.Args();
        GLuint idx = a.NextU32();
        GLfloat v0 = a.NextF32(), v1 = a.NextF32();
        glVertexAttrib2f(idx, v0, v1);
    });
    fn("glVertexAttrib2fv", [](CpuContext& c) { glVertexAttrib2fv(c.GetW(0), CPtr<GLfloat>(c.GetX(1))); });
    fn("glVertexAttrib3f", [](CpuContext& c) {
        auto a = c.Args();
        GLuint idx = a.NextU32();
        GLfloat v0 = a.NextF32(), v1 = a.NextF32(), v2 = a.NextF32();
        glVertexAttrib3f(idx, v0, v1, v2);
    });
    fn("glVertexAttrib3fv", [](CpuContext& c) { glVertexAttrib3fv(c.GetW(0), CPtr<GLfloat>(c.GetX(1))); });
    fn("glVertexAttrib4f", [](CpuContext& c) {
        auto a = c.Args();
        GLuint idx = a.NextU32();
        GLfloat v0 = a.NextF32(), v1 = a.NextF32(), v2 = a.NextF32(), v3 = a.NextF32();
        glVertexAttrib4f(idx, v0, v1, v2, v3);
    });
    fn("glVertexAttrib4fv", [](CpuContext& c) { glVertexAttrib4fv(c.GetW(0), CPtr<GLfloat>(c.GetX(1))); });
    fn("glVertexAttribPointer", [](CpuContext& c) {
        glVertexAttribPointer(c.GetW(0), static_cast<GLint>(c.GetW(1)), c.GetW(2),
                              static_cast<GLboolean>(c.GetW(3)), static_cast<GLsizei>(c.GetW(4)),
                              CPtr<void>(c.GetX(5)));
    });
    fn("glViewport", [](CpuContext& c) {
        glViewport(static_cast<GLint>(c.GetW(0)), static_cast<GLint>(c.GetW(1)),
                   static_cast<GLsizei>(c.GetW(2)), static_cast<GLsizei>(c.GetW(3)));
    });
}
