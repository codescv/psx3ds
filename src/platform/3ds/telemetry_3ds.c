#include <3ds.h>

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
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
#define CTR_TELEM_JSONL_PATH    "sdmc:/psx3ds/telemetry.jsonl"
#define CTR_TELEM_SOC_BUF_N3DS  0x100000u
#define CTR_TELEM_SOC_BUF_O3DS  0x40000u
#define CTR_TELEM_FBUF_N3DS     0x40000u
#define CTR_TELEM_FBUF_O3DS     0x8000u
#define CTR_TELEM_DEFAULT_PORT  9333u
#define CTR_TELEM_DEFAULT_INTV  15u

static bool               g_active = false;
static CtrTelemMode       g_mode = CTR_TELEM_OFF;
static char               g_cfg_host[64] = { 0 };
static struct in_addr     g_cfg_dst_addr;
static bool               g_has_udp_host = false;
static u32                g_cfg_port = CTR_TELEM_DEFAULT_PORT;
static u32                g_cfg_interval = CTR_TELEM_DEFAULT_INTV;
static bool               g_cfg_send_logs = false;
static bool               g_cfg_log_file = false;

static bool               g_send_logs = false;
static bool               g_ac_inited = false;
static u32                g_interval = CTR_TELEM_DEFAULT_INTV;
static int                g_sock = -1;
static u32               *g_soc_buf = NULL;
static FILE              *g_telem_fp = NULL;
static char              *g_file_buf_dyn = NULL;
static char               g_file_buf_fallback[16384];
static struct sockaddr_in g_dst;
static u64                g_t0_us = 0ULL;
static u32                g_seq = 0u;
static u32                g_tx_ok = 0u;
static u32                g_tx_err = 0u;
static int                g_first_err = 0;
static int                g_last_err = 0;
static LightLock          g_tx_lock = 1;

static PsxStats           g_win_stats;
static u32                g_win_frames = 0u;
static u64                g_win_start_us = 0ULL;
static u32                g_max_frame_us = 0u;
static u32                g_max_paced_us = 0u;
static u32                g_max_g_beg_us = 0u;
static u32                g_max_g_pre_us = 0u;
static u32                g_max_aud_p_us = 0u;
static u32                g_dumped_srd_pcs[8];
static u32                g_dumped_srd_n = 0u;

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

