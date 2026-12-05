#include <3ds.h>
#include <stdalign.h>
#include <string.h>

#include "plat_3ds_internal.h"

/*
 * Nintendo 3DS NDSP Single Looping Circular DMA Ring + Smooth Dynamic Rate Control
 *
 *  Hardware / libctru design:
 *   - Instead of submitting 8 discrete one-shot ndspWaveBufs (where ndspiReadChnState
 *     can mass-retire queued buffers when its DSP cursor advances or seq == 0, causing
 *     continuous 50 ms stop/re-prime audio holes), we submit ONE looping ndspWaveBuf over
 *     a 16,384-frame (64 KiB, ~371 ms) circular PCM16 DMA buffer in LINEAR RAM and stream
 *     continuously ahead of ndspChnGetSamplePos(CTR_NDSP_CH).
 *   - Dynamic Rate Control (DRC) smoothly scales the TeakLite hardware resampler around
 *     44,228 Hz (NTSC) / 44,312 Hz (PAL) within [0.96x, 1.03x] based on ring lead so
 *     minor frame-time jitter is absorbed silently without audible pitch/speed shifts.
 *   - A 4,096-frame (93 ms) pre-flushed zero guard (preceded by a 96-frame linear fade
 *     tail) is always maintained ahead of g_write_pos so even a heavy CPU/loading stall
 *     fades cleanly to silence instead of looping stale audio.
 *
 *  Thread ownership:
 *   - Core 1/2 (spu_core1_worker) -> ctr_audio_render_core1(): renders queued SPU work into
 *     sys->spu.out_ring. Never touches g_linear_pcm, g_loop_wb, DSP cache, or ndsp*.
 *   - Core 0 (main loop / pacer slices) -> ctr_audio_step_core1(): drains out_ring /
 *     g_push_ring directly into g_linear_pcm, cleans D-cache, and steers DRC.
 */

#define CTR_NDSP_CH              0
#define CTR_NDSP_DMA_FRAMES      16384u /* 64 KiB stereo PCM16 (power-of-two, ~371 ms) */
#define CTR_NDSP_DMA_MASK        (CTR_NDSP_DMA_FRAMES - 1u)
#define CTR_NDSP_BUF_FRAMES      735u   /* 44100 / 60 = 735 stereo frames (16.67 ms) */
#define CTR_NDSP_PRIME_FRAMES    4410u  /* 100.0 ms initial prime matching steady-state target */
#define CTR_NDSP_LOW_FLOOR       1470u  /* 33.3 ms: full MIN_FACTOR rate stretch floor */
#define CTR_NDSP_TARGET_LEAD     4410u  /* 100.0 ms steady-state DMA ring lead */
#define CTR_NDSP_MAX_LEAD        7350u  /* 166.7 ms: max write lead ahead of DSP cursor */
#define CTR_NDSP_RECOVER_LEAD    512u   /* 11.6 ms safe lead when recovering from hard freeze */
#define CTR_NDSP_DSP_SAFE_MARGIN 256u   /* 5.8 ms cursor margin never overwritten on recovery */
#define CTR_NDSP_GUARD_FRAMES    4096u  /* 92.9 ms zeroed + flushed silence guard ahead */
#define CTR_NDSP_FADE_FRAMES     96u    /* 2.2 ms linear fade-out/in ramp */

/* Base NDSP rates matched to the host 60.00 Hz NTSC / 50.00 Hz PAL pacer */
#define CTR_NDSP_RATE_NTSC       44228.0f
#define CTR_NDSP_RATE_PAL        44312.0f
#define CTR_NDSP_MIN_FACTOR      0.96f  /* -4.0% max gentle stretch (preserves pitch) */
#define CTR_NDSP_MAX_FACTOR      1.03f  /* +3.0% gentle catch-up */
#define CTR_NDSP_DRC_INTERVAL_US 12000ULL
#define CTR_NDSP_RING_FRAMES     8192u
#define CTR_NDSP_RING_MASK       (CTR_NDSP_RING_FRAMES - 1u)

/* Async SPU worker watermarks */
#define CTR_SPU_TARGET_FRAMES    (CTR_NDSP_BUF_FRAMES * 4u)
#define CTR_SPU_CHUNK_FRAMES     64u
#define CTR_SPU_MAX_CHUNKS       48u
#define CTR_SPU_PRESSURE_CMDS    128u   /* Core 0 helps if Core 2 falls behind */

static bool        g_ndsp_ready = false;
static PsxSystem  *g_bound_sys = NULL;
static s16        *g_linear_pcm = NULL;
static ndspWaveBuf g_loop_wb;
static u32         g_write_pos = 0u;
static s16         g_last_l = 0;
static s16         g_last_r = 0;
static bool        g_stream_active = false;
static bool        g_underrun_latched = false;
static bool        g_need_fade_in = true;
static float       g_ndsp_rate = CTR_NDSP_RATE_NTSC;
static float       g_applied_rate = CTR_NDSP_RATE_NTSC;
static int         g_rate_mode = 0;
static u64         g_last_rate_us = 0ULL;

static alignas(32) u32 g_render_lock = 0u; /* Core 1/2 render vs Core 0 fallback */
static alignas(32) u32 g_pump_lock = 0u;   /* Core 0 pump re-entrancy guard */
static alignas(32) u32 g_worker_render_us = 0u;
static alignas(32) u32 g_worker_chunks = 0u;

/* Live diagnostics / HUD / UDP telemetry */
static u32  g_wb_submitted = 0u;
static u32  g_wb_active = 0u;
static u32  g_pcm_peak = 0u;
static bool g_logged_first_audio = false;
static u32  g_und_log_count = 0u;

