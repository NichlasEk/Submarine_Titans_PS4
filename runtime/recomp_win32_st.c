/*
 * Submarine Titans specific Win32 / D3DRM / Bink / FSGS / DPlayX / WSOCK32 / GDI32 / WINMM shims.
 */
#include "recomp_cpu.h"
#include "recomp_hal.h"
#include "st_font8x8.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

static inline uint32_t st_arg32(RecompCpu *cpu, int idx) {
    return mem_r32(cpu, cpu->esp + 4u + (uint32_t)idx * 4u);
}

static inline void st_stdcall_ret(RecompCpu *cpu, int nargs, uint32_t ret) {
    (void)pop32(cpu);
    cpu->esp += (uint32_t)nargs * 4u;
    cpu->eax = ret;
}

static inline void st_cdecl_ret(RecompCpu *cpu, uint32_t ret) {
    (void)pop32(cpu);
    cpu->eax = ret;
}

/* Push double/float onto x87 FPU stack ST(0) */
static inline void st_fpu_push(RecompCpu *cpu, double val) {
    cpu->fp_top = (cpu->fp_top - 1) & 7;
    cpu->st[cpu->fp_top] = val;
}

static uint32_t st_alloc(RecompCpu *cpu, uint32_t sz) {
    if (sz == 0) sz = 16;
    return recomp_heap_alloc(cpu, sz, 1);
}

static pthread_mutex_t g_susp_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_susp_cv  = PTHREAD_COND_INITIALIZER;
static int             g_susp_resumed = 0;
static pthread_t       g_st_main_thread;
static int             g_st_main_thread_set = 0;

/* =========================================================================
 * GDI32 DIBSection / Font / Palette minimal state for Submarine Titans
 * ========================================================================= */
#define MAX_DIBS 64
typedef struct StDib {
    uint32_t handle;
    uint32_t bits_va;
    int width;
    int height;
    int bpp;
    int top_down;
    uint32_t stride;
    uint32_t palette[256];
} StDib;

static StDib g_dibs[MAX_DIBS];
static uint32_t g_next_dib_handle = 0x67100001u;
static int g_active_dib_idx = -1;
static int g_active_font_h = 12;
static uint32_t g_active_text_color = 0x00FFFFFFu;

static void st_dib_put_pixel(RecompCpu *cpu, StDib *d, int x, int y, uint32_t color) {
    if (!d || !d->bits_va || x < 0 || y < 0 || x >= d->width || y >= d->height) return;
    int row = d->top_down ? y : (d->height - 1 - y);
    uint32_t off = d->bits_va + (uint32_t)row * d->stride;
    if (d->bpp == 8) {
        if (off + (uint32_t)x < cpu->mem_size)
            cpu->mem[off + (uint32_t)x] = color ? 0xFFu : 0x00u;
    } else if (d->bpp == 16) {
        if (off + (uint32_t)x * 2u + 2u <= cpu->mem_size)
            mem_w16(cpu, off + (uint32_t)x * 2u, color ? 0xFFFFu : 0x0000u);
    } else if (d->bpp == 24) {
        uint32_t p = off + (uint32_t)x * 3u;
        if (p + 3u <= cpu->mem_size) {
            cpu->mem[p + 0] = (uint8_t)((color >> 16) & 0xFFu);
            cpu->mem[p + 1] = (uint8_t)((color >> 8) & 0xFFu);
            cpu->mem[p + 2] = (uint8_t)(color & 0xFFu);
        }
    } else if (d->bpp == 32) {
        if (off + (uint32_t)x * 4u + 4u <= cpu->mem_size)
            mem_w32(cpu, off + (uint32_t)x * 4u, color);
    }
}

