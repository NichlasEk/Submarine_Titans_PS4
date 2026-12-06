#include "recomp_cpu.h"
#include "recomp_hal.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

extern const char *recomp_import_dll(uint32_t idx);
extern const char *recomp_import_name(uint32_t idx);
extern int recomp_register_dynamic_import(const char *dll, const char *name);

/* External COM entry points (implemented in recomp_com.c) */
extern uint32_t recomp_ddraw_enumerate_a(RecompCpu *cpu, uint32_t cb, uint32_t ctx);
extern uint32_t recomp_ddraw_enumerate_ex_a(RecompCpu *cpu, uint32_t cb, uint32_t ctx, uint32_t flags);
extern uint32_t recomp_ddraw_create_ex(RecompCpu *cpu, uint32_t guid, uint32_t ppdd, uint32_t iid, uint32_t unk);
extern uint32_t recomp_dinput_create_ex(RecompCpu *cpu, uint32_t hinst, uint32_t ver, uint32_t riid, uint32_t ppdi, uint32_t unk);
extern uint32_t recomp_co_create_instance(RecompCpu *cpu, uint32_t clsid, uint32_t unk, uint32_t ctx, uint32_t riid, uint32_t ppv);
extern uint32_t recomp_dsound_create(RecompCpu *cpu, uint32_t lpcGuid, uint32_t ppDS, uint32_t pUnkOuter);
extern uint32_t recomp_audiere_open_device(RecompCpu *cpu, uint32_t name, uint32_t params);
extern uint32_t recomp_audiere_open_sample_source(RecompCpu *cpu, uint32_t filename, uint32_t fmt);
extern uint32_t recomp_audiere_open_sound(RecompCpu *cpu, uint32_t dev, uint32_t src, uint32_t streaming);

static inline uint32_t arg32(const RecompCpu *cpu, int idx) {
    return mem_r32(cpu, cpu->esp + 4u + (uint32_t)idx * 4u);
}
static inline void stdcall_ret(RecompCpu *cpu, int nargs, uint32_t ret_val) {
    cpu->eax = ret_val;
    cpu->esp += 4u + (uint32_t)nargs * 4u;
}

static __thread uint32_t g_last_error = 0;
static uint32_t g_cmdline_va = 0;
static uint32_t g_env_a_va = 0;
static uint32_t g_env_w_va = 0;
static char     g_game_root[512] = "extracted";
static char     g_cur_dir[512] = "C:\\SubTitans";

void recomp_set_game_root(const char *root) {
    if (root && root[0]) {
        snprintf(g_game_root, sizeof(g_game_root), "%s", root);
    }
}

/* --------------------------------------------------------------------------
 * Case-insensitive path resolution inside g_game_root
 * -------------------------------------------------------------------------- */
int recomp_resolve_game_path(const char *win_path, char *out, size_t out_sz, int for_write) {
    char rel[512];
    const char *p = win_path;
    /* Strip drive prefix like C:\StarCraft II\ or .\ */
    if (p[0] && p[1] == ':') {
        p += 2;
        if (*p == '\\' || *p == '/') p++;
        if (strncasecmp(p, "SubTitans\\", 10) == 0 || strncasecmp(p, "SubTitans/", 10) == 0) {
            p += 10;
        } else if (strcasecmp(p, "SubTitans") == 0) {
            p += 9;
        } else if (strncasecmp(p, "Submarine Titans\\", 17) == 0 || strncasecmp(p, "Submarine Titans/", 17) == 0) {
            p += 17;
        } else if (strcasecmp(p, "Submarine Titans") == 0) {
            p += 16;
        }
    }
    while (*p == '.' && (p[1] == '\\' || p[1] == '/')) p += 2;
    while (*p == '\\' || *p == '/') p++;

    size_t ri = 0;
    for (; *p && ri + 1 < sizeof(rel); ++p) {
        rel[ri++] = (*p == '\\') ? '/' : *p;
    }
    rel[ri] = '\0';

    /* Walk each component case-insensitively under root */
    const char *root = g_game_root;
#ifdef __PS4__
    if (strncmp(g_game_root, "/app0", 5) == 0) {
        if (for_write) {
            mkdir("/data/subtitans", 0777);
            mkdir("/data/subtitans/Save", 0777);
            root = "/data/subtitans";
        } else {
            char probe_rw[1024];
            struct stat st;
            snprintf(probe_rw, sizeof(probe_rw), "/data/subtitans/%s", rel);
            if (stat(probe_rw, &st) == 0 && !S_ISDIR(st.st_mode)) {
                snprintf(out, out_sz, "%s", probe_rw);
                return 0;
            }
        }
    }
#endif
    snprintf(out, out_sz, "%s", root);
    char *tok_save = NULL;
    char rel_copy[512];
    snprintf(rel_copy, sizeof(rel_copy), "%s", rel);
    char *comp = strtok_r(rel_copy, "/", &tok_save);
    while (comp) {
        if (strcmp(comp, ".") == 0) {
            comp = strtok_r(NULL, "/", &tok_save);
            continue;
        }
        DIR *d = opendir(out);
        int found = 0;
        if (d) {
            struct dirent *ent;
            while ((ent = readdir(d)) != NULL) {
                if (strcasecmp(ent->d_name, comp) == 0) {
                    size_t cur = strlen(out);
                    snprintf(out + cur, out_sz - cur, "/%s", ent->d_name);
                    found = 1;
                    break;
                }
            }
            closedir(d);
        }
        if (!found) {
            size_t cur = strlen(out);
            snprintf(out + cur, out_sz - cur, "/%s", comp);
            if (!for_write) {
                /* Keep going in case caller checks stat */
            }
        }
        comp = strtok_r(NULL, "/", &tok_save);
    }
    return 0;
}

/* File handle table: handles 0x30000001.. */
#define MAX_OPEN_FILES 128
#define FILE_HANDLE_BASE 0x30000001u
typedef struct OpenFile {
    FILE    *fp;
    uint8_t *mem;
    size_t   size;
    size_t   pos;
} OpenFile;
static OpenFile g_files[MAX_OPEN_FILES];
static pthread_mutex_t g_files_mtx = PTHREAD_MUTEX_INITIALIZER;
void recomp_files_lock(void) { pthread_mutex_lock(&g_files_mtx); }
void recomp_files_unlock(void) { pthread_mutex_unlock(&g_files_mtx); }

static uint32_t alloc_file_handle(FILE *fp) {
    pthread_mutex_lock(&g_files_mtx);
    for (uint32_t i = 0; i < MAX_OPEN_FILES; ++i) {
        if (!g_files[i].fp && !g_files[i].mem) {
            g_files[i].fp = fp;
            g_files[i].mem = NULL;
            g_files[i].size = 0;
            g_files[i].pos = 0;
            pthread_mutex_unlock(&g_files_mtx);
            return FILE_HANDLE_BASE + i;
        }
    }
    pthread_mutex_unlock(&g_files_mtx);
    return 0xFFFFFFFFu;
}
static uint32_t alloc_mem_file_handle(uint8_t *buf, size_t size) {
    pthread_mutex_lock(&g_files_mtx);
    for (uint32_t i = 0; i < MAX_OPEN_FILES; ++i) {
        if (!g_files[i].fp && !g_files[i].mem) {
            g_files[i].fp = NULL;
            g_files[i].mem = buf;
            g_files[i].size = size;
            g_files[i].pos = 0;
            pthread_mutex_unlock(&g_files_mtx);
            return FILE_HANDLE_BASE + i;
        }
    }
    pthread_mutex_unlock(&g_files_mtx);
    return 0xFFFFFFFFu;
}
static OpenFile *get_open_file(uint32_t h) {
    if (h >= FILE_HANDLE_BASE && h < FILE_HANDLE_BASE + MAX_OPEN_FILES) {
        OpenFile *of = &g_files[h - FILE_HANDLE_BASE];
        if (of->fp || of->mem) return of;
    }
    return NULL;
}
FILE *recomp_get_file_by_handle(uint32_t h) {
    OpenFile *of = get_open_file(h);
    return of ? of->fp : NULL;
}
extern int recomp_win32_sc_dispatch(RecompCpu *cpu, const char *dll, const char *name);

/* Pad 640x480 paletted TGA (box01.tga) to centered 854x480 for 16:9 widescreen */
static uint8_t *try_pad_splash_tga_16_9(FILE *fp, size_t *out_size) {
    if (fseek(fp, 0, SEEK_END) != 0) return NULL;
    long fsz = ftell(fp);
    if (fsz < 18 + 768 + 640 * 480) { fseek(fp, 0, SEEK_SET); return NULL; }
    fseek(fp, 0, SEEK_SET);
    uint8_t *raw = (uint8_t *)malloc((size_t)fsz);
    if (!raw) return NULL;
    if (fread(raw, 1, (size_t)fsz, fp) != (size_t)fsz) {
        free(raw);
        fseek(fp, 0, SEEK_SET);
        return NULL;
    }
    uint16_t w = (uint16_t)(raw[12] | (raw[13] << 8));
    uint16_t h = (uint16_t)(raw[14] | (raw[15] << 8));
    if (raw[0] != 0 || raw[1] != 1 || raw[2] != 1 || raw[7] != 24 || raw[16] != 8 || w != 640 || h != 480) {
        free(raw);
        fseek(fp, 0, SEEK_SET);
        return NULL;
    }
    const size_t new_w = 854, new_h = 480, x_off = (new_w - 640) / 2;
    const size_t hdr_pal = 18 + 256 * 3;
    const size_t new_sz = hdr_pal + new_w * new_h;
    uint8_t *dst = (uint8_t *)calloc(1, new_sz);
    if (!dst) { free(raw); fseek(fp, 0, SEEK_SET); return NULL; }
    memcpy(dst, raw, hdr_pal);
    dst[12] = (uint8_t)(new_w & 0xFF);
    dst[13] = (uint8_t)((new_w >> 8) & 0xFF);
    for (size_t y = 0; y < new_h; ++y) {
        memcpy(dst + hdr_pal + y * new_w + x_off, raw + hdr_pal + y * 640, 640);
    }
    free(raw);
    *out_size = new_sz;
    return dst;
}

/* FindFirstFile handle table: 0x31000001.. */
#define MAX_FIND_HANDLES 32
#define FIND_HANDLE_BASE 0x31000001u
typedef struct FindState {
    DIR *dir;
    char pattern[128];
} FindState;
static FindState g_finds[MAX_FIND_HANDLES];

static int wildcard_match(const char *pat, const char *str) {
    while (*pat) {
        if (*pat == '*') {
            pat++;
            if (!*pat) return 1;
            while (*str) {
                if (wildcard_match(pat, str)) return 1;
                str++;
            }
            return 0;
        } else if (*pat == '?' || tolower((unsigned char)*pat) == tolower((unsigned char)*str)) {
            if (!*str) return 0;
            pat++;
            str++;
        } else {
            return 0;
        }
    }
    return *str == '\0';
}

/* Dynamic DLL handle table: 0x40000001.. */
#define MAX_DLL_HANDLES 32
#define DLL_HANDLE_BASE 0x40000001u
static char g_dll_names[MAX_DLL_HANDLES][64];
static uint32_t g_dll_count = 0;

/* Registered window proc */
static uint32_t g_wndproc_va = 0;
static uint32_t g_hwnd = 0x50000001u;
static uint32_t g_peek_count = 0;

/* Real Win32 message queue for PostMessageA / PeekMessageA / GetMessageA */
typedef struct WinMsg {
    uint32_t hwnd;
    uint32_t msg;
    uint32_t wp;
    uint32_t lp;
} WinMsg;
#define WIN_MSG_Q_SIZE 256
static WinMsg g_msg_q[WIN_MSG_Q_SIZE];
static uint32_t g_msg_head = 0, g_msg_tail = 0;

