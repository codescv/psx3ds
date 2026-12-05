#include "psx3ds/gpu_hw.h"

#include <string.h>

/*
 * PICA200 8x8 Z-order (Morton) intra-tile lookup table:
 *   index = morton_x[x] | morton_y[y]
 *   morton_x = { 0, 1, 4, 5, 16, 17, 20, 21 }
 *   morton_y = { 0, 2, 8, 10, 32, 34, 40, 42 }
 */
const u8 gpu_morton8x8_lut[8][8] = {
    {  0,  1,  4,  5, 16, 17, 20, 21 },
    {  2,  3,  6,  7, 18, 19, 22, 23 },
    {  8,  9, 12, 13, 24, 25, 28, 29 },
    { 10, 11, 14, 15, 26, 27, 30, 31 },
    { 32, 33, 36, 37, 48, 49, 52, 53 },
    { 34, 35, 38, 39, 50, 51, 54, 55 },
    { 40, 41, 44, 45, 56, 57, 60, 61 },
    { 42, 43, 46, 47, 58, 59, 62, 63 }
};

static const u8 k_morton_y[8] = { 0, 2, 8, 10, 32, 34, 40, 42 };
static const u8 k_morton_x[8] = { 0, 1, 4, 5, 16, 17, 20, 21 };

u32 gpu_morton_index(u32 x, u32 y, u32 width) {
    u32 tile_idx = (y >> 3) * (width >> 3) + (x >> 3);
    return (tile_idx << 6) + (u32)gpu_morton8x8_lut[y & 7u][x & 7u];
}

/* bit0 = non-zero STP=0 texel present, bit1 = STP=1 texel present (0x0000 contributes nothing) */
static inline u8 psx_texel_class_bits(u16 psx) {
    if (psx == 0x0000u) {
        return 0u;
    }
    return (psx & 0x8000u) ? 2u : 1u;
}

static inline GpuTexAlphaClass mask_to_alpha_class(u32 cls_mask) {
    if ((cls_mask & 3u) == 3u) {
        return GPU_TEX_ALPHA_MIXED;
    }
    if (cls_mask & 2u) {
        return GPU_TEX_ALPHA_ALL_STP;
    }
    return GPU_TEX_ALPHA_ALL_OPAQUE;
}

static inline bool tw_is_active(const GpuTexWindowKey *tw) {
    return tw != NULL && ((tw->mask_x & 0x1Fu) != 0u || (tw->mask_y & 0x1Fu) != 0u);
}

static inline void tile_masks_clear(GpuTexTileMasks *tm) {
    if (tm != NULL) {
        memset(tm, 0, sizeof(*tm));
    }
}

static inline void tile_masks_record(GpuTexTileMasks *tm, u32 tx, u32 ty, u32 tcls) {
    if (tm != NULL) {
        u32 bit = 1u << tx;
        if (tcls & 1u) {
            tm->stp0[ty] |= bit;
        }
        if (tcls & 2u) {
            tm->stp1[ty] |= bit;
        }
    }
}

static void build_tw_maps(const GpuTexWindowKey *tw, u8 u_map[256], u8 v_map[256]) {
    u32 mx = (u32)(tw->mask_x & 0x1Fu) * 8u;
    u32 my = (u32)(tw->mask_y & 0x1Fu) * 8u;
    u32 ox = (u32)((tw->off_x & tw->mask_x) & 0x1Fu) * 8u;
    u32 oy = (u32)((tw->off_y & tw->mask_y) & 0x1Fu) * 8u;
    for (u32 i = 0; i < 256u; ++i) {
        u_map[i] = (u8)((i & ~mx) | ox);
        v_map[i] = (u8)((i & ~my) | oy);
    }
}

/*
 * Region STP classification from per-8x8-tile masks. Coordinates are inclusive texel
 * bounds inside the 256x256 page; spans >= 256 (wrapping / repeat) cover the full axis.
 */
__attribute__((noinline)) GpuTexAlphaClass gpu_tex_tiles_classify(
    const GpuTexTileMasks *tm, s32 u_lo, s32 v_lo, s32 u_hi, s32 v_hi) {
    if (tm == NULL) {
        return GPU_TEX_ALPHA_MIXED;
    }
    u32 col_mask;
    if (u_hi < u_lo || (u_hi - u_lo) >= 255) {
        col_mask = 0xFFFFFFFFu;
    } else {
        u32 c0 = ((u32)u_lo & 0xFFu) >> 3;
        u32 c1 = ((u32)u_hi & 0xFFu) >> 3;
        if (c0 <= c1) {
            u32 n = c1 - c0 + 1u;
            col_mask = (n >= 32u) ? 0xFFFFFFFFu : (((1u << n) - 1u) << c0);
        } else {
            /* wrapped across u = 255 -> 0 */
            col_mask = (0xFFFFFFFFu << c0) | ((c1 >= 31u) ? 0xFFFFFFFFu : ((2u << c1) - 1u));
        }
    }

    u32 r0, r1;
    bool v_full = (v_hi < v_lo || (v_hi - v_lo) >= 255);
    if (v_full) {
        r0 = 0u;
        r1 = 31u;
    } else {
        r0 = ((u32)v_lo & 0xFFu) >> 3;
        r1 = ((u32)v_hi & 0xFFu) >> 3;
    }

    u32 acc0 = 0u, acc1 = 0u;
    if (r0 <= r1) {
        for (u32 r = r0; r <= r1; ++r) {
            acc0 |= tm->stp0[r];
            acc1 |= tm->stp1[r];
        }
    } else {
        for (u32 r = r0; r < 32u; ++r) {
            acc0 |= tm->stp0[r];
            acc1 |= tm->stp1[r];
        }
        for (u32 r = 0u; r <= r1; ++r) {
            acc0 |= tm->stp0[r];
            acc1 |= tm->stp1[r];
        }
    }
    bool has0 = (acc0 & col_mask) != 0u;
    bool has1 = (acc1 & col_mask) != 0u;
    if (has0 && has1) {
        return GPU_TEX_ALPHA_MIXED;
    }
    return has1 ? GPU_TEX_ALPHA_ALL_STP : GPU_TEX_ALPHA_ALL_OPAQUE;
}

