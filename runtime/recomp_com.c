#include "recomp_cpu.h"
#include "recomp_hal.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pthread_mutex_t g_com_mtx = PTHREAD_MUTEX_INITIALIZER;

typedef struct DiEv { uint32_t ofs; uint32_t data; uint32_t ts; uint32_t seq; } DiEv;
static pthread_mutex_t g_di_mtx = PTHREAD_MUTEX_INITIALIZER;
static DiEv     g_di_kbd_q[256], g_di_mouse_q[256];
static uint32_t g_di_kbd_h = 0, g_di_kbd_t = 0, g_di_mouse_h = 0, g_di_mouse_t = 0;
static uint8_t  g_di_prev_keys[256], g_di_cur_keys[256];
static uint8_t  g_di_prev_btn[4], g_di_cur_btn[4];
static int32_t  g_di_mouse_dx = 0, g_di_mouse_dy = 0;
static uint32_t g_di_seq = 1;
static uint32_t g_di_mouse_event = 0, g_di_kbd_event = 0;
static int      g_di_quit_requested = 0;

extern void recomp_signal_event(uint32_t h);

static pthread_t g_gl_main_thread;
static int       g_gl_main_thread_set = 0;

void recomp_com_set_main_thread(void) {
    g_gl_main_thread = pthread_self();
    g_gl_main_thread_set = 1;
}

void recomp_di_pump_from_main_thread(void) {
    if (!g_gl_main_thread_set) {
        g_gl_main_thread = pthread_self();
        g_gl_main_thread_set = 1;
    } else if (!pthread_equal(pthread_self(), g_gl_main_thread)) {
        return;
    }
    HalInput in;
    hal_poll_input(&in);
    uint32_t ts = hal_get_time_ms();
    int got_mouse = 0, got_kbd = 0;
    pthread_mutex_lock(&g_di_mtx);
    if (in.quit_requested) g_di_quit_requested = 1;
    g_di_mouse_dx += in.mouse_dx;
    g_di_mouse_dy += in.mouse_dy;
    if (in.mouse_dx != 0) {
        uint32_t nxt = (g_di_mouse_t + 1u) & 255u;
        if (nxt != g_di_mouse_h) {
            g_di_mouse_q[g_di_mouse_t] = (DiEv){ 0u, (uint32_t)in.mouse_dx, ts, g_di_seq++ };
            g_di_mouse_t = nxt;
            got_mouse = 1;
        }
    }
    if (in.mouse_dy != 0) {
        uint32_t nxt = (g_di_mouse_t + 1u) & 255u;
        if (nxt != g_di_mouse_h) {
            g_di_mouse_q[g_di_mouse_t] = (DiEv){ 4u, (uint32_t)in.mouse_dy, ts, g_di_seq++ };
            g_di_mouse_t = nxt;
            got_mouse = 1;
        }
    }
    for (int b = 0; b < 4; ++b) {
        g_di_cur_btn[b] = in.mouse_btn[b];
        if (g_di_cur_btn[b] != g_di_prev_btn[b]) {
            g_di_prev_btn[b] = g_di_cur_btn[b];
            uint32_t nxt = (g_di_mouse_t + 1u) & 255u;
            if (nxt != g_di_mouse_h) {
                g_di_mouse_q[g_di_mouse_t] = (DiEv){ (uint32_t)(12 + b), (uint32_t)g_di_cur_btn[b], ts, g_di_seq++ };
                g_di_mouse_t = nxt;
                got_mouse = 1;
            }
        }
    }
    for (int k = 1; k < 256; ++k) {
        g_di_cur_keys[k] = in.keys[k];
        if (g_di_cur_keys[k] != g_di_prev_keys[k]) {
            g_di_prev_keys[k] = g_di_cur_keys[k];
            uint32_t nxt = (g_di_kbd_t + 1u) & 255u;
            if (nxt != g_di_kbd_h) {
                g_di_kbd_q[g_di_kbd_t] = (DiEv){ (uint32_t)k, (uint32_t)g_di_cur_keys[k], ts, g_di_seq++ };
                g_di_kbd_t = nxt;
                got_kbd = 1;
            }
        }
    }
    uint32_t mev = g_di_mouse_event, kev = g_di_kbd_event;
    pthread_mutex_unlock(&g_di_mtx);
    if (got_mouse && mev) recomp_signal_event(mev);
    if (got_kbd && kev) recomp_signal_event(kev);
}

static inline uint32_t arg32(const RecompCpu *cpu, int idx) {
    return mem_r32(cpu, cpu->esp + 4u + (uint32_t)idx * 4u);
}
static inline void stdcall_ret(RecompCpu *cpu, int nargs, uint32_t ret_val) {
    cpu->eax = ret_val;
    cpu->esp += 4u + (uint32_t)nargs * 4u;
}

enum {
    IFACE_DDRAW7  = 0,
    IFACE_D3D7    = 1,
    IFACE_D3DDEV7 = 2,
    IFACE_DDSURF7 = 3,
    IFACE_DINPUT7 = 4,
    IFACE_DIDEV7  = 5,
    IFACE_DSOUND  = 6,
    IFACE_DSBUF   = 7,
    IFACE_DS3D    = 8,
    IFACE_AUDIERE_STREAM = 9,
    IFACE_AUDIERE_SOURCE = 10,
    IFACE_DS3D_LISTENER  = 11,
    IFACE_DDPAL          = 12,
    IFACE_DDCLIP         = 13,
    IFACE_COUNT          = 14
};

extern int recomp_resolve_game_path(const char *win_path, char *out, size_t out_sz, int for_write);
/* stb_vorbis not needed for StarCraft */

#define COM_SLOTS_PER_IFACE 64u
static uint32_t g_vtables[IFACE_COUNT];
static uint32_t g_primary_backbuf = 0;
static uint32_t g_primary_surf = 0;
static uint32_t g_active_palette = 0;
static uint8_t  g_dd_palette[256][4];
static int g_quiet_log = 0;

/* 3D DirectSound spatialization state */
typedef struct Ds3dBufState {
    int   active;
    float x, y, z;
    float min_dist;
    float max_dist;
    uint32_t mode; /* 0=NORMAL, 1=HEADRELATIVE, 2=DISABLE */
    int32_t base_vol_mb;
} Ds3dBufState;

static Ds3dBufState g_ds3d_bufs[256];
static float g_lis_pos[3]   = {0.0f, 0.0f, 0.0f};
static float g_lis_front[3] = {0.0f, 0.0f, 1.0f};
static float g_lis_top[3]   = {0.0f, 1.0f, 0.0f};
static float g_lis_rolloff  = 1.0f;

static float bits_to_f32(uint32_t b) {
    float f;
    memcpy(&f, &b, 4);
    return f;
}

static void update_ds3d_buf(uint32_t hal_id) {
    if (hal_id == 0 || hal_id >= 256) return;
    Ds3dBufState *s = &g_ds3d_bufs[hal_id];
    if (!s->active) return;
    if (s->mode == 2u) { /* DS3DMODE_DISABLE */
        hal_audio_set_volume(hal_id, s->base_vol_mb);
        hal_audio_set_pan(hal_id, 0);
        return;
    }
    float dx = s->x, dy = s->y, dz = s->z;
    if (s->mode != 1u) { /* world-space relative to listener */
        dx -= g_lis_pos[0];
        dy -= g_lis_pos[1];
        dz -= g_lis_pos[2];
    }
    float dist = sqrtf(dx * dx + dy * dy + dz * dz);
    float min_d = (s->min_dist > 0.01f) ? s->min_dist : 1.0f;
    float max_d = (s->max_dist > min_d) ? s->max_dist : 10000.0f;
    float atten = 1.0f;
    if (dist > min_d) {
        float d = (dist > max_d) ? max_d : dist;
        float denom = min_d + g_lis_rolloff * (d - min_d);
        atten = (denom > 0.001f) ? (min_d / denom) : 1.0f;
        if (dist >= max_d) atten *= 0.1f;
    }
    /* Convert base_vol_mb to linear, scale by distance attenuation, back to linear */
    float base_lin = (s->base_vol_mb <= -10000) ? 0.0f :
                     (s->base_vol_mb >= 0) ? 1.0f :
                     powf(10.0f, (float)s->base_vol_mb / 2000.0f);
    hal_audio_set_volume_linear(hal_id, base_lin * atten);

    /* Right vector in left-handed D3D coordinates: cross(top, front) */
    float rx = g_lis_top[1] * g_lis_front[2] - g_lis_top[2] * g_lis_front[1];
    float ry = g_lis_top[2] * g_lis_front[0] - g_lis_top[0] * g_lis_front[2];
    float rz = g_lis_top[0] * g_lis_front[1] - g_lis_top[1] * g_lis_front[0];
    float rlen = sqrtf(rx * rx + ry * ry + rz * rz);
    if (rlen > 1e-5f && dist > 1e-4f) {
        float pan = ((dx * rx + dy * ry + dz * rz) / (dist * rlen));
        if (pan < -1.0f) pan = -1.0f;
        if (pan > 1.0f) pan = 1.0f;
        hal_audio_set_pan(hal_id, (int32_t)(pan * 7000.0f));
    } else {
        hal_audio_set_pan(hal_id, 0);
    }
}

static void update_all_ds3d_bufs(void) {
    for (uint32_t i = 1; i < 256; ++i) {
        if (g_ds3d_bufs[i].active) update_ds3d_buf(i);
    }
}

static uint32_t make_com_object(RecompCpu *cpu, uint32_t iface_id, uint32_t extra_bytes) {
    pthread_mutex_lock(&g_com_mtx);
    if (g_vtables[iface_id] == 0) {
        uint32_t vt = recomp_heap_alloc(cpu, COM_SLOTS_PER_IFACE * 4u, 1);
        for (uint32_t i = 0; i < COM_SLOTS_PER_IFACE; ++i) {
            uint32_t com_idx = iface_id * COM_SLOTS_PER_IFACE + i;
            mem_w32(cpu, vt + i * 4u, RECOMP_COM_TRAMPOLINE_BASE + com_idx * 4u);
        }
        g_vtables[iface_id] = vt;
    }
    uint32_t obj = recomp_heap_alloc(cpu, 16u + extra_bytes, 1);
    mem_w32(cpu, obj, g_vtables[iface_id]);
    mem_w32(cpu, obj + 4, 1u); /* initial refcount */
    pthread_mutex_unlock(&g_com_mtx);
    return obj;
}

/* --------------------------------------------------------------------------
 * Texture pixel conversion (16/32-bit DDPIXELFORMAT -> RGBA8888)
 * -------------------------------------------------------------------------- */
static uint8_t *g_rgba_scratch = NULL;
static size_t   g_rgba_scratch_cap = 0;

