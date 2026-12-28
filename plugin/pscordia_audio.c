/*
 * PSCordia In-Game Audio Bridge (GoldHEN PRX Plugin)
 *
 * Firmware-agnostic MIT-licensed freestanding C plugin loaded into CUSA games
 * by GoldHEN Plugins Loader. Opens a 48 kHz S16 stereo libSceAudioOut port
 * inside the foreground game process and connects to PSCD00002's AudioFrameServer
 * on 127.0.0.1:41909 using the PSAU / PSAK / PSAI lease protocol.
 */

#include <stddef.h>
#include <stdint.h>

/* ---- Orbis kernel & system imports (direct-linked, no /system/common/lib loads) ---- */
typedef struct {
    int32_t app_id;
    int32_t unk0;
    char unk8[4];
    int32_t app_type;
    char title_id[10];
    char unk1a[0x2E];
} PscAppInfo;

typedef struct {
    int32_t type;
    int32_t req_id;
    int32_t priority;
    int32_t msg_id;
    int32_t target_id;
    int32_t user_id;
    int32_t unk1;
    int32_t unk2;
    int32_t app_id;
    int32_t error_num;
    int32_t unk3;
    uint8_t use_icon;
    char message[1024];
    char icon_uri[1024];
    char unk[1024];
} PscNotifReq;

_Static_assert(sizeof(PscNotifReq) == 3120, "Orbis notification struct must be 3120 bytes");

int32_t getpid(void);
int32_t sceKernelGetAppInfo(int32_t pid, PscAppInfo* info);
int32_t sceKernelSendNotificationRequest(int32_t device, PscNotifReq* req, size_t size, int32_t blocking);
int32_t sceKernelUsleep(uint32_t usec);
int32_t scePthreadCreate(void* thread, const void* attr, void* (*entry)(void*), void* arg, const char* name);

int32_t sceSysmoduleLoadModuleInternal(uint32_t id);
int32_t sceUserServiceInitialize(void* params);
int32_t sceUserServiceGetLoginUserIdList(int32_t* ids);

int32_t sceAudioOutInit(void);
int32_t sceAudioOutOpen(int32_t user_id, int32_t type, int32_t index, uint32_t len, uint32_t freq, uint32_t param);
int32_t sceAudioOutSetVolume(int32_t handle, int32_t flag, int32_t* vol);
int32_t sceAudioOutGetPortState(int32_t handle, void* state);
int32_t sceAudioOutOutput(int32_t handle, const void* ptr);
int32_t sceAudioOutClose(int32_t handle);

/* ---- FreeBSD / Orbis socket ABI ---- */
struct psc_sockaddr {
    uint8_t sa_len;
    uint8_t sa_family;
    char sa_data[14];
};

struct psc_in_addr {
    uint32_t s_addr;
};

struct psc_sockaddr_in {
    uint8_t sin_len;
    uint8_t sin_family;
    uint16_t sin_port;
    struct psc_in_addr sin_addr;
    char sin_zero[8];
};

struct psc_timeval {
    int64_t tv_sec;
    int64_t tv_usec;
};

struct psc_pollfd {
    int32_t fd;
    int16_t events;
    int16_t revents;
};

int32_t socket(int32_t domain, int32_t type, int32_t protocol);
int32_t connect(int32_t fd, const struct psc_sockaddr* addr, uint32_t addrlen);
int64_t send(int32_t fd, const void* buf, size_t len, int32_t flags);
int64_t recv(int32_t fd, void* buf, size_t len, int32_t flags);
int32_t setsockopt(int32_t fd, int32_t level, int32_t optname, const void* optval, uint32_t optlen);
int32_t poll(struct psc_pollfd* fds, uint32_t nfds, int32_t timeout);
int32_t close(int32_t fd);

#define PSC_AF_INET             2
#define PSC_SOCK_STREAM         1
#define PSC_IPPROTO_TCP         6
#define PSC_TCP_NODELAY         1
#define PSC_SOL_SOCKET          0xFFFF
#define PSC_SO_NOSIGPIPE        0x0800
#define PSC_SO_SNDTIMEO         0x1005
#define PSC_SO_RCVTIMEO         0x1006
#define PSC_MSG_NOSIGNAL        0x20000
#define PSC_POLLIN              0x0001
#define PSC_POLLERR             0x0008
#define PSC_POLLHUP             0x0010
#define PSC_POLLNVAL            0x0020