static inline u32 load_u32_unaligned(const void *src) {
    u32 v;
    memcpy(&v, src, 4u);
    return v;
}

static inline void store_u32_unaligned(void *dst, u32 v) {
    memcpy(dst, &v, 4u);
}

static inline GpuTexAlphaClass decode_4bpp_5551_fast(
    u16 *dst_morton, const u16 *vram, u16 tp_x, u16 tp_y,
    const u16 clut[16], const u8 ccls[16], u32 clut_union, GpuTexTileMasks *tm) {
    u32 pair_lut[256];
    for (u32 hi = 0u; hi < 16u; ++hi) {
        u32 hi_sh = (u32)clut[hi] << 16;
        for (u32 lo = 0u; lo < 16u; ++lo) {
            pair_lut[(hi << 4) | lo] = (u32)clut[lo] | hi_sh;
        }
    }
    if (tm == NULL && (clut_union & 2u) == 0u) {
        for (u32 ty = 0u; ty < 32u; ++ty) {
            for (u32 tx = 0u; tx < 32u; ++tx) {
                u16 *tile = dst_morton + (((ty << 5) + tx) << 6);
                u32 vx0 = ((u32)tp_x + (tx << 1)) & 0x3FFu;
                for (u32 ry = 0u; ry < 8u; ++ry) {
                    u32 vy = ((u32)tp_y + (ty << 3) + ry) & 0x1FFu;
                    u32 w = load_u32_unaligned(vram + (vy << 10) + vx0);
                    u32 my = k_morton_y[ry];
                    store_u32_unaligned(tile + my +  0u, pair_lut[w & 0xFFu]);
                    store_u32_unaligned(tile + my +  4u, pair_lut[(w >> 8) & 0xFFu]);
                    store_u32_unaligned(tile + my + 16u, pair_lut[(w >> 16) & 0xFFu]);
                    store_u32_unaligned(tile + my + 20u, pair_lut[w >> 24]);
                }
            }
        }
        return GPU_TEX_ALPHA_ALL_OPAQUE;
    }

    u8 pair_cls[256];
    for (u32 hi = 0u; hi < 16u; ++hi) {
        for (u32 lo = 0u; lo < 16u; ++lo) {
            pair_cls[(hi << 4) | lo] = (u8)(ccls[lo] | ccls[hi]);
        }
    }
    u32 cls_mask = 0u;
    for (u32 ty = 0u; ty < 32u; ++ty) {
        for (u32 tx = 0u; tx < 32u; ++tx) {
            u16 *tile = dst_morton + (((ty << 5) + tx) << 6);
            u32 vx0 = ((u32)tp_x + (tx << 1)) & 0x3FFu;
            u32 tcls = 0u;
            for (u32 ry = 0u; ry < 8u; ++ry) {
                u32 vy = ((u32)tp_y + (ty << 3) + ry) & 0x1FFu;
                u32 w = load_u32_unaligned(vram + (vy << 10) + vx0);
                u32 b0 = w & 0xFFu, b1 = (w >> 8) & 0xFFu;
                u32 b2 = (w >> 16) & 0xFFu, b3 = w >> 24;
                u32 my = k_morton_y[ry];
                store_u32_unaligned(tile + my +  0u, pair_lut[b0]);
                store_u32_unaligned(tile + my +  4u, pair_lut[b1]);
                store_u32_unaligned(tile + my + 16u, pair_lut[b2]);
                store_u32_unaligned(tile + my + 20u, pair_lut[b3]);
                tcls |= (u32)(pair_cls[b0] | pair_cls[b1] | pair_cls[b2] | pair_cls[b3]);
            }
            tile_masks_record(tm, tx, ty, tcls);
            cls_mask |= tcls;
        }
    }
    return mask_to_alpha_class(cls_mask);
}