/* Sleep / restore / DSP cancel hooks and playback stall watchdog (Core 0 only) */
static aptHookCookie g_audio_apt_cookie;
static bool          g_audio_apt_hooked = false;
static dspHookCookie g_audio_dsp_cookie;
static bool          g_audio_dsp_hooked = false;

static volatile u32 g_apt_suspended   = 0u;
static volatile u32 g_dsp_sleeping    = 0u;
static volatile u32 g_dsp_wake_seen   = 0u;
static volatile u32 g_dsp_cancel_seen = 0u;
static volatile u32 g_dsp_wake_ms     = 0u;
static volatile u32 g_resume_pending  = 0u;
static volatile u32 g_reinit_pending  = 0u;

static u32 g_wd_last_pos    = 0u;
static u32 g_wd_last_fc     = 0u;
static u64 g_wd_last_us     = 0ULL;
static u32 g_wd_stall_polls = 0u;
static u32 g_wd_rearm_tries = 0u;

/* Lock-free SPSC staging ring for sync plat_audio_push() */
static s16             g_push_ring[CTR_NDSP_RING_FRAMES * 2u];
static alignas(32) u32 g_push_w = 0u;
static alignas(32) u32 g_push_r = 0u;

static inline float abs_f32(float x) {
    return (x < 0.0f) ? -x : x;
}

static void flush_dma_segment(u32 frame_off, u32 frame_cnt) {
    if (!g_linear_pcm || frame_cnt == 0u) {
        return;
    }
    u32 byte_start = (frame_off * 4u) & ~31u;
    u32 byte_end = ((frame_off + frame_cnt) * 4u + 31u) & ~31u;
    u32 max_bytes = CTR_NDSP_DMA_FRAMES * 4u;
    if (byte_end > max_bytes) {
        byte_end = max_bytes;
    }
    if (byte_end <= byte_start) {
        return;
    }
    u8 *ptr = (u8 *)g_linear_pcm + byte_start;
    u32 len = byte_end - byte_start;
    if (R_FAILED(svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)ptr, len))) {
        (void)DSP_FlushDataCache(ptr, len);
    }
}

static void flush_dma_range(u32 start_frame, u32 count_frames) {
    if (!g_linear_pcm || count_frames == 0u) {
        return;
    }
    if (count_frames >= CTR_NDSP_DMA_FRAMES) {
        flush_dma_segment(0u, CTR_NDSP_DMA_FRAMES);
        return;
    }
    u32 pos = start_frame & CTR_NDSP_DMA_MASK;
    u32 seg1 = CTR_NDSP_DMA_FRAMES - pos;
    if (seg1 >= count_frames) {
        flush_dma_segment(pos, count_frames);
    } else {
        flush_dma_segment(pos, seg1);
        flush_dma_segment(0u, count_frames - seg1);
    }
}

static void zero_dma_range(u32 start_frame, u32 count_frames) {
    if (!g_linear_pcm || count_frames == 0u) {
        return;
    }
    if (count_frames >= CTR_NDSP_DMA_FRAMES) {
        memset(g_linear_pcm, 0, CTR_NDSP_DMA_FRAMES * 4u);
        flush_dma_segment(0u, CTR_NDSP_DMA_FRAMES);
        return;
    }
    u32 pos = start_frame & CTR_NDSP_DMA_MASK;
    u32 seg1 = CTR_NDSP_DMA_FRAMES - pos;
    if (seg1 >= count_frames) {
        memset(g_linear_pcm + (size_t)pos * 2u, 0, (size_t)count_frames * 4u);
    } else {
        memset(g_linear_pcm + (size_t)pos * 2u, 0, (size_t)seg1 * 4u);
        memset(g_linear_pcm, 0, (size_t)(count_frames - seg1) * 4u);
    }
    flush_dma_range(pos, count_frames);
}

static void write_fade_tail(u32 pos_frame) {
    if (!g_linear_pcm) {
        return;
    }
    s32 l = g_last_l;
    s32 r = g_last_r;
    for (u32 i = 0u; i < CTR_NDSP_FADE_FRAMES; i++) {
        u32 idx = (pos_frame + i) & CTR_NDSP_DMA_MASK;
        s32 weight = (s32)(CTR_NDSP_FADE_FRAMES - 1u - i);
        g_linear_pcm[idx * 2u + 0u] = (s16)((l * weight) / (s32)CTR_NDSP_FADE_FRAMES);
        g_linear_pcm[idx * 2u + 1u] = (s16)((r * weight) / (s32)CTR_NDSP_FADE_FRAMES);
    }
}

/* Lock-free hooks: may run from apt/dsp callbacks; never call ndsp/DSP/plat_log here. */
static void audio_dsp_hook(DSP_HookType hook) {
    switch (hook) {
        case DSPHOOK_ONSLEEP:
            __atomic_store_n(&g_dsp_wake_seen, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&g_dsp_sleeping, 1u, __ATOMIC_RELEASE);
            break;
        case DSPHOOK_ONWAKEUP:
            __atomic_store_n(&g_dsp_wake_ms, (u32)(plat_time_us() / 1000ULL), __ATOMIC_RELEASE);
            __atomic_store_n(&g_resume_pending, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&g_dsp_wake_seen, 1u, __ATOMIC_RELEASE);
            break;
        case DSPHOOK_ONCANCEL:
            __atomic_store_n(&g_dsp_wake_ms, (u32)(plat_time_us() / 1000ULL), __ATOMIC_RELEASE);
            __atomic_store_n(&g_reinit_pending, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&g_resume_pending, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&g_dsp_cancel_seen, 1u, __ATOMIC_RELEASE);
            break;
        default:
            break;
    }
}