static void send_packet_nonblock(const char *data, int len, bool try_only,
                                 bool mirror_file, bool flush_file) {
    if (!g_active || !data || len <= 0) {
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
        ssize_t sent = sendto(g_sock, data, (size_t)len, 0,
                              (const struct sockaddr *)&g_dst, sizeof(g_dst));
        if (sent >= 0) {
            g_tx_ok++;
        } else {
            int err = errno;
            g_tx_err++;
            if (g_first_err == 0) {
                g_first_err = err;
            }
            g_last_err = err;
        }
    }
    if (mirror_file && g_telem_fp) {
        (void)fwrite(data, 1u, (size_t)len, g_telem_fp);
        if (flush_file) {
            (void)fflush(g_telem_fp);
        }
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

static bool parse_bool_val(const char *val, bool default_val) {
    if (strcmp(val, "1") == 0 || strcmp(val, "true") == 0 || strcmp(val, "on") == 0) {
        return true;
    }
    if (strcmp(val, "0") == 0 || strcmp(val, "false") == 0 || strcmp(val, "off") == 0) {
        return false;
    }
    return default_val;
}

static bool telem_open_file(const CtrHwInfo *hw) {
    (void)plat_mkdir_p("sdmc:/psx3ds");
    g_telem_fp = fopen(CTR_TELEM_JSONL_PATH, "w");
    if (!g_telem_fp) {
        plat_log("[telemetry] warn: failed to open %s\n", CTR_TELEM_JSONL_PATH);
        return false;
    }
    u32 fbuf_bytes = (hw && hw->is_n3ds) ? CTR_TELEM_FBUF_N3DS : CTR_TELEM_FBUF_O3DS;
    g_file_buf_dyn = (char *)malloc(fbuf_bytes);
    if (g_file_buf_dyn) {
        (void)setvbuf(g_telem_fp, g_file_buf_dyn, _IOFBF, fbuf_bytes);
    } else {
        (void)setvbuf(g_telem_fp, g_file_buf_fallback, _IOFBF, sizeof(g_file_buf_fallback));
    }
    return true;
}

static void telem_stop_internal(PsxSystem *sys, bool log_summary) {
    bool had_buf = (g_soc_buf != NULL);
    bool was_active = __atomic_exchange_n(&g_active, false, __ATOMIC_ACQ_REL);
    CtrTelemMode prev_mode = g_mode;
    g_mode = CTR_TELEM_OFF;

    if (sys) {
        sys->bus.srd_prof_enabled = false;
    }

    LightLock_Lock(&g_tx_lock);
    u32 tx_ok = g_tx_ok;
    u32 tx_err = g_tx_err;
    int last_err = g_last_err;
    if (g_sock >= 0) {
        closesocket(g_sock);
        g_sock = -1;
    }
    if (g_telem_fp) {
        (void)fflush(g_telem_fp);
        (void)fclose(g_telem_fp);
        g_telem_fp = NULL;
    }
    if (g_file_buf_dyn) {
        free(g_file_buf_dyn);
        g_file_buf_dyn = NULL;
    }
    LightLock_Unlock(&g_tx_lock);

    if (was_active && log_summary) {
        plat_log("[telemetry] stopped mode=%d tx_ok=%u tx_err=%u last_errno=%d\n",
                 (int)prev_mode, (unsigned)tx_ok, (unsigned)tx_err, last_err);
    }

    if (had_buf) {
        (void)socExit();
        free(g_soc_buf);
        g_soc_buf = NULL;
    }
    if (g_ac_inited) {
        acExit();
        g_ac_inited = false;
    }
}

bool ctr_telemetry_init(const CtrHwInfo *hw) {
    g_cfg_host[0] = '\0';
    g_has_udp_host = false;
    g_cfg_port = CTR_TELEM_DEFAULT_PORT;
    g_cfg_interval = CTR_TELEM_DEFAULT_INTV;
    g_cfg_send_logs = false;
    g_cfg_log_file = false;

    bool file_enabled = false;
    bool enabled = false;

    FILE *fp = fopen(CTR_TELEM_CFG_PATH, "r");
    if (fp) {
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
                snprintf(g_cfg_host, sizeof(g_cfg_host), "%s", val);
            } else if (strcmp(key, "port") == 0) {
                unsigned long pv = strtoul(val, NULL, 10);
                if (pv >= 1ul && pv <= 65535ul) {
                    g_cfg_port = (u32)pv;
                }
            } else if (strcmp(key, "interval") == 0) {
                unsigned long iv = strtoul(val, NULL, 10);
                if (iv >= 1ul && iv <= 600ul) {
                    g_cfg_interval = (u32)iv;
                }
            } else if (strcmp(key, "logs") == 0) {
                g_cfg_send_logs = parse_bool_val(val, false);
            } else if (strcmp(key, "file") == 0) {
                file_enabled = parse_bool_val(val, false);
            } else if (strcmp(key, "enabled") == 0) {
                enabled = parse_bool_val(val, false);
            } else if (strcmp(key, "log_file") == 0) {
                g_cfg_log_file = parse_bool_val(val, false);
            }
        }
        fclose(fp);
    }

    if (g_cfg_host[0] != '\0') {
        if (inet_aton(g_cfg_host, &g_cfg_dst_addr) != 0) {
            g_has_udp_host = true;
        } else {
            plat_log("[telemetry] invalid host '%s' in %s\n", g_cfg_host, CTR_TELEM_CFG_PATH);
        }
    }

    ctr_log_set_file_enabled(g_cfg_log_file);

    CtrTelemMode init_mode = CTR_TELEM_OFF;
    if (enabled && g_has_udp_host) {
        init_mode = CTR_TELEM_UDP_FILE;
    } else if (file_enabled) {
        init_mode = CTR_TELEM_FILE;
    }

    if (init_mode == CTR_TELEM_OFF) {
        return false;
    }
    return ctr_telemetry_set_mode(init_mode, NULL, hw, NULL);
}

