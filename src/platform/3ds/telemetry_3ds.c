#include <3ds.h>

#include <arpa/inet.h>
#include <ctype.h>
#include <fcntl.h>
#include <malloc.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#include "plat_3ds_internal.h"
#include "psx3ds/platform.h"

#define CTR_TELEM_CFG_PATH      "sdmc:/psx3ds/telemetry.cfg"
#define CTR_TELEM_SOC_BUF_BYTES 0x10000u
#define CTR_TELEM_DEFAULT_PORT  9333u
#define CTR_TELEM_DEFAULT_INTV  30u

static bool               g_active = false;
static bool               g_send_logs = true;
static u32                g_interval = CTR_TELEM_DEFAULT_INTV;
static int                g_sock = -1;
static u32               *g_soc_buf = NULL;
static struct sockaddr_in g_dst;
static u64                g_t0_us = 0ULL;
static u32                g_seq = 0u;
static LightLock          g_tx_lock = 1;

static PsxStats           g_win_stats;
static u32                g_win_frames = 0u;
static u64                g_win_start_us = 0ULL;
static u32                g_max_frame_us = 0u;
static u32                g_max_paced_us = 0u;
static u32                g_max_g_beg_us = 0u;
static u32                g_max_g_pre_us = 0u;
static u32                g_max_aud_p_us = 0u;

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

static u32 json_escape_buf(const char *in, u32 in_len, char *out, size_t cap) {
    if (!out || cap == 0u) {
        return 0u;
    }
    size_t j = 0u;
    if (in) {
        for (u32 i = 0u; i < in_len && j + 2u < cap; i++) {
            unsigned char c = (unsigned char)in[i];
            if (c == '"' || c == '\\') {
                if (j + 2u >= cap) break;
                out[j++] = '\\';
                out[j++] = (char)c;
            } else if (c == '\n') {
                if (j + 2u >= cap) break;
                out[j++] = '\\';
                out[j++] = 'n';
            } else if (c == '\r') {
                continue;
            } else if (c == '\t') {
                out[j++] = ' ';
            } else if (c < 0x20u) {
                out[j++] = '?';
            } else {
                out[j++] = (char)c;
            }
        }
    }
    out[j] = '\0';
    return (u32)j;
}

static void send_packet_nonblock(const char *data, int len, bool try_only) {
    if (!g_active || g_sock < 0 || !data || len <= 0) {
        return;
    }
    if (try_only) {
        if (LightLock_TryLock(&g_tx_lock) != 0) {
            return;
        }
    } else {
        LightLock_Lock(&g_tx_lock);
    }
    if (g_active && g_sock >= 0) {
        (void)sendto(g_sock, data, (size_t)len, MSG_DONTWAIT,
                     (const struct sockaddr *)&g_dst, sizeof(g_dst));
    }
    LightLock_Unlock(&g_tx_lock);
}

static void reset_window(u64 now_us) {
    psx_stats_reset(&g_win_stats);
    g_win_frames = 0u;
    g_win_start_us = now_us;
    g_max_frame_us = 0u;
    g_max_paced_us = 0u;
    g_max_g_beg_us = 0u;
    g_max_g_pre_us = 0u;
    g_max_aud_p_us = 0u;
}

