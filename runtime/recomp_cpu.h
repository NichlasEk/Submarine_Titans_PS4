#ifndef RECOMP_CPU_H
#define RECOMP_CPU_H

#include <math.h>
#include <setjmp.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EFLAGS_CF 0x0001u
#define EFLAGS_PF 0x0004u
#define EFLAGS_AF 0x0010u
#define EFLAGS_ZF 0x0040u
#define EFLAGS_SF 0x0080u
#define EFLAGS_DF 0x0400u
#define EFLAGS_OF 0x0800u

/* Special trampoline address ranges inside the 32-bit virtual space */
#define RECOMP_IAT_TRAMPOLINE_BASE 0xF0000000u
#define RECOMP_COM_TRAMPOLINE_BASE 0xF1000000u
#define RECOMP_RETURN_SENTINEL     0xFFFFFFFCu

typedef union RecompXmm {
    float    f[4];
    double   d[2];
    uint32_t u32[4];
    int32_t  i32[4];
    uint64_t u64[2];
    uint16_t u16[8];
    int16_t  i16[8];
    uint8_t  u8[16];
    int8_t   i8[16];
} RecompXmm;

typedef union RecompMm {
    uint64_t u64;
    uint32_t u32[2];
    int32_t  i32[2];
    uint16_t u16[4];
    int16_t  i16[4];
    uint8_t  u8[8];
    int8_t   i8[8];
} RecompMm;

typedef struct RecompCpu {
    uint32_t eax, ecx, edx, ebx;
    uint32_t esp, ebp, esi, edi;
    uint32_t eflags;

    /* x87 FPU state */
    double   st[8];
    int      fp_top;   /* 0..7 */
    uint16_t fp_cw;
    uint16_t fp_sw;

    /* SSE / MMX state */
    RecompXmm xmm[8];
    RecompMm  mm[8];
    uint32_t  mxcsr;

    /* Minimal TEB/SEH slot for fs:[0] */
    uint32_t fs0;
    uint32_t fs_teb;

    /* Flat 32-bit virtual memory arena */
    uint8_t *mem;
    uint32_t mem_size;

    /* Simple bump/free-list heap inside mem */
    uint32_t heap_cursor;

    /* Execution status */
    int      halted;
    uint32_t exit_code;
    uint64_t call_count;
} RecompCpu;

typedef void (*RecompFn)(RecompCpu *cpu);

typedef struct RecompDispatchEntry {
    uint32_t addr;
    RecompFn fn;
} RecompDispatchEntry;

/* Runtime dispatch & loader API */
void recomp_call(RecompCpu *cpu, uint32_t addr);
void recomp_unimplemented(RecompCpu *cpu, uint32_t pc, const char *detail);
int  recomp_load_pe(RecompCpu *cpu, const char *exe_path, uint32_t *out_entry);
int  recomp_load_pe_ex(RecompCpu *cpu, const char *exe_path, uint32_t override_base, uint32_t *out_entry);
uint32_t recomp_find_module_export(const char *dll, const char *name_or_ord);
uint32_t recomp_find_export_by_base(uint32_t base, const char *name_or_ord);
uint32_t recomp_find_module_base(const char *dll);
uint32_t recomp_heap_alloc(RecompCpu *cpu, uint32_t size, int zero_init);
void     recomp_heap_free(RecompCpu *cpu, uint32_t addr);
uint32_t recomp_heap_size(const RecompCpu *cpu, uint32_t addr);
void recomp_win32_dispatch(RecompCpu *cpu, uint32_t import_index);
void recomp_com_dispatch(RecompCpu *cpu, uint32_t com_index);

/* Generated table provided by the recompiled binary */
extern const RecompDispatchEntry g_recomp_dispatch_table[];
extern const size_t g_recomp_dispatch_count;

/* --------------------------------------------------------------------------
 * Sub-register helpers
 * -------------------------------------------------------------------------- */
static inline uint8_t  r8_lo(uint32_t r) { return (uint8_t)(r & 0xFFu); }
static inline uint8_t  r8_hi(uint32_t r) { return (uint8_t)((r >> 8) & 0xFFu); }
static inline uint16_t r16(uint32_t r)   { return (uint16_t)(r & 0xFFFFu); }

static inline void w8_lo(uint32_t *r, uint8_t v)  { *r = (*r & 0xFFFFFF00u) | (uint32_t)v; }
static inline void w8_hi(uint32_t *r, uint8_t v)  { *r = (*r & 0xFFFF00FFu) | ((uint32_t)v << 8); }
static inline void w16(uint32_t *r, uint16_t v)   { *r = (*r & 0xFFFF0000u) | (uint32_t)v; }

/* --------------------------------------------------------------------------
 * Flat memory access helpers (little-endian, unaligned-safe via memcpy)
 * -------------------------------------------------------------------------- */
#ifdef __PS4__
/* x86-64 Jaguar supports unaligned loads/stores natively; volatile prevents cross-thread hoisting/UB */
static inline uint8_t mem_r8(const RecompCpu *cpu, uint32_t addr) {
    return *(const volatile uint8_t *)(cpu->mem + addr);
}
static inline uint16_t mem_r16(const RecompCpu *cpu, uint32_t addr) {
    return *(const volatile uint16_t *)(cpu->mem + addr);
}
static inline uint32_t mem_r32(const RecompCpu *cpu, uint32_t addr) {
    return *(const volatile uint32_t *)(cpu->mem + addr);
}
static inline uint64_t mem_r64(const RecompCpu *cpu, uint32_t addr) {
    return *(const volatile uint64_t *)(cpu->mem + addr);
}
static inline float mem_rf32(const RecompCpu *cpu, uint32_t addr) {
    return *(const volatile float *)(cpu->mem + addr);
}
static inline double mem_rf64(const RecompCpu *cpu, uint32_t addr) {
    return *(const volatile double *)(cpu->mem + addr);
}

