/* Native Linux Wayland + Vulkan-ready HAL for Dark Messiah Static Recomp */
#include "recomp_hal.h"

#include <SDL2/SDL.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_AUDIO_BUFS 256

static SDL_Window *g_win = NULL;
static SDL_Renderer *g_ren = NULL;
static SDL_Texture *g_tex = NULL;
static SDL_GameController *g_pad = NULL;
static int g_tex_w = 0, g_tex_h = 0;
static char g_screenshot_path[512] = "";
static uint8_t g_pad_wasd[4] = {0}; /* W, A, S, D held by left stick */
static uint8_t g_pad_r2 = 0, g_pad_l2 = 0;

extern void recomp_post_win32_msg(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
static int g_width = 1280;
static int g_height = 720;
static int g_headless = 0;
static int g_max_frames = 0;
static int g_frame_count = 0;
static int g_quit = 0;

static int g_mouse_x = 640;
static int g_mouse_y = 360;
static int32_t g_mouse_dx = 0;
static int32_t g_mouse_dy = 0;
static uint8_t g_mouse_btn[4] = {0};
static uint8_t g_vk_state[256] = {0};
static uint8_t g_dik_state[256] = {0};

static uint32_t g_key_queue_vk[64];
static int      g_key_queue_dn[64];
static int      g_key_q_head = 0, g_key_q_tail = 0;

static void push_win32_key(uint32_t vk, int down) {
    if (vk < 256) g_vk_state[vk] = down ? 1 : 0;
    int next = (g_key_q_tail + 1) & 63;
    if (next != g_key_q_head) {
        g_key_queue_vk[g_key_q_tail] = vk;
        g_key_queue_dn[g_key_q_tail] = down;
        g_key_q_tail = next;
    }
}

static int g_mouse_locked = 0;

static void set_mouse_lock(int lock) {
    g_mouse_locked = lock ? 1 : 0;
    if (g_headless || !g_win) return;
    SDL_SetRelativeMouseMode(g_mouse_locked ? SDL_TRUE : SDL_FALSE);
    SDL_ShowCursor(g_mouse_locked ? SDL_DISABLE : SDL_ENABLE);
    SDL_SetWindowTitle(g_win, g_mouse_locked
        ? "Submarine Titans (Wayland) [Cursor Locked — R-Ctrl / F10 to release]"
        : "Submarine Titans (Wayland) [Click window to lock cursor]");
}

static uint8_t sdl_scancode_to_dik(SDL_Scancode sc) {
    switch (sc) {
        case SDL_SCANCODE_ESCAPE: return 0x01;
        case SDL_SCANCODE_1: return 0x02; case SDL_SCANCODE_2: return 0x03;
        case SDL_SCANCODE_3: return 0x04; case SDL_SCANCODE_4: return 0x05;
        case SDL_SCANCODE_5: return 0x06; case SDL_SCANCODE_6: return 0x07;
        case SDL_SCANCODE_7: return 0x08; case SDL_SCANCODE_8: return 0x09;
        case SDL_SCANCODE_9: return 0x0A; case SDL_SCANCODE_0: return 0x0B;
        case SDL_SCANCODE_MINUS: return 0x0C; case SDL_SCANCODE_EQUALS: return 0x0D;
        case SDL_SCANCODE_BACKSPACE: return 0x0E; case SDL_SCANCODE_TAB: return 0x0F;
        case SDL_SCANCODE_Q: return 0x10; case SDL_SCANCODE_W: return 0xC8; /* WASD -> Arrow keys */
        case SDL_SCANCODE_E: return 0x12; case SDL_SCANCODE_R: return 0x13;
        case SDL_SCANCODE_T: return 0x14; case SDL_SCANCODE_Y: return 0x15;
        case SDL_SCANCODE_U: return 0x16; case SDL_SCANCODE_I: return 0x17;
        case SDL_SCANCODE_O: return 0x18; case SDL_SCANCODE_P: return 0x19;
        case SDL_SCANCODE_RETURN: return 0x1C; case SDL_SCANCODE_LCTRL: return 0x1D;
        case SDL_SCANCODE_A: return 0xCB; case SDL_SCANCODE_S: return 0xD0;
        case SDL_SCANCODE_D: return 0xCD; case SDL_SCANCODE_F: return 0x21;
        case SDL_SCANCODE_G: return 0x22; case SDL_SCANCODE_H: return 0x23;
        case SDL_SCANCODE_J: return 0x24; case SDL_SCANCODE_K: return 0x25;
        case SDL_SCANCODE_L: return 0x26; case SDL_SCANCODE_LSHIFT: return 0x2A;
        case SDL_SCANCODE_Z: return 0x2C; case SDL_SCANCODE_X: return 0x2D;
        case SDL_SCANCODE_C: return 0x2E; case SDL_SCANCODE_V: return 0x2F;
        case SDL_SCANCODE_B: return 0x30; case SDL_SCANCODE_N: return 0x31;
        case SDL_SCANCODE_M: return 0x32; case SDL_SCANCODE_RSHIFT: return 0x36;
        case SDL_SCANCODE_LALT: return 0x38; case SDL_SCANCODE_SPACE: return 0x39;
        case SDL_SCANCODE_F1: return 0x3B; case SDL_SCANCODE_F2: return 0x3C;
        case SDL_SCANCODE_F3: return 0x3D; case SDL_SCANCODE_F4: return 0x3E;
        case SDL_SCANCODE_F5: return 0x3F; case SDL_SCANCODE_F6: return 0x40;
        case SDL_SCANCODE_F7: return 0x41; case SDL_SCANCODE_F8: return 0x42;
        case SDL_SCANCODE_F9: return 0x43; case SDL_SCANCODE_F10: return 0x44;
        case SDL_SCANCODE_F11: return 0x57; case SDL_SCANCODE_F12: return 0x58;
        case SDL_SCANCODE_HOME: return 0xC7; case SDL_SCANCODE_UP: return 0xC8;
        case SDL_SCANCODE_PAGEUP: return 0xC9; case SDL_SCANCODE_LEFT: return 0xCB;
        case SDL_SCANCODE_RIGHT: return 0xCD; case SDL_SCANCODE_END: return 0xCF;
        case SDL_SCANCODE_DOWN: return 0xD0; case SDL_SCANCODE_PAGEDOWN: return 0xD1;
        case SDL_SCANCODE_INSERT: return 0xD2; case SDL_SCANCODE_DELETE: return 0xD3;
        default: return 0;
    }
}

static uint32_t sdl_scancode_to_vk(SDL_Scancode sc) {
    /* Map WASD -> Arrow keys for RTS camera scrolling on Linux */
    if (sc == SDL_SCANCODE_W) return 0x26; /* VK_UP */
    if (sc == SDL_SCANCODE_A) return 0x25; /* VK_LEFT */
    if (sc == SDL_SCANCODE_S) return 0x28; /* VK_DOWN */
    if (sc == SDL_SCANCODE_D) return 0x27; /* VK_RIGHT */
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) return 'A' + (uint32_t)(sc - SDL_SCANCODE_A);
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9) return '1' + (uint32_t)(sc - SDL_SCANCODE_1);
    if (sc == SDL_SCANCODE_0) return '0';
    if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12) return 0x70u + (uint32_t)(sc - SDL_SCANCODE_F1);
    switch (sc) {
        case SDL_SCANCODE_RETURN:    return 0x0D;
        case SDL_SCANCODE_ESCAPE:    return 0x1B;
        case SDL_SCANCODE_BACKSPACE: return 0x08;
        case SDL_SCANCODE_TAB:       return 0x09;
        case SDL_SCANCODE_SPACE:     return 0x20;
        case SDL_SCANCODE_LSHIFT:
        case SDL_SCANCODE_RSHIFT:    return 0x10;
        case SDL_SCANCODE_LCTRL:
        case SDL_SCANCODE_RCTRL:     return 0x11;
        case SDL_SCANCODE_LALT:
        case SDL_SCANCODE_RALT:      return 0x12;
        case SDL_SCANCODE_LEFT:      return 0x25;
        case SDL_SCANCODE_UP:        return 0x26;
        case SDL_SCANCODE_RIGHT:     return 0x27;
        case SDL_SCANCODE_DOWN:      return 0x28;
        case SDL_SCANCODE_GRAVE:     return 0xC0; /* Console tilde */
        default: return 0;
    }
}