#define PSC_BRIDGE_PORT         41909u
#define PSC_MAGIC_PSAU          0x50534155u
#define PSC_MAGIC_PSAK          0x5053414Bu
#define PSC_MAGIC_PSAI          0x49415350u

#define PSC_SYSMOD_AUDIOOUT     0x80000001u
#define PSC_AUDIO_NOT_STARTED   0x8026000Fu
#define PSC_AUDIO_USER_SYSTEM   0xFF
#define PSC_AUDIO_PORT_MAIN     0
#define PSC_AUDIO_PORT_VOICE    2
#define PSC_AUDIO_FMT_S16_ST    1u
#define PSC_AUDIO_RATE          48000u
#define PSC_HW_GRAIN_FRAMES     256u
#define PSC_MAX_RX_FRAMES       1024u
#define PSC_ACCUM_CAP_FRAMES    2048u

/* ---- Freestanding memory helpers ---- */
static void psc_zero(void* dst, size_t n) {
    uint8_t* p = (uint8_t*)dst;
    for (size_t i = 0; i < n; ++i) {
        p[i] = 0;
    }
}

static void psc_copy(void* dst, const void* src, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    for (size_t i = 0; i < n; ++i) {
        d[i] = s[i];
    }
}

static void psc_move_left(int16_t* buf, size_t drop_samples, size_t total_samples) {
    size_t keep = total_samples - drop_samples;
    for (size_t i = 0; i < keep; ++i) {
        buf[i] = buf[i + drop_samples];
    }
}

void* memset(void* dst, int val, size_t n) {
    uint8_t* p = (uint8_t*)dst;
    for (size_t i = 0; i < n; ++i) {
        p[i] = (uint8_t)val;
    }
    return dst;
}

void* memcpy(void* dst, const void* src, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    for (size_t i = 0; i < n; ++i) {
        d[i] = s[i];
    }
    return dst;
}

void* memmove(void* dst, const void* src, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    if (d < s) {
        for (size_t i = 0; i < n; ++i) {
            d[i] = s[i];
        }
    } else if (d > s) {
        for (size_t i = n; i > 0; --i) {
            d[i - 1] = s[i - 1];
        }
    }
    return dst;
}

static uint16_t psc_bswap16(uint16_t v) {
    return (uint16_t)((v << 8) | (v >> 8));
}

static uint32_t psc_bswap32(uint32_t v) {
    return ((v & 0x000000FFu) << 24) |
           ((v & 0x0000FF00u) << 8) |
           ((v & 0x00FF0000u) >> 8) |
           ((v & 0xFF000000u) >> 24);
}

static int psc_is_cusa_game(const char* tid) {
    if (tid[0] != 'C' || tid[1] != 'U' || tid[2] != 'S' || tid[3] != 'A') {
        return 0;
    }
    for (int i = 4; i < 9; ++i) {
        if (tid[i] < '0' || tid[i] > '9') {
            return 0;
        }
    }
    return 1;
}

/* ---- Static plugin state (zero heap allocation) ---- */
static volatile int g_run = 0;
static volatile int g_started = 0;
static uint8_t g_thread_handle[64];
static PscNotifReq g_notif;
static PscAppInfo g_app_info;
static uint8_t g_port_state[64] __attribute__((aligned(8)));
static int16_t g_rx_buf[PSC_MAX_RX_FRAMES * 2u];
static int16_t g_accum[PSC_ACCUM_CAP_FRAMES * 2u];
static int16_t g_hw_bufs[2][PSC_HW_GRAIN_FRAMES * 2u] __attribute__((aligned(64)));

static void psc_sleep_interruptible_ms(uint32_t total_ms) {
    uint32_t done = 0;
    while (g_run && done < total_ms) {
        uint32_t step = (total_ms - done > 50u) ? 50u : (total_ms - done);
        sceKernelUsleep(step * 1000u);
        done += step;
    }
}

