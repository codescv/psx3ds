/*
 * Unit tests for Slice D (gpu_morton.c + gpu_texcache.c):
 *   1. 8x8 Z-order Morton LUT & 256x256 coordinate bijection
 *   2. PSX ABGR1555 -> PICA200 RGBA5551 / RGBA8888 (0x0000 vs 0x8000 vs STP bits)
 *   3. 4bpp / 8bpp / 15bpp Morton TexPage decoding, STP classification & Texture Window
 *   4. 24bpp RGB display swizzling
 *   5. 64-slot strict LRU eviction, FNV-1a CLUT hash hits & palette-swap zero-redecode
 *   6. Dirty-rect partial & wrapped VRAM invalidation
 *   7. Per-8x8-tile STP masks & per-primitive UV-box classification
 *   8. Old 3DS small_mem 32-slot cap, MRU fast path & in-flight (current GPU frame) safety
 */

#include "psx3ds/gpu_hw.h"
#include "psx3ds/stats.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond, msg)                                                            \
    do {                                                                            \
        if (!(cond)) {                                                              \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));       \
            return 1;                                                               \
        }                                                                           \
    } while (0)

static int test_morton_bijection(void) {
    u8 seen64[64];
    memset(seen64, 0, sizeof(seen64));

    for (u32 y = 0; y < 8u; ++y) {
        for (u32 x = 0; x < 8u; ++x) {
            u32 expected = ((x & 1u) << 0) | ((y & 1u) << 1) |
                           ((x & 2u) << 1) | ((y & 2u) << 2) |
                           ((x & 4u) << 2) | ((y & 4u) << 3);
            u32 got = gpu_morton8x8_lut[y][x];
            CHECK(got == expected && got < 64u, "8x8 Morton LUT formula mismatch");
            seen64[got]++;
        }
    }
    for (u32 i = 0; i < 64u; ++i) {
        CHECK(seen64[i] == 1u, "8x8 Morton LUT not bijective");
    }

    u8 *seen_page = (u8 *)calloc(GPU_HW_TEXPAGE_PIXELS, 1u);
    CHECK(seen_page != NULL, "calloc seen_page");
    for (u32 y = 0; y < 256u; ++y) {
        for (u32 x = 0; x < 256u; ++x) {
            u32 idx = gpu_morton_index(x, y, 256u);
            CHECK(idx < GPU_HW_TEXPAGE_PIXELS, "gpu_morton_index out of range");
            seen_page[idx]++;
        }
    }
    for (u32 i = 0; i < GPU_HW_TEXPAGE_PIXELS; ++i) {
        if (seen_page[i] != 1u) {
            free(seen_page);
            CHECK(false, "256x256 Morton index not bijective");
        }
    }
    free(seen_page);
    return 0;
}

static int test_pixel_conversions(void) {
    /* PSX 0x0000 -> transparent (0,0,0,0) */
    CHECK(gpu_psx_to_rgba5551(0x0000u) == 0x0000u, "PSX 0x0000 -> RGBA5551 transparent");
    CHECK(gpu_psx_to_rgba8888(0x0000u) == 0x00000000u, "PSX 0x0000 -> RGBA8888 transparent");

    /* PSX 0x8000 (STP black!) -> NON-transparent black (A=1 in 5551, A=0x80 in 8888) */
    CHECK(gpu_psx_to_rgba5551(0x8000u) == 0x0001u, "PSX 0x8000 STP black -> RGBA5551 A=1");
    CHECK(gpu_psx_to_rgba8888(0x8000u) == 0x00000080u, "PSX 0x8000 STP black -> RGBA8888 A=0x80");

    /* Untextured/VRAM display black 0x0000 -> opaque A=1 */
    CHECK(gpu_psx_to_rgba5551_opaque(0x0000u) == 0x0001u, "opaque 0x0000 -> 0x0001");

    /* Pure R, G, B channel positions */
    CHECK(gpu_psx_to_rgba5551(0x001Fu) == 0xF801u, "PSX pure red -> 0xF801");
    CHECK(gpu_psx_to_rgba5551(0x03E0u) == 0x07C1u, "PSX pure green -> 0x07C1");
    CHECK(gpu_psx_to_rgba5551(0x7C00u) == 0x003Fu, "PSX pure blue -> 0x003F");

    /* RGBA8888 STP=0 vs STP=1 */
    CHECK(gpu_psx_to_rgba8888(0x001Fu) == 0xFF0000FFu, "PSX STP=0 red -> RGBA8888 A=0xFF");
    CHECK(gpu_psx_to_rgba8888(0x801Fu) == 0xFF000080u, "PSX STP=1 red -> RGBA8888 A=0x80");
    CHECK(gpu_psx_to_rgba8888(0x83E0u) == 0x00FF0080u, "PSX STP=1 green -> RGBA8888 A=0x80");
    CHECK(gpu_psx_to_rgba8888(0x7C00u) == 0x0000FFFFu, "PSX STP=0 blue -> RGBA8888 A=0xFF");

    /* Exact round-trip for all 32,768 15-bit RGB combinations */
    for (u32 c = 0u; c < 0x8000u; ++c) {
        u16 pica = gpu_psx_to_rgba5551_opaque((u16)c);
        u16 back = gpu_rgba5551_to_psx(pica);
        CHECK(back == (u16)c, "RGBA5551 <-> PSX round-trip mismatch");
    }
    return 0;
}