/* --------------------------------------------------------------------------
 * 48 kHz stereo SDL2 audio mixer
 * -------------------------------------------------------------------------- */
typedef struct AudioBuf {
    int used;
    int playing;
    int loop;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t bits;
    uint8_t *data;
    uint32_t bytes;
    double   pos_frames;
    float    vol_l;
    float    vol_r;
} AudioBuf;

static AudioBuf g_audio_bufs[MAX_AUDIO_BUFS];
static SDL_AudioDeviceID g_audio_dev = 0;
static pthread_mutex_t g_audio_mtx = PTHREAD_MUTEX_INITIALIZER;

static void sdl_audio_cb(void *userdata, Uint8 *stream, int len) {
    (void)userdata;
    int16_t *out = (int16_t *)stream;
    int frames = len / 4;
    memset(out, 0, (size_t)len);
    pthread_mutex_lock(&g_audio_mtx);
    for (int i = 1; i < MAX_AUDIO_BUFS; ++i) {
        AudioBuf *b = &g_audio_bufs[i];
        if (!b->used || !b->playing || !b->data || !b->bytes) continue;
        uint32_t bpf = (b->bits / 8u) * b->channels;
        if (!bpf) continue;
        uint32_t total_frames = b->bytes / bpf;
        if (!total_frames) continue;
        double step = (double)b->sample_rate / 48000.0;
        for (int f = 0; f < frames; ++f) {
            uint32_t fi = (uint32_t)b->pos_frames;
            if (fi >= total_frames) {
                if (b->loop) {
                    b->pos_frames = fmod(b->pos_frames, (double)total_frames);
                    fi = (uint32_t)b->pos_frames;
                } else {
                    b->playing = 0;
                    break;
                }
            }
            float sl = 0.0f, sr = 0.0f;
            const uint8_t *p = b->data + fi * bpf;
            if (b->bits == 16) {
                int16_t l = (int16_t)(p[0] | (p[1] << 8));
                int16_t r = (b->channels > 1) ? (int16_t)(p[2] | (p[3] << 8)) : l;
                sl = (float)l * b->vol_l;
                sr = (float)r * b->vol_r;
            } else {
                float l = ((float)p[0] - 128.0f) * 256.0f;
                float r = (b->channels > 1) ? (((float)p[1] - 128.0f) * 256.0f) : l;
                sl = l * b->vol_l;
                sr = r * b->vol_r;
            }
            int32_t ml = (int32_t)out[f * 2 + 0] + (int32_t)sl;
            int32_t mr = (int32_t)out[f * 2 + 1] + (int32_t)sr;
            if (ml > 32767) ml = 32767; else if (ml < -32768) ml = -32768;
            if (mr > 32767) mr = 32767; else if (mr < -32768) mr = -32768;
            out[f * 2 + 0] = (int16_t)ml;
            out[f * 2 + 1] = (int16_t)mr;
            b->pos_frames += step;
        }
    }
    pthread_mutex_unlock(&g_audio_mtx);
}