static inline void mem_w8(RecompCpu *cpu, uint32_t addr, uint8_t v) {
    *(volatile uint8_t *)(cpu->mem + addr) = v;
}
static inline void mem_w16(RecompCpu *cpu, uint32_t addr, uint16_t v) {
    *(volatile uint16_t *)(cpu->mem + addr) = v;
}
static inline void mem_w32(RecompCpu *cpu, uint32_t addr, uint32_t v) {
    *(volatile uint32_t *)(cpu->mem + addr) = v;
}
static inline void mem_w64(RecompCpu *cpu, uint32_t addr, uint64_t v) {
    *(volatile uint64_t *)(cpu->mem + addr) = v;
}
static inline void mem_wf32(RecompCpu *cpu, uint32_t addr, float v) {
    *(volatile float *)(cpu->mem + addr) = v;
}
static inline void mem_wf64(RecompCpu *cpu, uint32_t addr, double v) {
    *(volatile double *)(cpu->mem + addr) = v;
}
#else
static inline uint8_t mem_r8(const RecompCpu *cpu, uint32_t addr) {
    return cpu->mem[addr];
}
static inline uint16_t mem_r16(const RecompCpu *cpu, uint32_t addr) {
    uint16_t v;
    memcpy(&v, cpu->mem + addr, 2);
    return v;
}
static inline uint32_t mem_r32(const RecompCpu *cpu, uint32_t addr) {
    uint32_t v;
    memcpy(&v, cpu->mem + addr, 4);
    return v;
}
static inline uint64_t mem_r64(const RecompCpu *cpu, uint32_t addr) {
    uint64_t v;
    memcpy(&v, cpu->mem + addr, 8);
    return v;
}
static inline float mem_rf32(const RecompCpu *cpu, uint32_t addr) {
    float v;
    memcpy(&v, cpu->mem + addr, 4);
    return v;
}
static inline double mem_rf64(const RecompCpu *cpu, uint32_t addr) {
    double v;
    memcpy(&v, cpu->mem + addr, 8);
    return v;
}

static inline void mem_w8(RecompCpu *cpu, uint32_t addr, uint8_t v) {
    cpu->mem[addr] = v;
}
static inline void mem_w16(RecompCpu *cpu, uint32_t addr, uint16_t v) {
    memcpy(cpu->mem + addr, &v, 2);
}
static inline void mem_w32(RecompCpu *cpu, uint32_t addr, uint32_t v) {
    memcpy(cpu->mem + addr, &v, 4);
}
static inline void mem_w64(RecompCpu *cpu, uint32_t addr, uint64_t v) {
    memcpy(cpu->mem + addr, &v, 8);
}
static inline void mem_wf32(RecompCpu *cpu, uint32_t addr, float v) {
    memcpy(cpu->mem + addr, &v, 4);
}
static inline void mem_wf64(RecompCpu *cpu, uint32_t addr, double v) {
    memcpy(cpu->mem + addr, &v, 8);
}
#endif

/* Stack helpers */
static inline void push32(RecompCpu *cpu, uint32_t v) {
    cpu->esp -= 4u;
    mem_w32(cpu, cpu->esp, v);
}
static inline uint32_t pop32(RecompCpu *cpu) {
    uint32_t v = mem_r32(cpu, cpu->esp);
    cpu->esp += 4u;
    return v;
}
static inline void push16(RecompCpu *cpu, uint16_t v) {
    cpu->esp -= 2u;
    mem_w16(cpu, cpu->esp, v);
}
static inline uint16_t pop16(RecompCpu *cpu) {
    uint16_t v = mem_r16(cpu, cpu->esp);
    cpu->esp += 2u;
    return v;
}

/* --------------------------------------------------------------------------
 * EFLAGS helpers
 * -------------------------------------------------------------------------- */
static inline uint32_t parity8(uint8_t v) {
    v ^= (uint8_t)(v >> 4);
    v ^= (uint8_t)(v >> 2);
    v ^= (uint8_t)(v >> 1);
    return ((~v) & 1u) ? EFLAGS_PF : 0u;
}

static inline void set_flags_logic8(RecompCpu *cpu, uint8_t res) {
    uint32_t f = cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF | EFLAGS_SF | EFLAGS_ZF | EFLAGS_PF | EFLAGS_AF);
    if (res == 0) f |= EFLAGS_ZF;
    if (res & 0x80u) f |= EFLAGS_SF;
    f |= parity8(res);
    cpu->eflags = f;
}
static inline void set_flags_logic16(RecompCpu *cpu, uint16_t res) {
    uint32_t f = cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF | EFLAGS_SF | EFLAGS_ZF | EFLAGS_PF | EFLAGS_AF);
    if (res == 0) f |= EFLAGS_ZF;
    if (res & 0x8000u) f |= EFLAGS_SF;
    f |= parity8((uint8_t)res);
    cpu->eflags = f;
}
static inline void set_flags_logic32(RecompCpu *cpu, uint32_t res) {
    uint32_t f = cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF | EFLAGS_SF | EFLAGS_ZF | EFLAGS_PF | EFLAGS_AF);
    if (res == 0) f |= EFLAGS_ZF;
    if (res & 0x80000000u) f |= EFLAGS_SF;
    f |= parity8((uint8_t)res);
    cpu->eflags = f;
}