void ctr_telemetry_shutdown(void) {
    telem_stop_internal(NULL, true);
}

bool ctr_telemetry_active(void) {
    return __atomic_load_n(&g_active, __ATOMIC_ACQUIRE);
}

CtrTelemMode ctr_telemetry_get_mode(void) {
    return g_mode;
}

bool ctr_telemetry_has_udp_host(void) {
    return g_has_udp_host;
}

void ctr_telemetry_flush(void) {
    LightLock_Lock(&g_tx_lock);
    if (g_telem_fp) {
        (void)fflush(g_telem_fp);
    }
    LightLock_Unlock(&g_tx_lock);
}

bool ctr_telemetry_save_prefs(bool log_file_on, CtrTelemMode mode) {
    g_cfg_log_file = log_file_on;
    (void)plat_mkdir_p("sdmc:/psx3ds");
    FILE *fp = fopen(CTR_TELEM_CFG_PATH, "w");
    if (!fp) {
        return false;
    }
    int udp_on = (mode == CTR_TELEM_UDP_FILE) ? 1 : 0;
    int file_on = (mode == CTR_TELEM_FILE || mode == CTR_TELEM_UDP_FILE) ? 1 : 0;
    fprintf(fp, "enabled=%d\n", udp_on);
    fprintf(fp, "file=%d\n", file_on);
    fprintf(fp, "log_file=%d\n", log_file_on ? 1 : 0);
    if (g_cfg_host[0] != '\0') {
        fprintf(fp, "host=%s\n", g_cfg_host);
    }
    fprintf(fp, "port=%u\n", (unsigned)g_cfg_port);
    fprintf(fp, "interval=%u\n", (unsigned)g_cfg_interval);
    fprintf(fp, "logs=%d\n", g_cfg_send_logs ? 1 : 0);
    return fclose(fp) == 0;
}

