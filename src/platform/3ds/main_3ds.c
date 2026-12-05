#include <3ds.h>
#include <citro3d.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "plat_3ds_internal.h"
#include "psx3ds/ctr_heap.h"
#include "psx3ds/gpu_hw.h"

/* Override libctru's weak 32 KiB default main-thread stack size with 256 KiB */
PSX_USED u32 __stacksize__ = 256u * 1024u;

/*
 * Startup heap split (v0.2.1): override libctru's weak `__system_allocateHeaps`.
 *
 * v0.2.0 set `__ctru_linear_heap_size = 20 MiB` with `__ctru_heap_size = 0`, which made
 * libctru compute an *uncapped* normal heap of 102.58 MiB (0x06694000) on New 3DS
 * (124 MiB RESLIMIT_COMMIT). That overflows the Kernel11 heap VA window
 * [0x08000000, 0x0E000000) (96 MiB), svcControlMemory fails, and libctru calls
 * svcBreak(USERBREAK_PANIC) before main() (Luma3DS "prefetch abort / debug event").
 *
 * We now size both heaps ourselves via psx_ctr_compute_heap_split() (unit-tested in
 * tests/unit/test_ctr_heap.c): normal heap = min(remaining - 20 MiB, 80 MiB), linear heap
 * gets the rest. Old 3DS keeps ~42.5 MiB normal + 20 MiB linear; New 3DS gets 80 MiB
 * normal + ~42.5 MiB linear. If the kernel still rejects a size, we shrink and retry
 * instead of panicking. Runs before newlib/malloc init: no libc calls allowed here.
 */
extern u32   __ctru_heap;
extern u32   __ctru_linear_heap;
extern u32   __ctru_heap_size;
extern u32   __ctru_linear_heap_size;
extern char *fake_heap_start;
extern char *fake_heap_end;

#define CTR_HEAP_RETRY_STEP  PSX_CTR_MIB(8)
#define CTR_HEAP_RETRY_FLOOR PSX_CTR_MIB(8)

PSX_USED void __system_allocateHeaps(void) {
    s64 commit_limit = 0;
    s64 commit_current = 0;
    Handle reslimit = 0;
    ResourceLimitType res_type = RESLIMIT_COMMIT;

    if (svcGetResourceLimit(&reslimit, CUR_PROCESS_HANDLE) < 0) {
        svcBreak(USERBREAK_PANIC);
    }
    (void)svcGetResourceLimitLimitValues(&commit_limit, reslimit, &res_type, 1);
    (void)svcGetResourceLimitCurrentValues(&commit_current, reslimit, &res_type, 1);
    svcCloseHandle(reslimit);

    PsxCtrHeapSplit split;
    if (!psx_ctr_compute_heap_split(commit_limit, commit_current, &split)) {
        svcBreak(USERBREAK_PANIC);
    }

    /* Normal heap at OS_HEAP_AREA_BEGIN; never larger than the 96 MiB VA window. */
    u32 heap_size = split.heap_size;
    if (!psx_ctr_heap_fits_va(heap_size)) {
        heap_size = PSX_CTR_HEAP_MAX_BYTES;
    }
    u32 heap_addr = 0u;
    for (;;) {
        Result rc = svcControlMemory(&heap_addr, PSX_CTR_HEAP_AREA_BEGIN, 0x0u, heap_size,
                                     MEMOP_ALLOC, MEMPERM_READ | MEMPERM_WRITE);
        if (rc >= 0) {
            break;
        }
        if (heap_size <= CTR_HEAP_RETRY_FLOOR) {
            svcBreak(USERBREAK_PANIC);
        }
        heap_size = (heap_size > CTR_HEAP_RETRY_STEP + CTR_HEAP_RETRY_FLOOR)
                        ? (heap_size - CTR_HEAP_RETRY_STEP)
                        : CTR_HEAP_RETRY_FLOOR;
    }

    /* Linear heap: everything the normal heap did not take (capped to its VA window). */
    u32 linear_size = split.remaining - heap_size;
    if (linear_size > PSX_CTR_LINEAR_AREA_BYTES) {
        linear_size = PSX_CTR_LINEAR_AREA_BYTES;
    }
    u32 linear_addr = 0u;
    for (;;) {
        Result rc = svcControlMemory(&linear_addr, 0x0u, 0x0u, linear_size, MEMOP_ALLOC_LINEAR,
                                     MEMPERM_READ | MEMPERM_WRITE);
        if (rc >= 0) {
            break;
        }
        if (linear_size <= CTR_HEAP_RETRY_FLOOR) {
            svcBreak(USERBREAK_PANIC);
        }
        linear_size = (linear_size > CTR_HEAP_RETRY_STEP + CTR_HEAP_RETRY_FLOOR)
                          ? (linear_size - CTR_HEAP_RETRY_STEP)
                          : CTR_HEAP_RETRY_FLOOR;
    }

    __ctru_heap = heap_addr;
    __ctru_heap_size = heap_size;
    __ctru_linear_heap = linear_addr;
    __ctru_linear_heap_size = linear_size;

    /* Mappable VA allocator window (svcMapMemoryBlock / svcControlProcessMemory users). */
    mappableInit(OS_MAP_AREA_BEGIN, OS_MAP_AREA_END);

    /* newlib sbrk() window */
    fake_heap_start = (char *)(uintptr_t)__ctru_heap;
    fake_heap_end = (char *)(uintptr_t)(__ctru_heap + __ctru_heap_size);
}