static int test_decoders_and_texwindow(u16 *vram) {
    u16 *buf5551 = (u16 *)malloc(GPU_HW_TEXPAGE_PIXELS * sizeof(u16));
    u32 *buf8888 = (u32 *)malloc(GPU_HW_TEXPAGE_PIXELS * sizeof(u32));
    CHECK(buf5551 != NULL && buf8888 != NULL, "alloc decode buffers");

    /* --- 4bpp MIXED test (transparent + STP=0 + STP=1 + 0x8000 STP black) --- */
    memset(vram, 0, GPU_HW_VRAM_W * GPU_HW_VRAM_H * sizeof(u16));
    u16 clut_y = 480u;
    vram[(clut_y << 10) + 0u] = 0x0000u; /* transparent */
    vram[(clut_y << 10) + 1u] = 0x001Fu; /* opaque red (STP=0) */
    vram[(clut_y << 10) + 2u] = 0x83E0u; /* semi green (STP=1) */
    vram[(clut_y << 10) + 3u] = 0x8000u; /* semi black (STP=1) */

    /* Write nibbles (0, 1, 2, 3) into word (x=0, y=0), and nibbles (3, 2, 1, 0) into (x=1, y=5) */
    vram[0] = 0x3210u;
    vram[(5u << 10) + 1u] = 0x0123u;

    GpuTexAlphaClass cls4 = gpu_morton_decode_4bpp_8888(buf8888, vram, 0u, 0u, 0u, clut_y, NULL, NULL);
    CHECK(cls4 == GPU_TEX_ALPHA_MIXED, "4bpp MIXED alpha classification");
    CHECK(buf8888[gpu_morton_index(0u, 0u, 256u)] == 0x00000000u, "4bpp texel(0,0) == transparent");
    CHECK(buf8888[gpu_morton_index(1u, 0u, 256u)] == 0xFF0000FFu, "4bpp texel(1,0) == opaque red");
    CHECK(buf8888[gpu_morton_index(2u, 0u, 256u)] == 0x00FF0080u, "4bpp texel(2,0) == STP green");
    CHECK(buf8888[gpu_morton_index(3u, 0u, 256u)] == 0x00000080u, "4bpp texel(3,0) == STP black");
    CHECK(buf8888[gpu_morton_index(4u, 5u, 256u)] == 0x00000080u, "4bpp texel(4,5) == STP black");
    CHECK(buf8888[gpu_morton_index(6u, 5u, 256u)] == 0xFF0000FFu, "4bpp texel(6,5) == opaque red");

    /* --- 8bpp ALL_OPAQUE with VRAM X wrap (tp_x = 960 wraps past 1024) --- */
    memset(vram, 0, GPU_HW_VRAM_W * GPU_HW_VRAM_H * sizeof(u16));
    vram[(490u << 10) + 42u]  = 0x7C00u; /* pure blue, STP=0 */
    vram[(490u << 10) + 200u] = 0x03FFu; /* yellow, STP=0 */
    /* u = 130 -> word offset 65 -> (960 + 65) & 1023 == 1! u = 131 -> high byte of word 1 */
    vram[(256u + 9u) * 1024u + 1u] = (u16)((200u << 8) | 42u);

    GpuTexAlphaClass cls8 = gpu_morton_decode_8bpp_5551(buf5551, vram, 960u, 256u, 0u, 490u, NULL, NULL);
    CHECK(cls8 == GPU_TEX_ALPHA_ALL_OPAQUE, "8bpp ALL_OPAQUE classification");
    CHECK(buf5551[gpu_morton_index(130u, 9u, 256u)] == gpu_psx_to_rgba5551(0x7C00u),
          "8bpp wrapped u=130 sample");
    CHECK(buf5551[gpu_morton_index(131u, 9u, 256u)] == gpu_psx_to_rgba5551(0x03FFu),
          "8bpp wrapped u=131 sample");

    /* --- 15bpp ALL_STP & Texture Window repeat test --- */
    memset(vram, 0, GPU_HW_VRAM_W * GPU_HW_VRAM_H * sizeof(u16));
    /* Populate a 16x16 window at (u=16..31, v=32..47) inside TexPage (128, 0) */
    for (u32 v = 0; v < 16u; ++v) {
        for (u32 u = 0; u < 16u; ++u) {
            u16 stp_col = (u16)(0x8000u | ((v & 0x1Fu) << 5) | (u & 0x1Fu));
            vram[((32u + v) << 10) + (128u + 16u + u)] = stp_col;
        }
    }
    /* mask = 0x1E -> ~(0x1E * 8) = ~0xF0 (16px repeat); off = (2, 4) -> (16, 32) */
    GpuTexWindowKey tw = { .mask_x = 0x1Eu, .mask_y = 0x1Eu, .off_x = 0x02u, .off_y = 0x04u };
    GpuTexAlphaClass cls15 = gpu_morton_decode_15bpp_5551(buf5551, vram, 128u, 0u, &tw, NULL);
    CHECK(cls15 == GPU_TEX_ALPHA_ALL_STP, "15bpp ALL_STP classification");
    u16 expect_5_7 = gpu_psx_to_rgba5551((u16)(0x8000u | (7u << 5) | 5u));
    CHECK(buf5551[gpu_morton_index(5u, 7u, 256u)] == expect_5_7, "15bpp tw (5,7)");
    CHECK(buf5551[gpu_morton_index(16u + 5u, 16u + 7u, 256u)] == expect_5_7, "15bpp tw repeat (21,23)");
    CHECK(buf5551[gpu_morton_index(160u + 5u, 208u + 7u, 256u)] == expect_5_7, "15bpp tw repeat (165,215)");

    /* --- 24bpp RGB display swizzle test --- */
    memset(vram, 0, GPU_HW_VRAM_W * GPU_HW_VRAM_H * sizeof(u16));
    u8 *row10 = (u8 *)(vram + (10u << 10));
    /* Pixel 0 at byte 0: (R=0x12, G=0x34, B=0x56), Pixel 1 at byte 3: (R=0xAB, G=0xCD, B=0xEF) */
    row10[0] = 0x12u; row10[1] = 0x34u; row10[2] = 0x56u;
    row10[3] = 0xABu; row10[4] = 0xCDu; row10[5] = 0xEFu;
    gpu_morton_swizzle_vram_24bpp_8888(buf8888, 256u, 256u, vram, 0u, 10u, 16u, 8u);
    CHECK(buf8888[gpu_morton_index(0u, 0u, 256u)] == 0x123456FFu, "24bpp pixel 0");
    CHECK(buf8888[gpu_morton_index(1u, 0u, 256u)] == 0xABCDEFffu, "24bpp pixel 1");

    free(buf8888);
    free(buf5551);
    return 0;
}