static void audio_apt_hook(APT_HookType hook, void *param) {
    (void)param;
    switch (hook) {
        case APTHOOK_ONSUSPEND:
        case APTHOOK_ONSLEEP:
        case APTHOOK_ONEXIT:
            __atomic_store_n(&g_apt_suspended, 1u, __ATOMIC_RELEASE);
            break;
        case APTHOOK_ONRESTORE:
        case APTHOOK_ONWAKEUP:
            __atomic_store_n(&g_dsp_sleeping, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&g_dsp_wake_seen, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&g_resume_pending, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&g_apt_suspended, 0u, __ATOMIC_RELEASE);
            break;
        default:
            break;
    }
}

/*
 * Reset NDSP channel 0 and prepare the single looping circular DMA wavebuf (not yet queued
 * until initial prime frames arrive). Core 0 only.
 */
static void configure_ndsp_channel_locked(void) {
    ndspChnReset(CTR_NDSP_CH);
    ndspChnWaveBufClear(CTR_NDSP_CH);
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspSetClippingMode(NDSP_CLIP_SOFT);
    ndspSetMasterVol(1.0f);
    ndspChnSetInterp(CTR_NDSP_CH, NDSP_INTERP_LINEAR);
    g_ndsp_rate = CTR_NDSP_RATE_NTSC;
    g_applied_rate = CTR_NDSP_RATE_NTSC;
    g_rate_mode = 0;
    ndspChnSetRate(CTR_NDSP_CH, g_ndsp_rate);
    ndspChnSetFormat(CTR_NDSP_CH, NDSP_FORMAT_STEREO_PCM16);
    float mix[12];
    memset(mix, 0, sizeof(mix));
    mix[0] = 1.0f; /* Front Left */
    mix[1] = 1.0f; /* Front Right */
    ndspChnSetMix(CTR_NDSP_CH, mix);
    ndspChnSetPaused(CTR_NDSP_CH, false);

    if (g_linear_pcm) {
        zero_dma_range(0u, CTR_NDSP_DMA_FRAMES);
    }
    memset(&g_loop_wb, 0, sizeof(g_loop_wb));
    g_loop_wb.data_vaddr = g_linear_pcm;
    g_loop_wb.nsamples = CTR_NDSP_DMA_FRAMES;
    g_loop_wb.looping = true;
    g_loop_wb.status = NDSP_WBUF_FREE;

    g_write_pos = 0u;
    g_last_l = 0;
    g_last_r = 0;
    g_stream_active = false;
    g_underrun_latched = false;
    g_need_fade_in = true;
    g_last_rate_us = 0ULL;
    g_wd_last_pos = 0u;
    g_wd_last_fc = ndspGetFrameCount();
    g_wd_last_us = plat_time_us();
    g_wd_stall_polls = 0u;
}

static bool reinit_ndsp_locked(void) {
    if (g_audio_dsp_hooked) {
        dspUnhook(&g_audio_dsp_cookie);
        g_audio_dsp_hooked = false;
    }
    if (g_ndsp_ready) {
        ndspChnWaveBufClear(CTR_NDSP_CH);
        ndspChnReset(CTR_NDSP_CH);
        ndspExit();
        g_ndsp_ready = false;
    }

    Result rc = ndspInit();
    if (R_FAILED(rc)) {
        plat_log("[audio_ndsp] reinit ndspInit failed (0x%08X)\n", (unsigned)rc);
        g_ndsp_ready = false;
        g_stream_active = false;
        return false;
    }

    g_ndsp_ready = true;
    dspHook(&g_audio_dsp_cookie, audio_dsp_hook);
    g_audio_dsp_hooked = true;

    __atomic_store_n(&g_dsp_cancel_seen, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_reinit_pending, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_resume_pending, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_dsp_sleeping, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_dsp_wake_seen, 0u, __ATOMIC_RELEASE);

    configure_ndsp_channel_locked();
    g_wd_rearm_tries = 0u;
    plat_log("[audio_ndsp] full NDSP reinit ok (fc=%u)\n", (unsigned)ndspGetFrameCount());
    return true;
}

bool ctr_audio_init(PsxSystem *sys) {
    g_bound_sys = sys;
    g_push_w = 0u;
    g_push_r = 0u;

    if (g_ndsp_ready) {
        return true;
    }

    Result rc = ndspInit();
    if (R_FAILED(rc)) {
        plat_log("[audio_ndsp] ndspInit failed (0x%08X) — silent audio fallback\n", (unsigned)rc);
        g_ndsp_ready = false;
        return false;
    }

    u32 total_bytes = CTR_NDSP_DMA_FRAMES * 4u;
    g_linear_pcm = (s16 *)linearMemAlign(total_bytes, 0x80u);
    if (!g_linear_pcm) {
        ndspExit();
        g_ndsp_ready = false;
        return false;
    }

    configure_ndsp_channel_locked();
    g_ndsp_ready = true;
    __atomic_store_n(&g_apt_suspended, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_dsp_sleeping, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_dsp_wake_seen, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_dsp_cancel_seen, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_dsp_wake_ms, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_resume_pending, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_reinit_pending, 0u, __ATOMIC_RELEASE);
    if (!g_audio_dsp_hooked) {
        dspHook(&g_audio_dsp_cookie, audio_dsp_hook);
        g_audio_dsp_hooked = true;
    }
    if (!g_audio_apt_hooked) {
        aptHook(&g_audio_apt_cookie, audio_apt_hook, NULL);
        g_audio_apt_hooked = true;
    }
    plat_log("[audio_ndsp] initialized %uHz stereo PCM16 (loop DMA %u frames)\n",
             (unsigned)CTR_NDSP_RATE_NTSC, (unsigned)CTR_NDSP_DMA_FRAMES);
    return true;
}