static inline uint8_t op_add8(RecompCpu *cpu, uint8_t a, uint8_t b, uint8_t cin) {
    uint16_t r = (uint16_t)a + (uint16_t)b + (uint16_t)cin;
    uint8_t res = (uint8_t)r;
    uint32_t f = cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF | EFLAGS_SF | EFLAGS_ZF | EFLAGS_PF | EFLAGS_AF);
    if (r > 0xFFu) f |= EFLAGS_CF;
    if (((~(a ^ b)) & (a ^ res)) & 0x80u) f |= EFLAGS_OF;
    if (((a ^ b ^ res) & 0x10u)) f |= EFLAGS_AF;
    if (res == 0) f |= EFLAGS_ZF;
    if (res & 0x80u) f |= EFLAGS_SF;
    f |= parity8(res);
    cpu->eflags = f;
    return res;
}
static inline uint16_t op_add16(RecompCpu *cpu, uint16_t a, uint16_t b, uint16_t cin) {
    uint32_t r = (uint32_t)a + (uint32_t)b + (uint32_t)cin;
    uint16_t res = (uint16_t)r;
    uint32_t f = cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF | EFLAGS_SF | EFLAGS_ZF | EFLAGS_PF | EFLAGS_AF);
    if (r > 0xFFFFu) f |= EFLAGS_CF;
    if (((~(a ^ b)) & (a ^ res)) & 0x8000u) f |= EFLAGS_OF;
    if (((a ^ b ^ res) & 0x10u)) f |= EFLAGS_AF;
    if (res == 0) f |= EFLAGS_ZF;
    if (res & 0x8000u) f |= EFLAGS_SF;
    f |= parity8((uint8_t)res);
    cpu->eflags = f;
    return res;
}
static inline uint32_t op_add32(RecompCpu *cpu, uint32_t a, uint32_t b, uint32_t cin) {
    uint64_t r = (uint64_t)a + (uint64_t)b + (uint64_t)cin;
    uint32_t res = (uint32_t)r;
    uint32_t f = cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF | EFLAGS_SF | EFLAGS_ZF | EFLAGS_PF | EFLAGS_AF);
    if (r > 0xFFFFFFFFull) f |= EFLAGS_CF;
    if (((~(a ^ b)) & (a ^ res)) & 0x80000000u) f |= EFLAGS_OF;
    if (((a ^ b ^ res) & 0x10u)) f |= EFLAGS_AF;
    if (res == 0) f |= EFLAGS_ZF;
    if (res & 0x80000000u) f |= EFLAGS_SF;
    f |= parity8((uint8_t)res);
    cpu->eflags = f;
    return res;
}

static inline uint8_t op_sub8(RecompCpu *cpu, uint8_t a, uint8_t b, uint8_t bin) {
    uint16_t r = (uint16_t)a - (uint16_t)b - (uint16_t)bin;
    uint8_t res = (uint8_t)r;
    uint32_t f = cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF | EFLAGS_SF | EFLAGS_ZF | EFLAGS_PF | EFLAGS_AF);
    if ((uint16_t)a < (uint16_t)b + (uint16_t)bin) f |= EFLAGS_CF;
    if (((a ^ b) & (a ^ res)) & 0x80u) f |= EFLAGS_OF;
    if (((a ^ b ^ res) & 0x10u)) f |= EFLAGS_AF;
    if (res == 0) f |= EFLAGS_ZF;
    if (res & 0x80u) f |= EFLAGS_SF;
    f |= parity8(res);
    cpu->eflags = f;
    return res;
}
static inline uint16_t op_sub16(RecompCpu *cpu, uint16_t a, uint16_t b, uint16_t bin) {
    uint32_t r = (uint32_t)a - (uint32_t)b - (uint32_t)bin;
    uint16_t res = (uint16_t)r;
    uint32_t f = cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF | EFLAGS_SF | EFLAGS_ZF | EFLAGS_PF | EFLAGS_AF);
    if ((uint32_t)a < (uint32_t)b + (uint32_t)bin) f |= EFLAGS_CF;
    if (((a ^ b) & (a ^ res)) & 0x8000u) f |= EFLAGS_OF;
    if (((a ^ b ^ res) & 0x10u)) f |= EFLAGS_AF;
    if (res == 0) f |= EFLAGS_ZF;
    if (res & 0x8000u) f |= EFLAGS_SF;
    f |= parity8((uint8_t)res);
    cpu->eflags = f;
    return res;
}
static inline uint32_t op_sub32(RecompCpu *cpu, uint32_t a, uint32_t b, uint32_t bin) {
    uint64_t r = (uint64_t)a - (uint64_t)b - (uint64_t)bin;
    uint32_t res = (uint32_t)r;
    uint32_t f = cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF | EFLAGS_SF | EFLAGS_ZF | EFLAGS_PF | EFLAGS_AF);
    if ((uint64_t)a < (uint64_t)b + (uint64_t)bin) f |= EFLAGS_CF;
    if (((a ^ b) & (a ^ res)) & 0x80000000u) f |= EFLAGS_OF;
    if (((a ^ b ^ res) & 0x10u)) f |= EFLAGS_AF;
    if (res == 0) f |= EFLAGS_ZF;
    if (res & 0x80000000u) f |= EFLAGS_SF;
    f |= parity8((uint8_t)res);
    cpu->eflags = f;
    return res;
}