static inline GpuTexAlphaClass decode_4bpp_8888_fast(
    u32 *dst_morton, const u16 *vram, u16 tp_x, u16 tp_y,
    const u32 clut[16], const u8 ccls[16], u32 clut_union, GpuTexTileMasks *tm) {
    (void)clut_union;
    u8 pair_cls[256];
    for (u32 hi = 0u; hi < 16u; ++hi) {
        for (u32 lo = 0u; lo < 16u; ++lo) {
            pair_cls[(hi << 4) | lo] = (u8)(ccls[lo] | ccls[hi]);
        }
    }
    u32 cls_mask = 0u;
    for (u32 ty = 0u; ty < 32u; ++ty) {
        for (u32 tx = 0u; tx < 32u; ++tx) {
            u32 *tile = dst_morton + (((ty << 5) + tx) << 6);
            u32 vx0 = ((u32)tp_x + (tx << 1)) & 0x3FFu;
            u32 tcls = 0u;
            for (u32 ry = 0u; ry < 8u; ++ry) {
                u32 vy = ((u32)tp_y + (ty << 3) + ry) & 0x1FFu;
                u32 w = load_u32_unaligned(vram + (vy << 10) + vx0);
                u32 my = k_morton_y[ry];
                tile[my +  0u] = clut[w & 0xFu];
                tile[my +  1u] = clut[(w >> 4) & 0xFu];
                tile[my +  4u] = clut[(w >> 8) & 0xFu];
                tile[my +  5u] = clut[(w >> 12) & 0xFu];
                tile[my + 16u] = clut[(w >> 16) & 0xFu];
                tile[my + 17u] = clut[(w >> 20) & 0xFu];
                tile[my + 20u] = clut[(w >> 24) & 0xFu];
                tile[my + 21u] = clut[w >> 28];
                tcls |= (u32)(pair_cls[w & 0xFFu] | pair_cls[(w >> 8) & 0xFFu] |
                              pair_cls[(w >> 16) & 0xFFu] | pair_cls[w >> 24]);
            }
            tile_masks_record(tm, tx, ty, tcls);
            cls_mask |= tcls;
        }
    }
    return mask_to_alpha_class(cls_mask);
}

static inline GpuTexAlphaClass decode_8bpp_5551_fast(
    u16 *dst_morton, const u16 *vram, u16 tp_x, u16 tp_y,
    const u16 clut[256], const u8 ccls[256], u32 clut_union, GpuTexTileMasks *tm) {
    if (tm == NULL && (clut_union & 2u) == 0u) {
        for (u32 ty = 0u; ty < 32u; ++ty) {
            for (u32 tx = 0u; tx < 32u; ++tx) {
                u16 *tile = dst_morton + (((ty << 5) + tx) << 6);
                u32 vx0 = ((u32)tp_x + (tx << 2)) & 0x3FFu;
                for (u32 ry = 0u; ry < 8u; ++ry) {
                    u32 vy = ((u32)tp_y + (ty << 3) + ry) & 0x1FFu;
                    const u16 *p = vram + (vy << 10) + vx0;
                    u32 w01 = load_u32_unaligned(p);
                    u32 w23 = load_u32_unaligned(p + 2u);
                    u32 my = k_morton_y[ry];
                    store_u32_unaligned(tile + my +  0u,
                        (u32)clut[w01 & 0xFFu] | ((u32)clut[(w01 >> 8) & 0xFFu] << 16));
                    store_u32_unaligned(tile + my +  4u,
                        (u32)clut[(w01 >> 16) & 0xFFu] | ((u32)clut[w01 >> 24] << 16));
                    store_u32_unaligned(tile + my + 16u,
                        (u32)clut[w23 & 0xFFu] | ((u32)clut[(w23 >> 8) & 0xFFu] << 16));
                    store_u32_unaligned(tile + my + 20u,
                        (u32)clut[(w23 >> 16) & 0xFFu] | ((u32)clut[w23 >> 24] << 16));
                }
            }
        }
        return GPU_TEX_ALPHA_ALL_OPAQUE;
    }

    u32 cls_mask = 0u;
    for (u32 ty = 0u; ty < 32u; ++ty) {
        for (u32 tx = 0u; tx < 32u; ++tx) {
            u16 *tile = dst_morton + (((ty << 5) + tx) << 6);
            u32 vx0 = ((u32)tp_x + (tx << 2)) & 0x3FFu;
            u32 tcls = 0u;
            for (u32 ry = 0u; ry < 8u; ++ry) {
                u32 vy = ((u32)tp_y + (ty << 3) + ry) & 0x1FFu;
                const u16 *p = vram + (vy << 10) + vx0;
                u32 w01 = load_u32_unaligned(p);
                u32 w23 = load_u32_unaligned(p + 2u);
                u32 b0 = w01 & 0xFFu, b1 = (w01 >> 8) & 0xFFu;
                u32 b2 = (w01 >> 16) & 0xFFu, b3 = w01 >> 24;
                u32 b4 = w23 & 0xFFu, b5 = (w23 >> 8) & 0xFFu;
                u32 b6 = (w23 >> 16) & 0xFFu, b7 = w23 >> 24;
                u32 my = k_morton_y[ry];
                store_u32_unaligned(tile + my +  0u, (u32)clut[b0] | ((u32)clut[b1] << 16));
                store_u32_unaligned(tile + my +  4u, (u32)clut[b2] | ((u32)clut[b3] << 16));
                store_u32_unaligned(tile + my + 16u, (u32)clut[b4] | ((u32)clut[b5] << 16));
                store_u32_unaligned(tile + my + 20u, (u32)clut[b6] | ((u32)clut[b7] << 16));
                tcls |= (u32)(ccls[b0] | ccls[b1] | ccls[b2] | ccls[b3] |
                              ccls[b4] | ccls[b5] | ccls[b6] | ccls[b7]);
            }
            tile_masks_record(tm, tx, ty, tcls);
            cls_mask |= tcls;
        }
    }
    return mask_to_alpha_class(cls_mask);
}