/* Called on Core 0 with the Core 1/2 workers stopped (boot / reset / autorun start) */
void ctr_audio_bind_system(PsxSystem *sys) {
    __atomic_store_n(&g_push_w, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_push_r, 0u, __ATOMIC_RELAXED);
    if (g_ndsp_ready) {
        configure_ndsp_channel_locked();
    } else {
        g_write_pos = 0u;
        g_last_l = 0;
        g_last_r = 0;
        g_stream_active = false;
        g_underrun_latched = false;
        g_need_fade_in = true;
    }
    g_wb_submitted = 0u;
    g_wb_active = 0u;
    g_pcm_peak = 0u;
    g_logged_first_audio = false;
    g_und_log_count = 0u;
    g_wd_last_pos = 0u;
    g_wd_last_fc = 0u;
    g_wd_last_us = 0ULL;
    g_wd_stall_polls = 0u;
    g_wd_rearm_tries = 0u;
    __atomic_store_n(&g_resume_pending, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_worker_render_us, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_worker_chunks, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bound_sys, sys, __ATOMIC_RELEASE);
    plat_log("[audio_ndsp] channel reset for game boot (ndsp=%d)\n", (int)g_ndsp_ready);
}

static u32 spu_out_queued(const PsxSystem *sys) {
    if (!sys || !sys->spu.out_ring || sys->spu.out_cap == 0u) {
        return 0u;
    }
    u32 sw = __atomic_load_n(&sys->spu.out_w, __ATOMIC_ACQUIRE);
    u32 sr = __atomic_load_n(&sys->spu.out_r, __ATOMIC_ACQUIRE);
    u32 q = sw - sr;
    return (q > sys->spu.out_cap) ? sys->spu.out_cap : q;
}

/* Frames pop_samples(sys, ...) can deliver right now (async out_ring + push ring) */
static u32 queued_frames_for(const PsxSystem *sys) {
    u32 w = __atomic_load_n(&g_push_w, __ATOMIC_ACQUIRE);
    u32 r = __atomic_load_n(&g_push_r, __ATOMIC_ACQUIRE);
    u32 n = w - r;
    n += spu_out_queued(sys);
    return n;
}

u32 ctr_audio_queued_frames(void) {
    return queued_frames_for(__atomic_load_n(&g_bound_sys, __ATOMIC_ACQUIRE));
}

void ctr_audio_get_diag(u32 *out_wb_submitted, u32 *out_wb_active, u32 *out_pcm_peak) {
    if (out_wb_submitted) {
        *out_wb_submitted = g_wb_submitted;
    }
    if (out_wb_active) {
        *out_wb_active = g_wb_active;
    }
    if (out_pcm_peak) {
        *out_pcm_peak = g_pcm_peak;
    }
}

/* Core 0 only: sole consumer of both the SPU out_ring and the push staging ring */
static u32 pop_samples(PsxSystem *sys, s16 *dst, u32 want_frames) {
    u32 got = 0u;

    if (sys && sys->spu.async_mode && sys->spu.out_ring && sys->spu.out_cap > 0u) {
        u32 sw = __atomic_load_n(&sys->spu.out_w, __ATOMIC_ACQUIRE);
        u32 sr = sys->spu.out_r;
        if ((sw - sr) > sys->spu.out_cap) {
            sr = sw - sys->spu.out_cap;
        }
        while (got < want_frames && sr != sw) {
            u32 idx = sr % sys->spu.out_cap;
            dst[got * 2u + 0u] = sys->spu.out_ring[idx * 2u + 0u];
            dst[got * 2u + 1u] = sys->spu.out_ring[idx * 2u + 1u];
            sr++;
            got++;
        }
        __atomic_store_n(&sys->spu.out_r, sr, __ATOMIC_RELEASE);
    }

    u32 pw = __atomic_load_n(&g_push_w, __ATOMIC_ACQUIRE);
    u32 pr = g_push_r;
    while (got < want_frames && pr != pw) {
        u32 idx = pr & CTR_NDSP_RING_MASK;
        dst[got * 2u + 0u] = g_push_ring[idx * 2u + 0u];
        dst[got * 2u + 1u] = g_push_ring[idx * 2u + 1u];
        pr++;
        got++;
    }
    __atomic_store_n(&g_push_r, pr, __ATOMIC_RELEASE);

    return got;
}

static u32 pop_samples_into_dma(PsxSystem *sys, u32 start_frame, u32 max_frames) {
    u32 pos = start_frame & CTR_NDSP_DMA_MASK;
    u32 total = 0u;
    while (total < max_frames) {
        u32 chunk = max_frames - total;
        u32 till_end = CTR_NDSP_DMA_FRAMES - pos;
        if (chunk > till_end) {
            chunk = till_end;
        }
        u32 got = pop_samples(sys, g_linear_pcm + (size_t)pos * 2u, chunk);
        total += got;
        pos = (pos + got) & CTR_NDSP_DMA_MASK;
        if (got < chunk) {
            break;
        }
    }
    return total;
}

static void trim_out_ring_to(PsxSystem *sys, u32 keep_frames) {
    if (!sys || !sys->spu.async_mode || !sys->spu.out_ring || sys->spu.out_cap == 0u) {
        return;
    }
    u32 sw = __atomic_load_n(&sys->spu.out_w, __ATOMIC_ACQUIRE);
    u32 sr = sys->spu.out_r;
    u32 q = sw - sr;
    if (q > sys->spu.out_cap) {
        sr = sw - sys->spu.out_cap;
        q = sys->spu.out_cap;
    }
    if (q > keep_frames) {
        __atomic_store_n(&sys->spu.out_r, sw - keep_frames, __ATOMIC_RELEASE);
    }
}

static void discard_queued_audio_locked(PsxSystem *sys) {
    trim_out_ring_to(sys, 0u);
    u32 pw = __atomic_load_n(&g_push_w, __ATOMIC_ACQUIRE);
    __atomic_store_n(&g_push_r, pw, __ATOMIC_RELEASE);
}

