#include "recomp_cpu.h"
#include "recomp_hal.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

extern int recomp_resolve_game_path(const char *win_path, char *out, size_t out_sz, int for_write);
extern FILE *recomp_get_file_by_handle(uint32_t h);
extern void recomp_post_win32_msg(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
extern uint32_t recomp_get_wndproc(void);
extern uint32_t recomp_get_hwnd(void);

static inline uint32_t sc_arg32(const RecompCpu *cpu, int idx) {
    return mem_r32(cpu, cpu->esp + 4u + (uint32_t)idx * 4u);
}

static inline void sc_stdcall_ret(RecompCpu *cpu, int num_args, uint32_t retval) {
    cpu->eax = retval;
    cpu->esp += 4u + (uint32_t)num_args * 4u;
}

static inline void sc_cdecl_ret(RecompCpu *cpu, uint32_t retval) {
    cpu->eax = retval;
    cpu->esp += 4u;
}

/* Per-thread TLS storage (so MSVC CRT _beginthreadex audio thread has its own _ptiddata!) */
static __thread uint32_t g_tls_slots[64];
static uint32_t g_tls_next = 1;
static pthread_mutex_t g_tls_mtx = PTHREAD_MUTEX_INITIALIZER;

/* Real Win32 Events backed by pthread_cond */
#define MAX_WIN32_EVENTS 2048
#define EVENT_HANDLE_BASE 0x41000001u
typedef struct Win32Event {
    int used;
    int inited;
    int manual_reset;
    int signaled;
    pthread_mutex_t mtx;
    pthread_cond_t  cond;
} Win32Event;
static Win32Event g_events[MAX_WIN32_EVENTS];
static pthread_mutex_t g_events_alloc_mtx = PTHREAD_MUTEX_INITIALIZER;

static uint32_t sc_create_event(int manual_reset, int initial_state) {
    pthread_mutex_lock(&g_events_alloc_mtx);
    for (uint32_t i = 0; i < MAX_WIN32_EVENTS; ++i) {
        if (!g_events[i].used) {
            if (!g_events[i].inited) {
                pthread_mutex_init(&g_events[i].mtx, NULL);
                pthread_cond_init(&g_events[i].cond, NULL);
                g_events[i].inited = 1;
            }
            pthread_mutex_lock(&g_events[i].mtx);
            g_events[i].used = 1;
            g_events[i].manual_reset = manual_reset ? 1 : 0;
            g_events[i].signaled = initial_state ? 1 : 0;
            pthread_mutex_unlock(&g_events[i].mtx);
            pthread_mutex_unlock(&g_events_alloc_mtx);
            return EVENT_HANDLE_BASE + i;
        }
    }
    pthread_mutex_unlock(&g_events_alloc_mtx);
    return 0;
}

static void sc_set_event(uint32_t h, int state) {
    if (h < EVENT_HANDLE_BASE || h >= EVENT_HANDLE_BASE + MAX_WIN32_EVENTS) return;
    Win32Event *ev = &g_events[h - EVENT_HANDLE_BASE];
    if (!ev->inited) return;
    pthread_mutex_lock(&ev->mtx);
    if (ev->used) {
        ev->signaled = state ? 1 : 0;
        if (state) {
            if (ev->manual_reset) pthread_cond_broadcast(&ev->cond);
            else pthread_cond_signal(&ev->cond);
        }
    }
    pthread_mutex_unlock(&ev->mtx);
}
void recomp_signal_event(uint32_t h) { sc_set_event(h, 1); }
void recomp_close_event(uint32_t h) {
    if (h < EVENT_HANDLE_BASE || h >= EVENT_HANDLE_BASE + MAX_WIN32_EVENTS) return;
    pthread_mutex_lock(&g_events_alloc_mtx);
    Win32Event *ev = &g_events[h - EVENT_HANDLE_BASE];
    if (ev->inited && ev->used) {
        pthread_mutex_lock(&ev->mtx);
        ev->used = 0;
        ev->signaled = 1;
        pthread_cond_broadcast(&ev->cond);
        pthread_mutex_unlock(&ev->mtx);
    }
    pthread_mutex_unlock(&g_events_alloc_mtx);
}

uint32_t recomp_wait_for_single_object(uint32_t h, uint32_t ms) {
    if (h < EVENT_HANDLE_BASE || h >= EVENT_HANDLE_BASE + MAX_WIN32_EVENTS) return 0u;
    Win32Event *ev = &g_events[h - EVENT_HANDLE_BASE];
    if (!ev->inited) return 0u;
    pthread_mutex_lock(&ev->mtx);
    if (!ev->used) { pthread_mutex_unlock(&ev->mtx); return 0u; }
    uint32_t ret = 0u; /* WAIT_OBJECT_0 */
    if (!ev->signaled) {
        if (ms == 0u) {
            ret = 0x102u; /* WAIT_TIMEOUT */
        } else if (ms == 0xFFFFFFFFu) {
            while (!ev->signaled && ev->used) pthread_cond_wait(&ev->cond, &ev->mtx);
        } else {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += ms / 1000u;
            ts.tv_nsec += (long)(ms % 1000u) * 1000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            while (!ev->signaled && ev->used) {
                if (pthread_cond_timedwait(&ev->cond, &ev->mtx, &ts) != 0) break;
            }
            if (!ev->signaled && ev->used) ret = 0x102u;
        }
    }
    if (ret == 0u && ev->used && !ev->manual_reset) ev->signaled = 0;
    pthread_mutex_unlock(&ev->mtx);
    return ret;
}

/* Real recursive CriticalSections backed by plain pthread_mutex (no pthread_mutexattr_t,
 * which is 4 bytes in OpenOrbis musl headers vs 8-byte pointer in PS4 libkernel!). */
#define MAX_WIN32_CS 2048
typedef struct ScCritSec {
    pthread_mutex_t mtx;
    pthread_t       owner;
    int             has_owner;
    int             depth;
    uint32_t        va;
    int             used;
    int             inited;
} ScCritSec;

static ScCritSec       g_cs_pool[MAX_WIN32_CS];
static pthread_mutex_t g_cs_alloc_mtx = PTHREAD_MUTEX_INITIALIZER;

static ScCritSec *sc_get_cs(uint32_t cs_va) {
    if (!cs_va) return NULL;
    pthread_mutex_lock(&g_cs_alloc_mtx);
    for (int i = 0; i < MAX_WIN32_CS; ++i) {
        if (g_cs_pool[i].used && g_cs_pool[i].va == cs_va) {
            pthread_mutex_unlock(&g_cs_alloc_mtx);
            return &g_cs_pool[i];
        }
    }
    for (int i = 0; i < MAX_WIN32_CS; ++i) {
        if (!g_cs_pool[i].used) {
            if (!g_cs_pool[i].inited) {
                pthread_mutex_init(&g_cs_pool[i].mtx, NULL);
                g_cs_pool[i].inited = 1;
            }
            g_cs_pool[i].va = cs_va;
            g_cs_pool[i].used = 1;
            g_cs_pool[i].has_owner = 0;
            g_cs_pool[i].depth = 0;
            pthread_mutex_unlock(&g_cs_alloc_mtx);
            return &g_cs_pool[i];
        }
    }
    pthread_mutex_unlock(&g_cs_alloc_mtx);
    return NULL;
}

static void sc_enter_cs(ScCritSec *cs) {
    if (!cs) return;
    pthread_t self = pthread_self();
    if (cs->has_owner && pthread_equal(cs->owner, self)) {
        cs->depth++;
        return;
    }
    pthread_mutex_lock(&cs->mtx);
    cs->owner = self;
    cs->has_owner = 1;
    cs->depth = 1;
}

static void sc_leave_cs(ScCritSec *cs) {
    if (!cs) return;
    if (cs->depth > 1) {
        cs->depth--;
        return;
    }
    cs->depth = 0;
    cs->has_owner = 0;
    pthread_mutex_unlock(&cs->mtx);
}

static void sc_free_cs(uint32_t cs_va) {
    if (!cs_va) return;
    pthread_mutex_lock(&g_cs_alloc_mtx);
    for (int i = 0; i < MAX_WIN32_CS; ++i) {
        if (g_cs_pool[i].used && g_cs_pool[i].va == cs_va) {
            g_cs_pool[i].used = 0;
            g_cs_pool[i].va = 0;
            g_cs_pool[i].has_owner = 0;
            g_cs_pool[i].depth = 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_cs_alloc_mtx);
}

typedef struct ScThreadArgs {
    uint8_t *mem;
    uint32_t mem_size;
    uint32_t stack_top;
    uint32_t start_va;
    uint32_t param;
    uint32_t tid;
} ScThreadArgs;

static void *sc_guest_thread_trampoline(void *arg) {
    ScThreadArgs a = *(ScThreadArgs *)arg;
    free(arg);
    RecompCpu tcpu;
    memset(&tcpu, 0, sizeof(tcpu));
    tcpu.mem = a.mem;
    tcpu.mem_size = a.mem_size;
    tcpu.esp = a.stack_top;
    tcpu.heap_cursor = 0x04000000u;
    tcpu.fp_cw = 0x037Fu;
    tcpu.fs0 = 0xFFFFFFFFu;
    tcpu.fs_teb = 0x00101000u + (a.tid & 0xFu) * 0x1000u;
    push32(&tcpu, a.param);
    push32(&tcpu, RECOMP_RETURN_SENTINEL);
    fprintf(stderr, "[thread %u] Starting lifted thread @ 0x%08x (param=0x%08x, stack=0x%08x)\n",
            a.tid, a.start_va, a.param, a.stack_top);
    recomp_call(&tcpu, a.start_va);
    fprintf(stderr, "[thread %u] Exited (eax=0x%08x halted=%d)\n", a.tid, tcpu.eax, tcpu.halted);
    return NULL;
}

/* Real Win32 SetTimer / KillTimer pumped on main thread in PeekMessageA/GetMessageA */
#define MAX_WIN32_TIMERS 32
typedef struct Win32Timer {
    int      active;
    uint32_t hwnd;
    uint32_t id;
    uint32_t elapse;
    uint32_t cb;
    uint32_t next_ms;
} Win32Timer;
static Win32Timer g_w32_timers[MAX_WIN32_TIMERS];

void recomp_pump_win32_timers(RecompCpu *cpu) {
    static int s_in_pump = 0;
    if (s_in_pump || cpu->halted) return;
    s_in_pump = 1;
    uint32_t now = hal_get_time_ms();
    for (int i = 0; i < MAX_WIN32_TIMERS && !cpu->halted; ++i) {
        Win32Timer *t = &g_w32_timers[i];
        if (!t->active) continue;
        if ((int32_t)(now - t->next_ms) >= 0) {
            uint32_t step = t->elapse ? t->elapse : 10u;
            t->next_ms = now + step;
            uint32_t cb = t->cb, hwnd = t->hwnd, id = t->id;
            if (cb && cb < 0x10000000u) {
                /* stdcall TIMERPROC(hwnd, WM_TIMER=0x0113, idEvent, dwTime) */
                push32(cpu, now);
                push32(cpu, id);
                push32(cpu, 0x0113u);
                push32(cpu, hwnd);
                push32(cpu, RECOMP_RETURN_SENTINEL);
                recomp_call(cpu, cb);
            } else {
                recomp_post_win32_msg(hwnd, 0x0113u, id, 0u);
            }
        }
    }
    s_in_pump = 0;
}

/* Real winmm timeSetEvent / timeKillEvent backed by pthread */
#define MAX_MM_TIMERS 16
typedef struct MmTimerSlot {
    volatile int active;
    uint32_t id;
    uint32_t delay_ms;
    uint32_t cb_va;
    uint32_t user;
    int      periodic;
    uint8_t *mem;
    uint32_t mem_size;
    uint32_t stack_top;
} MmTimerSlot;
static MmTimerSlot g_mm_timers[MAX_MM_TIMERS];
static pthread_mutex_t g_mm_mtx = PTHREAD_MUTEX_INITIALIZER;

static void *mm_timer_thread(void *arg) {
    MmTimerSlot *s = (MmTimerSlot *)arg;
    RecompCpu tcpu;
    memset(&tcpu, 0, sizeof(tcpu));
    tcpu.mem = s->mem;
    tcpu.mem_size = s->mem_size;
    tcpu.heap_cursor = 0x04000000u;
    tcpu.fp_cw = 0x037Fu;
    tcpu.fs0 = 0xFFFFFFFFu;
    tcpu.fs_teb = 0x00110000u + (s->id & 0xFu) * 0x1000u;
    while (s->active) {
        struct timespec ts;
        uint32_t d = s->delay_ms ? s->delay_ms : 10u;
        ts.tv_sec = d / 1000u;
        ts.tv_nsec = (long)(d % 1000u) * 1000000L;
        nanosleep(&ts, NULL);
        if (!s->active) break;
        tcpu.esp = s->stack_top;
        tcpu.halted = 0;
        /* stdcall TimeProc(uID, uMsg=0, dwUser, dw1=0, dw2=0) */
        push32(&tcpu, 0u);
        push32(&tcpu, 0u);
        push32(&tcpu, s->user);
        push32(&tcpu, 0u);
        push32(&tcpu, s->id);
        push32(&tcpu, RECOMP_RETURN_SENTINEL);
        recomp_call(&tcpu, s->cb_va);
        if (!s->periodic) { s->active = 0; break; }
    }
    return NULL;
}

/* Simple window property storage (used heavily by storm.dll!) */
typedef struct WinProp {
    uint32_t hwnd;
    char     key[64];
    uint32_t val;
    int      used;
} WinProp;
#define MAX_WIN_PROPS 128
static WinProp g_win_props[MAX_WIN_PROPS];

static void format_prop_key(const RecompCpu *cpu, uint32_t key_arg, char *out, size_t out_sz) {
    if (key_arg <= 0xFFFFu) {
        snprintf(out, out_sz, "#%u", key_arg);
    } else if (key_arg < cpu->mem_size) {
        snprintf(out, out_sz, "%s", (const char *)(cpu->mem + key_arg));
    } else {
        out[0] = '\0';
    }
}

/* Simple file-mapping table (maps handle -> arena VA) */
typedef struct FileMapping {
    uint32_t hfile;
    uint32_t va;
    uint32_t size;
    int      used;
} FileMapping;
#define MAX_FILE_MAPPINGS 256
static FileMapping g_mappings[MAX_FILE_MAPPINGS];
#define MAPPING_HANDLE_BASE 0x55000000u

/* Minimal sprintf helper for guest varargs */
static uint32_t sc_vformat(RecompCpu *cpu, uint32_t dst_va, uint32_t fmt_va, uint32_t ap) {
    if (!dst_va || !fmt_va || dst_va >= cpu->mem_size || fmt_va >= cpu->mem_size) return 0;
    const char *f = (const char *)(cpu->mem + fmt_va);
    char *out = (char *)(cpu->mem + dst_va);
    char *o = out;
    while (*f) {
        if (*f == '%' && f[1]) {
            const char *start = f++;
            char spec[32];
            size_t si = 0;
            spec[si++] = '%';
            while (*f && strchr("-+ #0123456789.*lhI", *f) && si + 2 < sizeof(spec)) {
                if (*f == '*') {
                    int w = (int)mem_r32(cpu, ap); ap += 4;
                    si += (size_t)snprintf(spec + si, sizeof(spec) - si, "%d", w);
                    f++;
                } else {
                    spec[si++] = *f++;
                }
            }
            char conv = *f ? *f++ : '\0';
            spec[si++] = conv;
            spec[si] = '\0';
            if (conv == '%') {
                *o++ = '%';
            } else if (conv == 's') {
                uint32_t sp = mem_r32(cpu, ap); ap += 4;
                const char *s = (sp && sp < cpu->mem_size) ? (const char *)(cpu->mem + sp) : "(null)";
                o += sprintf(o, spec, s);
            } else if (conv == 'd' || conv == 'i' || conv == 'c') {
                int32_t v = (int32_t)mem_r32(cpu, ap); ap += 4;
                o += sprintf(o, spec, v);
            } else if (conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o' || conv == 'p') {
                uint32_t v = mem_r32(cpu, ap); ap += 4;
                if (conv == 'p') o += sprintf(o, "%08X", v);
                else o += sprintf(o, spec, v);
            } else if (conv == 'f' || conv == 'g' || conv == 'e' || conv == 'G' || conv == 'E') {
                double v = mem_rf64(cpu, ap); ap += 8;
                o += sprintf(o, spec, v);
            } else {
                (void)start;
                *o++ = conv;
            }
        } else {
            *o++ = *f++;
        }
    }
    *o = '\0';
    return (uint32_t)(o - out);
}

/* Minimal qsort trampoline using guest comparison callback */
static RecompCpu *g_qsort_cpu = NULL;
static uint32_t   g_qsort_cmp_va = 0;
static uint32_t   g_qsort_base_va = 0;

static int sc_qsort_cmp(const void *a, const void *b) {
    uint32_t va_a = g_qsort_base_va + (uint32_t)((const uint8_t *)a - (g_qsort_cpu->mem + g_qsort_base_va));
    uint32_t va_b = g_qsort_base_va + (uint32_t)((const uint8_t *)b - (g_qsort_cpu->mem + g_qsort_base_va));
    push32(g_qsort_cpu, va_b);
    push32(g_qsort_cpu, va_a);
    push32(g_qsort_cpu, RECOMP_RETURN_SENTINEL);
    recomp_call(g_qsort_cpu, g_qsort_cmp_va);
    g_qsort_cpu->esp += 8u; /* cdecl caller pops 2 args */
    return (int32_t)g_qsort_cpu->eax;
}

/* Returns 1 if handled, 0 if not handled */
int recomp_win32_sc_dispatch(RecompCpu *cpu, const char *dll, const char *name) {
    /* ======================================================================
     * CRTDLL.dll (cdecl!)
     * ====================================================================== */
    if (strcasecmp(dll, "CRTDLL.dll") == 0) {
        if (strcmp(name, "_stricmp") == 0) {
            uint32_t a = sc_arg32(cpu, 0), b = sc_arg32(cpu, 1);
            int r = strcasecmp((const char *)(cpu->mem + a), (const char *)(cpu->mem + b));
            sc_cdecl_ret(cpu, (uint32_t)r);
            return 1;
        }
        if (strcmp(name, "_strnicmp") == 0) {
            uint32_t a = sc_arg32(cpu, 0), b = sc_arg32(cpu, 1), n = sc_arg32(cpu, 2);
            int r = strncasecmp((const char *)(cpu->mem + a), (const char *)(cpu->mem + b), n);
            sc_cdecl_ret(cpu, (uint32_t)r);
            return 1;
        }
        if (strcmp(name, "strncmp") == 0) {
            uint32_t a = sc_arg32(cpu, 0), b = sc_arg32(cpu, 1), n = sc_arg32(cpu, 2);
            int r = strncmp((const char *)(cpu->mem + a), (const char *)(cpu->mem + b), n);
            sc_cdecl_ret(cpu, (uint32_t)r);
            return 1;
        }
        if (strcmp(name, "strstr") == 0) {
            uint32_t a = sc_arg32(cpu, 0), b = sc_arg32(cpu, 1);
            const char *hay = (const char *)(cpu->mem + a);
            const char *p = strstr(hay, (const char *)(cpu->mem + b));
            sc_cdecl_ret(cpu, p ? (a + (uint32_t)(p - hay)) : 0u);
            return 1;
        }
        if (strcmp(name, "strpbrk") == 0) {
            uint32_t a = sc_arg32(cpu, 0), b = sc_arg32(cpu, 1);
            const char *hay = (const char *)(cpu->mem + a);
            const char *p = strpbrk(hay, (const char *)(cpu->mem + b));
            sc_cdecl_ret(cpu, p ? (a + (uint32_t)(p - hay)) : 0u);
            return 1;
        }
        if (strcmp(name, "_strupr") == 0) {
            uint32_t a = sc_arg32(cpu, 0);
            if (a && a < cpu->mem_size) {
                for (char *p = (char *)(cpu->mem + a); *p; ++p) *p = (char)toupper((unsigned char)*p);
            }
            sc_cdecl_ret(cpu, a);
            return 1;
        }
        if (strcmp(name, "toupper") == 0) {
            sc_cdecl_ret(cpu, (uint32_t)toupper((int)(sc_arg32(cpu, 0) & 0xFFu)));
            return 1;
        }
        if (strcmp(name, "strtol") == 0 || strcmp(name, "strtoul") == 0) {
            uint32_t s = sc_arg32(cpu, 0), endp = sc_arg32(cpu, 1), base = sc_arg32(cpu, 2);
            const char *str = (const char *)(cpu->mem + s);
            char *ep = NULL;
            uint32_t res = (name[3] == 't' && name[4] == 'o' && name[5] == 'u')
                ? (uint32_t)strtoul(str, &ep, (int)base)
                : (uint32_t)strtol(str, &ep, (int)base);
            if (endp && ep) mem_w32(cpu, endp, s + (uint32_t)(ep - str));
            sc_cdecl_ret(cpu, res);
            return 1;
        }
        if (strcmp(name, "wcslen") == 0) {
            uint32_t s = sc_arg32(cpu, 0), n = 0;
            while (mem_r16(cpu, s + n * 2u) != 0) n++;
            sc_cdecl_ret(cpu, n);
            return 1;
        }
        if (strcmp(name, "wcstombs") == 0) {
            uint32_t dst = sc_arg32(cpu, 0), src = sc_arg32(cpu, 1), maxn = sc_arg32(cpu, 2);
            uint32_t n = 0;
            while (n < maxn) {
                uint16_t ch = mem_r16(cpu, src + n * 2u);
                if (dst) cpu->mem[dst + n] = (uint8_t)(ch & 0xFFu);
                if (ch == 0) break;
                n++;
            }
            sc_cdecl_ret(cpu, n);
            return 1;
        }
        if (strcmp(name, "vsprintf") == 0) {
            uint32_t r = sc_vformat(cpu, sc_arg32(cpu, 0), sc_arg32(cpu, 1), sc_arg32(cpu, 2));
            sc_cdecl_ret(cpu, r);
            return 1;
        }
        if (strcmp(name, "_fullpath") == 0) {
            uint32_t absbuf = sc_arg32(cpu, 0), rel = sc_arg32(cpu, 1), maxl = sc_arg32(cpu, 2);
            const char *r = rel ? (const char *)(cpu->mem + rel) : "";
            if (!absbuf) { absbuf = recomp_heap_alloc(cpu, 260, 1); maxl = 260; }
            if (r[0] && r[1] == ':') {
                snprintf((char *)(cpu->mem + absbuf), maxl, "%s", r);
            } else {
                snprintf((char *)(cpu->mem + absbuf), maxl, "C:\\DK2\\%s", r);
            }
            sc_cdecl_ret(cpu, absbuf);
            return 1;
        }
        if (strcmp(name, "qsort") == 0) {
            uint32_t base = sc_arg32(cpu, 0), num = sc_arg32(cpu, 1), sz = sc_arg32(cpu, 2), cmp = sc_arg32(cpu, 3);
            if (base && num > 1 && sz > 0 && cmp) {
                g_qsort_cpu = cpu;
                g_qsort_cmp_va = cmp;
                g_qsort_base_va = base;
                qsort(cpu->mem + base, num, sz, sc_qsort_cmp);
            }
            sc_cdecl_ret(cpu, 0);
            return 1;
        }
        if (strcmp(name, "_ftol") == 0) {
            double v = fpu_pop(cpu);
            int64_t iv = (int64_t)trunc(v);
            cpu->eax = (uint32_t)(uint64_t)iv;
            cpu->edx = (uint32_t)((uint64_t)iv >> 32);
            cpu->esp += 4u;
            return 1;
        }
        if (strcmp(name, "_CIpow") == 0) {
            double y = fpu_pop(cpu);
            double x = fpu_pop(cpu);
            fpu_push(cpu, pow(x, y));
            cpu->esp += 4u;
            return 1;
        }
        if (strcmp(name, "_purecall") == 0) {
            sc_cdecl_ret(cpu, 0);
            return 1;
        }
    }

    /* ======================================================================
     * KERNEL32.dll additions
     * ====================================================================== */
    if (strcmp(name, "GetProfileIntA") == 0) { sc_stdcall_ret(cpu, 3, sc_arg32(cpu, 2)); return 1; }
    if (strcmp(name, "SetErrorMode") == 0) { sc_stdcall_ret(cpu, 1, 0); return 1; }
    if (strcmp(name, "DisableThreadLibraryCalls") == 0) { sc_stdcall_ret(cpu, 1, 1); return 1; }
    if (strcmp(name, "IsProcessorFeaturePresent") == 0) { sc_stdcall_ret(cpu, 1, 0); return 1; }
    if (strcmp(name, "InitializeCriticalSection") == 0) {
        (void)sc_get_cs(sc_arg32(cpu, 0));
        sc_stdcall_ret(cpu, 1, 0);
        return 1;
    }
    if (strcmp(name, "EnterCriticalSection") == 0) {
        sc_enter_cs(sc_get_cs(sc_arg32(cpu, 0)));
        sc_stdcall_ret(cpu, 1, 0);
        return 1;
    }
    if (strcmp(name, "LeaveCriticalSection") == 0) {
        sc_leave_cs(sc_get_cs(sc_arg32(cpu, 0)));
        sc_stdcall_ret(cpu, 1, 0);
        return 1;
    }
    if (strcmp(name, "DeleteCriticalSection") == 0) {
        sc_free_cs(sc_arg32(cpu, 0));
        sc_stdcall_ret(cpu, 1, 0);
        return 1;
    }
    if (strcmp(name, "InterlockedIncrement") == 0) {
        uint32_t p = sc_arg32(cpu, 0);
        int32_t v = p ? __sync_add_and_fetch((int32_t *)(cpu->mem + p), 1) : 1;
        sc_stdcall_ret(cpu, 1, (uint32_t)v);
        return 1;
    }
    if (strcmp(name, "InterlockedDecrement") == 0) {
        uint32_t p = sc_arg32(cpu, 0);
        int32_t v = p ? __sync_sub_and_fetch((int32_t *)(cpu->mem + p), 1) : 0;
        sc_stdcall_ret(cpu, 1, (uint32_t)v);
        return 1;
    }
    if (strcmp(name, "TlsAlloc") == 0) {
        pthread_mutex_lock(&g_tls_mtx);
        uint32_t idx = (g_tls_next < 64) ? g_tls_next++ : 0xFFFFFFFFu;
        pthread_mutex_unlock(&g_tls_mtx);
        sc_stdcall_ret(cpu, 0, idx);
        return 1;
    }
    if (strcmp(name, "TlsGetValue") == 0) {
        uint32_t idx = sc_arg32(cpu, 0);
        sc_stdcall_ret(cpu, 1, (idx < 64) ? g_tls_slots[idx] : 0u);
        return 1;
    }
    if (strcmp(name, "TlsSetValue") == 0) {
        uint32_t idx = sc_arg32(cpu, 0), val = sc_arg32(cpu, 1);
        if (idx < 64) g_tls_slots[idx] = val;
        sc_stdcall_ret(cpu, 2, (idx < 64) ? 1u : 0u);
        return 1;
    }
    if (strcmp(name, "TlsFree") == 0) { sc_stdcall_ret(cpu, 1, 1); return 1; }
    if (strcmp(name, "GetTickCount") == 0) { sc_stdcall_ret(cpu, 0, hal_get_time_ms()); return 1; }
    if (strcmp(name, "GetCurrentProcessId") == 0) { sc_stdcall_ret(cpu, 0, 1000u); return 1; }
    if (strcmp(name, "GetCurrentThreadId") == 0) { sc_stdcall_ret(cpu, 0, (uint32_t)((uintptr_t)pthread_self() & 0x7FFFFFFFu) | 1u); return 1; }
    if (strcmp(name, "GetProcessHeap") == 0) { sc_stdcall_ret(cpu, 0, 0x30000001u); return 1; }
    if (strcmp(name, "SetLastError") == 0) { sc_stdcall_ret(cpu, 1, 0); return 1; }
    if (strcmp(name, "SetStdHandle") == 0) { sc_stdcall_ret(cpu, 2, 1); return 1; }
    if (strcmp(name, "SetConsoleCtrlHandler") == 0) { sc_stdcall_ret(cpu, 2, 1); return 1; }
    if (strcmp(name, "UnhandledExceptionFilter") == 0) { sc_stdcall_ret(cpu, 1, 1); return 1; }
    if (strcmp(name, "SetThreadPriority") == 0) { sc_stdcall_ret(cpu, 2, 1); return 1; }
    if (strcmp(name, "TerminateProcess") == 0) {
        cpu->halted = 1;
        cpu->exit_code = sc_arg32(cpu, 1);
        sc_stdcall_ret(cpu, 2, 1);
        return 1;
    }
    if (strcmp(name, "ExitThread") == 0) {
        cpu->halted = 1;
        cpu->exit_code = sc_arg32(cpu, 0);
        sc_stdcall_ret(cpu, 1, 0);
        return 1;
    }
    if (strcmp(name, "RaiseException") == 0) { sc_stdcall_ret(cpu, 4, 0); return 1; }
    if (strcmp(name, "RtlUnwind") == 0) { sc_stdcall_ret(cpu, 4, 0); return 1; }
    if (strcmp(name, "GetSystemInfo") == 0) {
        uint32_t p = sc_arg32(cpu, 0);
        if (p) {
            memset(cpu->mem + p, 0, 36);
            mem_w32(cpu, p + 4, 4096u);      /* dwPageSize */
            mem_w32(cpu, p + 8, 0x00010000u);
            mem_w32(cpu, p + 12, 0x7FFEFFFFu);
            mem_w32(cpu, p + 16, 1u);        /* dwActiveProcessorMask */
            mem_w32(cpu, p + 20, 1u);        /* dwNumberOfProcessors */
            mem_w32(cpu, p + 24, 586u);      /* dwProcessorType */
            mem_w32(cpu, p + 28, 65536u);    /* dwAllocationGranularity */
        }
        sc_stdcall_ret(cpu, 1, 0);
        return 1;
    }
    if (strcmp(name, "MulDiv") == 0) {
        int64_t a = (int32_t)sc_arg32(cpu, 0), b = (int32_t)sc_arg32(cpu, 1), c = (int32_t)sc_arg32(cpu, 2);
        int32_t r = (c == 0) ? -1 : (int32_t)((a * b + (c / 2)) / c);
        sc_stdcall_ret(cpu, 3, (uint32_t)r);
        return 1;
    }
    if (strcmp(name, "lstrcpynA") == 0) {
        uint32_t dst = sc_arg32(cpu, 0), src = sc_arg32(cpu, 1);
        int32_t maxc = (int32_t)sc_arg32(cpu, 2);
        if (dst && src && maxc > 0) {
            int32_t i = 0;
            for (; i < maxc - 1 && cpu->mem[src + i]; ++i) cpu->mem[dst + i] = cpu->mem[src + i];
            cpu->mem[dst + i] = 0;
        }
        sc_stdcall_ret(cpu, 3, dst);
        return 1;
    }
    if (strcmp(name, "CreateEventA") == 0) {
        int manual_reset = sc_arg32(cpu, 1) != 0;
        int init_state = sc_arg32(cpu, 2) != 0;
        uint32_t h = sc_create_event(manual_reset, init_state);
        sc_stdcall_ret(cpu, 4, h ? h : 0x41000001u);
        return 1;
    }
    if (strcmp(name, "SetEvent") == 0) {
        sc_set_event(sc_arg32(cpu, 0), 1);
        sc_stdcall_ret(cpu, 1, 1);
        return 1;
    }
    if (strcmp(name, "ResetEvent") == 0) {
        sc_set_event(sc_arg32(cpu, 0), 0);
        sc_stdcall_ret(cpu, 1, 1);
        return 1;
    }
    if (strcmp(name, "WaitForMultipleObjects") == 0) {
        uint32_t cnt = sc_arg32(cpu, 0), phandles = sc_arg32(cpu, 1), wait_all = sc_arg32(cpu, 2), ms = sc_arg32(cpu, 3);
        uint32_t ret = 0u;
        if (cnt == 1u && phandles) {
            ret = recomp_wait_for_single_object(mem_r32(cpu, phandles), ms);
        } else if (cnt > 1u && cnt <= 64u && phandles) {
            uint32_t start_t = hal_get_time_ms();
            ret = 0x102u; /* WAIT_TIMEOUT */
            for (;;) {
                int all_sig = 1;
                for (uint32_t i = 0; i < cnt; ++i) {
                    uint32_t h = mem_r32(cpu, phandles + i * 4u);
                    if (h >= EVENT_HANDLE_BASE && h < EVENT_HANDLE_BASE + MAX_WIN32_EVENTS) {
                        Win32Event *ev = &g_events[h - EVENT_HANDLE_BASE];
                        pthread_mutex_lock(&ev->mtx);
                        int sig = ev->used ? ev->signaled : 1;
                        if (sig && !wait_all) {
                            if (!ev->manual_reset) ev->signaled = 0;
                            pthread_mutex_unlock(&ev->mtx);
                            ret = i;
                            goto wfmo_done;
                        }
                        if (!sig) all_sig = 0;
                        pthread_mutex_unlock(&ev->mtx);
                    } else if (!wait_all) {
                        ret = i;
                        goto wfmo_done;
                    }
                }
                if (wait_all && all_sig) {
                    for (uint32_t i = 0; i < cnt; ++i) {
                        uint32_t h = mem_r32(cpu, phandles + i * 4u);
                        if (h >= EVENT_HANDLE_BASE && h < EVENT_HANDLE_BASE + MAX_WIN32_EVENTS) {
                            Win32Event *ev = &g_events[h - EVENT_HANDLE_BASE];
                            pthread_mutex_lock(&ev->mtx);
                            if (ev->used && !ev->manual_reset) ev->signaled = 0;
                            pthread_mutex_unlock(&ev->mtx);
                        }
                    }
                    ret = 0u;
                    break;
                }
                if (ms == 0u) break;
                if (ms != 0xFFFFFFFFu && (hal_get_time_ms() - start_t) >= ms) break;
                struct timespec ts = {0, 1000000L}; /* 1 ms */
                nanosleep(&ts, NULL);
            }
        }
    wfmo_done:
        sc_stdcall_ret(cpu, 4, ret);
        return 1;
    }
    if (strcmp(name, "CreateThread") == 0) {
        uint32_t start = sc_arg32(cpu, 2), param = sc_arg32(cpu, 3), tid_ptr = sc_arg32(cpu, 5);
        static uint32_t s_next_tid = 1002u;
        uint32_t tid = s_next_tid++;
        if (tid_ptr) mem_w32(cpu, tid_ptr, tid);
        uint32_t real_fn = (start == 0x004b8750u && param && param + 0x50u < cpu->mem_size) ? mem_r32(cpu, param + 0x48u) : 0u;
        fprintf(stderr, "[win32] CreateThread(start=0x%08x, param=0x%08x, real_fn=0x%08x)\n", start, param, real_fn);
        if (start != 0u) {
            /* Spawn real pthread for StarCraft audio/voice (0x004b8750), SFileDda music (0x01010660), and SNet (0x0101c560)! */
            uint32_t stack_sz = 1024u * 1024u;
            uint32_t stack_base = recomp_heap_alloc(cpu, stack_sz, 0);
            if (stack_base) {
                ScThreadArgs *ta = (ScThreadArgs *)malloc(sizeof(ScThreadArgs));
                ta->mem = cpu->mem;
                ta->mem_size = cpu->mem_size;
                ta->stack_top = (stack_base + stack_sz - 64u) & ~15u;
                ta->start_va = start;
                ta->param = param;
                ta->tid = tid;
                pthread_t pt;
                pthread_attr_t pattr;
                pthread_attr_init(&pattr);
                pthread_attr_setstacksize(&pattr, 2u * 1024u * 1024u);
#ifdef __PS4__
                {
                    extern void ps4_trace(const char *msg);
                    char tm[128];
                    snprintf(tm, sizeof(tm), "[thr] CreateThread start=0x%08x real=0x%08x", start, real_fn);
                    ps4_trace(tm);
                }
#endif
                if (pthread_create(&pt, &pattr, sc_guest_thread_trampoline, ta) == 0) {
                    pthread_detach(pt);
                } else {
                    free(ta);
                }
                pthread_attr_destroy(&pattr);
            }
        }
        sc_stdcall_ret(cpu, 6, 0x42000000u + (tid & 0xFFu));
        return 1;
    }
extern void recomp_files_lock(void);
extern void recomp_files_unlock(void);

    if (strcmp(name, "GetFileSize") == 0) {
        uint32_t h = sc_arg32(cpu, 0), hi_ptr = sc_arg32(cpu, 1);
        FILE *fp = recomp_get_file_by_handle(h);
        if (!fp) { sc_stdcall_ret(cpu, 2, 0xFFFFFFFFu); return 1; }
        recomp_files_lock();
        long cur = ftell(fp);
        fseek(fp, 0, SEEK_END);
        long sz = ftell(fp);
        fseek(fp, cur, SEEK_SET);
        recomp_files_unlock();
        if (hi_ptr) mem_w32(cpu, hi_ptr, 0u);
        sc_stdcall_ret(cpu, 2, (uint32_t)sz);
        return 1;
    }
    if (strcmp(name, "CreateFileMappingA") == 0) {
        uint32_t hfile = sc_arg32(cpu, 0);
        FILE *fp = recomp_get_file_by_handle(hfile);
        long fsz = 0;
        uint32_t mapped_va = 0;
        if (fp) {
            recomp_files_lock();
            long cur = ftell(fp);
            fseek(fp, 0, SEEK_END);
            fsz = ftell(fp);
            if (fsz > 128L * 1024L * 1024L) {
                fseek(fp, cur, SEEK_SET);
                recomp_files_unlock();
                /* Refuse to map huge archives (e.g. 573 MB install.exe); storm.dll falls back to ReadFile! */
                sc_stdcall_ret(cpu, 6, 0);
                return 1;
            }
            if (fsz > 0) {
                /* Pre-load mapping buffer now so CloseHandle(hFile) before MapViewOfFile (standard Win32, used by DK2 SDT sound banks) works! */
                mapped_va = recomp_heap_alloc(cpu, (uint32_t)fsz, 0);
                if (mapped_va) {
                    fseek(fp, 0, SEEK_SET);
                    (void)fread(cpu->mem + mapped_va, 1, (size_t)fsz, fp);
                }
            }
            fseek(fp, cur, SEEK_SET);
            recomp_files_unlock();
        }
        for (int i = 0; i < MAX_FILE_MAPPINGS; ++i) {
            if (!g_mappings[i].used) {
                g_mappings[i].used = 1;
                g_mappings[i].hfile = hfile;
                g_mappings[i].va = mapped_va;
                g_mappings[i].size = (fsz > 0) ? (uint32_t)fsz : sc_arg32(cpu, 4);
                sc_stdcall_ret(cpu, 6, MAPPING_HANDLE_BASE + (uint32_t)i);
                return 1;
            }
        }
        if (mapped_va) recomp_heap_free(cpu, mapped_va);
        sc_stdcall_ret(cpu, 6, 0);
        return 1;
    }
    if (strcmp(name, "MapViewOfFile") == 0) {
        uint32_t hmap = sc_arg32(cpu, 0), off_lo = sc_arg32(cpu, 3), nbytes = sc_arg32(cpu, 4);
        if (hmap >= MAPPING_HANDLE_BASE && hmap < MAPPING_HANDLE_BASE + MAX_FILE_MAPPINGS) {
            FileMapping *m = &g_mappings[hmap - MAPPING_HANDLE_BASE];
            if (m->used && m->va) {
                uint32_t base = m->va + ((off_lo < m->size) ? off_lo : 0u);
                sc_stdcall_ret(cpu, 5, base);
                return 1;
            }
            FILE *fp = recomp_get_file_by_handle(m->hfile);
            if (fp) {
                recomp_files_lock();
                long cur = ftell(fp);
                fseek(fp, 0, SEEK_END);
                long fsz = ftell(fp);
                uint32_t sz = nbytes ? nbytes : (uint32_t)(fsz - (long)off_lo);
                uint32_t va = (sz <= 128u * 1024u * 1024u) ? recomp_heap_alloc(cpu, sz, 0) : 0u;
                if (va) {
                    fseek(fp, (long)off_lo, SEEK_SET);
                    (void)fread(cpu->mem + va, 1, sz, fp);
                }
                fseek(fp, cur, SEEK_SET);
                recomp_files_unlock();
                m->va = va;
                sc_stdcall_ret(cpu, 5, va);
                return 1;
            }
        }
        sc_stdcall_ret(cpu, 5, 0);
        return 1;
    }
    if (strcmp(name, "UnmapViewOfFile") == 0) {
        uint32_t va = sc_arg32(cpu, 0);
        for (int i = 0; i < MAX_FILE_MAPPINGS; ++i) {
            if (g_mappings[i].used && g_mappings[i].va == va) {
                g_mappings[i].va = 0;
                g_mappings[i].used = 0;
                break;
            }
        }
        recomp_heap_free(cpu, va);
        sc_stdcall_ret(cpu, 1, 1);
        return 1;
    }
    if (strcmp(name, "CreateDirectoryA") == 0) {
        uint32_t p = sc_arg32(cpu, 0);
        if (p) {
            char out[1024];
            recomp_resolve_game_path((const char *)(cpu->mem + p), out, sizeof(out), 1);
            mkdir(out, 0755);
        }
        sc_stdcall_ret(cpu, 2, 1);
        return 1;
    }
    if (strcmp(name, "SetFileAttributesA") == 0) { sc_stdcall_ret(cpu, 2, 1); return 1; }
    if (strcmp(name, "GetDiskFreeSpaceA") == 0) {
        uint32_t root = sc_arg32(cpu, 0);
        const char *rstr = (root && root < cpu->mem_size) ? (const char *)(cpu->mem + root) : "";
        int is_cd = (rstr[0] == 'D' || rstr[0] == 'd');
        uint32_t spc = sc_arg32(cpu, 1), bps = sc_arg32(cpu, 2), fc = sc_arg32(cpu, 3), tc = sc_arg32(cpu, 4);
        if (spc) mem_w32(cpu, spc, is_cd ? 1u : 8u);
        if (bps) mem_w32(cpu, bps, is_cd ? 2048u : 512u);
        if (fc)  mem_w32(cpu, fc, is_cd ? 0u : 65535u);
        if (tc)  mem_w32(cpu, tc, is_cd ? 326450u : 65535u);
        sc_stdcall_ret(cpu, 5, 1);
        return 1;
    }
    if (strcmp(name, "GetLogicalDriveStringsA") == 0) {
        uint32_t len = sc_arg32(cpu, 0), buf = sc_arg32(cpu, 1);
        const char drv[] = "C:\\\0D:\\\0";
        if (buf && len >= sizeof(drv)) memcpy(cpu->mem + buf, drv, sizeof(drv));
        sc_stdcall_ret(cpu, 2, 8);
        return 1;
    }
    if (strcmp(name, "GetVolumeInformationA") == 0) {
        uint32_t root = sc_arg32(cpu, 0);
        const char *rstr = (root && root < cpu->mem_size) ? (const char *)(cpu->mem + root) : "";
        int is_cd = (rstr[0] == 'D' || rstr[0] == 'd');
        uint32_t vname = sc_arg32(cpu, 1), vlen = sc_arg32(cpu, 2);
        uint32_t mcl = sc_arg32(cpu, 4), fsf = sc_arg32(cpu, 5);
        uint32_t fsname = sc_arg32(cpu, 6), fslen = sc_arg32(cpu, 7);
        if (vname && vlen > 4) {
            const char *cd_label = "DK2";
            if (is_cd) {
                char probe[1024];
                struct stat bst;
                recomp_resolve_game_path("Data/Movies/BullfrogIntro.tgq", probe, sizeof(probe), 0);
                if (stat(probe, &bst) == 0) {
                    cd_label = "DK2";
                } else {
                    cd_label = "STARCRAFT";
                    recomp_resolve_game_path("broodat.mpq", probe, sizeof(probe), 0);
                    if (stat(probe, &bst) == 0) cd_label = "BROODWAR";
                }
            }
            snprintf((char *)(cpu->mem + vname), vlen, "%s", is_cd ? cd_label : "LOCAL");
        }
        if (mcl) mem_w32(cpu, mcl, 255u);
        if (fsf) mem_w32(cpu, fsf, 0u);
        if (fsname && fslen > 5) snprintf((char *)(cpu->mem + fsname), fslen, is_cd ? "CDFS" : "FAT32");
        sc_stdcall_ret(cpu, 8, 1);
        return 1;
    }
    if (strcmp(name, "GetTempPathA") == 0) {
        uint32_t len = sc_arg32(cpu, 0), buf = sc_arg32(cpu, 1);
        const char *tp = "C:\\DK2\\";
        if (buf && len > strlen(tp)) strcpy((char *)(cpu->mem + buf), tp);
        sc_stdcall_ret(cpu, 2, (uint32_t)strlen(tp));
        return 1;
    }
    if (strcmp(name, "GetTempFileNameA") == 0) {
        uint32_t out = sc_arg32(cpu, 3);
        if (out) strcpy((char *)(cpu->mem + out), "C:\\DK2\\dk2_tmp.tmp");
        sc_stdcall_ret(cpu, 4, 1);
        return 1;
    }
    if (strcmp(name, "VirtualLock") == 0 || strcmp(name, "VirtualUnlock") == 0) { sc_stdcall_ret(cpu, 2, 1); return 1; }
    if (strcmp(name, "VirtualQuery") == 0) {
        uint32_t addr = sc_arg32(cpu, 0), buf = sc_arg32(cpu, 1);
        if (buf) {
            memset(cpu->mem + buf, 0, 28);
            mem_w32(cpu, buf + 0, addr & ~0xFFFu);
            mem_w32(cpu, buf + 12, 0x00100000u);
            mem_w32(cpu, buf + 16, 0x1000u); /* MEM_COMMIT */
            mem_w32(cpu, buf + 20, 0x04u);   /* PAGE_READWRITE */
        }
        sc_stdcall_ret(cpu, 3, 28);
        return 1;
    }
    if (strcmp(name, "SystemTimeToFileTime") == 0) {
        uint32_t ft = sc_arg32(cpu, 1);
        if (ft) { mem_w32(cpu, ft, 0x10000000u); mem_w32(cpu, ft + 4, 0x01BD5A00u); }
        sc_stdcall_ret(cpu, 2, 1);
        return 1;
    }
    if (strcmp(name, "CompareFileTime") == 0) { sc_stdcall_ret(cpu, 2, 0); return 1; }
    if (strcmp(name, "GetDateFormatA") == 0 || strcmp(name, "GetTimeFormatA") == 0) {
        uint32_t buf = sc_arg32(cpu, 4), sz = sc_arg32(cpu, 5);
        if (buf && sz > 8) strcpy((char *)(cpu->mem + buf), "03/31/98");
        sc_stdcall_ret(cpu, 6, 9);
        return 1;
    }
    if (strcmp(name, "GetLocaleInfoA") == 0) {
        uint32_t buf = sc_arg32(cpu, 2), sz = sc_arg32(cpu, 3);
        if (buf && sz > 1) { cpu->mem[buf] = '1'; cpu->mem[buf + 1] = 0; }
        sc_stdcall_ret(cpu, 4, 2);
        return 1;
    }
    if (strcmp(name, "GetLocaleInfoW") == 0) {
        uint32_t buf = sc_arg32(cpu, 2), sz = sc_arg32(cpu, 3);
        if (buf && sz > 1) { mem_w16(cpu, buf, '1'); mem_w16(cpu, buf + 2, 0); }
        sc_stdcall_ret(cpu, 4, 2);
        return 1;
    }
    if (strcmp(name, "FormatMessageA") == 0) { sc_stdcall_ret(cpu, 7, 0); return 1; }
    /* CryptoAPI (storm.dll SNP/MPQ signature verification) */
    if (strcmp(name, "CryptAcquireContextA") == 0) {
        uint32_t ph = sc_arg32(cpu, 0);
        if (ph) mem_w32(cpu, ph, 0x71000001u);
        sc_stdcall_ret(cpu, 5, 1);
        return 1;
    }
    if (strcmp(name, "CryptCreateHash") == 0) {
        uint32_t ph = sc_arg32(cpu, 4);
        if (ph) mem_w32(cpu, ph, 0x71000002u);
        sc_stdcall_ret(cpu, 5, 1);
        return 1;
    }
    if (strcmp(name, "CryptImportKey") == 0) {
        uint32_t ph = sc_arg32(cpu, 5);
        if (ph) mem_w32(cpu, ph, 0x71000003u);
        sc_stdcall_ret(cpu, 6, 1);
        return 1;
    }
    if (strcmp(name, "CryptHashData") == 0) { sc_stdcall_ret(cpu, 4, 1); return 1; }
    if (strcmp(name, "CryptVerifySignatureA") == 0) { sc_stdcall_ret(cpu, 6, 1); return 1; }
    if (strcmp(name, "CryptSignHashA") == 0) { sc_stdcall_ret(cpu, 6, 1); return 1; }
    if (strcmp(name, "CryptDestroyHash") == 0) { sc_stdcall_ret(cpu, 1, 1); return 1; }
    if (strcmp(name, "CryptDestroyKey") == 0) { sc_stdcall_ret(cpu, 1, 1); return 1; }
    if (strcmp(name, "CryptReleaseContext") == 0) { sc_stdcall_ret(cpu, 2, 1); return 1; }

    if (strcmp(name, "FindResourceA") == 0) {
        uint32_t hmod = sc_arg32(cpu, 0), lpname = sc_arg32(cpu, 1), lptype = sc_arg32(cpu, 2);
        if (hmod == 0) hmod = 0x00400000u;
        uint32_t found = 0;
        if (hmod + 0x40u < cpu->mem_size && cpu->mem[hmod] == 'M' && cpu->mem[hmod + 1] == 'Z') {
            uint32_t pe_off = mem_r32(cpu, hmod + 0x3Cu);
            if (hmod + pe_off + 0x90u < cpu->mem_size && memcmp(cpu->mem + hmod + pe_off, "PE\0\0", 4) == 0) {
                uint32_t rsrc_rva = mem_r32(cpu, hmod + pe_off + 24u + 96u + 16u);
                if (rsrc_rva && hmod + rsrc_rva + 16u < cpu->mem_size) {
                    uint32_t rbase = hmod + rsrc_rva;
                    uint16_t n1 = mem_r16(cpu, rbase + 12u) + mem_r16(cpu, rbase + 14u);
                    for (uint16_t i = 0; i < n1 && !found; ++i) {
                        uint32_t e1_id = mem_r32(cpu, rbase + 16u + i * 8u);
                        uint32_t e1_off = mem_r32(cpu, rbase + 16u + i * 8u + 4u);
                        int match1 = 0;
                        if (lptype < 0x10000u) {
                            match1 = ((e1_id & 0x80000000u) == 0 && e1_id == lptype);
                        } else if ((e1_id & 0x80000000u) != 0 && lptype < cpu->mem_size) {
                            uint32_t su = rbase + (e1_id & 0x7FFFFFFFu);
                            uint16_t slen = mem_r16(cpu, su);
                            const char *s = (const char *)(cpu->mem + lptype);
                            if (strlen(s) == slen) {
                                match1 = 1;
                                for (uint16_t k = 0; k < slen; ++k) {
                                    uint16_t wc = mem_r16(cpu, su + 2u + k * 2u);
                                    if (tolower((unsigned char)s[k]) != tolower((unsigned char)(wc & 0xFFu))) { match1 = 0; break; }
                                }
                            }
                        }
                        if (!match1 || !(e1_off & 0x80000000u)) continue;
                        uint32_t d2 = rbase + (e1_off & 0x7FFFFFFFu);
                        uint16_t n2 = mem_r16(cpu, d2 + 12u) + mem_r16(cpu, d2 + 14u);
                        for (uint16_t j = 0; j < n2 && !found; ++j) {
                            uint32_t e2_id = mem_r32(cpu, d2 + 16u + j * 8u);
                            uint32_t e2_off = mem_r32(cpu, d2 + 16u + j * 8u + 4u);
                            int match2 = 0;
                            if (lpname < 0x10000u) {
                                match2 = ((e2_id & 0x80000000u) == 0 && e2_id == lpname);
                            } else if ((e2_id & 0x80000000u) != 0 && lpname < cpu->mem_size) {
                                uint32_t su = rbase + (e2_id & 0x7FFFFFFFu);
                                uint16_t slen = mem_r16(cpu, su);
                                const char *s = (const char *)(cpu->mem + lpname);
                                if (strlen(s) == slen) {
                                    match2 = 1;
                                    for (uint16_t k = 0; k < slen; ++k) {
                                        uint16_t wc = mem_r16(cpu, su + 2u + k * 2u);
                                        if (tolower((unsigned char)s[k]) != tolower((unsigned char)(wc & 0xFFu))) { match2 = 0; break; }
                                    }
                                }
                            }
                            if (!match2 || !(e2_off & 0x80000000u)) continue;
                            uint32_t d3 = rbase + (e2_off & 0x7FFFFFFFu);
                            uint16_t n3 = mem_r16(cpu, d3 + 12u) + mem_r16(cpu, d3 + 14u);
                            if (n3 > 0) {
                                uint32_t e3_off = mem_r32(cpu, d3 + 16u + 4u);
                                found = rbase + (e3_off & 0x7FFFFFFFu);
                            }
                        }
                    }
                }
            }
        }
        sc_stdcall_ret(cpu, 3, found);
        return 1;
    }
    if (strcmp(name, "LoadResource") == 0) {
        uint32_t hmod = sc_arg32(cpu, 0), hres = sc_arg32(cpu, 1);
        if (hmod == 0) hmod = 0x00400000u;
        uint32_t va = (hres && hres + 8u <= cpu->mem_size) ? (hmod + mem_r32(cpu, hres)) : 0u;
        sc_stdcall_ret(cpu, 2, va);
        return 1;
    }
    if (strcmp(name, "LockResource") == 0) { sc_stdcall_ret(cpu, 1, sc_arg32(cpu, 0)); return 1; }
    if (strcmp(name, "SizeofResource") == 0) {
        uint32_t hres = sc_arg32(cpu, 1);
        uint32_t sz = (hres && hres + 8u <= cpu->mem_size) ? mem_r32(cpu, hres + 4u) : 0u;
        sc_stdcall_ret(cpu, 2, sz);
        return 1;
    }
    if (strcmp(name, "FreeResource") == 0) { sc_stdcall_ret(cpu, 1, 0); return 1; }

    /* ======================================================================
     * ADVAPI32.dll
     * ====================================================================== */
    if (strcmp(name, "RegOpenKeyA") == 0) {
        uint32_t out = sc_arg32(cpu, 2);
        if (out) mem_w32(cpu, out, 0x50000001u);
        sc_stdcall_ret(cpu, 3, 0);
        return 1;
    }
    if (strcmp(name, "RegCreateKeyExA") == 0) {
        uint32_t psub = sc_arg32(cpu, 1), out = sc_arg32(cpu, 7), disp = sc_arg32(cpu, 8);
        const char *sub = (psub && psub < cpu->mem_size) ? (const char *)(cpu->mem + psub) : "";
        int is_vid = (strstr(sub, "Video") != NULL || strstr(sub, "video") != NULL);
        if (out) mem_w32(cpu, out, is_vid ? 0x50000010u : 0x50000001u);
        if (disp) mem_w32(cpu, disp, is_vid ? 2u : 1u);
        sc_stdcall_ret(cpu, 9, 0);
        return 1;
    }
    if (strcmp(name, "RegSetValueExA") == 0) { sc_stdcall_ret(cpu, 6, 0); return 1; }
    if (strcmp(name, "RegDeleteValueA") == 0) { sc_stdcall_ret(cpu, 2, 0); return 1; }
    if (strcmp(name, "RegFlushKey") == 0) { sc_stdcall_ret(cpu, 1, 0); return 1; }
    if (strcmp(name, "GetUserNameA") == 0) {
        uint32_t buf = sc_arg32(cpu, 0), szp = sc_arg32(cpu, 1);
        const char *u = "Commander";
        if (buf) strcpy((char *)(cpu->mem + buf), u);
        if (szp) mem_w32(cpu, szp, (uint32_t)strlen(u) + 1u);
        sc_stdcall_ret(cpu, 2, 1);
        return 1;
    }

    /* ======================================================================
     * USER32.dll additions
     * ====================================================================== */
    if (strcmp(name, "wsprintfA") == 0) {
        /* wsprintfA is cdecl! */
        uint32_t r = sc_vformat(cpu, sc_arg32(cpu, 0), sc_arg32(cpu, 1), cpu->esp + 12u);
        sc_cdecl_ret(cpu, r);
        return 1;
    }
    if (strcmp(name, "SetPropA") == 0) {
        uint32_t hwnd = sc_arg32(cpu, 0), key_arg = sc_arg32(cpu, 1), val = sc_arg32(cpu, 2);
        char key[64];
        format_prop_key(cpu, key_arg, key, sizeof(key));
        int free_i = -1;
        for (int i = 0; i < MAX_WIN_PROPS; ++i) {
            if (g_win_props[i].used && g_win_props[i].hwnd == hwnd && strcasecmp(g_win_props[i].key, key) == 0) {
                g_win_props[i].val = val;
                sc_stdcall_ret(cpu, 3, 1);
                return 1;
            }
            if (!g_win_props[i].used && free_i < 0) free_i = i;
        }
        if (free_i >= 0) {
            g_win_props[free_i].used = 1;
            g_win_props[free_i].hwnd = hwnd;
            snprintf(g_win_props[free_i].key, sizeof(g_win_props[free_i].key), "%s", key);
            g_win_props[free_i].val = val;
        }
        sc_stdcall_ret(cpu, 3, 1);
        return 1;
    }
    if (strcmp(name, "GetPropA") == 0) {
        uint32_t hwnd = sc_arg32(cpu, 0), key_arg = sc_arg32(cpu, 1);
        char key[64];
        format_prop_key(cpu, key_arg, key, sizeof(key));
        for (int i = 0; i < MAX_WIN_PROPS; ++i) {
            if (g_win_props[i].used && g_win_props[i].hwnd == hwnd && strcasecmp(g_win_props[i].key, key) == 0) {
                sc_stdcall_ret(cpu, 2, g_win_props[i].val);
                return 1;
            }
        }
        sc_stdcall_ret(cpu, 2, 0);
        return 1;
    }
    if (strcmp(name, "RemovePropA") == 0) {
        uint32_t hwnd = sc_arg32(cpu, 0), key_arg = sc_arg32(cpu, 1);
        char key[64];
        format_prop_key(cpu, key_arg, key, sizeof(key));
        for (int i = 0; i < MAX_WIN_PROPS; ++i) {
            if (g_win_props[i].used && g_win_props[i].hwnd == hwnd && strcasecmp(g_win_props[i].key, key) == 0) {
                uint32_t old = g_win_props[i].val;
                g_win_props[i].used = 0;
                sc_stdcall_ret(cpu, 2, old);
                return 1;
            }
        }
        sc_stdcall_ret(cpu, 2, 0);
        return 1;
    }
    if (strcmp(name, "FindWindowA") == 0) { sc_stdcall_ret(cpu, 2, 0); return 1; }
    if (strcmp(name, "FindWindowExA") == 0) { sc_stdcall_ret(cpu, 4, 0); return 1; }
    if (strcmp(name, "IsWindow") == 0) { sc_stdcall_ret(cpu, 1, sc_arg32(cpu, 0) ? 1u : 0u); return 1; }
    if (strcmp(name, "IsWindowEnabled") == 0 || strcmp(name, "IsWindowVisible") == 0) { sc_stdcall_ret(cpu, 1, 1); return 1; }
    if (strcmp(name, "IsIconic") == 0) { sc_stdcall_ret(cpu, 1, 0); return 1; }
    if (strcmp(name, "EnableWindow") == 0 || strcmp(name, "ShowWindow") == 0) { sc_stdcall_ret(cpu, 2, 1); return 1; }
    if (strcmp(name, "SetWindowTextA") == 0) { sc_stdcall_ret(cpu, 2, 1); return 1; }
    if (strcmp(name, "GetWindowTextLengthA") == 0) { sc_stdcall_ret(cpu, 1, 0); return 1; }
    if (strcmp(name, "GetWindowTextA") == 0 || strcmp(name, "GetClassNameA") == 0) {
        uint32_t buf = sc_arg32(cpu, 1);
        if (buf) cpu->mem[buf] = 0;
        sc_stdcall_ret(cpu, 3, 0);
        return 1;
    }
    if (strcmp(name, "GetClassInfoA") == 0) { sc_stdcall_ret(cpu, 3, 0); return 1; }
    if (strcmp(name, "GetClassLongA") == 0) { sc_stdcall_ret(cpu, 2, 0); return 1; }
    if (strcmp(name, "SetClassLongA") == 0) { sc_stdcall_ret(cpu, 3, 0); return 1; }
    if (strcmp(name, "GetWindow") == 0) { sc_stdcall_ret(cpu, 2, 0); return 1; }
    if (strcmp(name, "GetParent") == 0 || strcmp(name, "GetTopWindow") == 0 || strcmp(name, "GetLastActivePopup") == 0) { sc_stdcall_ret(cpu, 1, 0); return 1; }
    if (strcmp(name, "GetDesktopWindow") == 0) { sc_stdcall_ret(cpu, 0, 0x00010000u); return 1; }
    if (strcmp(name, "GetActiveWindow") == 0 || strcmp(name, "GetForegroundWindow") == 0 || strcmp(name, "GetFocus") == 0) { sc_stdcall_ret(cpu, 0, 0x00010001u); return 1; }
    if (strcmp(name, "SetActiveWindow") == 0 || strcmp(name, "SetForegroundWindow") == 0) { sc_stdcall_ret(cpu, 1, 0x00010001u); return 1; }
    if (strcmp(name, "GetWindowThreadProcessId") == 0) {
        uint32_t pid = sc_arg32(cpu, 1);
        if (pid) mem_w32(cpu, pid, 1000u);
        sc_stdcall_ret(cpu, 2, 1001u);
        return 1;
    }
    if (strcmp(name, "EnumWindows") == 0) { sc_stdcall_ret(cpu, 2, 1); return 1; }
    if (strcmp(name, "AdjustWindowRectEx") == 0) { sc_stdcall_ret(cpu, 4, 1); return 1; }
    if (strcmp(name, "GetDC") == 0) { sc_stdcall_ret(cpu, 1, 0x61000001u); return 1; }
    if (strcmp(name, "ReleaseDC") == 0) { sc_stdcall_ret(cpu, 2, 1); return 1; }
    if (strcmp(name, "BeginPaint") == 0) { sc_stdcall_ret(cpu, 2, 0x61000001u); return 1; }
    if (strcmp(name, "EndPaint") == 0) { sc_stdcall_ret(cpu, 2, 1); return 1; }
    if (strcmp(name, "InvalidateRect") == 0) { sc_stdcall_ret(cpu, 3, 1); return 1; }
    if (strcmp(name, "GetUpdateRgn") == 0) { sc_stdcall_ret(cpu, 3, 1); return 1; }
    if (strcmp(name, "GetSysColor") == 0) { sc_stdcall_ret(cpu, 1, 0); return 1; }
    if (strcmp(name, "DrawEdge") == 0) { sc_stdcall_ret(cpu, 4, 1); return 1; }
    if (strcmp(name, "DrawFocusRect") == 0) { sc_stdcall_ret(cpu, 2, 1); return 1; }
    if (strcmp(name, "DrawTextA") == 0) { sc_stdcall_ret(cpu, 5, 16); return 1; }
    if (strcmp(name, "ShowCursor") == 0) { sc_stdcall_ret(cpu, 1, sc_arg32(cpu, 0) ? 0u : 0xFFFFFFFFu); return 1; }
    if (strcmp(name, "GetCursorPos") == 0) {
        uint32_t pt = sc_arg32(cpu, 0);
        int mx = 320, my = 240;
        hal_get_mouse_pos(&mx, &my);
        if (pt) { mem_w32(cpu, pt, (uint32_t)mx); mem_w32(cpu, pt + 4, (uint32_t)my); }
        sc_stdcall_ret(cpu, 1, 1);
        return 1;
    }
    if (strcmp(name, "SetCursorPos") == 0) {
        hal_set_mouse_pos((int)sc_arg32(cpu, 0), (int)sc_arg32(cpu, 1));
        sc_stdcall_ret(cpu, 2, 1);
        return 1;
    }
    if (strcmp(name, "ClipCursor") == 0) { sc_stdcall_ret(cpu, 1, 1); return 1; }
    if (strcmp(name, "CreateCursor") == 0) { sc_stdcall_ret(cpu, 7, 0x62000001u); return 1; }
    if (strcmp(name, "DestroyCursor") == 0) { sc_stdcall_ret(cpu, 1, 1); return 1; }
    if (strcmp(name, "LoadCursorA") == 0) { sc_stdcall_ret(cpu, 2, 0x62000002u); return 1; }
    if (strcmp(name, "SetCapture") == 0) { sc_stdcall_ret(cpu, 1, 0); return 1; }
    if (strcmp(name, "ReleaseCapture") == 0) { sc_stdcall_ret(cpu, 0, 1); return 1; }
    if (strcmp(name, "GetKeyState") == 0) {
        uint32_t vk = sc_arg32(cpu, 0);
        sc_stdcall_ret(cpu, 1, hal_get_vk_down(vk) ? 0x8000u : 0u);
        return 1;
    }
    if (strcmp(name, "PtInRect") == 0) {
        uint32_t rc = sc_arg32(cpu, 0);
        int32_t px = (int32_t)sc_arg32(cpu, 1), py = (int32_t)sc_arg32(cpu, 2);
        int inside = 0;
        if (rc) {
            int32_t l = (int32_t)mem_r32(cpu, rc), t = (int32_t)mem_r32(cpu, rc + 4);
            int32_t r = (int32_t)mem_r32(cpu, rc + 8), b = (int32_t)mem_r32(cpu, rc + 12);
            inside = (px >= l && px < r && py >= t && py < b);
        }
        sc_stdcall_ret(cpu, 3, (uint32_t)inside);
        return 1;
    }
    if (strcmp(name, "IntersectRect") == 0) {
        uint32_t dst = sc_arg32(cpu, 0), s1 = sc_arg32(cpu, 1), s2 = sc_arg32(cpu, 2);
        int ok = 0;
        if (dst && s1 && s2) {
            int32_t l = (int32_t)mem_r32(cpu, s1) > (int32_t)mem_r32(cpu, s2) ? (int32_t)mem_r32(cpu, s1) : (int32_t)mem_r32(cpu, s2);
            int32_t t = (int32_t)mem_r32(cpu, s1 + 4) > (int32_t)mem_r32(cpu, s2 + 4) ? (int32_t)mem_r32(cpu, s1 + 4) : (int32_t)mem_r32(cpu, s2 + 4);
            int32_t r = (int32_t)mem_r32(cpu, s1 + 8) < (int32_t)mem_r32(cpu, s2 + 8) ? (int32_t)mem_r32(cpu, s1 + 8) : (int32_t)mem_r32(cpu, s2 + 8);
            int32_t b = (int32_t)mem_r32(cpu, s1 + 12) < (int32_t)mem_r32(cpu, s2 + 12) ? (int32_t)mem_r32(cpu, s1 + 12) : (int32_t)mem_r32(cpu, s2 + 12);
            if (l < r && t < b) {
                mem_w32(cpu, dst, (uint32_t)l); mem_w32(cpu, dst + 4, (uint32_t)t);
                mem_w32(cpu, dst + 8, (uint32_t)r); mem_w32(cpu, dst + 12, (uint32_t)b);
                ok = 1;
            } else {
                memset(cpu->mem + dst, 0, 16);
            }
        }
        sc_stdcall_ret(cpu, 3, (uint32_t)ok);
        return 1;
    }
    if (strcmp(name, "SetTimer") == 0) {
        uint32_t hwnd = sc_arg32(cpu, 0), id = sc_arg32(cpu, 1), elapse = sc_arg32(cpu, 2), cb = sc_arg32(cpu, 3);
        uint32_t now = hal_get_time_ms();
        int slot = -1;
        for (int i = 0; i < MAX_WIN32_TIMERS; ++i) {
            if (g_w32_timers[i].active && g_w32_timers[i].hwnd == hwnd && g_w32_timers[i].id == id && id != 0) {
                slot = i; break;
            }
        }
        if (slot < 0) {
            for (int i = 0; i < MAX_WIN32_TIMERS; ++i) {
                if (!g_w32_timers[i].active) { slot = i; break; }
            }
        }
        if (slot >= 0) {
            if (id == 0) id = (uint32_t)(slot + 1);
            g_w32_timers[slot].active = 1;
            g_w32_timers[slot].hwnd = hwnd ? hwnd : recomp_get_hwnd();
            g_w32_timers[slot].id = id;
            g_w32_timers[slot].elapse = elapse;
            g_w32_timers[slot].cb = cb;
            g_w32_timers[slot].next_ms = now + (elapse ? elapse : 10u);
        }
        sc_stdcall_ret(cpu, 4, id ? id : 1u);
        return 1;
    }
    if (strcmp(name, "KillTimer") == 0) {
        uint32_t hwnd = sc_arg32(cpu, 0), id = sc_arg32(cpu, 1);
        for (int i = 0; i < MAX_WIN32_TIMERS; ++i) {
            if (g_w32_timers[i].active && g_w32_timers[i].id == id && (hwnd == 0 || g_w32_timers[i].hwnd == hwnd)) {
                g_w32_timers[i].active = 0;
            }
        }
        sc_stdcall_ret(cpu, 2, 1);
        return 1;
    }
    if (strcmp(name, "PostMessageA") == 0) {
        recomp_post_win32_msg(sc_arg32(cpu, 0), sc_arg32(cpu, 1), sc_arg32(cpu, 2), sc_arg32(cpu, 3));
        sc_stdcall_ret(cpu, 4, 1);
        return 1;
    }
    if (strcmp(name, "SendMessageA") == 0) {
        uint32_t hwnd = sc_arg32(cpu, 0), msg = sc_arg32(cpu, 1), wp = sc_arg32(cpu, 2), lp = sc_arg32(cpu, 3);
        uint32_t ret = 0;
        uint32_t wndproc = recomp_get_wndproc();
        if (wndproc && (hwnd == recomp_get_hwnd() || hwnd == 0)) {
            push32(cpu, lp); push32(cpu, wp); push32(cpu, msg); push32(cpu, hwnd ? hwnd : recomp_get_hwnd());
            push32(cpu, RECOMP_RETURN_SENTINEL);
            recomp_call(cpu, wndproc);
            ret = cpu->eax;
        }
        sc_stdcall_ret(cpu, 4, ret);
        return 1;
    }
    if (strcmp(name, "CallWindowProcA") == 0) {
        uint32_t proc = sc_arg32(cpu, 0), hwnd = sc_arg32(cpu, 1), msg = sc_arg32(cpu, 2), wp = sc_arg32(cpu, 3), lp = sc_arg32(cpu, 4);
        uint32_t ret = 0;
        if (proc && proc < 0x10000000u) {
            push32(cpu, lp); push32(cpu, wp); push32(cpu, msg); push32(cpu, hwnd);
            push32(cpu, RECOMP_RETURN_SENTINEL);
            recomp_call(cpu, proc);
            ret = cpu->eax;
        }
        sc_stdcall_ret(cpu, 5, ret);
        return 1;
    }
    if (strcmp(name, "DefDlgProcA") == 0) { sc_stdcall_ret(cpu, 4, 0); return 1; }
    if (strcmp(name, "IsDialogMessageA") == 0) { sc_stdcall_ret(cpu, 2, 0); return 1; }
    if (strcmp(name, "GetDlgItem") == 0) { sc_stdcall_ret(cpu, 2, 0); return 1; }
    if (strcmp(name, "GetDlgCtrlID") == 0) { sc_stdcall_ret(cpu, 1, 0); return 1; }
    if (strcmp(name, "GetDlgItemTextA") == 0) { sc_stdcall_ret(cpu, 4, 0); return 1; }
    if (strcmp(name, "SetDlgItemTextA") == 0) { sc_stdcall_ret(cpu, 3, 1); return 1; }
    if (strcmp(name, "SendDlgItemMessageA") == 0) { sc_stdcall_ret(cpu, 5, 0); return 1; }
    if (strcmp(name, "EndDialog") == 0) { sc_stdcall_ret(cpu, 2, 1); return 1; }
    if (strcmp(name, "DestroyAcceleratorTable") == 0) { sc_stdcall_ret(cpu, 1, 1); return 1; }
    if (strcmp(name, "WaitForInputIdle") == 0) { sc_stdcall_ret(cpu, 2, 0); return 1; }
    if (strcmp(name, "ScreenToClient") == 0) { sc_stdcall_ret(cpu, 2, 1); return 1; }
    if (strcmp(name, "LoadStringA") == 0) {
        uint32_t hinst = sc_arg32(cpu, 0), uid = sc_arg32(cpu, 1), buf = sc_arg32(cpu, 2), maxc = sc_arg32(cpu, 3);
        uint32_t copied = 0;
        if (buf && maxc > 0) cpu->mem[buf] = 0;
        if (hinst == 0) hinst = 0x00400000u;
        if (hinst + 0x40u < cpu->mem_size && cpu->mem[hinst] == 'M' && cpu->mem[hinst + 1] == 'Z') {
            uint32_t pe_off = mem_r32(cpu, hinst + 0x3Cu);
            if (hinst + pe_off + 0x90u < cpu->mem_size && memcmp(cpu->mem + hinst + pe_off, "PE\0\0", 4) == 0) {
                uint32_t rsrc_rva = mem_r32(cpu, hinst + pe_off + 24u + 96u + 16u);
                if (rsrc_rva && hinst + rsrc_rva + 16u < cpu->mem_size) {
                    uint32_t rbase = hinst + rsrc_rva;
                    uint16_t n1 = mem_r16(cpu, rbase + 12u) + mem_r16(cpu, rbase + 14u);
                    uint32_t block_id = (uid >> 4) + 1u;
                    uint32_t str_idx = uid & 15u;
                    for (uint16_t i = 0; i < n1; ++i) {
                        uint32_t eid = mem_r32(cpu, rbase + 16u + i * 8u);
                        uint32_t eoff = mem_r32(cpu, rbase + 20u + i * 8u);
                        if (eid == 6u && (eoff & 0x80000000u)) { /* RT_STRING */
                            uint32_t d2 = rbase + (eoff & 0x7FFFFFFFu);
                            uint16_t n2 = mem_r16(cpu, d2 + 12u) + mem_r16(cpu, d2 + 14u);
                            for (uint16_t j = 0; j < n2; ++j) {
                                uint32_t bid = mem_r32(cpu, d2 + 16u + j * 8u);
                                uint32_t boff = mem_r32(cpu, d2 + 20u + j * 8u);
                                if (bid == block_id && (boff & 0x80000000u)) {
                                    uint32_t d3 = rbase + (boff & 0x7FFFFFFFu);
                                    uint32_t loff = mem_r32(cpu, d3 + 20u);
                                    uint32_t data_rva = mem_r32(cpu, rbase + loff);
                                    uint32_t p = hinst + data_rva;
                                    for (uint32_t k = 0; k < str_idx; ++k) {
                                        uint16_t sl = mem_r16(cpu, p);
                                        p += 2u + (uint32_t)sl * 2u;
                                    }
                                    uint16_t slen = mem_r16(cpu, p);
                                    p += 2u;
                                    if (buf && maxc > 0) {
                                        uint32_t n = (slen < maxc - 1u) ? slen : (maxc - 1u);
                                        for (uint32_t k = 0; k < n; ++k) {
                                            cpu->mem[buf + k] = (uint8_t)(mem_r16(cpu, p + k * 2u) & 0xFFu);
                                        }
                                        cpu->mem[buf + n] = 0;
                                        copied = n;
                                    }
                                    break;
                                }
                            }
                            break;
                        }
                    }
                }
            }
        }
        sc_stdcall_ret(cpu, 4, copied);
        return 1;
    }

    /* ======================================================================
     * GDI32.dll additions
     * ====================================================================== */
    if (strcmp(name, "GetDeviceCaps") == 0) {
        uint32_t idx = sc_arg32(cpu, 1);
        uint32_t v = 0;
        if (idx == 8) v = 640;         /* HORZRES */
        else if (idx == 10) v = 480;   /* VERTRES */
        else if (idx == 12) v = 8;     /* BITSPIXEL */
        else if (idx == 14) v = 1;     /* PLANES */
        else if (idx == 88 || idx == 90) v = 96; /* LOGPIXELSX/Y */
        else if (idx == 104) v = 256;  /* SIZEPALETTE */
        sc_stdcall_ret(cpu, 2, v);
        return 1;
    }
    if (strcmp(name, "CreateCompatibleDC") == 0) { sc_stdcall_ret(cpu, 1, 0x63000001u); return 1; }
    if (strcmp(name, "DeleteDC") == 0) { sc_stdcall_ret(cpu, 1, 1); return 1; }
    if (strcmp(name, "SelectObject") == 0) { sc_stdcall_ret(cpu, 2, 0x64000001u); return 1; }
    if (strcmp(name, "GetCurrentObject") == 0) { sc_stdcall_ret(cpu, 2, 0x64000001u); return 1; }
    if (strcmp(name, "GetObjectA") == 0) { sc_stdcall_ret(cpu, 3, 0); return 1; }
    if (strcmp(name, "CreateFontA") == 0) { sc_stdcall_ret(cpu, 14, 0x65000001u); return 1; }
    if (strcmp(name, "CreateFontIndirectA") == 0) { sc_stdcall_ret(cpu, 1, 0x65000001u); return 1; }
    if (strcmp(name, "SetTextColor") == 0 || strcmp(name, "SetBkColor") == 0 ||
        strcmp(name, "SetBkMode") == 0 || strcmp(name, "SetTextAlign") == 0) {
        sc_stdcall_ret(cpu, 2, 0);
        return 1;
    }
    if (strcmp(name, "GetTextMetricsA") == 0) {
        uint32_t tm = sc_arg32(cpu, 1);
        if (tm) { memset(cpu->mem + tm, 0, 56); mem_w32(cpu, tm, 14); mem_w32(cpu, tm + 20, 8); }
        sc_stdcall_ret(cpu, 2, 1);
        return 1;
    }
    if (strcmp(name, "GetTextExtentPoint32A") == 0) {
        uint32_t len = sc_arg32(cpu, 2), sz = sc_arg32(cpu, 3);
        if (sz) { mem_w32(cpu, sz, len * 8u); mem_w32(cpu, sz + 4, 14u); }
        sc_stdcall_ret(cpu, 4, 1);
        return 1;
    }
    if (strcmp(name, "GetTextExtentExPointA") == 0) {
        uint32_t len = sc_arg32(cpu, 2), nfit = sc_arg32(cpu, 4), sz = sc_arg32(cpu, 6);
        if (nfit) mem_w32(cpu, nfit, len);
        if (sz) { mem_w32(cpu, sz, len * 8u); mem_w32(cpu, sz + 4, 14u); }
        sc_stdcall_ret(cpu, 7, 1);
        return 1;
    }
    if (strcmp(name, "GetCharABCWidthsA") == 0) { sc_stdcall_ret(cpu, 4, 1); return 1; }
    if (strcmp(name, "TextOutA") == 0) { sc_stdcall_ret(cpu, 5, 1); return 1; }
    if (strcmp(name, "ExtTextOutA") == 0) { sc_stdcall_ret(cpu, 8, 1); return 1; }
    if (strcmp(name, "MoveToEx") == 0) { sc_stdcall_ret(cpu, 4, 1); return 1; }
    if (strcmp(name, "Rectangle") == 0) { sc_stdcall_ret(cpu, 5, 1); return 1; }
    if (strcmp(name, "SetDIBColorTable") == 0) { sc_stdcall_ret(cpu, 4, sc_arg32(cpu, 2)); return 1; }
    if (strcmp(name, "GetSystemPaletteUse") == 0) { sc_stdcall_ret(cpu, 1, 1); return 1; }
    if (strcmp(name, "SetSystemPaletteUse") == 0) { sc_stdcall_ret(cpu, 2, 1); return 1; }
    if (strcmp(name, "AnimatePalette") == 0) { sc_stdcall_ret(cpu, 4, 1); return 1; }
    if (strcmp(name, "CreateDIBSection") == 0) {
        uint32_t pbmi = sc_arg32(cpu, 1), ppbits = sc_arg32(cpu, 3);
        int32_t w = pbmi ? (int32_t)mem_r32(cpu, pbmi + 4) : 640;
        int32_t h = pbmi ? (int32_t)mem_r32(cpu, pbmi + 8) : 480;
        if (w < 0) w = -w; if (h < 0) h = -h;
        if (w == 0) w = 640; if (h == 0) h = 480;
        uint32_t bits = recomp_heap_alloc(cpu, (uint32_t)(w * h * 4), 1);
        if (ppbits) mem_w32(cpu, ppbits, bits);
        sc_stdcall_ret(cpu, 6, 0x67000003u);
        return 1;
    }
    if (strcmp(name, "CreatePalette") == 0) { sc_stdcall_ret(cpu, 1, 0x66000001u); return 1; }
    if (strcmp(name, "SelectPalette") == 0) { sc_stdcall_ret(cpu, 3, 0x66000001u); return 1; }
    if (strcmp(name, "RealizePalette") == 0) { sc_stdcall_ret(cpu, 1, 0); return 1; }
    if (strcmp(name, "GetPaletteEntries") == 0 || strcmp(name, "SetPaletteEntries") == 0 ||
        strcmp(name, "GetSystemPaletteEntries") == 0) {
        sc_stdcall_ret(cpu, 4, sc_arg32(cpu, 2));
        return 1;
    }
    if (strcmp(name, "CreateDIBitmap") == 0) { sc_stdcall_ret(cpu, 6, 0x67000001u); return 1; }
    if (strcmp(name, "GetDIBits") == 0) { sc_stdcall_ret(cpu, 7, 0); return 1; }
    if (strcmp(name, "CreateRectRgn") == 0) { sc_stdcall_ret(cpu, 4, 0x68000001u); return 1; }
    if (strcmp(name, "CombineRgn") == 0) { sc_stdcall_ret(cpu, 4, 2); return 1; }
    if (strcmp(name, "GetRegionData") == 0) { sc_stdcall_ret(cpu, 3, 0); return 1; }
    if (strcmp(name, "RectInRegion") == 0) { sc_stdcall_ret(cpu, 2, 1); return 1; }
    if (strcmp(name, "GdiFlush") == 0) { sc_stdcall_ret(cpu, 0, 1); return 1; }

    /* ======================================================================
     * WINMM.dll / GDI32 / USER32 additions for lifted smackw32.dll
     * ====================================================================== */
    if (strcmp(name, "waveOutOpen") == 0) { sc_stdcall_ret(cpu, 6, 1); return 1; }
    if (strcmp(name, "waveOutClose") == 0 || strcmp(name, "waveOutReset") == 0) { sc_stdcall_ret(cpu, 1, 0); return 1; }
    if (strcmp(name, "waveOutPrepareHeader") == 0 || strcmp(name, "waveOutUnprepareHeader") == 0 ||
        strcmp(name, "waveOutWrite") == 0) { sc_stdcall_ret(cpu, 3, 0); return 1; }
    if (strcmp(name, "waveOutSetVolume") == 0 || strcmp(name, "waveOutGetID") == 0) { sc_stdcall_ret(cpu, 2, 0); return 1; }
    if (strcmp(name, "timeSetEvent") == 0) {
        uint32_t delay = sc_arg32(cpu, 0), cb = sc_arg32(cpu, 2), user = sc_arg32(cpu, 3), flags = sc_arg32(cpu, 4);
        uint32_t tid = 0;
        /* Skip concurrent pthread for smackw32.dll (0x01100000..0x011FFFFF) — races with SmackDoFrame */
        if (cb && cb < 0x10000000u && !(cb >= 0x01100000u && cb < 0x01200000u)) {
            pthread_mutex_lock(&g_mm_mtx);
            for (uint32_t i = 0; i < MAX_MM_TIMERS; ++i) {
                if (!g_mm_timers[i].active) {
                    MmTimerSlot *s = &g_mm_timers[i];
                    if (!s->stack_top) {
                        uint32_t sb = recomp_heap_alloc(cpu, 256u * 1024u, 0);
                        s->stack_top = sb ? ((sb + 256u * 1024u - 64u) & ~15u) : 0u;
                    }
                    if (s->stack_top) {
                        s->id = i + 1u;
                        s->delay_ms = delay;
                        s->cb_va = cb;
                        s->user = user;
                        s->periodic = (flags & 1u) != 0;
                        s->mem = cpu->mem;
                        s->mem_size = cpu->mem_size;
                        s->active = 1;
                        pthread_t pt;
                        pthread_attr_t pattr;
                        pthread_attr_init(&pattr);
                        pthread_attr_setstacksize(&pattr, 1024u * 1024u);
                        if (pthread_create(&pt, &pattr, mm_timer_thread, s) == 0) {
                            pthread_detach(pt);
                            tid = s->id;
                        } else {
                            s->active = 0;
                        }
                        pthread_attr_destroy(&pattr);
                    }
                    break;
                }
            }
            pthread_mutex_unlock(&g_mm_mtx);
        }
        sc_stdcall_ret(cpu, 5, tid ? tid : 1u);
        return 1;
    }
    if (strcmp(name, "timeKillEvent") == 0) {
        uint32_t id = sc_arg32(cpu, 0);
        if (id >= 1u && id <= MAX_MM_TIMERS) g_mm_timers[id - 1u].active = 0;
        sc_stdcall_ret(cpu, 1, 0);
        return 1;
    }
    if (strcmp(name, "StretchBlt") == 0) { sc_stdcall_ret(cpu, 11, 1); return 1; }
    if (strcmp(name, "StretchDIBits") == 0) { sc_stdcall_ret(cpu, 13, 1); return 1; }
    if (strcmp(name, "BitBlt") == 0) { sc_stdcall_ret(cpu, 9, 1); return 1; }
    if (strcmp(name, "PatBlt") == 0) { sc_stdcall_ret(cpu, 6, 1); return 1; }
    if (strcmp(name, "CreateCompatibleBitmap") == 0) { sc_stdcall_ret(cpu, 3, 0x67000002u); return 1; }
    if (strcmp(name, "SetStretchBltMode") == 0) { sc_stdcall_ret(cpu, 2, 3); return 1; }
    if (strcmp(name, "GetPixel") == 0) { sc_stdcall_ret(cpu, 3, 0); return 1; }
    if (strcmp(name, "SetPixel") == 0) { sc_stdcall_ret(cpu, 4, 0); return 1; }
    if (strcmp(name, "IsChild") == 0) { sc_stdcall_ret(cpu, 2, 0); return 1; }
    if (strcmp(name, "SystemParametersInfoA") == 0) { sc_stdcall_ret(cpu, 4, 1); return 1; }

    /* ======================================================================
     * VERSION.dll / SHELL32.dll / comdlg32.dll
     * ====================================================================== */
    if (strcmp(name, "GetFileVersionInfoSizeA") == 0) { sc_stdcall_ret(cpu, 2, 0); return 1; }
    if (strcmp(name, "GetFileVersionInfoA") == 0) { sc_stdcall_ret(cpu, 4, 0); return 1; }
    if (strcmp(name, "VerQueryValueA") == 0) { sc_stdcall_ret(cpu, 4, 0); return 1; }
    if (strcmp(name, "FindExecutableA") == 0) { sc_stdcall_ret(cpu, 3, 0); return 1; }
    if (strcmp(name, "ShellExecuteA") == 0) { sc_stdcall_ret(cpu, 6, 33); return 1; }
    if (strcmp(name, "SHGetSpecialFolderLocation") == 0) { sc_stdcall_ret(cpu, 3, 1); return 1; }
    if (strcmp(name, "SHGetPathFromIDListA") == 0) { sc_stdcall_ret(cpu, 2, 0); return 1; }
    if (strcmp(name, "GetSaveFileNameA") == 0) { sc_stdcall_ret(cpu, 1, 0); return 1; }

    return 0;
}
