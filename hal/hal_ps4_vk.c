#include "recomp_hal.h"
#include "ps4_overlay.h"

#include <math.h>
#include <orbis/AudioOut.h>
#include <orbis/Pad.h>
#include <orbis/SystemService.h>
#include <orbis/UserService.h>
#include <orbis/VideoOut.h>
#include <orbis/libkernel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_AUDIO_BUFS 256
#define VO_WIDTH       1920
#define VO_HEIGHT      1080
#define VO_BUFFERS     3
#define VO_ALIGN       0x200000u

/* --------------------------------------------------------------------------
 * Native PS4 Triple-Buffered 1080p sceVideoOut (2D Software Blit)
 * -------------------------------------------------------------------------- */
static int               g_vo_handle = -1;
static OrbisKernelEqueue g_vo_queue = 0;
static off_t             g_vo_dm_off = -1;
static void             *g_vo_base = NULL;
static uint32_t         *g_vo_scanout[VO_BUFFERS];
static size_t            g_vo_mem_size = 0;
static int64_t           g_vo_flips = 0;
static int               g_vo_registered = 0;
static int               g_vo_last_aspect = -1;

/* CPU-side game framebuffer (BGRA/ARGB32: 0xFFRRGGBB in little-endian = B,G,R,A) */
static uint32_t         *g_fb = NULL;
static int               g_fb_w = 640;
static int               g_fb_h = 480;
static int               g_fb_dirty = 0;
static uint32_t          g_next_tex_id = 1;

static uint16_t          g_lut_x43[1440];
static uint16_t          g_lut_x169[1920];
static uint16_t          g_lut_y[1080];
static int               g_lut_w = 0, g_lut_h = 0;

static int               g_width = 640;
static int               g_height = 480;
static int               g_max_frames = 0;
static int               g_frame_count = 0;
static uint32_t          g_last_present_ms = 0;
static uint32_t          g_last_poll_ms = 0;

static uint32_t         *g_cur_scanout = NULL;
static OrbisPthreadMutex g_fb_mutex;
static int               g_fb_mutex_inited = 0;

static void rebuild_scale_luts(int sw, int sh) {
    if (sw <= 0 || sh <= 0) return;
    if (sw == g_lut_w && sh == g_lut_h) return;
    for (int x = 0; x < 1440; ++x) g_lut_x43[x]  = (uint16_t)((x * sw) / 1440);
    for (int x = 0; x < 1920; ++x) g_lut_x169[x] = (uint16_t)((x * sw) / 1920);
    for (int y = 0; y < 1080; ++y) g_lut_y[y]    = (uint16_t)((y * sh) / 1080);
    g_lut_w = sw;
    g_lut_h = sh;
}

static int ps4_video_init(void) {
    extern void ps4_trace(const char *msg);
    const size_t img_size = (size_t)VO_WIDTH * VO_HEIGHT * 4u;
    g_vo_mem_size = (img_size * VO_BUFFERS + VO_ALIGN - 1u) & ~((size_t)VO_ALIGN - 1u);

    g_vo_handle = sceVideoOutOpen(ORBIS_VIDEO_USER_MAIN, ORBIS_VIDEO_OUT_BUS_MAIN, 0, NULL);
    if (g_vo_handle < 0) {
        ps4_trace("  [vo-ERR] sceVideoOutOpen failed");
        return -1;
    }
    if (sceKernelCreateEqueue(&g_vo_queue, "sc-flips") < 0 ||
        sceVideoOutAddFlipEvent(g_vo_queue, g_vo_handle, NULL) < 0 ||
        sceKernelAllocateDirectMemory(0, (off_t)sceKernelGetDirectMemorySize(), g_vo_mem_size,
                                      VO_ALIGN, 3 /* WB_ONION */, &g_vo_dm_off) < 0 ||
        sceKernelMapDirectMemory(&g_vo_base, g_vo_mem_size, 0x33, 0, g_vo_dm_off, VO_ALIGN) < 0) {
        ps4_trace("  [vo-ERR] DirectMemory / Equeue failed");
        return -1;
    }
    memset(g_vo_base, 0, g_vo_mem_size);
    void *ptrs[VO_BUFFERS];
    for (int i = 0; i < VO_BUFFERS; ++i) {
        g_vo_scanout[i] = (uint32_t *)((uint8_t *)g_vo_base + (size_t)i * img_size);
        ptrs[i] = g_vo_scanout[i];
    }
    OrbisVideoOutBufferAttribute attr;
    sceVideoOutSetBufferAttribute(&attr, 0x80000000u /* B8G8R8A8_SRGB */, 1, 0, VO_WIDTH, VO_HEIGHT, VO_WIDTH);
    if (sceVideoOutRegisterBuffers(g_vo_handle, 0, ptrs, VO_BUFFERS, &attr) < 0) {
        ps4_trace("  [vo-ERR] sceVideoOutRegisterBuffers failed");
        return -1;
    }
    g_vo_registered = 1;
    sceVideoOutSetFlipRate(g_vo_handle, 0);
    g_fb = (uint32_t *)calloc(640u * 480u, sizeof(uint32_t));
    rebuild_scale_luts(640, 480);
    if (!g_fb_mutex_inited) {
        scePthreadMutexInit(&g_fb_mutex, NULL, "st-fb");
        g_fb_mutex_inited = 1;
    }
    ps4_trace("  [vo] 1080p triple-buffered sceVideoOut OK");
    return 0;
}

static void ps4_video_shutdown(void) {
    if (g_vo_registered) sceVideoOutUnregisterBuffers(g_vo_handle, 0);
    if (g_vo_handle >= 0) sceVideoOutClose(g_vo_handle);
    if (g_vo_queue) sceKernelDeleteEqueue(g_vo_queue);
    if (g_vo_base) sceKernelMunmap(g_vo_base, g_vo_mem_size);
    if (g_vo_dm_off >= 0) sceKernelReleaseDirectMemory(g_vo_dm_off, g_vo_mem_size);
    free(g_fb);
    g_fb = NULL;
    g_vo_registered = 0;
    g_vo_handle = -1;
    g_vo_queue = 0;
    g_vo_base = NULL;
    g_vo_dm_off = -1;
}

/* --------------------------------------------------------------------------
 * Input state (ScePad -> StarCraft Win32 virtual mouse + keyboard)
 * -------------------------------------------------------------------------- */
extern void recomp_post_win32_msg(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);

static int g_user_id = -1;
static int g_pad_handle = -1;
static uint32_t g_prev_buttons = 0;
static uint32_t g_prev_dir_mask = 0;
static uint32_t g_key_queue_vk[32];
static int      g_key_queue_dn[32];
static int      g_key_q_head = 0, g_key_q_tail = 0;

static float    g_cursor_x = 320.0f;
static float    g_cursor_y = 240.0f;
static int      g_mouse_x = 320;
static int      g_mouse_y = 240;
static uint32_t g_mouse_mk = 0;
static uint32_t g_last_lclick_ms = 0;
static uint8_t  g_vk_down[256];