bool ctr_telemetry_init(const CtrHwInfo *hw) {
    if (g_active) {
        return true;
    }
    FILE *fp = fopen(CTR_TELEM_CFG_PATH, "r");
    if (!fp) {
        return false;
    }

    char host[64] = { 0 };
    u32  port = CTR_TELEM_DEFAULT_PORT;
    u32  interval = CTR_TELEM_DEFAULT_INTV;
    bool send_logs = true;

    char line[256];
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

        if (strcmp(key, "host") == 0) {
            snprintf(host, sizeof(host), "%s", val);
        } else if (strcmp(key, "port") == 0) {
            unsigned long pv = strtoul(val, NULL, 10);
            if (pv >= 1ul && pv <= 65535ul) {
                port = (u32)pv;
            }
        } else if (strcmp(key, "interval") == 0) {
            unsigned long iv = strtoul(val, NULL, 10);
            if (iv >= 1ul && iv <= 600ul) {
                interval = (u32)iv;
            }
        } else if (strcmp(key, "logs") == 0) {
            send_logs = (strcmp(val, "0") != 0 && strcmp(val, "false") != 0 &&
                         strcmp(val, "off") != 0);
        }
    }
    fclose(fp);

    if (host[0] == '\0') {
        return false;
    }

    struct in_addr dst_addr;
    if (inet_aton(host, &dst_addr) == 0) {
        plat_log("[telemetry] invalid host '%s' in %s\n", host, CTR_TELEM_CFG_PATH);
        return false;
    }

    g_soc_buf = (u32 *)memalign(0x1000u, CTR_TELEM_SOC_BUF_BYTES);
    if (!g_soc_buf) {
        plat_log("[telemetry] failed to allocate 64 KiB soc buffer\n");
        return false;
    }

    Result rc = socInit(g_soc_buf, CTR_TELEM_SOC_BUF_BYTES);
    if (R_FAILED(rc)) {
        free(g_soc_buf);
        g_soc_buf = NULL;
        plat_log("[telemetry] socInit failed (0x%08X)\n", (unsigned)rc);
        return false;
    }

    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) {
        (void)socExit();
        free(g_soc_buf);
        g_soc_buf = NULL;
        plat_log("[telemetry] UDP socket() failed\n");
        return false;
    }
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }

    memset(&g_dst, 0, sizeof(g_dst));
    g_dst.sin_family = AF_INET;
    g_dst.sin_port = htons((uint16_t)port);
    g_dst.sin_addr = dst_addr;

    g_sock = fd;
    g_interval = interval;
    g_send_logs = send_logs;
    g_t0_us = plat_time_us();
    g_seq = 0u;
    reset_window(g_t0_us);
    __atomic_store_n(&g_active, true, __ATOMIC_RELEASE);

    char hello[256];
    int hlen = snprintf(
        hello, sizeof(hello),
        "{\"type\":\"hello\",\"ver\":\"%s\",\"n3ds\":%d,\"mhz\":%u,\"interval\":%u,\"logs\":%d}\n",
        PSX3DS_VERSION_STR, hw ? (int)hw->is_n3ds : 0, hw ? (unsigned)hw->cpu_mhz : 0u,
        (unsigned)g_interval, (int)g_send_logs);
    if (hlen > 0) {
        if (hlen >= (int)sizeof(hello)) hlen = (int)sizeof(hello) - 1;
        send_packet_nonblock(hello, hlen, false);
    }

    plat_log("[telemetry] UDP streaming -> %s:%u (interval=%u, logs=%d)\n",
             host, (unsigned)port, (unsigned)g_interval, (int)g_send_logs);
    return true;
}

void ctr_telemetry_shutdown(void) {
    bool had_buf = (g_soc_buf != NULL);
    __atomic_store_n(&g_active, false, __ATOMIC_RELEASE);

    LightLock_Lock(&g_tx_lock);
    if (g_sock >= 0) {
        closesocket(g_sock);
        g_sock = -1;
    }
    LightLock_Unlock(&g_tx_lock);

    if (had_buf) {
        (void)socExit();
        free(g_soc_buf);
        g_soc_buf = NULL;
    }
}

bool ctr_telemetry_active(void) {
    return __atomic_load_n(&g_active, __ATOMIC_ACQUIRE);
}

static const char *telem_cpu_str(u32 mode) {
    switch ((PsxCpuEngine)mode) {
        case CPU_JIT:    return "jit";
        case CPU_CACHED: return "cached";
        case CPU_INTERP: return "interp";
        default:         return "auto";
    }
}