/* INC / DEC preserve CF */
static inline uint8_t op_inc8(RecompCpu *cpu, uint8_t a) {
    uint32_t cf = cpu->eflags & EFLAGS_CF;
    uint8_t r = op_add8(cpu, a, 1u, 0u);
    cpu->eflags = (cpu->eflags & ~EFLAGS_CF) | cf;
    return r;
}
static inline uint16_t op_inc16(RecompCpu *cpu, uint16_t a) {
    uint32_t cf = cpu->eflags & EFLAGS_CF;
    uint16_t r = op_add16(cpu, a, 1u, 0u);
    cpu->eflags = (cpu->eflags & ~EFLAGS_CF) | cf;
    return r;
}
static inline uint32_t op_inc32(RecompCpu *cpu, uint32_t a) {
    uint32_t cf = cpu->eflags & EFLAGS_CF;
    uint32_t r = op_add32(cpu, a, 1u, 0u);
    cpu->eflags = (cpu->eflags & ~EFLAGS_CF) | cf;
    return r;
}
static inline uint8_t op_dec8(RecompCpu *cpu, uint8_t a) {
    uint32_t cf = cpu->eflags & EFLAGS_CF;
    uint8_t r = op_sub8(cpu, a, 1u, 0u);
    cpu->eflags = (cpu->eflags & ~EFLAGS_CF) | cf;
    return r;
}
static inline uint16_t op_dec16(RecompCpu *cpu, uint16_t a) {
    uint32_t cf = cpu->eflags & EFLAGS_CF;
    uint16_t r = op_sub16(cpu, a, 1u, 0u);
    cpu->eflags = (cpu->eflags & ~EFLAGS_CF) | cf;
    return r;
}
static inline uint32_t op_dec32(RecompCpu *cpu, uint32_t a) {
    uint32_t cf = cpu->eflags & EFLAGS_CF;
    uint32_t r = op_sub32(cpu, a, 1u, 0u);
    cpu->eflags = (cpu->eflags & ~EFLAGS_CF) | cf;
    return r;
}

/* Shift / rotate helpers */
static inline uint32_t op_shl32(RecompCpu *cpu, uint32_t v, uint8_t cnt) {
    cnt &= 31u;
    if (cnt == 0) return v;
    uint32_t res = v << cnt;
    uint32_t cf = (v >> (32u - cnt)) & 1u;
    uint32_t f = cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF | EFLAGS_SF | EFLAGS_ZF | EFLAGS_PF);
    if (cf) f |= EFLAGS_CF;
    if (cnt == 1u && (((res >> 31) ^ cf) & 1u)) f |= EFLAGS_OF;
    if (res == 0) f |= EFLAGS_ZF;
    if (res & 0x80000000u) f |= EFLAGS_SF;
    f |= parity8((uint8_t)res);
    cpu->eflags = f;
    return res;
}
static inline uint16_t op_shl16(RecompCpu *cpu, uint16_t v, uint8_t cnt) {
    cnt &= 31u;
    if (cnt == 0) return v;
    uint16_t res = (cnt < 16u) ? (uint16_t)(v << cnt) : 0u;
    uint32_t cf = (cnt <= 16u) ? ((v >> (16u - cnt)) & 1u) : 0u;
    uint32_t f = cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF | EFLAGS_SF | EFLAGS_ZF | EFLAGS_PF);
    if (cf) f |= EFLAGS_CF;
    if (cnt == 1u && (((res >> 15) ^ cf) & 1u)) f |= EFLAGS_OF;
    if (res == 0) f |= EFLAGS_ZF;
    if (res & 0x8000u) f |= EFLAGS_SF;
    f |= parity8((uint8_t)res);
    cpu->eflags = f;
    return res;
}
static inline uint8_t op_shl8(RecompCpu *cpu, uint8_t v, uint8_t cnt) {
    cnt &= 31u;
    if (cnt == 0) return v;
    uint8_t res = (cnt < 8u) ? (uint8_t)(v << cnt) : 0u;
    uint32_t cf = (cnt <= 8u) ? ((v >> (8u - cnt)) & 1u) : 0u;
    uint32_t f = cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF | EFLAGS_SF | EFLAGS_ZF | EFLAGS_PF);
    if (cf) f |= EFLAGS_CF;
    if (cnt == 1u && (((res >> 7) ^ cf) & 1u)) f |= EFLAGS_OF;
    if (res == 0) f |= EFLAGS_ZF;
    if (res & 0x80u) f |= EFLAGS_SF;
    f |= parity8(res);
    cpu->eflags = f;
    return res;
}