void hal_get_mouse_pos(int *out_x, int *out_y) {
    if (out_x) *out_x = g_mouse_x;
    if (out_y) *out_y = g_mouse_y;
}

void hal_set_mouse_pos(int x, int y) {
    if (x < 0) x = 0;
    if (x >= g_width) x = g_width - 1;
    if (y < 0) y = 0;
    if (y >= g_height) y = g_height - 1;
    g_mouse_x = x;
    g_mouse_y = y;
    g_cursor_x = (float)x;
    g_cursor_y = (float)y;
}

int hal_ps4_widescreen_enabled(void) {
    return g_ovl_widescreen_game;
}

int hal_get_vk_down(uint32_t vk) {
    return (vk < 256u) ? (g_vk_down[vk] != 0) : 0;
}

int hal_quit_requested(void) {
    return 0;
}

static void push_win32_key(uint32_t vk, int down) {
    if (vk < 256u) g_vk_down[vk] = down ? 1u : 0u;
    int next = (g_key_q_tail + 1) & 31;
    if (next != g_key_q_head) {
        g_key_queue_vk[g_key_q_tail] = vk;
        g_key_queue_dn[g_key_q_tail] = down;
        g_key_q_tail = next;
    }
    recomp_post_win32_msg(0, down ? 0x0100u : 0x0101u, vk, down ? 1u : 0xC0000001u);
}

int hal_pop_win32_key(uint32_t *out_vk, int *out_down, int remove) {
    if (g_key_q_head == g_key_q_tail) return 0;
    *out_vk = g_key_queue_vk[g_key_q_head];
    *out_down = g_key_queue_dn[g_key_q_head];
    if (remove) g_key_q_head = (g_key_q_head + 1) & 31;
    return 1;
}

uint32_t hal_get_time_ms(void) {
    return (uint32_t)(sceKernelGetProcessTime() / 1000ull);
}

/* --------------------------------------------------------------------------
 * Audio state (SceAudioOut 48 kHz S16 stereo software mixer)
 * -------------------------------------------------------------------------- */
typedef struct HalAudioBuf {
    int      used;
    uint8_t *pcm;
    uint32_t pcm_bytes;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t bits;
    double   play_pos;
    int      playing;
    int      loop;
    float    gain_l;
    float    gain_r;
    float    vol_linear;
    float    pan_norm;
} HalAudioBuf;

static HalAudioBuf       g_abufs[MAX_AUDIO_BUFS];
static int               g_audio_port = -1;
static OrbisPthread      g_audio_thread;
static OrbisPthreadMutex g_audio_mutex;
static int               g_audio_running = 0;
static int               g_audio_stop = 0;
static const uint32_t    g_out_rate = 48000u;

static void update_gains(HalAudioBuf *b) {
    float vl = b->vol_linear;
    float vr = b->vol_linear;
    if (b->pan_norm > 0.0f) vl *= (1.0f - b->pan_norm);
    if (b->pan_norm < 0.0f) vr *= (1.0f + b->pan_norm);
    b->gain_l = vl;
    b->gain_r = vr;
}

static void *ps4_audio_thread_fn(void *arg) {
    (void)arg;
    int16_t out[512 * 2];
    float mix[512 * 2];

    for (;;) {
        scePthreadMutexLock(&g_audio_mutex);
        if (g_audio_stop) {
            scePthreadMutexUnlock(&g_audio_mutex);
            break;
        }
        memset(mix, 0, sizeof(mix));
        for (int bi = 1; bi < MAX_AUDIO_BUFS; ++bi) {
            HalAudioBuf *b = &g_abufs[bi];
            if (!b->used || !b->playing || !b->pcm || b->pcm_bytes == 0) continue;
            uint32_t fb = (b->bits / 8u) * b->channels;
            if (fb == 0) continue;
            uint32_t total_frames = b->pcm_bytes / fb;
            if (total_frames == 0) continue;
            double step = (double)b->sample_rate / (double)g_out_rate;

            for (int i = 0; i < 512; ++i) {
                uint32_t idx = (uint32_t)b->play_pos;
                if (idx >= total_frames) {
                    if (b->loop) {
                        b->play_pos = fmod(b->play_pos, (double)total_frames);
                        idx = (uint32_t)b->play_pos;
                    } else {
                        b->playing = 0;
                        b->play_pos = 0.0;
                        break;
                    }
                }
                float sl = 0.0f, sr = 0.0f;
                const uint8_t *p = b->pcm + idx * fb;
                if (b->bits == 16) {
                    int16_t s0;
                    memcpy(&s0, p, 2);
                    sl = s0 / 32768.0f;
                    if (b->channels >= 2) {
                        int16_t s1;
                        memcpy(&s1, p + 2, 2);
                        sr = s1 / 32768.0f;
                    } else {
                        sr = sl;
                    }
                } else {
                    sl = ((int)p[0] - 128) / 128.0f;
                    sr = (b->channels >= 2) ? (((int)p[1] - 128) / 128.0f) : sl;
                }
                mix[i * 2 + 0] += sl * b->gain_l;
                mix[i * 2 + 1] += sr * b->gain_r;
                b->play_pos += step;
            }
        }
        scePthreadMutexUnlock(&g_audio_mutex);

        for (int i = 0; i < 512 * 2; ++i) {
            float v = mix[i] * 0.65f;
            if (v > 1.0f) v = 1.0f;
            if (v < -1.0f) v = -1.0f;
            out[i] = (int16_t)(v * 32767.0f);
        }
        if (sceAudioOutOutput(g_audio_port, out) < 0) break;
    }
    return NULL;
}