/* --------------------------------------------------------------------------
 * Public HAL API
 * -------------------------------------------------------------------------- */
int hal_init(int width, int height, const char *title, int headless, const char *screenshot_path, int max_frames) {
    if (screenshot_path && screenshot_path[0]) {
        snprintf(g_screenshot_path, sizeof(g_screenshot_path), "%s", screenshot_path);
    }
    g_width = width > 0 ? width : 1280;
    g_height = height > 0 ? height : 720;
    g_headless = headless;
    g_max_frames = max_frames;

    if (g_headless) {
        SDL_SetHint(SDL_HINT_VIDEODRIVER, "dummy");
        if (SDL_Init(SDL_INIT_TIMER) != 0) {
            fprintf(stderr, "[hal-wayland] SDL_Init(headless) failed: %s\n", SDL_GetError());
            return -1;
        }
        fprintf(stderr, "[hal-wayland] Initialized in headless mode (%dx%d)\n", g_width, g_height);
        return 0;
    }

    /* Prefer native Wayland on Linux unless user explicitly overrode SDL_VIDEODRIVER */
    if (!getenv("SDL_VIDEODRIVER")) {
        SDL_SetHint(SDL_HINT_VIDEODRIVER, "wayland,x11");
    }

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER | SDL_INIT_TIMER) != 0) {
        fprintf(stderr, "[hal-wayland] SDL_Init failed: %s\n", SDL_GetError());
        return -1;
    }

    const char *drv = SDL_GetCurrentVideoDriver();
    fprintf(stderr, "[hal-wayland] Active SDL video driver: %s\n", drv ? drv : "(none)");

    g_win = SDL_CreateWindow(
        title ? title : "Dark Messiah of Might and Magic (Native Wayland)",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        g_width, g_height,
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI
    );
    if (!g_win) {
        fprintf(stderr, "[hal-wayland] SDL_CreateWindow failed: %s\n", SDL_GetError());
        return -1;
    }
    /* Wayland compositor already guarantees tear-free presentation; avoid
     * SDL_RENDERER_PRESENTVSYNC blocking the main CPU thread for 16 ms. */
    g_ren = SDL_CreateRenderer(g_win, -1, SDL_RENDERER_ACCELERATED);
    if (!g_ren) g_ren = SDL_CreateRenderer(g_win, -1, SDL_RENDERER_SOFTWARE);
    if (g_ren) {
        SDL_RendererInfo ri;
        if (SDL_GetRendererInfo(g_ren, &ri) == 0) {
            fprintf(stderr, "[hal-wayland] Active SDL renderer: %s (flags=0x%x)\n", ri.name, ri.flags);
        }
    }

    for (int i = 0; i < SDL_NumJoysticks(); ++i) {
        if (SDL_IsGameController(i)) {
            g_pad = SDL_GameControllerOpen(i);
            if (g_pad) {
                fprintf(stderr, "[hal-wayland] Controller connected: %s\n", SDL_GameControllerName(g_pad));
                break;
            }
        }
    }

    SDL_AudioSpec want, have;
    memset(&want, 0, sizeof(want));
    want.freq = 48000;
    want.format = AUDIO_S16LSB;
    want.channels = 2;
    want.samples = 1024;
    want.callback = sdl_audio_cb;
    g_audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (g_audio_dev) {
        SDL_PauseAudioDevice(g_audio_dev, 0);
        fprintf(stderr, "[hal-wayland] Audio online: %d Hz, %d ch\n", have.freq, have.channels);
    }

    return 0;
}