static inline uint32_t op_shr32(RecompCpu *cpu, uint32_t v, uint8_t cnt) {
    cnt &= 31u;
    if (cnt == 0) return v;
    uint32_t res = v >> cnt;
    uint32_t cf = (v >> (cnt - 1u)) & 1u;
    uint32_t f = cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF | EFLAGS_SF | EFLAGS_ZF | EFLAGS_PF);
    if (cf) f |= EFLAGS_CF;
    if (cnt == 1u && (v & 0x80000000u)) f |= EFLAGS_OF;
    if (res == 0) f |= EFLAGS_ZF;
    if (res & 0x80000000u) f |= EFLAGS_SF;
    f |= parity8((uint8_t)res);
    cpu->eflags = f;
    return res;
}
static inline uint16_t op_shr16(RecompCpu *cpu, uint16_t v, uint8_t cnt) {
    cnt &= 31u;
    if (cnt == 0) return v;
    uint16_t res = (cnt < 16u) ? (uint16_t)(v >> cnt) : 0u;
    uint32_t cf = (cnt <= 16u) ? ((v >> (cnt - 1u)) & 1u) : 0u;
    uint32_t f = cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF | EFLAGS_SF | EFLAGS_ZF | EFLAGS_PF);
    if (cf) f |= EFLAGS_CF;
    if (cnt == 1u && (v & 0x8000u)) f |= EFLAGS_OF;
    if (res == 0) f |= EFLAGS_ZF;
    if (res & 0x8000u) f |= EFLAGS_SF;
    f |= parity8((uint8_t)res);
    cpu->eflags = f;
    return res;
}
static inline uint8_t op_shr8(RecompCpu *cpu, uint8_t v, uint8_t cnt) {
    cnt &= 31u;
    if (cnt == 0) return v;
    uint8_t res = (cnt < 8u) ? (uint8_t)(v >> cnt) : 0u;
    uint32_t cf = (cnt <= 8u) ? ((v >> (cnt - 1u)) & 1u) : 0u;
    uint32_t f = cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF | EFLAGS_SF | EFLAGS_ZF | EFLAGS_PF);
    if (cf) f |= EFLAGS_CF;
    if (cnt == 1u && (v & 0x80u)) f |= EFLAGS_OF;
    if (res == 0) f |= EFLAGS_ZF;
    if (res & 0x80u) f |= EFLAGS_SF;
    f |= parity8(res);
    cpu->eflags = f;
    return res;
}

static inline uint32_t op_sar32(RecompCpu *cpu, uint32_t v, uint8_t cnt) {
    cnt &= 31u;
    if (cnt == 0) return v;
    uint32_t res = (uint32_t)((int32_t)v >> cnt);
    uint32_t cf = ((uint32_t)((int32_t)v >> (cnt - 1u))) & 1u;
    uint32_t f = cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF | EFLAGS_SF | EFLAGS_ZF | EFLAGS_PF);
    if (cf) f |= EFLAGS_CF;
    if (res == 0) f |= EFLAGS_ZF;
    if (res & 0x80000000u) f |= EFLAGS_SF;
    f |= parity8((uint8_t)res);
    cpu->eflags = f;
    return res;
}
static inline uint16_t op_sar16(RecompCpu *cpu, uint16_t v, uint8_t cnt) {
    cnt &= 31u;
    if (cnt == 0) return v;
    uint8_t c = cnt > 15u ? 15u : cnt;
    uint16_t res = (uint16_t)((int16_t)v >> c);
    uint32_t cf = (cnt <= 16u) ? (((uint16_t)((int16_t)v >> (cnt - 1u))) & 1u) : ((v >> 15) & 1u);
    uint32_t f = cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF | EFLAGS_SF | EFLAGS_ZF | EFLAGS_PF);
    if (cf) f |= EFLAGS_CF;
    if (res == 0) f |= EFLAGS_ZF;
    if (res & 0x8000u) f |= EFLAGS_SF;
    f |= parity8((uint8_t)res);
    cpu->eflags = f;
    return res;
}
static inline uint8_t op_sar8(RecompCpu *cpu, uint8_t v, uint8_t cnt) {
    cnt &= 31u;
    if (cnt == 0) return v;
    uint8_t c = cnt > 7u ? 7u : cnt;
    uint8_t res = (uint8_t)((int8_t)v >> c);
    uint32_t cf = (cnt <= 8u) ? (((uint8_t)((int8_t)v >> (cnt - 1u))) & 1u) : ((v >> 7) & 1u);
    uint32_t f = cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF | EFLAGS_SF | EFLAGS_ZF | EFLAGS_PF);
    if (cf) f |= EFLAGS_CF;
    if (res == 0) f |= EFLAGS_ZF;
    if (res & 0x80u) f |= EFLAGS_SF;
    f |= parity8(res);
    cpu->eflags = f;
    return res;
}

static inline uint32_t op_rol32(RecompCpu *cpu, uint32_t v, uint8_t cnt) {
    cnt &= 31u;
    if (cnt == 0) return v;
    uint32_t res = (v << cnt) | (v >> (32u - cnt));
    uint32_t cf = res & 1u;
    cpu->eflags = (cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF)) | (cf ? EFLAGS_CF : 0u);
    if (cnt == 1u && (((res >> 31) ^ cf) & 1u)) cpu->eflags |= EFLAGS_OF;
    return res;
}
static inline uint32_t op_ror32(RecompCpu *cpu, uint32_t v, uint8_t cnt) {
    cnt &= 31u;
    if (cnt == 0) return v;
    uint32_t res = (v >> cnt) | (v << (32u - cnt));
    uint32_t cf = (res >> 31) & 1u;
    cpu->eflags = (cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF)) | (cf ? EFLAGS_CF : 0u);
    if (cnt == 1u && (((res >> 31) ^ (res >> 30)) & 1u)) cpu->eflags |= EFLAGS_OF;
    return res;
}
static inline uint8_t op_rol8(RecompCpu *cpu, uint8_t v, uint8_t cnt) {
    cnt &= 7u;
    if (cnt == 0) return v;
    uint8_t res = (uint8_t)((v << cnt) | (v >> (8u - cnt)));
    uint32_t cf = res & 1u;
    cpu->eflags = (cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF)) | (cf ? EFLAGS_CF : 0u);
    if (cnt == 1u && (((res >> 7) ^ cf) & 1u)) cpu->eflags |= EFLAGS_OF;
    return res;
}
static inline uint8_t op_ror8(RecompCpu *cpu, uint8_t v, uint8_t cnt) {
    cnt &= 7u;
    if (cnt == 0) return v;
    uint8_t res = (uint8_t)((v >> cnt) | (v << (8u - cnt)));
    uint32_t cf = (res >> 7) & 1u;
    cpu->eflags = (cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF)) | (cf ? EFLAGS_CF : 0u);
    if (cnt == 1u && (((res >> 7) ^ (res >> 6)) & 1u)) cpu->eflags |= EFLAGS_OF;
    return res;
}