static void ps4_audio_init(void) {
    extern void ps4_trace(const char *msg);
    char msg[128];
    int rc = sceAudioOutInit();
    if (rc < 0 && (unsigned)rc != ORBIS_AUDIO_OUT_ERROR_ALREADY_INIT) {
        snprintf(msg, sizeof(msg), "  [audio-ERR] sceAudioOutInit=0x%x", rc);
        ps4_trace(msg);
        return;
    }
    g_audio_port = sceAudioOutOpen(0xFF, ORBIS_AUDIO_OUT_PORT_TYPE_MAIN, 0, 512, 48000,
                                   ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
    if (g_audio_port < 0 && g_user_id >= 0) {
        g_audio_port = sceAudioOutOpen(g_user_id, ORBIS_AUDIO_OUT_PORT_TYPE_MAIN, 0, 512, 48000,
                                       ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
    }
    if (g_audio_port < 0) {
        snprintf(msg, sizeof(msg), "  [audio-ERR] sceAudioOutOpen=0x%x", g_audio_port);
        ps4_trace(msg);
        return;
    }
    int32_t vols[2] = { 32768, 32768 };
    sceAudioOutSetVolume(g_audio_port, 3, vols);
    if (scePthreadMutexInit(&g_audio_mutex, NULL, "recomp_audio") != 0) {
        sceAudioOutClose(g_audio_port);
        g_audio_port = -1;
        return;
    }
    g_audio_stop = 0;
    if (scePthreadCreate(&g_audio_thread, NULL, ps4_audio_thread_fn, NULL, "recomp_audio") == 0) {
        g_audio_running = 1;
        snprintf(msg, sizeof(msg), "  [audio] OK port=%d (48kHz stereo, vol=0dB)", g_audio_port);
        ps4_trace(msg);
    }
}

/* --------------------------------------------------------------------------
 * Lifecycle
 * -------------------------------------------------------------------------- */
int hal_init(int width, int height, const char *title, int headless, const char *screenshot_path, int max_frames) {
    (void)title; (void)headless; (void)screenshot_path;
    g_width = width > 0 ? width : 640;
    g_height = height > 0 ? height : 480;
    g_max_frames = max_frames;

    extern void ps4_trace(const char *msg);
    ps4_trace("  [hal] sceUserServiceInitialize");
    sceUserServiceInitialize(NULL);
    if (sceUserServiceGetInitialUser(&g_user_id) == 0) {
        ps4_trace("  [hal] scePadInit");
        if (scePadInit() == 0) {
            g_pad_handle = scePadOpen(g_user_id, ORBIS_PAD_PORT_TYPE_STANDARD, 0, NULL);
            if (g_pad_handle < 0) {
                g_pad_handle = scePadGetHandle(g_user_id, ORBIS_PAD_PORT_TYPE_STANDARD, 0);
            }
        }
        ps4_trace("  [hal] ps4_audio_init");
        ps4_audio_init();
    }

    ps4_trace("  [hal] ps4_video_init");
    if (ps4_video_init() != 0) {
        return -1;
    }
    sceSystemServiceHideSplashScreen();
    return 0;
}

void hal_shutdown(void) {
    if (g_audio_running) {
        scePthreadMutexLock(&g_audio_mutex);
        g_audio_stop = 1;
        scePthreadMutexUnlock(&g_audio_mutex);
        scePthreadJoin(g_audio_thread, NULL);
        sceAudioOutOutput(g_audio_port, NULL);
        sceAudioOutClose(g_audio_port);
        scePthreadMutexDestroy(&g_audio_mutex);
        g_audio_running = 0;
        g_audio_port = -1;
    }
    if (g_pad_handle >= 0) {
        scePadClose(g_pad_handle);
        g_pad_handle = -1;
    }
    ps4_video_shutdown();
}

/* --------------------------------------------------------------------------
 * Input polling (DualShock 4 -> StarCraft Virtual Mouse + Hotkeys)
 * -------------------------------------------------------------------------- */
static void edge_vk_char(uint32_t prev, uint32_t curr, uint32_t mask, uint32_t vk, uint32_t ch) {
    int p = (prev & mask) != 0;
    int c = (curr & mask) != 0;
    if (c != p) {
        push_win32_key(vk, c);
        if (c && ch) recomp_post_win32_msg(0, 0x0102u, ch, 1u);
    }
}

static void pump_ovl_typed_text(void) {
    if (g_ovl_type_pos >= g_ovl_type_len) return;
    if (g_ovl_type_delay > 0) {
        g_ovl_type_delay--;
        return;
    }
    char c = g_ovl_type_buf[g_ovl_type_pos++];
    g_ovl_type_delay = 1;
    if (c == 0x1B) {
        recomp_post_win32_msg(0, 0x0100u, 0x1Bu, 1u);
        recomp_post_win32_msg(0, 0x0101u, 0x1Bu, 0xC0000001u);
    } else if (c == '\n') {
        recomp_post_win32_msg(0, 0x0100u, 0x0Du, 1u);
        recomp_post_win32_msg(0, 0x0102u, 0x0Du, 1u);
        recomp_post_win32_msg(0, 0x0101u, 0x0Du, 0xC0000001u);
    } else if (c == '\b') {
        recomp_post_win32_msg(0, 0x0100u, 0x08u, 1u);
        recomp_post_win32_msg(0, 0x0102u, 0x08u, 1u);
        recomp_post_win32_msg(0, 0x0101u, 0x08u, 0xC0000001u);
    } else {
        uint32_t vk = (uint32_t)(unsigned char)c;
        if (c >= 'a' && c <= 'z') vk = (uint32_t)(c - 'a' + 'A');
        recomp_post_win32_msg(0, 0x0100u, vk, 1u);
        recomp_post_win32_msg(0, 0x0102u, (uint32_t)(unsigned char)c, 1u);
        recomp_post_win32_msg(0, 0x0101u, vk, 0xC0000001u);
    }
}

static void fill_hal_input_state(HalInput *out, int dx, int dy) {
    if (!out) return;
    out->mouse_dx = dx;
    out->mouse_dy = dy;
    out->mouse_btn[0] = g_vk_down[0x01] ? 0x80u : 0u;
    out->mouse_btn[1] = g_vk_down[0x02] ? 0x80u : 0u;
    if (g_vk_down[0x1B]) out->keys[0x01] = 0x80u; /* DIK_ESCAPE (Options) */
    if (g_vk_down[0x0D]) out->keys[0x1C] = 0x80u; /* DIK_RETURN (Touchpad) */
    if (g_vk_down[0x20]) out->keys[0x39] = 0x80u; /* DIK_SPACE (Triangle: Center Heart) */
    if (g_vk_down[0x25]) out->keys[0xCB] = 0x80u; /* DIK_LEFT (Right Stick) */
    if (g_vk_down[0x26]) out->keys[0xC8] = 0x80u; /* DIK_UP (Right Stick) */
    if (g_vk_down[0x27]) out->keys[0xCD] = 0x80u; /* DIK_RIGHT (Right Stick) */
    if (g_vk_down[0x28]) out->keys[0xD0] = 0x80u; /* DIK_DOWN (Right Stick) */
    if (g_vk_down[0x24]) out->keys[0xC7] = 0x80u; /* DIK_HOME: DK2 Zoom In (D-Pad Up) */
    if (g_vk_down[0x23]) out->keys[0xCF] = 0x80u; /* DIK_END: DK2 Zoom Out (D-Pad Down) */
    if (g_vk_down[0x2E]) out->keys[0xD3] = 0x80u; /* DIK_DELETE: DK2 Rotate Left (L1 / D-Pad Left) */
    if (g_vk_down[0x21]) out->keys[0xC9] = 0x80u; /* DIK_PRIOR (PgUp): Depth Up (L1) */
    if (g_vk_down[0x22]) out->keys[0xD1] = 0x80u; /* DIK_NEXT  (PgDn): Depth Down (R1) */
    if (g_vk_down['H'])  out->keys[0x23] = 0x80u; /* DIK_H: Zoom to Dungeon Heart (Square) */
    if (g_vk_down[0x70]) out->keys[0x3B] = 0x80u; /* DIK_F1: Reset Camera Isometric (Triangle) */
    if (g_vk_down[0x10]) out->keys[0x2A] = 0x80u; /* DIK_LSHIFT (R2) */
    if (g_vk_down[0x11]) out->keys[0x1D] = 0x80u; /* DIK_LCONTROL (L2) */
}

/* Analog stick potentiometer glitch filter (ported from Atlantis_JVP_PS4/ps4/pad.c):
 * Suppresses worn DualShock 4 potentiometer dropouts that jump from one direction
 * to the opposite (or briefly dip through center into the opposite direction).
 * Normal reversals resting in deadzone >= 40 ms are instant; direct jumps require
 * 90 ms of sustained opposite input across distinct pad reports. */
static int ps4_axis_deadzone(int raw) {
    int value = raw - 128;
    if (abs(value) < 24) return 0;
    return value > 0 ? (value - 23) : (value + 23);
}

typedef struct Ps4StickAxis {
    int      accepted;
    int      pending;
    uint64_t timestamp;
    uint32_t pending_since;
    uint32_t zero_since;
} Ps4StickAxis;

static Ps4StickAxis g_stick_lx, g_stick_ly, g_stick_rx, g_stick_ry;

static int ps4_filter_axis(Ps4StickAxis *state, int raw, uint64_t timestamp, uint32_t now) {
    int value = ps4_axis_deadzone(raw);
    if (value == 0) {
        state->pending = 0;
        state->pending_since = 0;
        if (!state->zero_since) state->zero_since = now;
        if ((uint32_t)(now - state->zero_since) >= 40u) state->accepted = 0;
        return 0;
    }
    state->zero_since = 0;
    if (abs(state->accepted) >= 15 && ((value > 0) != (state->accepted > 0))) {
        int sign = (value > 0) ? 1 : -1;
        if (state->pending != sign) {
            state->pending = sign;
            state->timestamp = timestamp;
            state->pending_since = now;
            return 0;
        }
        if (state->timestamp == timestamp || (uint32_t)(now - state->pending_since) < 90u) {
            return 0;
        }
    }
    state->pending = 0;
    state->accepted = value;
    return value;
}

static int g_pending_di_dx = 0;
static int g_pending_di_dy = 0;

void hal_poll_input(HalInput *out) {
    if (out) memset(out, 0, sizeof(*out));

    uint32_t now = hal_get_time_ms();
    uint32_t dt_ms = (g_last_poll_ms > 0 && now >= g_last_poll_ms) ? (now - g_last_poll_ms) : 16u;
    if (dt_ms < 8u) {
        if (out && !g_ovl_open && !g_ovl_kbd_open) {
            fill_hal_input_state(out, g_pending_di_dx, g_pending_di_dy);
            g_pending_di_dx = 0;
            g_pending_di_dy = 0;
        }
        return;
    }
    if (dt_ms > 50u) dt_ms = 50u;
    g_last_poll_ms = now;

    OrbisPadData pad;
    memset(&pad, 0, sizeof(pad));
    int ok = (g_pad_handle >= 0 && scePadReadState(g_pad_handle, &pad) >= 0 && pad.connected);
    uint32_t b = ok ? pad.buttons : 0u;

    ovl_handle_input(g_prev_buttons, b,
                     ORBIS_PAD_BUTTON_L3, ORBIS_PAD_BUTTON_R3,
                     ORBIS_PAD_BUTTON_UP, ORBIS_PAD_BUTTON_DOWN,
                     ORBIS_PAD_BUTTON_LEFT, ORBIS_PAD_BUTTON_RIGHT,
                     ORBIS_PAD_BUTTON_CROSS, ORBIS_PAD_BUTTON_CIRCLE,
                     ORBIS_PAD_BUTTON_SQUARE, ORBIS_PAD_BUTTON_TRIANGLE,
                     ORBIS_PAD_BUTTON_OPTIONS);

    pump_ovl_typed_text();

    /* Ensure pending fade-in frames (e.g. briefing intro text/planet) and
     * the L3+R3 menu / Virtual Keyboard always redraw at 60Hz even when the
     * game is idle waiting for user input! */
    if ((g_fb_dirty || g_ovl_open || g_ovl_kbd_open) && (now - g_last_present_ms) >= 16u) {
        hal_present();
    }

    if (g_ovl_open || g_ovl_kbd_open) {
        g_prev_buttons = b;
        return;
    }

    int l2_held = ok && ((b & ORBIS_PAD_BUTTON_L2) || pad.analogButtons.l2 > 80);
    int r2_held = ok && ((b & ORBIS_PAD_BUTTON_R2) || pad.analogButtons.r2 > 80);
    uint32_t prev_r2 = (g_vk_down[0x10] != 0);
    if ((uint32_t)r2_held != prev_r2) {
        push_win32_key(0x10u, r2_held);
    }
    if (r2_held) g_mouse_mk |= 0x0004u; else g_mouse_mk &= ~0x0004u;

    /* Right Stick (filtered) -> Virtual Mouse Cursor + DirectInput relative deltas */
    static float g_sub_dx = 0.0f, g_sub_dy = 0.0f;
    int dx = 0, dy = 0;
    if (!ok) {
        memset(&g_stick_lx, 0, sizeof(g_stick_lx));
        memset(&g_stick_ly, 0, sizeof(g_stick_ly));
        memset(&g_stick_rx, 0, sizeof(g_stick_rx));
        memset(&g_stick_ry, 0, sizeof(g_stick_ry));
    }
    if (ok) {
        int rx = ps4_filter_axis(&g_stick_rx, pad.rightStick.x, pad.timestamp, now);
        int ry = ps4_filter_axis(&g_stick_ry, pad.rightStick.y, pad.timestamp, now);
        float fx = 0.0f, fy = 0.0f;
        if (rx != 0) {
            float n = (float)abs(rx) / 105.0f;
            if (n > 1.0f) n = 1.0f;
            fx = (rx < 0 ? -1.0f : 1.0f) * (0.35f * n + 0.65f * n * n);
        }
        if (ry != 0) {
            float n = (float)abs(ry) / 105.0f;
            if (n > 1.0f) n = 1.0f;
            fy = (ry < 0 ? -1.0f : 1.0f) * (0.35f * n + 0.65f * n * n);
        }
        if (fx != 0.0f || fy != 0.0f) {
            static const float speed_tbl[3] = { 0.65f, 1.00f, 1.45f };
            float res_scale = (g_width > 0) ? ((float)g_width / 640.0f) : 1.0f;
            float spd = 8.0f * res_scale * speed_tbl[g_ovl_cursor_speed % 3] * (l2_held ? 0.35f : 1.0f) * ((float)dt_ms / 16.67f);
            float mx = fx * spd;
            float my = fy * spd;
            g_sub_dx += mx;
            g_sub_dy += my;
            dx = (int)g_sub_dx;
            dy = (int)g_sub_dy;
            g_sub_dx -= (float)dx;
            g_sub_dy -= (float)dy;

            g_cursor_x += mx;
            g_cursor_y += my;
            if (g_cursor_x < 0.0f) g_cursor_x = 0.0f;
            if (g_cursor_x > (float)(g_width - 1)) g_cursor_x = (float)(g_width - 1);
            if (g_cursor_y < 0.0f) g_cursor_y = 0.0f;
            if (g_cursor_y > (float)(g_height - 1)) g_cursor_y = (float)(g_height - 1);
            int nx = (int)(g_cursor_x + 0.5f);
            int ny = (int)(g_cursor_y + 0.5f);
            if (nx != g_mouse_x || ny != g_mouse_y) {
                g_mouse_x = nx;
                g_mouse_y = ny;
                uint32_t lp = ((uint32_t)(g_mouse_y & 0xFFFF) << 16) | (uint32_t)(g_mouse_x & 0xFFFF);
                recomp_post_win32_msg(0, 0x0200u, g_mouse_mk, lp);
            }
        }
    }

    uint32_t lp = ((uint32_t)(g_mouse_y & 0xFFFF) << 16) | (uint32_t)(g_mouse_x & 0xFFFF);

    /* Cross -> Left Mouse Button */
    int prev_x = (g_prev_buttons & ORBIS_PAD_BUTTON_CROSS) != 0;
    int curr_x = (b & ORBIS_PAD_BUTTON_CROSS) != 0;
    if (curr_x != prev_x) {
        g_vk_down[0x01] = curr_x ? 1u : 0u;
        if (curr_x) g_mouse_mk |= 0x0001u; else g_mouse_mk &= ~0x0001u;
        uint32_t msg = curr_x ? 0x0201u : 0x0202u;
        if (curr_x && g_last_lclick_ms > 0 && (now - g_last_lclick_ms) < 320u) {
            msg = 0x0203u;
            g_last_lclick_ms = 0;
        } else if (curr_x) {
            g_last_lclick_ms = now;
        }
        recomp_post_win32_msg(0, msg, g_mouse_mk, lp);
    }

    /* Circle -> Right Mouse Button */
    int prev_o = (g_prev_buttons & ORBIS_PAD_BUTTON_CIRCLE) != 0;
    int curr_o = (b & ORBIS_PAD_BUTTON_CIRCLE) != 0;
    if (curr_o != prev_o) {
        g_vk_down[0x02] = curr_o ? 1u : 0u;
        if (curr_o) g_mouse_mk |= 0x0002u; else g_mouse_mk &= ~0x0002u;
        recomp_post_win32_msg(0, curr_o ? 0x0204u : 0x0205u, g_mouse_mk, lp);
    }

    /* Left Stick (filtered) AND D-Pad -> Arrow Keys (Camera Pan while keeping cursor in place) */
    uint32_t dir_mask = 0;
    if (ok) {
        int lx = ps4_filter_axis(&g_stick_lx, pad.leftStick.x, pad.timestamp, now);
        int ly = ps4_filter_axis(&g_stick_ly, pad.leftStick.y, pad.timestamp, now);
        if (lx < -20 || (b & ORBIS_PAD_BUTTON_LEFT))  dir_mask |= 1u;
        if (ly < -20 || (b & ORBIS_PAD_BUTTON_UP))    dir_mask |= 2u;
        if (lx >  20 || (b & ORBIS_PAD_BUTTON_RIGHT)) dir_mask |= 4u;
        if (ly >  20 || (b & ORBIS_PAD_BUTTON_DOWN))  dir_mask |= 8u;
    }
    edge_vk_char(g_prev_dir_mask, dir_mask, 1u, 0x25u, 0);
    edge_vk_char(g_prev_dir_mask, dir_mask, 2u, 0x26u, 0);
    edge_vk_char(g_prev_dir_mask, dir_mask, 4u, 0x27u, 0);
    edge_vk_char(g_prev_dir_mask, dir_mask, 8u, 0x28u, 0);
    g_prev_dir_mask = dir_mask;

    /* L1 / R1 -> Depth Level Up / Down (PgUp / PgDn) */
    edge_vk_char(g_prev_buttons, b, ORBIS_PAD_BUTTON_L1, 0x21u, 0); /* VK_PRIOR (PgUp) */
    edge_vk_char(g_prev_buttons, b, ORBIS_PAD_BUTTON_R1, 0x22u, 0); /* VK_NEXT  (PgDn) */

    /* DK2 Hotkeys */
    edge_vk_char(g_prev_buttons, b, ORBIS_PAD_BUTTON_SQUARE,    'H',  'h');
    edge_vk_char(g_prev_buttons, b, ORBIS_PAD_BUTTON_TRIANGLE,  0x70, 0);
    edge_vk_char(g_prev_buttons, b, ORBIS_PAD_BUTTON_OPTIONS,   0x1B, 0x1B);
    edge_vk_char(g_prev_buttons, b, ORBIS_PAD_BUTTON_TOUCH_PAD, 0x0D, 0x0D);
    {
        uint32_t prev_l2 = (g_vk_down[0x11] != 0);
        if ((uint32_t)l2_held != prev_l2) push_win32_key(0x11u, l2_held);
    }

    g_prev_buttons = b;
    g_pending_di_dx += dx;
    g_pending_di_dy += dy;
    if (out) {
        fill_hal_input_state(out, g_pending_di_dx, g_pending_di_dy);
        g_pending_di_dx = 0;
        g_pending_di_dy = 0;
    }
}

/* --------------------------------------------------------------------------
 * Textures & 2D Rendering (fast CPU buffer -> 1080p sceVideoOut)
 * -------------------------------------------------------------------------- */
uint32_t hal_alloc_texture_id(void) { return g_next_tex_id++; }
void hal_free_texture_id(uint32_t tex_id) { (void)tex_id; }

static uint32_t s_rgb565_bgra_lut[65536];
static int      s_rgb565_bgra_inited = 0;

void hal_upload_indexed8(int width, int height, const uint8_t *src, int pitch_bytes, const uint32_t *pal_bgra) {
    if (!src || !pal_bgra || width < 320 || height < 200 || pitch_bytes < width) return;
    if (g_fb_mutex_inited) scePthreadMutexLock(&g_fb_mutex);
    if (width != g_fb_w || height != g_fb_h || !g_fb) {
        uint32_t *nb = (uint32_t *)realloc(g_fb, (size_t)width * (size_t)height * 4u);
        if (!nb) {
            if (g_fb_mutex_inited) scePthreadMutexUnlock(&g_fb_mutex);
            return;
        }
        g_fb = nb;
        g_fb_w = width;
        g_fb_h = height;
        rebuild_scale_luts(width, height);
    }
    for (int y = 0; y < height; ++y) {
        const uint8_t *srow = src + (size_t)y * (size_t)pitch_bytes;
        uint32_t *drow = g_fb + (size_t)y * (size_t)width;
        int x = 0;
        for (; x + 4 <= width; x += 4) {
            drow[x + 0] = pal_bgra[srow[x + 0]];
            drow[x + 1] = pal_bgra[srow[x + 1]];
            drow[x + 2] = pal_bgra[srow[x + 2]];
            drow[x + 3] = pal_bgra[srow[x + 3]];
        }
        for (; x < width; ++x) {
            drow[x] = pal_bgra[srow[x]];
        }
    }
    g_fb_dirty = 1;
    if (g_fb_mutex_inited) scePthreadMutexUnlock(&g_fb_mutex);
}

void hal_upload_rgb565(int width, int height, const uint8_t *src, int pitch_bytes) {
    if (!src || width < 320 || height < 200 || pitch_bytes < width * 2) return;
    if (!s_rgb565_bgra_inited) {
        for (uint32_t p = 0; p < 65536u; ++p) {
            uint32_t r = ((p >> 11) & 0x1Fu) * 255u / 31u;
            uint32_t g = ((p >> 5) & 0x3Fu) * 255u / 63u;
            uint32_t b = (p & 0x1Fu) * 255u / 31u;
            s_rgb565_bgra_lut[p] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
        s_rgb565_bgra_inited = 1;
    }
    if (g_fb_mutex_inited) scePthreadMutexLock(&g_fb_mutex);
    if (width != g_fb_w || height != g_fb_h || !g_fb) {
        uint32_t *nb = (uint32_t *)realloc(g_fb, (size_t)width * (size_t)height * 4u);
        if (!nb) {
            if (g_fb_mutex_inited) scePthreadMutexUnlock(&g_fb_mutex);
            return;
        }
        g_fb = nb;
        g_fb_w = width;
        g_fb_h = height;
        rebuild_scale_luts(width, height);
    }
    for (int y = 0; y < height; ++y) {
        const uint16_t *srow = (const uint16_t *)(src + (size_t)y * (size_t)pitch_bytes);
        uint32_t *drow = g_fb + (size_t)y * (size_t)width;
        for (int x = 0; x < width; ++x) {
            drow[x] = s_rgb565_bgra_lut[srow[x]];
        }
    }
    g_fb_dirty = 1;
    if (g_fb_mutex_inited) scePthreadMutexUnlock(&g_fb_mutex);
}

void hal_upload_texture(uint32_t tex_id, int width, int height, const uint8_t *rgba8) {
    (void)tex_id;
    if (!rgba8 || width < 320 || height < 200) return;
    if (g_fb_mutex_inited) scePthreadMutexLock(&g_fb_mutex);
    if (width != g_fb_w || height != g_fb_h || !g_fb) {
        uint32_t *nb = (uint32_t *)realloc(g_fb, (size_t)width * (size_t)height * 4u);
        if (!nb) {
            if (g_fb_mutex_inited) scePthreadMutexUnlock(&g_fb_mutex);
            return;
        }
        g_fb = nb;
        g_fb_w = width;
        g_fb_h = height;
        rebuild_scale_luts(width, height);
    }
    /* Convert RGBA8888 -> 0xFFRRGGBB (B8G8R8A8_SRGB little-endian) */
    const size_t n = (size_t)width * (size_t)height;
    const uint32_t *src = (const uint32_t *)rgba8;
    uint32_t *dst = g_fb;
    for (size_t i = 0; i < n; ++i) {
        uint32_t p = src[i]; /* 0xAABBGGRR in LE */
        uint32_t r = p & 0xFFu;
        uint32_t g = (p >> 8) & 0xFFu;
        uint32_t b = (p >> 16) & 0xFFu;
        dst[i] = 0xFF000000u | (r << 16) | (g << 8) | b;
    }
    g_fb_dirty = 1;
    if (g_fb_mutex_inited) scePthreadMutexUnlock(&g_fb_mutex);
}

void hal_clear(uint32_t flags, uint32_t argb, float z) { (void)flags; (void)argb; (void)z; }
void hal_set_viewport(int x, int y, int w, int h) { (void)x; (void)y; if (w > 0 && h > 0) { g_width = w; g_height = h; } }
void hal_set_texture(int stage, uint32_t tex_id) { (void)stage; (void)tex_id; }
void hal_set_render_state(uint32_t state, uint32_t value) { (void)state; (void)value; }
void hal_set_texture_stage_state(int stage, uint32_t type, uint32_t value) { (void)stage; (void)type; (void)value; }
void hal_draw_tlverts(uint32_t prim_type, const HalVertex *verts, uint32_t vcount,
                      const uint16_t *indices, uint32_t icount) {
    (void)prim_type; (void)verts; (void)vcount; (void)indices; (void)icount;
}
void hal_draw_backbuffer_2d(uint32_t tex_id) { (void)tex_id; }

static void ovl_draw_rect_1080p(float x0, float y0, float x1, float y1, float r, float g, float b, float a) {
    if (!g_cur_scanout) return;
    int px0 = (int)((x0 * 0.5f + 0.5f) * (float)VO_WIDTH);
    int py0 = (int)((y0 * 0.5f + 0.5f) * (float)VO_HEIGHT);
    int px1 = (int)((x1 * 0.5f + 0.5f) * (float)VO_WIDTH);
    int py1 = (int)((y1 * 0.5f + 0.5f) * (float)VO_HEIGHT);
    if (px0 < 0) px0 = 0; if (px1 > VO_WIDTH) px1 = VO_WIDTH;
    if (py0 < 0) py0 = 0; if (py1 > VO_HEIGHT) py1 = VO_HEIGHT;
    if (px0 >= px1 || py0 >= py1) return;

    uint32_t cr = (uint32_t)(r * 255.0f); if (cr > 255u) cr = 255u;
    uint32_t cg = (uint32_t)(g * 255.0f); if (cg > 255u) cg = 255u;
    uint32_t cb = (uint32_t)(b * 255.0f); if (cb > 255u) cb = 255u;
    uint32_t col = 0xFF000000u | (cr << 16) | (cg << 8) | cb;
    (void)a;
    for (int y = py0; y < py1; ++y) {
        uint32_t *row = g_cur_scanout + (size_t)y * VO_WIDTH;
        for (int x = px0; x < px1; ++x) row[x] = col;
    }
}

int hal_present(void) {
    static int s_in_present = 0;
    if (s_in_present || g_vo_handle < 0 || !g_fb) return 0;

    /* Throttle to ~60 Hz so dirty-rect Unlock() bursts never stall on VSync */
    uint32_t now = hal_get_time_ms();
    if (g_frame_count > 0 && (now - g_last_present_ms) < 15u) {
        return 0;
    }
    s_in_present = 1;
    g_last_present_ms = now;
    g_frame_count++;
    if (g_frame_count == 1) {
        extern void ps4_trace(const char *msg);
        ps4_trace("[8] first hal_present() submitting 1080p VideoOut frame");
    }

    int idx = (int)(g_vo_flips % VO_BUFFERS);
    if (g_vo_flips >= VO_BUFFERS) {
        OrbisVideoOutFlipStatus status;
        for (;;) {
            if (sceVideoOutGetFlipStatus(g_vo_handle, &status) < 0) break;
            if (status.flipArg >= g_vo_flips - VO_BUFFERS + 2) break;
            OrbisKernelEvent ev;
            OrbisKernelUseconds timeout = 100000;
            int n = 0;
            if (sceKernelWaitEqueue(g_vo_queue, &ev, 1, &n, &timeout) < 0) break;
        }
    }

    uint32_t *dst_base = g_vo_scanout[idx];

    if (g_fb_mutex_inited) scePthreadMutexLock(&g_fb_mutex);
    const int sw = g_fb_w;
    const int sh = g_fb_h;
    /* Auto-widescreen when the game framebuffer itself is wider than 4:3 (e.g. 1280x720) */
    int use_43 = (sw > 0 && sh > 0 && (sw * 3 > sh * 4)) ? 0 : g_ovl_aspect_43;
    if (g_vo_last_aspect != use_43) {
        for (int i = 0; i < VO_BUFFERS; ++i) {
            memset(g_vo_scanout[i], 0, (size_t)VO_WIDTH * VO_HEIGHT * 4u);
        }
        g_vo_last_aspect = use_43;
    }
    if (g_fb && sw > 0 && sh > 0) {
        if (!use_43 && sw == 1280 && sh == 720) {
            /* Ultra-fast exact 3:2 unrolled 720p -> 1080p scaler using L1-cached
             * line_buf (write-only to WC VideoOut scanout memory!) */
            uint32_t line0[VO_WIDTH];
            uint32_t line1[VO_WIDTH];
            for (int sy = 0; sy < 720; sy += 2) {
                int dy = (sy >> 1) * 3;
                const uint32_t *s0 = g_fb + (size_t)sy * 1280u;
                const uint32_t *s1 = s0 + 1280u;
                uint32_t *d0 = dst_base + (size_t)dy * VO_WIDTH;
                uint32_t *d1 = d0 + VO_WIDTH;
                uint32_t *d2 = d1 + VO_WIDTH;
                for (int sx = 0, dx = 0; sx < 1280; sx += 2, dx += 3) {
                    uint32_t a = s0[sx], b = s0[sx + 1];
                    line0[dx] = a; line0[dx + 1] = a; line0[dx + 2] = b;
                    uint32_t c = s1[sx], d = s1[sx + 1];
                    line1[dx] = c; line1[dx + 1] = c; line1[dx + 2] = d;
                }
                memcpy(d0, line0, (size_t)VO_WIDTH * 4u);
                memcpy(d1, line0, (size_t)VO_WIDTH * 4u);
                memcpy(d2, line1, (size_t)VO_WIDTH * 4u);
            }
        } else if (use_43) {
            /* Crisp 4:3 pillarbox: 1440x1080 centered at x=240..1680.
             * CRITICAL on PS4: VideoOut scanout memory is Write-Combining (WC),
             * so NEVER read back from dst_base! Scale into L1-cached line_buf and
             * do strictly write-only sequential memcpy into dst_base. */
            uint32_t line_buf[1440];
            int prev_sy = -1;
            for (int y = 0; y < VO_HEIGHT; ++y) {
                int sy = g_lut_y[y];
                uint32_t *drow = dst_base + (size_t)y * VO_WIDTH + 240;
                if (sy != prev_sy) {
                    const uint32_t *srow = g_fb + (size_t)sy * (size_t)sw;
                    if (sw == 800) {
                        /* Exact 9:5 unrolled 800 -> 1440 horizontal scale in L1 cache */
                        for (int sx = 0, dx = 0; sx < 800; sx += 5, dx += 9) {
                            uint32_t p0 = srow[sx + 0];
                            uint32_t p1 = srow[sx + 1];
                            uint32_t p2 = srow[sx + 2];
                            uint32_t p3 = srow[sx + 3];
                            uint32_t p4 = srow[sx + 4];
                            line_buf[dx + 0] = p0;
                            line_buf[dx + 1] = p0;
                            line_buf[dx + 2] = p1;
                            line_buf[dx + 3] = p1;
                            line_buf[dx + 4] = p2;
                            line_buf[dx + 5] = p3;
                            line_buf[dx + 6] = p3;
                            line_buf[dx + 7] = p4;
                            line_buf[dx + 8] = p4;
                        }
                    } else {
                        for (int x = 0; x < 1440; ++x) {
                            line_buf[x] = srow[g_lut_x43[x]];
                        }
                    }
                    prev_sy = sy;
                }
                memcpy(drow, line_buf, 1440u * 4u);
            }
        } else {
            /* 16:9 widescreen: 1920x1080 (L1-cached line_buf, write-only to WC scanout) */
            uint32_t line_buf[VO_WIDTH];
            int prev_sy = -1;
            for (int y = 0; y < VO_HEIGHT; ++y) {
                int sy = g_lut_y[y];
                uint32_t *drow = dst_base + (size_t)y * VO_WIDTH;
                if (sy != prev_sy) {
                    const uint32_t *srow = g_fb + (size_t)sy * (size_t)sw;
                    for (int x = 0; x < VO_WIDTH; ++x) {
                        line_buf[x] = srow[g_lut_x169[x]];
                    }
                    prev_sy = sy;
                }
                memcpy(drow, line_buf, (size_t)VO_WIDTH * 4u);
            }
        }
    }
    if (g_fb_mutex_inited) scePthreadMutexUnlock(&g_fb_mutex);

    if (g_ovl_open || g_ovl_kbd_open) {
        g_cur_scanout = dst_base;
        ovl_render_menu(ovl_draw_rect_1080p);
        g_cur_scanout = NULL;
    }

    sceVideoOutSubmitFlip(g_vo_handle, idx, ORBIS_VIDEO_OUT_FLIP_VSYNC, g_vo_flips + 1);
    g_vo_flips++;
    g_fb_dirty = 0;

    s_in_present = 0;
    { extern void recomp_di_pump_from_main_thread(void); recomp_di_pump_from_main_thread(); }
    if (g_max_frames > 0 && g_frame_count >= g_max_frames) return 1;
    return 0;
}

/* --------------------------------------------------------------------------
 * Audio API
 * -------------------------------------------------------------------------- */
uint32_t hal_audio_create_buffer(uint32_t sample_rate, uint32_t channels, uint32_t bits_per_sample) {
    if (g_audio_running) scePthreadMutexLock(&g_audio_mutex);
    uint32_t id = 0;
    for (uint32_t i = 1; i < MAX_AUDIO_BUFS; ++i) {
        if (!g_abufs[i].used) {
            HalAudioBuf *b = &g_abufs[i];
            memset(b, 0, sizeof(*b));
            b->used = 1;
            b->sample_rate = sample_rate ? sample_rate : 22050u;
            b->channels = (channels == 2u) ? 2u : 1u;
            b->bits = (bits_per_sample == 8u) ? 8u : 16u;
            b->vol_linear = 1.0f;
            b->pan_norm = 0.0f;
            update_gains(b);
            id = i;
            break;
        }
    }
    if (g_audio_running) scePthreadMutexUnlock(&g_audio_mutex);
    return id;
}

void hal_audio_upload_pcm(uint32_t buf_id, const uint8_t *data, uint32_t bytes) {
    if (buf_id == 0 || buf_id >= MAX_AUDIO_BUFS || !data || bytes == 0) return;
    if (g_audio_running) scePthreadMutexLock(&g_audio_mutex);
    HalAudioBuf *b = &g_abufs[buf_id];
    if (b->used) {
        uint8_t *copy = (uint8_t *)realloc(b->pcm, bytes);
        if (copy) {
            memcpy(copy, data, bytes);
            b->pcm = copy;
            b->pcm_bytes = bytes;
        }
    }
    if (g_audio_running) scePthreadMutexUnlock(&g_audio_mutex);
}

void hal_audio_queue_pcm(uint32_t buf_id, const uint8_t *data, uint32_t bytes) {
    if (buf_id == 0 || buf_id >= MAX_AUDIO_BUFS || !data || bytes == 0) return;
    if (g_audio_running) scePthreadMutexLock(&g_audio_mutex);
    HalAudioBuf *b = &g_abufs[buf_id];
    if (b->used) {
        uint32_t fb = (b->bits / 8u) * b->channels;
        if (fb == 0) fb = 2u;
        uint32_t remain = 0;
        if (b->playing && b->pcm && b->pcm_bytes > 0) {
            uint32_t played_frames = (uint32_t)b->play_pos;
            uint32_t played_bytes = played_frames * fb;
            if (played_bytes > b->pcm_bytes) played_bytes = b->pcm_bytes;
            remain = b->pcm_bytes - played_bytes;
            if (remain > 0 && played_bytes > 0) {
                memmove(b->pcm, b->pcm + played_bytes, remain);
            }
            b->play_pos -= (double)played_frames;
            if (b->play_pos < 0.0) b->play_pos = 0.0;
        } else {
            b->play_pos = 0.0;
        }
        uint32_t new_total = remain + bytes;
        uint8_t *nb = (uint8_t *)realloc(b->pcm, new_total);
        if (nb) {
            memcpy(nb + remain, data, bytes);
            b->pcm = nb;
            b->pcm_bytes = new_total;
        }
    }
    if (g_audio_running) scePthreadMutexUnlock(&g_audio_mutex);
}

uint32_t hal_audio_queued_bytes(uint32_t buf_id) {
    if (buf_id == 0 || buf_id >= MAX_AUDIO_BUFS) return 0;
    if (g_audio_running) scePthreadMutexLock(&g_audio_mutex);
    HalAudioBuf *b = &g_abufs[buf_id];
    uint32_t rem = 0;
    if (b->used && b->playing && b->pcm) {
        uint32_t fb = (b->bits / 8u) * b->channels;
        if (fb == 0) fb = 2u;
        uint32_t played = (uint32_t)b->play_pos * fb;
        if (played < b->pcm_bytes) rem = b->pcm_bytes - played;
    }
    if (g_audio_running) scePthreadMutexUnlock(&g_audio_mutex);
    return rem;
}

void hal_audio_play(uint32_t buf_id, int loop) {
    if (buf_id == 0 || buf_id >= MAX_AUDIO_BUFS) return;
    if (g_audio_running) scePthreadMutexLock(&g_audio_mutex);
    HalAudioBuf *b = &g_abufs[buf_id];
    if (b->used) {
        b->loop = loop ? 1 : 0;
        b->playing = 1;
    }
    if (g_audio_running) scePthreadMutexUnlock(&g_audio_mutex);
}

void hal_audio_stop(uint32_t buf_id) {
    if (buf_id == 0 || buf_id >= MAX_AUDIO_BUFS) return;
    if (g_audio_running) scePthreadMutexLock(&g_audio_mutex);
    HalAudioBuf *b = &g_abufs[buf_id];
    if (b->used) b->playing = 0;
    if (g_audio_running) scePthreadMutexUnlock(&g_audio_mutex);
}

void hal_audio_set_volume(uint32_t buf_id, int32_t dsound_mb) {
    if (buf_id == 0 || buf_id >= MAX_AUDIO_BUFS) return;
    if (g_audio_running) scePthreadMutexLock(&g_audio_mutex);
    HalAudioBuf *b = &g_abufs[buf_id];
    if (b->used) {
        if (dsound_mb <= -10000) b->vol_linear = 0.0f;
        else if (dsound_mb >= 0) b->vol_linear = 1.0f;
        else b->vol_linear = powf(10.0f, (float)dsound_mb / 2000.0f);
        update_gains(b);
    }
    if (g_audio_running) scePthreadMutexUnlock(&g_audio_mutex);
}

void hal_audio_set_volume_linear(uint32_t buf_id, float vol) {
    if (buf_id == 0 || buf_id >= MAX_AUDIO_BUFS) return;
    if (g_audio_running) scePthreadMutexLock(&g_audio_mutex);
    HalAudioBuf *b = &g_abufs[buf_id];
    if (b->used) {
        if (vol < 0.0f) vol = 0.0f;
        if (vol > 1.0f) vol = 1.0f;
        b->vol_linear = vol;
        update_gains(b);
    }
    if (g_audio_running) scePthreadMutexUnlock(&g_audio_mutex);
}

void hal_audio_set_pan(uint32_t buf_id, int32_t dsound_pan) {
    if (buf_id == 0 || buf_id >= MAX_AUDIO_BUFS) return;
    if (g_audio_running) scePthreadMutexLock(&g_audio_mutex);
    HalAudioBuf *b = &g_abufs[buf_id];
    if (b->used) {
        float p = (float)dsound_pan / 10000.0f;
        if (p < -1.0f) p = -1.0f;
        if (p > 1.0f) p = 1.0f;
        b->pan_norm = p;
        update_gains(b);
    }
    if (g_audio_running) scePthreadMutexUnlock(&g_audio_mutex);
}

void hal_audio_set_frequency(uint32_t buf_id, uint32_t hz) {
    if (buf_id == 0 || buf_id >= MAX_AUDIO_BUFS || hz < 100u || hz > 192000u) return;
    if (g_audio_running) scePthreadMutexLock(&g_audio_mutex);
    HalAudioBuf *b = &g_abufs[buf_id];
    if (b->used) b->sample_rate = hz;
    if (g_audio_running) scePthreadMutexUnlock(&g_audio_mutex);
}

void hal_audio_set_play_pos(uint32_t buf_id, uint32_t byte_pos) {
    if (buf_id == 0 || buf_id >= MAX_AUDIO_BUFS) return;
    if (g_audio_running) scePthreadMutexLock(&g_audio_mutex);
    HalAudioBuf *b = &g_abufs[buf_id];
    if (b->used) {
        uint32_t fb = (b->bits / 8u) * b->channels;
        if (fb > 0) b->play_pos = (double)(byte_pos / fb);
    }
    if (g_audio_running) scePthreadMutexUnlock(&g_audio_mutex);
}

int hal_audio_is_playing(uint32_t buf_id) {
    if (buf_id == 0 || buf_id >= MAX_AUDIO_BUFS) return 0;
    return g_abufs[buf_id].used ? g_abufs[buf_id].playing : 0;
}

uint32_t hal_audio_get_play_pos(uint32_t buf_id) {
    if (buf_id == 0 || buf_id >= MAX_AUDIO_BUFS) return 0;
    HalAudioBuf *b = &g_abufs[buf_id];
    if (!b->used) return 0;
    uint32_t fb = (b->bits / 8u) * b->channels;
    return (uint32_t)b->play_pos * fb;
}

void hal_audio_destroy_buffer(uint32_t buf_id) {
    if (buf_id == 0 || buf_id >= MAX_AUDIO_BUFS) return;
    if (g_audio_running) scePthreadMutexLock(&g_audio_mutex);
    HalAudioBuf *b = &g_abufs[buf_id];
    if (b->used) {
        free(b->pcm);
        memset(b, 0, sizeof(*b));
    }
    if (g_audio_running) scePthreadMutexUnlock(&g_audio_mutex);
}