#define AUTORUN_CFG_PATH "sdmc:/psx3ds_autorun.cfg"

typedef struct CtrAutorunCfg {
    bool present;
    char bios[256];
    bool hle;
    char exe[256];
    char cd[256];
    char gpu[16];
    char cpu[16];
    u32  frames;
    char stop_tty[64];
    char ppm[256];
    char bottom_ppm[256]; /* optional 320x240 bottom-screen (UI) capture */
    bool fast_boot;       /* cfg.cd_fast_boot: sideload disc EXE instead of native BIOS CD boot */
    u32  ui_tab;          /* 1..3 = bottom tab shown during autorun (default 2:HUD) */
    char json[256];
    char tty[256];
    char done[256];
    char state[256];      /* optional savestate loaded after the disc/exe is mounted */
    int  scale;           /* -1 = default, else PsxVideoScale (0 = 1:1, 1 = stretch, 2 = 4:3) */
    int  small_mem; /* -1 = auto (O3DS), 0 = force off, 1 = force Old-3DS memory profile */
} CtrAutorunCfg;

static char *trim_ws(char *s) {
    while (*s && isspace((unsigned char)*s)) {
        s++;
    }
    size_t n = strlen(s);
    while (n > 0u && isspace((unsigned char)s[n - 1u])) {
        s[--n] = '\0';
    }
    return s;
}

static bool parse_autorun_cfg(CtrAutorunCfg *ar) {
    memset(ar, 0, sizeof(*ar));
    ar->frames = 120u;
    ar->small_mem = -1;
    ar->scale = -1;

    FILE *fp = fopen(AUTORUN_CFG_PATH, "r");
    if (!fp) {
        return false;
    }
    ar->present = true;

    char line[512];
    while (fgets(line, sizeof(line), fp) != NULL) {
        char *p = trim_ws(line);
        if (*p == '\0' || *p == '#') {
            continue;
        }
        char *eq = strchr(p, '=');
        if (!eq) {
            continue;
        }
        *eq = '\0';
        char *key = trim_ws(p);
        char *val = trim_ws(eq + 1);

        if (strcmp(key, "bios") == 0) {
            if (strcmp(val, "hle") == 0) {
                ar->hle = true;
            } else {
                snprintf(ar->bios, sizeof(ar->bios), "%s", val);
            }
        } else if (strcmp(key, "hle") == 0) {
            ar->hle = (strcmp(val, "1") == 0 || strcmp(val, "true") == 0);
        } else if (strcmp(key, "exe") == 0) {
            snprintf(ar->exe, sizeof(ar->exe), "%s", val);
        } else if (strcmp(key, "cd") == 0) {
            snprintf(ar->cd, sizeof(ar->cd), "%s", val);
        } else if (strcmp(key, "gpu") == 0) {
            snprintf(ar->gpu, sizeof(ar->gpu), "%s", val);
        } else if (strcmp(key, "cpu") == 0) {
            snprintf(ar->cpu, sizeof(ar->cpu), "%s", val);
        } else if (strcmp(key, "frames") == 0) {
            ar->frames = (u32)strtoul(val, NULL, 0);
        } else if (strcmp(key, "stop_on_tty") == 0 || strcmp(key, "until_printf") == 0) {
            snprintf(ar->stop_tty, sizeof(ar->stop_tty), "%s", val);
        } else if (strcmp(key, "ppm") == 0) {
            snprintf(ar->ppm, sizeof(ar->ppm), "%s", val);
        } else if (strcmp(key, "fast_boot") == 0) {
            ar->fast_boot = (strcmp(val, "1") == 0 || strcmp(val, "true") == 0);
        } else if (strcmp(key, "bottom_ppm") == 0) {
            snprintf(ar->bottom_ppm, sizeof(ar->bottom_ppm), "%s", val);
        } else if (strcmp(key, "ui_tab") == 0) {
            ar->ui_tab = (u32)strtoul(val, NULL, 0);
        } else if (strcmp(key, "json") == 0) {
            snprintf(ar->json, sizeof(ar->json), "%s", val);
        } else if (strcmp(key, "tty") == 0) {
            snprintf(ar->tty, sizeof(ar->tty), "%s", val);
        } else if (strcmp(key, "done") == 0) {
            snprintf(ar->done, sizeof(ar->done), "%s", val);
        } else if (strcmp(key, "savestate") == 0 || strcmp(key, "state") == 0) {
            snprintf(ar->state, sizeof(ar->state), "%s", val);
        } else if (strcmp(key, "scale") == 0) {
            if (strcmp(val, "1x1") == 0) {
                ar->scale = (int)PSX_SCALE_1X1;
            } else if (strcmp(val, "stretch") == 0) {
                ar->scale = (int)PSX_SCALE_STRETCH;
            } else if (strcmp(val, "fit") == 0 || strcmp(val, "4:3") == 0) {
                ar->scale = (int)PSX_SCALE_FIT_4_3;
            } else {
                ar->scale = (int)strtol(val, NULL, 0);
            }
        } else if (strcmp(key, "small_mem") == 0) {
            ar->small_mem = (strcmp(val, "1") == 0 || strcmp(val, "true") == 0) ? 1 : 0;
        }
    }
    fclose(fp);
    return true;
}