static void psc_send_notification(const char* msg) {
    psc_zero(&g_notif, sizeof(g_notif));
    g_notif.type = 0;
    g_notif.target_id = -1;
    g_notif.use_icon = 1;
    for (size_t i = 0; msg[i] && i + 1u < sizeof(g_notif.message); ++i) {
        g_notif.message[i] = msg[i];
    }
    const char* icon = "cxml://psnotification/tex_icon_system";
    for (size_t i = 0; icon[i] && i + 1u < sizeof(g_notif.icon_uri); ++i) {
        g_notif.icon_uri[i] = icon[i];
    }
    sceKernelSendNotificationRequest(0, &g_notif, sizeof(g_notif), 0);
}

static int psc_send_all(int32_t fd, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len && g_run) {
        int64_t n = send(fd, data + sent, len - sent, PSC_MSG_NOSIGNAL);
        if (n <= 0) {
            return 0;
        }
        sent += (size_t)n;
    }
    return sent == len;
}

static int psc_send_ack(int32_t fd, uint32_t magic, uint32_t seq) {
    uint32_t pkt[2];
    pkt[0] = magic;
    pkt[1] = seq;
    return psc_send_all(fd, (const uint8_t*)pkt, sizeof(pkt));
}

static int32_t psc_try_open_port(int32_t user_id, int32_t port_type, int require_routed) {
    int32_t h = sceAudioOutOpen(user_id, port_type, 0, PSC_HW_GRAIN_FRAMES, PSC_AUDIO_RATE, PSC_AUDIO_FMT_S16_ST);
    if (h < 0) {
        return h;
    }
    if (require_routed) {
        psc_zero(g_port_state, sizeof(g_port_state));
        int32_t st_rc = sceAudioOutGetPortState(h, g_port_state);
        uint16_t st_out = 0;
        psc_copy(&st_out, g_port_state, sizeof(st_out));
        if (st_rc >= 0 && st_out == 0) {
            sceAudioOutClose(h);
            return -1;
        }
    }
    int32_t vols[8];
    for (int i = 0; i < 8; ++i) {
        vols[i] = 32768;
    }
    sceAudioOutSetVolume(h, 0x3, vols);
    return h;
}

static int32_t psc_open_game_audio_out(void) {
    sceSysmoduleLoadModuleInternal(PSC_SYSMOD_AUDIOOUT);
    sceAudioOutInit();
    sceUserServiceInitialize(NULL);

    int32_t ids[4] = { -1, -1, -1, -1 };
    int32_t login_user = 0x10000000;
    if (sceUserServiceGetLoginUserIdList(ids) >= 0) {
        for (int i = 0; i < 4; ++i) {
            if (ids[i] > 0) {
                login_user = ids[i];
                break;
            }
        }
    }

    int32_t out_h = -1;
    for (int attempt = 0; attempt < 40 && g_run; ++attempt) {
        /* Prefer VOICE on the active user if routed (e.g. DS4 headset). */
        out_h = psc_try_open_port(login_user, PSC_AUDIO_PORT_VOICE, 1);
        if (out_h >= 0) {
            return out_h;
        }
        /* Wait while game has not initialized libSceAudioOut yet. */
        int32_t main_h = psc_try_open_port(PSC_AUDIO_USER_SYSTEM, PSC_AUDIO_PORT_MAIN, 0);
        if (main_h >= 0) {
            return main_h;
        }
        if ((uint32_t)main_h == PSC_AUDIO_NOT_STARTED) {
            psc_sleep_interruptible_ms(250u);
            continue;
        }
        out_h = psc_try_open_port(login_user, PSC_AUDIO_PORT_MAIN, 0);
        if (out_h >= 0) {
            return out_h;
        }
        out_h = psc_try_open_port(0x10000000, PSC_AUDIO_PORT_MAIN, 0);
        if (out_h >= 0) {
            return out_h;
        }
        psc_sleep_interruptible_ms(250u);
    }
    return -1;
}