void ctr_telemetry_on_boot(const PsxSystem *sys, const CtrHwInfo *hw, const char *game_path) {
    if (!ctr_telemetry_active() || !sys) {
        return;
    }
    u64 now_us = plat_time_us();
    reset_window(now_us);
    CtrAudioTelemetry aud;
    ctr_audio_get_telemetry(sys, &aud);

    const char *label = (game_path && game_path[0] != '\0') ? game_path : "(bios shell)";
    const char *slash = strrchr(label, '/');
    if (slash && slash[1] != '\0') {
        label = slash + 1;
    }
    char game_esc[256];
    (void)json_escape_buf(label, (u32)strlen(label), game_esc, sizeof(game_esc));

    const char *gpu_name = (sys->cfg.gpu_backend == GPU_BACKEND_HW) ? "hw" : "soft";
    if (sys->gpu.be && sys->gpu.be->name && sys->gpu.be->name[0] != '\0') {
        gpu_name = sys->gpu.be->name;
    }
    char gpu_esc[32];
    (void)json_escape_buf(gpu_name, (u32)strlen(gpu_name), gpu_esc, sizeof(gpu_esc));

    u32 t_ms = (u32)((now_us - g_t0_us) / 1000ULL);
    char pkt[512];
    int n = snprintf(
        pkt, sizeof(pkt),
        "{\"type\":\"boot\",\"t_ms\":%u,\"game\":\"%s\",\"n3ds\":%d,\"mhz\":%u,"
        "\"cpu\":\"%s\",\"gpu\":\"%s\",\"spu_core\":%d,\"cd_core\":%d,"
        "\"spu_async\":%d,\"reverb\":%d,\"pal\":%u}\n",
        (unsigned)t_ms, game_esc, hw ? (int)hw->is_n3ds : 0, hw ? (unsigned)hw->cpu_mhz : 0u,
        telem_cpu_str(sys->cpu_mode), gpu_esc,
        hw ? hw->spu_worker_core : -1, hw ? hw->cd_worker_core : -1,
        (int)sys->spu.async_mode, (int)sys->cfg.spu_reverb, (unsigned)sys->gpu.disp.pal);
    if (n > 0) {
        if (n >= (int)sizeof(pkt)) n = (int)sizeof(pkt) - 1;
        send_packet_nonblock(pkt, n, false);
    }
}

void ctr_telemetry_send_log(const char *line, u32 len) {
    if (!__atomic_load_n(&g_active, __ATOMIC_ACQUIRE) || !g_send_logs || !line || len == 0u) {
        return;
    }
    while (len > 0u && (line[len - 1u] == '\n' || line[len - 1u] == '\r')) {
        len--;
    }
    if (len == 0u) {
        return;
    }
    char msg_esc[520];
    (void)json_escape_buf(line, len, msg_esc, sizeof(msg_esc));
    u32 t_ms = (u32)((plat_time_us() - g_t0_us) / 1000ULL);

    char pkt[640];
    int n = snprintf(pkt, sizeof(pkt), "{\"type\":\"log\",\"t_ms\":%u,\"msg\":\"%s\"}\n",
                     (unsigned)t_ms, msg_esc);
    if (n > 0) {
        if (n >= (int)sizeof(pkt)) n = (int)sizeof(pkt) - 1;
        send_packet_nonblock(pkt, n, true);
    }
}