static bool has_exe_ext(const char *path) {
    const char *dot = strrchr(path, '.');
    if (!dot) {
        return false;
    }
    return (strcasecmp(dot, ".exe") == 0) || (strcasecmp(dot, ".psx") == 0);
}

static void format_savestate_path(char *out, size_t cap, const char *boot_path, u8 slot) {
    const char *base = "bios";
    if (boot_path && boot_path[0] != '\0') {
        const char *slash = strrchr(boot_path, '/');
        base = slash ? (slash + 1) : boot_path;
    }
    char stem[64];
    size_t i = 0u;
    for (; base[i] != '\0' && base[i] != '.' && i + 1u < sizeof(stem); i++) {
        stem[i] = base[i];
    }
    stem[i] = '\0';
    snprintf(out, cap, "sdmc:/psx3ds/saves/%s_slot%u.st", stem, (unsigned)slot);
}

/* Guest TTY (BIOS putchar / printf) -> sdmc:/psx3ds/psx3ds.log / debug out */
static void tty_to_ctr_log(const char *data, u32 len, void *user) {
    (void)user;
    for (u32 i = 0u; i < len; i++) {
        ctr_log_tty_putc(data[i]);
    }
}

static const char *cfg_bios_label(const PsxConfig *cfg) {
    if (cfg->hle_bios) {
        return "hle";
    }
    return cfg->bios_path[0] != '\0' ? cfg->bios_path : PSX_BIOS_BUILTIN_NAME;
}