bool ctr_telemetry_set_mode(CtrTelemMode mode, PsxSystem *sys,
                            const CtrHwInfo *hw, const char *game_path) {
    if (mode == g_mode && (mode == CTR_TELEM_OFF || ctr_telemetry_active())) {
        return true;
    }

    telem_stop_internal(sys, g_mode != CTR_TELEM_OFF);
    if (mode == CTR_TELEM_OFF) {
        return true;
    }
    if (mode == CTR_TELEM_UDP_FILE && !g_has_udp_host) {
        return false;
    }

    u32 wifi_st = 0u;
    u32 wifi_ap = 0u;
    if (mode == CTR_TELEM_UDP_FILE) {
        Result ac_rc = acInit();
        g_ac_inited = R_SUCCEEDED(ac_rc);
        if (g_ac_inited) {
            (void)ACU_GetStatus(&wifi_st);
            (void)ACU_GetWifiStatus(&wifi_ap);
        } else {
            plat_log("[telemetry] acInit failed (0x%08X)\n", (unsigned)ac_rc);
        }

        u32 soc_buf_bytes = (hw && hw->is_n3ds) ? CTR_TELEM_SOC_BUF_N3DS : CTR_TELEM_SOC_BUF_O3DS;
        g_soc_buf = (u32 *)memalign(0x1000u, soc_buf_bytes);
        if (!g_soc_buf) {
            if (g_ac_inited) {
                acExit();
                g_ac_inited = false;
            }
            plat_log("[telemetry] failed to allocate %u KiB soc buffer\n",
                     (unsigned)(soc_buf_bytes >> 10));
            return false;
        }

        Result rc = socInit(g_soc_buf, soc_buf_bytes);
        if (R_FAILED(rc)) {
            free(g_soc_buf);
            g_soc_buf = NULL;
            if (g_ac_inited) {
                acExit();
                g_ac_inited = false;
            }
            plat_log("[telemetry] socInit failed (0x%08X)\n", (unsigned)rc);
            return false;
        }

        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0) {
            int sock_err = errno;
            (void)socExit();
            free(g_soc_buf);
            g_soc_buf = NULL;
            if (g_ac_inited) {
                acExit();
                g_ac_inited = false;
            }
            plat_log("[telemetry] UDP socket() failed (errno=%d)\n", sock_err);
            return false;
        }

        struct sockaddr_in local_addr;
        memset(&local_addr, 0, sizeof(local_addr));
        local_addr.sin_family = AF_INET;
        local_addr.sin_addr.s_addr = htonl(INADDR_ANY);
        local_addr.sin_port = htons(0);
        if (bind(fd, (const struct sockaddr *)&local_addr, sizeof(local_addr)) < 0) {
            plat_log("[telemetry] warn: UDP bind(0) failed (errno=%d)\n", errno);
        }

        int fl = fcntl(fd, F_GETFL, 0);
        if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
            plat_log("[telemetry] warn: fcntl(O_NONBLOCK) failed (errno=%d)\n", errno);
        }

        memset(&g_dst, 0, sizeof(g_dst));
        g_dst.sin_family = AF_INET;
        g_dst.sin_port = htons((uint16_t)g_cfg_port);
        g_dst.sin_addr = g_cfg_dst_addr;
        g_sock = fd;
    }

    if (!telem_open_file(hw) && mode == CTR_TELEM_FILE) {
        telem_stop_internal(sys, false);
        return false;
    }

    g_mode = mode;
    g_interval = g_cfg_interval;
    g_send_logs = (mode == CTR_TELEM_UDP_FILE) && g_cfg_send_logs;
    g_tx_ok = 0u;
    g_tx_err = 0u;
    g_first_err = 0;
    g_last_err = 0;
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
        send_packet_nonblock(hello, hlen, false, true, false);
    }

    if (mode == CTR_TELEM_UDP_FILE) {
        struct in_addr local_ip;
        local_ip.s_addr = (in_addr_t)gethostid();
        char self_ip[32];
        snprintf(self_ip, sizeof(self_ip), "%s", inet_ntoa(local_ip));
        plat_log("[telemetry] UDP+File -> %s:%u (self=%s wifi=%u/%u hello_ok=%u err=%u file=%d)\n",
                 g_cfg_host, (unsigned)g_cfg_port, self_ip, (unsigned)wifi_st, (unsigned)wifi_ap,
                 (unsigned)g_tx_ok, (unsigned)g_tx_err, g_telem_fp ? 1 : 0);
    } else {
        plat_log("[telemetry] File -> %s (interval=%u)\n", CTR_TELEM_JSONL_PATH,
                 (unsigned)g_interval);
    }

    if (sys) {
        ctr_telemetry_on_boot(sys, hw, game_path);
    }
    return true;
}

static const char *telem_cpu_str(u32 mode) {
    switch ((PsxCpuEngine)mode) {
        case CPU_JIT:    return "jit";
        case CPU_CACHED: return "cached";
        case CPU_INTERP: return "interp";
        default:         return "auto";
    }
}

void ctr_telemetry_on_boot(PsxSystem *sys, const CtrHwInfo *hw, const char *game_path) {
    if (!ctr_telemetry_active() || !sys) {
        return;
    }
    sys->bus.srd_prof_enabled = true;
    bus_slow_read_prof_reset(&sys->bus);
    u64 now_us = plat_time_us();
    reset_window(now_us);
    g_dumped_srd_n = 0u;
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
        send_packet_nonblock(pkt, n, false, true, false);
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
        send_packet_nonblock(pkt, n, true, false, false);
    }
}

