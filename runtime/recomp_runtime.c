#include "recomp_cpu.h"

#include <ctype.h>
#include <pthread.h>

/* --------------------------------------------------------------------------
 * Minimal PE32 loader into our flat 32-bit arena
 * -------------------------------------------------------------------------- */
typedef struct RecompImportEntry {
    uint32_t iat_va;
    char     dll[64];
    char     name[256];
} RecompImportEntry;

#define MAX_RECOMP_IMPORTS 4096
static RecompImportEntry g_imports[MAX_RECOMP_IMPORTS];
static uint32_t g_import_count = 0;

typedef struct RecompLoadedModule {
    char     name[64];
    uint32_t base;
    uint32_t size;
    uint32_t entry;
    uint32_t exp_rva;
    uint32_t exp_size;
    uint32_t ord_base;
    uint32_t num_funcs;
    uint32_t num_names;
    uint32_t funcs_rva;
    uint32_t names_rva;
    uint32_t ords_rva;
} RecompLoadedModule;

#define MAX_LOADED_MODULES 16
static RecompLoadedModule g_modules[MAX_LOADED_MODULES];
static uint32_t g_module_count = 0;
extern uint8_t *g_recomp_mem;

static uint16_t rd_u16(const uint8_t *p) {
    uint16_t v;
    memcpy(&v, p, 2);
    return v;
}
static uint32_t rd_u32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

uint32_t recomp_find_export_by_base(uint32_t base, const char *name_or_ord) {
    if (!base || !name_or_ord || !g_recomp_mem) return 0;
    for (uint32_t i = 0; i < g_module_count; ++i) {
        if (g_modules[i].base == base) {
            return recomp_find_module_export(g_modules[i].name, name_or_ord);
        }
    }
    return 0;
}

uint32_t recomp_find_module_base(const char *dll) {
    if (!dll) return 0;
    const char *base_name = strrchr(dll, '\\');
    if (base_name) dll = base_name + 1;
    base_name = strrchr(dll, '/');
    if (base_name) dll = base_name + 1;
    for (uint32_t i = 0; i < g_module_count; ++i) {
        if (strcasecmp(g_modules[i].name, dll) == 0) return g_modules[i].base;
    }
    return 0;
}

uint32_t recomp_find_module_export(const char *dll, const char *name_or_ord) {
    if (!dll || !name_or_ord || !g_recomp_mem) return 0;
    const char *base_name = strrchr(dll, '\\');
    if (base_name) dll = base_name + 1;
    base_name = strrchr(dll, '/');
    if (base_name) dll = base_name + 1;
    for (uint32_t i = 0; i < g_module_count; ++i) {
        RecompLoadedModule *m = &g_modules[i];
        if (strcasecmp(m->name, dll) != 0) continue;
        if (!m->exp_rva || !m->num_funcs) return 0;
        if (strncmp(name_or_ord, "ord#", 4) == 0) {
            uint32_t ord = (uint32_t)atoi(name_or_ord + 4);
            if (ord < m->ord_base) return 0;
            uint32_t idx = ord - m->ord_base;
            if (idx >= m->num_funcs) return 0;
            uint32_t frva = rd_u32(g_recomp_mem + m->base + m->funcs_rva + idx * 4u);
            return frva ? (m->base + frva) : 0;
        }
        for (uint32_t j = 0; j < m->num_names; ++j) {
            uint32_t nrva = rd_u32(g_recomp_mem + m->base + m->names_rva + j * 4u);
            const char *enm = (const char *)(g_recomp_mem + m->base + nrva);
            if (strcmp(enm, name_or_ord) == 0) {
                uint16_t idx = rd_u16(g_recomp_mem + m->base + m->ords_rva + j * 2u);
                if (idx < m->num_funcs) {
                    uint32_t frva = rd_u32(g_recomp_mem + m->base + m->funcs_rva + idx * 4u);
                    return frva ? (m->base + frva) : 0;
                }
            }
        }
    }
    return 0;
}

const char *recomp_import_dll(uint32_t idx) {
    return (idx < g_import_count) ? g_imports[idx].dll : "UNKNOWN";
}
const char *recomp_import_name(uint32_t idx) {
    return (idx < g_import_count) ? g_imports[idx].name : "UNKNOWN";
}
uint32_t recomp_import_count(void) {
    return g_import_count;
}