static inline GpuTexAlphaClass decode_8bpp_8888_fast(
    u32 *dst_morton, const u16 *vram, u16 tp_x, u16 tp_y,
    const u32 clut[256], const u8 ccls[256], u32 clut_union, GpuTexTileMasks *tm) {
    (void)clut_union;
    u32 cls_mask = 0u;
    for (u32 ty = 0u; ty < 32u; ++ty) {
        for (u32 tx = 0u; tx < 32u; ++tx) {
            u32 *tile = dst_morton + (((ty << 5) + tx) << 6);
            u32 vx0 = ((u32)tp_x + (tx << 2)) & 0x3FFu;
            u32 tcls = 0u;
            for (u32 ry = 0u; ry < 8u; ++ry) {
                u32 vy = ((u32)tp_y + (ty << 3) + ry) & 0x1FFu;
                const u16 *p = vram + (vy << 10) + vx0;
                u32 w01 = load_u32_unaligned(p);
                u32 w23 = load_u32_unaligned(p + 2u);
                u32 b0 = w01 & 0xFFu, b1 = (w01 >> 8) & 0xFFu;
                u32 b2 = (w01 >> 16) & 0xFFu, b3 = w01 >> 24;
                u32 b4 = w23 & 0xFFu, b5 = (w23 >> 8) & 0xFFu;
                u32 b6 = (w23 >> 16) & 0xFFu, b7 = w23 >> 24;
                u32 my = k_morton_y[ry];
                tile[my +  0u] = clut[b0];
                tile[my +  1u] = clut[b1];
                tile[my +  4u] = clut[b2];
                tile[my +  5u] = clut[b3];
                tile[my + 16u] = clut[b4];
                tile[my + 17u] = clut[b5];
                tile[my + 20u] = clut[b6];
                tile[my + 21u] = clut[b7];
                tcls |= (u32)(ccls[b0] | ccls[b1] | ccls[b2] | ccls[b3] |
                              ccls[b4] | ccls[b5] | ccls[b6] | ccls[b7]);
            }
            tile_masks_record(tm, tx, ty, tcls);
            cls_mask |= tcls;
        }
    }
    return mask_to_alpha_class(cls_mask);
}

/* --------------------------------------------------------------------------
 * Generic decode skeletons (T = u16 RGBA5551 or u32 RGBA8888)
 * -------------------------------------------------------------------------- */