int recomp_win32_st_dispatch(RecompCpu *cpu, const char *dll, const char *name) {
    if (!g_st_main_thread_set) {
        g_st_main_thread = pthread_self();
        g_st_main_thread_set = 1;
    }
    /* ------------------------------------------------------------------
     * d3drm.dll (only 1 function imported by ST.exe!)
     * ------------------------------------------------------------------ */
    if (strcasecmp(dll, "d3drm.dll") == 0) {
        if (strcmp(name, "D3DRMVectorModulus") == 0) {
            uint32_t v_va = st_arg32(cpu, 0);
            float x = 0.0f, y = 0.0f, z = 0.0f;
            if (v_va && v_va + 12u <= cpu->mem_size) {
                uint32_t ux = mem_r32(cpu, v_va + 0);
                uint32_t uy = mem_r32(cpu, v_va + 4);
                uint32_t uz = mem_r32(cpu, v_va + 8);
                memcpy(&x, &ux, 4);
                memcpy(&y, &uy, 4);
                memcpy(&z, &uz, 4);
            }
            float res = sqrtf(x * x + y * y + z * z);
            st_fpu_push(cpu, (double)res);
            st_stdcall_ret(cpu, 1, 0);
            return 1;
        }
    }

    /* ------------------------------------------------------------------
     * binkw32.dll (10 functions: skip intro/campaign movies cleanly)
     * ------------------------------------------------------------------ */
    if (strcasecmp(dll, "binkw32.dll") == 0) {
        int nargs = 0;
        const char *at = strrchr(name, '@');
        if (at && at[1] >= '0' && at[1] <= '9') nargs = atoi(at + 1) / 4;
        /* Return 0 (NULL handle from BinkOpen -> game skips video immediately) */
        st_stdcall_ret(cpu, nargs, 0);
        return 1;
    }

    /* ------------------------------------------------------------------
     * FSGS.dll (35 CFsgsConnection thiscall methods -> offline stubs)
     * ------------------------------------------------------------------ */
    if (strcasecmp(dll, "FSGS.dll") == 0) {
        /* MSVC __thiscall: ECX = this, stack args cleaned by callee */
        int nargs = 0;
        if (strstr(name, "QAEXK@Z") || strstr(name, "QAEKPBD@Z") || strstr(name, "QAEXPBD@Z") ||
            strstr(name, "QAEK@Z")) nargs = 1;
        else if (strstr(name, "KPBD@Z") || strstr(name, "PBD0@Z") || strstr(name, "PBDK@Z") ||
                 strstr(name, "KK@Z")) nargs = 2;
        else if (strstr(name, "PBDKPAPAD@Z") || strstr(name, "PBD0K@Z") || strstr(name, "PBD00@Z") ||
                 strstr(name, "KPAPAD0@Z")) nargs = 3;
        else if (strstr(name, "KKPBDPBU_GUID@@@Z") || strstr(name, "KKKK@Z") ||
                 strstr(name, "KKPBDK@Z")) nargs = 4;
        else if (strstr(name, "KGPBD00@Z")) nargs = 5;
        else if (strstr(name, "??0CFsgsConnection@@QAE@XZ")) {
            /* constructor returns this */
            st_stdcall_ret(cpu, 0, cpu->ecx);
            return 1;
        }
        st_stdcall_ret(cpu, nargs, 0);
        return 1;
    }

    /* ------------------------------------------------------------------
     * DPLAYX.dll (DirectPlay multiplayer -> offline error)
     * ------------------------------------------------------------------ */
    if (strcasecmp(dll, "DPLAYX.dll") == 0) {
        if (strcmp(name, "ord#1") == 0) { st_stdcall_ret(cpu, 3, 0x80004005u); return 1; }
        if (strcmp(name, "ord#2") == 0) { st_stdcall_ret(cpu, 2, 0x80004005u); return 1; }
        if (strcmp(name, "ord#4") == 0) { st_stdcall_ret(cpu, 3, 0x80004005u); return 1; }
        st_stdcall_ret(cpu, 3, 0x80004005u);
        return 1;
    }

    /* ------------------------------------------------------------------
     * WSOCK32.dll (Winsock -> offline stubs)
     * ------------------------------------------------------------------ */
    if (strcasecmp(dll, "WSOCK32.dll") == 0) {
        if (strcmp(name, "ord#115") == 0) { /* WSAStartup(ver, lpWSAData) */
            st_stdcall_ret(cpu, 2, 0);
            return 1;
        }
        if (strcmp(name, "ord#116") == 0) { /* WSACleanup() */
            st_stdcall_ret(cpu, 0, 0);
            return 1;
        }
        if (strcmp(name, "ord#57") == 0) { /* gethostname(name, len) */
            uint32_t buf = st_arg32(cpu, 0), len = st_arg32(cpu, 1);
            if (buf && len > 0) {
                const char *hn = "subtitans";
                size_t n = strlen(hn);
                if (n >= len) n = len - 1;
                memcpy(cpu->mem + buf, hn, n);
                cpu->mem[buf + n] = 0;
            }
            st_stdcall_ret(cpu, 2, 0);
            return 1;
        }
        if (strcmp(name, "ord#52") == 0) { /* gethostbyname(name) */
            st_stdcall_ret(cpu, 1, 0);
            return 1;
        }
        if (strcmp(name, "ord#11") == 0) { /* inet_ntoa(in) */
            st_stdcall_ret(cpu, 1, 0);
            return 1;
        }
    }

    /* ------------------------------------------------------------------
     * DSOUND.dll ord#1 = DirectSoundCreate, ord#2 = DirectSoundEnumerateA
     * ------------------------------------------------------------------ */
    if (strcasecmp(dll, "DSOUND.dll") == 0) {
        if (strcmp(name, "ord#1") == 0 || strcmp(name, "DirectSoundCreate") == 0) {
            extern uint32_t recomp_dsound_create(RecompCpu *cpu, uint32_t lpcGuid, uint32_t ppDS, uint32_t pUnkOuter);
            uint32_t r = recomp_dsound_create(cpu, st_arg32(cpu, 0), st_arg32(cpu, 1), st_arg32(cpu, 2));
            st_stdcall_ret(cpu, 3, r);
            return 1;
        }
        if (strcmp(name, "ord#2") == 0 || strcmp(name, "DirectSoundEnumerateA") == 0) {
            st_stdcall_ret(cpu, 2, 0); /* DS_OK */
            return 1;
        }
    }

    /* ------------------------------------------------------------------
     * WINMM.dll mixer & MCI stubs
     * ------------------------------------------------------------------ */
    if (strcasecmp(dll, "WINMM.dll") == 0) {
        if (strcmp(name, "mixerGetNumDevs") == 0) { st_stdcall_ret(cpu, 0, 1); return 1; }
        if (strcmp(name, "mixerOpen") == 0) {
            uint32_t phmx = st_arg32(cpu, 0);
            if (phmx && phmx + 4u <= cpu->mem_size) mem_w32(cpu, phmx, 0x68000001u);
            st_stdcall_ret(cpu, 5, 0); /* MMSYSERR_NOERROR */
            return 1;
        }
        if (strcmp(name, "mixerClose") == 0) { st_stdcall_ret(cpu, 1, 0); return 1; }
        if (strcmp(name, "mixerGetDevCapsA") == 0) {
            uint32_t pmxc = st_arg32(cpu, 1), cb = st_arg32(cpu, 2);
            if (pmxc && cb >= 0x30u && pmxc + cb <= cpu->mem_size) {
                memset(cpu->mem + pmxc, 0, cb);
                mem_w32(cpu, pmxc + 0x2Cu, 1); /* cDestinations = 1 */
            }
            st_stdcall_ret(cpu, 3, 0);
            return 1;
        }
        if (strcmp(name, "mixerGetLineInfoA") == 0) {
            uint32_t pmxl = st_arg32(cpu, 1);
            if (pmxl && pmxl + 0xA8u <= cpu->mem_size) {
                mem_w32(cpu, pmxl + 0x10u, 1); /* dwLineID */
                mem_w32(cpu, pmxl + 0x18u, 4); /* MIXERLINE_COMPONENTTYPE_DST_SPEAKERS */
                mem_w32(cpu, pmxl + 0x20u, 2); /* cChannels */
                mem_w32(cpu, pmxl + 0x24u, 1); /* cConnections */
                mem_w32(cpu, pmxl + 0x28u, 1); /* cControls */
            }
            st_stdcall_ret(cpu, 3, 0);
            return 1;
        }
        if (strcmp(name, "mixerGetLineControlsA") == 0) {
            uint32_t pmxlc = st_arg32(cpu, 1);
            if (pmxlc && pmxlc + 24u <= cpu->mem_size) {
                uint32_t pamxctrl = mem_r32(cpu, pmxlc + 20);
                if (pamxctrl && pamxctrl + 148u <= cpu->mem_size) {
                    mem_w32(cpu, pamxctrl + 4, 1);      /* dwControlID */
                    mem_w32(cpu, pamxctrl + 8, 0x50030001u); /* MIXERCONTROL_CONTROLTYPE_VOLUME */
                    mem_w32(cpu, pamxctrl + 100, 0);    /* Bounds.dwMinimum */
                    mem_w32(cpu, pamxctrl + 104, 65535);/* Bounds.dwMaximum */
                }
            }
            st_stdcall_ret(cpu, 3, 0);
            return 1;
        }
        if (strcmp(name, "mixerGetControlDetailsA") == 0) {
            uint32_t pmxcd = st_arg32(cpu, 1);
            if (pmxcd && pmxcd + 24u <= cpu->mem_size) {
                uint32_t cch = mem_r32(cpu, pmxcd + 8);
                uint32_t pa  = mem_r32(cpu, pmxcd + 20);
                if (cch == 0 || cch > 8) cch = 1;
                if (pa && pa + cch * 4u <= cpu->mem_size) {
                    for (uint32_t i = 0; i < cch; ++i) mem_w32(cpu, pa + i * 4u, 65535u);
                }
            }
            st_stdcall_ret(cpu, 3, 0);
            return 1;
        }
        if (strcmp(name, "mixerSetControlDetails") == 0) { st_stdcall_ret(cpu, 3, 0); return 1; }
        if (strcmp(name, "mciSendCommandA") == 0) { st_stdcall_ret(cpu, 4, 0); return 1; }
        if (strcmp(name, "mciGetErrorStringA") == 0) { st_stdcall_ret(cpu, 3, 0); return 1; }
    }

    /* ------------------------------------------------------------------
     * GDI32.dll font / DIB / palette / region shims
     * ------------------------------------------------------------------ */
    if (strcasecmp(dll, "GDI32.dll") == 0) {
        if (strcmp(name, "CreateSolidBrush") == 0) { st_stdcall_ret(cpu, 1, 0x67500001u); return 1; }
        if (strcmp(name, "CreateCompatibleDC") == 0) { st_stdcall_ret(cpu, 1, 0x67600001u); return 1; }
        if (strcmp(name, "SelectObject") == 0) {
            uint32_t hobj = st_arg32(cpu, 1);
            for (int i = 0; i < MAX_DIBS; ++i) {
                if (g_dibs[i].handle == hobj && hobj != 0) {
                    g_active_dib_idx = i;
                    break;
                }
            }
            st_stdcall_ret(cpu, 2, 0x67000001u);
            return 1;
        }
        if (strcmp(name, "DeleteObject") == 0) { st_stdcall_ret(cpu, 1, 1); return 1; }
        if (strcmp(name, "SetBkMode") == 0) { st_stdcall_ret(cpu, 2, 1); return 1; }
        if (strcmp(name, "SetBkColor") == 0) { st_stdcall_ret(cpu, 2, 0); return 1; }
        if (strcmp(name, "SetTextColor") == 0) {
            uint32_t old = g_active_text_color;
            g_active_text_color = st_arg32(cpu, 1);
            st_stdcall_ret(cpu, 2, old);
            return 1;
        }
        if (strcmp(name, "GetObjectA") == 0) {
            uint32_t hobj = st_arg32(cpu, 0), cb = st_arg32(cpu, 1), buf = st_arg32(cpu, 2);
            if (buf && cb > 0) {
                memset(cpu->mem + buf, 0, cb);
                for (int i = 0; i < MAX_DIBS; ++i) {
                    if (g_dibs[i].handle == hobj) {
                        if (cb >= 24) {
                            mem_w32(cpu, buf + 4, (uint32_t)g_dibs[i].width);
                            mem_w32(cpu, buf + 8, (uint32_t)g_dibs[i].height);
                            uint32_t stride = (((uint32_t)g_dibs[i].width * (uint32_t)g_dibs[i].bpp + 31u) / 32u) * 4u;
                            mem_w32(cpu, buf + 12, stride);
                            mem_w16(cpu, buf + 16, 1);
                            mem_w16(cpu, buf + 18, (uint16_t)g_dibs[i].bpp);
                            mem_w32(cpu, buf + 20, g_dibs[i].bits_va);
                        }
                        break;
                    }
                }
            }
            st_stdcall_ret(cpu, 3, cb);
            return 1;
        }
        if (strcmp(name, "CreateFontIndirectA") == 0) {
            uint32_t lf = st_arg32(cpu, 0);
            if (lf && lf + 4u <= cpu->mem_size) {
                int32_t h = (int32_t)mem_r32(cpu, lf);
                if (h < 0) h = -h;
                if (h >= 6 && h <= 48) g_active_font_h = h;
            }
            st_stdcall_ret(cpu, 1, 0x67200001u);
            return 1;
        }
        if (strcmp(name, "GetTextMetricsA") == 0) {
            uint32_t tm = st_arg32(cpu, 1);
            int scale = (g_active_font_h >= 16) ? 2 : 1;
            int cw = 8 * scale;
            int ch = 8 * scale + 2;
            if (tm && tm + 56u <= cpu->mem_size) {
                memset(cpu->mem + tm, 0, 56u);
                mem_w32(cpu, tm + 0, (uint32_t)ch);     /* tmHeight */
                mem_w32(cpu, tm + 4, (uint32_t)(ch-2)); /* tmAscent */
                mem_w32(cpu, tm + 8, 2u);               /* tmDescent */
                mem_w32(cpu, tm + 20, (uint32_t)cw);    /* tmAveCharWidth */
                mem_w32(cpu, tm + 24, (uint32_t)cw);    /* tmMaxCharWidth */
                mem_w32(cpu, tm + 28, 400u);            /* tmWeight */
                cpu->mem[tm + 44] = 32;
                cpu->mem[tm + 45] = 255;
                cpu->mem[tm + 46] = '?';
                cpu->mem[tm + 47] = ' ';
            }
            st_stdcall_ret(cpu, 2, 1);
            return 1;
        }
        if (strcmp(name, "GetTextExtentPoint32A") == 0) {
            uint32_t c = st_arg32(cpu, 2), sz_va = st_arg32(cpu, 3);
            int scale = (g_active_font_h >= 16) ? 2 : 1;
            if (sz_va && sz_va + 8u <= cpu->mem_size) {
                mem_w32(cpu, sz_va + 0, c * (uint32_t)(8 * scale));
                mem_w32(cpu, sz_va + 4, (uint32_t)(8 * scale + 2));
            }
            st_stdcall_ret(cpu, 4, 1);
            return 1;
        }
        if (strcmp(name, "GetCharWidth32A") == 0) {
            uint32_t first = st_arg32(cpu, 1), last = st_arg32(cpu, 2), buf = st_arg32(cpu, 3);
            int scale = (g_active_font_h >= 16) ? 2 : 1;
            if (buf && last >= first && last - first < 512) {
                for (uint32_t ch = first; ch <= last; ++ch) {
                    mem_w32(cpu, buf + (ch - first) * 4u, (uint32_t)(8 * scale));
                }
            }
            st_stdcall_ret(cpu, 4, 1);
            return 1;
        }
        if (strcmp(name, "GetCharABCWidthsA") == 0) {
            uint32_t first = st_arg32(cpu, 1), last = st_arg32(cpu, 2), buf = st_arg32(cpu, 3);
            int scale = (g_active_font_h >= 16) ? 2 : 1;
            if (buf && last >= first && last - first < 512) {
                for (uint32_t ch = first; ch <= last; ++ch) {
                    uint32_t off = buf + (ch - first) * 12u;
                    mem_w32(cpu, off + 0, 0);
                    mem_w32(cpu, off + 4, (uint32_t)(8 * scale));
                    mem_w32(cpu, off + 8, 0);
                }
            }
            st_stdcall_ret(cpu, 4, 1);
            return 1;
        }
        if (strcmp(name, "GetTextCharsetInfo") == 0) { st_stdcall_ret(cpu, 3, 0); return 1; } /* ANSI_CHARSET */
        if (strcmp(name, "SetTextAlign") == 0) { st_stdcall_ret(cpu, 2, 0); return 1; }
        if (strcmp(name, "TextOutA") == 0) {
            int x0 = (int32_t)st_arg32(cpu, 1);
            int y0 = (int32_t)st_arg32(cpu, 2);
            uint32_t str_va = st_arg32(cpu, 3);
            int cnt = (int32_t)st_arg32(cpu, 4);
            if (g_active_dib_idx >= 0 && str_va && cnt > 0 && cnt < 1024) {
                StDib *d = &g_dibs[g_active_dib_idx];
                int scale = (g_active_font_h >= 16) ? 2 : 1;
                for (int ci = 0; ci < cnt; ++ci) {
                    if (str_va + (uint32_t)ci >= cpu->mem_size) break;
                    uint8_t ch = cpu->mem[str_va + (uint32_t)ci];
                    if (ch >= 32 && ch <= 126) {
                        const uint8_t *glyph = g_st_font8x8[ch - 32];
                        for (int gy = 0; gy < 8; ++gy) {
                            uint8_t row = glyph[gy];
                            for (int gx = 0; gx < 8; ++gx) {
                                if (row & (1u << gx)) {
                                    for (int sy = 0; sy < scale; ++sy)
                                        for (int sx = 0; sx < scale; ++sx)
                                            st_dib_put_pixel(cpu, d, x0 + ci * 8 * scale + gx * scale + sx, y0 + gy * scale + sy, g_active_text_color);
                                }
                            }
                        }
                    }
                }
            }
            st_stdcall_ret(cpu, 5, 1);
            return 1;
        }
        if (strcmp(name, "CreateDIBSection") == 0) {
            uint32_t bmi_va = st_arg32(cpu, 1), ppv_va = st_arg32(cpu, 3);
            int w = 64, h = 64, bpp = 8, top_down = 0;
            if (bmi_va && bmi_va + 40u <= cpu->mem_size) {
                w = (int32_t)mem_r32(cpu, bmi_va + 4);
                h = (int32_t)mem_r32(cpu, bmi_va + 8);
                bpp = (int)mem_r16(cpu, bmi_va + 14);
                if (h < 0) { h = -h; top_down = 1; }
                if (w <= 0) w = 64;
                if (h <= 0) h = 64;
                if (bpp <= 0) bpp = 8;
            }
            uint32_t stride = (((uint32_t)w * (uint32_t)bpp + 31u) / 32u) * 4u;
            uint32_t bits = st_alloc(cpu, stride * (uint32_t)h + 64u);
            if (ppv_va && ppv_va + 4u <= cpu->mem_size) mem_w32(cpu, ppv_va, bits);
            uint32_t handle = g_next_dib_handle++;
            for (int i = 0; i < MAX_DIBS; ++i) {
                if (g_dibs[i].handle == 0) {
                    g_dibs[i].handle = handle;
                    g_dibs[i].bits_va = bits;
                    g_dibs[i].width = w;
                    g_dibs[i].height = h;
                    g_dibs[i].bpp = bpp;
                    g_dibs[i].top_down = top_down;
                    g_dibs[i].stride = stride;
                    g_active_dib_idx = i;
                    break;
                }
            }
            st_stdcall_ret(cpu, 6, handle);
            return 1;
        }
        if (strcmp(name, "GetDIBits") == 0) { st_stdcall_ret(cpu, 7, 1); return 1; }
        if (strcmp(name, "SetDIBitsToDevice") == 0) { st_stdcall_ret(cpu, 12, 1); return 1; }
        if (strcmp(name, "CreateRectRgn") == 0) { st_stdcall_ret(cpu, 4, 0x67300001u); return 1; }
        if (strcmp(name, "SelectClipRgn") == 0) { st_stdcall_ret(cpu, 2, 2); return 1; } /* SIMPLEREGION */
        if (strcmp(name, "SetViewportOrgEx") == 0) { st_stdcall_ret(cpu, 4, 1); return 1; }
        if (strcmp(name, "CreatePalette") == 0) { st_stdcall_ret(cpu, 1, 0x67400001u); return 1; }
        if (strcmp(name, "SelectPalette") == 0) { st_stdcall_ret(cpu, 3, 0x67400001u); return 1; }
        if (strcmp(name, "GetNearestPaletteIndex") == 0) { st_stdcall_ret(cpu, 2, 0); return 1; }
        if (strcmp(name, "GetPaletteEntries") == 0) { st_stdcall_ret(cpu, 4, st_arg32(cpu, 2)); return 1; }
        if (strcmp(name, "SetPaletteEntries") == 0) { st_stdcall_ret(cpu, 4, st_arg32(cpu, 2)); return 1; }
        if (strcmp(name, "GetSystemPaletteEntries") == 0) { st_stdcall_ret(cpu, 4, st_arg32(cpu, 2)); return 1; }
    }

    /* ------------------------------------------------------------------
     * USER32.dll additional functions
     * ------------------------------------------------------------------ */
    if (strcasecmp(dll, "USER32.dll") == 0) {
        if (strcmp(name, "GetAsyncKeyState") == 0) {
            uint32_t vk = st_arg32(cpu, 0);
            st_stdcall_ret(cpu, 1, hal_get_vk_down(vk) ? 0x8000u : 0u);
            return 1;
        }
        if (strcmp(name, "DrawTextA") == 0) { st_stdcall_ret(cpu, 5, 14); return 1; }
        if (strcmp(name, "FillRect") == 0) {
            uint32_t rc = st_arg32(cpu, 1);
            if (g_active_dib_idx >= 0 && rc && rc + 16u <= cpu->mem_size) {
                StDib *d = &g_dibs[g_active_dib_idx];
                int l = (int32_t)mem_r32(cpu, rc + 0);
                int t = (int32_t)mem_r32(cpu, rc + 4);
                int r = (int32_t)mem_r32(cpu, rc + 8);
                int b = (int32_t)mem_r32(cpu, rc + 12);
                if (l < 0) l = 0; if (t < 0) t = 0;
                if (r > d->width) r = d->width; if (b > d->height) b = d->height;
                for (int y = t; y < b; ++y)
                    for (int x = l; x < r; ++x)
                        st_dib_put_pixel(cpu, d, x, y, 0);
            }
            st_stdcall_ret(cpu, 3, 1);
            return 1;
        }
        if (strcmp(name, "IntersectRect") == 0) {
            uint32_t dst = st_arg32(cpu, 0), r1 = st_arg32(cpu, 1), r2 = st_arg32(cpu, 2);
            int32_t l1 = (int32_t)mem_r32(cpu, r1+0), t1 = (int32_t)mem_r32(cpu, r1+4);
            int32_t ri1 = (int32_t)mem_r32(cpu, r1+8), b1 = (int32_t)mem_r32(cpu, r1+12);
            int32_t l2 = (int32_t)mem_r32(cpu, r2+0), t2 = (int32_t)mem_r32(cpu, r2+4);
            int32_t ri2 = (int32_t)mem_r32(cpu, r2+8), b2 = (int32_t)mem_r32(cpu, r2+12);
            int32_t l = l1 > l2 ? l1 : l2;
            int32_t t = t1 > t2 ? t1 : t2;
            int32_t r = ri1 < ri2 ? ri1 : ri2;
            int32_t b = b1 < b2 ? b1 : b2;
            if (l < r && t < b) {
                mem_w32(cpu, dst+0, (uint32_t)l); mem_w32(cpu, dst+4, (uint32_t)t);
                mem_w32(cpu, dst+8, (uint32_t)r); mem_w32(cpu, dst+12, (uint32_t)b);
                st_stdcall_ret(cpu, 3, 1);
            } else {
                mem_w32(cpu, dst+0, 0); mem_w32(cpu, dst+4, 0);
                mem_w32(cpu, dst+8, 0); mem_w32(cpu, dst+12, 0);
                st_stdcall_ret(cpu, 3, 0);
            }
            return 1;
        }
        if (strcmp(name, "ClientToScreen") == 0) { st_stdcall_ret(cpu, 2, 1); return 1; }
        if (strcmp(name, "MsgWaitForMultipleObjects") == 0) { st_stdcall_ret(cpu, 5, 0); return 1; }
        if (strcmp(name, "PostThreadMessageA") == 0) { st_stdcall_ret(cpu, 4, 1); return 1; }
        if (strcmp(name, "GetQueueStatus") == 0) { st_stdcall_ret(cpu, 1, 0); return 1; }
        if (strcmp(name, "WaitMessage") == 0) { st_stdcall_ret(cpu, 0, 1); return 1; }
        if (strcmp(name, "UnregisterClassA") == 0) { st_stdcall_ret(cpu, 2, 1); return 1; }
        if (strcmp(name, "MoveWindow") == 0) { st_stdcall_ret(cpu, 6, 1); return 1; }
    }

    /* ------------------------------------------------------------------
     * ADVAPI32.dll additional functions
     * ------------------------------------------------------------------ */
    if (strcasecmp(dll, "ADVAPI32.dll") == 0) {
        if (strcmp(name, "RegEnumKeyA") == 0) { st_stdcall_ret(cpu, 4, 259u); return 1; } /* ERROR_NO_MORE_ITEMS */
        if (strcmp(name, "RegDeleteKeyA") == 0) { st_stdcall_ret(cpu, 2, 0); return 1; }
    }

    /* ------------------------------------------------------------------
     * KERNEL32.dll additional functions
     * ------------------------------------------------------------------ */
    if (strcasecmp(dll, "KERNEL32.dll") == 0) {
        if (strcmp(name, "FindFirstChangeNotificationA") == 0) { st_stdcall_ret(cpu, 3, 0xFFFFFFFFu); return 1; }
        if (strcmp(name, "FindNextChangeNotification") == 0) { st_stdcall_ret(cpu, 1, 0); return 1; }
        if (strcmp(name, "FindCloseChangeNotification") == 0) { st_stdcall_ret(cpu, 1, 1); return 1; }
        if (strcmp(name, "RemoveDirectoryA") == 0) { st_stdcall_ret(cpu, 1, 1); return 1; }
        if (strcmp(name, "CompareFileTime") == 0) { st_stdcall_ret(cpu, 2, 0); return 1; }
        if (strcmp(name, "GetFileTime") == 0) {
            uint32_t c = st_arg32(cpu, 1), a = st_arg32(cpu, 2), w = st_arg32(cpu, 3);
            if (c && c + 8u <= cpu->mem_size) { mem_w32(cpu, c, 0x01C00000u); mem_w32(cpu, c + 4, 0x01C00000u); }
            if (a && a + 8u <= cpu->mem_size) { mem_w32(cpu, a, 0x01C00000u); mem_w32(cpu, a + 4, 0x01C00000u); }
            if (w && w + 8u <= cpu->mem_size) { mem_w32(cpu, w, 0x01C00000u); mem_w32(cpu, w + 4, 0x01C00000u); }
            st_stdcall_ret(cpu, 4, 1);
            return 1;
        }
        if (strcmp(name, "FileTimeToLocalFileTime") == 0) {
            uint32_t src = st_arg32(cpu, 0), dst = st_arg32(cpu, 1);
            if (src && dst && src + 8u <= cpu->mem_size && dst + 8u <= cpu->mem_size) {
                memcpy(cpu->mem + dst, cpu->mem + src, 8);
            }
            st_stdcall_ret(cpu, 2, 1);
            return 1;
        }
        if (strcmp(name, "FileTimeToSystemTime") == 0) {
            uint32_t dst = st_arg32(cpu, 1);
            if (dst && dst + 16u <= cpu->mem_size) {
                memset(cpu->mem + dst, 0, 16);
                mem_w16(cpu, dst + 0, 2000); /* wYear */
                mem_w16(cpu, dst + 2, 6);    /* wMonth */
                mem_w16(cpu, dst + 6, 15);   /* wDay */
            }
            st_stdcall_ret(cpu, 2, 1);
            return 1;
        }
        if (strcmp(name, "SetEnvironmentVariableA") == 0) { st_stdcall_ret(cpu, 2, 1); return 1; }
        if (strcmp(name, "WinExec") == 0) { st_stdcall_ret(cpu, 2, 32); return 1; }
        if (strcmp(name, "IsBadHugeReadPtr") == 0) { st_stdcall_ret(cpu, 2, 0); return 1; }
        if (strcmp(name, "HeapValidate") == 0) { st_stdcall_ret(cpu, 3, 1); return 1; }
        if (strcmp(name, "EnumSystemLocalesA") == 0) { st_stdcall_ret(cpu, 2, 1); return 1; }
        if (strcmp(name, "GetUserDefaultLCID") == 0) { st_stdcall_ret(cpu, 0, 0x0409u); return 1; }
        if (strcmp(name, "GetLogicalDrives") == 0) { st_stdcall_ret(cpu, 0, 0x0000000Cu); return 1; } /* C: and D: */
        if (strcmp(name, "GetDriveTypeA") == 0) {
            uint32_t root_va = st_arg32(cpu, 0);
            uint32_t dtype = 3; /* DRIVE_FIXED */
            if (root_va && (cpu->mem[root_va] == 'D' || cpu->mem[root_va] == 'd')) dtype = 5; /* DRIVE_CDROM */
            st_stdcall_ret(cpu, 1, dtype);
            return 1;
        }
        if (strcmp(name, "GetFullPathNameA") == 0) {
            uint32_t fn = st_arg32(cpu, 0), nbuf = st_arg32(cpu, 1), buf = st_arg32(cpu, 2), fp = st_arg32(cpu, 3);
            const char *src = fn ? (const char *)(cpu->mem + fn) : "";
            char tmp[512];
            if (src[0] && src[1] == ':') snprintf(tmp, sizeof(tmp), "%s", src);
            else snprintf(tmp, sizeof(tmp), "C:\\SubTitans\\%s", src);
            uint32_t len = (uint32_t)strlen(tmp);
            if (buf && nbuf > 0) {
                uint32_t n = len < nbuf - 1 ? len : nbuf - 1;
                memcpy(cpu->mem + buf, tmp, n);
                cpu->mem[buf + n] = 0;
                if (fp) {
                    const char *sl = strrchr(tmp, '\\');
                    mem_w32(cpu, fp, sl ? (buf + (uint32_t)(sl - tmp) + 1u) : buf);
                }
            }
            st_stdcall_ret(cpu, 4, len);
            return 1;
        }
        if (strcmp(name, "OpenFile") == 0) { st_stdcall_ret(cpu, 3, 0xFFFFFFFFu); return 1; }
        if (strcmp(name, "_llseek") == 0) { st_stdcall_ret(cpu, 3, 0xFFFFFFFFu); return 1; }
        if (strcmp(name, "_lread") == 0) { st_stdcall_ret(cpu, 3, 0); return 1; }
        if (strcmp(name, "_lclose") == 0) { st_stdcall_ret(cpu, 1, 0); return 1; }
        if (strcmp(name, "SuspendThread") == 0) {
            if (!g_st_main_thread_set) {
                g_st_main_thread = pthread_self();
                g_st_main_thread_set = 1;
            }
            /* Only block if a worker thread suspends itself; never self-deadlock the main thread! */
            if (!pthread_equal(pthread_self(), g_st_main_thread)) {
                pthread_mutex_lock(&g_susp_mtx);
                while (!g_susp_resumed && !cpu->halted) {
                    struct timespec ts;
                    clock_gettime(CLOCK_REALTIME, &ts);
                    ts.tv_nsec += 50000000L;
                    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; }
                    pthread_cond_timedwait(&g_susp_cv, &g_susp_mtx, &ts);
                }
                g_susp_resumed = 0;
                pthread_mutex_unlock(&g_susp_mtx);
            }
            st_stdcall_ret(cpu, 1, 0);
            return 1;
        }
        if (strcmp(name, "ResumeThread") == 0) {
            if (!g_st_main_thread_set) {
                g_st_main_thread = pthread_self();
                g_st_main_thread_set = 1;
            }
            pthread_mutex_lock(&g_susp_mtx);
            g_susp_resumed = 1;
            pthread_cond_broadcast(&g_susp_cv);
            pthread_mutex_unlock(&g_susp_mtx);
            st_stdcall_ret(cpu, 1, 1);
            return 1;
        }
        if (strcmp(name, "TerminateThread") == 0) { st_stdcall_ret(cpu, 2, 1); return 1; }
        if (strcmp(name, "GetCurrentThread") == 0) { st_stdcall_ret(cpu, 0, 0xFFFFFFFEu); return 1; }
        if (strcmp(name, "GetThreadPriority") == 0) { st_stdcall_ret(cpu, 1, 0); return 1; }
    }

    return 0;
}

/* Compatibility hooks for shared runtime/COM */
void sc2_set_active_cpu(RecompCpu *cpu) { (void)cpu; }
void sc2_com_call(RecompCpu *cpu, uint32_t addr) { (void)cpu; (void)addr; }
uint32_t sc2_com_tsf_create(void) { return 0; }
uint32_t recomp_valloc_record(RecompCpu *cpu, uint32_t sz) {
    if (sz == 0) sz = 0x10000u;
    uint32_t raw = recomp_heap_alloc(cpu, sz + 0x10000u, 1);
    if (!raw) return 0;
    return (raw + 0xFFFFu) & ~0xFFFFu;
}
void recomp_valloc_free(RecompCpu *cpu, uint32_t lpAddr, uint32_t dwSize, uint32_t dwType) {
    (void)cpu; (void)lpAddr; (void)dwSize; (void)dwType;
}
void recomp_qmix_pump(void) {}

