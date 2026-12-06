#include "recomp_cpu.h"
#include "recomp_hal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __PS4__
#include <fcntl.h>
#include <signal.h>
#include <orbis/libkernel.h>
static int g_ps4_debug_log = 0;
void ps4_trace(const char *msg) {
    if (!g_ps4_debug_log) return;
    int fd = open("/data/subtitans/recomp.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        (void)write(fd, msg, strlen(msg));
        (void)write(fd, "\n", 1);
        close(fd);
    }
}
static void ps4_crash_handler(int sig) {
    extern void recomp_format_call_ring(char *buf, size_t cap);
    char ring[256];
    char msg[384];
    recomp_format_call_ring(ring, sizeof(ring));
    snprintf(msg, sizeof(msg), "[CRASH] sig=%d %s", sig, ring);
    ps4_trace(msg);
    _exit(128 + sig);
}
#endif

uint8_t *g_recomp_mem = NULL;
uint32_t g_recomp_mem_size = 0;

extern void recomp_set_game_root(const char *root);
extern int  recomp_load_pe(RecompCpu *cpu, const char *exe_path, uint32_t *out_entry);
extern int  recomp_load_pe_ex(RecompCpu *cpu, const char *exe_path, uint32_t override_base, uint32_t *out_entry);

#ifdef __PS4__
#define RECOMP_ARENA_SIZE (256u * 1024u * 1024u)
#else
#define RECOMP_ARENA_SIZE (768u * 1024u * 1024u)
#endif
#define RECOMP_STACK_TOP  0x03800000u
#define RECOMP_HEAP_BASE  0x04000000u

static int file_exists(const char *p) {
    FILE *f = fopen(p, "rb");
    if (f) { fclose(f); return 1; }
    return 0;
}

int main(int argc, char **argv) {
#ifdef __PS4__
    FILE *df = fopen("/data/subtitans/debug.flag", "rb");
    if (df) {
        fclose(df);
        g_ps4_debug_log = 1;
        unlink("/data/subtitans/recomp.log");
        if (freopen("/data/subtitans/stderr.log", "w", stderr)) {
            setvbuf(stderr, NULL, _IONBF, 0);
        }
    }
    signal(SIGSEGV, ps4_crash_handler);
    signal(SIGBUS,  ps4_crash_handler);
    signal(SIGILL,  ps4_crash_handler);
    signal(SIGFPE,  ps4_crash_handler);
    signal(SIGABRT, ps4_crash_handler);
    ps4_trace("[1] Submarine Titans main() entered");
    const char *root_dir = "/data/subtitans";
    if (file_exists("/app0/app/ST.exe")) {
        root_dir = "/app0/app";
    }
    recomp_set_game_root(root_dir);
#else
    const char *root_dir = "extracted";
    recomp_set_game_root(root_dir);
#endif
    const char *screenshot = NULL;
    int headless = 0;
    int max_frames = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--headless") == 0) {
            headless = 1;
        } else if (strcmp(argv[i], "--screenshot") == 0 && i + 1 < argc) {
            screenshot = argv[++i];
        } else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            max_frames = atoi(argv[++i]);
        } else if (argv[i][0] != '-') {
            root_dir = argv[i];
            recomp_set_game_root(root_dir);
        }
    }

    if (hal_init(800, 600, "Submarine Titans (Wayland / EutherPort PS4)", headless, screenshot, max_frames) != 0) {
        fprintf(stderr, "[st] HAL init failed\n");
        return 1;
    }

    RecompCpu cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.mem_size = RECOMP_ARENA_SIZE;
#ifdef __PS4__
    ps4_trace("[2] allocating arena");
    off_t dm_off = 0;
    void *dm_base = NULL;
    size_t want = 512u * 1024u * 1024u;
    if (sceKernelAllocateDirectMemory(0, (off_t)sceKernelGetDirectMemorySize(), want, 0x200000u, ORBIS_KERNEL_WB_ONION, &dm_off) == 0 &&
        sceKernelMapDirectMemory(&dm_base, want, 0x3, 0, dm_off, 0x200000u) == 0 && dm_base) {
        memset(dm_base, 0, want);
        cpu.mem = (uint8_t *)dm_base;
        cpu.mem_size = (uint32_t)want;
        ps4_trace("[2] arena OK: 512 MB via DirectMemory");
    } else {
        cpu.mem_size = 256u * 1024u * 1024u;
        cpu.mem = (uint8_t *)calloc(1, cpu.mem_size);
    }
#else
    cpu.mem = (uint8_t *)calloc(1, cpu.mem_size);
#endif
    if (!cpu.mem) {
        fprintf(stderr, "[st] Failed to allocate %u-byte arena\n", cpu.mem_size);
        hal_shutdown();
        return 1;
    }
    g_recomp_mem = cpu.mem;
    g_recomp_mem_size = cpu.mem_size;

    cpu.esp = RECOMP_STACK_TOP;
    cpu.heap_cursor = RECOMP_HEAP_BASE;
    cpu.fp_cw = 0x037Fu;
    cpu.fs0 = 0xFFFFFFFFu;
    cpu.fs_teb = 0x00100000u;

    /* Initialize minimal Win32 TEB at 0x00100000 (FS:[0]) */
    mem_w32(&cpu, cpu.fs_teb + 0x00u, 0xFFFFFFFFu);
    mem_w32(&cpu, cpu.fs_teb + 0x04u, RECOMP_STACK_TOP);
    mem_w32(&cpu, cpu.fs_teb + 0x08u, RECOMP_STACK_TOP - 0x00400000u);
    mem_w32(&cpu, cpu.fs_teb + 0x18u, cpu.fs_teb);
    mem_w32(&cpu, cpu.fs_teb + 0x20u, 1000u);
    mem_w32(&cpu, cpu.fs_teb + 0x24u, 1001u);
    mem_w32(&cpu, cpu.fs_teb + 0x30u, 0x00101000u);

    /* Load ST_String.dll first at its native base (0x10000000) so its data exports
       (?sizeHelp@@3KA, ?structHelp@@3PAUdescHelpTy@@A) and .rsrc string tables are bound directly. */
    char str_dll_path[512];
    snprintf(str_dll_path, sizeof(str_dll_path), "%s/ST_String.dll", root_dir);
    if (file_exists(str_dll_path)) {
        uint32_t dummy_entry = 0;
        if (recomp_load_pe_ex(&cpu, str_dll_path, 0x10000000u, &dummy_entry) == 0) {
            fprintf(stderr, "[st] Loaded %s at 0x10000000\n", str_dll_path);
        }
    }

    char exe_path[512];
    snprintf(exe_path, sizeof(exe_path), "%s/ST.exe", root_dir);

    uint32_t entry = 0;
    if (recomp_load_pe(&cpu, exe_path, &entry) != 0) {
        fprintf(stderr, "[st] Failed to load PE: %s\n", exe_path);
        hal_shutdown();
        return 1;
    }
    fprintf(stderr, "[st] Loaded %s, entry=0x%08x\n", exe_path, entry);
#ifdef __PS4__
    ps4_trace("[3] PE loaded, entering game");
#endif

    { extern void recomp_com_set_main_thread(void); recomp_com_set_main_thread(); }

    push32(&cpu, RECOMP_RETURN_SENTINEL);
    recomp_call(&cpu, entry);

    fprintf(stderr, "[st] Game exited cleanly (eax=0x%08x calls=%llu)\n",
            cpu.eax, (unsigned long long)cpu.call_count);
    { extern void recomp_dump_call_ring(void); recomp_dump_call_ring(); }
    hal_shutdown();
    return 0;
}