#define DEFINE_DECODE_CLUT4(NAME, T, CONV, FAST_FN)                                            \
    GpuTexAlphaClass NAME(T *dst_morton, const u16 *vram, u16 tp_x, u16 tp_y,                  \
                          u16 clut_x, u16 clut_y, const GpuTexWindowKey *tw,                   \
                          GpuTexTileMasks *tm) {                                               \
        T  clut[16];                                                                           \
        u8 ccls[16];                                                                           \
        u32 clut_union = 0u;                                                                   \
        const u16 *clut_row = vram + (((u32)clut_y & 0x1FFu) << 10);                           \
        for (u32 i = 0; i < 16u; ++i) {                                                        \
            u16 c = clut_row[(clut_x + i) & 0x3FFu];                                           \
            u8 cls = psx_texel_class_bits(c);                                                  \
            clut[i] = CONV(c);                                                                 \
            ccls[i] = cls;                                                                     \
            clut_union |= cls;                                                                 \
        }                                                                                      \
        tile_masks_clear(tm);                                                                  \
        if (!tw_is_active(tw) && (tp_x & 1u) == 0u) {                                          \
            return FAST_FN(dst_morton, vram, tp_x, tp_y, clut, ccls, clut_union, tm);          \
        }                                                                                      \
        u32 cls_mask = 0u;                                                                     \
        if (!tw_is_active(tw)) {                                                               \
            for (u32 ty = 0; ty < 32u; ++ty) {                                                 \
                for (u32 tx = 0; tx < 32u; ++tx) {                                             \
                    T *tile = dst_morton + (((ty << 5) + tx) << 6);                            \
                    u32 vx0 = ((u32)tp_x + (tx << 1) + 0u) & 0x3FFu;                           \
                    u32 vx1 = ((u32)tp_x + (tx << 1) + 1u) & 0x3FFu;                           \
                    u32 tcls = 0u;                                                             \
                    for (u32 ry = 0; ry < 8u; ++ry) {                                          \
                        u32 vy = ((u32)tp_y + (ty << 3) + ry) & 0x1FFu;                        \
                        const u16 *vrow = vram + (vy << 10);                                   \
                        u32 w0 = vrow[vx0];                                                    \
                        u32 w1 = vrow[vx1];                                                    \
                        u32 n0 = w0 & 0xFu, n1 = (w0 >> 4) & 0xFu;                             \
                        u32 n2 = (w0 >> 8) & 0xFu, n3 = (w0 >> 12) & 0xFu;                     \
                        u32 n4 = w1 & 0xFu, n5 = (w1 >> 4) & 0xFu;                             \
                        u32 n6 = (w1 >> 8) & 0xFu, n7 = (w1 >> 12) & 0xFu;                     \
                        u32 my = k_morton_y[ry];                                               \
                        tile[my +  0u] = clut[n0];                                             \
                        tile[my +  1u] = clut[n1];                                             \
                        tile[my +  4u] = clut[n2];                                             \
                        tile[my +  5u] = clut[n3];                                             \
                        tile[my + 16u] = clut[n4];                                             \
                        tile[my + 17u] = clut[n5];                                             \
                        tile[my + 20u] = clut[n6];                                             \
                        tile[my + 21u] = clut[n7];                                             \
                        tcls |= (u32)(ccls[n0] | ccls[n1] | ccls[n2] | ccls[n3] |              \
                                      ccls[n4] | ccls[n5] | ccls[n6] | ccls[n7]);              \
                    }                                                                          \
                    tile_masks_record(tm, tx, ty, tcls);                                       \
                    cls_mask |= tcls;                                                          \
                }                                                                              \
            }                                                                                  \
        } else {                                                                               \
            u8 u_map[256], v_map[256];                                                         \
            build_tw_maps(tw, u_map, v_map);                                                   \
            for (u32 ty = 0; ty < 32u; ++ty) {                                                 \
                for (u32 tx = 0; tx < 32u; ++tx) {                                             \
                    T *tile = dst_morton + (((ty << 5) + tx) << 6);                            \
                    u32 tcls = 0u;                                                             \
                    for (u32 ry = 0; ry < 8u; ++ry) {                                          \
                        u32 v = v_map[(ty << 3) + ry];                                         \
                        const u16 *vrow = vram + ((((u32)tp_y + v) & 0x1FFu) << 10);           \
                        u32 my = k_morton_y[ry];                                               \
                        for (u32 rx = 0; rx < 8u; ++rx) {                                      \
                            u32 u = u_map[(tx << 3) + rx];                                     \
                            u16 w = vrow[((u32)tp_x + (u >> 2)) & 0x3FFu];                     \
                            u32 nib = (w >> ((u & 3u) << 2)) & 0xFu;                           \
                            tile[my + k_morton_x[rx]] = clut[nib];                             \
                            tcls |= ccls[nib];                                                 \
                        }                                                                      \
                    }                                                                          \
                    tile_masks_record(tm, tx, ty, tcls);                                       \
                    cls_mask |= tcls;                                                          \
                }                                                                              \
            }                                                                                  \
        }                                                                                      \
        return mask_to_alpha_class(cls_mask);                                                  \
    }