void *hal_get_sdl_window(void) {
    return (void *)g_win;
}

void hal_shutdown(void) {
    if (g_audio_dev) {
        SDL_CloseAudioDevice(g_audio_dev);
        g_audio_dev = 0;
    }
    if (g_pad) { SDL_GameControllerClose(g_pad); g_pad = NULL; }
    if (g_tex) { SDL_DestroyTexture(g_tex); g_tex = NULL; }
    if (g_ren) { SDL_DestroyRenderer(g_ren); g_ren = NULL; }
    if (g_win) {
        SDL_DestroyWindow(g_win);
        g_win = NULL;
    }
    SDL_Quit();
}

static void pump_sdl_events(void) {
    if (g_headless) return;
    SDL_Event ev;
    int lw = g_width, lh = g_height;
    if (g_win) SDL_GetWindowSize(g_win, &lw, &lh);
    if (lw <= 0) lw = g_width;
    if (lh <= 0) lh = g_height;

    while (SDL_PollEvent(&ev)) {
        switch (ev.type) {
            case SDL_QUIT:
                g_quit = 1;
                break;
            case SDL_CONTROLLERDEVICEADDED:
                if (!g_pad && SDL_IsGameController(ev.cdevice.which)) {
                    g_pad = SDL_GameControllerOpen(ev.cdevice.which);
                    if (g_pad) fprintf(stderr, "[hal-wayland] Controller connected: %s\n", SDL_GameControllerName(g_pad));
                }
                break;
            case SDL_CONTROLLERDEVICEREMOVED:
                if (g_pad && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pad)) == ev.cdevice.which) {
                    SDL_GameControllerClose(g_pad);
                    g_pad = NULL;
                    fprintf(stderr, "[hal-wayland] Controller disconnected\n");
                }
                break;
            case SDL_CONTROLLERBUTTONDOWN:
            case SDL_CONTROLLERBUTTONUP: {
                int dn = (ev.type == SDL_CONTROLLERBUTTONDOWN);
                uint32_t lp = ((uint32_t)(g_mouse_y & 0xFFFF) << 16) | (uint32_t)(g_mouse_x & 0xFFFF);
                switch (ev.cbutton.button) {
                    case SDL_CONTROLLER_BUTTON_A: /* Cross: Left click / Confirm */
                        g_mouse_btn[0] = dn ? 0x80u : 0x00u;
                        g_vk_state[0x01] = dn ? 1 : 0;
                        recomp_post_win32_msg(0, dn ? 0x0201u : 0x0202u, dn ? 1u : 0u, lp);
                        break;
                    case SDL_CONTROLLER_BUTTON_B: /* Circle: Right click / Block */
                        g_mouse_btn[1] = dn ? 0x80u : 0x00u;
                        g_vk_state[0x02] = dn ? 1 : 0;
                        recomp_post_win32_msg(0, dn ? 0x0204u : 0x0205u, dn ? 2u : 0u, lp);
                        break;
                    case SDL_CONTROLLER_BUTTON_X: push_win32_key('E', dn); break;       /* Use */
                    case SDL_CONTROLLER_BUTTON_Y: push_win32_key(0x20u, dn); break;     /* Space: Jump */
                    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: push_win32_key('F', dn); break;  /* Kick */
                    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: push_win32_key('Q', dn); break; /* Quick-switch */
                    case SDL_CONTROLLER_BUTTON_START: push_win32_key(0x1Bu, dn); break; /* ESC: Menu */
                    case SDL_CONTROLLER_BUTTON_BACK:  push_win32_key(0x09u, dn); break; /* Tab: Inventory */
                    case SDL_CONTROLLER_BUTTON_LEFTSTICK:  push_win32_key(0x10u, dn); break; /* Shift: Sprint */
                    case SDL_CONTROLLER_BUTTON_RIGHTSTICK: push_win32_key(0x11u, dn); break; /* Ctrl: Crouch */
                    case SDL_CONTROLLER_BUTTON_DPAD_UP:    push_win32_key(0x26u, dn); break;
                    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:  push_win32_key(0x28u, dn); break;
                    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  push_win32_key(0x25u, dn); break;
                    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: push_win32_key(0x27u, dn); break;
                    default: break;
                }
                break;
            }
            case SDL_WINDOWEVENT:
                if (ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
                    set_mouse_lock(0);
                }
                break;
            case SDL_KEYDOWN:
            case SDL_KEYUP: {
                int dn = (ev.type == SDL_KEYDOWN);
                if (dn && (ev.key.keysym.scancode == SDL_SCANCODE_RCTRL || ev.key.keysym.scancode == SDL_SCANCODE_F10)) {
                    set_mouse_lock(!g_mouse_locked);
                    break;
                }
                uint8_t dik = sdl_scancode_to_dik(ev.key.keysym.scancode);
                if (dik) g_dik_state[dik] = dn ? 0x80u : 0x00u;
                uint32_t vk = sdl_scancode_to_vk(ev.key.keysym.scancode);
                if (vk) push_win32_key(vk, dn);
                break;
            }
            case SDL_MOUSEMOTION: {
                if (g_mouse_locked) {
                    g_mouse_x += ev.motion.xrel;
                    g_mouse_y += ev.motion.yrel;
                } else {
                    g_mouse_x = (ev.motion.x * g_width) / lw;
                    g_mouse_y = (ev.motion.y * g_height) / lh;
                }
                if (g_mouse_x < 0) g_mouse_x = 0; if (g_mouse_x >= g_width) g_mouse_x = g_width - 1;
                if (g_mouse_y < 0) g_mouse_y = 0; if (g_mouse_y >= g_height) g_mouse_y = g_height - 1;
                g_mouse_dx += ev.motion.xrel;
                g_mouse_dy += ev.motion.yrel;
                uint32_t mk = (g_mouse_btn[0] ? 1u : 0u) | (g_mouse_btn[1] ? 2u : 0u) | (g_mouse_btn[2] ? 16u : 0u);
                recomp_post_win32_msg(0, 0x0200u, mk, ((uint32_t)g_mouse_y << 16) | (uint32_t)g_mouse_x);
                break;
            }
            case SDL_MOUSEBUTTONDOWN:
            case SDL_MOUSEBUTTONUP: {
                int dn = (ev.type == SDL_MOUSEBUTTONDOWN);
                if (dn && !g_mouse_locked) {
                    set_mouse_lock(1);
                }
                uint8_t v = dn ? 0x80u : 0x00u;
                if (!g_mouse_locked) {
                    g_mouse_x = (ev.button.x * g_width) / lw;
                    g_mouse_y = (ev.button.y * g_height) / lh;
                }
                uint32_t lp = ((uint32_t)(g_mouse_y & 0xFFFF) << 16) | (uint32_t)(g_mouse_x & 0xFFFF);
                if (ev.button.button == SDL_BUTTON_LEFT) {
                    g_mouse_btn[0] = v;
                    g_vk_state[0x01] = dn ? 1 : 0; /* VK_LBUTTON */
                    recomp_post_win32_msg(0, dn ? 0x0201u : 0x0202u, dn ? 1u : 0u, lp);
                } else if (ev.button.button == SDL_BUTTON_RIGHT) {
                    g_mouse_btn[1] = v;
                    g_vk_state[0x02] = dn ? 1 : 0; /* VK_RBUTTON */
                    recomp_post_win32_msg(0, dn ? 0x0204u : 0x0205u, dn ? 2u : 0u, lp);
                } else if (ev.button.button == SDL_BUTTON_MIDDLE) {
                    g_mouse_btn[2] = v;
                    g_vk_state[0x04] = dn ? 1 : 0; /* VK_MBUTTON */
                    recomp_post_win32_msg(0, dn ? 0x0207u : 0x0208u, dn ? 16u : 0u, lp);
                }
                break;
            }
            case SDL_MOUSEWHEEL: {
                int32_t delta = ev.wheel.y * 120;
                uint32_t lp = ((uint32_t)(g_mouse_y & 0xFFFF) << 16) | (uint32_t)(g_mouse_x & 0xFFFF);
                recomp_post_win32_msg(0, 0x020Au, ((uint32_t)(delta & 0xFFFF) << 16), lp);
                break;
            }
            default:
                break;
        }
    }

    /* Poll analog sticks & triggers when a controller is connected */
    if (g_pad) {
        int16_t lx = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTX);
        int16_t ly = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTY);
        int16_t rx = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_RIGHTX);
        int16_t ry = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_RIGHTY);
        int16_t l2 = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT);
        int16_t r2 = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);

        uint8_t nw[4] = { (ly < -10000), (lx < -10000), (ly > 10000), (lx > 10000) };
        static const uint32_t wasd_vk[4] = { 'W', 'A', 'S', 'D' };
        for (int i = 0; i < 4; ++i) {
            if (nw[i] != g_pad_wasd[i]) {
                g_pad_wasd[i] = nw[i];
                push_win32_key(wasd_vk[i], nw[i]);
            }
        }
        if (abs(rx) > 5000 || abs(ry) > 5000) {
            int dx = (abs(rx) > 5000) ? (rx / 2200) : 0;
            int dy = (abs(ry) > 5000) ? (ry / 2200) : 0;
            g_mouse_dx += dx;
            g_mouse_dy += dy;
            g_mouse_x += dx;
            g_mouse_y += dy;
            if (g_mouse_x < 0) g_mouse_x = 0; if (g_mouse_x >= g_width) g_mouse_x = g_width - 1;
            if (g_mouse_y < 0) g_mouse_y = 0; if (g_mouse_y >= g_height) g_mouse_y = g_height - 1;
            recomp_post_win32_msg(0, 0x0200u, 0u, ((uint32_t)g_mouse_y << 16) | (uint32_t)g_mouse_x);
        }
        uint8_t nr2 = (r2 > 12000) ? 1u : 0u;
        uint8_t nl2 = (l2 > 12000) ? 1u : 0u;
        uint32_t lp = ((uint32_t)(g_mouse_y & 0xFFFF) << 16) | (uint32_t)(g_mouse_x & 0xFFFF);
        if (nr2 != g_pad_r2) {
            g_pad_r2 = nr2;
            g_mouse_btn[0] = nr2 ? 0x80u : 0x00u;
            recomp_post_win32_msg(0, nr2 ? 0x0201u : 0x0202u, nr2 ? 1u : 0u, lp);
        }
        if (nl2 != g_pad_l2) {
            g_pad_l2 = nl2;
            g_mouse_btn[1] = nl2 ? 0x80u : 0x00u;
            recomp_post_win32_msg(0, nl2 ? 0x0204u : 0x0205u, nl2 ? 2u : 0u, lp);
        }
    }
}