static int test_texcache_lru_clut_and_invalidation(u16 *vram) {
    GpuTexCache tc;
    PsxStats stats;
    memset(&stats, 0, sizeof(stats));
    memset(vram, 0, GPU_HW_VRAM_W * GPU_HW_VRAM_H * sizeof(u16));

    CHECK(gpu_texcache_init(&tc, true, 0u), "gpu_texcache_init");
    CHECK(tc.max_slots == GPU_HW_TEXCACHE_SLOTS && GPU_HW_TEXCACHE_SLOTS == 128u,
          "default 128 slots (v0.2.5 New 3DS)");

    /* Setup Page 0 (4bpp at 0,0) with Palette A at (0, 480) */
    u16 clut_a = (u16)(480u << 6);
    vram[(480u << 10) + 1u] = 0x001Fu; /* red */
    vram[0] = 0x1111u;

    bool hit = true;
    const GpuTexSlot *s0 = gpu_texcache_lookup(&tc, vram, 0u, 0u, clut_a, NULL, &stats, &hit);
    CHECK(s0 != NULL && !hit, "initial lookup is miss");
    CHECK(stats.gpu_tex_uploads == 1u && stats.gpu_tex_hits == 0u, "stats after 1st miss");
    CHECK(((const u16 *)s0->pixels)[0] == 0xF801u, "decoded red texel");

    /* Static repeat lookup: instant zero-redecode hit */
    s0 = gpu_texcache_lookup(&tc, vram, 0u, 0u, clut_a, NULL, &stats, &hit);
    CHECK(s0 != NULL && hit, "2nd lookup is hit");
    CHECK(stats.gpu_tex_uploads == 1u && stats.gpu_tex_hits == 1u, "stats after hit");

    /* Invalidate CLUT row WITHOUT changing CLUT contents -> FNV-1a hash matches -> ZERO redecode! */
    gpu_texcache_invalidate_vram(&tc, 0u, 480u, 16u, 1u);
    s0 = gpu_texcache_lookup(&tc, vram, 0u, 0u, clut_a, NULL, &stats, &hit);
    CHECK(s0 != NULL && hit, "same-content CLUT rewrite hits via FNV-1a");
    CHECK(stats.gpu_tex_uploads == 1u && stats.gpu_tex_hits == 2u, "zero upload on identical CLUT");

    /* In-place Palette Animation: overwrite (0, 480) with Palette B (blue), then swap back to A! */
    vram[(480u << 10) + 1u] = 0x7C00u; /* blue */
    gpu_texcache_invalidate_vram(&tc, 0u, 480u, 16u, 1u);
    const GpuTexSlot *sB = gpu_texcache_lookup(&tc, vram, 0u, 0u, clut_a, NULL, &stats, &hit);
    CHECK(sB != NULL && !hit && sB != s0, "Palette B allocates distinct slot, preserving Palette A");
    CHECK(((const u16 *)sB->pixels)[0] == 0x003Fu, "Palette B decoded blue");
    CHECK(stats.gpu_tex_uploads == 2u, "uploads == 2 after Palette B");

    /* Swap back to Palette A in place -> MUST HIT existing s0 with ZERO re-decoding! */
    vram[(480u << 10) + 1u] = 0x001Fu; /* red again */
    gpu_texcache_invalidate_vram(&tc, 0u, 480u, 16u, 1u);
    const GpuTexSlot *sA2 = gpu_texcache_lookup(&tc, vram, 0u, 0u, clut_a, NULL, &stats, &hit);
    CHECK(sA2 == s0 && hit, "in-place swap back to Palette A hits cached slot with zero redecode");
    CHECK(((const u16 *)sA2->pixels)[0] == 0xF801u, "Palette A still red");
    CHECK(stats.gpu_tex_uploads == 2u && stats.gpu_tex_hits == 3u, "zero upload on palette cycle");

    /* Partial Dirty-Rect Invalidation test */
    /* Populate Page 5 (tp_x = 320..383, tp_y = 0..255) */
    vram[320u] = 0x1111u;
    const GpuTexSlot *sP5 = gpu_texcache_lookup(&tc, vram, 5u, 0u, clut_a, NULL, &stats, &hit);
    CHECK(sP5 != NULL && !hit && stats.gpu_tex_uploads == 3u, "Page 5 initial upload");

    /* Dirty rect at (128, 0, 64, 64) touches NEITHER Page 0 (0..63) NOR Page 5 (320..383) */
    gpu_texcache_invalidate_vram(&tc, 128u, 0u, 64u, 64u);
    (void)gpu_texcache_lookup(&tc, vram, 0u, 0u, clut_a, NULL, &stats, &hit);
    CHECK(hit, "Page 0 unaffected by disjoint dirty rect");
    (void)gpu_texcache_lookup(&tc, vram, 5u, 0u, clut_a, NULL, &stats, &hit);
    CHECK(hit, "Page 5 unaffected by disjoint dirty rect");

    /* Dirty rect wrapping X from 1016 width 24 -> wraps into [0..15], dirtying Page 0 but NOT Page 5 */
    vram[(480u << 10) + 2u] = 0x03E0u; /* green at index 2 */
    gpu_texcache_invalidate_vram(&tc, 0u, 480u, 16u, 1u);
    vram[0] = 0x2222u;
    gpu_texcache_invalidate_vram(&tc, 1016u, 10u, 24u, 8u);

    /* Page 5 must only re-upload if its texels dirtied (CLUT changed so Page 5 uploads new CLUT, test clean CLUT first) */
    gpu_texcache_reset(&tc);
    memset(&stats, 0, sizeof(stats));
    (void)gpu_texcache_lookup(&tc, vram, 0u, 0u, clut_a, NULL, &stats, &hit);
    (void)gpu_texcache_lookup(&tc, vram, 5u, 0u, clut_a, NULL, &stats, &hit);
    CHECK(stats.gpu_tex_uploads == 2u, "seeded Page 0 and Page 5");

    vram[0] = 0x1111u;
    gpu_texcache_invalidate_vram(&tc, 1016u, 10u, 24u, 8u); /* wraps X into 0..15 -> hits Page 0 only */
    (void)gpu_texcache_lookup(&tc, vram, 5u, 0u, clut_a, NULL, &stats, &hit);
    CHECK(hit && stats.gpu_tex_uploads == 2u, "Page 5 clean after wrapped rect at X=1016..15");
    const GpuTexSlot *s0_re = gpu_texcache_lookup(&tc, vram, 0u, 0u, clut_a, NULL, &stats, &hit);
    CHECK(!hit && stats.gpu_tex_uploads == 3u, "Page 0 invalidated by wrapped rect at X=1016..15");
    CHECK(((const u16 *)s0_re->pixels)[0] == 0xF801u, "Page 0 re-decoded updated texel");

    /* --- 64-Slot Strict LRU Eviction Test (explicit 64-slot cap) --- */
    gpu_texcache_shutdown(&tc);
    CHECK(gpu_texcache_init(&tc, true, 64u) && tc.max_slots == 64u, "init 64-slot cache");
    memset(&stats, 0, sizeof(stats));
    for (u32 i = 0; i < 64u; ++i) {
        u16 row_y = (u16)(300u + i);
        vram[(row_y << 10) + 1u] = (u16)(0x0001u + i * 7u);
        u16 c_attr = (u16)(row_y << 6);
        const GpuTexSlot *si = gpu_texcache_lookup(&tc, vram, 0u, 0u, c_attr, NULL, &stats, &hit);
        CHECK(si != NULL && !hit, "filling 64 unique CLUT slots");
    }
    CHECK(stats.gpu_tex_uploads == 64u && stats.gpu_tex_hits == 0u, "64 slots filled");

    /* Touch slot 0 (row 300) so row 301 becomes the oldest LRU entry */
    (void)gpu_texcache_lookup(&tc, vram, 0u, 0u, (u16)(300u << 6), NULL, &stats, &hit);
    CHECK(hit && stats.gpu_tex_hits == 1u, "touch slot 0 hit");

    /* Insert 65th unique CLUT (row 364) -> must evict row 301! */
    vram[(364u << 10) + 1u] = 0x7FFFu;
    (void)gpu_texcache_lookup(&tc, vram, 0u, 0u, (u16)(364u << 6), NULL, &stats, &hit);
    CHECK(!hit && stats.gpu_tex_uploads == 65u, "65th entry triggers LRU eviction");

    /* Row 300 (touched) and rows 302..364 must ALL still be cache hits! */
    (void)gpu_texcache_lookup(&tc, vram, 0u, 0u, (u16)(300u << 6), NULL, &stats, &hit);
    CHECK(hit, "touched row 300 survived LRU eviction");
    for (u32 i = 2u; i <= 64u; ++i) {
        u16 row_y = (u16)(300u + i);
        (void)gpu_texcache_lookup(&tc, vram, 0u, 0u, (u16)(row_y << 6), NULL, &stats, &hit);
        CHECK(hit, "recent slot survived LRU eviction");
    }

    /* Row 301 was evicted, so looking it up now must be a miss! */
    (void)gpu_texcache_lookup(&tc, vram, 0u, 0u, (u16)(301u << 6), NULL, &stats, &hit);
    CHECK(!hit, "oldest LRU entry (row 301) was evicted as expected");

    gpu_texcache_shutdown(&tc);
    return 0;
}