#define DEFINE_DECODE_CLUT8(NAME, T, CONV, FAST_FN)                                            \
    GpuTexAlphaClass NAME(T *dst_morton, const u16 *vram, u16 tp_x, u16 tp_y,                  \
                          u16 clut_x, u16 clut_y, const GpuTexWindowKey *tw,                   \
                          GpuTexTileMasks *tm) {                                               \
        T  clut[256];                                                                          \
        u8 ccls[256];                                                                          \
        u32 clut_union = 0u;                                                                   \
        const u16 *clut_row = vram + (((u32)clut_y & 0x1FFu) << 10);                           \
        for (u32 i = 0; i < 256u; ++i) {                                                       \
            u16 c = clut_row[(clut_x + i) & 0x3FFu];                                           \
            u8 cls = psx_texel_class_bits(c);                                                  \
            clut[i] = CONV(c);                                                                 \
            ccls[i] = cls;                                                                     \
            clut_union |= cls;                                                                 \
        }                                                                                      \
        tile_masks_clear(tm);                                                                  \
        if (!tw_is_active(tw) && (tp_x & 3u) == 0u) {                                          \
            return FAST_FN(dst_morton, vram, tp_x, tp_y, clut, ccls, clut_union, tm);          \
        }                                                                                      \
        u32 cls_mask = 0u;                                                                     \
        if (!tw_is_active(tw)) {                                                               \
            for (u32 ty = 0; ty < 32u; ++ty) {                                                 \
                for (u32 tx = 0; tx < 32u; ++tx) {                                             \
                    T *tile = dst_morton + (((ty << 5) + tx) << 6);                            \
                    u32 vx0 = ((u32)tp_x + (tx << 2) + 0u) & 0x3FFu;                           \
                    u32 vx1 = ((u32)tp_x + (tx << 2) + 1u) & 0x3FFu;                           \
                    u32 vx2 = ((u32)tp_x + (tx << 2) + 2u) & 0x3FFu;                           \
                    u32 vx3 = ((u32)tp_x + (tx << 2) + 3u) & 0x3FFu;                           \
                    u32 tcls = 0u;                                                             \
                    for (u32 ry = 0; ry < 8u; ++ry) {                                          \
                        u32 vy = ((u32)tp_y + (ty << 3) + ry) & 0x1FFu;                        \
                        const u16 *vrow = vram + (vy << 10);                                   \
                        u32 w0 = vrow[vx0], w1 = vrow[vx1], w2 = vrow[vx2], w3 = vrow[vx3];    \
                        u32 b0 = w0 & 0xFFu, b1 = w0 >> 8;                                     \
                        u32 b2 = w1 & 0xFFu, b3 = w1 >> 8;                                     \
                        u32 b4 = w2 & 0xFFu, b5 = w2 >> 8;                                     \
                        u32 b6 = w3 & 0xFFu, b7 = w3 >> 8;                                     \
                        u32 my = k_morton_y[ry];                                               \
                        tile[my +  0u] = clut[b0];                                             \
                        tile[my +  1u] = clut[b1];                                             \
                        tile[my +  4u] = clut[b2];                                             \
                        tile[my +  5u] = clut[b3];                                             \
                        tile[my + 16u] = clut[b4];                                             \
                        tile[my + 17u] = clut[b5];                                             \
                        tile[my + 20u] = clut[b6];                                             \
                        tile[my + 21u] = clut[b7];                                             \
                        tcls |= (u32)(ccls[b0] | ccls[b1] | ccls[b2] | ccls[b3] |              \
                                      ccls[b4] | ccls[b5] | ccls[b6] | ccls[b7]);              \
                    }                                                                          \
                    tile_masks_record(tm, tx, ty, tcls);                                       \
                    cls_mask |= tcls;                                                          \
                }                                                                              \
            }                                                                                  \
        } else {                                                                               \
            u8 u_map[256], v_map[256];                                                         \
            build_tw_maps(tw, u_map, v_map);                                                   \
            for (u32 ty = 0; ty < 32u; ++ty) {                                                 \
                for (u32 tx = 0; tx < 32u; ++tx) {                                             \
                    T *tile = dst_morton + (((ty << 5) + tx) << 6);                            \
                    u32 tcls = 0u;                                                             \
                    for (u32 ry = 0; ry < 8u; ++ry) {                                          \
                        u32 v = v_map[(ty << 3) + ry];                                         \
                        const u16 *vrow = vram + ((((u32)tp_y + v) & 0x1FFu) << 10);           \
                        u32 my = k_morton_y[ry];                                               \
                        for (u32 rx = 0; rx < 8u; ++rx) {                                      \
                            u32 u = u_map[(tx << 3) + rx];                                     \
                            u16 w = vrow[((u32)tp_x + (u >> 1)) & 0x3FFu];                     \
                            u32 idx = (w >> ((u & 1u) << 3)) & 0xFFu;                          \
                            tile[my + k_morton_x[rx]] = clut[idx];                             \
                            tcls |= ccls[idx];                                                 \
                        }                                                                      \
                    }                                                                          \
                    tile_masks_record(tm, tx, ty, tcls);                                       \
                    cls_mask |= tcls;                                                          \
                }                                                                              \
            }                                                                                  \
        }                                                                                      \
        return mask_to_alpha_class(cls_mask);                                                  \
    }

#define DEFINE_DECODE_15BPP(NAME, T, CONV)                                                     \
    GpuTexAlphaClass NAME(T *dst_morton, const u16 *vram, u16 tp_x, u16 tp_y,                  \
                          const GpuTexWindowKey *tw, GpuTexTileMasks *tm) {                    \
        tile_masks_clear(tm);                                                                  \
        u32 cls_mask = 0u;                                                                     \
        bool twa = tw_is_active(tw);                                                           \
        u8 u_map[256], v_map[256];                                                             \
        if (twa) {                                                                             \
            build_tw_maps(tw, u_map, v_map);                                                   \
        }                                                                                      \
        for (u32 ty = 0; ty < 32u; ++ty) {                                                     \
            for (u32 tx = 0; tx < 32u; ++tx) {                                                 \
                T *tile = dst_morton + (((ty << 5) + tx) << 6);                                \
                u32 tcls = 0u;                                                                 \
                for (u32 ry = 0; ry < 8u; ++ry) {                                              \
                    u32 v = twa ? v_map[(ty << 3) + ry] : ((ty << 3) + ry);                    \
                    const u16 *vrow = vram + ((((u32)tp_y + v) & 0x1FFu) << 10);               \
                    u32 my = k_morton_y[ry];                                                   \
                    for (u32 rx = 0; rx < 8u; ++rx) {                                          \
                        u32 u = twa ? u_map[(tx << 3) + rx] : ((tx << 3) + rx);                \
                        u16 c = vrow[((u32)tp_x + u) & 0x3FFu];                                \
                        tile[my + k_morton_x[rx]] = CONV(c);                                   \
                        tcls |= psx_texel_class_bits(c);                                       \
                    }                                                                          \
                }                                                                              \
                tile_masks_record(tm, tx, ty, tcls);                                           \
                cls_mask |= tcls;                                                              \
            }                                                                                  \
        }                                                                                      \
        return mask_to_alpha_class(cls_mask);                                                  \
    }