static void upload_surface_to_hal(RecompCpu *cpu, uint32_t surf) {
    uint32_t w = mem_r32(cpu, surf + 16);
    uint32_t h = mem_r32(cpu, surf + 20);
    uint32_t pitch = mem_r32(cpu, surf + 24);
    uint32_t pixels = mem_r32(cpu, surf + 28);
    uint32_t tex_id = mem_r32(cpu, surf + 68);
    if (!pixels || !tex_id || w == 0 || h == 0 || w > 2048 || h > 2048) return;

    uint32_t bpp   = mem_r32(cpu, surf + 36 + 12);
    uint32_t rmask = mem_r32(cpu, surf + 36 + 16);
    uint32_t gmask = mem_r32(cpu, surf + 36 + 20);
    uint32_t bmask = mem_r32(cpu, surf + 36 + 24);
    uint32_t amask = mem_r32(cpu, surf + 36 + 28);
    uint32_t has_ck = mem_r32(cpu, surf + 72);
    uint32_t ck_lo  = mem_r32(cpu, surf + 76);
    uint32_t ck_hi  = mem_r32(cpu, surf + 80);

#ifdef __PS4__
    if (bpp == 8 && (uint64_t)pixels + (uint64_t)h * pitch <= cpu->mem_size) {
        uint32_t pal_bgra[256];
        for (int i = 0; i < 256; ++i) {
            pal_bgra[i] = 0xFF000000u |
                          ((uint32_t)g_dd_palette[i][0] << 16) |
                          ((uint32_t)g_dd_palette[i][1] << 8) |
                          ((uint32_t)g_dd_palette[i][2]);
        }
        extern void hal_upload_indexed8(int width, int height, const uint8_t *src, int pitch_bytes, const uint32_t *pal_bgra);
        hal_upload_indexed8((int)w, (int)h, cpu->mem + pixels, (int)pitch, pal_bgra);
        return;
    }
    if (bpp == 16 && rmask == 0xF800u && gmask == 0x07E0u && !has_ck &&
        (uint64_t)pixels + (uint64_t)h * pitch <= cpu->mem_size) {
        extern void hal_upload_rgb565(int width, int height, const uint8_t *src, int pitch_bytes);
        hal_upload_rgb565((int)w, (int)h, cpu->mem + pixels, (int)pitch);
        return;
    }
#endif

    size_t need = (size_t)w * (size_t)h * 4u;
    if (need > g_rgba_scratch_cap) {
        uint8_t *nb = (uint8_t *)realloc(g_rgba_scratch, need);
        if (!nb) return;
        g_rgba_scratch = nb;
        g_rgba_scratch_cap = need;
    }
    uint8_t *rgba = g_rgba_scratch;

    uint32_t pal32[256];
    if (bpp == 8) {
        for (int i = 0; i < 256; ++i) {
            pal32[i] = ((uint32_t)g_dd_palette[i][0]) |
                       ((uint32_t)g_dd_palette[i][1] << 8) |
                       ((uint32_t)g_dd_palette[i][2] << 16) |
                       0xFF000000u;
        }
    }

    static uint32_t s_rgb565_lut[65536];
    static int s_rgb565_inited = 0;
    if (!s_rgb565_inited) {
        for (uint32_t p = 0; p < 65536u; ++p) {
            uint32_t r = ((p >> 11) & 0x1Fu) * 255u / 31u;
            uint32_t g = ((p >> 5) & 0x3Fu) * 255u / 63u;
            uint32_t b = (p & 0x1Fu) * 255u / 31u;
            s_rgb565_lut[p] = r | (g << 8) | (b << 16) | 0xFF000000u;
        }
        s_rgb565_inited = 1;
    }

    int is_fast_565 = (bpp == 16 && rmask == 0xF800u && gmask == 0x07E0u && !has_ck);
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t *row = cpu->mem + pixels + y * pitch;
        uint8_t *dst = rgba + (size_t)y * (size_t)w * 4u;
        if (is_fast_565) {
            const uint16_t *src16 = (const uint16_t *)row;
            uint32_t *dst32 = (uint32_t *)dst;
            for (uint32_t x = 0; x < w; ++x) {
                dst32[x] = s_rgb565_lut[src16[x]];
            }
        } else if (bpp == 8) {
            uint32_t *dst32 = (uint32_t *)dst;
            for (uint32_t x = 0; x < w; ++x) {
                dst32[x] = pal32[row[x]];
            }
        } else if (bpp == 16) {
            for (uint32_t x = 0; x < w; ++x) {
                uint16_t p;
                memcpy(&p, row + x * 2u, 2);
                uint8_t r, g, b, a = 255;
                if (has_ck && (uint32_t)p >= ck_lo && (uint32_t)p <= ck_hi) {
                    dst[x * 4u + 0] = 0; dst[x * 4u + 1] = 0;
                    dst[x * 4u + 2] = 0; dst[x * 4u + 3] = 0;
                    continue;
                }
                if (rmask == 0xF800u && gmask == 0x07E0u) {
                    /* RGB565 */
                    r = (uint8_t)(((p >> 11) & 0x1Fu) * 255u / 31u);
                    g = (uint8_t)(((p >> 5) & 0x3Fu) * 255u / 63u);
                    b = (uint8_t)((p & 0x1Fu) * 255u / 31u);
                } else if (rmask == 0x0F00u && amask == 0xF000u) {
                    /* ARGB4444 */
                    a = (uint8_t)(((p >> 12) & 0xFu) * 17u);
                    r = (uint8_t)(((p >> 8) & 0xFu) * 17u);
                    g = (uint8_t)(((p >> 4) & 0xFu) * 17u);
                    b = (uint8_t)((p & 0xFu) * 17u);
                } else {
                    /* ARGB1555 / XRGB1555 */
                    a = amask ? ((p & 0x8000u) ? 255u : 0u) : 255u;
                    r = (uint8_t)(((p >> 10) & 0x1Fu) * 255u / 31u);
                    g = (uint8_t)(((p >> 5) & 0x1Fu) * 255u / 31u);
                    b = (uint8_t)((p & 0x1Fu) * 255u / 31u);
                }
                dst[x * 4u + 0] = r;
                dst[x * 4u + 1] = g;
                dst[x * 4u + 2] = b;
                dst[x * 4u + 3] = a;
            }
        } else {
            for (uint32_t x = 0; x < w; ++x) {
                uint32_t p;
                memcpy(&p, row + x * 4u, 4);
                dst[x * 4u + 0] = (uint8_t)((p >> 16) & 0xFFu);
                dst[x * 4u + 1] = (uint8_t)((p >> 8) & 0xFFu);
                dst[x * 4u + 2] = (uint8_t)(p & 0xFFu);
                dst[x * 4u + 3] = amask ? (uint8_t)((p >> 24) & 0xFFu) : 255u;
            }
        }
    }

    hal_upload_texture(tex_id, (int)w, (int)h, rgba);
}

static volatile uint32_t g_pending_present_surf = 0;
static volatile int      g_primary_dirty = 0;
static volatile uint32_t g_last_present_ms = 0;
static uint32_t          g_blt_count = 0;
static uint32_t          g_present_count = 0;
static uint32_t          g_perf_last_ms = 0;

static void flush_primary_present(RecompCpu *cpu, uint32_t surf) {
    if (!surf) return;
    if (!g_gl_main_thread_set) {
        g_gl_main_thread = pthread_self();
        g_gl_main_thread_set = 1;
    }
    if (!pthread_equal(pthread_self(), g_gl_main_thread)) {
        g_pending_present_surf = surf;
        g_primary_dirty = 1;
        return;
    }
    g_primary_dirty = 0;
    uint32_t t0 = hal_get_time_ms();
    g_last_present_ms = t0;
    upload_surface_to_hal(cpu, surf);
    uint32_t t1 = hal_get_time_ms();
    hal_draw_backbuffer_2d(mem_r32(cpu, surf + 68));
    int quit = hal_present();
    uint32_t t2 = hal_get_time_ms();
    g_present_count++;
    static uint32_t s_up_ms = 0, s_pr_ms = 0;
    s_up_ms += (uint32_t)(t1 - t0);
    s_pr_ms += (uint32_t)(t2 - t1);
    if (g_perf_last_ms == 0) g_perf_last_ms = t2;
    else if ((uint32_t)(t2 - g_perf_last_ms) >= 2000u) {
        uint32_t dt = t2 - g_perf_last_ms;
        double fps = (double)g_present_count * 1000.0 / (double)dt;
        double ops = (double)g_blt_count * 1000.0 / (double)dt;
        double avg_up = g_present_count ? (double)s_up_ms / (double)g_present_count : 0.0;
        double avg_pr = g_present_count ? (double)s_pr_ms / (double)g_present_count : 0.0;
#ifdef __PS4__
        {
            extern void ps4_trace(const char *msg);
            char pm[160];
            snprintf(pm, sizeof(pm), "[ps4-perf] %.1f fps, %.1f ops/s | up=%.1fms pres=%.1fms (dt=%ums)",
                     fps, ops, avg_up, avg_pr, dt);
            ps4_trace(pm);
        }
#else
        fprintf(stderr, "[perf] %.1f presents/s, %.1f primary-ops/s | up=%.1fms pres=%.1fms (dt=%ums)\n",
                fps, ops, avg_up, avg_pr, dt);
#endif
        g_present_count = 0;
        g_blt_count = 0;
        s_up_ms = 0;
        s_pr_ms = 0;
        g_perf_last_ms = t2;
    }
    if (quit) { cpu->halted = 1; cpu->exit_code = 0; }
}

static void mark_primary_dirty(RecompCpu *cpu, uint32_t surf) {
    g_blt_count++;
    g_primary_dirty = 1;
    if (!g_gl_main_thread_set) {
        g_gl_main_thread = pthread_self();
        g_gl_main_thread_set = 1;
    }
    if (!pthread_equal(pthread_self(), g_gl_main_thread)) {
        g_pending_present_surf = surf;
        return;
    }
    uint32_t now = hal_get_time_ms();
    if ((uint32_t)(now - g_last_present_ms) >= 16u) {
        flush_primary_present(cpu, surf);
    }
}

static void present_surface_or_defer(RecompCpu *cpu, uint32_t surf) {
    flush_primary_present(cpu, surf);
}

void recomp_com_present_pending(RecompCpu *cpu) {
    if (!g_gl_main_thread_set || !pthread_equal(pthread_self(), g_gl_main_thread)) return;
    uint32_t surf = g_pending_present_surf;
    if (surf) {
        g_pending_present_surf = 0;
        flush_primary_present(cpu, surf);
        return;
    }
    if (g_primary_dirty && g_primary_surf) {
        uint32_t now = hal_get_time_ms();
        if ((uint32_t)(now - g_last_present_ms) >= 15u) {
            flush_primary_present(cpu, g_primary_surf);
        }
    }
}

/* Decode D3D7 FVF pre-transformed vertices into HalVertex[] */
static HalVertex *g_vbuf = NULL;
static uint32_t   g_vbuf_cap = 0;

static void dispatch_draw(RecompCpu *cpu, uint32_t ptype, uint32_t fvf,
                          uint32_t vptr, uint32_t vcnt,
                          uint32_t iptr, uint32_t icnt) {
    if (!vptr || vcnt == 0 || vcnt > 65536u) return;
    /* Only XYZRHW (0x004) or XYZ (0x002) supported here */
    uint32_t pos_type = fvf & 0x0Eu;
    uint32_t stride = (pos_type == 0x04u) ? 16u : 12u;
    if (fvf & 0x10u) stride += 12u; /* NORMAL */
    uint32_t off_diff = stride;
    if (fvf & 0x40u) stride += 4u;  /* DIFFUSE */
    uint32_t off_spec = stride;
    if (fvf & 0x80u) stride += 4u;  /* SPECULAR */
    uint32_t off_tex = stride;
    uint32_t ntex = (fvf >> 8) & 0xFu;
    stride += ntex * 8u;

    if (vcnt > g_vbuf_cap) {
        g_vbuf_cap = vcnt + 256u;
        g_vbuf = (HalVertex *)realloc(g_vbuf, g_vbuf_cap * sizeof(HalVertex));
    }
    if (!g_vbuf) return;

    for (uint32_t i = 0; i < vcnt; ++i) {
        uint32_t va = vptr + i * stride;
        HalVertex *v = &g_vbuf[i];
        v->x = mem_rf32(cpu, va + 0);
        v->y = mem_rf32(cpu, va + 4);
        v->z = mem_rf32(cpu, va + 8);
        v->rhw = (pos_type == 0x04u) ? mem_rf32(cpu, va + 12) : 1.0f;
        v->diffuse = (fvf & 0x40u) ? mem_r32(cpu, va + off_diff) : 0xFFFFFFFFu;
        v->specular = (fvf & 0x80u) ? mem_r32(cpu, va + off_spec) : 0xFFFFFFFFu;
        if (ntex >= 1u) {
            v->u = mem_rf32(cpu, va + off_tex + 0);
            v->v = mem_rf32(cpu, va + off_tex + 4);
        } else {
            v->u = 0.0f;
            v->v = 0.0f;
        }
        if (ntex >= 2u) {
            v->u2 = mem_rf32(cpu, va + off_tex + 8);
            v->v2 = mem_rf32(cpu, va + off_tex + 12);
        } else {
            v->u2 = 0.0f;
            v->v2 = 0.0f;
        }
    }

    const uint16_t *idx = (iptr && icnt > 0) ? (const uint16_t *)(cpu->mem + iptr) : NULL;
    hal_draw_tlverts(ptype, g_vbuf, vcnt, idx, icnt);
}

/* --------------------------------------------------------------------------
 * Win32 COM / DirectDraw / DirectInput factory entry points
 * -------------------------------------------------------------------------- */
static uint32_t g_dd_width  = 800;
static uint32_t g_dd_height = 600;
static uint32_t g_dd_bpp    = 8;

void recomp_dd_get_size(uint32_t *w, uint32_t *h) {
    if (w) *w = g_dd_width;
    if (h) *h = g_dd_height;
}

uint32_t recomp_ddraw_enumerate_a(RecompCpu *cpu, uint32_t cb, uint32_t ctx) {
    if (cb) {
        uint32_t desc = recomp_heap_alloc(cpu, 32, 1);
        uint32_t name = recomp_heap_alloc(cpu, 32, 1);
        strcpy((char *)(cpu->mem + desc), "Primary Display Driver");
        strcpy((char *)(cpu->mem + name), "display");
        push32(cpu, ctx); push32(cpu, name); push32(cpu, desc); push32(cpu, 0u);
        push32(cpu, RECOMP_RETURN_SENTINEL);
        recomp_call(cpu, cb);
    }
    return 0;
}