static int test_tile_masks_classify(u16 *vram) {
    u32 *buf8888 = (u32 *)malloc(GPU_HW_TEXPAGE_PIXELS * sizeof(u32));
    u16 *buf5551 = (u16 *)malloc(GPU_HW_TEXPAGE_PIXELS * sizeof(u16));
    GpuTexTileMasks tm, tm2;
    CHECK(buf8888 != NULL && buf5551 != NULL, "alloc tile buffers");
    memset(vram, 0, GPU_HW_VRAM_W * GPU_HW_VRAM_H * sizeof(u16));

    /* CLUT: 0 transparent, 1 opaque red, 2 STP green, 3 STP black (0x8000) */
    u16 clut_y = 500u;
    vram[(clut_y << 10) + 1u] = 0x001Fu;
    vram[(clut_y << 10) + 2u] = 0x83E0u;
    vram[(clut_y << 10) + 3u] = 0x8000u;

    /* 4bpp page at (0,0): texels u in [0,16) v in [0,8) = 1 (STP0); u in [64,72) v in [128,136) = 3 */
    for (u32 v = 0; v < 8u; ++v) {
        for (u32 u = 0; u < 16u; u += 4u) {
            vram[(v << 10) + (u >> 2)] = 0x1111u;
        }
    }
    for (u32 v = 128u; v < 136u; ++v) {
        for (u32 u = 64u; u < 72u; u += 4u) {
            vram[(v << 10) + (u >> 2)] = 0x3333u;
        }
    }
    GpuTexAlphaClass cls = gpu_morton_decode_4bpp_8888(buf8888, vram, 0u, 0u, 0u, clut_y, NULL, &tm);
    CHECK(cls == GPU_TEX_ALPHA_MIXED, "page MIXED overall");
    CHECK(tm.stp0[0] == 0x3u && tm.stp1[0] == 0u, "row 0 tiles 0,1 STP0 only");
    CHECK(tm.stp1[16] == (1u << 8) && tm.stp0[16] == 0u, "row 16 tile 8 STP1 (0x8000) only");
    for (u32 r = 0; r < 32u; ++r) {
        if (r != 0u && r != 16u) {
            CHECK(tm.stp0[r] == 0u && tm.stp1[r] == 0u, "other rows empty");
        }
    }

    /* Same decode via RGBA5551 path must produce identical tile masks */
    (void)gpu_morton_decode_4bpp_5551(buf5551, vram, 0u, 0u, 0u, clut_y, NULL, &tm2);
    CHECK(memcmp(&tm, &tm2, sizeof(tm)) == 0, "5551 & 8888 tile masks identical");

    CHECK(gpu_tex_tiles_classify(&tm, 0, 0, 15, 7) == GPU_TEX_ALPHA_ALL_OPAQUE, "box over STP0 tiles");
    CHECK(gpu_tex_tiles_classify(&tm, 64, 128, 71, 135) == GPU_TEX_ALPHA_ALL_STP, "box over STP1 tile");
    CHECK(gpu_tex_tiles_classify(&tm, 200, 200, 230, 230) == GPU_TEX_ALPHA_ALL_OPAQUE, "empty box");
    CHECK(gpu_tex_tiles_classify(&tm, 0, 0, 71, 135) == GPU_TEX_ALPHA_MIXED, "box spanning both");
    CHECK(gpu_tex_tiles_classify(&tm, -20, -20, 300, 300) == GPU_TEX_ALPHA_MIXED, "full-span box");
    /* Wrapped box u = 250..260 covers tile columns 31 and 0..0 -> STP0 tile 0 in row 0 */
    CHECK(gpu_tex_tiles_classify(&tm, 250, 0, 260, 7) == GPU_TEX_ALPHA_ALL_OPAQUE, "wrapped u box");
    /* Wrapped box v = 250..260 covers rows 31 and 0 -> row 0 STP0 only */
    CHECK(gpu_tex_tiles_classify(&tm, 0, 250, 15, 260) == GPU_TEX_ALPHA_ALL_OPAQUE, "wrapped v box");

    /* 15bpp + 8bpp masks */
    memset(vram, 0, GPU_HW_VRAM_W * GPU_HW_VRAM_H * sizeof(u16));
    vram[(9u << 10) + 512u + 17u] = 0x8001u; /* STP1 at (17, 9) of 15bpp page tp_x = 512 */
    vram[(9u << 10) + 512u + 40u] = 0x0001u; /* STP0 at (40, 9) */
    cls = gpu_morton_decode_15bpp_8888(buf8888, vram, 512u, 0u, NULL, &tm);
    CHECK(cls == GPU_TEX_ALPHA_MIXED, "15bpp MIXED");
    CHECK(tm.stp1[1] == (1u << 2) && tm.stp0[1] == (1u << 5), "15bpp tile bits");

    /* 4bpp + 8bpp fast paths (tm == NULL and tm != NULL) across ALL_OPAQUE / ALL_STP / MIXED */
    u16 *buf5551_fast = (u16 *)calloc(GPU_HW_TEXPAGE_PIXELS, sizeof(u16));
    u32 *buf8888_fast = (u32 *)calloc(GPU_HW_TEXPAGE_PIXELS, sizeof(u32));
    CHECK(buf5551_fast != NULL && buf8888_fast != NULL, "calloc fastpath verify buffers");

    for (u32 mode = 0u; mode < 3u; ++mode) {
        memset(vram, 0, GPU_HW_VRAM_W * GPU_HW_VRAM_H * sizeof(u16));
        u16 clut4_y = 480u, clut8_y = 482u;
        for (u32 i = 1u; i < 16u; ++i) {
            u16 stp = (mode == 1u || (mode == 2u && (i & 1u) != 0u)) ? 0x8000u : 0x0000u;
            vram[(clut4_y << 10) + i] = (u16)(stp | (i << 10) | ((16u - i) << 5) | i);
        }
        for (u32 i = 1u; i < 256u; ++i) {
            u16 stp = (mode == 1u || (mode == 2u && (i & 1u) != 0u)) ? 0x8000u : 0x0000u;
            vram[(clut8_y << 10) + i] = (u16)(stp | ((i & 31u) << 10) | (i & 31u) | 0x0100u);
        }
        for (u32 y = 0u; y < 256u; ++y) {
            for (u32 x = 0u; x < 64u; ++x) {
                vram[(y << 10) + 64u + x] = (u16)((((x * 3u + y) & 0xFu)) |
                                                  (((x + y) & 0xFu) << 4) |
                                                  (((x * 5u + y) & 0xFu) << 8) |
                                                  (((x ^ y) & 0xFu) << 12));
            }
            for (u32 x = 0u; x < 128u; ++x) {
                vram[(y << 10) + 512u + x] = (u16)(((x * 7u + y) & 0xFFu) |
                                                   (((x * 11u + y * 3u) & 0xFFu) << 8));
            }
        }
        GpuTexAlphaClass exp_cls = (mode == 0u) ? GPU_TEX_ALPHA_ALL_OPAQUE
                                                : ((mode == 1u) ? GPU_TEX_ALPHA_ALL_STP
                                                                : GPU_TEX_ALPHA_MIXED);
        GpuTexAlphaClass c4_tm = gpu_morton_decode_4bpp_5551(
            buf5551, vram, 64u, 0u, 0u, clut4_y, NULL, &tm);
        GpuTexAlphaClass c4_notm = gpu_morton_decode_4bpp_5551(
            buf5551_fast, vram, 64u, 0u, 0u, clut4_y, NULL, NULL);
        CHECK(c4_tm == exp_cls && c4_notm == exp_cls, "4bpp 5551 alpha class exact");
        CHECK(memcmp(buf5551, buf5551_fast, GPU_HW_TEXPAGE_PIXELS * sizeof(u16)) == 0,
              "4bpp 5551 tm==NULL matches tm!=NULL");
        for (u32 sy = 0u; sy < 256u; sy += 37u) {
            for (u32 sx = 0u; sx < 256u; sx += 19u) {
                u16 w = vram[(sy << 10) + 64u + (sx >> 2)];
                u32 idx = (w >> ((sx & 3u) << 2)) & 0xFu;
                u16 exp5551 = gpu_psx_to_rgba5551(vram[(clut4_y << 10) + idx]);
                CHECK(buf5551[gpu_morton_index(sx, sy, 256u)] == exp5551,
                      "4bpp 5551 fastpath sample pixel exact");
            }
        }

        GpuTexAlphaClass c4_8 = gpu_morton_decode_4bpp_8888(
            buf8888, vram, 64u, 0u, 0u, clut4_y, NULL, &tm2);
        CHECK(c4_8 == exp_cls && memcmp(&tm, &tm2, sizeof(tm)) == 0, "4bpp 8888 tm matches 5551");

        GpuTexAlphaClass c8_tm = gpu_morton_decode_8bpp_5551(
            buf5551, vram, 512u, 0u, 0u, clut8_y, NULL, &tm);
        GpuTexAlphaClass c8_notm = gpu_morton_decode_8bpp_5551(
            buf5551_fast, vram, 512u, 0u, 0u, clut8_y, NULL, NULL);
        CHECK(c8_tm == exp_cls && c8_notm == exp_cls, "8bpp 5551 alpha class exact");
        CHECK(memcmp(buf5551, buf5551_fast, GPU_HW_TEXPAGE_PIXELS * sizeof(u16)) == 0,
              "8bpp 5551 tm==NULL matches tm!=NULL");
        for (u32 sy = 0u; sy < 256u; sy += 37u) {
            for (u32 sx = 0u; sx < 256u; sx += 19u) {
                u16 w = vram[(sy << 10) + 512u + (sx >> 1)];
                u32 idx = (w >> ((sx & 1u) << 3)) & 0xFFu;
                u16 exp5551 = gpu_psx_to_rgba5551(vram[(clut8_y << 10) + idx]);
                CHECK(buf5551[gpu_morton_index(sx, sy, 256u)] == exp5551,
                      "8bpp 5551 fastpath sample pixel exact");
            }
        }

        GpuTexAlphaClass c8_8 = gpu_morton_decode_8bpp_8888(
            buf8888, vram, 512u, 0u, 0u, clut8_y, NULL, &tm2);
        CHECK(c8_8 == exp_cls && memcmp(&tm, &tm2, sizeof(tm)) == 0, "8bpp 8888 tm matches 5551");
    }

    free(buf5551_fast);
    free(buf8888_fast);
    free(buf8888);
    free(buf5551);
    return 0;
}