DEFINE_DECODE_CLUT4(gpu_morton_decode_4bpp_5551, u16, gpu_psx_to_rgba5551, decode_4bpp_5551_fast)
DEFINE_DECODE_CLUT4(gpu_morton_decode_4bpp_8888, u32, gpu_psx_to_rgba8888, decode_4bpp_8888_fast)
DEFINE_DECODE_CLUT8(gpu_morton_decode_8bpp_5551, u16, gpu_psx_to_rgba5551, decode_8bpp_5551_fast)
DEFINE_DECODE_CLUT8(gpu_morton_decode_8bpp_8888, u32, gpu_psx_to_rgba8888, decode_8bpp_8888_fast)
DEFINE_DECODE_15BPP(gpu_morton_decode_15bpp_5551, u16, gpu_psx_to_rgba5551)
DEFINE_DECODE_15BPP(gpu_morton_decode_15bpp_8888, u32, gpu_psx_to_rgba8888)

/* --------------------------------------------------------------------------
 * Arbitrary Subrect Swizzlers for CPU->VRAM Uploads & 24bpp Display
 * -------------------------------------------------------------------------- */
void gpu_morton_swizzle_vram_rect_5551(u16 *dst_morton, u32 dst_w, u32 dst_h,
                                       const u16 *vram, u16 src_x, u16 src_y, u16 w, u16 h) {
    u32 max_x = w < dst_w ? (u32)w : dst_w;
    u32 max_y = h < dst_h ? (u32)h : dst_h;
    u32 tiles_x = dst_w >> 3;
    for (u32 y = 0; y < max_y; ++y) {
        u32 vy = ((u32)src_y + y) & 0x1FFu;
        const u16 *vrow = vram + (vy << 10);
        u32 ty_off = (y >> 3) * tiles_x;
        u32 my = k_morton_y[y & 7u];
        for (u32 x = 0; x < max_x; ++x) {
            u16 c = vrow[((u32)src_x + x) & 0x3FFu];
            u32 idx = ((ty_off + (x >> 3)) << 6) + my + k_morton_x[x & 7u];
            dst_morton[idx] = gpu_psx_to_rgba5551_opaque(c);
        }
    }
}

void gpu_morton_swizzle_vram_24bpp_8888(u32 *dst_morton, u32 dst_w, u32 dst_h,
                                        const u16 *vram, u16 src_x, u16 src_y, u16 w_px, u16 h_px) {
    u32 max_x = w_px < dst_w ? (u32)w_px : dst_w;
    u32 max_y = h_px < dst_h ? (u32)h_px : dst_h;
    u32 tiles_x = dst_w >> 3;
    u32 base_byte_x = ((u32)src_x & 0x3FFu) * 2u;

    if (base_byte_x + max_x * 3u <= 2048u && (max_x & 7u) == 0u && (max_y & 7u) == 0u) {
        u32 n_tx = max_x >> 3;
        u32 n_ty = max_y >> 3;
        for (u32 ty = 0u; ty < n_ty; ++ty) {
            const u8 *rows[8];
            for (u32 ry = 0u; ry < 8u; ++ry) {
                u32 vy = ((u32)src_y + (ty << 3) + ry) & 0x1FFu;
                rows[ry] = (const u8 *)(vram + (vy << 10)) + base_byte_x;
            }
            for (u32 tx = 0u; tx < n_tx; ++tx) {
                u32 *tile = dst_morton + (((ty * tiles_x) + tx) << 6);
                u32 bx_off = tx * 24u;
                for (u32 ry = 0u; ry < 8u; ++ry) {
                    const u8 *p = rows[ry] + bx_off;
                    u32 my = k_morton_y[ry];
                    for (u32 rx = 0u; rx < 8u; ++rx) {
                        u32 r8 = p[0];
                        u32 g8 = p[1];
                        u32 b8 = p[2];
                        p += 3u;
                        tile[my + k_morton_x[rx]] = (r8 << 24) | (g8 << 16) | (b8 << 8) | 0xFFu;
                    }
                }
            }
        }
        return;
    }

    for (u32 y = 0; y < max_y; ++y) {
        u32 vy = ((u32)src_y + y) & 0x1FFu;
        const u8 *row_bytes = (const u8 *)(vram + (vy << 10));
        u32 ty_off = (y >> 3) * tiles_x;
        u32 my = k_morton_y[y & 7u];
        u32 bx = base_byte_x;
        for (u32 x = 0; x < max_x; ++x) {
            u32 r8 = row_bytes[(bx + 0u) & 0x7FFu];
            u32 g8 = row_bytes[(bx + 1u) & 0x7FFu];
            u32 b8 = row_bytes[(bx + 2u) & 0x7FFu];
            bx += 3u;
            u32 idx = ((ty_off + (x >> 3)) << 6) + my + k_morton_x[x & 7u];
            dst_morton[idx] = (r8 << 24) | (g8 << 16) | (b8 << 8) | 0xFFu;
        }
    }
}