uint32_t recomp_ddraw_enumerate_ex_a(RecompCpu *cpu, uint32_t cb, uint32_t ctx, uint32_t flags) {
    (void)flags;
    if (cb) {
        uint32_t desc = recomp_heap_alloc(cpu, 32, 1);
        uint32_t name = recomp_heap_alloc(cpu, 32, 1);
        strcpy((char *)(cpu->mem + desc), "Primary Display Driver");
        strcpy((char *)(cpu->mem + name), "display");
        push32(cpu, 0u); push32(cpu, ctx); push32(cpu, name); push32(cpu, desc); push32(cpu, 0u);
        push32(cpu, RECOMP_RETURN_SENTINEL);
        recomp_call(cpu, cb);
    }
    return 0;
}

uint32_t recomp_ddraw_create_ex(RecompCpu *cpu, uint32_t guid, uint32_t ppdd, uint32_t iid, uint32_t unk) {
    (void)guid; (void)iid; (void)unk;
    uint32_t dd = make_com_object(cpu, IFACE_DDRAW7, 64);
    if (ppdd) mem_w32(cpu, ppdd, dd);
    return 0;
}

uint32_t recomp_dinput_create_ex(RecompCpu *cpu, uint32_t hinst, uint32_t ver, uint32_t riid, uint32_t ppdi, uint32_t unk) {
    (void)hinst; (void)ver; (void)riid; (void)unk;
    uint32_t di = make_com_object(cpu, IFACE_DINPUT7, 64);
    if (ppdi) mem_w32(cpu, ppdi, di);
    return 0;
}

uint32_t recomp_co_create_instance(RecompCpu *cpu, uint32_t clsid, uint32_t unk, uint32_t ctx, uint32_t riid, uint32_t ppv) {
    (void)unk; (void)ctx; (void)riid;
    uint32_t d0 = clsid ? mem_r32(cpu, clsid) : 0u;
    if (d0 == 0x636B9F10u) {
        uint32_t obj = make_com_object(cpu, IFACE_DDRAW7, 16);
        if (ppv) mem_w32(cpu, ppv, obj);
        return 0;
    }
    if (d0 == 0x47D4D946u) {
        /* CLSID_DirectSound -> return our software-mixed IDirectSound! */
        uint32_t ds = make_com_object(cpu, IFACE_DSOUND, 32);
        if (ppv) mem_w32(cpu, ppv, ds);
        fprintf(stderr, "[dsound] CoCreateInstance(CLSID_DirectSound) -> 0x%08x\n", ds);
        return 0;
    }
    if (ppv) {
        extern void sc2_set_active_cpu(RecompCpu *cpu);
        extern uint32_t sc2_com_tsf_create(void);
        sc2_set_active_cpu(cpu);
        mem_w32(cpu, ppv, sc2_com_tsf_create());
    }
    return 0x80004002u;
}