void ctr_telemetry_frame(PsxSystem *sys, const CtrHwInfo *hw) {
    (void)hw;
    if (!ctr_telemetry_active() || !sys) {
        return;
    }
    sys->bus.srd_prof_enabled = true;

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
        send_packet_nonblock(pkt, plen, false, true, false);
    }

    if ((g_seq % 4u) == 0u) {
        PsxSrdEntry top[8];
        u32 ovf = 0u;
        u32 n = bus_slow_read_prof_top(&sys->bus, top, 8u, &ovf, true);
        if (n > 0u || ovf > 0u) {
            char spkt[768];
            int pos = snprintf(spkt, sizeof(spkt),
                               "{\"type\":\"srd\",\"seq\":%u,\"t_ms\":%u,\"ovf\":%u,\"top\":[",
                               (unsigned)g_seq, (unsigned)t_ms, (unsigned)ovf);
            if (pos > 0) {
                for (u32 i = 0u; i < n && (size_t)pos + 64u < sizeof(spkt); i++) {
                    int adv = snprintf(spkt + pos, sizeof(spkt) - (size_t)pos,
                                       "%s[\"0x%08X\",\"0x%08X\",\"0x%08X\",%u]",
                                       (i > 0u) ? "," : "",
                                       (unsigned)top[i].key,
                                       (unsigned)top[i].sample_addr,
                                       (unsigned)top[i].sample_pc,
                                       (unsigned)top[i].count);
                    if (adv <= 0) {
                        break;
                    }
                    pos += adv;
                }
                if ((size_t)pos + 4u < sizeof(spkt)) {
                    pos += snprintf(spkt + pos, sizeof(spkt) - (size_t)pos, "]}\n");
                    send_packet_nonblock(spkt, pos, false, true, false);
                }
            }
            if (n > 0u && top[0].count >= 50000u) {
                u32 spc = top[0].sample_pc;
                bool seen = false;
                for (u32 k = 0u; k < g_dumped_srd_n; k++) {
                    if (g_dumped_srd_pcs[k] == spc) {
                        seen = true;
                        break;
                    }
                }
                if (!seen && g_dumped_srd_n < 8u) {
                    g_dumped_srd_pcs[g_dumped_srd_n++] = spc;
                    u32 base_pc = (spc & ~3u) - 24u;
                    bool seg_ok = (base_pc < 0x20000000u) ||
                                  (base_pc >= 0x80000000u && base_pc < 0xC0000000u);
                    u32 phys = base_pc & 0x1FFFFFFFu;
                    const u8 *src = NULL;
                    u32 src_mask = 0u;
                    if (seg_ok && phys < PSX_RAM_SIZE && sys->bus.ram) {
                        src = sys->bus.ram;
                        src_mask = PSX_RAM_MASK;
                    } else if (seg_ok && phys >= PSX_BIOS_PHYS &&
                               phys < (PSX_BIOS_PHYS + PSX_BIOS_SIZE) && sys->bus.bios) {
                        src = sys->bus.bios;
                        src_mask = PSX_BIOS_MASK;
                    }
                    if (src) {
                        char hexbuf[160];
                        int hp = 0;
                        for (u32 wi = 0u; wi < 16u && (size_t)hp + 12u < sizeof(hexbuf); wi++) {
                            u32 w = 0u;
                            u32 off = (phys + wi * 4u) & src_mask;
                            memcpy(&w, src + off, 4u);
                            hp += snprintf(hexbuf + hp, sizeof(hexbuf) - (size_t)hp,
                                           "%s%08X", (wi > 0u) ? " " : "", (unsigned)w);
                        }
                        plat_log("[SRD_CODE] a=0x%08X pc=0x%08X cnt=%u start=0x%08X: %s\n",
                                 (unsigned)top[0].sample_addr, (unsigned)spc,
                                 (unsigned)top[0].count, (unsigned)base_pc, hexbuf);
                    }
                }
            }
        }
    }

    reset_window(now_us);
}