void hal_poll_input(HalInput *out) {
    pump_sdl_events();
    if (!out) return;
    memcpy(out->keys, g_dik_state, sizeof(out->keys));
    out->mouse_dx = g_mouse_dx;
    out->mouse_dy = g_mouse_dy;
    g_mouse_dx = 0;
    g_mouse_dy = 0;
    memcpy(out->mouse_btn, g_mouse_btn, sizeof(out->mouse_btn));
    out->quit_requested = g_quit;
}

/* Live Wayland presentation hooks called by runtime/d3d9/sc2_d3d9v.c on Present() */
int hal_sc2_is_live_window(void) {
    return (!g_headless && g_ren != NULL) || (g_screenshot_path[0] != '\0');
}

void hal_sc2_get_cursor(int *x, int *y) {
    if (x) *x = g_mouse_x;
    if (y) *y = g_mouse_y;
}

void hal_sc2_submit_frame(const uint8_t *rgba, int w, int h) {
    if (!rgba || w <= 0 || h <= 0) return;
    g_frame_count++;
    if (g_frame_count == 1 || (g_frame_count % 60) == 0) {
        fprintf(stderr, "[hal-wayland] Present frame #%d (%dx%d)\n", g_frame_count, w, h);
    }
    if (g_screenshot_path[0] && (g_frame_count == 1 || (g_max_frames > 0 && g_frame_count == g_max_frames))) {
        FILE *f = fopen(g_screenshot_path, "wb");
        if (f) {
            fprintf(f, "P6\n%d %d\n255\n", w, h);
            for (int i = 0; i < w * h; ++i) {
                uint8_t rgb[3] = { rgba[i * 4 + 0], rgba[i * 4 + 1], rgba[i * 4 + 2] };
                fwrite(rgb, 1, 3, f);
            }
            fclose(f);
            fprintf(stderr, "[hal-wayland] Saved screenshot -> %s\n", g_screenshot_path);
        }
    }
    if (!g_headless && g_ren) {
        if (!g_tex || g_tex_w != w || g_tex_h != h) {
            if (g_tex) SDL_DestroyTexture(g_tex);
            g_tex = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, w, h);
            g_tex_w = w; g_tex_h = h;
        }
        if (g_tex) {
            SDL_UpdateTexture(g_tex, NULL, rgba, w * 4);
            SDL_RenderCopy(g_ren, g_tex, NULL, NULL);
            SDL_RenderPresent(g_ren);
        }
        pump_sdl_events();
    }
    if (g_max_frames > 0 && g_frame_count >= g_max_frames) {
        g_quit = 1;
    }
}