uint32_t recomp_get_wndproc(void) { return g_wndproc_va; }
uint32_t recomp_get_hwnd(void) { return g_hwnd; }

static pthread_mutex_t g_msg_mtx = PTHREAD_MUTEX_INITIALIZER;

void recomp_post_win32_msg(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    pthread_mutex_lock(&g_msg_mtx);
    if (msg == 0x0200u && g_msg_head != g_msg_tail) {
        uint32_t prev = (g_msg_tail + WIN_MSG_Q_SIZE - 1u) % WIN_MSG_Q_SIZE;
        if (g_msg_q[prev].msg == 0x0200u) {
            g_msg_q[prev].wp = wp;
            g_msg_q[prev].lp = lp;
            pthread_mutex_unlock(&g_msg_mtx);
            return;
        }
    }
    uint32_t next = (g_msg_tail + 1u) % WIN_MSG_Q_SIZE;
    if (next == g_msg_head) { pthread_mutex_unlock(&g_msg_mtx); return; }
    g_msg_q[g_msg_tail].hwnd = hwnd ? hwnd : g_hwnd;
    g_msg_q[g_msg_tail].msg = msg;
    g_msg_q[g_msg_tail].wp = wp;
    g_msg_q[g_msg_tail].lp = lp;
    g_msg_tail = next;
    pthread_mutex_unlock(&g_msg_mtx);
}

static int pop_win32_msg(WinMsg *out, int remove) {
    pthread_mutex_lock(&g_msg_mtx);
    if (g_msg_head == g_msg_tail) { pthread_mutex_unlock(&g_msg_mtx); return 0; }
    *out = g_msg_q[g_msg_head];
    if (remove) g_msg_head = (g_msg_head + 1u) % WIN_MSG_Q_SIZE;
    pthread_mutex_unlock(&g_msg_mtx);
    return 1;
}

static void ensure_process_strings(RecompCpu *cpu) {
    if (g_cmdline_va == 0) {
        const char *cmd = "C:\\SubTitans\\ST.exe";
        g_cmdline_va = recomp_heap_alloc(cpu, (uint32_t)strlen(cmd) + 1u, 1);
        memcpy(cpu->mem + g_cmdline_va, cmd, strlen(cmd) + 1u);
    }
    if (g_env_a_va == 0) {
        const char env[] = "PATH=C:\\SubTitans\0\0";
        g_env_a_va = recomp_heap_alloc(cpu, (uint32_t)sizeof(env), 1);
        memcpy(cpu->mem + g_env_a_va, env, sizeof(env));
    }
    if (g_env_w_va == 0) {
        const char env[] = "PATH=C:\\SubTitans";
        g_env_w_va = recomp_heap_alloc(cpu, (uint32_t)(sizeof(env) + 2) * 2u, 1);
        for (size_t i = 0; i < sizeof(env); ++i) {
            mem_w16(cpu, g_env_w_va + (uint32_t)i * 2u, (uint16_t)(uint8_t)env[i]);
        }
    }
}