static int test_small_mem_mru_inflight(u16 *vram) {
    GpuTexCache tc;
    PsxStats stats;
    bool hit = false;
    memset(&stats, 0, sizeof(stats));
    memset(vram, 0, GPU_HW_VRAM_W * GPU_HW_VRAM_H * sizeof(u16));

    /* --- Old 3DS: 32-slot cap, RGBA5551 only --- */
    CHECK(gpu_texcache_init(&tc, false, GPU_HW_TEXCACHE_SLOTS_SMALL), "init small_mem");
    CHECK(tc.max_slots == 32u && !tc.allow_rgba8, "small_mem config");
    vram[(400u << 10) + 1u] = 0x001Fu;
    vram[(400u << 10) + 2u] = 0x8000u; /* MIXED CLUT -> still 5551 */
    vram[0] = 0x2121u;
    const GpuTexSlot *sm = gpu_texcache_lookup(&tc, vram, 0u, 0u, (u16)(400u << 6), NULL, &stats, &hit);
    CHECK(sm != NULL && !sm->is_rgba8 && sm->pixel_bytes == GPU_HW_TEXPAGE_PIXELS * 2u,
          "small_mem MIXED page stays RGBA5551");
    for (u32 i = 0; i < 40u; ++i) {
        u16 row_y = (u16)(300u + i);
        vram[(row_y << 10) + 1u] = (u16)(0x0001u + i);
        (void)gpu_texcache_lookup(&tc, vram, 0u, 0u, (u16)(row_y << 6), NULL, &stats, &hit);
        CHECK(!hit, "small_mem unique CLUT miss");
    }
    for (u32 i = 32u; i < GPU_HW_TEXCACHE_SLOTS; ++i) {
        CHECK(!tc.slots[i].valid && tc.slots[i].pixels == NULL, "slots >= 32 never used");
    }
    gpu_texcache_shutdown(&tc);

    /* --- MRU fast path --- */
    memset(&stats, 0, sizeof(stats));
    CHECK(gpu_texcache_init(&tc, true, 0u), "init full");
    const GpuTexSlot *a = gpu_texcache_lookup(&tc, vram, 0u, 0u, (u16)(300u << 6), NULL, &stats, &hit);
    const GpuTexSlot *b = gpu_texcache_lookup(&tc, vram, 0u, 0u, (u16)(301u << 6), NULL, &stats, &hit);
    CHECK(a != NULL && b != NULL && a != b, "two slots");
    CHECK(tc.mru == (u32)(b - tc.slots), "mru tracks last slot");
    const GpuTexSlot *b2 = gpu_texcache_lookup(&tc, vram, 0u, 0u, (u16)(301u << 6), NULL, &stats, &hit);
    CHECK(b2 == b && hit, "mru hit");
    gpu_texcache_shutdown(&tc);

    /* --- In-flight safety: 4-slot cache, every slot referenced in frame 7 --- */
    memset(&stats, 0, sizeof(stats));
    CHECK(gpu_texcache_init(&tc, true, 4u), "init 4 slots");
    gpu_texcache_set_frame(&tc, 7u);
    const GpuTexSlot *f[4];
    for (u32 i = 0; i < 4u; ++i) {
        f[i] = gpu_texcache_lookup(&tc, vram, 0u, 0u, (u16)((300u + i) << 6), NULL, &stats, &hit);
        CHECK(f[i] != NULL && f[i]->last_frame == 7u, "slot stamped with frame");
    }
    u32 gen0 = f[0]->decode_gen;
    /* Texel rewrite of page 0 while frame 7 is still unsubmitted: must NOT re-decode in place */
    vram[0] = 0x3333u;
    gpu_texcache_invalidate_vram(&tc, 0u, 0u, 4u, 1u);
    const GpuTexSlot *st5 = gpu_texcache_lookup(&tc, vram, 0u, 0u, (u16)(300u << 6), NULL, &stats, &hit);
    CHECK(st5 == NULL && tc.stalled, "all slots in flight -> stall");
    CHECK(f[0]->decode_gen == gen0, "in-flight slot pixels untouched");

    /* Backend submits + waits -> next frame: lookup succeeds and re-decodes */
    gpu_texcache_set_frame(&tc, 8u);
    const GpuTexSlot *st6 = gpu_texcache_lookup(&tc, vram, 0u, 0u, (u16)(300u << 6), NULL, &stats, &hit);
    CHECK(st6 != NULL && !hit && !tc.stalled && st6->last_frame == 8u, "retry after frame advance");

    /* Mixed in-flight: a frame-8 slot is never chosen as victim while older ones exist */
    const GpuTexSlot *n1 = gpu_texcache_lookup(&tc, vram, 0u, 0u, (u16)(310u << 6), NULL, &stats, &hit);
    CHECK(n1 != NULL && n1 != st6, "new page avoids in-flight victim");
    gpu_texcache_shutdown(&tc);
    return 0;
}

/*
 * v0.2.4 regression (Winning Eleven 3 title screen right-column stripes on the PICA200
 * backend): an 8bpp TexPage at tp_x = 960 must not wrap onto the framebuffer at X = 0..63
 * for coherence/invalidation, GPU->shadow readback must only touch GPU-dirty cells (never
 * write back CPU-uploaded texels with a forced STP bit), and CPU uploads are exact 8x8 tiles.
 */