static int run_autorun_mode(const CtrAutorunCfg *ar, CtrHwInfo *hw) {
    ctr_log_set_file_enabled(true);
    plat_log("[main_3ds] autorun config detected: exe='%s' cd='%s' gpu='%s' cpu='%s' frames=%u\n",
             ar->exe, ar->cd, ar->gpu, ar->cpu, (unsigned)ar->frames);

    /* Single-buffer top & bottom screens in autorun mode for exact frame readback */
    gfxSetDoubleBuffering(GFX_TOP, false);
    gfxSetDoubleBuffering(GFX_BOTTOM, false);

    PsxConfig cfg;
    psx_config_defaults(&cfg, hw->is_n3ds);
    if (strcmp(ar->gpu, "soft") == 0) {
        cfg.gpu_backend = GPU_BACKEND_SOFT;
    } else if (strcmp(ar->gpu, "hw") == 0) {
        cfg.gpu_backend = GPU_BACKEND_HW;
    }
    if (ar->small_mem >= 0) {
        /* Mirror psx_config_defaults() O3DS/N3DS budgets for an explicit override */
        cfg.small_mem      = (ar->small_mem != 0);
        cfg.jit_code_bytes = cfg.small_mem ? 6u * 1024u * 1024u : 16u * 1024u * 1024u;
        cfg.jit_max_blocks = cfg.small_mem ? 32768u : 65536u;
    }
    if (ar->scale >= (int)PSX_SCALE_1X1 && ar->scale <= (int)PSX_SCALE_FIT_4_3) {
        cfg.scale = (u8)ar->scale;
    }
    if (strcmp(ar->cpu, "interp") == 0) {
        cfg.cpu_engine = CPU_INTERP;
    } else if (strcmp(ar->cpu, "cached") == 0) {
        cfg.cpu_engine = CPU_CACHED;
    } else if (strcmp(ar->cpu, "jit") == 0) {
        cfg.cpu_engine = CPU_JIT;
    }

    CtrUiState *ui = (CtrUiState *)calloc(1u, sizeof(*ui));
    if (ui) {
        ctr_ui_init(ui);
        ui->active_tab = (ar->ui_tab >= 1u && ar->ui_tab <= CTR_UI_TAB_COUNT)
                             ? (u8)(ar->ui_tab - 1u)
                             : (u8)CTR_UI_TAB_HUD;
        ui->game_loaded = true;
    }

    if (ar->hle) {
        cfg.hle_bios = true;
    } else if (ar->bios[0] != '\0') {
        snprintf(cfg.bios_path, sizeof(cfg.bios_path), "%s", ar->bios);
    } else if (ui && ui->bios_path[0] != '\0') {
        /* External SD BIOS if detected, else "builtin" OpenBIOS */
        snprintf(cfg.bios_path, sizeof(cfg.bios_path), "%s", ui->bios_path);
    } else {
        snprintf(cfg.bios_path, sizeof(cfg.bios_path), "%s", PSX_BIOS_BUILTIN_NAME);
    }


    PsxSystem *sys = (PsxSystem *)calloc(1u, sizeof(*sys));
    if (!sys) {
        free(ui);
        return 1;
    }

    cfg.cd_fast_boot = ar->fast_boot;
    if (ui) {
        ui->cd_fast_boot = ar->fast_boot;
    }
    char bios_req[256];
    snprintf(bios_req, sizeof(bios_req), "%s", cfg_bios_label(&cfg));
    PsxResult init_rc = psx_system_init(sys, &cfg);
    plat_log("[boot] autorun bios=%s -> %s cd_boot=%s rc=%d\n", bios_req,
             cfg_bios_label(&sys->cfg), cfg.cd_fast_boot ? "fast" : "native", (int)init_rc);
    if (init_rc != PSX_OK) {
        plat_log("[main_3ds] autorun psx_system_init failed: %d\n", (int)init_rc);
        free(sys);
        free(ui);
        return 1;
    }

    bios_set_tty_callback(sys, tty_to_ctr_log, NULL);
    if (ar->stop_tty[0] != '\0') {
        bios_set_stop_pattern(sys, ar->stop_tty);
    }
    if (ar->cd[0] != '\0') {
        PsxResult crc = psx_load_cd(sys, ar->cd);
        plat_log("[boot] autorun cd=%s rc=%d\n", ar->cd, (int)crc);
    }
    if (ar->exe[0] != '\0') {
        PsxResult erc = psx_load_exe(sys, ar->exe);
        plat_log("[boot] autorun exe=%s rc=%d\n", ar->exe, (int)erc);
    }
    if (ar->state[0] != '\0') {
        PsxResult src = psx_state_load_file(sys, ar->state);
        plat_log("[autorun] loaded savestate %s (rc=%d)\n", ar->state, (int)src);
    }

    ctr_input_set_scale_mode((PsxVideoScale)sys->cfg.scale);
    ctr_audio_bind_system(sys);
    ctr_threads_start_workers(sys, hw);

    PsxStats accum;
    psx_stats_reset(&accum);
    u32 frames_ran = 0u;
    u64 t0 = plat_time_us();

    while (frames_ran < ar->frames && aptMainLoop() && !sys->quit && !sys->bios.until_matched) {
        hidScanInput();
        PsxHostKeys hkeys;
        plat_input_poll(sys->pads, &hkeys);

        psx_run_frame(sys);
        ctr_audio_step_core1(sys); /* Core 0 owns NDSP wavebuf submission (v0.2.7) */
        psx_stats_accumulate(&accum, &sys->stats);
        frames_ran++;
        if (ui) {
            ctr_ui_record_frame_time(ui, sys->stats.us_frame, sys->stats.us_cpu,
                                     sys->stats.us_gpu);
        }

        if (ui && ((frames_ran & 3u) == 1u || frames_ran == ar->frames)) {
            ctr_ui_render(ui, sys, hw);
        }
    }

    u64 wall_us = plat_time_us() - t0;

    /*
     * 1. Capture un-rotated 400x240 top screen PPM, and the bottom screen, BEFORE the
     * workers stop: ctr_threads_stop_workers() clears hw->spu_core1_active and
     * hw->cd_worker_core, which the HUD would otherwise show as "SYNC" / "Core -1".
     */
    if (ar->ppm[0] != '\0') {
        PsxResult prc = ctr_capture_top_screen_ppm(ar->ppm);
        plat_log("[main_3ds] autorun ppm '%s' rc=%d\n", ar->ppm, (int)prc);
    }
    if (ar->bottom_ppm[0] != '\0') {
        if (ui) {
            ctr_ui_render(ui, sys, hw); /* fresh frame incl. the lines logged above */
        }
        PsxResult brc = ctr_capture_bottom_screen_ppm(ar->bottom_ppm);
        plat_log("[main_3ds] autorun bottom_ppm '%s' rc=%d\n", ar->bottom_ppm, (int)brc);
    }
    ctr_threads_stop_workers(sys, hw);

    /* 2. Write TTY stdout capture */
    if (ar->tty[0] != '\0') {
        FILE *tfp = fopen(ar->tty, "wb");
        if (tfp) {
            if (sys->bios.tty_buf && sys->bios.tty_buf_len > 0u) {
                (void)fwrite(sys->bios.tty_buf, 1u, sys->bios.tty_buf_len, tfp);
            }
            fclose(tfp);
        }
    }

    /* 3. Write structured telemetry JSON */
    if (ar->json[0] != '\0') {
        char jbuf[4096];
        const char *label = ar->exe[0] ? ar->exe : (ar->cd[0] ? ar->cd : "autorun");
        u32 jlen = psx_stats_format_json(sys, &accum, label, wall_us, frames_ran,
                                         jbuf, sizeof(jbuf));
        FILE *jfp = fopen(ar->json, "wb");
        if (jfp) {
            (void)fwrite(jbuf, 1u, jlen, jfp);
            fclose(jfp);
        }
    }

    plat_log("[main_3ds] autorun completed cleanly (%u frames, jit_mem=%u, cpu=%u)\n",
             (unsigned)frames_ran, (unsigned)sys->jit.mem.mode, (unsigned)sys->cpu_mode);
    /* Allow HLE debug logger thread to drain OutputDebugString before done sentinel triggers exit */
    plat_sleep_us(50000u);

    /* 4. Write completion sentinel LAST so azahar-headless sees flushed artifacts */
    if (ar->done[0] != '\0') {
        FILE *dfp = fopen(ar->done, "wb");
        if (dfp) {
            fprintf(dfp, "OK frames=%u jit_mem_mode=%u cpu_mode=%u\n",
                    (unsigned)frames_ran,
                    (unsigned)sys->jit.mem.mode,
                    (unsigned)sys->cpu_mode);
            fclose(dfp);
        }
    }

    psx_system_shutdown(sys);
    free(sys);
    free(ui);
    return 0;
}