int hal_pop_win32_key(uint32_t *out_vk, int *out_down, int remove) {
    pump_sdl_events();
    if (g_key_q_head == g_key_q_tail) return 0;
    *out_vk = g_key_queue_vk[g_key_q_head];
    *out_down = g_key_queue_dn[g_key_q_head];
    if (remove) g_key_q_head = (g_key_q_head + 1) & 63;
    return 1;
}

uint32_t hal_get_time_ms(void) { return SDL_GetTicks(); }
void hal_get_mouse_pos(int *out_x, int *out_y) {
    pump_sdl_events();
    if (out_x) *out_x = g_mouse_x;
    if (out_y) *out_y = g_mouse_y;
}
void hal_set_mouse_pos(int x, int y) { g_mouse_x = x; g_mouse_y = y; }
int  hal_get_vk_down(uint32_t vk) { return (vk < 256) ? (int)g_vk_state[vk] : 0; }
int  hal_quit_requested(void) { pump_sdl_events(); return g_quit; }

/* 2D DirectDraw backbuffer texture store -> Wayland SDL2 Renderer */
#define MAX_HAL_TEX 256
typedef struct HalTex2D {
    int used;
    int w, h;
    uint8_t *rgba;
} HalTex2D;
static HalTex2D g_hal_tex[MAX_HAL_TEX];
static uint32_t g_pending_bb_tex = 0;