static int test_texpage_wrap_and_cell_coherence(u16 *vram) {
    /* 1. TexPage coherence width clamps at the right VRAM edge */
    CHECK(gpu_texpage_coherence_width(960u, 1u) == 64u, "8bpp tp_x=960 clamps to 64 words");
    CHECK(gpu_texpage_coherence_width(896u, 1u) == 128u, "8bpp tp_x=896 keeps 128 words");
    CHECK(gpu_texpage_coherence_width(960u, 0u) == 64u, "4bpp tp_x=960 keeps 64 words");
    CHECK(gpu_texpage_coherence_width(768u, 2u) == 256u, "15bpp tp_x=768 keeps 256 words");
    CHECK(gpu_texpage_coherence_width(832u, 2u) == 192u, "15bpp tp_x=832 clamps to 192 words");

    /* 2. Texcache: framebuffer writes at X = 0..63 never invalidate the tp_x = 960 page */
    GpuTexCache tc;
    PsxStats stats;
    memset(&stats, 0, sizeof(stats));
    memset(vram, 0, GPU_HW_VRAM_W * GPU_HW_VRAM_H * sizeof(u16));
    CHECK(gpu_texcache_init(&tc, false, 0u), "gpu_texcache_init (5551)");
    u16 clut = (u16)(480u << 6);
    for (u32 i = 0u; i < 256u; ++i) {
        vram[(480u << 10) + i] = (u16)(0x0400u | i);
    }
    vram[960u] = 0x8100u; /* texels 0x00, 0x81 */
    const u16 tp960 = 0x000Fu; /* tp_x = 15 * 64 = 960, tp_y = 0 */
    bool hit = true;
    const GpuTexSlot *s = gpu_texcache_lookup(&tc, vram, tp960, 1u, clut, NULL, &stats, &hit);
    CHECK(s != NULL && !hit && stats.gpu_tex_uploads == 1u, "tp_x=960 8bpp initial decode");
    gpu_texcache_invalidate_vram(&tc, 0u, 0u, 64u, 256u); /* framebuffer at X = 0..63 */
    s = gpu_texcache_lookup(&tc, vram, tp960, 1u, clut, NULL, &stats, &hit);
    CHECK(s != NULL && hit && stats.gpu_tex_uploads == 1u,
          "tp_x=960 8bpp page NOT invalidated by dirty rect at X=0..63 (no wrap)");
    gpu_texcache_invalidate_vram(&tc, 1008u, 0u, 16u, 16u);
    s = gpu_texcache_lookup(&tc, vram, tp960, 1u, clut, NULL, &stats, &hit);
    CHECK(s != NULL && !hit && stats.gpu_tex_uploads == 2u, "tp_x=960 page invalidated at X=1008");
    gpu_texcache_shutdown(&tc);

    /* 3. Fully-covered cell masks (with X wrap) */
    u64 cols = 0ULL;
    u32 rows = 0u;
    gpu_vram_rect_full_cell_masks(960u, 0u, 64u, 256u, &cols, &rows);
    CHECK(cols == 0xF000000000000000ULL && rows == 0x0000FFFFu, "full cells of (960,0,64,256)");
    gpu_vram_rect_full_cell_masks(8u, 8u, 16u, 16u, &cols, &rows);
    CHECK(cols == 0ULL && rows == 0u, "unaligned 16x16 rect covers no full cell");
    gpu_vram_rect_full_cell_masks(1008u, 0u, 32u, 16u, &cols, &rows);
    CHECK(cols == 0x8000000000000001ULL && rows == 1u, "wrapping rect covers cells 63 and 0");

    /* 4. Readback touches only GPU-dirty cells (+ exclusion rect) */
    u16 *tiled = (u16 *)malloc(GPU_HW_VRAM_W * GPU_HW_VRAM_H * sizeof(u16));
    CHECK(tiled != NULL, "alloc tiled VRAM image");
    for (u32 y = 0u; y < GPU_HW_VRAM_H; ++y) {
        for (u32 x = 0u; x < GPU_HW_VRAM_W; ++x) {
            tiled[gpu_vram_tiled_index(x, y)] = gpu_psx_to_rgba5551_opaque(0x1234u);
            vram[(y << 10) + x] = 0x00AAu; /* 8bpp texel pair, STP bit clear */
        }
    }
    u64 dirty[GPU_HW_CELL_ROWS];
    memset(dirty, 0, sizeof(dirty));
    dirty[0] = 1ULL << 0;  /* framebuffer cell (0..15, 0..15) */
    dirty[1] = 1ULL << 1;  /* cell (16..31, 16..31) */
    gpu_vram_rect_cell_masks(960u, 0u, 128u, 256u, &cols, &rows); /* wraps: cells 60..63, 0..3 */
    u32 n = gpu_morton_readback_cells(vram, tiled, dirty, cols, rows, 20u, 20u, 4u, 4u);
    CHECK(n == 2u, "readback copied exactly the 2 dirty cells");
    CHECK(vram[(5u << 10) + 7u] == 0x1234u, "dirty framebuffer cell synced from vram_tex");
    CHECK(vram[(17u << 10) + 17u] == 0x1234u, "dirty cell (1,1) synced outside exclusion");
    CHECK(vram[(21u << 10) + 21u] == 0x00AAu, "exclusion rect pixels left untouched");
    for (u32 y = 0u; y < 256u; ++y) {
        for (u32 x = 960u; x < 1024u; ++x) {
            CHECK(vram[(y << 10) + x] == 0x00AAu,
                  "non-dirty tp_x=960 texels never written back (no forced STP bit)");
        }
    }
    CHECK(vram[(5u << 10) + 40u] == 0x00AAu, "non-dirty cell (0,2) untouched");

    /* 5. Exact 8x8-tile upload mask (with X wrap) */
    u64 tiles[GPU_HW_TILE_ROWS][GPU_HW_TILE_WORDS];
    memset(tiles, 0, sizeof(tiles));
    gpu_vram_rect_tile_mark(tiles, 1020u, 4u, 8u, 2u);
    CHECK(tiles[0][1] == (1ULL << 63) && tiles[0][0] == 1ULL, "tile mark wraps 1020..1027");
    CHECK(tiles[1][0] == 0ULL && tiles[1][1] == 0ULL, "tile row 1 untouched");
    memset(tiled, 0, GPU_HW_VRAM_W * GPU_HW_VRAM_H * sizeof(u16));
    vram[(3u << 10) + 1023u] = 0x001Fu;
    vram[(3u << 10) + 2u]    = 0x7C00u;
    CHECK(gpu_morton_upload_tiles(tiled, vram, tiles) == 2u, "uploaded exactly 2 tiles");
    CHECK(tiled[gpu_vram_tiled_index(1023u, 3u)] == gpu_psx_to_rgba5551_opaque(0x001Fu),
          "tile 127 uploaded");
    CHECK(tiled[gpu_vram_tiled_index(2u, 3u)] == gpu_psx_to_rgba5551_opaque(0x7C00u),
          "tile 0 uploaded");
    CHECK(tiled[gpu_vram_tiled_index(8u, 3u)] == 0u, "tile 1 (not dirty) not uploaded");
    free(tiled);
    return 0;
}