void gpu_vram_rect_tile_mark(u64 tiles[GPU_HW_TILE_ROWS][GPU_HW_TILE_WORDS],
                             u16 x, u16 y, u16 w, u16 h) {
    if (!tiles || w == 0u || h == 0u) {
        return;
    }
    u32 x0 = (u32)x & (GPU_HW_VRAM_W - 1u);
    u32 y0 = (u32)y & (GPU_HW_VRAM_H - 1u);
    u32 cw = ((u32)w > GPU_HW_VRAM_W) ? GPU_HW_VRAM_W : (u32)w;
    u32 ch = ((u32)h > GPU_HW_VRAM_H) ? GPU_HW_VRAM_H : (u32)h;

    u64 colmask[GPU_HW_TILE_WORDS] = { 0ULL, 0ULL };
    u32 tx_first = x0 >> 3;
    u32 tx_count = (((x0 & 7u) + cw + 7u) >> 3);
    if (tx_count > GPU_HW_TILE_COLS) {
        tx_count = GPU_HW_TILE_COLS;
    }
    for (u32 i = 0u; i < tx_count; ++i) {
        u32 tx = (tx_first + i) & (GPU_HW_TILE_COLS - 1u);
        colmask[tx >> 6] |= 1ULL << (tx & 63u);
    }
    u32 ty_first = y0 >> 3;
    u32 ty_count = (((y0 & 7u) + ch + 7u) >> 3);
    if (ty_count > GPU_HW_TILE_ROWS) {
        ty_count = GPU_HW_TILE_ROWS;
    }
    for (u32 i = 0u; i < ty_count; ++i) {
        u32 ty = (ty_first + i) & (GPU_HW_TILE_ROWS - 1u);
        for (u32 k = 0u; k < GPU_HW_TILE_WORDS; ++k) {
            tiles[ty][k] |= colmask[k];
        }
    }
}

u32 gpu_morton_upload_tiles(u16 *tiled, const u16 *vram,
                            const u64 tiles[GPU_HW_TILE_ROWS][GPU_HW_TILE_WORDS]) {
    if (!tiled || !vram || !tiles) {
        return 0u;
    }
    u32 n = 0u;
    for (u32 ty = 0u; ty < GPU_HW_TILE_ROWS; ++ty) {
        for (u32 k = 0u; k < GPU_HW_TILE_WORDS; ++k) {
            u64 m = tiles[ty][k];
            while (m != 0ULL) {
                u32 tx = (k << 6) + (u32)__builtin_ctzll(m);
                m &= m - 1ULL;
                u16 *tile = tiled + (((ty * GPU_HW_TILE_COLS) + tx) << 6);
                for (u32 py = 0u; py < 8u; ++py) {
                    const u16 *vrow = vram + ((((ty << 3) + py)) << 10) + (tx << 3);
                    for (u32 px = 0u; px < 8u; ++px) {
                        tile[gpu_morton8x8_lut[py][px]] = gpu_psx_to_rgba5551_opaque(vrow[px]);
                    }
                }
                n++;
            }
        }
    }
    return n;
}

u32 gpu_morton_readback_cells(u16 *vram, const u16 *tiled,
                              const u64 dirty[GPU_HW_CELL_ROWS], u64 cols, u32 rows,
                              u16 ex_x, u16 ex_y, u16 ex_w, u16 ex_h) {
    if (!vram || !tiled || !dirty) {
        return 0u;
    }
    bool has_ex = (ex_w != 0u && ex_h != 0u);
    u32 exx = (u32)ex_x & (GPU_HW_VRAM_W - 1u);
    u32 exy = (u32)ex_y & (GPU_HW_VRAM_H - 1u);
    u32 n = 0u;
    for (u32 r = 0u; r < GPU_HW_CELL_ROWS; ++r) {
        if (((rows >> r) & 1u) == 0u) {
            continue;
        }
        u64 m = dirty[r] & cols;
        while (m != 0ULL) {
            u32 c = (u32)__builtin_ctzll(m);
            m &= m - 1ULL;
            u32 x0 = c << GPU_HW_CELL_SHIFT;
            u32 y0 = r << GPU_HW_CELL_SHIFT;
            for (u32 py = 0u; py < GPU_HW_CELL_SIZE; ++py) {
                u32 vy = y0 + py;
                bool row_in_ex = has_ex && (((vy - exy) & (GPU_HW_VRAM_H - 1u)) < (u32)ex_h);
                u16 *dst_row = vram + (vy << 10);
                for (u32 px = 0u; px < GPU_HW_CELL_SIZE; ++px) {
                    u32 vx = x0 + px;
                    if (row_in_ex && (((vx - exx) & (GPU_HW_VRAM_W - 1u)) < (u32)ex_w)) {
                        continue;
                    }
                    dst_row[vx] = gpu_rgba5551_to_psx(tiled[gpu_vram_tiled_index(vx, vy)]);
                }
            }
            n++;
        }
    }
    return n;
}