uint32_t hal_alloc_texture_id(void) {
    for (uint32_t i = 1; i < MAX_HAL_TEX; ++i) {
        if (!g_hal_tex[i].used) {
            memset(&g_hal_tex[i], 0, sizeof(HalTex2D));
            g_hal_tex[i].used = 1;
            return i;
        }
    }
    return 0;
}

void hal_free_texture_id(uint32_t tex_id) {
    if (tex_id == 0 || tex_id >= MAX_HAL_TEX || !g_hal_tex[tex_id].used) return;
    free(g_hal_tex[tex_id].rgba);
    memset(&g_hal_tex[tex_id], 0, sizeof(HalTex2D));
}

void hal_upload_texture(uint32_t tex_id, int w, int h, const uint8_t *rgba8) {
    if (tex_id == 0 || tex_id >= MAX_HAL_TEX || !g_hal_tex[tex_id].used) return;
    if (!rgba8 || w <= 0 || h <= 0) return;
    HalTex2D *t = &g_hal_tex[tex_id];
    size_t sz = (size_t)w * (size_t)h * 4u;
    if (t->w != w || t->h != h || !t->rgba) {
        free(t->rgba);
        t->rgba = (uint8_t *)malloc(sz);
        t->w = w;
        t->h = h;
    }
    if (t->rgba) memcpy(t->rgba, rgba8, sz);
}

void hal_clear(uint32_t flags, uint32_t argb, float z) { (void)flags; (void)argb; (void)z; }
void hal_set_viewport(int x, int y, int w, int h) {
    (void)x; (void)y;
    if (w > 0 && h > 0) {
        g_width = w;
        g_height = h;
        if (g_win && !g_headless) {
            SDL_SetWindowSize(g_win, w, h);
        }
    }
}
void hal_set_texture(int stage, uint32_t tex_id) { (void)stage; (void)tex_id; }
void hal_set_render_state(uint32_t state, uint32_t value) { (void)state; (void)value; }
void hal_set_texture_stage_state(int stage, uint32_t type, uint32_t value) { (void)stage; (void)type; (void)value; }
void hal_draw_tlverts(uint32_t pt, const HalVertex *v, uint32_t vc, const uint16_t *idx, uint32_t ic) {
    (void)pt; (void)v; (void)vc; (void)idx; (void)ic;
}

void hal_draw_backbuffer_2d(uint32_t tex_id) {
    g_pending_bb_tex = tex_id;
}

int hal_present(void) {
    if (g_pending_bb_tex > 0 && g_pending_bb_tex < MAX_HAL_TEX &&
        g_hal_tex[g_pending_bb_tex].used && g_hal_tex[g_pending_bb_tex].rgba) {
        HalTex2D *t = &g_hal_tex[g_pending_bb_tex];
        hal_sc2_submit_frame(t->rgba, t->w, t->h);
        g_pending_bb_tex = 0;
        return g_quit;
    }
    pump_sdl_events();
    g_frame_count++;
    if (g_max_frames > 0 && g_frame_count >= g_max_frames) return 1;
    return g_quit;
}

void hal_audio_queue_pcm(uint32_t buf_id, const uint8_t *data, uint32_t bytes) {
    hal_audio_upload_pcm(buf_id, data, bytes);
}

uint32_t hal_audio_queued_bytes(uint32_t buf_id) {
    if (buf_id == 0 || buf_id >= MAX_AUDIO_BUFS || !g_audio_bufs[buf_id].used) return 0;
    return g_audio_bufs[buf_id].bytes;
}