/*
 * v0.2.5 regression (Winning Eleven 3 animated CLUTs 0x7fd4..0x7fd6 rewritten every frame):
 * each rewrite leaves the previous decode CLUT-dirty. Those stale slots must be recycled
 * before ANY clean, live texture is evicted -- even when the live pages are older in LRU
 * order -- and the LINEAR RAM byte budget caps how many slots ever get storage.
 */
static int test_texcache_clut_dirty_victim_priority(u16 *vram) {
    GpuTexCache tc;
    PsxStats stats;
    bool hit = false;
    memset(&stats, 0, sizeof(stats));
    memset(vram, 0, GPU_HW_VRAM_W * GPU_HW_VRAM_H * sizeof(u16));

    CHECK(gpu_texcache_init(&tc, false, 8u), "init 8-slot cache");

    /* 7 clean, live 4bpp pages (texpage 1..7) sharing one static CLUT at row 300 */
    u16 clut_static = (u16)(300u << 6);
    vram[(300u << 10) + 1u] = 0x001Fu;
    const GpuTexSlot *live[8];
    for (u32 tp = 1u; tp <= 7u; ++tp) {
        vram[tp * 64u] = 0x1111u;
        live[tp] = gpu_texcache_lookup(&tc, vram, (u16)tp, 0u, clut_static, NULL, &stats, &hit);
        CHECK(live[tp] != NULL && !hit, "live page decoded");
    }
    /* Animated page 0 with its CLUT at row 480: the 8th (last free) slot, newest in LRU */
    u16 clut_anim = (u16)(480u << 6);
    vram[0] = 0x1111u;
    vram[(480u << 10) + 1u] = 0x0001u;
    CHECK(gpu_texcache_lookup(&tc, vram, 0u, 0u, clut_anim, NULL, &stats, &hit) != NULL && !hit,
          "animated page decoded");
    CHECK(stats.gpu_tex_uploads == 8u, "cache full (8 slots)");

    /* 40 frames of palette animation with never-repeating colours */
    for (u32 f = 0u; f < 40u; ++f) {
        vram[(480u << 10) + 1u] = (u16)(0x0002u + f);
        gpu_texcache_invalidate_vram(&tc, 0u, 480u, 16u, 1u);
        const GpuTexSlot *sa = gpu_texcache_lookup(&tc, vram, 0u, 0u, clut_anim, NULL, &stats, &hit);
        CHECK(sa != NULL && !hit, "new palette decodes");
        CHECK(((const u16 *)sa->pixels)[0] == gpu_psx_to_rgba5551((u16)(0x0002u + f)),
              "animated page shows the current palette");
        for (u32 tp = 1u; tp <= 7u; ++tp) {
            CHECK(sa != live[tp], "stale CLUT slot recycled instead of a live page");
        }
    }
    CHECK(stats.gpu_tex_uploads == 48u, "one decode per animation frame");

    /* Every live page is still resident with zero re-decodes */
    u32 uploads_before = stats.gpu_tex_uploads;
    for (u32 tp = 1u; tp <= 7u; ++tp) {
        const GpuTexSlot *s = gpu_texcache_lookup(&tc, vram, (u16)tp, 0u, clut_static, NULL, &stats, &hit);
        CHECK(s == live[tp] && hit, "live page survived CLUT animation");
    }
    CHECK(stats.gpu_tex_uploads == uploads_before, "no live page re-decoded");
    gpu_texcache_shutdown(&tc);

    /* --- LINEAR RAM byte budget: 3 RGBA5551 pages for a 16-slot cache --- */
    memset(&stats, 0, sizeof(stats));
    CHECK(gpu_texcache_init(&tc, false, 16u), "init 16-slot cache");
    gpu_texcache_set_byte_budget(&tc, 3u * GPU_HW_TEXPAGE_PIXELS * 2u);
    for (u32 tp = 0u; tp < 6u; ++tp) {
        vram[tp * 64u] = 0x1111u;
        CHECK(gpu_texcache_lookup(&tc, vram, (u16)tp, 0u, clut_static, NULL, &stats, &hit) != NULL,
              "budgeted lookup succeeds");
        CHECK(tc.bytes_alloc <= 3u * GPU_HW_TEXPAGE_PIXELS * 2u, "storage stays within budget");
    }
    u32 with_storage = 0u;
    for (u32 i = 0u; i < tc.max_slots; ++i) {
        with_storage += (tc.slots[i].pixels != NULL) ? 1u : 0u;
    }
    CHECK(with_storage == 3u, "only 3 slots ever allocated storage");
    /* Strict LRU among the 3 resident pages: 3, 4, 5 hit; 2 was evicted */
    for (u32 tp = 3u; tp < 6u; ++tp) {
        (void)gpu_texcache_lookup(&tc, vram, (u16)tp, 0u, clut_static, NULL, &stats, &hit);
        CHECK(hit, "most recent pages resident under budget");
    }
    gpu_texcache_shutdown(&tc);
    CHECK(tc.bytes_alloc == 0u, "shutdown releases all storage");
    return 0;
}

static int test_texcache_hint_table(u16 *vram) {
    GpuTexCache tc;
    PsxStats stats;
    bool hit = false;
    memset(&stats, 0, sizeof(stats));
    memset(vram, 0, GPU_HW_VRAM_W * GPU_HW_VRAM_H * sizeof(u16));

    CHECK(gpu_texcache_init(&tc, false, 16u), "init 16-slot cache for hint test");
    for (u32 i = 0u; i < GPU_HW_TEXCACHE_HINT_SIZE; ++i) {
        CHECK(tc.fast_idx[i] == 0xFFu, "init clears fast_idx to 0xFF");
    }

    u16 clut = (u16)(400u << 6);
    vram[(400u << 10) + 1u] = 0x001Fu;
    vram[(400u << 10) + 2u] = 0x03E0u;
    const GpuTexSlot *slots[4];
    for (u32 tp = 0u; tp < 4u; ++tp) {
        vram[tp * 64u] = (u16)(0x1111u + tp);
        slots[tp] = gpu_texcache_lookup(&tc, vram, (u16)tp, 0u, clut, NULL, &stats, &hit);
        CHECK(slots[tp] != NULL && !hit, "hint test initial upload");
    }

    /* Alternating between pages ensures MRU misses while fast_idx must hit */
    for (u32 round = 0u; round < 8u; ++round) {
        u32 tp = round & 3u;
        const GpuTexSlot *s = gpu_texcache_lookup(&tc, vram, (u16)tp, 0u, clut, NULL, &stats, &hit);
        CHECK(s == slots[tp] && hit, "alternating non-MRU lookup hits via hint table");
    }
    CHECK(stats.gpu_tex_uploads == 4u && stats.gpu_tex_hits == 8u, "hint hits without extra uploads");

    /* Invalidating one page must bypass stale hint cleanly and re-decode */
    vram[1u * 64u] = 0x2222u;
    gpu_texcache_invalidate_vram(&tc, 64u, 0u, 64u, 256u);
    const GpuTexSlot *s1 = gpu_texcache_lookup(&tc, vram, 1u, 0u, clut, NULL, &stats, &hit);
    CHECK(s1 != NULL && !hit, "invalidated page misses cleanly despite hint entry");
    CHECK(((const u16 *)s1->pixels)[0] == gpu_psx_to_rgba5551(0x03E0u), "re-decoded pixel updated");

    gpu_texcache_reset(&tc);
    for (u32 i = 0u; i < GPU_HW_TEXCACHE_HINT_SIZE; ++i) {
        CHECK(tc.fast_idx[i] == 0xFFu, "reset clears fast_idx to 0xFF");
    }
    gpu_texcache_shutdown(&tc);
    return 0;
}