static void blit_surface_rect(RecompCpu *cpu, uint32_t dst, int dx, int dy,
                              uint32_t src, int sx, int sy, int w, int h, int use_ck) {
    if (!dst || !src) return;
    if (dst + 84u > cpu->mem_size || src + 84u > cpu->mem_size) return;
    int dw = (int)mem_r32(cpu, dst + 16), dh = (int)mem_r32(cpu, dst + 20);
    int sw = (int)mem_r32(cpu, src + 16), sh = (int)mem_r32(cpu, src + 20);
    uint32_t dp = mem_r32(cpu, dst + 24), sp = mem_r32(cpu, src + 24);
    uint32_t dpx = mem_r32(cpu, dst + 28), spx = mem_r32(cpu, src + 28);
    uint32_t bpp = mem_r32(cpu, dst + 32) / 8u;
    if (!dpx || !spx || bpp == 0 || dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return;
    if (w <= 0) w = sw;
    if (h <= 0) h = sh;
    if (dx < 0) { sx -= dx; w += dx; dx = 0; }
    if (dy < 0) { sy -= dy; h += dy; dy = 0; }
    if (sx < 0) { dx -= sx; w += sx; sx = 0; }
    if (sy < 0) { dy -= sy; h += sy; sy = 0; }
    if (dx + w > dw) w = dw - dx;
    if (dy + h > dh) h = dh - dy;
    if (sx + w > sw) w = sw - sx;
    if (sy + h > sh) h = sh - sy;
    if (w <= 0 || h <= 0) return;
    if ((uint64_t)dpx + (uint64_t)(dy + h) * dp > cpu->mem_size) return;
    if ((uint64_t)spx + (uint64_t)(sy + h) * sp > cpu->mem_size) return;
    uint32_t has_ck = use_ck ? mem_r32(cpu, src + 72) : 0u;
    uint32_t ck_lo  = mem_r32(cpu, src + 76);
    uint32_t ck_hi  = mem_r32(cpu, src + 80);
    if (has_ck && bpp == 2u) {
        int skip_zero_pad = (ck_lo == 0x07E0u && ck_hi == 0x07E0u && sw <= 160 && sh <= 160);
        for (int y = 0; y < h; ++y) {
            uint16_t *dr = (uint16_t *)(cpu->mem + dpx + (uint32_t)(dy + y) * dp + (uint32_t)dx * 2u);
            const uint16_t *sr = (const uint16_t *)(cpu->mem + spx + (uint32_t)(sy + y) * sp + (uint32_t)sx * 2u);
            for (int x = 0; x < w; ++x) {
                uint16_t px = sr[x];
                if (skip_zero_pad && px == 0u) continue;
                if (px < ck_lo || px > ck_hi) dr[x] = px;
            }
        }
    } else if (has_ck && bpp == 1u) {
        for (int y = 0; y < h; ++y) {
            uint8_t *dr = cpu->mem + dpx + (uint32_t)(dy + y) * dp + (uint32_t)dx;
            const uint8_t *sr = cpu->mem + spx + (uint32_t)(sy + y) * sp + (uint32_t)sx;
            for (int x = 0; x < w; ++x) {
                uint8_t px = sr[x];
                if (px < ck_lo || px > ck_hi) dr[x] = px;
            }
        }
    } else if (has_ck && bpp == 4u) {
        for (int y = 0; y < h; ++y) {
            uint32_t *dr = (uint32_t *)(cpu->mem + dpx + (uint32_t)(dy + y) * dp + (uint32_t)dx * 4u);
            const uint32_t *sr = (const uint32_t *)(cpu->mem + spx + (uint32_t)(sy + y) * sp + (uint32_t)sx * 4u);
            for (int x = 0; x < w; ++x) {
                uint32_t px = sr[x];
                if (px < ck_lo || px > ck_hi) dr[x] = px;
            }
        }
    } else {
        for (int y = 0; y < h; ++y) {
            memcpy(cpu->mem + dpx + (uint32_t)(dy + y) * dp + (uint32_t)dx * bpp,
                   cpu->mem + spx + (uint32_t)(sy + y) * sp + (uint32_t)sx * bpp,
                   (uint32_t)w * bpp);
        }
    }
}

/* Audiere Ogg music factory — all objects must be valid COM objects inside arena */
uint32_t recomp_dsound_create(RecompCpu *cpu, uint32_t lpcGuid, uint32_t ppDS, uint32_t pUnkOuter) {
    (void)lpcGuid; (void)pUnkOuter;
    uint32_t ds = make_com_object(cpu, IFACE_DSOUND, 32);
    if (ppDS) mem_w32(cpu, ppDS, ds);
    fprintf(stderr, "[dsound] DirectSoundCreate -> 0x%08x\n", ds);
    return 0; /* DS_OK */
}

uint32_t recomp_audiere_open_device(RecompCpu *cpu, uint32_t name, uint32_t params) {
    (void)name; (void)params;
    uint32_t dev = make_com_object(cpu, IFACE_AUDIERE_STREAM, 32);
    fprintf(stderr, "[audiere] OpenDevice -> 0x%08x\n", dev);
    return dev;
}

uint32_t recomp_audiere_open_sample_source(RecompCpu *cpu, uint32_t filename, uint32_t fmt) {
    (void)fmt;
    if (!filename || filename >= cpu->mem_size) return 0;
    const char *fn = (const char *)(cpu->mem + filename);
    uint32_t obj = make_com_object(cpu, IFACE_AUDIERE_SOURCE, 288);
    snprintf((char *)(cpu->mem + obj + 32), 256, "%s", fn);
    fprintf(stderr, "[audiere] OpenSampleSource(\"%s\") -> 0x%08x\n", fn, obj);
    return obj;
}

uint32_t recomp_audiere_open_sound(RecompCpu *cpu, uint32_t dev, uint32_t src, uint32_t streaming) {
    (void)cpu; (void)dev; (void)src; (void)streaming;
    return 0;
}

static uint32_t create_surface_obj(RecompCpu *cpu, uint32_t w, uint32_t h, uint32_t bpp) {
    if (w == 0) w = 640;
    if (h == 0) h = 480;
    if (bpp == 0) bpp = 16;
    uint32_t obj = make_com_object(cpu, IFACE_DDSURF7, 96);
    uint32_t pitch = w * (bpp / 8u);
    uint32_t pixels = recomp_heap_alloc(cpu, pitch * h, 1);
    mem_w32(cpu, obj + 16, w);
    mem_w32(cpu, obj + 20, h);
    mem_w32(cpu, obj + 24, pitch);
    mem_w32(cpu, obj + 28, pixels);
    mem_w32(cpu, obj + 32, bpp);
    mem_w32(cpu, obj + 68, hal_alloc_texture_id());
    return obj;
}

/* --------------------------------------------------------------------------
 * COM vtable method dispatch
 * -------------------------------------------------------------------------- */
void recomp_com_dispatch(RecompCpu *cpu, uint32_t com_index) {
    uint32_t iface = com_index / COM_SLOTS_PER_IFACE;
    uint32_t slot  = com_index % COM_SLOTS_PER_IFACE;
    uint32_t self  = arg32(cpu, 0);

    if (iface != IFACE_AUDIERE_STREAM && iface != IFACE_AUDIERE_SOURCE) {
        if (slot == 1) { /* AddRef */
            uint32_t rc = mem_r32(cpu, self + 4) + 1u;
            mem_w32(cpu, self + 4, rc);
            stdcall_ret(cpu, 1, rc);
            return;
        }
        if (slot == 2) { /* Release */
            uint32_t rc = mem_r32(cpu, self + 4);
            if (rc > 0) rc--;
            mem_w32(cpu, self + 4, rc);
            if (rc == 0) {
                if (iface == IFACE_DDSURF7 && self != g_primary_backbuf && self != g_primary_surf) {
                    uint32_t px = mem_r32(cpu, self + 28);
                    uint32_t tid = mem_r32(cpu, self + 68);
                    if (tid) hal_free_texture_id(tid);
                    if (px) recomp_heap_free(cpu, px);
                    mem_w32(cpu, self + 28, 0);
                    mem_w32(cpu, self + 68, 0);
                    recomp_heap_free(cpu, self);
                } else if (iface == IFACE_DSBUF) {
                    uint32_t hal_id = mem_r32(cpu, self + 16);
                    uint32_t pcm_va = mem_r32(cpu, self + 20);
                    uint32_t is_dup = mem_r32(cpu, self + 40);
                    if (hal_id > 0 && hal_id < 256) g_ds3d_bufs[hal_id].active = 0;
                    if (hal_id) hal_audio_destroy_buffer(hal_id);
                    if (pcm_va && !is_dup) recomp_heap_free(cpu, pcm_va);
                    recomp_heap_free(cpu, self);
                }
            }
            stdcall_ret(cpu, 1, rc);
            return;
        }
    }

    /* ---- IDirectDraw7 ---- */
    if (iface == IFACE_DDRAW7) {
        switch (slot) {
            case 0: {
                uint32_t riid = arg32(cpu, 1), ppv = arg32(cpu, 2);
                uint32_t d0 = riid ? mem_r32(cpu, riid) : 0u;
                uint32_t out_obj = (d0 == 0x6C14DB80u || d0 == 0xB3A6F3E0u || d0 == 0x9C59509Au || d0 == 0x15E65EC0u)
                                   ? self : make_com_object(cpu, IFACE_D3D7, 64);
                if (ppv) mem_w32(cpu, ppv, out_obj);
                stdcall_ret(cpu, 3, 0);
                return;
            }
            case 4: { /* CreateClipper(this, dwFlags, lplpDDClipper, pUnkOuter) */
                uint32_t ppclip = arg32(cpu, 2);
                uint32_t clip = make_com_object(cpu, IFACE_DDCLIP, 16);
                if (ppclip) mem_w32(cpu, ppclip, clip);
                stdcall_ret(cpu, 4, 0); return;
            }
            case 5: { /* CreatePalette(this, dwFlags, lpColorTable, lplpDDPalette, pUnkOuter) */
                uint32_t lpTable = arg32(cpu, 2), ppPal = arg32(cpu, 3);
                uint32_t pal = make_com_object(cpu, IFACE_DDPAL, 16);
                if (lpTable && lpTable + 1024u < cpu->mem_size) {
                    for (uint32_t i = 0; i < 256u; ++i) {
                        g_dd_palette[i][0] = cpu->mem[lpTable + i * 4u + 0];
                        g_dd_palette[i][1] = cpu->mem[lpTable + i * 4u + 1];
                        g_dd_palette[i][2] = cpu->mem[lpTable + i * 4u + 2];
                        g_dd_palette[i][3] = 255;
                    }
                }
                g_active_palette = pal;
                if (ppPal) mem_w32(cpu, ppPal, pal);
                stdcall_ret(cpu, 5, 0); return;
            }
            case 6: {
                uint32_t pdesc = arg32(cpu, 1), ppsurf = arg32(cpu, 2);
                uint32_t flags = pdesc ? mem_r32(cpu, pdesc + 4) : 0;
                if (pdesc && (flags & 0x1000u) && (mem_r32(cpu, pdesc + 76) & 0x04u)) {
                    /* Reject FOURCC/YUV surfaces (e.g. YUY2) so EA TGQ movie player uses software RGB565 */
                    if (ppsurf) mem_w32(cpu, ppsurf, 0);
                    stdcall_ret(cpu, 4, 0x88760091u); /* DDERR_INVALIDPIXELFORMAT */
                    return;
                }
                uint32_t h = (pdesc && (flags & 0x2u)) ? mem_r32(cpu, pdesc + 8) : g_dd_height;
                uint32_t w = (pdesc && (flags & 0x4u)) ? mem_r32(cpu, pdesc + 12) : g_dd_width;
                if (w == 0 || w > 4096u) w = g_dd_width;
                if (h == 0 || h > 4096u) h = g_dd_height;
                uint32_t bpp = (pdesc && (flags & 0x1000u) && mem_r32(cpu, pdesc + 84)) ? mem_r32(cpu, pdesc + 84) : g_dd_bpp;
                if (bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32) bpp = g_dd_bpp;
                uint32_t caps = pdesc ? mem_r32(cpu, pdesc + 104) : 0;
                uint32_t surf = create_surface_obj(cpu, w, h, bpp);
                if (caps & 0x200u) { g_primary_surf = surf; g_primary_backbuf = 0; } /* DDSCAPS_PRIMARYSURFACE */
                if (pdesc && (flags & 0x1000u) && mem_r32(cpu, pdesc + 72) == 32 && mem_r32(cpu, pdesc + 84) != 0) {
                    memcpy(cpu->mem + surf + 36, cpu->mem + pdesc + 72, 32);
                } else if (bpp == 8) {
                    memset(cpu->mem + surf + 36, 0, 32);
                    mem_w32(cpu, surf + 36 + 0, 32);
                    mem_w32(cpu, surf + 36 + 4, 0x20u); /* DDPF_PALETTEINDEXED8 */
                    mem_w32(cpu, surf + 36 + 12, 8);
                } else {
                    mem_w32(cpu, surf + 36 + 0, 32);
                    mem_w32(cpu, surf + 36 + 4, 0x40u);
                    mem_w32(cpu, surf + 36 + 12, 16);
                    mem_w32(cpu, surf + 36 + 16, 0xF800u);
                    mem_w32(cpu, surf + 36 + 20, 0x07E0u);
                    mem_w32(cpu, surf + 36 + 24, 0x001Fu);
                    mem_w32(cpu, surf + 36 + 28, 0u);
                }
                if (ppsurf) mem_w32(cpu, ppsurf, surf);
                fprintf(stderr, "[ddraw] CreateSurface(%ux%ux%u, caps=0x%x) -> 0x%08x\n", w, h, bpp, caps, surf);
#ifdef __PS4__
                {
                    static int s_ps4_cs = 0;
                    if (s_ps4_cs < 80) {
                        s_ps4_cs++;
                        extern void ps4_trace(const char *);
                        char cs[128];
                        snprintf(cs, sizeof(cs), "[ddraw] CreateSurface(%ux%ux%u, caps=0x%x) -> 0x%08x", w, h, bpp, caps, surf);
                        ps4_trace(cs);
                    }
                }
#endif
                stdcall_ret(cpu, 4, 0);
                return;
            }
            case 8: {
                uint32_t ctx = arg32(cpu, 3), cb = arg32(cpu, 4);
                if (cb) {
                    static const uint32_t modes[][3] = {
                        {640, 480, 8}, {640, 480, 16}, {640, 480, 32},
                        {800, 600, 8}, {800, 600, 16}, {800, 600, 32},
                        {1024, 768, 8}, {1024, 768, 16}, {1024, 768, 32},
                        {1280, 720, 8}, {1280, 720, 16}, {1280, 720, 32},
                        {1280, 1024, 8}, {1280, 1024, 16}, {1280, 1024, 32},
                        {1600, 1200, 16}, {1600, 1200, 32},
                    };
                    uint32_t ddsd = recomp_heap_alloc(cpu, 124, 1);
                    for (size_t i = 0; i < sizeof(modes)/sizeof(modes[0]); ++i) {
                        memset(cpu->mem + ddsd, 0, 124);
                        mem_w32(cpu, ddsd + 0, 124);
                        mem_w32(cpu, ddsd + 4, 0x0000100Eu);
                        mem_w32(cpu, ddsd + 8, modes[i][1]);
                        mem_w32(cpu, ddsd + 12, modes[i][0]);
                        mem_w32(cpu, ddsd + 16, modes[i][0] * (modes[i][2] / 8u));
                        mem_w32(cpu, ddsd + 72, 32);
                        mem_w32(cpu, ddsd + 76, 0x40u);
                        mem_w32(cpu, ddsd + 84, modes[i][2]);
                        if (modes[i][2] == 32) {
                            mem_w32(cpu, ddsd + 88, 0x00FF0000u);
                            mem_w32(cpu, ddsd + 92, 0x0000FF00u);
                            mem_w32(cpu, ddsd + 96, 0x000000FFu);
                        } else {
                            mem_w32(cpu, ddsd + 88, 0xF800u);
                            mem_w32(cpu, ddsd + 92, 0x07E0u);
                            mem_w32(cpu, ddsd + 96, 0x001Fu);
                        }
                        push32(cpu, ctx); push32(cpu, ddsd);
                        push32(cpu, RECOMP_RETURN_SENTINEL);
                        recomp_call(cpu, cb);
                        if (cpu->eax == 0) break;
                    }
                }
                stdcall_ret(cpu, 5, 0);
                return;
            }
            case 11: {
                uint32_t hal = arg32(cpu, 1), hel = arg32(cpu, 2);
                if (hal) {
                    uint32_t sz = mem_r32(cpu, hal);
                    if (sz > 4 && sz <= 512) memset(cpu->mem + hal + 4, 0, sz - 4);
                    mem_w32(cpu, hal + 4, 0x85C07FC1u);
                    mem_w32(cpu, hal + 32, 64u << 20);
                    mem_w32(cpu, hal + 36, 64u << 20);
                }
                if (hel) {
                    uint32_t sz = mem_r32(cpu, hel);
                    if (sz > 4 && sz <= 512) memset(cpu->mem + hel + 4, 0, sz - 4);
                }
                stdcall_ret(cpu, 3, 0); return;
            }
            case 12: { /* GetDisplayMode */
                uint32_t ddsd = arg32(cpu, 1);
                if (ddsd) {
                    mem_w32(cpu, ddsd + 4, 0x0000100Eu);
                    mem_w32(cpu, ddsd + 8, g_dd_height);
                    mem_w32(cpu, ddsd + 12, g_dd_width);
                    mem_w32(cpu, ddsd + 16, g_dd_width * (g_dd_bpp / 8u));
                    mem_w32(cpu, ddsd + 72, 32);
                    mem_w32(cpu, ddsd + 76, 0x40u); /* DDPF_RGB */
                    mem_w32(cpu, ddsd + 84, g_dd_bpp);
                    mem_w32(cpu, ddsd + 88, g_dd_bpp == 32 ? 0x00FF0000u : 0xF800u);
                    mem_w32(cpu, ddsd + 92, g_dd_bpp == 32 ? 0x0000FF00u : 0x07E0u);
                    mem_w32(cpu, ddsd + 96, g_dd_bpp == 32 ? 0x000000FFu : 0x001Fu);
                }
                stdcall_ret(cpu, 2, 0); return;
            }
            case 13: { /* GetFourCCCodes(this, lpNumCodes, lpCodes) -> 0 YUV overlay codes (software RGB path) */
                uint32_t pnum = arg32(cpu, 1);
                if (pnum) mem_w32(cpu, pnum, 0u);
                stdcall_ret(cpu, 3, 0); return;
            }
            case 17: { /* GetVerticalBlankStatus(this, lpbIsInVB) */
                uint32_t pb = arg32(cpu, 1);
                if (pb) mem_w32(cpu, pb, 1u);
                stdcall_ret(cpu, 2, 0); return;
            }
            case 19: stdcall_ret(cpu, 1, 0); return;
            case 20: stdcall_ret(cpu, 3, 0); return;
            case 21: { /* IDirectDraw1::SetDisplayMode(this, w, h, bpp) */
                uint32_t w = arg32(cpu, 1), h = arg32(cpu, 2), bpp = arg32(cpu, 3);
                fprintf(stderr, "[ddraw] SetDisplayMode(%ux%ux%u)\n", w, h, bpp);
#ifdef __PS4__
                {
                    extern void ps4_trace(const char *);
                    char sm[96];
                    snprintf(sm, sizeof(sm), "[ddraw] SetDisplayMode(%ux%ux%u)", w, h, bpp);
                    ps4_trace(sm);
                }
#endif
                if (w > 0 && w <= 4096u) g_dd_width = w;
                if (h > 0 && h <= 4096u) g_dd_height = h;
                if (bpp == 8 || bpp == 16 || bpp == 24 || bpp == 32) g_dd_bpp = bpp;
                if (w > 0 && h > 0) hal_set_viewport(0, 0, (int)w, (int)h);
                stdcall_ret(cpu, 4, 0); return;
            }
            case 22: stdcall_ret(cpu, 3, 0); return; /* WaitForVerticalBlank */
            case 23: {
                uint32_t pt = arg32(cpu, 2), pf = arg32(cpu, 3);
                if (pt) mem_w32(cpu, pt, 64u << 20);
                if (pf) mem_w32(cpu, pf, 64u << 20);
                stdcall_ret(cpu, 4, 0); return;
            }
            case 27: {
                uint32_t pid = arg32(cpu, 1);
                if (pid) {
                    /* DDDEVICEIDENTIFIER (DDraw4) is 1064 bytes (512+512+8+16+16);
                     * writing 1072 bytes overflows DDraw4 callers' stack frames! */
                    memset(cpu->mem + pid, 0, 1064);
                    strcpy((char *)(cpu->mem + pid), "ps4ddraw.dll");
                    strcpy((char *)(cpu->mem + pid + 512), "PS4 EutherPort Display Driver");
                }
                stdcall_ret(cpu, 3, 0); return;
            }
        }
    }

    /* ---- IDirect3D7 ---- */
    if (iface == IFACE_D3D7) {
        switch (slot) {
            case 3: {
                /* IDirect3D3::EnumDevices(this, cb, ctx) — 3 args.
                 * Return DD_OK with 0 HW devices so DK2 cleanly runs its built-in Software3D renderer. */
                stdcall_ret(cpu, 3, 0); return;
            }
            case 4: {
                /* IDirect3D1::EnumDevices(this, lpEnumDevicesCallback, lpUserArg) — 3 args.
                 * Return DD_OK with 0 HW devices so DK2 cleanly selects its built-in Software3D renderer. */
                stdcall_ret(cpu, 3, 0); return;
            }
            case 6: {
                uint32_t cb = arg32(cpu, 2), ctx = arg32(cpu, 3);
                if (cb) {
                    uint32_t pf = recomp_heap_alloc(cpu, 32, 1);
                    mem_w32(cpu, pf + 0, 32); mem_w32(cpu, pf + 4, 0x400u);
                    mem_w32(cpu, pf + 12, 16); mem_w32(cpu, pf + 20, 0xFFFFu);
                    push32(cpu, ctx); push32(cpu, pf);
                    push32(cpu, RECOMP_RETURN_SENTINEL);
                    recomp_call(cpu, cb);
                }
                stdcall_ret(cpu, 4, 0); return;
            }
        }
    }

    /* ---- IDirect3DDevice7 ---- */
    if (iface == IFACE_D3DDEV7) {
        switch (slot) {
            case 3: {
                uint32_t d = arg32(cpu, 1);
                if (d) {
                    memset(cpu->mem + d, 0, 236);
                    mem_w32(cpu, d + 0, 0x001BFFFFu);
                    mem_w32(cpu, d + 60, 56);
                    mem_w32(cpu, d + 64, 0xFFFFFFFFu);
                    mem_w32(cpu, d + 68, 0xFFFFFFFFu);
                    mem_w32(cpu, d + 116, 0x0500u);
                    mem_w32(cpu, d + 120, 0x0400u);
                    mem_w32(cpu, d + 188, 1024);
                    mem_w32(cpu, d + 192, 1024);
                    mem_w32(cpu, d + 220, 8);
                }
                stdcall_ret(cpu, 2, 0); return;
            }
            case 4: {
                uint32_t cb = arg32(cpu, 1), ctx = arg32(cpu, 2);
                if (cb) {
                    static const uint32_t fmts[][6] = {
                        {0x40u, 16, 0xF800u, 0x07E0u, 0x001Fu, 0x0000u},
                        {0x41u, 16, 0x7C00u, 0x03E0u, 0x001Fu, 0x8000u},
                        {0x41u, 16, 0x0F00u, 0x00F0u, 0x000Fu, 0xF000u},
                    };
                    uint32_t pf = recomp_heap_alloc(cpu, 32, 1);
                    for (size_t i = 0; i < sizeof(fmts)/sizeof(fmts[0]); ++i) {
                        mem_w32(cpu, pf + 0, 32); mem_w32(cpu, pf + 4, fmts[i][0]);
                        mem_w32(cpu, pf + 12, fmts[i][1]); mem_w32(cpu, pf + 16, fmts[i][2]);
                        mem_w32(cpu, pf + 20, fmts[i][3]); mem_w32(cpu, pf + 24, fmts[i][4]);
                        mem_w32(cpu, pf + 28, fmts[i][5]);
                        push32(cpu, ctx); push32(cpu, pf);
                        push32(cpu, RECOMP_RETURN_SENTINEL);
                        recomp_call(cpu, cb);
                        if (cpu->eax == 0) break;
                    }
                }
                stdcall_ret(cpu, 3, 0); return;
            }
            case 5: stdcall_ret(cpu, 1, 0); return; /* BeginScene */
            case 6: stdcall_ret(cpu, 1, 0); return; /* EndScene */
            case 7: {
                uint32_t pp = arg32(cpu, 1);
                if (pp) mem_w32(cpu, pp, make_com_object(cpu, IFACE_D3D7, 64));
                stdcall_ret(cpu, 2, 0); return;
            }
            case 8: stdcall_ret(cpu, 3, 0); return;
            case 9: {
                uint32_t pp = arg32(cpu, 1);
                if (!g_primary_backbuf) g_primary_backbuf = create_surface_obj(cpu, 640, 480, 16);
                mem_w32(cpu, g_primary_backbuf + 4, mem_r32(cpu, g_primary_backbuf + 4) + 1u);
                if (pp) mem_w32(cpu, pp, g_primary_backbuf);
                stdcall_ret(cpu, 2, 0); return;
            }
            case 10: { /* Clear(this, count, rects, flags, color, z, stencil) */
                uint32_t flags = arg32(cpu, 3), color = arg32(cpu, 4), zbits = arg32(cpu, 5);
                float zf;
                memcpy(&zf, &zbits, 4);
                hal_clear(flags, color, zf);
                stdcall_ret(cpu, 7, 0); return;
            }
            case 11: stdcall_ret(cpu, 3, 0); return;
            case 12: stdcall_ret(cpu, 3, 0); return;
            case 13: { /* SetViewport */
                uint32_t vp = arg32(cpu, 1);
                if (vp) {
                    hal_set_viewport((int)mem_r32(cpu, vp + 0), (int)mem_r32(cpu, vp + 4),
                                     (int)mem_r32(cpu, vp + 8), (int)mem_r32(cpu, vp + 12));
                }
                stdcall_ret(cpu, 2, 0); return;
            }
            case 14: stdcall_ret(cpu, 3, 0); return;
            case 15: {
                uint32_t vp = arg32(cpu, 1);
                if (vp) {
                    mem_w32(cpu, vp + 0, 0); mem_w32(cpu, vp + 4, 0);
                    mem_w32(cpu, vp + 8, 640); mem_w32(cpu, vp + 12, 480);
                    mem_wf32(cpu, vp + 16, 0.0f); mem_wf32(cpu, vp + 20, 1.0f);
                }
                stdcall_ret(cpu, 2, 0); return;
            }
            case 16: stdcall_ret(cpu, 2, 0); return;
            case 18: stdcall_ret(cpu, 3, 0); return;
            case 20: { /* SetRenderState */
                hal_set_render_state(arg32(cpu, 1), arg32(cpu, 2));
                stdcall_ret(cpu, 3, 0); return;
            }
            case 21: {
                uint32_t p = arg32(cpu, 2);
                if (p) mem_w32(cpu, p, 0);
                stdcall_ret(cpu, 3, 0); return;
            }
            case 25: { /* DrawPrimitive(this, ptype, fvf, verts, count, flags) */
                static int s_dp = 0;
                if (s_dp < 3) {
                    s_dp++;
                    fprintf(stderr, "[d3d7] DrawPrimitive #%d ret=0x%08x fvf=0x%x vcnt=%u\n",
                            s_dp, mem_r32(cpu, cpu->esp), arg32(cpu, 2), arg32(cpu, 4));
                }
                dispatch_draw(cpu, arg32(cpu, 1), arg32(cpu, 2), arg32(cpu, 3), arg32(cpu, 4), 0, 0);
                stdcall_ret(cpu, 6, 0); return;
            }
            case 26: { /* DrawIndexedPrimitive(this, ptype, fvf, verts, vcnt, idx, icnt, flags) */
                dispatch_draw(cpu, arg32(cpu, 1), arg32(cpu, 2), arg32(cpu, 3), arg32(cpu, 4),
                              arg32(cpu, 5), arg32(cpu, 6));
                stdcall_ret(cpu, 8, 0); return;
            }
            case 35: { /* SetTexture(this, stage, texSurf) */
                uint32_t stage = arg32(cpu, 1), surf = arg32(cpu, 2);
                uint32_t tid = surf ? mem_r32(cpu, surf + 68) : 0u;
                hal_set_texture((int)stage, tid);
                stdcall_ret(cpu, 3, 0); return;
            }
            case 37: { /* SetTextureStageState */
                hal_set_texture_stage_state((int)arg32(cpu, 1), arg32(cpu, 2), arg32(cpu, 3));
                stdcall_ret(cpu, 4, 0); return;
            }
            case 38: {
                uint32_t p = arg32(cpu, 1);
                if (p) mem_w32(cpu, p, 1);
                stdcall_ret(cpu, 2, 0); return;
            }
            case 42: { /* Load(this, dstTex, dstPt, srcTex, srcRc, flags) */
                uint32_t dst = arg32(cpu, 1), dpt = arg32(cpu, 2), src = arg32(cpu, 3), srcrc = arg32(cpu, 4);
                int dx = dpt ? (int)mem_r32(cpu, dpt + 0) : 0;
                int dy = dpt ? (int)mem_r32(cpu, dpt + 4) : 0;
                int sx = srcrc ? (int)mem_r32(cpu, srcrc + 0) : 0;
                int sy = srcrc ? (int)mem_r32(cpu, srcrc + 4) : 0;
                int sw = srcrc ? ((int)mem_r32(cpu, srcrc + 8) - sx) : 0;
                int sh = srcrc ? ((int)mem_r32(cpu, srcrc + 12) - sy) : 0;
                blit_surface_rect(cpu, dst, dx, dy, src, sx, sy, sw, sh, 0);
                stdcall_ret(cpu, 6, 0); return;
            }
            case 43: stdcall_ret(cpu, 3, 0); return;
        }
    }

    /* ---- IDirectDrawSurface7 ---- */
    if (iface == IFACE_DDSURF7) {
        switch (slot) {
            case 0: {
                uint32_t ppv = arg32(cpu, 2);
                mem_w32(cpu, self + 4, mem_r32(cpu, self + 4) + 1u);
                if (ppv) mem_w32(cpu, ppv, self);
                stdcall_ret(cpu, 3, 0); return;
            }
            case 3: stdcall_ret(cpu, 2, 0); return;
            case 5: { /* Blt(this, dstRc, src, srcRc, flags, fx) */
                uint32_t drc = arg32(cpu, 1), src = arg32(cpu, 2), srcrc = arg32(cpu, 3);
                uint32_t bflags = arg32(cpu, 4), fx = arg32(cpu, 5);
                int dx = drc ? (int)mem_r32(cpu, drc + 0) : 0;
                int dy = drc ? (int)mem_r32(cpu, drc + 4) : 0;
                if ((bflags & 0x00000400u) && fx) { /* DDBLT_COLORFILL */
                    uint32_t fill = mem_r32(cpu, fx + 80); /* DDBLTFX.dwFillColor */
                    int dw = (int)mem_r32(cpu, self + 16), dh = (int)mem_r32(cpu, self + 20);
                    int rx = drc ? dx : 0, ry = drc ? dy : 0;
                    int rw = drc ? ((int)mem_r32(cpu, drc + 8) - rx) : dw;
                    int rh = drc ? ((int)mem_r32(cpu, drc + 12) - ry) : dh;
                    if (rx < 0) { rw += rx; rx = 0; }
                    if (ry < 0) { rh += ry; ry = 0; }
                    if (rx + rw > dw) rw = dw - rx;
                    if (ry + rh > dh) rh = dh - ry;
                    uint32_t dp = mem_r32(cpu, self + 24), dpx = mem_r32(cpu, self + 28);
                    uint32_t bpp = mem_r32(cpu, self + 32) / 8u;
                    if (dpx && rw > 0 && rh > 0) {
                        for (int y = 0; y < rh; ++y) {
                            uint8_t *row = cpu->mem + dpx + (uint32_t)(ry + y) * dp + (uint32_t)rx * bpp;
                            if (bpp == 2u) {
                                uint16_t *r16 = (uint16_t *)row;
                                uint16_t c16 = (uint16_t)fill;
                                for (int x = 0; x < rw; ++x) r16[x] = c16;
                            } else if (bpp == 1u) {
                                memset(row, (int)(fill & 0xFFu), (size_t)rw);
                            } else if (bpp == 4u) {
                                uint32_t *r32 = (uint32_t *)row;
                                for (int x = 0; x < rw; ++x) r32[x] = fill;
                            }
                        }
                    }
                } else if (src) {
                    int sx = srcrc ? (int)mem_r32(cpu, srcrc + 0) : 0;
                    int sy = srcrc ? (int)mem_r32(cpu, srcrc + 4) : 0;
                    int sw = srcrc ? ((int)mem_r32(cpu, srcrc + 8) - sx) : (int)mem_r32(cpu, src + 16);
                    int sh = srcrc ? ((int)mem_r32(cpu, srcrc + 12) - sy) : (int)mem_r32(cpu, src + 20);
                    int dw_rc = drc ? ((int)mem_r32(cpu, drc + 8) - dx) : (int)mem_r32(cpu, self + 16);
                    int dh_rc = drc ? ((int)mem_r32(cpu, drc + 12) - dy) : (int)mem_r32(cpu, self + 20);
                    if (sw > 0 && sh > 0 && dw_rc > 0 && dh_rc > 0 && (dw_rc != sw || dh_rc != sh) &&
                        mem_r32(cpu, self + 32) == 16u && mem_r32(cpu, src + 32) == 16u) {
                        /* Stretched 16-bit Blt (used by EA TGQ movies e.g. 320x480 -> 640x480) */
                        int dst_w = (int)mem_r32(cpu, self + 16), dst_h = (int)mem_r32(cpu, self + 20);
                        int src_w = (int)mem_r32(cpu, src + 16),  src_h = (int)mem_r32(cpu, src + 20);
                        uint32_t dp = mem_r32(cpu, self + 24), sp = mem_r32(cpu, src + 24);
                        uint32_t dpx = mem_r32(cpu, self + 28), spx = mem_r32(cpu, src + 28);
                        if (dpx && spx) {
                            for (int y = 0; y < dh_rc; ++y) {
                                int ty = dy + y;
                                if (ty < 0 || ty >= dst_h) continue;
                                int fy = sy + (y * sh) / dh_rc;
                                if (fy < 0 || fy >= src_h) continue;
                                uint16_t *dr = (uint16_t *)(cpu->mem + dpx + (uint32_t)ty * dp);
                                const uint16_t *sr = (const uint16_t *)(cpu->mem + spx + (uint32_t)fy * sp);
                                for (int x = 0; x < dw_rc; ++x) {
                                    int tx = dx + x;
                                    if (tx < 0 || tx >= dst_w) continue;
                                    int fx2 = sx + (x * sw) / dw_rc;
                                    if (fx2 >= 0 && fx2 < src_w) dr[tx] = sr[fx2];
                                }
                            }
                        }
                    } else {
                        blit_surface_rect(cpu, self, dx, dy, src, sx, sy, sw, sh, (bflags & 0x8000u) != 0);
                    }
                }
                if (self == g_primary_surf) {
                    mark_primary_dirty(cpu, self);
                }
                stdcall_ret(cpu, 6, 0); return;
            }
            case 7: { /* BltFast(this, x, y, src, srcRc, trans) */
                int dx = (int)arg32(cpu, 1), dy = (int)arg32(cpu, 2);
                uint32_t src = arg32(cpu, 3), srcrc = arg32(cpu, 4);
                uint32_t trans = arg32(cpu, 5);
                int sx = srcrc ? (int)mem_r32(cpu, srcrc + 0) : 0;
                int sy = srcrc ? (int)mem_r32(cpu, srcrc + 4) : 0;
                int sw = srcrc ? ((int)mem_r32(cpu, srcrc + 8) - sx) : 0;
                int sh = srcrc ? ((int)mem_r32(cpu, srcrc + 12) - sy) : 0;
                if (src) blit_surface_rect(cpu, self, dx, dy, src, sx, sy, sw, sh, (trans & 0x1u) != 0);
                if (self == g_primary_surf) {
                    mark_primary_dirty(cpu, self);
                }
                stdcall_ret(cpu, 6, 0); return;
            }
            case 11: { /* Flip(this, target, flags) */
                uint32_t bbsurf = g_primary_backbuf ? g_primary_backbuf : self;
                if (g_primary_backbuf && g_primary_backbuf != self) {
                    uint32_t p_pri = mem_r32(cpu, self + 28);
                    uint32_t p_bb  = mem_r32(cpu, g_primary_backbuf + 28);
                    mem_w32(cpu, self + 28, p_bb);
                    mem_w32(cpu, g_primary_backbuf + 28, p_pri);
                    bbsurf = self;
                }
                present_surface_or_defer(cpu, bbsurf);
                stdcall_ret(cpu, 3, 0); return;
            }
            case 12: {
                uint32_t pps = arg32(cpu, 2);
                if (!g_primary_backbuf) {
                    uint32_t sbpp = mem_r32(cpu, self + 32);
                    if (sbpp != 8 && sbpp != 16 && sbpp != 24 && sbpp != 32) sbpp = g_dd_bpp;
                    g_primary_backbuf = create_surface_obj(cpu, mem_r32(cpu, self + 16), mem_r32(cpu, self + 20), sbpp);
                    memcpy(cpu->mem + g_primary_backbuf + 36, cpu->mem + self + 36, 32);
                }
                mem_w32(cpu, g_primary_backbuf + 4, mem_r32(cpu, g_primary_backbuf + 4) + 1u);
                if (pps) mem_w32(cpu, pps, g_primary_backbuf);
                stdcall_ret(cpu, 3, 0); return;
            }
            case 21: {
                uint32_t pf = arg32(cpu, 1);
                if (pf) memcpy(cpu->mem + pf, cpu->mem + self + 36, 32);
                stdcall_ret(cpu, 2, 0); return;
            }
            case 22: { /* GetSurfaceDesc */
                uint32_t d = arg32(cpu, 1);
                if (d) {
                    mem_w32(cpu, d + 4, 0x0000100Fu); /* DDSD_CAPS|HEIGHT|WIDTH|PITCH|PIXELFORMAT */
                    mem_w32(cpu, d + 8, mem_r32(cpu, self + 20));
                    mem_w32(cpu, d + 12, mem_r32(cpu, self + 16));
                    mem_w32(cpu, d + 16, mem_r32(cpu, self + 24));
                    mem_w32(cpu, d + 36, mem_r32(cpu, self + 28)); /* lpSurface */
                    memcpy(cpu->mem + d + 72, cpu->mem + self + 36, 32);
                }
                stdcall_ret(cpu, 2, 0); return;
            }
            case 24: stdcall_ret(cpu, 1, 0); return;
            case 25: { /* Lock(this, lpDestRect, lpDDSurfaceDesc, dwFlags, hEvent) */
                uint32_t rc = arg32(cpu, 1), d = arg32(cpu, 2);
                if (d) {
                    uint32_t pitch = mem_r32(cpu, self + 24);
                    uint32_t pixels = mem_r32(cpu, self + 28);
                    uint32_t bpp = mem_r32(cpu, self + 32) / 8u;
                    if (rc) {
                        pixels += mem_r32(cpu, rc + 4) * pitch + mem_r32(cpu, rc + 0) * bpp;
                    }
                    mem_w32(cpu, d + 8, mem_r32(cpu, self + 20));
                    mem_w32(cpu, d + 12, mem_r32(cpu, self + 16));
                    mem_w32(cpu, d + 16, pitch);
                    mem_w32(cpu, d + 36, pixels);
                    memcpy(cpu->mem + d + 72, cpu->mem + self + 36, 32);
                }
                stdcall_ret(cpu, 5, 0); return;
            }
            case 13: stdcall_ret(cpu, 2, 0); return; /* GetBltStatus */
            case 14: { /* GetCaps(this, lpDDSCaps) */
                uint32_t pcaps = arg32(cpu, 1);
                if (pcaps) mem_w32(cpu, pcaps, mem_r32(cpu, self + 64));
                stdcall_ret(cpu, 2, 0); return;
            }
            case 15: { /* GetClipper(this, lplpDDClipper) */
                uint32_t pp = arg32(cpu, 1);
                if (pp) mem_w32(cpu, pp, 0);
                stdcall_ret(cpu, 2, 0x8876024Eu); return; /* DDERR_NOCLIPPERATTACHED */
            }
            case 18: stdcall_ret(cpu, 2, 0); return; /* GetFlipStatus */
            case 16: { /* GetColorKey(this, flags, pKey) */
                uint32_t pkey = arg32(cpu, 2);
                if (pkey && mem_r32(cpu, self + 72)) {
                    mem_w32(cpu, pkey + 0, mem_r32(cpu, self + 76));
                    mem_w32(cpu, pkey + 4, mem_r32(cpu, self + 80));
                    stdcall_ret(cpu, 3, 0); return;
                }
                stdcall_ret(cpu, 3, 0x887601AEu); return; /* DDERR_NOCOLORKEY */
            }
            case 19: { /* GetPalette */
                uint32_t ppp = arg32(cpu, 1);
                if (ppp) mem_w32(cpu, ppp, g_active_palette);
                stdcall_ret(cpu, 2, 0); return;
            }
            case 27: stdcall_ret(cpu, 1, 0); return; /* Restore */
            case 28: stdcall_ret(cpu, 2, 0); return; /* SetClipper */
            case 29: { /* SetColorKey(this, flags, pKey) */
                uint32_t pkey = arg32(cpu, 2);
                if (pkey) {
                    mem_w32(cpu, self + 72, 1u);
                    mem_w32(cpu, self + 76, mem_r32(cpu, pkey + 0));
                    mem_w32(cpu, self + 80, mem_r32(cpu, pkey + 4));
                } else {
                    mem_w32(cpu, self + 72, 0u);
                }
                stdcall_ret(cpu, 3, 0); return;
            }
            case 8: stdcall_ret(cpu, 3, 0); return; /* DeleteAttachedSurface */
            case 17: { /* GetDC(this, lphDC) */
                uint32_t phdc = arg32(cpu, 1);
                if (phdc) mem_w32(cpu, phdc, 0x44430002u);
                stdcall_ret(cpu, 2, 0); return;
            }
            case 26: stdcall_ret(cpu, 2, 0); return; /* ReleaseDC */
            case 31: { /* SetPalette */
                g_active_palette = arg32(cpu, 1);
                stdcall_ret(cpu, 2, 0); return;
            }
            case 32: { /* Unlock(this, rc) */
                if (self == g_primary_surf) {
                    mark_primary_dirty(cpu, self);
                }
                stdcall_ret(cpu, 2, 0); return;
            }
            case 36: {
                uint32_t pp = arg32(cpu, 1);
                if (pp) mem_w32(cpu, pp, make_com_object(cpu, IFACE_DDRAW7, 64));
                stdcall_ret(cpu, 2, 0); return;
            }
        }
    }

    /* ---- IDirectDrawPalette ---- */
    if (iface == IFACE_DDPAL) {
        switch (slot) {
            case 3: { /* GetCaps */
                uint32_t pc = arg32(cpu, 1);
                if (pc) mem_w32(cpu, pc, 0x04u); /* DDPCAPS_8BIT */
                stdcall_ret(cpu, 2, 0); return;
            }
            case 4: { /* GetEntries(this, flags, base, count, lpEntries) */
                uint32_t base = arg32(cpu, 2), cnt = arg32(cpu, 3), out = arg32(cpu, 4);
                if (out) {
                    for (uint32_t i = 0; i < cnt && base + i < 256u; ++i) {
                        cpu->mem[out + i * 4u + 0] = g_dd_palette[base + i][0];
                        cpu->mem[out + i * 4u + 1] = g_dd_palette[base + i][1];
                        cpu->mem[out + i * 4u + 2] = g_dd_palette[base + i][2];
                        cpu->mem[out + i * 4u + 3] = 0;
                    }
                }
                stdcall_ret(cpu, 5, 0); return;
            }
            case 5: stdcall_ret(cpu, 4, 0); return; /* Initialize */
            case 6: { /* SetEntries(this, flags, start, count, lpEntries) */
                uint32_t start = arg32(cpu, 2), cnt = arg32(cpu, 3), src = arg32(cpu, 4);
                if (src) {
                    for (uint32_t i = 0; i < cnt && start + i < 256u; ++i) {
                        g_dd_palette[start + i][0] = cpu->mem[src + i * 4u + 0];
                        g_dd_palette[start + i][1] = cpu->mem[src + i * 4u + 1];
                        g_dd_palette[start + i][2] = cpu->mem[src + i * 4u + 2];
                        g_dd_palette[start + i][3] = 255;
                    }
                    if (g_primary_surf) {
                        mark_primary_dirty(cpu, g_primary_surf);
                    }
                }
                stdcall_ret(cpu, 5, 0); return;
            }
        }
    }

    /* ---- IDirectDrawClipper ---- */
    if (iface == IFACE_DDCLIP) {
        switch (slot) {
            case 3: stdcall_ret(cpu, 4, 0); return; /* GetClipList */
            case 4: stdcall_ret(cpu, 2, 0); return; /* GetHWnd */
            case 5: stdcall_ret(cpu, 3, 0); return; /* Initialize */
            case 6: stdcall_ret(cpu, 2, 0); return; /* IsClipListChanged */
            case 7: stdcall_ret(cpu, 3, 0); return; /* SetClipList */
            case 8: stdcall_ret(cpu, 3, 0); return; /* SetHWnd */
        }
    }

    /* ---- IDirectInput7A ---- */
    if (iface == IFACE_DINPUT7) {
        switch (slot) {
            case 3: { /* CreateDevice(this, rguid, lplpDevice, pUnkOuter) */
                uint32_t rguid = arg32(cpu, 1), ppd = arg32(cpu, 2);
                uint32_t dev = make_com_object(cpu, IFACE_DIDEV7, 32);
                uint32_t g0 = rguid ? mem_r32(cpu, rguid) : 0u;
                uint32_t dtype = (g0 == 0x6F1D2B60u) ? 1u : ((g0 == 0x6F1D2B61u) ? 2u : 0u);
                mem_w32(cpu, dev + 16, dtype); /* 1=mouse, 2=keyboard */
                if (ppd) mem_w32(cpu, ppd, dev);
                stdcall_ret(cpu, 4, 0); return;
            }
            case 4: stdcall_ret(cpu, 5, 0); return;
            case 9: { /* CreateDeviceEx(this, rguid, riid, lplpDevice, pUnkOuter) */
                uint32_t rguid = arg32(cpu, 1), ppd = arg32(cpu, 3);
                uint32_t dev = make_com_object(cpu, IFACE_DIDEV7, 32);
                uint32_t g0 = rguid ? mem_r32(cpu, rguid) : 0u;
                uint32_t dtype = (g0 == 0x6F1D2B60u) ? 1u : ((g0 == 0x6F1D2B61u) ? 2u : 0u);
                mem_w32(cpu, dev + 16, dtype);
                if (ppd) mem_w32(cpu, ppd, dev);
                stdcall_ret(cpu, 5, 0); return;
            }
        }
    }

    /* ---- IDirectInputDevice7A ---- */
    if (iface == IFACE_DIDEV7) {
        switch (slot) {
            case 3: { /* GetCapabilities(this, lpDIDevCaps) */
                uint32_t pc = arg32(cpu, 1);
                uint32_t dtype = mem_r32(cpu, self + 16);
                if (pc && pc + 44u <= cpu->mem_size) {
                    mem_w32(cpu, pc + 4, 1u); /* DIDC_ATTACHED */
                    mem_w32(cpu, pc + 8, dtype == 1u ? 2u : 3u); /* DIDEVTYPE_MOUSE / KEYBOARD */
                    mem_w32(cpu, pc + 12, dtype == 1u ? 2u : 0u); /* dwAxes */
                    mem_w32(cpu, pc + 16, dtype == 1u ? 3u : 128u); /* dwButtons */
                }
                stdcall_ret(cpu, 2, 0); return;
            }
            case 4: stdcall_ret(cpu, 4, 0); return; /* EnumObjects */
            case 5: stdcall_ret(cpu, 3, 0); return; /* GetProperty */
            case 6: stdcall_ret(cpu, 3, 0); return;
            case 7: stdcall_ret(cpu, 1, 0); return;
            case 8: stdcall_ret(cpu, 1, 0); return;
            case 9: { /* GetDeviceState(this, cbData, lpvData) */
                uint32_t sz = arg32(cpu, 1), ptr = arg32(cpu, 2);
                pthread_mutex_lock(&g_di_mtx);
                if (g_di_quit_requested) { cpu->halted = 1; cpu->exit_code = 0; }
                if (ptr && sz) {
                    memset(cpu->mem + ptr, 0, sz);
                    if (sz == 256u) {
                        memcpy(cpu->mem + ptr, g_di_cur_keys, 256u);
                    } else if (sz >= 16u && sz <= 20u) {
                        mem_w32(cpu, ptr + 0, (uint32_t)g_di_mouse_dx);
                        mem_w32(cpu, ptr + 4, (uint32_t)g_di_mouse_dy);
                        g_di_mouse_dx = 0; g_di_mouse_dy = 0;
                        memcpy(cpu->mem + ptr + 12, g_di_cur_btn, 4u);
                    }
                }
                pthread_mutex_unlock(&g_di_mtx);
                stdcall_ret(cpu, 3, 0); return;
            }
            case 10: { /* GetDeviceData(this, cbObjectData, rgdod, pdwInOut, dwFlags) */
                uint32_t cb = arg32(cpu, 1), rgdod = arg32(cpu, 2), pcnt = arg32(cpu, 3), flags = arg32(cpu, 4);
                uint32_t dtype = mem_r32(cpu, self + 16);
                uint32_t want = pcnt ? mem_r32(cpu, pcnt) : 0u;
                uint32_t got = 0u;
                int peek = (flags & 1u) != 0; /* DIGDD_PEEK */
                if (cb < 16u) cb = 16u;
                pthread_mutex_lock(&g_di_mtx);
                if (dtype == 1u) {
                    uint32_t h = g_di_mouse_h;
                    while (got < want && h != g_di_mouse_t) {
                        if (rgdod) {
                            uint32_t dst = rgdod + got * cb;
                            mem_w32(cpu, dst + 0, g_di_mouse_q[h].ofs);
                            mem_w32(cpu, dst + 4, g_di_mouse_q[h].data);
                            mem_w32(cpu, dst + 8, g_di_mouse_q[h].ts);
                            mem_w32(cpu, dst + 12, g_di_mouse_q[h].seq);
                        }
                        h = (h + 1u) & 255u;
                        got++;
                    }
                    if (!peek) g_di_mouse_h = h;
                } else if (dtype == 2u) {
                    uint32_t h = g_di_kbd_h;
                    while (got < want && h != g_di_kbd_t) {
                        if (rgdod) {
                            uint32_t dst = rgdod + got * cb;
                            mem_w32(cpu, dst + 0, g_di_kbd_q[h].ofs);
                            mem_w32(cpu, dst + 4, g_di_kbd_q[h].data);
                            mem_w32(cpu, dst + 8, g_di_kbd_q[h].ts);
                            mem_w32(cpu, dst + 12, g_di_kbd_q[h].seq);
                        }
                        h = (h + 1u) & 255u;
                        got++;
                    }
                    if (!peek) g_di_kbd_h = h;
                }
                pthread_mutex_unlock(&g_di_mtx);
                if (pcnt) mem_w32(cpu, pcnt, got);
                stdcall_ret(cpu, 5, 0); return;
            }
            case 11: stdcall_ret(cpu, 2, 0); return;
            case 12: { /* SetEventNotification(this, hEvent) */
                uint32_t hev = arg32(cpu, 1);
                uint32_t dtype = mem_r32(cpu, self + 16);
                pthread_mutex_lock(&g_di_mtx);
                if (dtype == 1u) g_di_mouse_event = hev;
                else if (dtype == 2u) g_di_kbd_event = hev;
                pthread_mutex_unlock(&g_di_mtx);
                fprintf(stderr, "[dinput] SetEventNotification(type=%u, hEvent=0x%08x)\n", dtype, hev);
                stdcall_ret(cpu, 2, 0); return;
            }
            case 13: stdcall_ret(cpu, 3, 0); return;
            case 25: stdcall_ret(cpu, 1, 0); return; /* Poll */
        }
    }

    /* ---- IDirectSound ---- */
    if (iface == IFACE_DSOUND) {
        switch (slot) {
            case 0: { /* QueryInterface */
                uint32_t ppv = arg32(cpu, 2);
                if (ppv) mem_w32(cpu, ppv, self);
                stdcall_ret(cpu, 3, 0); return;
            }
            case 3: { /* CreateSoundBuffer(this, pcDSBufferDesc, ppDSBuffer, pUnk) */
                uint32_t pdesc = arg32(cpu, 1), ppbuf = arg32(cpu, 2);
                uint32_t buf_bytes = pdesc ? mem_r32(cpu, pdesc + 8) : 0;
                uint32_t pwfx = pdesc ? mem_r32(cpu, pdesc + 16) : 0;
                uint32_t ch = 1, rate = 22050, bits = 16;
                if (pwfx) {
                    ch   = mem_r16(cpu, pwfx + 2);
                    rate = mem_r32(cpu, pwfx + 4);
                    bits = mem_r16(cpu, pwfx + 14);
                }
                if (buf_bytes == 0) buf_bytes = 65536;
                uint32_t obj = make_com_object(cpu, IFACE_DSBUF, 48);
                uint32_t pcm_va = recomp_heap_alloc(cpu, buf_bytes, 1);
                uint32_t hal_id = hal_audio_create_buffer(rate, ch, bits);
                mem_w32(cpu, obj + 16, hal_id);
                mem_w32(cpu, obj + 20, pcm_va);
                mem_w32(cpu, obj + 24, buf_bytes);
                mem_w32(cpu, obj + 28, rate);
                mem_w32(cpu, obj + 32, ch);
                mem_w32(cpu, obj + 36, bits);
                if (ppbuf) mem_w32(cpu, ppbuf, obj);
                stdcall_ret(cpu, 4, 0); return;
            }
            case 4: { /* GetCaps(this, pDSCaps) */
                uint32_t c = arg32(cpu, 1);
                if (c) {
                    uint32_t sz = mem_r32(cpu, c);
                    if (sz > 4 && sz <= 128) memset(cpu->mem + c + 4, 0, sz - 4);
                    mem_w32(cpu, c + 4, 0x00000FFF); /* dwFlags */
                    mem_w32(cpu, c + 8, 8000);
                    mem_w32(cpu, c + 12, 44100);
                    mem_w32(cpu, c + 24, 32); /* dwMaxHwMixingAllBuffers */
                    mem_w32(cpu, c + 36, 32); /* dwFreeHwMixingAllBuffers */
                }
                stdcall_ret(cpu, 2, 0); return;
            }
            case 5: { /* DuplicateSoundBuffer(this, pOrig, ppDup) */
                uint32_t orig = arg32(cpu, 1), ppdup = arg32(cpu, 2);
                uint32_t sz = orig ? mem_r32(cpu, orig + 24) : 65536;
                uint32_t rate = orig ? mem_r32(cpu, orig + 28) : 22050;
                uint32_t ch = orig ? mem_r32(cpu, orig + 32) : 1;
                uint32_t bits = orig ? mem_r32(cpu, orig + 36) : 16;
                uint32_t obj = make_com_object(cpu, IFACE_DSBUF, 48);
                uint32_t pcm_va = orig ? mem_r32(cpu, orig + 20) : recomp_heap_alloc(cpu, sz, 1);
                uint32_t hal_id = hal_audio_create_buffer(rate, ch, bits);
                if (pcm_va && sz) hal_audio_upload_pcm(hal_id, cpu->mem + pcm_va, sz);
                mem_w32(cpu, obj + 16, hal_id);
                mem_w32(cpu, obj + 20, pcm_va);
                mem_w32(cpu, obj + 24, sz);
                mem_w32(cpu, obj + 28, rate);
                mem_w32(cpu, obj + 32, ch);
                mem_w32(cpu, obj + 36, bits);
                mem_w32(cpu, obj + 40, orig ? 1u : 0u); /* is_dup */
                if (ppdup) mem_w32(cpu, ppdup, obj);
                stdcall_ret(cpu, 3, 0); return;
            }
            case 6: stdcall_ret(cpu, 3, 0); return; /* SetCooperativeLevel */
            case 7: stdcall_ret(cpu, 1, 0); return; /* Compact */
            case 8: { uint32_t p = arg32(cpu, 1); if (p) mem_w32(cpu, p, 2); stdcall_ret(cpu, 2, 0); return; }
            case 9: stdcall_ret(cpu, 2, 0); return; /* SetSpeakerConfig */
            case 10: stdcall_ret(cpu, 2, 0); return; /* Initialize */
        }
    }

    /* ---- IDirectSoundBuffer ---- */
    if (iface == IFACE_DSBUF) {
        uint32_t hal_id = mem_r32(cpu, self + 16);
        switch (slot) {
            case 0: { /* QueryInterface (IDirectSound3DListener vs IDirectSound3DBuffer) */
                uint32_t riid = arg32(cpu, 1), ppv = arg32(cpu, 2);
                uint32_t d0 = riid ? mem_r32(cpu, riid) : 0u;
                if (d0 == 0x31EFAC30u) { /* IID_IKsPropertySet (EAX) -> E_NOINTERFACE */
                    if (ppv) mem_w32(cpu, ppv, 0);
                    stdcall_ret(cpu, 3, 0x80004002u); return;
                }
                if (d0 == 0x279AFA84u) { /* IID_IDirectSound3DListener */
                    uint32_t lis = make_com_object(cpu, IFACE_DS3D_LISTENER, 16);
                    if (ppv) mem_w32(cpu, ppv, lis);
                } else { /* IID_IDirectSound3DBuffer */
                    uint32_t d3 = make_com_object(cpu, IFACE_DS3D, 16);
                    mem_w32(cpu, d3 + 16, hal_id);
                    if (hal_id > 0 && hal_id < 256) {
                        g_ds3d_bufs[hal_id].active = 1;
                        g_ds3d_bufs[hal_id].min_dist = 1.0f;
                        g_ds3d_bufs[hal_id].max_dist = 10000.0f;
                        g_ds3d_bufs[hal_id].mode = 0;
                    }
                    if (ppv) mem_w32(cpu, ppv, d3);
                }
                stdcall_ret(cpu, 3, 0); return;
            }
            case 3: { /* GetCaps */
                uint32_t c = arg32(cpu, 1);
                if (c) { mem_w32(cpu, c + 8, mem_r32(cpu, self + 24)); }
                stdcall_ret(cpu, 2, 0); return;
            }
            case 4: { /* GetCurrentPosition(this, pPlay, pWrite) */
                uint32_t pp = arg32(cpu, 1), pw = arg32(cpu, 2);
                uint32_t total = mem_r32(cpu, self + 24);
                uint32_t pos = hal_audio_get_play_pos(hal_id);
                if (total > 0) pos %= total;
                uint32_t wpos = (total > 2048u) ? ((pos + 2048u) % total) : pos;
                if (pp) mem_w32(cpu, pp, pos);
                if (pw) mem_w32(cpu, pw, wpos);
                stdcall_ret(cpu, 3, 0); return;
            }
            case 5: stdcall_ret(cpu, 4, 0); return; /* GetFormat */
            case 6: { uint32_t p = arg32(cpu, 1); if (p) mem_w32(cpu, p, 0); stdcall_ret(cpu, 2, 0); return; }
            case 7: { uint32_t p = arg32(cpu, 1); if (p) mem_w32(cpu, p, 0); stdcall_ret(cpu, 2, 0); return; }
            case 8: { uint32_t p = arg32(cpu, 1); if (p) mem_w32(cpu, p, mem_r32(cpu, self + 28)); stdcall_ret(cpu, 2, 0); return; }
            case 9: { /* GetStatus */
                uint32_t p = arg32(cpu, 1);
                uint32_t st = hal_audio_is_playing(hal_id) ? (mem_r32(cpu, self + 44) ? 5u : 1u) : 0u;
                if (p) mem_w32(cpu, p, st);
                stdcall_ret(cpu, 2, 0); return;
            }
            case 10: stdcall_ret(cpu, 3, 0); return; /* Initialize */
            case 11: { /* Lock(this, off, bytes, pp1, pb1, pp2, pb2, flags) */
                uint32_t off = arg32(cpu, 1), bytes = arg32(cpu, 2);
                uint32_t pp1 = arg32(cpu, 3), pb1 = arg32(cpu, 4);
                uint32_t pp2 = arg32(cpu, 5), pb2 = arg32(cpu, 6);
                uint32_t lflags = arg32(cpu, 7);
                uint32_t pcm_va = mem_r32(cpu, self + 20);
                uint32_t total  = mem_r32(cpu, self + 24);
                if (total == 0) { stdcall_ret(cpu, 8, 0x80070057u); return; }
                if (lflags & 1u) { /* DSBLOCK_FROMWRITECURSOR */
                    uint32_t pos = hal_audio_get_play_pos(hal_id) % total;
                    off = (total > 2048u) ? ((pos + 2048u) % total) : pos;
                }
                if (lflags & 2u) { /* DSBLOCK_ENTIREBUFFER */
                    off = 0;
                    bytes = total;
                }
                off %= total;
                if (bytes == 0 || bytes > total) bytes = total;
                uint32_t b1 = bytes, b2 = 0, p2 = 0;
                if (off + bytes > total) {
                    b1 = total - off;
                    b2 = bytes - b1;
                    p2 = pcm_va;
                }
                if (pp1) mem_w32(cpu, pp1, pcm_va + off);
                if (pb1) mem_w32(cpu, pb1, b1);
                if (pp2) mem_w32(cpu, pp2, p2);
                if (pb2) mem_w32(cpu, pb2, b2);
                stdcall_ret(cpu, 8, 0); return;
            }
            case 12: { /* Play(this, res, prio, flags) */
                uint32_t flags = arg32(cpu, 3);
                mem_w32(cpu, self + 44, (flags & 1u) ? 1u : 0u);
                hal_audio_play(hal_id, (flags & 1u) != 0);
                stdcall_ret(cpu, 4, 0); return;
            }
            case 13: { /* SetCurrentPosition */
                hal_audio_set_play_pos(hal_id, arg32(cpu, 1));
                stdcall_ret(cpu, 2, 0); return;
            }
            case 14: stdcall_ret(cpu, 2, 0); return; /* SetFormat */
            case 15: { /* SetVolume */
                int32_t mb = (int32_t)arg32(cpu, 1);
                if (hal_id > 0 && hal_id < 256 && g_ds3d_bufs[hal_id].active) {
                    g_ds3d_bufs[hal_id].base_vol_mb = mb;
                    update_ds3d_buf(hal_id);
                } else {
                    hal_audio_set_volume(hal_id, mb);
                }
                stdcall_ret(cpu, 2, 0); return;
            }
            case 16: { /* SetPan */
                hal_audio_set_pan(hal_id, (int32_t)arg32(cpu, 1));
                stdcall_ret(cpu, 2, 0); return;
            }
            case 17: { /* SetFrequency */
                uint32_t hz = arg32(cpu, 1);
                if (hz == 0) hz = mem_r32(cpu, self + 28);
                hal_audio_set_frequency(hal_id, hz);
                stdcall_ret(cpu, 2, 0); return;
            }
            case 18: { /* Stop */
                hal_audio_stop(hal_id);
                stdcall_ret(cpu, 1, 0); return;
            }
            case 19: { /* Unlock(this, p1, b1, p2, b2) */
                uint32_t pcm_va = mem_r32(cpu, self + 20);
                uint32_t total  = mem_r32(cpu, self + 24);
                if (pcm_va && total) {
                    hal_audio_upload_pcm(hal_id, cpu->mem + pcm_va, total);
                }
                stdcall_ret(cpu, 5, 0); return;
            }
            case 20: stdcall_ret(cpu, 1, 0); return; /* Restore */
        }
    }

    /* ---- IDirectSound3DBuffer ---- */
    if (iface == IFACE_DS3D) {
        uint32_t hal_id = mem_r32(cpu, self + 16);
        static const uint8_t ds3d_nargs[24] = {
            3, 1, 1, 2, 3, 2, 2, 2, 2, 2, 2, 2,
            3, 4, 5, 3, 3, 3, 3, 5, 5, 2, 1, 1
        };
        /* DirectSound3DBuffer vtable (IUnknown 0..2, GetAllParameters 3, GetConeAngles 4,
         * GetConeOrientation 5, GetConeOutsideVolume 6, GetMaxDistance 7, GetMinDistance 8,
         * GetMode 9, GetPosition 10, GetVelocity 11, SetAllParameters 12, SetConeAngles 13,
         * SetConeOrientation 14, SetConeOutsideVolume 15, SetMaxDistance 16, SetMinDistance 17,
         * SetMode 18, SetPosition 19, SetVelocity 20) */
        switch (slot) {
            case 0: { /* QueryInterface (e.g. IID_IKsPropertySet for EAX) -> E_NOINTERFACE */
                uint32_t ppv = arg32(cpu, 2);
                if (ppv) mem_w32(cpu, ppv, 0);
                stdcall_ret(cpu, 3, 0x80004002u); return;
            }
            case 16: { /* SetMaxDistance(this, flMaxDistance, dwApply) */
                if (hal_id > 0 && hal_id < 256) {
                    g_ds3d_bufs[hal_id].max_dist = bits_to_f32(arg32(cpu, 1));
                    if (arg32(cpu, 2) == 0) update_ds3d_buf(hal_id);
                }
                stdcall_ret(cpu, 3, 0); return;
            }
            case 17: { /* SetMinDistance(this, flMinDistance, dwApply) */
                if (hal_id > 0 && hal_id < 256) {
                    g_ds3d_bufs[hal_id].min_dist = bits_to_f32(arg32(cpu, 1));
                    if (arg32(cpu, 2) == 0) update_ds3d_buf(hal_id);
                }
                stdcall_ret(cpu, 3, 0); return;
            }
            case 18: { /* SetMode(this, dwMode, dwApply) */
                if (hal_id > 0 && hal_id < 256) {
                    g_ds3d_bufs[hal_id].mode = arg32(cpu, 1);
                    if (arg32(cpu, 2) == 0) update_ds3d_buf(hal_id);
                }
                stdcall_ret(cpu, 3, 0); return;
            }
            case 19: { /* SetPosition(this, x, y, z, dwApply) */
                if (hal_id > 0 && hal_id < 256) {
                    g_ds3d_bufs[hal_id].x = bits_to_f32(arg32(cpu, 1));
                    g_ds3d_bufs[hal_id].y = bits_to_f32(arg32(cpu, 2));
                    g_ds3d_bufs[hal_id].z = bits_to_f32(arg32(cpu, 3));
                    if (arg32(cpu, 4) == 0) update_ds3d_buf(hal_id);
                }
                stdcall_ret(cpu, 5, 0); return;
            }
            case 20: stdcall_ret(cpu, 5, 0); return; /* SetVelocity */
            default: {
                int nargs = (slot < 24) ? ds3d_nargs[slot] : 2;
                stdcall_ret(cpu, nargs, 0);
                return;
            }
        }
    }

    /* ---- IDirectSound3DListener ---- */
    if (iface == IFACE_DS3D_LISTENER) {
        /* 0..2 IUnknown, 3 GetAllParameters(2), 4 GetDistanceFactor(2), 5 GetDopplerFactor(2),
         * 6 GetOrientation(3), 7 GetPosition(2), 8 GetRolloffFactor(2), 9 GetVelocity(2),
         * 10 SetAllParameters(3), 11 SetDistanceFactor(3), 12 SetDopplerFactor(3),
         * 13 SetOrientation(8), 14 SetPosition(5), 15 SetRolloffFactor(3), 16 SetVelocity(5),
         * 17 CommitDeferredSettings(1) */
        switch (slot) {
            case 13: { /* SetOrientation(this, xf, yf, zf, xt, yt, zt, dwApply) */
                g_lis_front[0] = bits_to_f32(arg32(cpu, 1));
                g_lis_front[1] = bits_to_f32(arg32(cpu, 2));
                g_lis_front[2] = bits_to_f32(arg32(cpu, 3));
                g_lis_top[0]   = bits_to_f32(arg32(cpu, 4));
                g_lis_top[1]   = bits_to_f32(arg32(cpu, 5));
                g_lis_top[2]   = bits_to_f32(arg32(cpu, 6));
                if (arg32(cpu, 7) == 0) update_all_ds3d_bufs();
                stdcall_ret(cpu, 8, 0); return;
            }
            case 14: { /* SetPosition(this, x, y, z, dwApply) */
                g_lis_pos[0] = bits_to_f32(arg32(cpu, 1));
                g_lis_pos[1] = bits_to_f32(arg32(cpu, 2));
                g_lis_pos[2] = bits_to_f32(arg32(cpu, 3));
                if (arg32(cpu, 4) == 0) update_all_ds3d_bufs();
                stdcall_ret(cpu, 5, 0); return;
            }
            case 15: { /* SetRolloffFactor(this, r, dwApply) */
                g_lis_rolloff = bits_to_f32(arg32(cpu, 1));
                if (arg32(cpu, 2) == 0) update_all_ds3d_bufs();
                stdcall_ret(cpu, 3, 0); return;
            }
            case 16: stdcall_ret(cpu, 5, 0); return; /* SetVelocity */
            case 17: update_all_ds3d_bufs(); stdcall_ret(cpu, 1, 0); return; /* CommitDeferredSettings */
            default: {
                static const uint8_t lis_nargs[18] = {
                    3, 1, 1, 2, 2, 2, 3, 2, 2, 2, 3, 3, 3, 8, 5, 3, 5, 1
                };
                int nargs = (slot < 18) ? lis_nargs[slot] : 2;
                stdcall_ret(cpu, nargs, 0);
                return;
            }
        }
    }

    /* ---- Audiere SampleSource ---- */
    if (iface == IFACE_AUDIERE_SOURCE) {
        switch (slot) {
            case 0: stdcall_ret(cpu, 1, 0); return; /* ref */
            case 1: stdcall_ret(cpu, 1, 0); return; /* unref */
            case 2: { /* getFormat(this, &ch, &rate, &fmt) */
                uint32_t pch = arg32(cpu, 1), prate = arg32(cpu, 2), pfmt = arg32(cpu, 3);
                if (pch)   mem_w32(cpu, pch, 2u);
                if (prate) mem_w32(cpu, prate, 44100u);
                if (pfmt)  mem_w32(cpu, pfmt, 1u); /* SF_S16 */
                stdcall_ret(cpu, 4, 0); return;
            }
            default: stdcall_ret(cpu, 1, 0); return;
        }
    }

    /* ---- Audiere OutputStream (Ogg background music) ---- */
    if (iface == IFACE_AUDIERE_STREAM) {
        uint32_t hal_id = mem_r32(cpu, self + 16);
        switch (slot) {
            case 0: stdcall_ret(cpu, 1, 0); return; /* ref */
            case 1: stdcall_ret(cpu, 1, 0); return; /* unref */
            case 2: hal_audio_play(hal_id, mem_r32(cpu, self + 20) != 0); stdcall_ret(cpu, 1, 0); return;
            case 3: hal_audio_stop(hal_id); stdcall_ret(cpu, 1, 0); return;
            case 4: stdcall_ret(cpu, 1, hal_audio_is_playing(hal_id) ? 1u : 0u); return;
            case 5: stdcall_ret(cpu, 1, 0); return; /* reset */
            case 6: mem_w32(cpu, self + 20, arg32(cpu, 1) ? 1u : 0u); stdcall_ret(cpu, 2, 0); return;
            case 7: stdcall_ret(cpu, 1, mem_r32(cpu, self + 20)); return;
            case 8: { /* setVolume(float) */
                uint32_t bits = arg32(cpu, 1); float v; memcpy(&v, &bits, 4);
                mem_wf32(cpu, self + 24, v);
                hal_audio_set_volume_linear(hal_id, v);
                stdcall_ret(cpu, 2, 0); return;
            }
            case 9: {
                fpu_push(cpu, (double)mem_rf32(cpu, self + 24));
                stdcall_ret(cpu, 1, 0); return;
            }
            case 10: stdcall_ret(cpu, 2, 0); return; /* setPan */
            case 12: stdcall_ret(cpu, 2, 0); return; /* setPitchShift */
            case 16: stdcall_ret(cpu, 2, 0); return; /* setPosition */
            default: stdcall_ret(cpu, 1, 0); return;
        }
    }

    (void)g_quiet_log;
    fprintf(stderr, "[com] UNIMPLEMENTED COM iface=%u slot=%u (self=0x%08x, ret=0x%08x)\n",
            iface, slot, self, mem_r32(cpu, cpu->esp));
    cpu->halted = 1;
    cpu->exit_code = 4;
}