/*
 * v0.2.6 drift-free wall-clock frame pacer: 60.00 Hz NTSC (50,000 us per 3 frames =
 * 16667 + 16667 + 16666 us) / 50.00 Hz PAL (20,000 us). A frame that overruns its slot may
 * be caught up by up to 2 frames (33,334 us), so a 30 Hz VSync(2) game whose heavy even
 * frame takes ~22 ms and empty odd frame ~6 ms still completes each pair in exactly
 * 33.33 ms; beyond that (CD seek, HOME Menu, long stall) the deadline is re-based instead
 * of fast-forwarding.
 */
typedef struct CtrFramePacer {
    u64 deadline_us;  /* 0 = re-arm on the next frame */
    u64 last_end_us;
    u32 step;
} CtrFramePacer;

#define CTR_PACE_CATCHUP_US 16667ULL

static void pacer_reset(CtrFramePacer *p) {
    p->deadline_us = 0ULL;
    p->last_end_us = 0ULL;
    p->step = 0u;
}

/* Longest single sleep inside pacer_wait: NDSP is pumped between slices (v0.2.7) */
#define CTR_PACE_AUDIO_SLICE_US 4000ULL

/*
 * Sleeps until this frame's deadline, in <= 4 ms slices with a Core 0 NDSP pump between
 * them, so the 133.3 ms wavebuf ring (v0.2.8) is topped up during a 16.67 ms frame sleep.
 * Returns the paced wall time of the frame (us).
 */