static inline uint32_t op_shld32(RecompCpu *cpu, uint32_t dst, uint32_t src, uint8_t cnt) {
    cnt &= 31u;
    if (cnt == 0) return dst;
    uint32_t res = (dst << cnt) | (src >> (32u - cnt));
    uint32_t cf = (dst >> (32u - cnt)) & 1u;
    uint32_t f = cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF | EFLAGS_SF | EFLAGS_ZF | EFLAGS_PF);
    if (cf) f |= EFLAGS_CF;
    if (cnt == 1u && (((dst ^ res) >> 31) & 1u)) f |= EFLAGS_OF;
    if (res == 0) f |= EFLAGS_ZF;
    if (res & 0x80000000u) f |= EFLAGS_SF;
    f |= parity8((uint8_t)res);
    cpu->eflags = f;
    return res;
}
static inline uint32_t op_shrd32(RecompCpu *cpu, uint32_t dst, uint32_t src, uint8_t cnt) {
    cnt &= 31u;
    if (cnt == 0) return dst;
    uint32_t res = (dst >> cnt) | (src << (32u - cnt));
    uint32_t cf = (dst >> (cnt - 1u)) & 1u;
    uint32_t f = cpu->eflags & ~(EFLAGS_CF | EFLAGS_OF | EFLAGS_SF | EFLAGS_ZF | EFLAGS_PF);
    if (cf) f |= EFLAGS_CF;
    if (cnt == 1u && (((dst ^ res) >> 31) & 1u)) f |= EFLAGS_OF;
    if (res == 0) f |= EFLAGS_ZF;
    if (res & 0x80000000u) f |= EFLAGS_SF;
    f |= parity8((uint8_t)res);
    cpu->eflags = f;
    return res;
}

/* Condition code predicates */
static inline int cc_o(const RecompCpu *c)  { return (c->eflags & EFLAGS_OF) != 0; }
static inline int cc_no(const RecompCpu *c) { return (c->eflags & EFLAGS_OF) == 0; }
static inline int cc_b(const RecompCpu *c)  { return (c->eflags & EFLAGS_CF) != 0; }
static inline int cc_ae(const RecompCpu *c) { return (c->eflags & EFLAGS_CF) == 0; }
static inline int cc_e(const RecompCpu *c)  { return (c->eflags & EFLAGS_ZF) != 0; }
static inline int cc_ne(const RecompCpu *c) { return (c->eflags & EFLAGS_ZF) == 0; }
static inline int cc_be(const RecompCpu *c) { return ((c->eflags & EFLAGS_CF) != 0) || ((c->eflags & EFLAGS_ZF) != 0); }
static inline int cc_a(const RecompCpu *c)  { return ((c->eflags & EFLAGS_CF) == 0) && ((c->eflags & EFLAGS_ZF) == 0); }
static inline int cc_s(const RecompCpu *c)  { return (c->eflags & EFLAGS_SF) != 0; }
static inline int cc_ns(const RecompCpu *c) { return (c->eflags & EFLAGS_SF) == 0; }
static inline int cc_p(const RecompCpu *c)  { return (c->eflags & EFLAGS_PF) != 0; }
static inline int cc_np(const RecompCpu *c) { return (c->eflags & EFLAGS_PF) == 0; }
static inline int cc_l(const RecompCpu *c)  { return ((c->eflags & EFLAGS_SF) != 0) != ((c->eflags & EFLAGS_OF) != 0); }
static inline int cc_ge(const RecompCpu *c) { return ((c->eflags & EFLAGS_SF) != 0) == ((c->eflags & EFLAGS_OF) != 0); }
static inline int cc_le(const RecompCpu *c) { return cc_e(c) || cc_l(c); }
static inline int cc_g(const RecompCpu *c)  { return !cc_e(c) && cc_ge(c); }

/* --------------------------------------------------------------------------
 * x87 FPU helpers
 * -------------------------------------------------------------------------- */