static int test_morton_24bpp_tile_fastpath(u16 *vram) {
    memset(vram, 0, GPU_HW_VRAM_W * GPU_HW_VRAM_H * sizeof(u16));

    /* Fill 320x240 24bpp source starting at (128, 16) with deterministic RGB bytes */
    const u16 sx = 128u, sy = 16u;
    for (u32 y = 0u; y < 240u; y++) {
        u8 *row = (u8 *)(vram + (((sy + y) & 0x1FFu) << 10)) + sx * 2u;
        for (u32 x = 0u; x < 320u; x++) {
            row[x * 3u + 0u] = (u8)((x * 3u + y) & 0xFFu);
            row[x * 3u + 1u] = (u8)((y * 5u + x) & 0xFFu);
            row[x * 3u + 2u] = (u8)((x ^ (y * 7u)) & 0xFFu);
        }
    }

    u32 *dst512 = (u32 *)calloc(512u * 256u, sizeof(u32));
    CHECK(dst512 != NULL, "calloc 512x256 RGBA8 buffer");
    gpu_morton_swizzle_vram_24bpp_8888(dst512, 512u, 256u, vram, sx, sy, 320u, 240u);

    for (u32 y = 0u; y < 240u; y++) {
        for (u32 x = 0u; x < 320u; x++) {
            u32 r8 = (u32)((x * 3u + y) & 0xFFu);
            u32 g8 = (u32)((y * 5u + x) & 0xFFu);
            u32 b8 = (u32)((x ^ (y * 7u)) & 0xFFu);
            u32 exp = (r8 << 24) | (g8 << 16) | (b8 << 8) | 0xFFu;
            u32 got = dst512[gpu_morton_index(x, y, 512u)];
            CHECK(got == exp, "tile-order 24bpp swizzle matches Morton index pixel-for-pixel");
        }
    }
    free(dst512);

    /* Odd-sized 19x13 fallback into 64x32 buffer */
    u32 *dst64 = (u32 *)calloc(64u * 32u, sizeof(u32));
    CHECK(dst64 != NULL, "calloc 64x32 RGBA8 buffer");
    gpu_morton_swizzle_vram_24bpp_8888(dst64, 64u, 32u, vram, sx, sy, 19u, 13u);
    for (u32 y = 0u; y < 13u; y++) {
        for (u32 x = 0u; x < 19u; x++) {
            u32 r8 = (u32)((x * 3u + y) & 0xFFu);
            u32 g8 = (u32)((y * 5u + x) & 0xFFu);
            u32 b8 = (u32)((x ^ (y * 7u)) & 0xFFu);
            u32 exp = (r8 << 24) | (g8 << 16) | (b8 << 8) | 0xFFu;
            u32 got = dst64[gpu_morton_index(x, y, 64u)];
            CHECK(got == exp, "odd-sized 24bpp swizzle fallback exact");
        }
    }
    free(dst64);
    return 0;
}

static int test_round8_layout_and_tri_uv_fastpath(u16 *vram) {
    CHECK(sizeof(GpuTexSlot) <= 96u, "GpuTexSlot stays compact without embedded GpuTexTileMasks");

    GpuTexCache tc;
    CHECK(gpu_texcache_init(&tc, true, GPU_HW_TEXCACHE_SLOTS), "gpu_texcache_init");
    memset(vram, 0, GPU_HW_VRAM_W * GPU_HW_VRAM_H * sizeof(u16));
    /* Mixed texels (STP=0 and STP=1) in top-left 8x8 tile of page (0,0) */
    vram[0] = 0x001Fu;
    vram[1] = 0x801Fu;
    bool hit = true;
    const GpuTexSlot *s = gpu_texcache_lookup(&tc, vram, 0x0080u, 2u, 0u, NULL, NULL, &hit);
    CHECK(s != NULL && !hit, "15bpp lookup allocates slot");
    u32 idx = (u32)(s - tc.slots);
    GpuTexAlphaClass cls = gpu_tex_tiles_classify(&tc.slot_tiles[idx], 0, 0, 7, 7);
    CHECK(cls == GPU_TEX_ALPHA_MIXED, "out-of-line slot_tiles classifies mixed tile");
    gpu_texcache_reset(&tc);
    CHECK(tc.slot_tiles[idx].stp0[0] == 0u && tc.slot_tiles[idx].stp1[0] == 0u,
          "reset zeroes out-of-line slot_tiles");
    gpu_texcache_shutdown(&tc);

    /* Integer fastpath (< 2.5x minification) vs float reciprocal equivalence */
    u32 rng = 0x13572468u;
    for (u32 iter = 0u; iter < 5000u; ++iter) {
        s32 det, nu;
        if (iter < 12u) {
            static const s32 k_edges[12][2] = {
                { 1, 2 }, { -1, 2 }, { 3, 2 }, { -3, 2 },
                { 5, 2 }, { -5, 2 }, { 0, 7 }, { 4, 3 },
                { -4, 3 }, { 7, -3 }, { 2, -2 }, { -2, -2 }
            };
            nu  = k_edges[iter][0];
            det = k_edges[iter][1];
        } else {
            rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
            det = (s32)(rng & 0x7FFu) - 1024;
            if (det == 0) det = 1;
            rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
            nu = ((s32)(rng & 0xFFFu) - 2048);
        }
        s32 cu_flt = 8;
        if (nu != 0) {
            float q = (float)nu * (1.0f / (float)det);
            cu_flt -= (s32)(q >= 0.0f ? (q + 0.5f) : (q - 0.5f));
        }
        s32 cu_int = 8;
        if (nu != 0) {
            u32 d  = (u32)(det < 0 ? -det : det);
            u32 u2 = (u32)(nu < 0 ? -nu : nu) << 1;
            if (u2 < d * 5u) {
                if (u2 >= d) {
                    s32 mag = (u2 < d * 3u) ? 1 : 2;
                    cu_int -= ((nu ^ det) < 0) ? -mag : mag;
                }
            } else {
                float q = (float)nu * (1.0f / (float)det);
                cu_int -= (s32)(q >= 0.0f ? (q + 0.5f) : (q - 0.5f));
            }
        }
        CHECK(cu_int == cu_flt, "integer tri_uv_to_hw fastpath matches float formula");
    }
    return 0;
}

int main(void) {
    u16 *vram = (u16 *)calloc(GPU_HW_VRAM_W * GPU_HW_VRAM_H, sizeof(u16));
    CHECK(vram != NULL, "calloc 1 MiB shadow VRAM");

    if (test_morton_bijection() != 0 ||
        test_pixel_conversions() != 0 ||
        test_decoders_and_texwindow(vram) != 0 ||
        test_texcache_lru_clut_and_invalidation(vram) != 0 ||
        test_tile_masks_classify(vram) != 0 ||
        test_small_mem_mru_inflight(vram) != 0 ||
        test_texpage_wrap_and_cell_coherence(vram) != 0 ||
        test_texcache_clut_dirty_victim_priority(vram) != 0 ||
        test_texcache_hint_table(vram) != 0 ||
        test_morton_24bpp_tile_fastpath(vram) != 0 ||
        test_round8_layout_and_tri_uv_fastpath(vram) != 0) {
        free(vram);
        return 1;
    }

    free(vram);
    printf("test_gpuhw_texcache PASS\n");
    return 0;
}