static void update_pcm_stats_and_fade_in(const PsxSystem *sys, u32 start_frame, u32 count,
                                         bool fade_in) {
    if (!g_linear_pcm || count == 0u) {
        return;
    }
    if (fade_in) {
        u32 n = (count < CTR_NDSP_FADE_FRAMES) ? count : CTR_NDSP_FADE_FRAMES;
        for (u32 i = 0u; i < n; i++) {
            u32 idx = (start_frame + i) & CTR_NDSP_DMA_MASK;
            s32 num = (s32)(i + 1u);
            s32 l = ((s32)g_linear_pcm[idx * 2u + 0u] * num) / (s32)CTR_NDSP_FADE_FRAMES;
            s32 r = ((s32)g_linear_pcm[idx * 2u + 1u] * num) / (s32)CTR_NDSP_FADE_FRAMES;
            g_linear_pcm[idx * 2u + 0u] = (s16)l;
            g_linear_pcm[idx * 2u + 1u] = (s16)r;
        }
    }
    u32 buf_peak = 0u;
    for (u32 i = 0u; i < count; i++) {
        u32 idx = (start_frame + i) & CTR_NDSP_DMA_MASK;
        s32 l = g_linear_pcm[idx * 2u + 0u];
        s32 r = g_linear_pcm[idx * 2u + 1u];
        u32 al = (u32)(l < 0 ? -l : l);
        u32 ar = (u32)(r < 0 ? -r : r);
        if (al > buf_peak) {
            buf_peak = al;
        }
        if (ar > buf_peak) {
            buf_peak = ar;
        }
    }
    u32 last_idx = (start_frame + count - 1u) & CTR_NDSP_DMA_MASK;
    g_last_l = g_linear_pcm[last_idx * 2u + 0u];
    g_last_r = g_linear_pcm[last_idx * 2u + 1u];
    g_pcm_peak = (buf_peak >= g_pcm_peak) ? buf_peak : ((g_pcm_peak * 15u + buf_peak) >> 4);

    if (!g_logged_first_audio && buf_peak > 16u) {
        g_logged_first_audio = true;
        plat_log("[audio_ndsp] audio active: sub=%u peak=%u spucnt=0x%04X\n",
                 (unsigned)g_wb_submitted, (unsigned)buf_peak,
                 sys ? (unsigned)sys->spu.spucnt : 0u);
    }
}

static u32 dma_lead_frames(void) {
    if (!g_ndsp_ready || !g_stream_active ||
        __atomic_load_n(&g_apt_suspended, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&g_dsp_sleeping, __ATOMIC_ACQUIRE) != 0u) {
        return 0u;
    }
    u32 play_pos = ndspChnGetSamplePos(CTR_NDSP_CH) & CTR_NDSP_DMA_MASK;
    u32 raw_ahead = (g_write_pos - play_pos) & CTR_NDSP_DMA_MASK;
    if (raw_ahead > (CTR_NDSP_DMA_FRAMES / 2u)) {
        return 0u;
    }
    return raw_ahead;
}

/*
 * Core 1/2 (spu_core1_worker, every 500 us) — and Core 0 fallback: render ONLY emulated time
 * Core 0 already queued into sys->spu.out_ring.
 */