static inline double *fpu_slot(RecompCpu *cpu, int idx) {
    return &cpu->st[(cpu->fp_top + idx) & 7];
}
static inline void fpu_push(RecompCpu *cpu, double v) {
    cpu->fp_top = (cpu->fp_top - 1) & 7;
    cpu->st[cpu->fp_top] = v;
}
static inline double fpu_pop(RecompCpu *cpu) {
    double v = cpu->st[cpu->fp_top];
    cpu->fp_top = (cpu->fp_top + 1) & 7;
    return v;
}
static inline void fpu_cmp(RecompCpu *cpu, double a, double b) {
    /* Clear C3(0x4000), C2(0x0400), C0(0x0100) */
    uint16_t sw = (uint16_t)(cpu->fp_sw & ~(0x4500u));
    if (isnan(a) || isnan(b)) {
        sw |= 0x4500u; /* C3=1, C2=1, C0=1 */
    } else if (a < b) {
        sw |= 0x0100u; /* C0=1 */
    } else if (a == b) {
        sw |= 0x4000u; /* C3=1 */
    }
    cpu->fp_sw = (uint16_t)((sw & ~0x3800u) | ((cpu->fp_top & 7) << 11));
}
static inline uint16_t fpu_get_sw(const RecompCpu *cpu) {
    return (uint16_t)((cpu->fp_sw & ~0x3800u) | ((cpu->fp_top & 7) << 11));
}
static inline double mem_rf80(RecompCpu *cpu, uint32_t addr) {
    uint64_t mant = mem_r64(cpu, addr);
    uint16_t se   = mem_r16(cpu, addr + 8u);
    int sign = (se >> 15) & 1;
    int exp  = (se & 0x7FFFu) - 16383;
    if ((se & 0x7FFFu) == 0 && mant == 0) return sign ? -0.0 : 0.0;
    if ((se & 0x7FFFu) == 0x7FFFu) return (mant & 0x7FFFFFFFFFFFFFFFull) ? NAN : (sign ? -INFINITY : INFINITY);
    double v = ldexp((double)mant, exp - 63);
    return sign ? -v : v;
}
static inline void mem_wf80(RecompCpu *cpu, uint32_t addr, double v) {
    if (v == 0.0) {
        mem_w64(cpu, addr, 0ull);
        mem_w16(cpu, addr + 8u, signbit(v) ? 0x8000u : 0x0000u);
        return;
    }
    int sign = signbit(v) ? 0x8000 : 0;
    double av = fabs(v);
    int exp = 0;
    double frac = frexp(av, &exp);
    uint64_t mant = (uint64_t)(frac * 18446744073709551616.0);
    uint16_t se = (uint16_t)(sign | ((exp - 1 + 16383) & 0x7FFF));
    mem_w64(cpu, addr, mant);
    mem_w16(cpu, addr + 8u, se);
}
static inline void fpu_save_state(RecompCpu *cpu, uint32_t addr) {
    mem_w32(cpu, addr + 0u,  cpu->fp_cw);
    mem_w32(cpu, addr + 4u,  fpu_get_sw(cpu));
    mem_w32(cpu, addr + 8u,  0xFFFFu);
    mem_w32(cpu, addr + 12u, 0u);
    mem_w32(cpu, addr + 16u, 0u);
    mem_w32(cpu, addr + 20u, 0u);
    mem_w32(cpu, addr + 24u, 0u);
    for (int i = 0; i < 8; ++i) {
        mem_wf80(cpu, addr + 28u + (uint32_t)i * 10u, *fpu_slot(cpu, i));
    }
    cpu->fp_cw = 0x037Fu;
    cpu->fp_sw = 0;
    cpu->fp_top = 0;
}
static inline void fpu_restore_state(RecompCpu *cpu, uint32_t addr) {
    cpu->fp_cw = (uint16_t)mem_r32(cpu, addr + 0u);
    uint16_t sw = (uint16_t)mem_r32(cpu, addr + 4u);
    cpu->fp_sw = sw;
    cpu->fp_top = (sw >> 11) & 7;
    for (int i = 0; i < 8; ++i) {
        *fpu_slot(cpu, i) = mem_rf80(cpu, addr + 28u + (uint32_t)i * 10u);
    }
}
static inline void fpu_fxam(RecompCpu *cpu) {
    double v = *fpu_slot(cpu, 0);
    uint16_t sw = (uint16_t)(cpu->fp_sw & ~0x4700u);
    if (signbit(v)) sw |= 0x0200u; /* C1 = sign */
    if (isnan(v)) sw |= 0x0100u;
    else if (isinf(v)) sw |= 0x0500u;
    else if (v == 0.0) sw |= 0x4000u;
    else sw |= 0x0400u; /* normal */
    cpu->fp_sw = (uint16_t)((sw & ~0x3800u) | ((cpu->fp_top & 7) << 11));
}
static inline int64_t fpu_round_int(const RecompCpu *cpu, double v) {
    uint16_t rc = (uint16_t)((cpu->fp_cw >> 10) & 3u);
    switch (rc) {
        case 0: return (int64_t)nearbyint(v); /* nearest even */
        case 1: return (int64_t)floor(v);     /* -inf */
        case 2: return (int64_t)ceil(v);      /* +inf */
        case 3: return (int64_t)trunc(v);     /* toward zero */
    }
    return (int64_t)v;
}

static inline void fpu_cmpi(RecompCpu *cpu, double a, double b) {
    uint32_t f = cpu->eflags & ~(EFLAGS_CF | EFLAGS_PF | EFLAGS_ZF | EFLAGS_OF | EFLAGS_SF | EFLAGS_AF);
    if (isnan(a) || isnan(b)) {
        f |= EFLAGS_ZF | EFLAGS_PF | EFLAGS_CF;
    } else if (a < b) {
        f |= EFLAGS_CF;
    } else if (a == b) {
        f |= EFLAGS_ZF;
    }
    cpu->eflags = f;
}

/* --------------------------------------------------------------------------
 * SSE / SSE2 / MMX helpers
 * -------------------------------------------------------------------------- */
static inline RecompXmm mem_r128(const RecompCpu *cpu, uint32_t addr) {
    RecompXmm v;
    memcpy(&v, cpu->mem + addr, 16);
    return v;
}
static inline void mem_w128(RecompCpu *cpu, uint32_t addr, RecompXmm v) {
    memcpy(cpu->mem + addr, &v, 16);
}
static inline RecompMm mem_rmm(const RecompCpu *cpu, uint32_t addr) {
    RecompMm v;
    memcpy(&v, cpu->mem + addr, 8);
    return v;
}
static inline void mem_wmm(RecompCpu *cpu, uint32_t addr, RecompMm v) {
    memcpy(cpu->mem + addr, &v, 8);
}