static int32_t psc_connect_bridge(void) {
    int32_t fd = socket(PSC_AF_INET, PSC_SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }

    int32_t one = 1;
    struct psc_timeval tv;
    tv.tv_sec = 1;
    tv.tv_usec = 0;
    setsockopt(fd, PSC_IPPROTO_TCP, PSC_TCP_NODELAY, &one, (uint32_t)sizeof(one));
    setsockopt(fd, PSC_SOL_SOCKET, PSC_SO_NOSIGPIPE, &one, (uint32_t)sizeof(one));
    setsockopt(fd, PSC_SOL_SOCKET, PSC_SO_SNDTIMEO, &tv, (uint32_t)sizeof(tv));
    setsockopt(fd, PSC_SOL_SOCKET, PSC_SO_RCVTIMEO, &tv, (uint32_t)sizeof(tv));

    struct psc_sockaddr_in addr;
    psc_zero(&addr, sizeof(addr));
    addr.sin_len = (uint8_t)sizeof(addr);
    addr.sin_family = PSC_AF_INET;
    addr.sin_port = psc_bswap16(PSC_BRIDGE_PORT);
    addr.sin_addr.s_addr = psc_bswap32(0x7F000001u);

    if (connect(fd, (const struct psc_sockaddr*)&addr, (uint32_t)sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void* psc_audio_worker(void* arg) {
    (void)arg;

    psc_zero(&g_app_info, sizeof(g_app_info));
    if (sceKernelGetAppInfo(getpid(), &g_app_info) != 0) {
        return NULL;
    }
    g_app_info.title_id[9] = '\0';
    if (!psc_is_cusa_game(g_app_info.title_id)) {
        return NULL;
    }

    psc_send_notification("PSCordia: Audio In-Game activo");
    psc_sleep_interruptible_ms(1500u);
    if (!g_run) {
        return NULL;
    }

    int32_t out_h = psc_open_game_audio_out();
    if (out_h < 0) {
        return NULL;
    }

    int buf_idx = 0;
    uint32_t play_seq = 0;
    uint32_t idle_seq = 0;

    while (g_run) {
        int32_t fd = psc_connect_bridge();
        if (fd < 0) {
            psc_sleep_interruptible_ms(500u);
            continue;
        }

        if (!psc_send_ack(fd, PSC_MAGIC_PSAI, ++idle_seq)) {
            close(fd);
            psc_sleep_interruptible_ms(500u);
            continue;
        }

        uint8_t hdr_bytes[8];
        size_t hdr_got = 0;
        size_t body_expected = 0;
        size_t body_got = 0;
        int reading_body = 0;
        size_t accum_frames = 0;
        int pcm_pending = 0;

        while (g_run) {
            struct psc_pollfd pfd;
            pfd.fd = fd;
            pfd.events = PSC_POLLIN;
            pfd.revents = 0;

            int32_t prc = poll(&pfd, 1u, 20);
            if (prc < 0) {
                break;
            }
            if (prc == 0) {
                if (accum_frames > 0 && pcm_pending) {
                    size_t copy_samples = accum_frames * 2u;
                    psc_zero(g_hw_bufs[buf_idx], sizeof(g_hw_bufs[0]));
                    psc_copy(g_hw_bufs[buf_idx], g_accum, copy_samples * sizeof(int16_t));
                    accum_frames = 0;
                    if (sceAudioOutOutput(out_h, g_hw_bufs[buf_idx]) >= 0) {
                        buf_idx ^= 1;
                        pcm_pending = 0;
                        if (!psc_send_ack(fd, PSC_MAGIC_PSAK, ++play_seq)) {
                            break;
                        }
                    } else {
                        break;
                    }
                } else if (!psc_send_ack(fd, PSC_MAGIC_PSAI, ++idle_seq)) {
                    break;
                }
                continue;
            }

            if ((pfd.revents & (PSC_POLLERR | PSC_POLLHUP | PSC_POLLNVAL)) != 0) {
                break;
            }

            if ((pfd.revents & PSC_POLLIN) != 0) {
                if (!reading_body) {
                    int64_t n = recv(fd, hdr_bytes + hdr_got, sizeof(hdr_bytes) - hdr_got, 0);
                    if (n <= 0) {
                        break;
                    }
                    hdr_got += (size_t)n;
                    if (hdr_got == sizeof(hdr_bytes)) {
                        uint32_t hdr[2];
                        psc_copy(hdr, hdr_bytes, sizeof(hdr));
                        hdr_got = 0;
                        if (hdr[0] != PSC_MAGIC_PSAU || hdr[1] == 0u || hdr[1] > PSC_MAX_RX_FRAMES) {
                            break;
                        }
                        body_expected = (size_t)hdr[1] * 2u * sizeof(int16_t);
                        body_got = 0;
                        reading_body = 1;
                    }
                } else {
                    uint8_t* dst = (uint8_t*)g_rx_buf;
                    int64_t n = recv(fd, dst + body_got, body_expected - body_got, 0);
                    if (n <= 0) {
                        break;
                    }
                    body_got += (size_t)n;
                    if (body_got == body_expected) {
                        size_t rx_frames = body_expected / (2u * sizeof(int16_t));
                        reading_body = 0;
                        body_got = 0;
                        body_expected = 0;

                        if (accum_frames + rx_frames > PSC_ACCUM_CAP_FRAMES) {
                            size_t drop = (accum_frames + rx_frames) - PSC_ACCUM_CAP_FRAMES;
                            if (drop >= accum_frames) {
                                accum_frames = 0;
                            } else {
                                psc_move_left(g_accum, drop * 2u, accum_frames * 2u);
                                accum_frames -= drop;
                            }
                        }

                        if (rx_frames <= PSC_ACCUM_CAP_FRAMES) {
                            psc_copy(g_accum + accum_frames * 2u, g_rx_buf, rx_frames * 2u * sizeof(int16_t));
                            accum_frames += rx_frames;
                            pcm_pending = 1;
                        }

                        int played_any = 0;
                        int out_failed = 0;
                        while (accum_frames >= PSC_HW_GRAIN_FRAMES && g_run) {
                            psc_copy(g_hw_bufs[buf_idx], g_accum, PSC_HW_GRAIN_FRAMES * 2u * sizeof(int16_t));
                            if (accum_frames > PSC_HW_GRAIN_FRAMES) {
                                psc_move_left(g_accum, PSC_HW_GRAIN_FRAMES * 2u, accum_frames * 2u);
                            }
                            accum_frames -= PSC_HW_GRAIN_FRAMES;
                            if (sceAudioOutOutput(out_h, g_hw_bufs[buf_idx]) < 0) {
                                out_failed = 1;
                                break;
                            }
                            buf_idx ^= 1;
                            played_any = 1;
                        }
                        if (out_failed) {
                            break;
                        }
                        if (played_any) {
                            pcm_pending = (accum_frames > 0) ? 1 : 0;
                            if (!psc_send_ack(fd, PSC_MAGIC_PSAK, ++play_seq)) {
                                break;
                            }
                        }
                    }
                }
            }
        }

        close(fd);
        psc_sleep_interruptible_ms(500u);
    }

    sceAudioOutClose(out_h);
    return NULL;
}

/* ---- GoldHEN Plugin Metadata & Lifecycle Exports ---- */
#define PSC_PUBLIC __attribute__((visibility("default")))
#define PSC_WEAK_HIDDEN __attribute__((weak)) __attribute__((visibility("hidden")))

PSC_PUBLIC const char* g_pluginName = "pscordia_audio";
PSC_PUBLIC const char* g_pluginDesc = "PSCordia In-Game Discord Voice Audio Bridge";
PSC_PUBLIC const char* g_pluginAuth = "PSCordia";
PSC_PUBLIC uint32_t g_pluginVersion = 0x00010000u;

PSC_PUBLIC int32_t plugin_load(int32_t argc, const char* argv[]) {
    (void)argc;
    (void)argv;
    if (!g_started) {
        g_started = 1;
        g_run = 1;
        psc_zero(g_thread_handle, sizeof(g_thread_handle));
        scePthreadCreate(g_thread_handle, NULL, psc_audio_worker, NULL, "pscordia_aud");
    }
    return 0;
}

PSC_PUBLIC int32_t plugin_unload(int32_t argc, const char* argv[]) {
    (void)argc;
    (void)argv;
    g_run = 0;
    return 0;
}

PSC_WEAK_HIDDEN int32_t module_start(size_t args, const void* argp) {
    (void)args;
    (void)argp;
    return 0;
}

PSC_WEAK_HIDDEN int32_t module_stop(size_t args, const void* argp) {
    (void)args;
    (void)argp;
    return 0;
}