static void audio_render_core1_impl(PsxSystem *sys, bool count_worker) {
    if (!sys) {
        sys = __atomic_load_n(&g_bound_sys, __ATOMIC_ACQUIRE);
    }
    if (!sys || !sys->spu.async_mode || sys->spu.irq_enabled) {
        return;
    }
    if (count_worker && spu_cmd_backlog(sys) == 0u) {
        return;
    }
    if (__atomic_exchange_n(&g_render_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        return;
    }
    u64 t0 = count_worker ? plat_time_us() : 0ULL;
    u32 rendered_chunks = 0u;
    for (u32 chunk = 0u; chunk < CTR_SPU_MAX_CHUNKS; chunk++) {
        u32 backlog = spu_cmd_backlog(sys);
        if (backlog == 0u) {
            break;
        }
        if (spu_out_queued(sys) >= CTR_SPU_TARGET_FRAMES && backlog < CTR_SPU_PRESSURE_CMDS) {
            break;
        }
        if (spu_render_queued_async(sys, CTR_SPU_CHUNK_FRAMES) == 0u &&
            spu_cmd_backlog(sys) == backlog) {
            break;
        }
        rendered_chunks++;
    }
    if (count_worker && rendered_chunks > 0u) {
        u32 dt = (u32)(plat_time_us() - t0);
        __atomic_fetch_add(&g_worker_render_us, dt, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_worker_chunks, rendered_chunks, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&g_render_lock, 0u, __ATOMIC_RELEASE);
}

void ctr_audio_render_core1(PsxSystem *sys) {
    audio_render_core1_impl(sys, false);
}

void ctr_audio_render_worker(PsxSystem *sys) {
    audio_render_core1_impl(sys, true);
}

static void update_ndsp_rate_drc(PsxSystem *sys, u32 raw_ahead, u32 total_q, u64 now_us) {
    if (!sys) {
        return;
    }
    if (g_last_rate_us != 0ULL && (now_us - g_last_rate_us) < CTR_NDSP_DRC_INTERVAL_US) {
        return;
    }
    g_last_rate_us = now_us;

    bool pal = (sys->gpu.disp.pal != 0u);
    float base = pal ? CTR_NDSP_RATE_PAL : CTR_NDSP_RATE_NTSC;
    float factor = 1.0f;
    u32 eff_lead = (raw_ahead < total_q) ? raw_ahead : total_q;

    if (eff_lead < CTR_NDSP_TARGET_LEAD) {
        float t = (eff_lead <= CTR_NDSP_LOW_FLOOR)
                      ? 0.0f
                      : (float)(eff_lead - CTR_NDSP_LOW_FLOOR) /
                            (float)(CTR_NDSP_TARGET_LEAD - CTR_NDSP_LOW_FLOOR);
        factor = CTR_NDSP_MIN_FACTOR + (1.0f - CTR_NDSP_MIN_FACTOR) * t;
    } else if (total_q > CTR_NDSP_TARGET_LEAD) {
        float excess = (float)(total_q - CTR_NDSP_TARGET_LEAD) /
                       (float)(CTR_NDSP_MAX_LEAD - CTR_NDSP_TARGET_LEAD);
        if (excess > 1.0f) {
            excess = 1.0f;
        }
        factor = 1.0f + (CTR_NDSP_MAX_FACTOR - 1.0f) * excess;
    }

    float target = base * factor;
    g_ndsp_rate += (target - g_ndsp_rate) * 0.15f;

    if (abs_f32(g_ndsp_rate - g_applied_rate) >= 6.0f) {
        g_applied_rate = g_ndsp_rate;
        ndspChnSetRate(CTR_NDSP_CH, g_applied_rate);
    }

    if (g_applied_rate < base - 20.0f) {
        g_rate_mode = -1;
    } else if (g_applied_rate > base + 20.0f) {
        g_rate_mode = 1;
    } else {
        g_rate_mode = 0;
    }
}

static void audio_pump_locked(PsxSystem *sys) {
    u64 now_us = plat_time_us();

    if (__atomic_exchange_n(&g_reinit_pending, 0u, __ATOMIC_ACQ_REL) != 0u) {
        __atomic_store_n(&g_resume_pending, 0u, __ATOMIC_RELEASE);
        if (!reinit_ndsp_locked()) {
            return;
        }
        discard_queued_audio_locked(sys);
        if (sys) {
            sys->stats.audio_rearms++;
        }
        return;
    }
    if (__atomic_exchange_n(&g_resume_pending, 0u, __ATOMIC_ACQ_REL) != 0u) {
        plat_log("[audio_ndsp] wake/restore rearm: fc=%u play=%d st=%u pos=%u\n",
                 (unsigned)ndspGetFrameCount(), (int)ndspChnIsPlaying(CTR_NDSP_CH),
                 (unsigned)g_loop_wb.status, (unsigned)ndspChnGetSamplePos(CTR_NDSP_CH));
        g_wd_rearm_tries = 0u;
        configure_ndsp_channel_locked();
        discard_queued_audio_locked(sys);
        if (sys) {
            sys->stats.audio_rearms++;
        }
        return;
    }

    /* Recover cleanly if HOME menu / sleep stopped our looping wavebuf */
    if (g_stream_active && g_loop_wb.status != NDSP_WBUF_PLAYING &&
        g_loop_wb.status != NDSP_WBUF_QUEUED) {
        plat_log("[audio_ndsp] REARM st=%u play=%d pos=%u w=%u\n",
                 (unsigned)g_loop_wb.status, (int)ndspChnIsPlaying(CTR_NDSP_CH),
                 (unsigned)ndspChnGetSamplePos(CTR_NDSP_CH), (unsigned)g_write_pos);
        configure_ndsp_channel_locked();
        if (sys) {
            sys->stats.audio_rearms++;
        }
    }

    u32 ahead_est = dma_lead_frames();
    if (sys && sys->spu.async_mode && !sys->spu.irq_enabled && spu_cmd_backlog(sys) > 0u) {
        bool need_sync = (!g_stream_active && queued_frames_for(sys) < CTR_NDSP_PRIME_FRAMES) ||
                         (g_stream_active && ahead_est < (CTR_NDSP_BUF_FRAMES * 2u) &&
                          queued_frames_for(sys) < CTR_NDSP_BUF_FRAMES);
        if (need_sync) {
            u64 ts = plat_time_us();
            spu_drain_all_cmds_sync(sys);
            sys->stats.us_audio_sync += (u32)(plat_time_us() - ts);
            sys->stats.audio_sync_drains++;
        } else if (spu_cmd_backlog(sys) >= CTR_SPU_PRESSURE_CMDS) {
            u64 ts = plat_time_us();
            ctr_audio_render_core1(sys);
            sys->stats.us_audio_sync += (u32)(plat_time_us() - ts);
            sys->stats.audio_sync_drains++;
        }
    }

    /* 1. Startup / post-rearm prime */
    if (!g_stream_active) {
        u32 avail = queued_frames_for(sys);
        if (avail < CTR_NDSP_PRIME_FRAMES) {
            g_wb_active = 0u;
            return;
        }
        u32 want = (avail > CTR_NDSP_MAX_LEAD) ? CTR_NDSP_MAX_LEAD : avail;
        u32 got = pop_samples_into_dma(sys, 0u, want);
        if (got == 0u) {
            g_wb_active = 0u;
            return;
        }
        g_wb_submitted++;
        update_pcm_stats_and_fade_in(sys, 0u, got, true);
        write_fade_tail(got);
        flush_dma_range(0u, got + CTR_NDSP_FADE_FRAMES);
        /* [got + 32 .. CTR_NDSP_DMA_FRAMES) is already zeroed & flushed from configure */
        g_write_pos = got & CTR_NDSP_DMA_MASK;

        bool pal = (sys && sys->gpu.disp.pal != 0u);
        g_ndsp_rate = pal ? CTR_NDSP_RATE_PAL : CTR_NDSP_RATE_NTSC;
        g_applied_rate = g_ndsp_rate;
        g_rate_mode = 0;
        ndspChnSetRate(CTR_NDSP_CH, g_applied_rate);

        g_loop_wb.status = NDSP_WBUF_FREE;
        ndspChnWaveBufAdd(CTR_NDSP_CH, &g_loop_wb);
        ndspChnSetPaused(CTR_NDSP_CH, false);
        g_stream_active = true;
        g_underrun_latched = false;
        g_need_fade_in = false;
        g_last_rate_us = now_us;
        g_wd_last_pos = 0u;
        g_wd_last_fc = ndspGetFrameCount();
        g_wd_last_us = now_us;
        g_wd_stall_polls = 0u;
        g_wb_active = got / CTR_NDSP_BUF_FRAMES;
        return;
    }

    /* 2. Steady-state streaming ahead of DSP cursor */
    u32 play_pos = ndspChnGetSamplePos(CTR_NDSP_CH) & CTR_NDSP_DMA_MASK;
    bool chn_playing = ndspChnIsPlaying(CTR_NDSP_CH);
    u32 cur_fc = ndspGetFrameCount();
    if (chn_playing && play_pos != g_wd_last_pos) {
        g_wd_last_pos = play_pos;
        g_wd_last_fc = cur_fc;
        g_wd_last_us = now_us;
        g_wd_stall_polls = 0u;
        g_wd_rearm_tries = 0u;
    } else {
        g_wd_stall_polls++;
        if (g_wd_stall_polls >= 4u && (now_us - g_wd_last_us) >= 300000ULL) {
            bool fc_alive = (cur_fc != g_wd_last_fc);
            bool cancel_seen = (__atomic_load_n(&g_dsp_cancel_seen, __ATOMIC_ACQUIRE) != 0u);
            plat_log("[audio_ndsp] STALL try=%u fc=%u->%u play=%d st=%u pos=%u w=%u\n",
                     (unsigned)g_wd_rearm_tries, (unsigned)g_wd_last_fc, (unsigned)cur_fc,
                     (int)chn_playing, (unsigned)g_loop_wb.status,
                     (unsigned)play_pos, (unsigned)g_write_pos);
            if (g_wd_rearm_tries == 0u && fc_alive) {
                g_wd_rearm_tries = 1u;
                configure_ndsp_channel_locked();
                discard_queued_audio_locked(sys);
                if (sys) {
                    sys->stats.audio_rearms++;
                }
                return;
            } else if (g_wd_rearm_tries < 2u && (fc_alive || cancel_seen)) {
                g_wd_rearm_tries = 2u;
                (void)reinit_ndsp_locked();
                discard_queued_audio_locked(sys);
                if (sys) {
                    sys->stats.audio_rearms++;
                }
                return;
            } else {
                g_wd_last_us = now_us;
                g_wd_stall_polls = 0u;
            }
        }
    }

    u32 raw_ahead = (g_write_pos - play_pos) & CTR_NDSP_DMA_MASK;

    if (raw_ahead == 0u || raw_ahead > (CTR_NDSP_DMA_FRAMES / 2u)) {
        if (!g_underrun_latched) {
            g_underrun_latched = true;
            g_need_fade_in = true;
            g_und_log_count++;
            if (g_und_log_count <= 15u || (g_und_log_count % 25u) == 0u) {
                plat_log("[audio_ndsp] UND #%u play_pos=%u write=%u raw=%u q=%u out=%u cmd=%u "
                         "rate=%.0f play=%d st=%u\n",
                         (unsigned)g_und_log_count, (unsigned)play_pos, (unsigned)g_write_pos,
                         (unsigned)raw_ahead, (unsigned)queued_frames_for(sys),
                         (unsigned)spu_out_queued(sys), (unsigned)(sys ? spu_cmd_backlog(sys) : 0u),
                         (double)g_applied_rate, (int)ndspChnIsPlaying(CTR_NDSP_CH),
                         (unsigned)g_loop_wb.status);
            }
            if (sys) {
                __atomic_fetch_add(&sys->stats.spu_underruns, 1u, __ATOMIC_RELAXED);
            }
        }
        if (queued_frames_for(sys) < (CTR_NDSP_BUF_FRAMES * 2u)) {
            g_wb_active = 0u;
            return;
        }
        play_pos = ndspChnGetSamplePos(CTR_NDSP_CH) & CTR_NDSP_DMA_MASK;
        g_write_pos = (play_pos + CTR_NDSP_RECOVER_LEAD) & CTR_NDSP_DMA_MASK;
        zero_dma_range((play_pos + CTR_NDSP_DSP_SAFE_MARGIN) & CTR_NDSP_DMA_MASK,
                       (CTR_NDSP_RECOVER_LEAD - CTR_NDSP_DSP_SAFE_MARGIN) + CTR_NDSP_GUARD_FRAMES);
        raw_ahead = CTR_NDSP_RECOVER_LEAD;
    }

    u32 avail = queued_frames_for(sys);
    u32 room = (raw_ahead < CTR_NDSP_MAX_LEAD) ? (CTR_NDSP_MAX_LEAD - raw_ahead) : 0u;
    u32 to_write = (avail < room) ? avail : room;

    if (to_write > 0u) {
        u32 old_w = g_write_pos;
        u32 got = pop_samples_into_dma(sys, old_w, to_write);
        if (got > 0u) {
            g_wb_submitted++;
            update_pcm_stats_and_fade_in(sys, old_w, got, g_need_fade_in);
            g_need_fade_in = false;
            g_underrun_latched = false;

            u32 new_w = (old_w + got) & CTR_NDSP_DMA_MASK;
            write_fade_tail(new_w);
            flush_dma_range(old_w, got + CTR_NDSP_FADE_FRAMES);

            /* Advance zero guard cleanly without touching newly written PCM or fade tail */
            u32 guard_start_off = ((got + CTR_NDSP_FADE_FRAMES) > CTR_NDSP_GUARD_FRAMES)
                                      ? (got + CTR_NDSP_FADE_FRAMES)
                                      : CTR_NDSP_GUARD_FRAMES;
            u32 guard_end_off = got + CTR_NDSP_GUARD_FRAMES;
            zero_dma_range((old_w + guard_start_off) & CTR_NDSP_DMA_MASK,
                           guard_end_off - guard_start_off);

            g_write_pos = new_w;
            raw_ahead += got;
        }
    }

    if (raw_ahead >= CTR_NDSP_MAX_LEAD && spu_out_queued(sys) > 4096u) {
        trim_out_ring_to(sys, 2048u);
    }

    u32 total_q = raw_ahead + queued_frames_for(sys);
    update_ndsp_rate_drc(sys, raw_ahead, total_q, now_us);
    g_wb_active = raw_ahead / CTR_NDSP_BUF_FRAMES;
}

/*
 * Core 0 NDSP pump (historical name kept for all callers): main loop after psx_run_frame,
 * every <= 4 ms slice of pacer_wait, and the autorun loop.
 */
void ctr_audio_step_core1(PsxSystem *sys) {
    if (!g_ndsp_ready) {
        return;
    }
    if (__atomic_load_n(&g_apt_suspended, __ATOMIC_ACQUIRE) != 0u) {
        return;
    }
    if (__atomic_load_n(&g_dsp_sleeping, __ATOMIC_ACQUIRE) != 0u) {
        if (__atomic_load_n(&g_dsp_wake_seen, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&g_dsp_cancel_seen, __ATOMIC_ACQUIRE) != 0u) {
            u32 now_ms = (u32)(plat_time_us() / 1000ULL);
            u32 wake_ms = __atomic_load_n(&g_dsp_wake_ms, __ATOMIC_ACQUIRE);
            if ((u32)(now_ms - wake_ms) < 50u) {
                return;
            }
            __atomic_store_n(&g_dsp_sleeping, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&g_dsp_wake_seen, 0u, __ATOMIC_RELEASE);
        } else {
            return;
        }
    }
    if (__atomic_exchange_n(&g_pump_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        return;
    }
    if (!sys) {
        sys = __atomic_load_n(&g_bound_sys, __ATOMIC_ACQUIRE);
    }
    u64 t0 = sys ? plat_time_us() : 0ULL;
    audio_pump_locked(sys);
    if (sys) {
        sys->stats.us_audio_pump += (u32)(plat_time_us() - t0);
    }
    __atomic_store_n(&g_pump_lock, 0u, __ATOMIC_RELEASE);
}

void ctr_audio_get_telemetry(const PsxSystem *sys, CtrAudioTelemetry *out) {
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    u32 lead = dma_lead_frames();
    bool sleeping = (__atomic_load_n(&g_apt_suspended, __ATOMIC_ACQUIRE) != 0u) ||
                    (__atomic_load_n(&g_dsp_sleeping, __ATOMIC_ACQUIRE) != 0u);
    if (g_ndsp_ready && !sleeping) {
        out->playing = ndspChnIsPlaying(CTR_NDSP_CH);
    }
    out->wb_active = lead / CTR_NDSP_BUF_FRAMES;
    out->total_queued = lead + queued_frames_for(sys);
    out->out_queued = spu_out_queued(sys);
    out->cmd_backlog = sys ? spu_cmd_backlog(sys) : 0u;
    if (sys) {
        u32 xw = __atomic_load_n(&sys->spu.xa_w, __ATOMIC_ACQUIRE);
        u32 xr = __atomic_load_n(&sys->spu.xa_r, __ATOMIC_ACQUIRE);
        out->xa_queued = xw - xr;
    }
    out->ndsp_rate_hz = (u32)(g_applied_rate + 0.5f);
    out->rate_mode = g_rate_mode;
    out->worker_render_us = __atomic_exchange_n(&g_worker_render_us, 0u, __ATOMIC_RELAXED);
    out->worker_chunks = __atomic_exchange_n(&g_worker_chunks, 0u, __ATOMIC_RELAXED);
}

void ctr_audio_pump_core0(PsxSystem *sys) {
    ctr_audio_step_core1(sys);
}

void plat_audio_push(const s16 *stereo, u32 frames) {
    if (!g_ndsp_ready || !stereo || frames == 0u) {
        return;
    }
    u32 w = g_push_w;
    u32 r = __atomic_load_n(&g_push_r, __ATOMIC_ACQUIRE);
    u32 free_frames = CTR_NDSP_RING_FRAMES - (w - r);
    if (frames > free_frames) {
        frames = free_frames;
    }
    for (u32 i = 0u; i < frames; i++) {
        u32 idx = (w + i) & CTR_NDSP_RING_MASK;
        g_push_ring[idx * 2u + 0u] = stereo[i * 2u + 0u];
        g_push_ring[idx * 2u + 1u] = stereo[i * 2u + 1u];
    }
    __atomic_store_n(&g_push_w, w + frames, __ATOMIC_RELEASE);
}

void ctr_audio_shutdown(void) {
    __atomic_store_n(&g_bound_sys, NULL, __ATOMIC_RELEASE);
    g_stream_active = false;
    g_write_pos = 0u;
    if (g_audio_apt_hooked) {
        aptUnhook(&g_audio_apt_cookie);
        g_audio_apt_hooked = false;
    }
    if (g_audio_dsp_hooked) {
        dspUnhook(&g_audio_dsp_cookie);
        g_audio_dsp_hooked = false;
    }
    if (g_ndsp_ready) {
        ndspChnWaveBufClear(CTR_NDSP_CH);
        ndspChnReset(CTR_NDSP_CH);
        ndspExit();
        g_ndsp_ready = false;
    }
    if (g_linear_pcm) {
        linearFree(g_linear_pcm);
        g_linear_pcm = NULL;
    }
}