static inline void sse_comiss(RecompCpu *cpu, float a, float b) {
    fpu_cmpi(cpu, (double)a, (double)b);
}
static inline void sse_comisd(RecompCpu *cpu, double a, double b) {
    fpu_cmpi(cpu, a, b);
}

static inline uint32_t sse_cmp_f32(float a, float b, uint8_t pred) {
    int r = 0;
    switch (pred & 7u) {
        case 0: r = (a == b); break;
        case 1: r = (a < b); break;
        case 2: r = (a <= b); break;
        case 3: r = (isnan(a) || isnan(b)); break;
        case 4: r = !(a == b); break;
        case 5: r = !(a < b); break;
        case 6: r = !(a <= b); break;
        case 7: r = !(isnan(a) || isnan(b)); break;
    }
    return r ? 0xFFFFFFFFu : 0u;
}

static inline uint64_t sse_cmp_f64(double a, double b, uint8_t pred) {
    int r = 0;
    switch (pred & 7u) {
        case 0: r = (a == b); break;
        case 1: r = (a < b); break;
        case 2: r = (a <= b); break;
        case 3: r = (isnan(a) || isnan(b)); break;
        case 4: r = !(a == b); break;
        case 5: r = !(a < b); break;
        case 6: r = !(a <= b); break;
        case 7: r = !(isnan(a) || isnan(b)); break;
    }
    return r ? 0xFFFFFFFFFFFFFFFFull : 0ull;
}

static inline RecompXmm sse_shufps(RecompXmm a, RecompXmm b, uint8_t imm) {
    RecompXmm r;
    r.u32[0] = a.u32[imm & 3u];
    r.u32[1] = a.u32[(imm >> 2) & 3u];
    r.u32[2] = b.u32[(imm >> 4) & 3u];
    r.u32[3] = b.u32[(imm >> 6) & 3u];
    return r;
}

static inline RecompXmm sse_shufpd(RecompXmm a, RecompXmm b, uint8_t imm) {
    RecompXmm r;
    r.u64[0] = a.u64[imm & 1u];
    r.u64[1] = b.u64[(imm >> 1) & 1u];
    return r;
}

static inline int16_t sat_i16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

static inline uint8_t op_rcr8(RecompCpu *cpu, uint8_t cur, uint32_t cnt) {
    uint32_t c = (cnt & 31u) % 9u;
    if (!c) return cur;
    uint32_t v = (uint32_t)cur | ((cpu->eflags & EFLAGS_CF) ? 0x100u : 0u);
    uint32_t r = (v >> c) | (v << (9u - c));
    if (r & 0x100u) cpu->eflags |= EFLAGS_CF; else cpu->eflags &= ~EFLAGS_CF;
    return (uint8_t)r;
}
static inline uint16_t op_rcr16(RecompCpu *cpu, uint16_t cur, uint32_t cnt) {
    uint32_t c = (cnt & 31u) % 17u;
    if (!c) return cur;
    uint32_t v = (uint32_t)cur | ((cpu->eflags & EFLAGS_CF) ? 0x10000u : 0u);
    uint32_t r = (v >> c) | (v << (17u - c));
    if (r & 0x10000u) cpu->eflags |= EFLAGS_CF; else cpu->eflags &= ~EFLAGS_CF;
    return (uint16_t)r;
}
static inline uint32_t op_rcr32(RecompCpu *cpu, uint32_t cur, uint32_t cnt) {
    uint32_t c = cnt & 31u;
    if (!c) return cur;
    uint64_t v = (uint64_t)cur | ((cpu->eflags & EFLAGS_CF) ? (1ull << 32) : 0ull);
    uint64_t r = (v >> c) | (v << (33u - c));
    if ((r >> 32) & 1ull) cpu->eflags |= EFLAGS_CF; else cpu->eflags &= ~EFLAGS_CF;
    return (uint32_t)r;
}

typedef struct RecompJmpSlot {
    uint32_t jb_va;
    uint32_t ret_va;
    uint32_t ebp, esp, ebx, esi, edi, fs0;
    uint32_t ret_val;
    int      active;
    jmp_buf  env;
} RecompJmpSlot;

extern RecompJmpSlot *recomp_setjmp_alloc(RecompCpu *cpu, uint32_t jb_va, uint32_t ret_va);
extern void recomp_longjmp_exec(RecompCpu *cpu);

#define RECOMP_SETJMP3(cpu, ret_va) do { \
    uint32_t _jb = mem_r32((cpu), (cpu)->esp); \
    RecompJmpSlot *_sl = recomp_setjmp_alloc((cpu), _jb, (ret_va)); \
    if (_sl && setjmp(_sl->env) != 0) { \
        (cpu)->ebp = _sl->ebp; (cpu)->esp = _sl->esp; \
        (cpu)->ebx = _sl->ebx; (cpu)->esi = _sl->esi; (cpu)->edi = _sl->edi; \
        (cpu)->fs0 = _sl->fs0; \
        if ((cpu)->fs_teb) mem_w32((cpu), (cpu)->fs_teb, _sl->fs0); \
        (cpu)->eax = _sl->ret_val; \
    } else { \
        (cpu)->eax = 0u; \
    } \
} while (0)

#endif /* RECOMP_CPU_H */