static u32 pacer_wait(CtrFramePacer *p, PsxSystem *sys, bool pal) {
    u64 step_us;
    if (pal) {
        step_us = 20000ULL;
    } else {
        step_us = (p->step % 3u == 2u) ? 16666ULL : 16667ULL;
    }
    p->step++;
    u64 now_us = plat_time_us();
    if (p->deadline_us == 0ULL) {
        p->deadline_us = now_us;
        p->last_end_us = now_us - step_us;
    }
    p->deadline_us += step_us;
    if (now_us < p->deadline_us) {
        u64 sleep_us = p->deadline_us - now_us;
        if (sleep_us > CTR_PACE_CATCHUP_US) {
            sleep_us = CTR_PACE_CATCHUP_US; /* clock anomaly guard */
        }
        u64 wake_us = now_us + sleep_us;
        while (now_us < wake_us) {
            u64 slice = wake_us - now_us;
            if (slice > CTR_PACE_AUDIO_SLICE_US) {
                slice = CTR_PACE_AUDIO_SLICE_US;
            }
            u64 ts0 = plat_time_us();
            plat_sleep_us((u32)slice);
            now_us = plat_time_us();
            if (sys) {
                sys->stats.us_sleep += (u32)(now_us - ts0);
            }
            if (now_us < wake_us) {
                ctr_audio_step_core1(sys);
                now_us = plat_time_us();
            }
        }
    } else if (now_us > p->deadline_us + CTR_PACE_CATCHUP_US) {
        p->deadline_us = now_us;
    }
    u64 paced = now_us - p->last_end_us;
    p->last_end_us = now_us;
    return (paced > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (u32)paced;
}

/* Save/load with Core 1 (SPU) and Core 2 (CD readahead) workers quiesced */
static PsxResult state_io_quiesced(PsxSystem *sys, CtrHwInfo *hw, const char *path, bool save) {
    ctr_threads_stop_workers(sys, hw);
    PsxResult rc = save ? psx_state_save_file(sys, path) : psx_state_load_file(sys, path);
    ctr_threads_start_workers(sys, hw);
    return rc;
}

static PsxResult boot_game_into_system(PsxSystem *sys, CtrUiState *ui, CtrHwInfo *hw,
                                       const char *boot_path) {
    ctr_threads_stop_workers(sys, hw);
    /*
     * Mark the system unloaded BEFORE tearing it down: if init/load below fails, the main
     * loop must not keep calling psx_run_frame() on the destroyed arena.
     */
    ui->game_loaded = false;
    psx_system_shutdown(sys);

    PsxConfig cfg;
    psx_config_defaults(&cfg, hw->is_n3ds);
    if (ui->bios_mode == CTR_BIOS_MODE_HLE) {
        cfg.hle_bios = true;
        cfg.bios_path[0] = '\0';
    } else {
        /* Auto: external SD BIOS found at scan time, else the embedded OpenBIOS */
        cfg.hle_bios = false;
        snprintf(cfg.bios_path, sizeof(cfg.bios_path), "%s",
                 ui->bios_path[0] != '\0' ? ui->bios_path : PSX_BIOS_BUILTIN_NAME);
    }
    cfg.cd_fast_boot = ui->cd_fast_boot;
    const char *path_lbl = (boot_path && boot_path[0] != '\0') ? boot_path : "(bios shell)";
    char bios_req[256];
    snprintf(bios_req, sizeof(bios_req), "%s", cfg_bios_label(&cfg));

    PsxResult rc = psx_system_init(sys, &cfg);
    if (rc != PSX_OK) {
        plat_log("[boot] path=%s bios=%s rc=%d (system init failed)\n", path_lbl, bios_req,
                 (int)rc);
        return rc;
    }
    bios_set_tty_callback(sys, tty_to_ctr_log, NULL);

    if (boot_path && boot_path[0] != '\0') {
        if (has_exe_ext(boot_path)) {
            rc = psx_load_exe(sys, boot_path);
        } else {
            rc = psx_load_cd(sys, boot_path);
        }
        if (rc != PSX_OK) {
            plat_log("[boot] path=%s bios=%s rc=%d (load failed)\n", path_lbl,
                     cfg_bios_label(&sys->cfg), (int)rc);
            return rc;
        }
    }
    plat_log("[boot] path=%s bios=%s cd_boot=%s rc=%d\n", path_lbl, cfg_bios_label(&sys->cfg),
             sys->cfg.cd_fast_boot ? "fast" : "native", (int)rc);

    ctr_input_set_scale_mode((PsxVideoScale)sys->cfg.scale);
    ctr_audio_bind_system(sys);
    ctr_threads_start_workers(sys, hw);
    ui->game_loaded = true;
    ui->active_tab = 1u;
    ctr_ui_reset_frame_stats(ui);
    ctr_telemetry_on_boot(sys, hw, boot_path);
    return PSX_OK;
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    CtrHwInfo hw;
    ctr_threads_init_hardware(&hw);
    plat_log("[main_3ds] psx3ds v%s starting (n3ds=%d, cpu=%u MHz)\n",
             PSX3DS_VERSION_STR, (int)hw.is_n3ds, (unsigned)hw.cpu_mhz);
    plat_log("[main_3ds] heap=0x%08lX (%lu KiB) @0x%08lX linear=0x%08lX (%lu KiB) @0x%08lX\n",
             (unsigned long)__ctru_heap_size, (unsigned long)(__ctru_heap_size >> 10),
             (unsigned long)__ctru_heap, (unsigned long)__ctru_linear_heap_size,
             (unsigned long)(__ctru_linear_heap_size >> 10), (unsigned long)__ctru_linear_heap);

    gfxInitDefault();
    C3D_Init(0x40000u);
    (void)romfsInit();

    (void)plat_mkdir_p("sdmc:/psx3ds/bios");
    (void)plat_mkdir_p("sdmc:/psx3ds/roms");
    (void)plat_mkdir_p("sdmc:/psx3ds/saves");
    (void)plat_mkdir_p("sdmc:/psx3ds/memcards");

    hw.ndsp_ok = ctr_audio_init(NULL);

    CtrAutorunCfg autorun;
    if (parse_autorun_cfg(&autorun)) {
        int rc = run_autorun_mode(&autorun, &hw);
        ctr_audio_shutdown();
        romfsExit();
        C3D_Fini();
        gfxExit();
        return rc;
    }

    /* Interactive 3DS Frontend */
    gpu_hw_set_vblank_swap_guard(true);
    CtrUiState *ui = (CtrUiState *)calloc(1u, sizeof(*ui));
    PsxSystem  *sys = (PsxSystem *)calloc(1u, sizeof(*sys));
    if (!ui || !sys) {
        free(ui);
        free(sys);
        ctr_audio_shutdown();
        romfsExit();
        C3D_Fini();
        gfxExit();
        return 1;
    }

    ctr_telemetry_init(&hw);
    ctr_ui_init(ui);
    plat_log("[main_3ds] v%s BIOS: %s (%s), %u ROM(s) found; log_file=%d\n",
             PSX3DS_VERSION_STR, ui->bios_badge, ui->bios_path, (unsigned)ui->rom_count,
             (int)ctr_log_file_enabled());
    char current_game[256] = { 0 };
    u32 ui_frame_div = 0u;
    CtrFramePacer pacer;
    pacer_reset(&pacer);

    while (aptMainLoop()) {
        hidScanInput();
        u32 kdown = hidKeysDown();
        u32 kheld = hidKeysHeld();
        touchPosition touch = { 0, 0 };
        if (kheld & KEY_TOUCH) {
            hidTouchRead(&touch);
        }

        u8  prev_tab        = ui->active_tab;
        u16 prev_touch_pads = ui->touch_extra_buttons;
        CtrUiAction act = ctr_ui_update(ui, ui->game_loaded ? sys : NULL, &hw,
                                        kdown, kheld, (kheld & KEY_TOUCH) ? &touch : NULL);
        if (act == CTR_UI_QUIT_APP) {
            break;
        } else if (act == CTR_UI_TOGGLE_BIOS_MODE) {
            ui->bios_mode = (ui->bios_mode == CTR_BIOS_MODE_HLE) ? CTR_BIOS_MODE_AUTO
                                                                 : CTR_BIOS_MODE_HLE;
            plat_log("[ui] BIOS mode -> %s\n", ui->bios_mode == CTR_BIOS_MODE_HLE
                                                   ? "HLE Direct"
                                                   : ui->bios_path);
            ctr_ui_set_status(ui, "BIOS mode applies on next boot/reset");
        } else if (act == CTR_UI_TOGGLE_CD_BOOT) {
            ui->cd_fast_boot = !ui->cd_fast_boot;
            plat_log("[ui] CD boot -> %s\n", ui->cd_fast_boot ? "Fast (sideload EXE)"
                                                               : "Native (BIOS reads SYSTEM.CNF)");
            ctr_ui_set_status(ui, ui->bios_mode == CTR_BIOS_MODE_HLE
                                      ? "CD Boot mode only used with OpenBIOS/SD BIOS"
                                      : "CD Boot mode applies on next boot/reset");
        } else if (act == CTR_UI_TOGGLE_LOG_FILE) {
            bool next = !ctr_log_file_enabled();
            if (!next) {
                plat_log("[ui] SD log file disabled by user\n");
                ctr_log_set_file_enabled(false);
                ctr_ui_set_status(ui, "Log file saved & OFF");
            } else {
                ctr_log_set_file_enabled(true);
                plat_log("[ui] psx3ds v%s SD log file enabled\n", PSX3DS_VERSION_STR);
                ctr_ui_set_status(ui, "Log file ON -> psx3ds.log");
            }
            (void)ctr_telemetry_save_prefs(ctr_log_file_enabled(), ctr_telemetry_get_mode());
        } else if (act == CTR_UI_CYCLE_TELEMETRY) {
            pacer_reset(&pacer);
            CtrTelemMode cur = ctr_telemetry_get_mode();
            CtrTelemMode next;
            if (cur == CTR_TELEM_OFF) {
                next = CTR_TELEM_FILE;
            } else if (cur == CTR_TELEM_FILE && ctr_telemetry_has_udp_host()) {
                next = CTR_TELEM_UDP_FILE;
            } else {
                next = CTR_TELEM_OFF;
            }
            bool ok = ctr_telemetry_set_mode(next, ui->game_loaded ? sys : NULL, &hw,
                                             ui->game_loaded ? current_game : NULL);
            CtrTelemMode actual = ctr_telemetry_get_mode();
            if (!ok) {
                ctr_ui_set_status(ui, "Telemetry toggle failed");
            } else if (actual == CTR_TELEM_UDP_FILE) {
                ctr_ui_set_status(ui, "Telem ON -> UDP + telemetry.jsonl");
            } else if (actual == CTR_TELEM_FILE) {
                ctr_ui_set_status(ui, "Telem FILE -> telemetry.jsonl");
            } else {
                ctr_ui_set_status(ui, "Telemetry saved & OFF");
            }
            (void)ctr_telemetry_save_prefs(ctr_log_file_enabled(), actual);
        } else if (act == CTR_UI_OPEN_BROWSER) {
            ctr_telemetry_flush();
            ctr_log_flush();
        } else if (act == CTR_UI_BOOT_PATH) {
            pacer_reset(&pacer);
            snprintf(current_game, sizeof(current_game), "%s", ui->pending_boot_path);
            PsxResult brc = boot_game_into_system(sys, ui, &hw, current_game);
            if (brc == PSX_OK) {
                ctr_ui_set_status(ui, current_game[0] ? "Game booted" : "Booted BIOS shell");
            } else {
                char msg[64];
                snprintf(msg, sizeof(msg), "Boot failed rc=%d (see psx3ds.log)", (int)brc);
                ctr_ui_set_status(ui, msg);
            }
        } else if (ui->game_loaded) {
            char st_path[256];
            switch (act) {
                case CTR_UI_TOGGLE_GPU: {
                    PsxGpuBackendKind next_be = (sys->cfg.gpu_backend == GPU_BACKEND_HW)
                                                    ? GPU_BACKEND_SOFT
                                                    : GPU_BACKEND_HW;
                    if (psx_system_set_gpu_backend(sys, next_be) == PSX_OK) {
                        ctr_ui_set_status(ui, next_be == GPU_BACKEND_HW
                                                  ? "Switched to PICA200 HW GPU"
                                                  : "Switched to ARMv6 SW GPU");
                    } else {
                        ctr_ui_set_status(ui, "GPU backend unavailable");
                    }
                    break;
                }
                case CTR_UI_CYCLE_SCALE:
                    sys->cfg.scale = (u8)((sys->cfg.scale + 1u) % 3u);
                    ctr_input_set_scale_mode((PsxVideoScale)sys->cfg.scale);
                    ctr_ui_set_status(ui, "Updated top-screen aspect ratio");
                    break;
                case CTR_UI_CYCLE_FRAMESKIP:
                    sys->cfg.frameskip = (u8)((sys->cfg.frameskip + 1u) % 3u);
                    ctr_ui_set_status(ui, "Updated frameskip");
                    break;
                case CTR_UI_TOGGLE_REVERB:
                    sys->cfg.spu_reverb = !sys->cfg.spu_reverb;
                    ctr_ui_set_status(ui, sys->cfg.spu_reverb ? "SPU Reverb ON" : "SPU Reverb OFF");
                    break;
                case CTR_UI_SAVE_STATE:
                    pacer_reset(&pacer);
                    format_savestate_path(st_path, sizeof(st_path), current_game, ui->state_slot);
                    if (state_io_quiesced(sys, &hw, st_path, true) == PSX_OK) {
                        ctr_ui_set_status(ui, "Saved state to SD card");
                    } else {
                        ctr_ui_set_status(ui, "Save state failed");
                    }
                    break;
                case CTR_UI_LOAD_STATE:
                    pacer_reset(&pacer);
                    format_savestate_path(st_path, sizeof(st_path), current_game, ui->state_slot);
                    if (state_io_quiesced(sys, &hw, st_path, false) == PSX_OK) {
                        ctr_ui_set_status(ui, "Loaded state from SD card");
                    } else {
                        ctr_ui_set_status(ui, "State slot empty or invalid");
                    }
                    break;
                case CTR_UI_RESET_SYSTEM: {
                    pacer_reset(&pacer);
                    PsxResult rrc = boot_game_into_system(sys, ui, &hw, current_game);
                    if (rrc == PSX_OK) {
                        ctr_ui_set_status(ui, "System reset");
                    } else {
                        char msg[64];
                        snprintf(msg, sizeof(msg), "Reset failed rc=%d (see psx3ds.log)", (int)rrc);
                        ctr_ui_set_status(ui, msg);
                    }
                    break;
                }
                default:
                    break;
            }
        }

        if (ui->game_loaded && ui->active_tab != 0u) {
            PsxHostKeys hkeys;
            plat_input_poll(sys->pads, &hkeys);
            if (hkeys.save_state) {
                char st_path[256];
                format_savestate_path(st_path, sizeof(st_path), current_game, ui->state_slot);
                (void)state_io_quiesced(sys, &hw, st_path, true);
                ctr_ui_set_status(ui, "Quick-saved state (L+R+X)");
                pacer_reset(&pacer);
            }
            psx_run_frame(sys);
            /* Core 0 NDSP pump (Core 1 only renders SPU audio into the out_ring) */
            ctr_audio_step_core1(sys);
            /*
             * The bottom-screen UI is software-rendered on the ARM11 (~1-2 ms per redraw on
             * real hardware). Suppress redraws on PS1 gameplay button presses (`kdown`);
             * only redraw immediately on touch/UI transitions, and refresh passive HUD stats
             * every 31 frames (~2 Hz, odd for VSync(2) parity) or defer until 61 frames
             * (~1 Hz) on heavy frames (`us_frame > 13500`) to protect the 60 fps budget.
             */
            bool ui_input = ((kheld & KEY_TOUCH) != 0u) ||
                            (ui->touch_extra_buttons != prev_touch_pads) ||
                            (act != CTR_UI_NONE) ||
                            (ui->active_tab != prev_tab) ||
                            hkeys.save_state;
            ui_frame_div++;
            if (ui_frame_div >= 61u || (ui_frame_div >= 31u && sys->stats.us_frame <= 13500u)) {
                ui_input = true;
            }
            if (ui_input) {
                ui_frame_div = 0u;
                u64 tu0 = plat_time_us();
                ctr_ui_render(ui, sys, &hw);
                sys->stats.us_ui += (u32)(plat_time_us() - tu0);
            }
            u32 paced_us = pacer_wait(&pacer, sys, sys->gpu.disp.pal != 0u);
            sys->stats.us_paced = paced_us;
            ctr_ui_record_frame_time(ui, paced_us, sys->stats.us_cpu, sys->stats.us_gpu);
            ctr_telemetry_frame(sys, &hw);
        } else {
            pacer_reset(&pacer);
            ctr_ui_render(ui, ui->game_loaded ? sys : NULL, &hw);
            gspWaitForVBlank();
        }
    }

    ctr_threads_stop_workers(sys, &hw);
    if (ui->game_loaded) {
        psx_system_shutdown(sys);
    }
    free(sys);
    free(ui);
    ctr_log_flush();
    ctr_telemetry_shutdown();
    ctr_audio_shutdown();
    romfsExit();
    C3D_Fini();
    gfxExit();
    return 0;
}