int recomp_find_import(const char *dll, const char *name) {
    for (uint32_t i = 0; i < g_import_count; ++i) {
        if (strcasecmp(g_imports[i].dll, dll) == 0 && strcmp(g_imports[i].name, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

int recomp_register_dynamic_import(const char *dll, const char *name) {
    int existing = recomp_find_import(dll, name);
    if (existing >= 0) return existing;
    if (g_import_count >= MAX_RECOMP_IMPORTS) return -1;
    uint32_t idx = g_import_count++;
    g_imports[idx].iat_va = 0;
    snprintf(g_imports[idx].dll, sizeof(g_imports[idx].dll), "%s", dll);
    snprintf(g_imports[idx].name, sizeof(g_imports[idx].name), "%s", name);
    return (int)idx;
}

int recomp_load_pe(RecompCpu *cpu, const char *exe_path, uint32_t *out_entry) {
    return recomp_load_pe_ex(cpu, exe_path, 0, out_entry);
}

int recomp_load_pe_ex(RecompCpu *cpu, const char *exe_path, uint32_t override_base, uint32_t *out_entry) {
    FILE *f = fopen(exe_path, "rb");
    if (!f) {
        fprintf(stderr, "[recomp] Failed to open %s\n", exe_path);
        return -1;
    }
    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsize <= 0 || fsize > 64 * 1024 * 1024) {
        fclose(f);
        fprintf(stderr, "[recomp] Invalid file size: %ld\n", fsize);
        return -1;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)fsize);
    if (!buf || fread(buf, 1, (size_t)fsize, f) != (size_t)fsize) {
        free(buf);
        fclose(f);
        return -1;
    }
    fclose(f);

    if (buf[0] != 'M' || buf[1] != 'Z') {
        free(buf);
        fprintf(stderr, "[recomp] Not a PE file\n");
        return -1;
    }
    uint32_t pe_off = rd_u32(buf + 0x3C);
    if (pe_off + 24 > (uint32_t)fsize || memcmp(buf + pe_off, "PE\0\0", 4) != 0) {
        free(buf);
        fprintf(stderr, "[recomp] Invalid PE header\n");
        return -1;
    }
    uint16_t num_sections = rd_u16(buf + pe_off + 6);
    uint16_t opt_hdr_size = rd_u16(buf + pe_off + 20);
    uint32_t opt_off = pe_off + 24;

    uint32_t entry_rva = rd_u32(buf + opt_off + 16);
    uint32_t orig_base = rd_u32(buf + opt_off + 28);
    uint32_t image_base = override_base ? override_base : orig_base;
    uint32_t size_of_image = rd_u32(buf + opt_off + 56);
    uint32_t size_of_headers = rd_u32(buf + opt_off + 60);
    uint32_t export_rva = rd_u32(buf + opt_off + 96 + 0);
    uint32_t export_size = rd_u32(buf + opt_off + 96 + 4);
    uint32_t import_rva = rd_u32(buf + opt_off + 96 + 8);
    uint32_t reloc_rva  = rd_u32(buf + opt_off + 96 + 40);
    uint32_t reloc_size = rd_u32(buf + opt_off + 96 + 44);

    if (image_base + size_of_image >= cpu->mem_size) {
        free(buf);
        fprintf(stderr, "[recomp] Image exceeds arena size (base=0x%08x size=0x%x)\n", image_base, size_of_image);
        return -1;
    }

    /* Copy PE headers */
    memcpy(cpu->mem + image_base, buf, size_of_headers);

    /* Copy sections */
    uint32_t sec_off = opt_off + opt_hdr_size;
    for (uint16_t i = 0; i < num_sections; ++i) {
        const uint8_t *s = buf + sec_off + i * 40;
        uint32_t vsize = rd_u32(s + 8);
        uint32_t vaddr = rd_u32(s + 12);
        uint32_t rsize = rd_u32(s + 16);
        uint32_t rptr = rd_u32(s + 20);
        if (rsize > 0 && rptr + rsize <= (uint32_t)fsize) {
            memcpy(cpu->mem + image_base + vaddr, buf + rptr, rsize);
        }
        if (vsize > rsize) {
            memset(cpu->mem + image_base + vaddr + rsize, 0, vsize - rsize);
        }
    }

    /* Apply base relocations if relocated */
    if (image_base != orig_base && reloc_rva && reloc_size) {
        uint32_t delta = image_base - orig_base;
        uint32_t pos = reloc_rva;
        uint32_t end = reloc_rva + reloc_size;
        uint32_t fixups = 0;
        while (pos + 8 <= end && pos + 8 <= size_of_image) {
            uint32_t page_rva = mem_r32(cpu, image_base + pos);
            uint32_t blk_sz   = mem_r32(cpu, image_base + pos + 4u);
            if (blk_sz < 8u) break;
            uint32_t n_ent = (blk_sz - 8u) / 2u;
            for (uint32_t j = 0; j < n_ent; ++j) {
                uint16_t ent = mem_r16(cpu, image_base + pos + 8u + j * 2u);
                uint16_t rtype = ent >> 12;
                uint16_t roff  = ent & 0x0FFFu;
                if (rtype == 3u) {
                    uint32_t va = image_base + page_rva + roff;
                    mem_w32(cpu, va, mem_r32(cpu, va) + delta);
                    fixups++;
                }
            }
            pos += blk_sz;
        }
        fprintf(stderr, "[recomp] Relocated %s: 0x%08x -> 0x%08x (%u fixups)\n",
                exe_path, orig_base, image_base, fixups);
    }

    /* Register module + export table */
    if (g_module_count < MAX_LOADED_MODULES) {
        RecompLoadedModule *m = &g_modules[g_module_count++];
        memset(m, 0, sizeof(*m));
        const char *bn = strrchr(exe_path, '/');
        bn = bn ? bn + 1 : exe_path;
        snprintf(m->name, sizeof(m->name), "%s", bn);
        m->base = image_base;
        m->size = size_of_image;
        m->entry = image_base + entry_rva;
        if (export_rva && export_rva + 40u <= size_of_image) {
            m->exp_rva   = export_rva;
            m->exp_size  = export_size;
            m->ord_base  = mem_r32(cpu, image_base + export_rva + 16u);
            m->num_funcs = mem_r32(cpu, image_base + export_rva + 20u);
            m->num_names = mem_r32(cpu, image_base + export_rva + 24u);
            m->funcs_rva = mem_r32(cpu, image_base + export_rva + 28u);
            m->names_rva = mem_r32(cpu, image_base + export_rva + 32u);
            m->ords_rva  = mem_r32(cpu, image_base + export_rva + 36u);
        }
    }

    /* Populate IAT: resolve loaded lifted DLLs directly, otherwise Win32 trampoline */
    uint32_t direct_bound = 0, tramp_bound = 0;
    if (import_rva != 0) {
        uint32_t desc_va = image_base + import_rva;
        for (;;) {
            uint32_t ilt_rva = mem_r32(cpu, desc_va + 0);
            uint32_t name_rva = mem_r32(cpu, desc_va + 12);
            uint32_t iat_rva = mem_r32(cpu, desc_va + 16);
            if (name_rva == 0 && iat_rva == 0) break;

            const char *dll_name = (const char *)(cpu->mem + image_base + name_rva);
            uint32_t thunk_va = image_base + (ilt_rva ? ilt_rva : iat_rva);
            uint32_t iat_slot_va = image_base + iat_rva;

            for (;;) {
                uint32_t thunk = mem_r32(cpu, thunk_va);
                if (thunk == 0) break;
                char sym_name[256];
                if (thunk & 0x80000000u) {
                    snprintf(sym_name, sizeof(sym_name), "ord#%u", thunk & 0xFFFFu);
                } else {
                    const char *fn_name = (const char *)(cpu->mem + image_base + thunk + 2);
                    snprintf(sym_name, sizeof(sym_name), "%s", fn_name);
                }
                if (strcasecmp(dll_name, "MSVCR80.dll") == 0 && strcmp(sym_name, "_wcmdln") == 0) {
                    const char *extra = getenv("SC2_ARGS");
                    char cmdline[1024];
                    if (extra && *extra) snprintf(cmdline, sizeof(cmdline), "\"SC2.exe\" %s", extra);
                    else snprintf(cmdline, sizeof(cmdline), "\"SC2.exe\"");
                    uint32_t str_va = recomp_heap_alloc(cpu, (uint32_t)(strlen(cmdline) * 2 + 16), 1);
                    for (size_t k = 0; cmdline[k]; ++k) mem_w16(cpu, str_va + (uint32_t)k * 2u, (uint16_t)(uint8_t)cmdline[k]);
                    uint32_t ptr_va = recomp_heap_alloc(cpu, 16u, 1);
                    mem_w32(cpu, ptr_va, str_va);
                    mem_w32(cpu, iat_slot_va, ptr_va);
                    direct_bound++;
                } else if (strcasecmp(dll_name, "MSVCR80.dll") == 0 && strcmp(sym_name, "_adjust_fdiv") == 0) {
                    uint32_t var_va = recomp_heap_alloc(cpu, 16u, 1);
                    mem_w32(cpu, iat_slot_va, var_va);
                    direct_bound++;
                } else if (strcasecmp(dll_name, "MSVCR80.dll") == 0 && strcmp(sym_name, "_HUGE") == 0) {
                    uint32_t var_va = recomp_heap_alloc(cpu, 16u, 1);
                    uint64_t pos_inf = 0x7FF0000000000000ULL;
                    mem_w64(cpu, var_va, pos_inf);
                    mem_w32(cpu, iat_slot_va, var_va);
                    direct_bound++;
                } else {
                uint32_t lifted_va = recomp_find_module_export(dll_name, sym_name);
                if (lifted_va != 0) {
                    mem_w32(cpu, iat_slot_va, lifted_va);
                    direct_bound++;
                } else {
                    if (g_import_count >= MAX_RECOMP_IMPORTS) {
                        fprintf(stderr, "[recomp] Too many imports!\n");
                        free(buf);
                        return -1;
                    }
                    uint32_t idx = g_import_count++;
                    g_imports[idx].iat_va = iat_slot_va;
                    snprintf(g_imports[idx].dll, sizeof(g_imports[idx].dll), "%s", dll_name);
                    snprintf(g_imports[idx].name, sizeof(g_imports[idx].name), "%s", sym_name);
                    mem_w32(cpu, iat_slot_va, RECOMP_IAT_TRAMPOLINE_BASE + idx * 4u);
                    tramp_bound++;
                }
                }
                thunk_va += 4u;
                iat_slot_va += 4u;
            }
            desc_va += 20u;
        }
    }

    free(buf);
    if (out_entry) *out_entry = image_base + entry_rva;
    fprintf(stderr, "[recomp] Loaded %s: base=0x%08x entry=0x%08x direct=%u tramp=%u\n",
            exe_path, image_base, image_base + entry_rva, direct_bound, tramp_bound);
    return 0;
}

/* Segregated free-list allocator inside the 32-bit arena (16-byte header per block) */
#define HEAP_MAGIC_USED 0x48454150u
#define HEAP_MAGIC_FREE 0x46524545u
#define HEAP_NUM_BUCKETS 24
static uint32_t g_free_buckets[HEAP_NUM_BUCKETS];

static int heap_bucket_for(uint32_t sz) {
    int b = 0;
    uint32_t s = 32u;
    while (b < HEAP_NUM_BUCKETS - 1 && s < sz) { s <<= 1; b++; }
    return b;
}

static pthread_mutex_t g_heap_mtx = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_heap_cursor = 0x04000000u;

uint32_t recomp_heap_alloc(RecompCpu *cpu, uint32_t size, int zero_init) {
    if (size == 0) size = 16;
    size = (size + 15u) & ~15u;
    int b = heap_bucket_for(size);

    pthread_mutex_lock(&g_heap_mtx);
    if (cpu->heap_cursor > g_heap_cursor) g_heap_cursor = cpu->heap_cursor;

    /* First-fit within the target bucket */
    uint32_t prev = 0;
    uint32_t cur = g_free_buckets[b];
    int steps = 0;
    while (cur != 0 && steps < 32) {
        if (cur < 0x04000010u || cur >= g_heap_cursor || mem_r32(cpu, cur - 12u) != HEAP_MAGIC_FREE) {
            if (prev == 0) g_free_buckets[b] = 0;
            else mem_w32(cpu, prev - 8u, 0u);
            break;
        }
        uint32_t bsz = mem_r32(cpu, cur - 16u);
        uint32_t nxt = mem_r32(cpu, cur - 8u);
        if (bsz >= size) {
            if (prev == 0) g_free_buckets[b] = nxt;
            else mem_w32(cpu, prev - 8u, nxt);
            mem_w32(cpu, cur - 12u, HEAP_MAGIC_USED);
            mem_w32(cpu, cur - 8u, 0u);
            cpu->heap_cursor = g_heap_cursor;
            pthread_mutex_unlock(&g_heap_mtx);
            if (zero_init) memset(cpu->mem + cur, 0, size);
            return cur;
        }
        prev = cur;
        cur = nxt;
        steps++;
    }

    /* Bump allocate with 16-byte header */
    uint32_t total = 16u + size;
    if (g_heap_cursor + total >= cpu->mem_size - 4096u) {
        pthread_mutex_unlock(&g_heap_mtx);
        fprintf(stderr, "[recomp] Out of arena heap memory! requested=%u (0x%x) cursor=0x%08x ret=0x%08x\n",
                size, size, g_heap_cursor, (cpu->esp < cpu->mem_size - 4u) ? mem_r32(cpu, cpu->esp) : 0u);
#ifdef __PS4__
        {
            extern void ps4_trace(const char *msg);
            char oom[128];
            snprintf(oom, sizeof(oom), "[OOM] requested=%u cursor=0x%08x mem_size=0x%08x", size, g_heap_cursor, cpu->mem_size);
            ps4_trace(oom);
        }
#endif
        return 0;
    }
    uint32_t hdr = g_heap_cursor;
    g_heap_cursor += total;
    cpu->heap_cursor = g_heap_cursor;
    uint32_t addr = hdr + 16u;
    mem_w32(cpu, hdr + 0u, size);
    mem_w32(cpu, hdr + 4u, HEAP_MAGIC_USED);
    mem_w32(cpu, hdr + 8u, 0u);
    mem_w32(cpu, hdr + 12u, 0u);
    pthread_mutex_unlock(&g_heap_mtx);
    if (zero_init) {
        memset(cpu->mem + addr, 0, size);
    }
    return addr;
}

void recomp_heap_free(RecompCpu *cpu, uint32_t addr) {
    pthread_mutex_lock(&g_heap_mtx);
    if (addr < 0x04000010u || addr >= g_heap_cursor) { pthread_mutex_unlock(&g_heap_mtx); return; }
    uint32_t magic = mem_r32(cpu, addr - 12u);
    if (magic != HEAP_MAGIC_USED) { pthread_mutex_unlock(&g_heap_mtx); return; }
    uint32_t sz = mem_r32(cpu, addr - 16u);
    int b = heap_bucket_for(sz);
    mem_w32(cpu, addr - 12u, HEAP_MAGIC_FREE);
    mem_w32(cpu, addr - 8u, g_free_buckets[b]);
    g_free_buckets[b] = addr;
    pthread_mutex_unlock(&g_heap_mtx);
}

uint32_t recomp_heap_size(const RecompCpu *cpu, uint32_t addr) {
    pthread_mutex_lock(&g_heap_mtx);
    uint32_t ret = 0;
    if (addr >= 0x04000010u && addr < g_heap_cursor && mem_r32(cpu, addr - 12u) == HEAP_MAGIC_USED) {
        ret = mem_r32(cpu, addr - 16u);
    }
    pthread_mutex_unlock(&g_heap_mtx);
    return ret;
}

void recomp_unimplemented(RecompCpu *cpu, uint32_t pc, const char *detail) {
    fprintf(stderr, "[recomp] UNIMPLEMENTED at 0x%08x: %s (eax=0x%08x esp=0x%08x)\n",
            pc, detail, cpu->eax, cpu->esp);
    cpu->halted = 1;
    cpu->exit_code = 1;
}

/* Track SCodeCompile loop types -> handle for 100% accurate native SCodeExecute */
typedef struct SCodeEntry {
    uint32_t handle;
    int      kind; /* 0=default/remap, 1=copy4, 2=fill4, 3=interp_h2, 4=interp_v2, 5=double_h2 */
} SCodeEntry;
#define MAX_SCODE_ENTRIES 64
static SCodeEntry g_scode_entries[MAX_SCODE_ENTRIES];
static uint32_t   g_scode_count = 0;

static int scode_classify(const char *loop) {
    if (!loop) return 0;
    if (strcmp(loop, "4 D=S") == 0) return 1;
    if (strcmp(loop, "4 D=A") == 0) return 2;
    if (strstr(loop, "W1=W2") && strstr(loop, "2 D=W")) return 3;
    if (strstr(loop, "W2=SC") && strstr(loop, "D=TW")) return 4;
    if (strstr(loop, "W2=W1") && strstr(loop, "2 D=W")) return 5;
    if (strstr(loop, "A=S B=D") && strstr(loop, "C4=TW")) return 6;
    if (strstr(loop, "A=D B=S") && strstr(loop, "C4=TW")) return 7;
    return 0;
}

static int scode_find_kind(uint32_t handle) {
    for (uint32_t i = 0; i < g_scode_count; ++i) {
        if (g_scode_entries[i].handle == handle) return g_scode_entries[i].kind;
    }
    return 0;
}

static int g_trace_calls = -1;
static __thread uint32_t g_call_ring[16];
static __thread uint32_t g_call_ring_pos = 0;
static __thread uint32_t g_last_lifted_va = 0;

#if defined(__PS4__) || defined(SC2_TRACE_INFLATE)
static __thread volatile struct {
    uint32_t count, phase, esp, stream, state, bounds, result;
} inflate_trace;

static void call_lifted(RecompCpu *cpu, uint32_t addr, RecompFn fn) {
    g_last_lifted_va = addr;
    if (addr != 0x009e0c10u) {
        fn(cpu);
        return;
    }
    inflate_trace.phase = 1;
    inflate_trace.count++;
    inflate_trace.esp = cpu->esp;
    inflate_trace.stream = inflate_trace.state = inflate_trace.bounds = 0;
    inflate_trace.result = 0;
    if (cpu->esp >= 4 && (uint64_t)cpu->esp + 8 <= cpu->mem_size) {
        inflate_trace.bounds = 1;
        uint32_t stream = mem_r32(cpu, cpu->esp + 4);
        inflate_trace.stream = stream;
        if (stream && (uint64_t)stream + 0x34 <= cpu->mem_size) {
            inflate_trace.bounds |= 2;
            uint32_t state = mem_r32(cpu, stream + 0x1c);
            inflate_trace.state = state;
            if (state && (uint64_t)state + 0x70 <= cpu->mem_size)
                inflate_trace.bounds |= 4;
        }
    }
    inflate_trace.phase = 2;
    fn(cpu);
    inflate_trace.result = cpu->eax;
    inflate_trace.phase = 3;
}
#else
#define call_lifted(cpu, addr, fn) (fn)(cpu)
#endif

void recomp_dump_call_ring(void) {
    fprintf(stderr, "[recomp] recent calls:");
#ifdef __PS4__
    extern void ps4_trace(const char *msg);
    char buf[512];
    int pos = snprintf(buf, sizeof(buf), "[ring]");
#endif
    for (int i = 0; i < 16; ++i) {
        uint32_t a = g_call_ring[(g_call_ring_pos + i) & 15u];
        if (a >= RECOMP_IAT_TRAMPOLINE_BASE && a < RECOMP_IAT_TRAMPOLINE_BASE + g_import_count * 4u) {
            uint32_t idx = (a - RECOMP_IAT_TRAMPOLINE_BASE) / 4u;
            fprintf(stderr, " %s", g_imports[idx].name);
#ifdef __PS4__
            if (pos < (int)sizeof(buf) - 1) pos += snprintf(buf + pos, sizeof(buf) - (size_t)pos, " %s", g_imports[idx].name);
#endif
        } else {
            fprintf(stderr, " 0x%08x", a);
#ifdef __PS4__
            if (pos < (int)sizeof(buf) - 1) pos += snprintf(buf + pos, sizeof(buf) - (size_t)pos, " 0x%08x", a);
#endif
        }
    }
    fprintf(stderr, "\n");
#ifdef __PS4__
    ps4_trace(buf);
#endif
#if defined(__PS4__) || defined(SC2_TRACE_INFLATE)
    char reset[192];
    snprintf(reset, sizeof(reset),
             "[inflate-reset] calls=%u phase=%u esp=%08x stream=%08x state=%08x bounds=%x eax=%08x",
             inflate_trace.count, inflate_trace.phase, inflate_trace.esp, inflate_trace.stream,
             inflate_trace.state, inflate_trace.bounds, inflate_trace.result);
#ifdef __PS4__
    ps4_trace(reset);
#else
    fprintf(stderr, "%s\n", reset);
#endif
#endif
}

#ifndef __PS4__
#include <signal.h>
static void recomp_sigusr1(int sig) {
    (void)sig;
    recomp_dump_call_ring();
}
static void __attribute__((constructor)) recomp_install_sigusr1(void) {
    signal(SIGUSR1, recomp_sigusr1);
}
#endif

static const RecompDispatchEntry *g_disp_cache[65536];

void recomp_call(RecompCpu *cpu, uint32_t addr) {
    if (__builtin_expect(cpu->halted, 0)) return;

    /* Submarine Titans True 16:9 Widescreen hook (must run BEFORE g_disp_cache fast path!):
     * 1) Entering gameplay (fn_00571896): set 0x00807d18 = 2 (Mode 2) + Mode 2 viewport h = 658.
     * 2) Mode switcher (fn_0040156e): sync 0x00807d18 and Mode 2 viewport h = 658.
     * 3) Surface/display init (fn_006badf0): rewrite Mode 2 height 1024 -> 720 (exact 16:9!). */
    if (__builtin_expect(addr == 0x006badf0u || addr == 0x00571896u || addr == 0x0040156eu, 0)) {
#ifdef __PS4__
        extern int hal_ps4_widescreen_enabled(void);
        int want_wide = hal_ps4_widescreen_enabled();
#else
        int want_wide = (getenv("ST_NO_WIDESCREEN") == NULL);
#endif
        if (addr == 0x00571896u) {
            mem_w8(cpu, 0x00807d18u, want_wide ? 2u : 0u);
            if (want_wide) mem_w32(cpu, 0x00807f64u, 658u);
        } else if (addr == 0x0040156eu) {
            uint32_t ret_va = mem_r32(cpu, cpu->esp);
            mem_w8(cpu, 0x00807d18u, want_wide ? 2u : 0u);
            if (want_wide) mem_w32(cpu, 0x00807f64u, 658u);
            if (ret_va == 0x005718d2u) {
                mem_w32(cpu, cpu->esp + 4u, want_wide ? 2u : 0u);
            }
        } else if (addr == 0x006badf0u && want_wide) {
            uint32_t w1 = mem_r32(cpu, cpu->esp + 12u);
            uint32_t h1 = mem_r32(cpu, cpu->esp + 16u);
            if (w1 == 1280u && h1 == 1024u) {
                mem_w32(cpu, cpu->esp + 16u, 720u);
                if (mem_r32(cpu, cpu->esp + 28u) == 1024u) {
                    mem_w32(cpu, cpu->esp + 28u, 720u);
                }
                if (mem_r32(cpu, 0x00807100u) == 1280u && mem_r32(cpu, 0x00807104u) == 1024u) {
                    mem_w32(cpu, 0x00807104u, 720u);
                }
                mem_w32(cpu, 0x00807f64u, 658u);
                fprintf(stderr, "[st-widescreen] Mode 2 (1280x1024) -> True 16:9 (1280x720)\n");
#ifdef __PS4__
                {
                    extern void ps4_trace(const char *msg);
                    ps4_trace("[st-widescreen] Mode 2 (1280x1024) -> True 16:9 (1280x720)");
                }
#endif
            }
        }
    }

    if (__builtin_expect(addr < 0x01000000u && g_trace_calls == 0 && cpu->esp >= 0x01000000u, 1)) {
        cpu->call_count++;
        uint32_t h = (addr ^ (addr >> 13)) & 0xFFFFu;
        const RecompDispatchEntry *entry = __atomic_load_n(&g_disp_cache[h], __ATOMIC_RELAXED);
        if (__builtin_expect(entry && entry->addr == addr, 1)) {
            entry->fn(cpu);
            return;
        }
    }
    if (cpu->esp < 0x01000000u) {
        fprintf(stderr, "[recomp] BAD ESP 0x%08x (ebp=0x%08x ret=0x%08x) entering 0x%08x (call #%llu)\n",
                cpu->esp, cpu->ebp, mem_r32(cpu, cpu->esp), addr, (unsigned long long)cpu->call_count);
        recomp_dump_call_ring();
        cpu->halted = 1;
        return;
    }
    if (g_trace_calls < 0) g_trace_calls = getenv("RECOMP_TRACE") != NULL;
    cpu->call_count++;
    g_call_ring[g_call_ring_pos++ & 15u] = addr;
    if (g_trace_calls) {
        fprintf(stderr, "[call #%llu] 0x%08x (esp=0x%08x, ret=0x%08x)\n",
                (unsigned long long)cpu->call_count, addr, cpu->esp,
                cpu->esp < cpu->mem_size - 4u ? mem_r32(cpu, cpu->esp) : 0u);
    }

    /* SC2.exe MSVC8 pre_c_init (CLR managed-PE check -> returns 0 for native PE) */
    if (addr == 0x010412d1u) {
        cpu->eax = 0u;
        cpu->esp += 4u;
        return;
    }

    /* Win32 IAT trampoline */
    if (addr >= RECOMP_IAT_TRAMPOLINE_BASE && addr < RECOMP_COM_TRAMPOLINE_BASE) {
        uint32_t idx = (addr - RECOMP_IAT_TRAMPOLINE_BASE) >> 2;
        recomp_win32_dispatch(cpu, idx);
        return;
    }

    /* Dummy Battle.net COM object vtable (0xF20F0000..0xF20F0100) for offline mode */
    if (addr >= 0xF20F0000u && addr < 0xF20F0100u) {
        uint32_t slot = (addr - 0xF20F0000u) >> 2;
        if (slot == 0u || slot == 2u) {
            cpu->eax = 0u;
            cpu->esp += 16u; /* ret + 3 stack args */
            return;
        }
        if (slot == 3u) {
            /* GetProperty(out_var, name, nargs, def_var) -> return out_var (type=0) */
            uint32_t out_var = mem_r32(cpu, cpu->esp + 4u);
            if (out_var && out_var + 16u <= cpu->mem_size) memset(cpu->mem + out_var, 0, 16u);
            cpu->eax = out_var;
            cpu->esp += 20u; /* ret + 4 stack args (thiscall) */
            return;
        }
        if (slot == 5u) {
            cpu->eax = 0u;
            cpu->esp += 16u; /* ret + 3 stack args (fn_00bc2000 tail-call from fn_00bc5800) */
            return;
        }
        fprintf(stderr, "[bnet-dummy] unhandled slot=%u (off=0x%x) ret=0x%08x\n",
                slot, slot * 4u, mem_r32(cpu, cpu->esp));
        cpu->eax = 0u;
        cpu->esp += 4u;
        return;
    }

    /* COM vtable trampoline (SC2 D3D9 COM objects live in 0xF2000000..0xF2100000) */
    if (addr >= 0xF2000000u && addr < 0xF2100000u) {
        extern void sc2_set_active_cpu(RecompCpu *cpu);
        extern int  sc2_com_call(RecompCpu *cpu, uint32_t va);
        sc2_set_active_cpu(cpu);
        if (sc2_com_call(cpu, addr)) return;
    }
    if (addr >= RECOMP_COM_TRAMPOLINE_BASE && addr < RECOMP_RETURN_SENTINEL) {
        uint32_t idx = (addr - RECOMP_COM_TRAMPOLINE_BASE) >> 2;
        recomp_com_dispatch(cpu, idx);
        return;
    }

    /* Offline mode: Battle.net.dll is absent from the 2010 retail DVD, so skip the
     * Battle.net client/patch-check subsystem init (0x00803040) so SC2 boots straight into rendering. */
    if (addr == 0x00803040u) {
        fprintf(stderr, "[sc2] Offline bypass: Battle.net subsystem init 0x00803040 -> real EventDispatcher + dummy client\n");
        uint32_t vtbl = recomp_heap_alloc(cpu, 256u, 1);
        for (uint32_t s = 0; s < 64u; ++s) mem_w32(cpu, vtbl + s * 4u, 0xF20F0000u + s * 4u);
        uint32_t client_obj = recomp_heap_alloc(cpu, 256u, 1);
        mem_w32(cpu, client_obj, vtbl);
        mem_w32(cpu, 0x01b9d4a0u, client_obj);
        /* Construct the real SC2 Battle.net EventDispatcher (0x100 bytes via 0x00bc3ba0) */
        uint32_t disp_obj = recomp_heap_alloc(cpu, 0x100u, 1);
        uint32_t saved_ecx = cpu->ecx;
        cpu->ecx = disp_obj;
        push32(cpu, RECOMP_RETURN_SENTINEL);
        recomp_call(cpu, 0x00bc3ba0u);
        cpu->ecx = saved_ecx;
        mem_w32(cpu, disp_obj + 0xf4u, client_obj);
        mem_w32(cpu, disp_obj + 0xf8u, client_obj);
        mem_w32(cpu, 0x01b9d49cu, disp_obj);
        cpu->eax = 0u;
        cpu->esp += 4u;
        return;
    }
    if (addr == 0x00bc3130u) {
        cpu->eax = 0u;
        cpu->esp += 4u;
        return;
    }
    if (addr == 0x00b171c0u) {
        /* Offline license check (BattlenetAPI_LoadOfflineLicenses): return 1 (licensed) */
        cpu->eax = 1u;
        cpu->esp += 4u;
        return;
    }

/* Serialize SC2's internal dlmalloc (whose xchg spinlock was lifted non-atomically)
     * with a real recursive pthread mutex so worker threads can never corrupt the heap. */
    if (addr == 0x009b9f20u || addr == 0x009ba140u || addr == 0x009ba3d0u ||
        addr == 0x009ba8e0u || addr == 0x009bab20u) {
        static pthread_mutex_t s_dlm_mtx;
        static int s_dlm_inited = 0;
        static RecompFn s_dlm_fn[5];
        static const uint32_t s_dlm_addr[5] = {
            0x009b9f20u, 0x009ba140u, 0x009ba3d0u, 0x009ba8e0u, 0x009bab20u
        };
        if (!s_dlm_inited) {
            pthread_mutex_lock(&g_heap_mtx);
            if (!s_dlm_inited) {
                pthread_mutex_init(&s_dlm_mtx, NULL);
                for (int k = 0; k < 5; ++k) {
                    size_t lo = 0, hi = g_recomp_dispatch_count;
                    while (lo < hi) {
                        size_t mid = lo + ((hi - lo) >> 1);
                        uint32_t ma = g_recomp_dispatch_table[mid].addr;
                        if (ma == s_dlm_addr[k]) { s_dlm_fn[k] = g_recomp_dispatch_table[mid].fn; break; }
                        if (ma < s_dlm_addr[k]) lo = mid + 1; else hi = mid;
                    }
                }
                s_dlm_inited = 1;
            }
            pthread_mutex_unlock(&g_heap_mtx);
        }
        int idx = (addr == 0x009b9f20u) ? 0 :
                  (addr == 0x009ba140u) ? 1 :
                  (addr == 0x009ba3d0u) ? 2 :
                  (addr == 0x009ba8e0u) ? 3 : 4;
        if (s_dlm_fn[idx]) {
            pthread_mutex_lock(&s_dlm_mtx);
            s_dlm_fn[idx](cpu);
            pthread_mutex_unlock(&s_dlm_mtx);
            return;
        }
    }

    /* O(1) direct-mapped dispatch cache (avoids 15-step binary search on hot vtable calls) */
    uint32_t h = (addr ^ (addr >> 13)) & 0xFFFFu;
    const RecompDispatchEntry *entry = __atomic_load_n(&g_disp_cache[h], __ATOMIC_RELAXED);
    if (entry && entry->addr == addr) {
        call_lifted(cpu, addr, entry->fn);
        return;
    }

    /* Binary search in generated dispatch table */
    size_t lo = 0, hi = g_recomp_dispatch_count;
    while (lo < hi) {
        size_t mid = lo + ((hi - lo) >> 1);
        uint32_t mid_addr = g_recomp_dispatch_table[mid].addr;
        if (mid_addr == addr) {
            entry = &g_recomp_dispatch_table[mid];
            __atomic_store_n(&g_disp_cache[h], entry, __ATOMIC_RELAXED);
            call_lifted(cpu, addr, entry->fn);
            return;
        }
        if (mid_addr < addr) lo = mid + 1;
        else hi = mid;
    }

    fprintf(stderr, "[recomp] UNKNOWN CALL TARGET 0x%08x (esp=0x%08x, ret=0x%08x, eax=%08x ecx=%08x edx=%08x ebx=%08x esi=%08x edi=%08x ebp=%08x) recent:",
            addr, cpu->esp, mem_r32(cpu, cpu->esp),
            cpu->eax, cpu->ecx, cpu->edx, cpu->ebx, cpu->esi, cpu->edi, cpu->ebp);
    for (uint32_t k = 8; k > 0; --k) {
        fprintf(stderr, " 0x%08x", g_call_ring[(g_call_ring_pos - k) & 15u]);
    }
    fprintf(stderr, "\n");
#ifdef __PS4__
    {
        extern void ps4_trace(const char *msg);
        char um[384];
        int off = snprintf(um, sizeof(um),
            "[UNKNOWN CALL] 0x%08x esp=0x%08x ret=0x%08x recent:",
            addr, cpu->esp, (cpu->esp + 4u <= cpu->mem_size) ? mem_r32(cpu, cpu->esp) : 0u);
        for (uint32_t k = 8; k > 0 && off < (int)sizeof(um) - 16; --k) {
            off += snprintf(um + off, sizeof(um) - (size_t)off, " 0x%08x", g_call_ring[(g_call_ring_pos - k) & 15u]);
        }
        ps4_trace(um);
    }
#endif
    cpu->halted = 1;
    cpu->exit_code = 2;
}

void recomp_format_call_ring(char *buf, size_t cap) {
    int off = snprintf(buf, cap, "fn=0x%08x recent:", g_last_lifted_va);
    for (uint32_t k = 8; k > 0 && off > 0 && (size_t)off + 12 < cap; --k) {
        off += snprintf(buf + off, cap - (size_t)off, " 0x%08x", g_call_ring[(g_call_ring_pos - k) & 15u]);
    }
}

/* Native setjmp/longjmp bridge for MSVC6 _setjmp3 / longjmp C++ exception handling */
#define MAX_RECOMP_JMP_SLOTS 256
static RecompJmpSlot g_jmp_slots[MAX_RECOMP_JMP_SLOTS];
static uint32_t g_jmp_next_evict = 0;

RecompJmpSlot *recomp_setjmp_alloc(RecompCpu *cpu, uint32_t jb_va, uint32_t ret_va) {
    RecompJmpSlot *slot = NULL;
    for (int i = 0; i < MAX_RECOMP_JMP_SLOTS; ++i) {
        if (g_jmp_slots[i].active && g_jmp_slots[i].jb_va == jb_va) {
            slot = &g_jmp_slots[i];
            break;
        }
    }
    if (!slot) {
        for (int i = 0; i < MAX_RECOMP_JMP_SLOTS; ++i) {
            if (!g_jmp_slots[i].active) {
                slot = &g_jmp_slots[i];
                break;
            }
        }
    }
    if (!slot) {
        slot = &g_jmp_slots[g_jmp_next_evict++ % MAX_RECOMP_JMP_SLOTS];
    }
    slot->jb_va = jb_va;
    slot->ret_va = ret_va;
    slot->ebp = cpu->ebp;
    slot->esp = cpu->esp;
    slot->ebx = cpu->ebx;
    slot->esi = cpu->esi;
    slot->edi = cpu->edi;
    slot->fs0 = cpu->fs0;
    slot->ret_val = 1u;
    slot->active = 1;
    if (jb_va && jb_va + 32u <= cpu->mem_size) {
        mem_w32(cpu, jb_va + 0x00u, cpu->ebp);
        mem_w32(cpu, jb_va + 0x04u, cpu->ebx);
        mem_w32(cpu, jb_va + 0x08u, cpu->edi);
        mem_w32(cpu, jb_va + 0x0Cu, cpu->esi);
        mem_w32(cpu, jb_va + 0x10u, cpu->esp);
        mem_w32(cpu, jb_va + 0x14u, ret_va);
        mem_w32(cpu, jb_va + 0x18u, cpu->fs0);
    }
    return slot;
}

void recomp_longjmp_exec(RecompCpu *cpu) {
    uint32_t jb_va = mem_r32(cpu, cpu->esp + 4u);
    uint32_t val   = mem_r32(cpu, cpu->esp + 8u);
    if (val == 0u) val = 1u;
    for (int i = 0; i < MAX_RECOMP_JMP_SLOTS; ++i) {
        if (g_jmp_slots[i].active && g_jmp_slots[i].jb_va == jb_va) {
            g_jmp_slots[i].ret_val = val;
            longjmp(g_jmp_slots[i].env, 1);
        }
    }
    fprintf(stderr, "[recomp] longjmp target jmp_buf=0x%08x not found!\n", jb_va);
    cpu->halted = 1;
    cpu->exit_code = 4;
}