void ctr_telemetry_frame(const PsxSystem *sys, const CtrHwInfo *hw) {
    (void)hw;
    if (!ctr_telemetry_active() || !sys) {
        return;
    }

    const PsxStats *fs = &sys->stats;
    psx_stats_accumulate(&g_win_stats, fs);
    if (fs->us_frame > g_max_frame_us)       g_max_frame_us = fs->us_frame;
    if (fs->us_paced > g_max_paced_us)       g_max_paced_us = fs->us_paced;
    if (fs->us_gpu_begin > g_max_g_beg_us)   g_max_g_beg_us = fs->us_gpu_begin;
    if (fs->us_present > g_max_g_pre_us)     g_max_g_pre_us = fs->us_present;
    if (fs->us_audio_pump > g_max_aud_p_us)  g_max_aud_p_us = fs->us_audio_pump;
    g_win_frames++;

    if (g_win_frames < g_interval) {
        return;
    }

    u64 now_us = plat_time_us();
    u64 wall_us = (now_us > g_win_start_us) ? (now_us - g_win_start_us) : 1ULL;
    u32 nf = g_win_frames;

    CtrAudioTelemetry aud;
    ctr_audio_get_telemetry(sys, &aud);

    const PsxStats *w = &g_win_stats;
    double fps = ((double)nf * 1000000.0) / (double)wall_us;
    double raw_fps = (w->us_frame > 0u) ? (((double)nf * 1000000.0) / (double)w->us_frame) : 0.0;

    u64 ibtc_tot = (u64)w->ibtc_hits + (u64)w->ibtc_misses;
    double ibtc_pct = (ibtc_tot > 0ULL) ? (100.0 * (double)w->ibtc_hits / (double)ibtc_tot) : 0.0;

    u32 t_ms = (u32)((now_us - g_t0_us) / 1000ULL);
    g_seq++;

    char pkt[1400];
    int plen = snprintf(
        pkt, sizeof(pkt),
        "{\"type\":\"perf\",\"seq\":%u,\"t_ms\":%u,\"n\":%u,\"wall_ms\":%.2f,"
        "\"fps\":%.2f,\"raw_fps\":%.2f,"
        "\"f_avg\":%u,\"f_max\":%u,\"p_avg\":%u,\"p_max\":%u,\"slp\":%u,"
        "\"cpu\":%u,\"evt\":%u,\"jit_c\":%u,"
        "\"g_dma\":%u,\"g_beg\":%u,\"g_beg_max\":%u,\"g_tex\":%u,\"g_sub\":%u,"
        "\"g_pre\":%u,\"g_pre_max\":%u,"
        "\"aud_p\":%u,\"aud_p_max\":%u,\"aud_s\":%u,\"ui\":%u,"
        "\"ibtc_pct\":%.2f,\"dsp_slow\":%u,\"srd\":%u,\"swr\":%u,\"smc\":%u,"
        "\"blk_c\":%u,\"blk_live\":%u,\"gte_in\":%u,\"gte_hlp\":%u,\"idle\":%u,\"irqs\":%u,"
        "\"prims\":%u,\"batches\":%u,\"tex_up\":%u,\"tex_hit\":%u,\"rdback\":%u,"
        "\"brk_slot\":%u,\"brk_alp\":%u,\"brk_abr\":%u,\"brk_sci\":%u,\"g_stalls\":%u,"
        "\"wb_act\":%u,\"aud_q\":%u,\"spu_out\":%u,\"spu_cmd\":%u,\"xa_q\":%u,"
        "\"ndsp_hz\":%u,\"rmode\":%d,\"play\":%d,\"und\":%u,\"rearm\":%u,\"s_drn\":%u,"
        "\"c2_us\":%u,\"cd_hit\":%u,\"cd_mis\":%u}\n",
        (unsigned)g_seq, (unsigned)t_ms, (unsigned)nf, (double)wall_us / 1000.0,
        fps, raw_fps,
        (unsigned)(w->us_frame / nf), (unsigned)g_max_frame_us,
        (unsigned)(w->us_paced / nf), (unsigned)g_max_paced_us,
        (unsigned)(w->us_sleep / nf),
        (unsigned)(w->us_cpu / nf), (unsigned)(w->us_events / nf),
        (unsigned)(w->us_jit_compile / nf),
        (unsigned)(w->us_gpu_dma / nf),
        (unsigned)(w->us_gpu_begin / nf), (unsigned)g_max_g_beg_us,
        (unsigned)(w->us_gpu_tex / nf), (unsigned)(w->us_gpu_sub / nf),
        (unsigned)(w->us_present / nf), (unsigned)g_max_g_pre_us,
        (unsigned)(w->us_audio_pump / nf), (unsigned)g_max_aud_p_us,
        (unsigned)(w->us_audio_sync / nf), (unsigned)(w->us_ui / nf),
        ibtc_pct, (unsigned)w->dispatch_slow, (unsigned)w->slow_reads,
        (unsigned)w->slow_writes, (unsigned)w->smc_invalidations,
        (unsigned)w->jit_blocks_compiled_frame, (unsigned)w->jit_blocks_live,
        (unsigned)w->gte_inline, (unsigned)w->gte_helper,
        (unsigned)w->idle_skips, (unsigned)w->irqs,
        (unsigned)w->gpu_prims, (unsigned)w->gpu_batches,
        (unsigned)w->gpu_tex_uploads, (unsigned)w->gpu_tex_hits,
        (unsigned)w->gpu_readbacks,
        (unsigned)w->gpu_brk_slot, (unsigned)w->gpu_brk_alpha,
        (unsigned)w->gpu_brk_abr, (unsigned)w->gpu_brk_scissor,
        (unsigned)w->gpu_stalls,
        (unsigned)aud.wb_active, (unsigned)aud.total_queued,
        (unsigned)aud.out_queued, (unsigned)aud.cmd_backlog, (unsigned)aud.xa_queued,
        (unsigned)aud.ndsp_rate_hz, aud.rate_mode, (int)aud.playing,
        (unsigned)w->spu_underruns, (unsigned)w->audio_rearms,
        (unsigned)w->audio_sync_drains, (unsigned)aud.worker_render_us,
        (unsigned)w->cd_ra_hits, (unsigned)w->cd_ra_misses);

    if (plen > 0) {
        if (plen >= (int)sizeof(pkt)) plen = (int)sizeof(pkt) - 1;
        send_packet_nonblock(pkt, plen, false);
    }

    reset_window(now_us);
}