/* Audio buffer API */
uint32_t hal_audio_create_buffer(uint32_t sample_rate, uint32_t channels, uint32_t bits_per_sample) {
    pthread_mutex_lock(&g_audio_mtx);
    for (uint32_t i = 1; i < MAX_AUDIO_BUFS; ++i) {
        if (!g_audio_bufs[i].used) {
            memset(&g_audio_bufs[i], 0, sizeof(AudioBuf));
            g_audio_bufs[i].used = 1;
            g_audio_bufs[i].sample_rate = sample_rate ? sample_rate : 44100;
            g_audio_bufs[i].channels = channels ? channels : 2;
            g_audio_bufs[i].bits = bits_per_sample ? bits_per_sample : 16;
            g_audio_bufs[i].vol_l = 1.0f;
            g_audio_bufs[i].vol_r = 1.0f;
            pthread_mutex_unlock(&g_audio_mtx);
            return i;
        }
    }
    pthread_mutex_unlock(&g_audio_mtx);
    return 0;
}
void hal_audio_upload_pcm(uint32_t id, const uint8_t *data, uint32_t bytes) {
    if (!id || id >= MAX_AUDIO_BUFS) return;
    pthread_mutex_lock(&g_audio_mtx);
    AudioBuf *b = &g_audio_bufs[id];
    free(b->data);
    b->data = bytes ? (uint8_t *)malloc(bytes) : NULL;
    if (b->data && data) memcpy(b->data, data, bytes);
    b->bytes = b->data ? bytes : 0;
    pthread_mutex_unlock(&g_audio_mtx);
}
void hal_audio_play(uint32_t id, int loop) {
    if (!id || id >= MAX_AUDIO_BUFS) return;
    pthread_mutex_lock(&g_audio_mtx);
    g_audio_bufs[id].loop = loop;
    g_audio_bufs[id].playing = 1;
    static int s_play_logs = 0;
    if (s_play_logs < 10) {
        s_play_logs++;
        fprintf(stderr, "[hal-audio] play id=%u rate=%u ch=%u bits=%u bytes=%u vol=%.2f loop=%d\n",
                id, g_audio_bufs[id].sample_rate, g_audio_bufs[id].channels,
                g_audio_bufs[id].bits, g_audio_bufs[id].bytes, g_audio_bufs[id].vol_l, loop);
    }
    pthread_mutex_unlock(&g_audio_mtx);
}
void hal_audio_stop(uint32_t id) {
    if (!id || id >= MAX_AUDIO_BUFS) return;
    pthread_mutex_lock(&g_audio_mtx);
    g_audio_bufs[id].playing = 0;
    pthread_mutex_unlock(&g_audio_mtx);
}
void hal_audio_set_volume(uint32_t id, int32_t mb) {
    if (!id || id >= MAX_AUDIO_BUFS) return;
    float lin = (mb <= -10000) ? 0.0f : powf(10.0f, (float)mb / 2000.0f);
    pthread_mutex_lock(&g_audio_mtx);
    g_audio_bufs[id].vol_l = lin;
    g_audio_bufs[id].vol_r = lin;
    pthread_mutex_unlock(&g_audio_mtx);
}
void hal_audio_set_volume_linear(uint32_t id, float vol) {
    if (!id || id >= MAX_AUDIO_BUFS) return;
    pthread_mutex_lock(&g_audio_mtx);
    g_audio_bufs[id].vol_l = vol;
    g_audio_bufs[id].vol_r = vol;
    pthread_mutex_unlock(&g_audio_mtx);
}
void hal_audio_set_pan(uint32_t id, int32_t pan) { (void)id; (void)pan; }
void hal_audio_set_frequency(uint32_t id, uint32_t hz) {
    if (!id || id >= MAX_AUDIO_BUFS || !hz) return;
    pthread_mutex_lock(&g_audio_mtx);
    g_audio_bufs[id].sample_rate = hz;
    pthread_mutex_unlock(&g_audio_mtx);
}
void hal_audio_set_play_pos(uint32_t id, uint32_t byte_pos) {
    if (!id || id >= MAX_AUDIO_BUFS) return;
    pthread_mutex_lock(&g_audio_mtx);
    AudioBuf *b = &g_audio_bufs[id];
    uint32_t bpf = (b->bits / 8u) * b->channels;
    b->pos_frames = bpf ? (double)(byte_pos / bpf) : 0.0;
    pthread_mutex_unlock(&g_audio_mtx);
}
int hal_audio_is_playing(uint32_t id) {
    if (!id || id >= MAX_AUDIO_BUFS) return 0;
    return g_audio_bufs[id].playing;
}
uint32_t hal_audio_get_play_pos(uint32_t id) {
    if (!id || id >= MAX_AUDIO_BUFS) return 0;
    AudioBuf *b = &g_audio_bufs[id];
    return (uint32_t)b->pos_frames * (b->bits / 8u) * b->channels;
}
void hal_audio_destroy_buffer(uint32_t id) {
    if (!id || id >= MAX_AUDIO_BUFS) return;
    pthread_mutex_lock(&g_audio_mtx);
    free(g_audio_bufs[id].data);
    memset(&g_audio_bufs[id], 0, sizeof(AudioBuf));
    pthread_mutex_unlock(&g_audio_mtx);
}