void recomp_win32_dispatch(RecompCpu *cpu, uint32_t idx) {
    const char *dll = recomp_import_dll(idx);
    const char *name = recomp_import_name(idx);
    static int s_trace = -1;
    if (s_trace < 0) s_trace = (getenv("DK2_TRACE") != NULL);
    if (s_trace && strcmp(name, "EnterCriticalSection") != 0 &&
        strcmp(name, "LeaveCriticalSection") != 0 &&
        strcmp(name, "HeapAlloc") != 0 && strcmp(name, "HeapFree") != 0 &&
        strcmp(name, "TlsGetValue") != 0 && strcmp(name, "GetLastError") != 0) {
        if (strcmp(name, "CreateFileA") == 0 || strcmp(name, "GetFileAttributesA") == 0 ||
            strcmp(name, "FindFirstFileA") == 0 || strcmp(name, "LoadLibraryA") == 0) {
            uint32_t s = arg32(cpu, 0);
            fprintf(stderr, "[TRACE] %s!%s(\"%s\")\n", dll, name,
                    (s && s < cpu->mem_size) ? (const char *)(cpu->mem + s) : "");
        } else if (strcmp(name, "RegOpenKeyExA") == 0 || strcmp(name, "RegOpenKeyA") == 0 ||
                   strcmp(name, "RegQueryValueExA") == 0 || strcmp(name, "RegCreateKeyExA") == 0) {
            uint32_t s = arg32(cpu, 1);
            fprintf(stderr, "[TRACE] %s!%s(\"%s\")\n", dll, name,
                    (s && s < cpu->mem_size) ? (const char *)(cpu->mem + s) : "");
        } else {
            fprintf(stderr, "[TRACE] %s!%s(0x%x, 0x%x)\n", dll, name, arg32(cpu, 0), arg32(cpu, 1));
        }
    }

    ensure_process_strings(cpu);

    /* ---- DirectDraw / DirectInput / COM ---- */
    if (strcmp(name, "DirectDrawEnumerateA") == 0) {
        uint32_t r = recomp_ddraw_enumerate_a(cpu, arg32(cpu, 0), arg32(cpu, 1));
        stdcall_ret(cpu, 2, r);
        return;
    }
    if (strcmp(name, "DirectDrawEnumerateExA") == 0) {
        uint32_t r = recomp_ddraw_enumerate_ex_a(cpu, arg32(cpu, 0), arg32(cpu, 1), arg32(cpu, 2));
        stdcall_ret(cpu, 3, r);
        return;
    }
    if (strcmp(name, "DirectDrawCreate") == 0) {
        uint32_t r = recomp_ddraw_create_ex(cpu, arg32(cpu, 0), arg32(cpu, 1), 0, arg32(cpu, 2));
        stdcall_ret(cpu, 3, r);
        return;
    }
    if (strcmp(name, "DirectDrawCreateEx") == 0) {
        uint32_t r = recomp_ddraw_create_ex(cpu, arg32(cpu, 0), arg32(cpu, 1), arg32(cpu, 2), arg32(cpu, 3));
        stdcall_ret(cpu, 4, r);
        return;
    }
    if (strcmp(name, "DirectInputCreateA") == 0) {
        uint32_t r = recomp_dinput_create_ex(cpu, arg32(cpu, 0), arg32(cpu, 1), 0, arg32(cpu, 2), arg32(cpu, 3));
        stdcall_ret(cpu, 4, r);
        return;
    }
    if (strcmp(name, "DirectInputCreateEx") == 0) {
        uint32_t r = recomp_dinput_create_ex(cpu, arg32(cpu, 0), arg32(cpu, 1), arg32(cpu, 2), arg32(cpu, 3), arg32(cpu, 4));
        stdcall_ret(cpu, 5, r);
        return;
    }
    if (strcmp(name, "DirectSoundCreate") == 0) {
        uint32_t r = recomp_dsound_create(cpu, arg32(cpu, 0), arg32(cpu, 1), arg32(cpu, 2));
        stdcall_ret(cpu, 3, r);
        return;
    }
    if (strcmp(name, "CoCreateInstance") == 0) {
        uint32_t r = recomp_co_create_instance(cpu, arg32(cpu, 0), arg32(cpu, 1), arg32(cpu, 2), arg32(cpu, 3), arg32(cpu, 4));
        stdcall_ret(cpu, 5, r);
        return;
    }

    /* ---- KERNEL32 CRT / process / memory ---- */
    if (strcmp(name, "GetVersion") == 0) { stdcall_ret(cpu, 0, 0x08930005u); return; }
    if (strcmp(name, "GetVersionExA") == 0) {
        uint32_t ptr = arg32(cpu, 0);
        if (ptr) {
            mem_w32(cpu, ptr + 4, 5); mem_w32(cpu, ptr + 8, 0);
            mem_w32(cpu, ptr + 12, 2195); mem_w32(cpu, ptr + 16, 2);
            mem_w8(cpu, ptr + 20, 0);
        }
        stdcall_ret(cpu, 1, 1);
        return;
    }
    if (strcmp(name, "HeapCreate") == 0) { stdcall_ret(cpu, 3, 0x10000001u); return; }
    if (strcmp(name, "HeapDestroy") == 0) { stdcall_ret(cpu, 1, 1); return; }
    if (strcmp(name, "HeapAlloc") == 0) {
        uint32_t p = recomp_heap_alloc(cpu, arg32(cpu, 2), (arg32(cpu, 1) & 8u) != 0);
        stdcall_ret(cpu, 3, p);
        return;
    }
    if (strcmp(name, "HeapReAlloc") == 0) {
        uint32_t oldp = arg32(cpu, 2), bytes = arg32(cpu, 3);
        uint32_t old_sz = oldp ? recomp_heap_size(cpu, oldp) : 0u;
        uint32_t newp = recomp_heap_alloc(cpu, bytes, (arg32(cpu, 1) & 8u) != 0);
        if (oldp && newp && bytes) {
            uint32_t copy_sz = (old_sz && old_sz < bytes) ? old_sz : bytes;
            memcpy(cpu->mem + newp, cpu->mem + oldp, copy_sz);
            recomp_heap_free(cpu, oldp);
        }
        stdcall_ret(cpu, 4, newp);
        return;
    }
    if (strcmp(name, "HeapFree") == 0) {
        recomp_heap_free(cpu, arg32(cpu, 2));
        stdcall_ret(cpu, 3, 1);
        return;
    }
    if (strcmp(name, "HeapSize") == 0) {
        uint32_t sz = recomp_heap_size(cpu, arg32(cpu, 2));
        stdcall_ret(cpu, 3, sz ? sz : 4096u);
        return;
    }
    if (strcmp(name, "VirtualAlloc") == 0) {
        uint32_t lpAddr = arg32(cpu, 0);
        uint32_t dwSize = arg32(cpu, 1);
        uint32_t flType = arg32(cpu, 2);
        /* MEM_COMMIT (0x1000) on an already-reserved address returns lpAddr in-place */
        if (lpAddr != 0 && (flType & 0x2000u) == 0 && lpAddr < cpu->mem_size) {
            stdcall_ret(cpu, 4, lpAddr);
            return;
        }
        uint32_t sz = (dwSize + 0xFFFFu) & ~0xFFFFu;
        if (sz == 0) sz = 0x10000u;
        /* Tracked 64 KB-aligned VirtualAlloc so VirtualQuery & VirtualFree work accurately for dlmalloc */
        extern uint32_t recomp_valloc_record(RecompCpu *cpu, uint32_t sz);
        uint32_t p = recomp_valloc_record(cpu, sz);
        stdcall_ret(cpu, 4, p);
        return;
    }
    if (strcmp(name, "VirtualFree") == 0) {
        uint32_t lpAddr = arg32(cpu, 0);
        uint32_t dwSize = arg32(cpu, 1);
        uint32_t dwType = arg32(cpu, 2);
        extern void recomp_valloc_free(RecompCpu *cpu, uint32_t lpAddr, uint32_t dwSize, uint32_t dwType);
        recomp_valloc_free(cpu, lpAddr, dwSize, dwType);
        stdcall_ret(cpu, 3, 1);
        return;
    }
    if (strcmp(name, "VirtualProtect") == 0) {
        uint32_t oldp = arg32(cpu, 3);
        if (oldp) mem_w32(cpu, oldp, 0x40u);
        stdcall_ret(cpu, 4, 1);
        return;
    }
    if (strcmp(name, "GlobalAlloc") == 0) {
        uint32_t p = recomp_heap_alloc(cpu, arg32(cpu, 1), (arg32(cpu, 0) & 0x40u) != 0);
        stdcall_ret(cpu, 2, p);
        return;
    }
    if (strcmp(name, "GlobalLock") == 0) { stdcall_ret(cpu, 1, arg32(cpu, 0)); return; }
    if (strcmp(name, "GlobalUnlock") == 0) { stdcall_ret(cpu, 1, 1); return; }
    if (strcmp(name, "GetStartupInfoA") == 0) {
        uint32_t ptr = arg32(cpu, 0);
        if (ptr) { memset(cpu->mem + ptr, 0, 68); mem_w32(cpu, ptr, 68); }
        stdcall_ret(cpu, 1, 0);
        return;
    }
    if (strcmp(name, "GetCommandLineA") == 0) { stdcall_ret(cpu, 0, g_cmdline_va); return; }
    if (strcmp(name, "GetEnvironmentStrings") == 0 || strcmp(name, "GetEnvironmentStringsA") == 0) {
        stdcall_ret(cpu, 0, g_env_a_va); return;
    }
    if (strcmp(name, "GetEnvironmentStringsW") == 0) { stdcall_ret(cpu, 0, g_env_w_va); return; }
    if (strcmp(name, "FreeEnvironmentStringsA") == 0 || strcmp(name, "FreeEnvironmentStringsW") == 0) {
        stdcall_ret(cpu, 1, 1); return;
    }
    if (strcmp(name, "GetModuleHandleA") == 0) {
        uint32_t m_va = arg32(cpu, 0);
        uint32_t ret = 0x00400000u;
        if (m_va) {
            const char *mname = (const char *)(cpu->mem + m_va);
            if (strcasecmp(mname, "st_string.dll") == 0 || strcasecmp(mname, "st_string") == 0) {
                ret = 0x10000000u;
            }
        }
        stdcall_ret(cpu, 1, ret);
        return;
    }
    if (strcmp(name, "GetModuleFileNameA") == 0) {
        uint32_t buf = arg32(cpu, 1), sz = arg32(cpu, 2);
        const char *path = "C:\\SubTitans\\ST.exe";
        uint32_t len = (uint32_t)strlen(path);
        uint32_t n = (buf && sz > 0) ? (len < sz - 1u ? len : sz - 1u) : 0u;
        if (n) { memcpy(cpu->mem + buf, path, n); cpu->mem[buf + n] = 0; }
        stdcall_ret(cpu, 3, n);
        return;
    }
    if (strcmp(name, "GetCurrentDirectoryA") == 0) {
        uint32_t sz = arg32(cpu, 0), buf = arg32(cpu, 1);
        uint32_t len = (uint32_t)strlen(g_cur_dir);
        if (buf && sz > len) {
            memcpy(cpu->mem + buf, g_cur_dir, len + 1u);
            stdcall_ret(cpu, 2, len);
        } else {
            stdcall_ret(cpu, 2, len + 1u);
        }
        return;
    }
    if (strcmp(name, "SetCurrentDirectoryA") == 0) {
        uint32_t p = arg32(cpu, 0);
        if (p) snprintf(g_cur_dir, sizeof(g_cur_dir), "%s", (const char *)(cpu->mem + p));
        stdcall_ret(cpu, 1, 1);
        return;
    }
    if (strcmp(name, "SetEnvironmentVariableA") == 0) { stdcall_ret(cpu, 2, 1); return; }
    if (strcmp(name, "IsBadReadPtr") == 0 || strcmp(name, "IsBadWritePtr") == 0) { stdcall_ret(cpu, 2, 0); return; }
    if (strcmp(name, "IsBadCodePtr") == 0) { stdcall_ret(cpu, 1, 0); return; }
    if (strcmp(name, "WaitForSingleObject") == 0) {
        extern uint32_t recomp_wait_for_single_object(uint32_t h, uint32_t ms);
        uint32_t r = recomp_wait_for_single_object(arg32(cpu, 0), arg32(cpu, 1));
        stdcall_ret(cpu, 2, r);
        return;
    }
    if (strcmp(name, "FileTimeToLocalFileTime") == 0) {
        uint32_t s = arg32(cpu, 0), d = arg32(cpu, 1);
        if (s && d) mem_w64(cpu, d, mem_r64(cpu, s));
        stdcall_ret(cpu, 2, 1); return;
    }
    if (strcmp(name, "FileTimeToSystemTime") == 0) {
        uint32_t d = arg32(cpu, 1);
        if (d) { memset(cpu->mem + d, 0, 16); mem_w16(cpu, d, 2000); mem_w16(cpu, d + 2, 3); mem_w16(cpu, d + 6, 31); }
        stdcall_ret(cpu, 2, 1); return;
    }
    if (strcmp(name, "CompareStringA") == 0) {
        uint32_t flags = arg32(cpu, 1);
        uint32_t s1 = arg32(cpu, 2), s2 = arg32(cpu, 4);
        int32_t n1 = (int32_t)arg32(cpu, 3), n2 = (int32_t)arg32(cpu, 5);
        const char *p1 = s1 ? (const char *)(cpu->mem + s1) : "";
        const char *p2 = s2 ? (const char *)(cpu->mem + s2) : "";
        if (n1 < 0) n1 = (int32_t)strlen(p1);
        if (n2 < 0) n2 = (int32_t)strlen(p2);
        int icase = (flags & 1u) != 0;
        int n = (n1 < n2) ? n1 : n2;
        int c = 0;
        for (int i = 0; i < n; i++) {
            unsigned char a = (unsigned char)p1[i];
            unsigned char b = (unsigned char)p2[i];
            if (icase) { a = (unsigned char)tolower(a); b = (unsigned char)tolower(b); }
            if (a != b) { c = (int)a - (int)b; break; }
        }
        if (c == 0) c = n1 - n2;
        stdcall_ret(cpu, 6, c < 0 ? 1u : (c > 0 ? 3u : 2u));
        return;
    }
    if (strcmp(name, "CompareStringW") == 0) { stdcall_ret(cpu, 6, 2); return; }
    if (strcmp(name, "CreateProcessA") == 0) {
        uint32_t app = arg32(cpu, 0), cmd = arg32(cpu, 1);
        fprintf(stderr, "[win32] CreateProcessA(app=\"%s\", cmd=\"%s\") -> 0 (skipped)\n",
                app ? (const char *)(cpu->mem + app) : "",
                cmd ? (const char *)(cpu->mem + cmd) : "");
        stdcall_ret(cpu, 10, 0);
        return;
    }
    if (strcmp(name, "GetExitCodeProcess") == 0) {
        uint32_t p = arg32(cpu, 1);
        if (p) mem_w32(cpu, p, 0);
        stdcall_ret(cpu, 2, 1);
        return;
    }
    if (strcmp(name, "GetFullPathNameA") == 0) {
        uint32_t fn = arg32(cpu, 0), sz = arg32(cpu, 1), buf = arg32(cpu, 2), fpart = arg32(cpu, 3);
        const char *s = fn ? (const char *)(cpu->mem + fn) : "";
        char full[512];
        if (s[0] && s[1] == ':') snprintf(full, sizeof(full), "%s", s);
        else snprintf(full, sizeof(full), "%s\\%s", g_cur_dir, s);
        uint32_t len = (uint32_t)strlen(full);
        if (buf && sz > len) {
            memcpy(cpu->mem + buf, full, len + 1u);
            if (fpart) {
                const char *sl = strrchr(full, '\\');
                mem_w32(cpu, fpart, buf + (uint32_t)(sl ? (sl - full + 1) : 0));
            }
        }
        stdcall_ret(cpu, 4, len);
        return;
    }
    if (strcmp(name, "GetDriveTypeA") == 0) {
        uint32_t p = arg32(cpu, 0);
        uint32_t ret_va = mem_r32(cpu, cpu->esp);
        const char *drv = (p && p < cpu->mem_size) ? (const char *)(cpu->mem + p) : "";
        /* Report D: as DRIVE_CDROM (5) to StarCraft.exe, but DRIVE_FIXED (3) to storm.dll so MPQ reads are synchronous */
        uint32_t dt = ((drv[0] == 'D' || drv[0] == 'd') && ret_va < 0x01000000u) ? 5u : 3u;
        stdcall_ret(cpu, 1, dt);
        return;
    }
    if (strcmp(name, "GetComputerNameA") == 0) {
        uint32_t buf = arg32(cpu, 0), psz = arg32(cpu, 1);
        const char *nm = "PS4HOST";
        if (buf) memcpy(cpu->mem + buf, nm, strlen(nm) + 1);
        if (psz) mem_w32(cpu, psz, (uint32_t)strlen(nm));
        stdcall_ret(cpu, 2, 1);
        return;
    }

    /* ---- File I/O ---- */
    if (strcmp(name, "GetFileAttributesA") == 0 || strcmp(name, "GetFileAttributesW") == 0) {
        uint32_t fn = arg32(cpu, 0);
        char wname[512];
        wname[0] = '\0';
        if (strcmp(name, "GetFileAttributesW") == 0) {
            size_t i = 0;
            while (fn && i + 1 < sizeof(wname) && fn + (uint32_t)(i * 2u) + 2u <= cpu->mem_size) {
                uint16_t ch = mem_r16(cpu, fn + (uint32_t)(i * 2u));
                if (!ch) break;
                wname[i++] = (ch < 128u) ? (char)ch : '?';
            }
            wname[i] = '\0';
        } else if (fn && fn < cpu->mem_size) {
            snprintf(wname, sizeof(wname), "%s", (const char *)(cpu->mem + fn));
        }
        char path[1024];
        recomp_resolve_game_path(wname, path, sizeof(path), 0);
        struct stat st;
        if (stat(path, &st) == 0) {
            uint32_t attr = S_ISDIR(st.st_mode) ? 0x10u : 0x80u;
            static int s_fs_trace = -1;
            if (s_fs_trace < 0) s_fs_trace = (getenv("DK2_TRACE") != NULL);
            if (s_fs_trace) fprintf(stderr, "[fs] %s(\"%s\") -> 0x%x (%s)\n", name, wname, attr, path);
            stdcall_ret(cpu, 1, attr);
        } else {
            g_last_error = 2;
            stdcall_ret(cpu, 1, 0xFFFFFFFFu);
        }
        return;
    }
    if (strcmp(name, "GetFileAttributesExW") == 0) {
        uint32_t fn = arg32(cpu, 0), pinfo = arg32(cpu, 2);
        char wname[512];
        size_t i = 0;
        while (fn && i + 1 < sizeof(wname) && fn + (uint32_t)(i * 2u) + 2u <= cpu->mem_size) {
            uint16_t ch = mem_r16(cpu, fn + (uint32_t)(i * 2u));
            if (!ch) break;
            wname[i++] = (ch < 128u) ? (char)ch : '?';
        }
        wname[i] = '\0';
        char path[1024];
        recomp_resolve_game_path(wname, path, sizeof(path), 0);
        struct stat st;
        if (stat(path, &st) == 0) {
            if (pinfo && pinfo + 36u <= cpu->mem_size) {
                memset(cpu->mem + pinfo, 0, 36u);
                mem_w32(cpu, pinfo + 0u, S_ISDIR(st.st_mode) ? 0x10u : 0x80u);
                uint64_t sz = S_ISDIR(st.st_mode) ? 0ull : (uint64_t)st.st_size;
                mem_w32(cpu, pinfo + 28u, (uint32_t)(sz >> 32));
                mem_w32(cpu, pinfo + 32u, (uint32_t)(sz & 0xFFFFFFFFu));
            }
            fprintf(stderr, "[fs] GetFileAttributesExW(\"%s\") -> OK (%s)\n", wname, path);
            stdcall_ret(cpu, 3, 1u);
        } else {
            g_last_error = 2;
            stdcall_ret(cpu, 3, 0u);
        }
        return;
    }
    if (strcmp(name, "CreateFileA") == 0 || strcmp(name, "CreateFileW") == 0) {
        uint32_t fn = arg32(cpu, 0);
        uint32_t access = arg32(cpu, 1);
        uint32_t disp = arg32(cpu, 4);
        char wname_buf[512];
        wname_buf[0] = '\0';
        if (strcmp(name, "CreateFileW") == 0) {
            size_t i = 0;
            while (fn && i + 1 < sizeof(wname_buf) && fn + (uint32_t)(i * 2u) + 2u <= cpu->mem_size) {
                uint16_t ch = mem_r16(cpu, fn + (uint32_t)(i * 2u));
                if (!ch) break;
                wname_buf[i++] = (ch < 128u) ? (char)ch : '?';
            }
            wname_buf[i] = '\0';
        } else if (fn && fn < cpu->mem_size) {
            snprintf(wname_buf, sizeof(wname_buf), "%s", (const char *)(cpu->mem + fn));
        }
        const char *wname = wname_buf;
        if (!wname[0]) {
            g_last_error = 2;
            stdcall_ret(cpu, 7, 0xFFFFFFFFu);
            return;
        }
        /* Skip MVE intro movies by default (set RECOMP_PLAY_MOVIES=1 to attempt) */
        size_t wlen = strlen(wname);
        if (!getenv("RECOMP_PLAY_MOVIES") && wlen > 4 && strcasecmp(wname + wlen - 4, ".mve") == 0) {
            fprintf(stderr, "[fs] Skipping movie \"%s\"\n", wname);
            g_last_error = 2;
            stdcall_ret(cpu, 7, 0xFFFFFFFFu);
            return;
        }
        int want_write = (access & 0x40000000u) != 0;
        char path[1024];
        recomp_resolve_game_path(wname, path, sizeof(path), want_write);
        struct stat st;
        if (!want_write && stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
            g_last_error = 2;
            stdcall_ret(cpu, 7, 0xFFFFFFFFu);
            return;
        }
        const char *mode = "rb";
        if (want_write) {
            if (disp == 2 || disp == 1) mode = "w+b";
            else mode = "r+b";
        }
        FILE *fp = fopen(path, mode);
        if (!fp && want_write && disp == 4) fp = fopen(path, "w+b");
        if (!fp && want_write && disp == 3) {
            recomp_resolve_game_path(wname, path, sizeof(path), 0);
            fp = fopen(path, "rb");
        }
#ifdef __PS4__
        const char *ext = strrchr(wname, '.');
        if (ext && (!strcasecmp(ext, ".SC2Map") || !strcasecmp(ext, ".SC2Bank") ||
                    !strcasecmp(ext, ".SC2Maps") || !strcasecmp(ext, ".txt") ||
                    !strcasecmp(ext, ".bin"))) {
            char marker[620];
            snprintf(marker, sizeof(marker), "[load-file] %s %s %s",
                     want_write ? "write" : "read", fp ? "open" : "failed", wname);
            extern void ps4_trace(const char *);
            ps4_trace(marker);
        }
#endif
        if (!fp) {
            static int s_fs_trace2 = -1;
            if (s_fs_trace2 < 0) s_fs_trace2 = (getenv("DK2_TRACE") != NULL);
            if (s_fs_trace2) fprintf(stderr, "[fs] CreateFileA(\"%s\") -> NOT FOUND (%s)\n", wname, path);
            g_last_error = 2;
            stdcall_ret(cpu, 7, 0xFFFFFFFFu);
            return;
        }
        uint32_t h;
        if (!want_write && wlen >= 9 && strcasecmp(wname + wlen - 9, "box01.tga") == 0) {
            size_t padded_sz = 0;
            uint8_t *padded = try_pad_splash_tga_16_9(fp, &padded_sz);
            if (padded) {
                fclose(fp);
                h = alloc_mem_file_handle(padded, padded_sz);
                fprintf(stderr, "[fs] CreateFileA(\"%s\") -> 0x%08x (padded 854x480 16:9)\n", wname, h);
                g_last_error = 0;
                stdcall_ret(cpu, 7, h);
                return;
            }
        }
        h = alloc_file_handle(fp);
        {
            static int s_fs_trace3 = -1;
            if (s_fs_trace3 < 0) s_fs_trace3 = (getenv("DK2_TRACE") != NULL);
            if (s_fs_trace3) fprintf(stderr, "[fs] CreateFileA(\"%s\") -> 0x%08x (%s)\n", wname, h, path);
        }
        g_last_error = 0;
        stdcall_ret(cpu, 7, h);
        return;
    }
    if (strcmp(name, "ReadFile") == 0) {
        uint32_t h = arg32(cpu, 0), buf = arg32(cpu, 1), nbytes = arg32(cpu, 2), pout = arg32(cpu, 3), povl = arg32(cpu, 4);
        size_t got = 0;
        pthread_mutex_lock(&g_files_mtx);
        OpenFile *of = get_open_file(h);
        if (!of || (!of->mem && !of->fp)) { pthread_mutex_unlock(&g_files_mtx); stdcall_ret(cpu, 5, 0); return; }
        if (of->mem) {
            if (povl) {
                uint32_t off = mem_r32(cpu, povl + 8u);
                of->pos = (off < of->size) ? off : of->size;
            }
            size_t avail = (of->pos < of->size) ? (of->size - of->pos) : 0;
            got = (nbytes < avail) ? nbytes : avail;
            if (got > 0 && (uint64_t)buf + got <= cpu->mem_size) {
                memcpy(cpu->mem + buf, of->mem + of->pos, got);
                of->pos += got;
            }
        } else {
            if (povl) {
                uint64_t lo = (uint64_t)mem_r32(cpu, povl + 8u);
                uint64_t hi = (uint64_t)mem_r32(cpu, povl + 12u);
                fseeko(of->fp, (off_t)((hi << 32) | lo), SEEK_SET);
            }
            if ((uint64_t)buf + nbytes <= cpu->mem_size) {
                got = fread(cpu->mem + buf, 1, nbytes, of->fp);
            }
        }
        pthread_mutex_unlock(&g_files_mtx);
        if (pout) mem_w32(cpu, pout, (uint32_t)got);
        if (povl) {
            mem_w32(cpu, povl + 0u, 0u);          /* Internal = STATUS_SUCCESS */
            mem_w32(cpu, povl + 4u, (uint32_t)got); /* InternalHigh = bytes transferred */
            uint32_t hev = mem_r32(cpu, povl + 16u);
            if (hev) {
                extern void recomp_signal_event(uint32_t h);
                recomp_signal_event(hev);
            }
        }
        stdcall_ret(cpu, 5, 1);
        return;
    }
    if (strcmp(name, "WriteFile") == 0) {
        uint32_t h = arg32(cpu, 0), buf = arg32(cpu, 1), nbytes = arg32(cpu, 2), pout = arg32(cpu, 3);
        OpenFile *of = get_open_file(h);
        if (!of || !of->fp) {
            /* Stdout/stderr handle */
            if (pout) mem_w32(cpu, pout, nbytes);
            stdcall_ret(cpu, 5, 1);
            return;
        }
        size_t put = fwrite(cpu->mem + buf, 1, nbytes, of->fp);
        if (nbytes > 4 && nbytes < 256 && (uint64_t)buf + nbytes <= cpu->mem_size) {
            const char *s = (const char *)(cpu->mem + buf);
            if (strncmp(s, "Unable", 6) == 0 || strncmp(s, "Error", 5) == 0 || strncmp(s, "Failed", 6) == 0 || strstr(s, "Path:")) {
                fprintf(stderr, "[dk2-log] %.*s\n", (int)nbytes, s);
            }
        }
        if (pout) mem_w32(cpu, pout, (uint32_t)put);
        stdcall_ret(cpu, 5, 1);
        return;
    }
    if (strcmp(name, "SetFilePointer") == 0) {
        uint32_t h = arg32(cpu, 0);
        uint32_t lo = arg32(cpu, 1);
        uint32_t p_hi = arg32(cpu, 2);
        uint32_t method = arg32(cpu, 3);
        int64_t dist;
        if (p_hi && p_hi + 4u <= cpu->mem_size) {
            int32_t hi = (int32_t)mem_r32(cpu, p_hi);
            dist = ((int64_t)hi << 32) | (uint64_t)lo;
        } else {
            dist = (int64_t)(int32_t)lo;
        }
        OpenFile *of = get_open_file(h);
        if (!of) { stdcall_ret(cpu, 4, 0xFFFFFFFFu); return; }
        if (of->mem) {
            int64_t base = (method == 1) ? (int64_t)of->pos : (method == 2 ? (int64_t)of->size : 0);
            int64_t np = base + dist;
            if (np < 0) np = 0;
            if ((size_t)np > of->size) np = (int64_t)of->size;
            of->pos = (size_t)np;
            if (p_hi && p_hi + 4u <= cpu->mem_size) mem_w32(cpu, p_hi, (uint32_t)((uint64_t)of->pos >> 32));
            stdcall_ret(cpu, 4, (uint32_t)of->pos);
            return;
        }
        int whence = (method == 1) ? SEEK_CUR : (method == 2 ? SEEK_END : SEEK_SET);
        pthread_mutex_lock(&g_files_mtx);
        fseeko(of->fp, (off_t)dist, whence);
        off_t pos = ftello(of->fp);
        pthread_mutex_unlock(&g_files_mtx);
        if (p_hi && p_hi + 4u <= cpu->mem_size) mem_w32(cpu, p_hi, (uint32_t)((uint64_t)pos >> 32));
        stdcall_ret(cpu, 4, (uint32_t)pos);
        return;
    }
    if (strcmp(name, "SetFilePointerEx") == 0) {
        uint32_t h = arg32(cpu, 0);
        uint64_t dist_u = (uint64_t)arg32(cpu, 1) | ((uint64_t)arg32(cpu, 2) << 32);
        int64_t dist = (int64_t)dist_u;
        uint32_t p_new = arg32(cpu, 3);
        uint32_t method = arg32(cpu, 4);
        OpenFile *of = get_open_file(h);
        if (!of) { stdcall_ret(cpu, 5, 0u); return; }
        int64_t pos = 0;
        if (of->mem) {
            int64_t base = (method == 1) ? (int64_t)of->pos : (method == 2 ? (int64_t)of->size : 0);
            int64_t np = base + dist;
            if (np < 0) np = 0;
            if ((size_t)np > of->size) np = (int64_t)of->size;
            of->pos = (size_t)np;
            pos = (int64_t)of->pos;
        } else {
            int whence = (method == 1) ? SEEK_CUR : (method == 2 ? SEEK_END : SEEK_SET);
            pthread_mutex_lock(&g_files_mtx);
            fseeko(of->fp, (off_t)dist, whence);
            pos = (int64_t)ftello(of->fp);
            pthread_mutex_unlock(&g_files_mtx);
        }
        if (p_new && p_new + 8u <= cpu->mem_size) mem_w64(cpu, p_new, (uint64_t)pos);
        stdcall_ret(cpu, 5, 1u);
        return;
    }
    if (strcmp(name, "GetFileSizeEx") == 0) {
        uint32_t h = arg32(cpu, 0), p_sz = arg32(cpu, 1);
        OpenFile *of = get_open_file(h);
        if (!of) { stdcall_ret(cpu, 2, 0u); return; }
        uint64_t sz = 0;
        if (of->mem) {
            sz = (uint64_t)of->size;
        } else {
            pthread_mutex_lock(&g_files_mtx);
            off_t cur = ftello(of->fp);
            fseeko(of->fp, 0, SEEK_END);
            sz = (uint64_t)ftello(of->fp);
            fseeko(of->fp, cur, SEEK_SET);
            pthread_mutex_unlock(&g_files_mtx);
        }
        if (p_sz && p_sz + 8u <= cpu->mem_size) mem_w64(cpu, p_sz, sz);
        stdcall_ret(cpu, 2, 1u);
        return;
    }
    if (strcmp(name, "FlushFileBuffers") == 0) {
        OpenFile *of = get_open_file(arg32(cpu, 0));
        if (of && of->fp) fflush(of->fp);
        stdcall_ret(cpu, 1, 1);
        return;
    }
    if (strcmp(name, "SetEndOfFile") == 0) { stdcall_ret(cpu, 1, 1); return; }
    if (strcmp(name, "DeleteFileA") == 0) { stdcall_ret(cpu, 1, 1); return; }
    if (strcmp(name, "CloseHandle") == 0) {
        uint32_t h = arg32(cpu, 0);
        if (h >= FILE_HANDLE_BASE && h < FILE_HANDLE_BASE + MAX_OPEN_FILES) {
            pthread_mutex_lock(&g_files_mtx);
            uint32_t i = h - FILE_HANDLE_BASE;
            if (g_files[i].fp) { fclose(g_files[i].fp); g_files[i].fp = NULL; }
            if (g_files[i].mem) { free(g_files[i].mem); g_files[i].mem = NULL; g_files[i].size = 0; g_files[i].pos = 0; }
            pthread_mutex_unlock(&g_files_mtx);
        } else if (h >= 0x41000001u && h < 0x41000801u) {
            extern void recomp_close_event(uint32_t h);
            recomp_close_event(h);
        }
        stdcall_ret(cpu, 1, 1);
        return;
    }
    if (strcmp(name, "FindFirstFileA") == 0) {
        uint32_t p = arg32(cpu, 0), data_va = arg32(cpu, 1);
        const char *pat = p ? (const char *)(cpu->mem + p) : "*";
        char dir_part[512] = "";
        const char *file_pat = pat;
        const char *sl = strrchr(pat, '\\');
        if (!sl) sl = strrchr(pat, '/');
        if (sl) {
            size_t dl = (size_t)(sl - pat);
            if (dl >= sizeof(dir_part)) dl = sizeof(dir_part) - 1;
            memcpy(dir_part, pat, dl); dir_part[dl] = 0;
            file_pat = sl + 1;
        }
        char resolved_dir[1024];
        int rw_dir = 0;
#ifdef __PS4__
        if (strstr(dir_part, "characters") || strstr(dir_part, "CHARACTERS") ||
            strstr(dir_part, "Characters") || strstr(dir_part, "save") ||
            strstr(dir_part, "SAVE") || strstr(dir_part, "Save")) {
            rw_dir = 1;
        }
#endif
        recomp_resolve_game_path(dir_part, resolved_dir, sizeof(resolved_dir), rw_dir);
        DIR *d = opendir(resolved_dir);
        if (!d) { g_last_error = 2; stdcall_ret(cpu, 2, 0xFFFFFFFFu); return; }
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
            if (wildcard_match(file_pat, ent->d_name)) {
                uint32_t slot = 0;
                while (slot < MAX_FIND_HANDLES && g_finds[slot].dir != NULL) slot++;
                if (slot == MAX_FIND_HANDLES) { closedir(d); stdcall_ret(cpu, 2, 0xFFFFFFFFu); return; }
                g_finds[slot].dir = d;
                snprintf(g_finds[slot].pattern, sizeof(g_finds[slot].pattern), "%s", file_pat);
                if (data_va) {
                    memset(cpu->mem + data_va, 0, 320);
                    mem_w32(cpu, data_va, 0x80u);
                    snprintf((char *)(cpu->mem + data_va + 44), 260, "%s", ent->d_name);
                }
                stdcall_ret(cpu, 2, FIND_HANDLE_BASE + slot);
                return;
            }
        }
        closedir(d);
        g_last_error = 18;
        stdcall_ret(cpu, 2, 0xFFFFFFFFu);
        return;
    }
    if (strcmp(name, "FindNextFileA") == 0) {
        uint32_t h = arg32(cpu, 0), data_va = arg32(cpu, 1);
        if (h < FIND_HANDLE_BASE || h >= FIND_HANDLE_BASE + MAX_FIND_HANDLES) { stdcall_ret(cpu, 2, 0); return; }
        FindState *fs = &g_finds[h - FIND_HANDLE_BASE];
        if (!fs->dir) { stdcall_ret(cpu, 2, 0); return; }
        struct dirent *ent;
        while ((ent = readdir(fs->dir)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
            if (wildcard_match(fs->pattern, ent->d_name)) {
                if (data_va) {
                    memset(cpu->mem + data_va, 0, 320);
                    mem_w32(cpu, data_va, 0x80u);
                    snprintf((char *)(cpu->mem + data_va + 44), 260, "%s", ent->d_name);
                }
                stdcall_ret(cpu, 2, 1);
                return;
            }
        }
        stdcall_ret(cpu, 2, 0);
        return;
    }
    if (strcmp(name, "FindClose") == 0) {
        uint32_t h = arg32(cpu, 0);
        if (h >= FIND_HANDLE_BASE && h < FIND_HANDLE_BASE + MAX_FIND_HANDLES) {
            FindState *fs = &g_finds[h - FIND_HANDLE_BASE];
            if (fs->dir) { closedir(fs->dir); fs->dir = NULL; }
        }
        stdcall_ret(cpu, 1, 1);
        return;
    }

    /* ---- Dynamic DLL loading (a3dapi.dll / audiere.dll) ---- */
    if (strcmp(name, "LoadLibraryA") == 0) {
        uint32_t p = arg32(cpu, 0);
        const char *dname = p ? (const char *)(cpu->mem + p) : "";
        if (strstr(dname, "battle.snp") || strstr(dname, "BATTLE.SNP") ||
            strcasecmp(dname, "SFMAN32.DLL") == 0 || strcasecmp(dname, "Aweman32.dll") == 0 ||
            strcasecmp(dname, "a3dapi.dll") == 0 || strcasecmp(dname, "eax.dll") == 0) {
            fprintf(stderr, "[win32] LoadLibraryA(\"%s\") -> skipped\n", dname);
            stdcall_ret(cpu, 1, 0);
            return;
        }
        uint32_t loaded_base = recomp_find_module_base(dname);
        if (loaded_base != 0) {
            fprintf(stderr, "[win32] LoadLibraryA(\"%s\") -> loaded PE 0x%08x\n", dname, loaded_base);
#ifdef __PS4__
            { extern void ps4_trace(const char *msg); char m[160]; snprintf(m, sizeof(m), "[LoadLib] %s -> 0x%08x", dname, loaded_base); ps4_trace(m); }
#endif
            stdcall_ret(cpu, 1, loaded_base);
            return;
        }
        fprintf(stderr, "[win32] LoadLibraryA(\"%s\")\n", dname);
#ifdef __PS4__
        { extern void ps4_trace(const char *msg); char m[160]; snprintf(m, sizeof(m), "[LoadLib] %s (stub)", dname); ps4_trace(m); }
#endif
        if (g_dll_count < MAX_DLL_HANDLES) {
            uint32_t id = g_dll_count++;
            snprintf(g_dll_names[id], sizeof(g_dll_names[id]), "%s", dname);
            stdcall_ret(cpu, 1, DLL_HANDLE_BASE + id);
        } else {
            stdcall_ret(cpu, 1, 0);
        }
        return;
    }
    if (strcmp(name, "FreeLibrary") == 0) { stdcall_ret(cpu, 1, 1); return; }
    if (strcmp(name, "GetProcAddress") == 0) {
        uint32_t hmod = arg32(cpu, 0), pname = arg32(cpu, 1);
        char ord_buf[32];
        const char *fn = NULL;
        if (pname > 0xFFFFu) {
            fn = (const char *)(cpu->mem + pname);
        } else {
            snprintf(ord_buf, sizeof(ord_buf), "ord#%u", pname & 0xFFFFu);
            fn = ord_buf;
        }
        /* First check if hmod is a loaded lifted PE module (e.g. storm.dll, smackw32.dll) */
        uint32_t lifted = recomp_find_export_by_base(hmod, fn);
        if (lifted != 0) {
            fprintf(stderr, "[win32] GetProcAddress(0x%08x, \"%s\") -> lifted 0x%08x\n", hmod, fn, lifted);
            stdcall_ret(cpu, 2, lifted);
            return;
        }
        if (hmod == 0x7D00B7E7u) {
            fprintf(stderr, "[win32] GetProcAddress(Battle.net.dll, \"%s\") -> NULL\n", fn);
            stdcall_ret(cpu, 2, 0u);
            return;
        }
        const char *dname = "DYNAMIC";
        if (hmod >= DLL_HANDLE_BASE && hmod < DLL_HANDLE_BASE + g_dll_count) {
            dname = g_dll_names[hmod - DLL_HANDLE_BASE];
        }
        fprintf(stderr, "[win32] GetProcAddress(%s, \"%s\")\n", dname, fn);
        int didx = recomp_register_dynamic_import(dname, fn);
        stdcall_ret(cpu, 2, (didx >= 0) ? (RECOMP_IAT_TRAMPOLINE_BASE + (uint32_t)didx * 4u) : 0u);
        return;
    }

    /* ---- Time & Locale ---- */
    if (strcmp(name, "timeGetTime") == 0) {
        stdcall_ret(cpu, 0, hal_get_time_ms());
        return;
    }
    if (strcmp(name, "QueryPerformanceFrequency") == 0) {
        uint32_t ptr = arg32(cpu, 0);
        if (ptr) mem_w64(cpu, ptr, 1000000ull);
        stdcall_ret(cpu, 1, 1);
        return;
    }
    if (strcmp(name, "QueryPerformanceCounter") == 0) {
        uint32_t ptr = arg32(cpu, 0);
        if (ptr) mem_w64(cpu, ptr, (uint64_t)hal_get_time_ms() * 1000ull);
        stdcall_ret(cpu, 1, 1);
        return;
    }
    if (strcmp(name, "GetLocalTime") == 0 || strcmp(name, "GetSystemTime") == 0) {
        uint32_t ptr = arg32(cpu, 0);
        if (ptr) {
            memset(cpu->mem + ptr, 0, 16);
            mem_w16(cpu, ptr + 0, 2000); mem_w16(cpu, ptr + 2, 3); mem_w16(cpu, ptr + 6, 31);
        }
        stdcall_ret(cpu, 1, 0);
        return;
    }
    if (strcmp(name, "GetTimeZoneInformation") == 0) {
        uint32_t ptr = arg32(cpu, 0);
        if (ptr) memset(cpu->mem + ptr, 0, 172);
        stdcall_ret(cpu, 1, 0);
        return;
    }
    if (strcmp(name, "GetStdHandle") == 0) { stdcall_ret(cpu, 1, 0x100u + (arg32(cpu, 0) & 0xFFu)); return; }
    if (strcmp(name, "GetFileType") == 0) { stdcall_ret(cpu, 1, 2); return; }
    if (strcmp(name, "SetHandleCount") == 0) { stdcall_ret(cpu, 1, arg32(cpu, 0)); return; }
    if (strcmp(name, "GetACP") == 0 || strcmp(name, "GetOEMCP") == 0) { stdcall_ret(cpu, 0, 1252); return; }
    if (strcmp(name, "GetCPInfo") == 0) {
        uint32_t ptr = arg32(cpu, 1);
        if (ptr) { memset(cpu->mem + ptr, 0, 20); mem_w32(cpu, ptr, 1); mem_w8(cpu, ptr + 4, '?'); }
        stdcall_ret(cpu, 2, 1);
        return;
    }
    if (strcmp(name, "WideCharToMultiByte") == 0) {
        uint32_t src = arg32(cpu, 2), dst = arg32(cpu, 4);
        int32_t srclen = (int32_t)arg32(cpu, 3), dstlen = (int32_t)arg32(cpu, 5);
        int32_t count = 0;
        if (srclen < 0) { while (mem_r16(cpu, src + (uint32_t)count * 2u) != 0) count++; count++; }
        else count = srclen;
        if (dst == 0 || dstlen == 0) { stdcall_ret(cpu, 8, (uint32_t)count); return; }
        int32_t n = (count < dstlen) ? count : dstlen;
        for (int32_t i = 0; i < n; ++i) {
            uint16_t ch = mem_r16(cpu, src + (uint32_t)i * 2u);
            mem_w8(cpu, dst + (uint32_t)i, (uint8_t)(ch < 256 ? ch : '?'));
        }
        stdcall_ret(cpu, 8, (uint32_t)n);
        return;
    }
    if (strcmp(name, "MultiByteToWideChar") == 0) {
        uint32_t src = arg32(cpu, 2), dst = arg32(cpu, 4);
        int32_t srclen = (int32_t)arg32(cpu, 3), dstlen = (int32_t)arg32(cpu, 5);
        int32_t count = (srclen < 0) ? (int32_t)strlen((const char *)(cpu->mem + src)) + 1 : srclen;
        if (dst == 0 || dstlen == 0) { stdcall_ret(cpu, 6, (uint32_t)count); return; }
        int32_t n = (count < dstlen) ? count : dstlen;
        for (int32_t i = 0; i < n; ++i) mem_w16(cpu, dst + (uint32_t)i * 2u, (uint16_t)mem_r8(cpu, src + (uint32_t)i));
        stdcall_ret(cpu, 6, (uint32_t)n);
        return;
    }
    if (strcmp(name, "GetStringTypeA") == 0) { stdcall_ret(cpu, 5, 1); return; }
    if (strcmp(name, "GetStringTypeW") == 0) { stdcall_ret(cpu, 4, 1); return; }
    if (strcmp(name, "LCMapStringA") == 0) {
        uint32_t flags = arg32(cpu, 1), src = arg32(cpu, 2), dst = arg32(cpu, 4);
        int32_t srclen = (int32_t)arg32(cpu, 3), dstlen = (int32_t)arg32(cpu, 5);
        if (!src) { stdcall_ret(cpu, 6, 0); return; }
        const unsigned char *sp = cpu->mem + src;
        if (srclen < 0) srclen = (int32_t)strlen((const char *)sp) + 1;
        if (!dst || dstlen == 0) { stdcall_ret(cpu, 6, (uint32_t)srclen); return; }
        int32_t n = (srclen < dstlen) ? srclen : dstlen;
        for (int32_t i = 0; i < n; i++) {
            unsigned char ch = sp[i];
            if (flags & 0x00000100u) ch = (unsigned char)tolower(ch);
            else if (flags & 0x00000200u) ch = (unsigned char)toupper(ch);
            mem_w8(cpu, dst + (uint32_t)i, ch);
        }
        stdcall_ret(cpu, 6, (uint32_t)n);
        return;
    }
    if (strcmp(name, "LCMapStringW") == 0) { stdcall_ret(cpu, 6, 0); return; }
    if (strcmp(name, "GetLastError") == 0) { stdcall_ret(cpu, 0, g_last_error); return; }
    if (strcmp(name, "SetLastError") == 0) { g_last_error = arg32(cpu, 0); stdcall_ret(cpu, 1, 0); return; }
    if (strcmp(name, "SetUnhandledExceptionFilter") == 0) { stdcall_ret(cpu, 1, 0); return; }
    if (strcmp(name, "OutputDebugStringA") == 0) {
        uint32_t s = arg32(cpu, 0);
        if (s) fprintf(stderr, "[OutputDebugStringA] %s", (const char *)(cpu->mem + s));
        stdcall_ret(cpu, 1, 0);
        return;
    }
    if (strcmp(name, "ExitProcess") == 0) {
        fprintf(stderr, "[win32] ExitProcess(%u)\n", arg32(cpu, 0));
#ifdef __PS4__
        {
            extern void ps4_trace(const char *msg);
            char m[96];
            snprintf(m, sizeof(m), "[win32] ExitProcess(%u)", arg32(cpu, 0));
            ps4_trace(m);
        }
#endif
        cpu->halted = 1; cpu->exit_code = arg32(cpu, 0);
        stdcall_ret(cpu, 1, 0);
        return;
    }
    if (strcmp(name, "GetCurrentProcess") == 0) { stdcall_ret(cpu, 0, 0xFFFFFFFFu); return; }
    if (strcmp(name, "SetPriorityClass") == 0) { stdcall_ret(cpu, 2, 1); return; }
    if (strcmp(name, "CreateMutexA") == 0) { g_last_error = 0; stdcall_ret(cpu, 3, 0x20000001u); return; }
    if (strcmp(name, "ReleaseMutex") == 0) { stdcall_ret(cpu, 1, 1); return; }
    if (strcmp(name, "GlobalMemoryStatus") == 0) {
        uint32_t ptr = arg32(cpu, 0);
        if (ptr) {
            memset(cpu->mem + ptr, 0, 32);
            mem_w32(cpu, ptr + 0, 32); mem_w32(cpu, ptr + 4, 25);
            mem_w32(cpu, ptr + 8, 512u << 20); mem_w32(cpu, ptr + 12, 384u << 20);
            mem_w32(cpu, ptr + 16, 512u << 20); mem_w32(cpu, ptr + 20, 384u << 20);
            mem_w32(cpu, ptr + 24, 512u << 20); mem_w32(cpu, ptr + 28, 384u << 20);
        }
        stdcall_ret(cpu, 1, 0);
        return;
    }
    if (strcmp(name, "CoInitialize") == 0) { stdcall_ret(cpu, 1, 0); return; }
    if (strcmp(name, "CoUninitialize") == 0) { stdcall_ret(cpu, 0, 0); return; }
    static struct { char name[96]; uint32_t type; uint8_t data[256]; uint32_t size; } s_reg[128];
    static int s_reg_cnt = 0;
    if (strcmp(name, "RegOpenKeyExA") == 0) {
        uint32_t psub = arg32(cpu, 1), pout = arg32(cpu, 4);
        const char *sub = (psub && psub < cpu->mem_size) ? (const char *)(cpu->mem + psub) : "";
        uint32_t hkey = 0x50000001u;
        if (strcasecmp(sub, "Configuration") == 0) hkey = 0x50000010u;
        else if (strcasecmp(sub, "Paths") == 0) hkey = 0x50000011u;
        else if (strcasecmp(sub, "Video") == 0) hkey = 0x50000012u;
        if (pout) mem_w32(cpu, pout, hkey);
        stdcall_ret(cpu, 5, 0);
        return;
    }
    if (strcmp(name, "RegSetValueExA") == 0) {
        /* (hKey, lpValueName, Reserved, dwType, lpData, cbData) -> 6 args */
        uint32_t pname = arg32(cpu, 1), type = arg32(cpu, 3), pdata = arg32(cpu, 4), sz = arg32(cpu, 5);
        const char *vname = (pname && pname < cpu->mem_size) ? (const char *)(cpu->mem + pname) : "";
        if (vname[0] && pdata && pdata + sz <= cpu->mem_size) {
            uint32_t csz = sz > 256u ? 256u : sz;
            int idx = -1;
            for (int i = 0; i < s_reg_cnt; ++i) {
                if (strcasecmp(s_reg[i].name, vname) == 0) { idx = i; break; }
            }
            if (idx < 0 && s_reg_cnt < 128) idx = s_reg_cnt++;
            if (idx >= 0) {
                snprintf(s_reg[idx].name, sizeof(s_reg[idx].name), "%s", vname);
                s_reg[idx].type = type;
                s_reg[idx].size = csz;
                memcpy(s_reg[idx].data, cpu->mem + pdata, csz);
                /* Keep high-res modes unlocked and prevent Jaguar CPU benchmark from forcing 400x300 */
                if (csz == 4u) {
                    uint32_t dv = 0;
                    memcpy(&dv, s_reg[idx].data, 4);
                    if (strcasecmp(vname, "Res 1024*768 Enabled") == 0 ||
                        strcasecmp(vname, "Res 1280*1024 Enable") == 0 ||
                        strcasecmp(vname, "Res 1600*1200 Enable") == 0) {
                        dv = 1u;
                    } else if (strcasecmp(vname, "Screen Width") == 0 && dv < 640u) {
                        dv = 1024u;
                    } else if (strcasecmp(vname, "Screen Height") == 0 && dv < 480u) {
                        dv = 768u;
                    } else if (strcasecmp(vname, "Machine Spec Level") == 0 && dv < 2u) {
                        dv = 2u;
                    }
                    memcpy(s_reg[idx].data, &dv, 4);
                }
                if (s_trace) {
                    uint32_t dv = (csz >= 4u) ? mem_r32(cpu, pdata) : 0u;
                    fprintf(stderr, "[reg] Set(\"%s\", type=%u, sz=%u, dw=0x%x)\n", vname, type, csz, dv);
                }
            }
        }
        stdcall_ret(cpu, 6, 0);
        return;
    }
    if (strcmp(name, "RegQueryValueExA") == 0) {
        uint32_t hkey = arg32(cpu, 0), pname = arg32(cpu, 1), ptype = arg32(cpu, 3), pdata = arg32(cpu, 4), psize = arg32(cpu, 5);
        const char *vname = (pname && pname < cpu->mem_size) ? (const char *)(cpu->mem + pname) : "";
        if (strcasecmp(vname, "Version Number") == 0 && (hkey == 0x50000010u || hkey == 0x50000011u || hkey == 0x50000012u)) {
            uint32_t ver = (hkey == 0x50000010u) ? 0xbu : (hkey == 0x50000012u ? 0x3u : 0x0u);
            if (ptype) mem_w32(cpu, ptype, 4u);
            if (pdata && psize && mem_r32(cpu, psize) >= 4u) mem_w32(cpu, pdata, ver);
            if (psize) mem_w32(cpu, psize, 4u);
            stdcall_ret(cpu, 6, 0);
            return;
        }
        for (int i = 0; i < s_reg_cnt; ++i) {
            if (strcasecmp(s_reg[i].name, vname) == 0) {
                if (ptype) mem_w32(cpu, ptype, s_reg[i].type);
                if (pdata && psize && mem_r32(cpu, psize) >= s_reg[i].size) {
                    memcpy(cpu->mem + pdata, s_reg[i].data, s_reg[i].size);
                }
                if (psize) mem_w32(cpu, psize, s_reg[i].size);
                stdcall_ret(cpu, 6, 0);
                return;
            }
        }
        const char *sval = NULL;
        uint32_t dval = 0;
        int has_dword = 0;
        if (strcasecmp(vname, "Executable File") == 0) sval = "C:\\SubTitans\\ST.exe";
        else if (strcasecmp(vname, "MainPath") == 0 || strcasecmp(vname, "InstPath") == 0 || strcasecmp(vname, "InstallPath") == 0 || strcasecmp(vname, "Program") == 0 || strcasecmp(vname, "Path") == 0) sval = "C:\\SubTitans\\";
        else if (strcasecmp(vname, "DataPath") == 0 || strcasecmp(vname, "Data Path") == 0) sval = "C:\\SubTitans\\DATA\\";
        else if (strcasecmp(vname, "SoundPath") == 0) sval = "C:\\SubTitans\\SOUND\\";
        else if (strcasecmp(vname, "MusicPath") == 0) sval = "C:\\SubTitans\\MUSIC\\";
        else if (strcasecmp(vname, "VideoPath") == 0) sval = "C:\\SubTitans\\VIDEO\\";
        else if (strcasecmp(vname, "SavePath") == 0) sval = "C:\\SubTitans\\Save\\";
        else if (strcasecmp(vname, "HD Path") == 0 || strcasecmp(vname, "CD Path") == 0 || strcasecmp(vname, "CDPath") == 0) sval = "C:\\SubTitans\\";
        else if (strcasecmp(vname, "CD Drive") == 0) sval = "D:\\";
        else if (strcasecmp(vname, "Version") == 0) { has_dword = 1; dval = 100; }
        else if (strcasecmp(vname, "Type") == 0) { has_dword = 1; dval = 8; }
        else if (strcasecmp(vname, "Folder") == 0 || strcasecmp(vname, "Item") == 0) sval = "Submarine Titans";
        else if (strcasecmp(vname, "LastPlayer") == 0 || strcasecmp(vname, "PlayerName") == 0 || strcasecmp(vname, "RegisteredOwner") == 0) sval = "Player";
        else if (strcasecmp(vname, "CharSet") == 0) { has_dword = 1; dval = 0; }
        else if (strcasecmp(vname, "CDAudioDrive") == 0) sval = "D:\\";
        else if (strcasecmp(vname, "Editor") == 0) sval = "C:\\SubTitans\\STEditor.exe";
        else if (strcasecmp(vname, "Server") == 0) sval = "";
        else if (strcasecmp(vname, "NOCDKEY") == 0) { has_dword = 1; dval = 1; }
        else if (strcasecmp(vname, "Screen Hardware3D") == 0) { has_dword = 1; dval = 0; }
        else if (strcasecmp(vname, "Screen Mode Type") == 0) { has_dword = 1; dval = 5; }
        else if (strcasecmp(vname, "Screen Width") == 0) { has_dword = 1; dval = 1024; }
        else if (strcasecmp(vname, "Screen Height") == 0) { has_dword = 1; dval = 768; }
        else if (strcasecmp(vname, "Screen Depth") == 0) { has_dword = 1; dval = 16; }
        else if (strcasecmp(vname, "Screen Windowed") == 0) { has_dword = 1; dval = 0; }
        else if (strcasecmp(vname, "Screen Swap") == 0) { has_dword = 1; dval = 0; }
        else if (strcasecmp(vname, "Machine Spec Level") == 0) { has_dword = 1; dval = 2; }
        else if (strcasecmp(vname, "Engine Id") == 0) { has_dword = 1; dval = 4; }
        else if (strcasecmp(vname, "Gamma Level") == 0) { has_dword = 1; dval = 0x1000; }
        else if (strcasecmp(vname, "Ambient Light") == 0) { has_dword = 1; dval = 0x200; }
        else if (strcasecmp(vname, "View Distance") == 0) { has_dword = 1; dval = 12; }
        else if (strcasecmp(vname, "HighWalls") == 0) { has_dword = 1; dval = 1; }
        else if (strcasecmp(vname, "High Res Textures") == 0) { has_dword = 1; dval = 1; }
        else if (strcasecmp(vname, "Texture Reduction Level") == 0) { has_dword = 1; dval = 0; }
        else if (strcasecmp(vname, "PMesh Reduction Level") == 0) { has_dword = 1; dval = 0; }
        else if (strcasecmp(vname, "Shadow Level") == 0) { has_dword = 1; dval = 2; }
        else if (strcasecmp(vname, "Translucent Water") == 0) { has_dword = 1; dval = 1; }
        else if (strcasecmp(vname, "Sine Wave Water") == 0) { has_dword = 1; dval = 1; }
        else if (strcasecmp(vname, "EnvironmentMapping") == 0) { has_dword = 1; dval = 1; }
        else if (strcasecmp(vname, "Cheap Lighting") == 0) { has_dword = 1; dval = 0; }
        else if (strcasecmp(vname, "Torture Details") == 0) { has_dword = 1; dval = 1; }
        else if (strcasecmp(vname, "Should Draw Opt Background Alpha") == 0) { has_dword = 1; dval = 0; }
        else if (strcasecmp(vname, "Solid Blueprints") == 0) { has_dword = 1; dval = 0; }
        else if (strcasecmp(vname, "Res 1024*768 Enabled") == 0) { has_dword = 1; dval = 1; }
        else if (strcasecmp(vname, "Res 1280*1024 Enable") == 0) { has_dword = 1; dval = 1; }
        else if (strcasecmp(vname, "Res 1600*1200 Enable") == 0) { has_dword = 1; dval = 1; }
        else if (strcasecmp(vname, "ShowIntro") == 0) { has_dword = 1; dval = 1; }
        if (sval) {
            uint32_t need = (uint32_t)strlen(sval) + 1u;
            if (ptype) mem_w32(cpu, ptype, 1u); /* REG_SZ */
            if (pdata && psize && mem_r32(cpu, psize) >= need) {
                memcpy(cpu->mem + pdata, sval, need);
            }
            if (psize) mem_w32(cpu, psize, need);
            stdcall_ret(cpu, 6, 0);
            return;
        }
        if (has_dword) {
            if (ptype) mem_w32(cpu, ptype, 4u); /* REG_DWORD */
            if (pdata && psize && mem_r32(cpu, psize) >= 4u) {
                mem_w32(cpu, pdata, dval);
            }
            if (psize) mem_w32(cpu, psize, 4u);
            stdcall_ret(cpu, 6, 0);
            return;
        }
        stdcall_ret(cpu, 6, 2);
        return;
    }
    if (strcmp(name, "RegCloseKey") == 0) { stdcall_ret(cpu, 1, 0); return; }
    if (strcmp(name, "lstrcpyA") == 0) {
        uint32_t d = arg32(cpu, 0), s = arg32(cpu, 1);
        if (d && s) strcpy((char *)(cpu->mem + d), (const char *)(cpu->mem + s));
        stdcall_ret(cpu, 2, d); return;
    }
    if (strcmp(name, "lstrcatA") == 0) {
        uint32_t d = arg32(cpu, 0), s = arg32(cpu, 1);
        if (d && s) strcat((char *)(cpu->mem + d), (const char *)(cpu->mem + s));
        stdcall_ret(cpu, 2, d); return;
    }
    if (strcmp(name, "lstrlenA") == 0) {
        uint32_t s = arg32(cpu, 0);
        stdcall_ret(cpu, 1, s ? (uint32_t)strlen((const char *)(cpu->mem + s)) : 0u); return;
    }

    /* ---- USER32 / GDI32 / WINMM ---- */
    if (strcmp(name, "DialogBoxParamA") == 0) {
        /* GOG launcher dialog writes chosen resolution to 0x00819014 / 0x00819018 */
        mem_w32(cpu, 0x00819014u, 854u);
        mem_w32(cpu, 0x00819018u, 480u);
        stdcall_ret(cpu, 5, 1);
        return;
    }
    if (strcmp(name, "LoadIconA") == 0) { stdcall_ret(cpu, 2, 0x60000001u); return; }
    if (strcmp(name, "LoadImageA") == 0) { stdcall_ret(cpu, 6, 0x60000002u); return; }
    if (strcmp(name, "LoadAcceleratorsA") == 0) { stdcall_ret(cpu, 2, 0x60000003u); return; }
    if (strcmp(name, "GetStockObject") == 0) { stdcall_ret(cpu, 1, 0x60000004u); return; }
    if (strcmp(name, "DeleteObject") == 0) { stdcall_ret(cpu, 1, 1); return; }
    if (strcmp(name, "GetSystemMetrics") == 0) {
        uint32_t m = arg32(cpu, 0);
        uint32_t v = (m == 0) ? 1024u : (m == 1 ? 768u : 0u);
        stdcall_ret(cpu, 1, v);
        return;
    }
    if (strcmp(name, "RegisterClassA") == 0) {
        uint32_t wc = arg32(cpu, 0);
        if (wc) g_wndproc_va = mem_r32(cpu, wc + 4);
        fprintf(stderr, "[win32] RegisterClassA(wndproc=0x%08x)\n", g_wndproc_va);
        stdcall_ret(cpu, 1, 1);
        return;
    }
    if (strcmp(name, "CreateWindowExA") == 0) {
        uint32_t title = arg32(cpu, 2);
        fprintf(stderr, "[win32] CreateWindowExA(\"%s\") -> 0x%08x\n",
                title ? (const char *)(cpu->mem + title) : "", g_hwnd);
        /* Enqueue initial focus/activation messages so StarCraft knows window is active */
        recomp_post_win32_msg(g_hwnd, 0x001Cu, 1u, 0u); /* WM_ACTIVATEAPP (TRUE) */
        recomp_post_win32_msg(g_hwnd, 0x0006u, 1u, 0u); /* WM_ACTIVATE (WA_ACTIVE) */
        recomp_post_win32_msg(g_hwnd, 0x0007u, 0u, 0u); /* WM_SETFOCUS */
        recomp_post_win32_msg(g_hwnd, 0x000Fu, 0u, 0u); /* WM_PAINT */
        stdcall_ret(cpu, 12, g_hwnd);
        return;
    }
    if (strcmp(name, "DestroyWindow") == 0) { stdcall_ret(cpu, 1, 1); return; }
    if (strcmp(name, "UpdateWindow") == 0) { stdcall_ret(cpu, 1, 1); return; }
    if (strcmp(name, "SetFocus") == 0) { stdcall_ret(cpu, 1, g_hwnd); return; }
    if (strcmp(name, "SetCursor") == 0) { stdcall_ret(cpu, 1, 0); return; }
    if (strcmp(name, "SetWindowPos") == 0) { stdcall_ret(cpu, 7, 1); return; }
    if (strcmp(name, "SetWindowLongA") == 0) { stdcall_ret(cpu, 3, 0); return; }
    if (strcmp(name, "GetWindowLongA") == 0) { stdcall_ret(cpu, 2, 0); return; }
    if (strcmp(name, "GetClientRect") == 0 || strcmp(name, "GetWindowRect") == 0) {
        uint32_t rc = arg32(cpu, 1);
        if (rc) {
            extern void recomp_dd_get_size(uint32_t *w, uint32_t *h);
            uint32_t w = 800, h = 600;
            recomp_dd_get_size(&w, &h);
            mem_w32(cpu, rc + 0, 0); mem_w32(cpu, rc + 4, 0);
            mem_w32(cpu, rc + 8, w); mem_w32(cpu, rc + 12, h);
        }
        stdcall_ret(cpu, 2, 1);
        return;
    }
    if (strcmp(name, "ClientToScreen") == 0) { stdcall_ret(cpu, 2, 1); return; }
    if (strcmp(name, "SetRect") == 0) {
        uint32_t rc = arg32(cpu, 0);
        if (rc) {
            mem_w32(cpu, rc + 0, arg32(cpu, 1)); mem_w32(cpu, rc + 4, arg32(cpu, 2));
            mem_w32(cpu, rc + 8, arg32(cpu, 3)); mem_w32(cpu, rc + 12, arg32(cpu, 4));
        }
        stdcall_ret(cpu, 5, 1);
        return;
    }
    if (strcmp(name, "OffsetRect") == 0) {
        uint32_t rc = arg32(cpu, 0);
        int32_t dx = (int32_t)arg32(cpu, 1), dy = (int32_t)arg32(cpu, 2);
        if (rc) {
            mem_w32(cpu, rc + 0, (uint32_t)((int32_t)mem_r32(cpu, rc + 0) + dx));
            mem_w32(cpu, rc + 4, (uint32_t)((int32_t)mem_r32(cpu, rc + 4) + dy));
            mem_w32(cpu, rc + 8, (uint32_t)((int32_t)mem_r32(cpu, rc + 8) + dx));
            mem_w32(cpu, rc + 12, (uint32_t)((int32_t)mem_r32(cpu, rc + 12) + dy));
        }
        stdcall_ret(cpu, 3, 1);
        return;
    }
    if (strcmp(name, "PeekMessageA") == 0) {
        uint32_t pmsg = arg32(cpu, 0);
        uint32_t wremove = arg32(cpu, 4);
        uint32_t vk = 0; int dn = 0;
        WinMsg wm;
        g_peek_count++;
        { extern void recomp_di_pump_from_main_thread(void); recomp_di_pump_from_main_thread(); }
        { extern void recomp_com_present_pending(RecompCpu *cpu); recomp_com_present_pending(cpu); }
        { extern void recomp_qmix_pump(RecompCpu *cpu); recomp_qmix_pump(cpu); }
        { extern void recomp_pump_win32_timers(RecompCpu *cpu); recomp_pump_win32_timers(cpu); }
        if (hal_quit_requested()) { cpu->halted = 1; cpu->exit_code = 0; stdcall_ret(cpu, 5, 0); return; }
        if (pmsg && pop_win32_msg(&wm, (wremove & 1u) != 0)) {
            memset(cpu->mem + pmsg, 0, 28);
            mem_w32(cpu, pmsg + 0, wm.hwnd);
            mem_w32(cpu, pmsg + 4, wm.msg);
            mem_w32(cpu, pmsg + 8, wm.wp);
            mem_w32(cpu, pmsg + 12, wm.lp);
            stdcall_ret(cpu, 5, 1);
            return;
        }
        if (pmsg && hal_pop_win32_key(&vk, &dn, (wremove & 1u) != 0)) {
            memset(cpu->mem + pmsg, 0, 28);
            mem_w32(cpu, pmsg + 0, g_hwnd);
            mem_w32(cpu, pmsg + 4, dn ? 0x0100u : 0x0101u); /* WM_KEYDOWN / WM_KEYUP */
            mem_w32(cpu, pmsg + 8, vk);
            stdcall_ret(cpu, 5, 1);
            return;
        }
        stdcall_ret(cpu, 5, 0); /* No pending messages */
        return;
    }
    if (strcmp(name, "GetMessageA") == 0) {
        uint32_t pmsg = arg32(cpu, 0);
        uint32_t vk = 0; int dn = 0;
        WinMsg wm;
        hal_poll_input(NULL);
        { extern void recomp_pump_win32_timers(RecompCpu *cpu); recomp_pump_win32_timers(cpu); }
        if (hal_quit_requested()) { cpu->halted = 1; cpu->exit_code = 0; stdcall_ret(cpu, 4, 0); return; }
        if (pmsg) {
            memset(cpu->mem + pmsg, 0, 28);
            if (pop_win32_msg(&wm, 1)) {
                mem_w32(cpu, pmsg + 0, wm.hwnd);
                mem_w32(cpu, pmsg + 4, wm.msg);
                mem_w32(cpu, pmsg + 8, wm.wp);
                mem_w32(cpu, pmsg + 12, wm.lp);
            } else if (hal_pop_win32_key(&vk, &dn, 1)) {
                mem_w32(cpu, pmsg + 0, g_hwnd);
                mem_w32(cpu, pmsg + 4, dn ? 0x0100u : 0x0101u);
                mem_w32(cpu, pmsg + 8, vk);
            } else {
                mem_w32(cpu, pmsg + 0, g_hwnd);
                mem_w32(cpu, pmsg + 4, 0x0000u); /* WM_NULL */
            }
        }
        stdcall_ret(cpu, 4, 1);
        return;
    }
    if (strcmp(name, "PostQuitMessage") == 0) {
        cpu->halted = 1;
        cpu->exit_code = arg32(cpu, 0);
        stdcall_ret(cpu, 1, 0);
        return;
    }
    if (strcmp(name, "TranslateMessage") == 0) { stdcall_ret(cpu, 1, 1); return; }
    if (strcmp(name, "TranslateAcceleratorA") == 0) { stdcall_ret(cpu, 3, 0); return; }
    if (strcmp(name, "DispatchMessageA") == 0) {
        uint32_t pmsg = arg32(cpu, 0);
        if (pmsg && g_wndproc_va) {
            uint32_t hwnd = mem_r32(cpu, pmsg + 0);
            uint32_t msg  = mem_r32(cpu, pmsg + 4);
            uint32_t wp   = mem_r32(cpu, pmsg + 8);
            uint32_t lp   = mem_r32(cpu, pmsg + 12);
            push32(cpu, lp); push32(cpu, wp); push32(cpu, msg); push32(cpu, hwnd);
            push32(cpu, RECOMP_RETURN_SENTINEL);
            recomp_call(cpu, g_wndproc_va);
        }
        stdcall_ret(cpu, 1, 0);
        return;
    }
    if (strcmp(name, "DefWindowProcA") == 0) { stdcall_ret(cpu, 4, 0); return; }
    if (strcmp(name, "MessageBoxA") == 0) {
        uint32_t text = arg32(cpu, 1), cap = arg32(cpu, 2), utype = arg32(cpu, 3);
        const char *cs = cap ? (const char *)(cpu->mem + cap) : "";
        const char *ts = text ? (const char *)(cpu->mem + text) : "";
        fprintf(stderr, "[win32] MessageBoxA(\"%s\", \"%s\")\n", cs, ts);
#ifdef __PS4__
        {
            extern void ps4_trace(const char *msg);
            char mb[256];
            snprintf(mb, sizeof(mb), "[MessageBoxA] \"%s\": \"%s\"", cs, ts);
            ps4_trace(mb);
        }
#endif
        stdcall_ret(cpu, 4, ((utype & 0xFu) == 4u) ? 7u : 1u); /* IDNO for MB_YESNO */
        return;
    }
    if (strcmp(name, "SetWindowsHookExW") == 0) {
        /* The guest requests a desktop-wide WH_KEYBOARD_LL on focus.
         * Controller messages already enter its ordinary window queue. */
        g_last_error = 50u; /* ERROR_NOT_SUPPORTED */
#ifdef __PS4__
        extern void ps4_trace(const char *);
        ps4_trace("[input] SetWindowsHookExW unavailable; returning NULL");
#endif
        stdcall_ret(cpu, 4, 0);
        return;
    }
    if (strcmp(name, "SetWindowsHookExA") == 0) { stdcall_ret(cpu, 4, 0x70000001u); return; }
    if (strcmp(name, "UnhookWindowsHookEx") == 0) { stdcall_ret(cpu, 1, 1); return; }
    if (strcmp(name, "MapVirtualKeyA") == 0) { stdcall_ret(cpu, 2, arg32(cpu, 0)); return; }
    if (strcmp(name, "GetKeyNameTextA") == 0) {
        uint32_t buf = arg32(cpu, 1), sz = arg32(cpu, 2);
        if (buf && sz > 1) { cpu->mem[buf] = 'K'; cpu->mem[buf + 1] = 0; }
        stdcall_ret(cpu, 3, 1);
        return;
    }
    /* mixer* / mci* delegated to recomp_win32_st_dispatch */

    /* ---- Audiere / A3D dynamic imports ---- */
    if (strcmp(name, "Sleep") == 0) {
        { extern void recomp_di_pump_from_main_thread(void); recomp_di_pump_from_main_thread(); }
        { extern void recomp_com_present_pending(RecompCpu *cpu); recomp_com_present_pending(cpu); }
        uint32_t ms = arg32(cpu, 0);
        if (ms > 0) {
            if (ms > 50u) ms = 50u;
            struct timespec ts;
            ts.tv_sec = 0;
            ts.tv_nsec = (long)ms * 1000000L;
            nanosleep(&ts, NULL);
        }
        stdcall_ret(cpu, 1, 0);
        return;
    }
    if (strcmp(name, "wvsprintfA") == 0) {
        uint32_t dst = arg32(cpu, 0), fmt = arg32(cpu, 1), va = arg32(cpu, 2);
        const char *f = fmt ? (const char *)(cpu->mem + fmt) : "";
        char *out = (char *)(cpu->mem + dst);
        char *o = out;
        uint32_t ap = va;
        while (*f) {
            if (*f == '%' && f[1]) {
                f++;
                while (*f == '-' || *f == '+' || *f == '0' || (*f >= '1' && *f <= '9')) f++;
                if (*f == 's') {
                    uint32_t sp = mem_r32(cpu, ap); ap += 4;
                    const char *s = sp ? (const char *)(cpu->mem + sp) : "(null)";
                    while (*s) *o++ = *s++;
                } else if (*f == 'd' || *f == 'i') {
                    int32_t v = (int32_t)mem_r32(cpu, ap); ap += 4;
                    o += sprintf(o, "%d", v);
                } else if (*f == 'u') {
                    uint32_t v = mem_r32(cpu, ap); ap += 4;
                    o += sprintf(o, "%u", v);
                } else if (*f == 'x' || *f == 'X') {
                    uint32_t v = mem_r32(cpu, ap); ap += 4;
                    o += sprintf(o, (*f == 'X') ? "%X" : "%x", v);
                } else if (*f == 'c') {
                    *o++ = (char)mem_r32(cpu, ap); ap += 4;
                } else {
                    *o++ = *f;
                }
                if (*f) f++;
            } else {
                *o++ = *f++;
            }
        }
        *o = '\0';
        stdcall_ret(cpu, 3, (uint32_t)(o - out));
        return;
    }
    if (strcasecmp(dll, "audiere.dll") == 0) {
        if (strcmp(name, "_AdrOpenDevice@8") == 0) {
            stdcall_ret(cpu, 2, recomp_audiere_open_device(cpu, arg32(cpu, 0), arg32(cpu, 1)));
            return;
        }
        if (strcmp(name, "_AdrOpenSampleSource@8") == 0) {
            stdcall_ret(cpu, 2, recomp_audiere_open_sample_source(cpu, arg32(cpu, 0), arg32(cpu, 1)));
            return;
        }
        if (strcmp(name, "_AdrOpenSound@12") == 0) {
            stdcall_ret(cpu, 3, recomp_audiere_open_sound(cpu, arg32(cpu, 0), arg32(cpu, 1), arg32(cpu, 2)));
            return;
        }
        int nargs = 0;
        const char *at = strrchr(name, '@');
        if (at && at[1] >= '0' && at[1] <= '9') nargs = atoi(at + 1) / 4;
        fprintf(stderr, "[audiere] stub %s (nargs=%d) -> 0\n", name, nargs);
        stdcall_ret(cpu, nargs, 0);
        return;
    }

    extern int recomp_win32_st_dispatch(RecompCpu *cpu, const char *dll, const char *name);
    if (recomp_win32_st_dispatch(cpu, dll, name)) {
        return;
    }

    if (recomp_win32_sc_dispatch(cpu, dll, name)) {
        return;
    }

    fprintf(stderr, "[win32] UNIMPLEMENTED IMPORT: %s!%s (ret=0x%08x, arg0=0x%08x, arg1=0x%08x)\n",
            dll, name, mem_r32(cpu, cpu->esp), arg32(cpu, 0), arg32(cpu, 1));
    cpu->halted = 1;
    cpu->exit_code = 3;
}
