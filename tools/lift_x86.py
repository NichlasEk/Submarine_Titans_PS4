#!/usr/bin/env python3
"""Static x86-32 -> C99 recompiler for MessiahD3D.exe."""
import argparse
import collections
import os
import struct
import sys
import time
from pathlib import Path

USE_PURE = ("--pure" in sys.argv) or (os.environ.get("RECOMP_PURE_DECODER") == "1")
if not USE_PURE:
    try:
        import capstone
        from capstone import x86 as cx86
    except ImportError:
        USE_PURE = True

if USE_PURE:
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import x86_decode as cx86
    capstone = None


# ---------------------------------------------------------------------------
# Register mapping
# ---------------------------------------------------------------------------
REG32 = {
    cx86.X86_REG_EAX: "cpu->eax",
    cx86.X86_REG_ECX: "cpu->ecx",
    cx86.X86_REG_EDX: "cpu->edx",
    cx86.X86_REG_EBX: "cpu->ebx",
    cx86.X86_REG_ESP: "cpu->esp",
    cx86.X86_REG_EBP: "cpu->ebp",
    cx86.X86_REG_ESI: "cpu->esi",
    cx86.X86_REG_EDI: "cpu->edi",
}
REG16 = {
    cx86.X86_REG_AX: "cpu->eax",
    cx86.X86_REG_CX: "cpu->ecx",
    cx86.X86_REG_DX: "cpu->edx",
    cx86.X86_REG_BX: "cpu->ebx",
    cx86.X86_REG_SP: "cpu->esp",
    cx86.X86_REG_BP: "cpu->ebp",
    cx86.X86_REG_SI: "cpu->esi",
    cx86.X86_REG_DI: "cpu->edi",
}
REG8_LO = {
    cx86.X86_REG_AL: "cpu->eax",
    cx86.X86_REG_CL: "cpu->ecx",
    cx86.X86_REG_DL: "cpu->edx",
    cx86.X86_REG_BL: "cpu->ebx",
}
REG8_HI = {
    cx86.X86_REG_AH: "cpu->eax",
    cx86.X86_REG_CH: "cpu->ecx",
    cx86.X86_REG_DH: "cpu->edx",
    cx86.X86_REG_BH: "cpu->ebx",
}
ST_REGS = {
    cx86.X86_REG_ST0: 0,
    cx86.X86_REG_ST1: 1,
    cx86.X86_REG_ST2: 2,
    cx86.X86_REG_ST3: 3,
    cx86.X86_REG_ST4: 4,
    cx86.X86_REG_ST5: 5,
    cx86.X86_REG_ST6: 6,
    cx86.X86_REG_ST7: 7,
}
XMM_REGS = {
    cx86.X86_REG_XMM0: 0, cx86.X86_REG_XMM1: 1, cx86.X86_REG_XMM2: 2, cx86.X86_REG_XMM3: 3,
    cx86.X86_REG_XMM4: 4, cx86.X86_REG_XMM5: 5, cx86.X86_REG_XMM6: 6, cx86.X86_REG_XMM7: 7,
}
MM_REGS = {
    cx86.X86_REG_MM0: 0, cx86.X86_REG_MM1: 1, cx86.X86_REG_MM2: 2, cx86.X86_REG_MM3: 3,
    cx86.X86_REG_MM4: 4, cx86.X86_REG_MM5: 5, cx86.X86_REG_MM6: 6, cx86.X86_REG_MM7: 7,
}

CC_MAP = {
    "o": "cc_o(cpu)", "no": "cc_no(cpu)",
    "b": "cc_b(cpu)", "c": "cc_b(cpu)", "nae": "cc_b(cpu)",
    "ae": "cc_ae(cpu)", "nb": "cc_ae(cpu)", "nc": "cc_ae(cpu)",
    "e": "cc_e(cpu)", "z": "cc_e(cpu)",
    "ne": "cc_ne(cpu)", "nz": "cc_ne(cpu)",
    "be": "cc_be(cpu)", "na": "cc_be(cpu)",
    "a": "cc_a(cpu)", "nbe": "cc_a(cpu)",
    "s": "cc_s(cpu)", "ns": "cc_ns(cpu)",
    "p": "cc_p(cpu)", "pe": "cc_p(cpu)",
    "np": "cc_np(cpu)", "po": "cc_np(cpu)",
    "l": "cc_l(cpu)", "nge": "cc_l(cpu)",
    "ge": "cc_ge(cpu)", "nl": "cc_ge(cpu)",
    "le": "cc_le(cpu)", "ng": "cc_le(cpu)",
    "g": "cc_g(cpu)", "nle": "cc_g(cpu)",
}


def load_pe(exe_path: Path, override_base=None):
    raw = exe_path.read_bytes()
    pe_off = struct.unpack_from("<I", raw, 0x3C)[0]
    if raw[pe_off : pe_off + 4] != b"PE\x00\x00":
        raise ValueError("Not a PE32 file")
    num_sec = struct.unpack_from("<H", raw, pe_off + 6)[0]
    opt_sz = struct.unpack_from("<H", raw, pe_off + 20)[0]
    opt_off = pe_off + 24
    entry_rva = struct.unpack_from("<I", raw, opt_off + 16)[0]
    orig_base = struct.unpack_from("<I", raw, opt_off + 28)[0]
    base = override_base if override_base is not None else orig_base
    size = struct.unpack_from("<I", raw, opt_off + 56)[0]
    exp_rva, exp_sz = struct.unpack_from("<II", raw, opt_off + 96)
    imp_rva = struct.unpack_from("<I", raw, opt_off + 104)[0]
    reloc_rva, reloc_sz = struct.unpack_from("<II", raw, opt_off + 96 + 40)
    entry = base + entry_rva
    image = bytearray(size)
    code_ranges = []
    sections = []
    sec_off = opt_off + opt_sz
    for i in range(num_sec):
        so = sec_off + i * 40
        name = raw[so : so + 8].rstrip(b"\x00").decode("ascii", "replace")
        vsize, va, rsz, rptr = struct.unpack_from("<IIII", raw, so + 8)
        chars = struct.unpack_from("<I", raw, so + 36)[0]
        data = raw[rptr : rptr + rsz]
        if va + len(data) <= len(image):
            image[va : va + len(data)] = data
        is_code = bool(chars & 0x20000000) or name in (".text", ".m_data")
        sections.append((name, base + va, len(data), is_code))
        if is_code:
            code_ranges.append((base + va, base + va + len(data)))

    # Apply base relocations if relocated
    reloc_targets = []
    if base != orig_base and reloc_rva and reloc_sz:
        delta = (base - orig_base) & 0xFFFFFFFF
        pos = reloc_rva
        end = reloc_rva + reloc_sz
        reloc_cnt = 0
        while pos + 8 <= end and pos + 8 <= len(image):
            page_rva, blk_sz = struct.unpack_from("<II", image, pos)
            if blk_sz < 8:
                break
            n_entries = (blk_sz - 8) // 2
            for j in range(n_entries):
                ent = struct.unpack_from("<H", image, pos + 8 + j * 2)[0]
                rtype = ent >> 12
                roff = ent & 0x0FFF
                if rtype == 3:  # IMAGE_REL_BASED_HIGHLOW
                    p = page_rva + roff
                    if p + 4 <= len(image):
                        old_v = struct.unpack_from("<I", image, p)[0]
                        new_v = (old_v + delta) & 0xFFFFFFFF
                        struct.pack_into("<I", image, p, new_v)
                        if in_ranges(new_v, code_ranges):
                            reloc_targets.append(new_v)
                        reloc_cnt += 1
            pos += blk_sz
        print(f"[lift] Relocated {exe_path.name}: 0x{orig_base:08x} -> 0x{base:08x} ({reloc_cnt} fixups, {len(reloc_targets)} code targets)")

    def read_cstr(rva):
        end = image.find(b"\x00", rva)
        return bytes(image[rva:end]).decode("ascii", "replace") if end > rva else ""

    iat = {}
    if imp_rva:
        desc = imp_rva
        while desc + 20 <= len(image):
            ilt_rva, _, _, name_rva, iat_rva = struct.unpack_from("<IIIII", image, desc)
            if ilt_rva == 0 and name_rva == 0 and iat_rva == 0:
                break
            dll = read_cstr(name_rva)
            thunk_rva = ilt_rva if ilt_rva else iat_rva
            cur_iat = iat_rva
            while thunk_rva + 4 <= len(image):
                val = struct.unpack_from("<I", image, thunk_rva)[0]
                if val == 0:
                    break
                if val & 0x80000000:
                    nm = f"ord#{val & 0xFFFF}"
                else:
                    nm = read_cstr(val + 2)
                iat[base + cur_iat] = f"{dll}!{nm}"
                thunk_rva += 4
                cur_iat += 4
            desc += 20

    exports = []
    if exp_rva and exp_rva + 40 <= len(image):
        _, _, _, _, ord_base, n_funcs, n_names, funcs_rva, _, _ = struct.unpack_from("<IIIIIIIIII", image, exp_rva)
        for i in range(n_funcs):
            if funcs_rva + i * 4 + 4 <= len(image):
                frva = struct.unpack_from("<I", image, funcs_rva + i * 4)[0]
                if frva and not (exp_rva <= frva < exp_rva + exp_sz):
                    fva = base + frva
                    if in_ranges(fva, code_ranges):
                        exports.append(fva)

    # Seed relocated code targets for hand-written assembly DLLs (e.g. smackw32.dll _UNSTEXT)
    if exe_path.name.lower() == "smackw32.dll":
        exports.extend(reloc_targets)

    return {
        "name": exe_path.name,
        "base": base,
        "size": size,
        "entry": entry,
        "image": bytes(image),
        "code_ranges": code_ranges,
        "sections": sections,
        "iat": iat,
        "exports": exports,
    }


def in_ranges(addr: int, ranges) -> bool:
    for lo, hi in ranges:
        if lo <= addr < hi:
            return True
    return False


def rd_u32(image: bytes, base: int, addr: int):
    off = addr - base
    if 0 <= off <= len(image) - 4:
        return struct.unpack_from("<I", image, off)[0]
    return None


# ---------------------------------------------------------------------------
# Operand C-expression helpers
# ---------------------------------------------------------------------------
def mem_addr_expr(op) -> str:
    m = op.mem
    parts = []
    if m.base != 0:
        parts.append(REG32[m.base])
    if m.index != 0:
        idx = REG32[m.index]
        parts.append(f"({idx} * {m.scale}u)" if m.scale != 1 else idx)
    if m.disp != 0 or not parts:
        parts.append(f"0x{m.disp & 0xFFFFFFFF:08x}u")
    return "(" + " + ".join(parts) + ")"


def is_fs_mem(op) -> bool:
    return op.type == cx86.X86_OP_MEM and op.mem.segment == cx86.X86_REG_FS


SEG_REGS = {
    cx86.X86_REG_CS, cx86.X86_REG_DS, cx86.X86_REG_ES,
    cx86.X86_REG_FS, cx86.X86_REG_GS, cx86.X86_REG_SS,
}

def read_op(op, size_override=None) -> str:
    sz = size_override or op.size
    if op.type == cx86.X86_OP_REG:
        r = op.reg
        if r in REG32:
            return REG32[r]
        if r in REG16:
            return f"r16({REG16[r]})"
        if r in REG8_LO:
            return f"r8_lo({REG8_LO[r]})"
        if r in REG8_HI:
            return f"r8_hi({REG8_HI[r]})"
        if r in SEG_REGS:
            return "0u"
        raise ValueError(f"Unsupported reg read: {r}")
    if op.type == cx86.X86_OP_IMM:
        mask = {1: 0xFF, 2: 0xFFFF, 4: 0xFFFFFFFF}.get(sz, 0xFFFFFFFF)
        return f"0x{op.imm & mask:x}u"
    if op.type == cx86.X86_OP_MEM:
        if is_fs_mem(op):
            disp = op.mem.disp & 0xFFFFFFFF
            if disp == 0:
                return "cpu->fs0"
            if disp == 0x18:
                return "cpu->fs_teb"
            return "0u"
        ea = mem_addr_expr(op)
        if sz == 1:
            return f"mem_r8(cpu, {ea})"
        if sz == 2:
            return f"mem_r16(cpu, {ea})"
        if sz == 4:
            return f"mem_r32(cpu, {ea})"
        raise ValueError(f"Unsupported mem read size {sz}")
    raise ValueError(f"Unsupported op type {op.type}")


def write_op(op, val_expr: str, size_override=None) -> str:
    sz = size_override or op.size
    if op.type == cx86.X86_OP_REG:
        r = op.reg
        if r in REG32:
            return f"{REG32[r]} = (uint32_t)({val_expr});"
        if r in REG16:
            return f"w16(&{REG16[r]}, (uint16_t)({val_expr}));"
        if r in REG8_LO:
            return f"w8_lo(&{REG8_LO[r]}, (uint8_t)({val_expr}));"
        if r in REG8_HI:
            return f"w8_hi(&{REG8_HI[r]}, (uint8_t)({val_expr}));"
        if r in SEG_REGS:
            return f"(void)({val_expr});"
        raise ValueError(f"Unsupported reg write: {r}")
    if op.type == cx86.X86_OP_MEM:
        if is_fs_mem(op):
            disp = op.mem.disp & 0xFFFFFFFF
            if disp == 0:
                return f"cpu->fs0 = (uint32_t)({val_expr});"
            return f"(void)({val_expr});"
        ea = mem_addr_expr(op)
        if sz == 1:
            return f"mem_w8(cpu, {ea}, (uint8_t)({val_expr}));"
        if sz == 2:
            return f"mem_w16(cpu, {ea}, (uint16_t)({val_expr}));"
        if sz == 4:
            return f"mem_w32(cpu, {ea}, (uint32_t)({val_expr}));"
        raise ValueError(f"Unsupported mem write size {sz}")
    raise ValueError(f"Unsupported op write type {op.type}")


def rmw_op(op, fn_builder, size_override=None) -> str:
    """Read-modify-write an operand safely (evaluating memory EA only once)."""
    sz = size_override or op.size
    if op.type == cx86.X86_OP_MEM and not is_fs_mem(op):
        ea = mem_addr_expr(op)
        rfn = {1: "mem_r8", 2: "mem_r16", 4: "mem_r32"}[sz]
        wfn = {1: "mem_w8", 2: "mem_w16", 4: "mem_w32"}[sz]
        ty = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t"}[sz]
        expr = fn_builder(f"{rfn}(cpu, _ea)")
        return f"{{ uint32_t _ea = {ea}; {ty} _v = ({ty})({expr}); {wfn}(cpu, _ea, _v); }}"
    cur = read_op(op, sz)
    return write_op(op, fn_builder(cur), sz)


# ---------------------------------------------------------------------------
# Instruction lifter
# ---------------------------------------------------------------------------
def lift_instruction(ins, func_addrs, local_labels, switch_targets, iat, unimpl_counts):
    mnem = ins.mnemonic
    ops = ins.operands
    pc = ins.address
    next_pc = pc + ins.size

    # Handle REP / REPNE / LOCK prefixes from ins.prefix
    rep_prefix = None
    is_lock = False
    if mnem.startswith("rep "):
        rep_prefix = "rep"
        mnem = mnem[4:]
    elif mnem.startswith("repe "):
        rep_prefix = "repe"
        mnem = mnem[5:]
    elif mnem.startswith("repne "):
        rep_prefix = "repne"
        mnem = mnem[6:]
    elif mnem.startswith("lock "):
        is_lock = True
        mnem = mnem[5:]

    def branch_to(target: int) -> str:
        if target in local_labels:
            return f"goto L_{target:08x};"
        return f"recomp_call(cpu, 0x{target:08x}u); return;"

    # ---- NOP / INT3 / WAIT ----
    if mnem in ("nop", "fwait", "wait", "fnop"):
        return "/* nop */"
    if mnem == "int3":
        return f"recomp_unimplemented(cpu, 0x{pc:08x}u, \"int3\"); return;"

    # ---- Control flow ----
    if mnem in ("ret", "retn"):
        if ops and ops[0].type == cx86.X86_OP_IMM:
            imm = ops[0].imm & 0xFFFF
            return f"cpu->esp += {4 + imm}u; return;"
        return "cpu->esp += 4u; return;"

    if mnem == "leave":
        return "cpu->esp = cpu->ebp; cpu->ebp = pop32(cpu);"

    if mnem == "call":
        if ops[0].type == cx86.X86_OP_IMM:
            t = ops[0].imm & 0xFFFFFFFF
            if t == next_pc:
                return f"push32(cpu, 0x{next_pc:08x}u);"
            if SETJMP3_VA and t == SETJMP3_VA:
                return f"RECOMP_SETJMP3(cpu, 0x{next_pc:08x}u);"
            if LONGJMP_VA and t == LONGJMP_VA:
                return f"push32(cpu, 0x{next_pc:08x}u); recomp_longjmp_exec(cpu); return;"
            return f"push32(cpu, 0x{next_pc:08x}u); recomp_call(cpu, 0x{t:08x}u); if (cpu->halted) return;"
        target_expr = read_op(ops[0], 4)
        return f"{{ uint32_t _t = {target_expr}; push32(cpu, 0x{next_pc:08x}u); recomp_call(cpu, _t); if (cpu->halted) return; }}"

    if mnem == "jmp":
        if ops[0].type == cx86.X86_OP_IMM:
            t = ops[0].imm & 0xFFFFFFFF
            return branch_to(t)
        # IAT thunk?
        if (
            ops[0].type == cx86.X86_OP_MEM
            and ops[0].mem.base == 0
            and ops[0].mem.index == 0
            and (ops[0].mem.disp & 0xFFFFFFFF) in iat
        ):
            ea = ops[0].mem.disp & 0xFFFFFFFF
            return f"recomp_call(cpu, mem_r32(cpu, 0x{ea:08x}u)); return;"
        # Switch / indirect jump
        target_expr = read_op(ops[0], 4)
        tgts = switch_targets.get(pc, [])
        if tgts:
            cases = " ".join(
                f"case 0x{t:08x}u: goto L_{t:08x};"
                for t in sorted(set(tgts))
                if t in local_labels
            )
            return f"{{ uint32_t _jt = {target_expr}; switch (_jt) {{ {cases} default: recomp_call(cpu, _jt); return; }} }}"
        return f"{{ uint32_t _jt = {target_expr}; recomp_call(cpu, _jt); return; }}"

    if mnem.startswith("j") and mnem[1:] in CC_MAP:
        cond = CC_MAP[mnem[1:]]
        t = ops[0].imm & 0xFFFFFFFF
        return f"if ({cond}) {{ {branch_to(t)} }}"

    if mnem == "jecxz":
        t = ops[0].imm & 0xFFFFFFFF
        return f"if (cpu->ecx == 0u) {{ {branch_to(t)} }}"
    if mnem == "loop":
        t = ops[0].imm & 0xFFFFFFFF
        return f"if (--cpu->ecx != 0u) {{ {branch_to(t)} }}"
    if mnem in ("loope", "loopz"):
        t = ops[0].imm & 0xFFFFFFFF
        return f"if (--cpu->ecx != 0u && cc_e(cpu)) {{ {branch_to(t)} }}"
    if mnem in ("loopne", "loopnz"):
        t = ops[0].imm & 0xFFFFFFFF
        return f"if (--cpu->ecx != 0u && cc_ne(cpu)) {{ {branch_to(t)} }}"

    # ---- Data movement ----
    if mnem == "mov":
        return write_op(ops[0], read_op(ops[1], ops[0].size), ops[0].size)
    if mnem == "movzx":
        return write_op(ops[0], read_op(ops[1], ops[1].size), ops[0].size)
    if mnem == "movsx":
        src = read_op(ops[1], ops[1].size)
        if ops[1].size == 1:
            return write_op(ops[0], f"(uint32_t)(int32_t)(int8_t)({src})", ops[0].size)
        if ops[1].size == 2:
            return write_op(ops[0], f"(uint32_t)(int32_t)(int16_t)({src})", ops[0].size)
    if mnem == "lea":
        return write_op(ops[0], mem_addr_expr(ops[1]), ops[0].size)
    if mnem == "xchg":
        sz = ops[0].size
        ty = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t"}[sz]
        if ops[0].type == cx86.X86_OP_MEM:
            return f"{{ uint32_t _addr = {mem_addr_expr(ops[0])}; {ty} _b = {read_op(ops[1], sz)}; {ty} _old = __atomic_exchange_n((volatile {ty} *)(cpu->mem + _addr), _b, __ATOMIC_SEQ_CST); {write_op(ops[1], '_old', sz)} }}"
        if ops[1].type == cx86.X86_OP_MEM:
            return f"{{ uint32_t _addr = {mem_addr_expr(ops[1])}; {ty} _a = {read_op(ops[0], sz)}; {ty} _old = __atomic_exchange_n((volatile {ty} *)(cpu->mem + _addr), _a, __ATOMIC_SEQ_CST); {write_op(ops[0], '_old', sz)} }}"
        return f"{{ {ty} _a = {read_op(ops[0], sz)}; {ty} _b = {read_op(ops[1], sz)}; {write_op(ops[0], '_b', sz)} {write_op(ops[1], '_a', sz)} }}"
    if mnem == "bswap":
        r = REG32[ops[0].reg]
        return f"{r} = __builtin_bswap32({r});"

    if mnem == "push":
        if ops[0].size == 2:
            return f"push16(cpu, (uint16_t)({read_op(ops[0], 2)}));"
        return f"push32(cpu, (uint32_t)({read_op(ops[0], 4)}));"
    if mnem == "pop":
        if ops[0].size == 2:
            return write_op(ops[0], "pop16(cpu)", 2)
        return write_op(ops[0], "pop32(cpu)", 4)
    if mnem == "pushfd":
        return "push32(cpu, cpu->eflags);"
    if mnem == "popfd":
        return "cpu->eflags = pop32(cpu);"
    if mnem == "pushal" or mnem == "pushad":
        return "{ uint32_t _sp = cpu->esp; push32(cpu, cpu->eax); push32(cpu, cpu->ecx); push32(cpu, cpu->edx); push32(cpu, cpu->ebx); push32(cpu, _sp); push32(cpu, cpu->ebp); push32(cpu, cpu->esi); push32(cpu, cpu->edi); }"
    if mnem == "popal" or mnem == "popad":
        return "{ cpu->edi = pop32(cpu); cpu->esi = pop32(cpu); cpu->ebp = pop32(cpu); (void)pop32(cpu); cpu->ebx = pop32(cpu); cpu->edx = pop32(cpu); cpu->ecx = pop32(cpu); cpu->eax = pop32(cpu); }"

    # ---- Sign extension ----
    if mnem == "cdq":
        return "cpu->edx = ((int32_t)cpu->eax < 0) ? 0xFFFFFFFFu : 0u;"
    if mnem == "cwde":
        return "cpu->eax = (uint32_t)(int32_t)(int16_t)r16(cpu->eax);"
    if mnem == "cbw":
        return "w16(&cpu->eax, (uint16_t)(int16_t)(int8_t)r8_lo(cpu->eax));"
    if mnem == "cwd":
        return "w16(&cpu->edx, ((int16_t)r16(cpu->eax) < 0) ? 0xFFFFu : 0u);"

    # ---- SETcc / CMOVcc ----
    if mnem.startswith("set") and mnem[3:] in CC_MAP:
        return write_op(ops[0], f"({CC_MAP[mnem[3:]]} ? 1u : 0u)", 1)
    if mnem.startswith("cmov") and mnem[4:] in CC_MAP:
        return f"if ({CC_MAP[mnem[4:]]}) {{ {write_op(ops[0], read_op(ops[1], ops[0].size), ops[0].size)} }}"

    if is_lock and len(ops) >= 1 and ops[0].type == cx86.X86_OP_MEM and mnem in ("inc", "dec", "add", "sub", "and", "or", "xor"):
        sz = ops[0].size
        ty = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t"}[sz]
        if mnem == "inc":
            return f"{{ uint32_t _a = {mem_addr_expr(ops[0])}; {ty} _d = __atomic_fetch_add((volatile {ty} *)(cpu->mem + _a), ({ty})1u, __ATOMIC_SEQ_CST); (void)op_inc{sz*8}(cpu, _d); }}"
        if mnem == "dec":
            return f"{{ uint32_t _a = {mem_addr_expr(ops[0])}; {ty} _d = __atomic_fetch_sub((volatile {ty} *)(cpu->mem + _a), ({ty})1u, __ATOMIC_SEQ_CST); (void)op_dec{sz*8}(cpu, _d); }}"
        rhs = read_op(ops[1], sz)
        if mnem == "add":
            return f"{{ uint32_t _a = {mem_addr_expr(ops[0])}; {ty} _s = {rhs}; {ty} _d = __atomic_fetch_add((volatile {ty} *)(cpu->mem + _a), _s, __ATOMIC_SEQ_CST); (void)op_add{sz*8}(cpu, _d, _s, 0u); }}"
        if mnem == "sub":
            return f"{{ uint32_t _a = {mem_addr_expr(ops[0])}; {ty} _s = {rhs}; {ty} _d = __atomic_fetch_sub((volatile {ty} *)(cpu->mem + _a), _s, __ATOMIC_SEQ_CST); (void)op_sub{sz*8}(cpu, _d, _s, 0u); }}"
        if mnem == "and":
            return f"{{ uint32_t _a = {mem_addr_expr(ops[0])}; {ty} _s = {rhs}; {ty} _d = __atomic_fetch_and((volatile {ty} *)(cpu->mem + _a), _s, __ATOMIC_SEQ_CST); set_flags_logic{sz*8}(cpu, ({ty})(_d & _s)); }}"
        if mnem == "or":
            return f"{{ uint32_t _a = {mem_addr_expr(ops[0])}; {ty} _s = {rhs}; {ty} _d = __atomic_fetch_or((volatile {ty} *)(cpu->mem + _a), _s, __ATOMIC_SEQ_CST); set_flags_logic{sz*8}(cpu, ({ty})(_d | _s)); }}"
        if mnem == "xor":
            return f"{{ uint32_t _a = {mem_addr_expr(ops[0])}; {ty} _s = {rhs}; {ty} _d = __atomic_fetch_xor((volatile {ty} *)(cpu->mem + _a), _s, __ATOMIC_SEQ_CST); set_flags_logic{sz*8}(cpu, ({ty})(_d ^ _s)); }}"

    # ---- Arithmetic & Logic ----
    if mnem in ("add", "adc", "sub", "sbb"):
        sz = ops[0].size
        is_add = mnem in ("add", "adc")
        use_c = mnem in ("adc", "sbb")
        fn = ("op_add" if is_add else "op_sub") + str(sz * 8)
        c_arg = "((cpu->eflags & EFLAGS_CF) ? 1u : 0u)" if use_c else "0u"
        rhs = read_op(ops[1], sz)
        return rmw_op(ops[0], lambda lhs: f"{fn}(cpu, {lhs}, {rhs}, {c_arg})", sz)

    if mnem == "cmp":
        sz = ops[0].size
        fn = f"op_sub{sz * 8}"
        return f"(void){fn}(cpu, {read_op(ops[0], sz)}, {read_op(ops[1], sz)}, 0u);"

    if mnem in ("inc", "dec"):
        sz = ops[0].size
        fn = f"op_{mnem}{sz * 8}"
        return rmw_op(ops[0], lambda lhs: f"{fn}(cpu, {lhs})", sz)

    if mnem == "neg":
        sz = ops[0].size
        fn = f"op_sub{sz * 8}"
        return rmw_op(ops[0], lambda lhs: f"{fn}(cpu, 0u, {lhs}, 0u)", sz)

    if mnem == "not":
        sz = ops[0].size
        return rmw_op(ops[0], lambda lhs: f"(~({lhs}))", sz)

    if mnem in ("and", "or", "xor"):
        sz = ops[0].size
        c_op = {"and": "&", "or": "|", "xor": "^"}[mnem]
        ty = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t"}[sz]
        rhs = read_op(ops[1], sz)
        # Fast path for xor reg, reg
        if mnem == "xor" and ops[0].type == cx86.X86_OP_REG and ops[1].type == cx86.X86_OP_REG and ops[0].reg == ops[1].reg:
            return f"{write_op(ops[0], '0u', sz)} set_flags_logic{sz*8}(cpu, 0u);"
        return f"{{ {ty} _r = ({ty})({read_op(ops[0], sz)} {c_op} {rhs}); {write_op(ops[0], '_r', sz)} set_flags_logic{sz*8}(cpu, _r); }}"

    if mnem == "test":
        sz = ops[0].size
        ty = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t"}[sz]
        return f"set_flags_logic{sz*8}(cpu, ({ty})({read_op(ops[0], sz)} & {read_op(ops[1], sz)}));"

    # ---- Shifts & rotates ----
    if mnem in ("shl", "sal", "shr", "sar", "rol", "ror"):
        sz = ops[0].size
        opn = "shl" if mnem == "sal" else mnem
        cnt = read_op(ops[1], 1) if len(ops) > 1 else "1u"
        if opn in ("rol", "ror") and sz == 2:
            # 16-bit rotate fallback
            return f"{{ uint16_t _v = {read_op(ops[0], 2)}; uint8_t _c = (uint8_t)({cnt}) & 15u; if (_c) {{ _v = (uint16_t)({'(_v << _c) | (_v >> (16u - _c))' if opn=='rol' else '(_v >> _c) | (_v << (16u - _c))'}); }} {write_op(ops[0], '_v', 2)} }}"
        fn = f"op_{opn}{sz * 8}"
        return rmw_op(ops[0], lambda lhs: f"{fn}(cpu, {lhs}, (uint8_t)({cnt}))", sz)

    if mnem in ("rcl", "rcr"):
        sz = ops[0].size
        bits = sz * 8
        ty = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t"}[sz]
        mask = {1: "0xFFu", 2: "0xFFFFu", 4: "0xFFFFFFFFu"}[sz]
        cnt = read_op(ops[1], 1) if len(ops) > 1 else "1u"
        if mnem == "rcl":
            body = (
                f"{{ uint32_t _v = {read_op(ops[0], sz)}; uint32_t _c = ((uint32_t)({cnt}) & 31u) % {bits + 1}u; "
                f"uint32_t _cf = (cpu->eflags & EFLAGS_CF) ? 1u : 0u; "
                f"while (_c--) {{ uint32_t _msb = (_v >> {bits - 1}) & 1u; _v = ((_v << 1) | _cf) & {mask}; _cf = _msb; }} "
                f"cpu->eflags = (cpu->eflags & ~EFLAGS_CF) | (_cf ? EFLAGS_CF : 0u); "
                f"{write_op(ops[0], f'({ty})_v', sz)} }}"
            )
        else:
            body = (
                f"{{ uint32_t _v = {read_op(ops[0], sz)}; uint32_t _c = ((uint32_t)({cnt}) & 31u) % {bits + 1}u; "
                f"uint32_t _cf = (cpu->eflags & EFLAGS_CF) ? 1u : 0u; "
                f"while (_c--) {{ uint32_t _lsb = _v & 1u; _v = (_v >> 1) | (_cf << {bits - 1}); _cf = _lsb; }} "
                f"cpu->eflags = (cpu->eflags & ~EFLAGS_CF) | (_cf ? EFLAGS_CF : 0u); "
                f"{write_op(ops[0], f'({ty})_v', sz)} }}"
            )
        return body

    if mnem in ("shld", "shrd"):
        cnt = read_op(ops[2], 1)
        src = read_op(ops[1], 4)
        return rmw_op(ops[0], lambda lhs: f"op_{mnem}32(cpu, {lhs}, {src}, (uint8_t)({cnt}))", 4)

    # ---- Multiply / Divide ----
    if mnem == "imul":
        if len(ops) == 1:
            sz = ops[0].size
            src = read_op(ops[0], sz)
            if sz == 4:
                return f"{{ int64_t _p = (int64_t)(int32_t)cpu->eax * (int64_t)(int32_t)({src}); cpu->eax = (uint32_t)_p; cpu->edx = (uint32_t)((uint64_t)_p >> 32); int _ov = (_p != (int64_t)(int32_t)cpu->eax); cpu->eflags = (cpu->eflags & ~(EFLAGS_CF|EFLAGS_OF)) | (_ov ? (EFLAGS_CF|EFLAGS_OF) : 0u); }}"
            if sz == 2:
                return f"{{ int32_t _p = (int32_t)(int16_t)r16(cpu->eax) * (int32_t)(int16_t)({src}); w16(&cpu->eax, (uint16_t)_p); w16(&cpu->edx, (uint16_t)((uint32_t)_p >> 16)); }}"
            if sz == 1:
                return f"{{ int16_t _p = (int16_t)(int8_t)r8_lo(cpu->eax) * (int16_t)(int8_t)({src}); w16(&cpu->eax, (uint16_t)_p); }}"
        elif len(ops) == 2:
            sz = ops[0].size
            if sz == 4:
                return f"{{ int64_t _p = (int64_t)(int32_t)({read_op(ops[0], 4)}) * (int64_t)(int32_t)({read_op(ops[1], 4)}); uint32_t _r = (uint32_t)_p; {write_op(ops[0], '_r', 4)} int _ov = (_p != (int64_t)(int32_t)_r); cpu->eflags = (cpu->eflags & ~(EFLAGS_CF|EFLAGS_OF)) | (_ov ? (EFLAGS_CF|EFLAGS_OF) : 0u); }}"
            if sz == 2:
                return f"{{ int32_t _p = (int32_t)(int16_t)({read_op(ops[0], 2)}) * (int32_t)(int16_t)({read_op(ops[1], 2)}); {write_op(ops[0], '(uint16_t)_p', 2)} }}"
        elif len(ops) == 3:
            sz = ops[0].size
            if sz == 4:
                return f"{{ int64_t _p = (int64_t)(int32_t)({read_op(ops[1], 4)}) * (int64_t)(int32_t)({read_op(ops[2], 4)}); uint32_t _r = (uint32_t)_p; {write_op(ops[0], '_r', 4)} int _ov = (_p != (int64_t)(int32_t)_r); cpu->eflags = (cpu->eflags & ~(EFLAGS_CF|EFLAGS_OF)) | (_ov ? (EFLAGS_CF|EFLAGS_OF) : 0u); }}"
            if sz == 2:
                return f"{{ int32_t _p = (int32_t)(int16_t)({read_op(ops[1], 2)}) * (int32_t)(int16_t)({read_op(ops[2], 2)}); {write_op(ops[0], '(uint16_t)_p', 2)} }}"

    if mnem == "mul":
        sz = ops[0].size
        src = read_op(ops[0], sz)
        if sz == 4:
            return f"{{ uint64_t _p = (uint64_t)cpu->eax * (uint64_t)({src}); cpu->eax = (uint32_t)_p; cpu->edx = (uint32_t)(_p >> 32); cpu->eflags = (cpu->eflags & ~(EFLAGS_CF|EFLAGS_OF)) | (cpu->edx ? (EFLAGS_CF|EFLAGS_OF) : 0u); }}"
        if sz == 2:
            return f"{{ uint32_t _p = (uint32_t)r16(cpu->eax) * (uint32_t)({src}); w16(&cpu->eax, (uint16_t)_p); w16(&cpu->edx, (uint16_t)(_p >> 16)); }}"
        if sz == 1:
            return f"{{ uint16_t _p = (uint16_t)r8_lo(cpu->eax) * (uint16_t)({src}); w16(&cpu->eax, _p); }}"

    if mnem == "idiv":
        sz = ops[0].size
        src = read_op(ops[0], sz)
        if sz == 4:
            return f"{{ int64_t _num = ((int64_t)(int32_t)cpu->edx << 32) | (uint64_t)cpu->eax; int32_t _den = (int32_t)({src}); cpu->eax = (uint32_t)(int32_t)(_num / _den); cpu->edx = (uint32_t)(int32_t)(_num % _den); }}"
        if sz == 2:
            return f"{{ int32_t _num = ((int32_t)(int16_t)r16(cpu->edx) << 16) | (uint32_t)r16(cpu->eax); int16_t _den = (int16_t)({src}); w16(&cpu->eax, (uint16_t)(int16_t)(_num / _den)); w16(&cpu->edx, (uint16_t)(int16_t)(_num % _den)); }}"
        if sz == 1:
            return f"{{ int16_t _num = (int16_t)r16(cpu->eax); int8_t _den = (int8_t)({src}); w8_lo(&cpu->eax, (uint8_t)(int8_t)(_num / _den)); w8_hi(&cpu->eax, (uint8_t)(int8_t)(_num % _den)); }}"

    if mnem == "div":
        sz = ops[0].size
        src = read_op(ops[0], sz)
        if sz == 4:
            return f"{{ uint64_t _num = ((uint64_t)cpu->edx << 32) | (uint64_t)cpu->eax; uint32_t _den = (uint32_t)({src}); cpu->eax = (uint32_t)(_num / _den); cpu->edx = (uint32_t)(_num % _den); }}"
        if sz == 2:
            return f"{{ uint32_t _num = ((uint32_t)r16(cpu->edx) << 16) | (uint32_t)r16(cpu->eax); uint16_t _den = (uint16_t)({src}); w16(&cpu->eax, (uint16_t)(_num / _den)); w16(&cpu->edx, (uint16_t)(_num % _den)); }}"
        if sz == 1:
            return f"{{ uint16_t _num = r16(cpu->eax); uint8_t _den = (uint8_t)({src}); w8_lo(&cpu->eax, (uint8_t)(_num / _den)); w8_hi(&cpu->eax, (uint8_t)(_num % _den)); }}"

    # ---- Bit ops ----
    if mnem in ("bt", "bts", "btr", "btc"):
        if ops[0].type == cx86.X86_OP_MEM and ops[1].type == cx86.X86_OP_REG:
            sz = ops[0].size if ops[0].size in (2, 4) else 4
            sh = 5 if sz == 4 else 4
            mk = 31 if sz == 4 else 15
            ea = mem_addr_expr(ops[0])
            bo = read_op(ops[1], sz)
            s_cast = "int32_t" if sz == 4 else "int16_t"
            rfn = "mem_r32" if sz == 4 else "mem_r16"
            wfn = "mem_w32" if sz == 4 else "mem_w16"
            ty = "uint32_t" if sz == 4 else "uint16_t"
            if mnem == "bt":
                return f"{{ {s_cast} _bo = ({s_cast})({bo}); uint32_t _ea = ({ea}) + (uint32_t)((_bo >> {sh}) * {sz}); uint32_t _v = {rfn}(cpu, _ea); cpu->eflags = (cpu->eflags & ~EFLAGS_CF) | (((_v >> ((uint32_t)_bo & {mk}u)) & 1u) ? EFLAGS_CF : 0u); }}"
            op_s = {"bts": "|", "btr": "& ~", "btc": "^"}[mnem]
            return f"{{ {s_cast} _bo = ({s_cast})({bo}); uint32_t _ea = ({ea}) + (uint32_t)((_bo >> {sh}) * {sz}); uint32_t _b = (uint32_t)_bo & {mk}u; uint32_t _v = {rfn}(cpu, _ea); cpu->eflags = (cpu->eflags & ~EFLAGS_CF) | (((_v >> _b) & 1u) ? EFLAGS_CF : 0u); {wfn}(cpu, _ea, ({ty})(_v {op_s}(1u << _b))); }}"
        bit = f"({read_op(ops[1], 4)} & 31u)"
        if mnem == "bt":
            return f"{{ uint32_t _v = {read_op(ops[0], 4)}; cpu->eflags = (cpu->eflags & ~EFLAGS_CF) | (((_v >> {bit}) & 1u) ? EFLAGS_CF : 0u); }}"
        op_s = {"bts": "|", "btr": "& ~", "btc": "^"}[mnem]
        return f"{{ uint32_t _b = {bit}; uint32_t _v = {read_op(ops[0], 4)}; cpu->eflags = (cpu->eflags & ~EFLAGS_CF) | (((_v >> _b) & 1u) ? EFLAGS_CF : 0u); {write_op(ops[0], f'(_v {op_s}(1u << _b))', 4)} }}"
    if mnem == "bsf":
        return f"{{ uint32_t _v = {read_op(ops[1], 4)}; if (_v == 0) cpu->eflags |= EFLAGS_ZF; else {{ cpu->eflags &= ~EFLAGS_ZF; {write_op(ops[0], '(uint32_t)__builtin_ctz(_v)', 4)} }} }}"
    if mnem == "bsr":
        return f"{{ uint32_t _v = {read_op(ops[1], 4)}; if (_v == 0) cpu->eflags |= EFLAGS_ZF; else {{ cpu->eflags &= ~EFLAGS_ZF; {write_op(ops[0], '(uint32_t)(31 - __builtin_clz(_v))', 4)} }} }}"

    # ---- Flags ----
    if mnem == "clc": return "cpu->eflags &= ~EFLAGS_CF;"
    if mnem == "stc": return "cpu->eflags |= EFLAGS_CF;"
    if mnem == "cmc": return "cpu->eflags ^= EFLAGS_CF;"
    if mnem == "cld": return "cpu->eflags &= ~EFLAGS_DF;"
    if mnem == "std": return "cpu->eflags |= EFLAGS_DF;"
    if mnem == "sahf":
        return "cpu->eflags = (cpu->eflags & ~0xD5u) | ((uint32_t)r8_hi(cpu->eax) & 0xD5u);"
    if mnem == "lahf":
        return "w8_hi(&cpu->eax, (uint8_t)((cpu->eflags & 0xD5u) | 0x02u));"

    # ---- String instructions ----
    if mnem in ("movsb", "movsw", "movsd") and not ops:
        sz = {"movsb": 1, "movsw": 2, "movsd": 4}[mnem]
        rfn, wfn = {1: ("mem_r8", "mem_w8"), 2: ("mem_r16", "mem_w16"), 4: ("mem_r32", "mem_w32")}[sz]
        step = f"int32_t _d = (cpu->eflags & EFLAGS_DF) ? -{sz} : {sz};"
        body = f"{wfn}(cpu, cpu->edi, {rfn}(cpu, cpu->esi)); cpu->esi += (uint32_t)_d; cpu->edi += (uint32_t)_d;"
        if rep_prefix:
            return f"{{ {step} while (cpu->ecx) {{ {body} cpu->ecx--; }} }}"
        return f"{{ {step} {body} }}"

    if mnem in ("stosb", "stosw", "stosd"):
        sz = {"stosb": 1, "stosw": 2, "stosd": 4}[mnem]
        wfn = {1: "mem_w8", 2: "mem_w16", 4: "mem_w32"}[sz]
        val = {1: "r8_lo(cpu->eax)", 2: "r16(cpu->eax)", 4: "cpu->eax"}[sz]
        step = f"int32_t _d = (cpu->eflags & EFLAGS_DF) ? -{sz} : {sz};"
        body = f"{wfn}(cpu, cpu->edi, {val}); cpu->edi += (uint32_t)_d;"
        if rep_prefix:
            return f"{{ {step} while (cpu->ecx) {{ {body} cpu->ecx--; }} }}"
        return f"{{ {step} {body} }}"

    if mnem in ("lodsb", "lodsw", "lodsd"):
        sz = {"lodsb": 1, "lodsw": 2, "lodsd": 4}[mnem]
        step = f"int32_t _d = (cpu->eflags & EFLAGS_DF) ? -{sz} : {sz};"
        if sz == 1:
            body = "w8_lo(&cpu->eax, mem_r8(cpu, cpu->esi)); cpu->esi += (uint32_t)_d;"
        elif sz == 2:
            body = "w16(&cpu->eax, mem_r16(cpu, cpu->esi)); cpu->esi += (uint32_t)_d;"
        else:
            body = "cpu->eax = mem_r32(cpu, cpu->esi); cpu->esi += (uint32_t)_d;"
        if rep_prefix:
            return f"{{ {step} while (cpu->ecx) {{ {body} cpu->ecx--; }} }}"
        return f"{{ {step} {body} }}"

    if mnem in ("scasb", "scasw", "scasd"):
        sz = {"scasb": 1, "scasw": 2, "scasd": 4}[mnem]
        rfn = {1: "mem_r8", 2: "mem_r16", 4: "mem_r32"}[sz]
        sfn = f"op_sub{sz * 8}"
        val = {1: "r8_lo(cpu->eax)", 2: "r16(cpu->eax)", 4: "cpu->eax"}[sz]
        step = f"int32_t _d = (cpu->eflags & EFLAGS_DF) ? -{sz} : {sz};"
        body = f"(void){sfn}(cpu, {val}, {rfn}(cpu, cpu->edi), 0u); cpu->edi += (uint32_t)_d;"
        if rep_prefix == "repne":
            return f"{{ {step} while (cpu->ecx) {{ {body} cpu->ecx--; if (cc_e(cpu)) break; }} }}"
        if rep_prefix in ("rep", "repe"):
            return f"{{ {step} while (cpu->ecx) {{ {body} cpu->ecx--; if (cc_ne(cpu)) break; }} }}"
        return f"{{ {step} {body} }}"

    if mnem in ("cmpsb", "cmpsw", "cmpsd") and not ops:
        sz = {"cmpsb": 1, "cmpsw": 2, "cmpsd": 4}[mnem]
        rfn = {1: "mem_r8", 2: "mem_r16", 4: "mem_r32"}[sz]
        sfn = f"op_sub{sz * 8}"
        step = f"int32_t _d = (cpu->eflags & EFLAGS_DF) ? -{sz} : {sz};"
        body = f"(void){sfn}(cpu, {rfn}(cpu, cpu->esi), {rfn}(cpu, cpu->edi), 0u); cpu->esi += (uint32_t)_d; cpu->edi += (uint32_t)_d;"
        if rep_prefix == "repne":
            return f"{{ {step} while (cpu->ecx) {{ {body} cpu->ecx--; if (cc_e(cpu)) break; }} }}"
        if rep_prefix in ("rep", "repe"):
            return f"{{ {step} while (cpu->ecx) {{ {body} cpu->ecx--; if (cc_ne(cpu)) break; }} }}"
        return f"{{ {step} {body} }}"

    # ---- x87 FPU ----
    def fpu_read_mem(op, is_int=False) -> str:
        ea = mem_addr_expr(op)
        if is_int:
            if op.size == 2: return f"(double)(int16_t)mem_r16(cpu, {ea})"
            if op.size == 4: return f"(double)(int32_t)mem_r32(cpu, {ea})"
            if op.size == 8: return f"(double)(int64_t)mem_r64(cpu, {ea})"
        else:
            if op.size == 4: return f"(double)mem_rf32(cpu, {ea})"
            if op.size == 8: return f"mem_rf64(cpu, {ea})"
            if op.size == 10: return f"mem_rf80(cpu, {ea})"
        raise ValueError(f"Unsupported fpu mem size {op.size} int={is_int}")

    if mnem == "fld":
        if ops[0].type == cx86.X86_OP_REG:
            return f"fpu_push(cpu, *fpu_slot(cpu, {ST_REGS[ops[0].reg]}));"
        return f"fpu_push(cpu, {fpu_read_mem(ops[0], False)});"
    if mnem == "fild":
        return f"fpu_push(cpu, {fpu_read_mem(ops[0], True)});"
    if mnem == "fldz": return "fpu_push(cpu, 0.0);"
    if mnem == "fld1": return "fpu_push(cpu, 1.0);"
    if mnem == "fldl2e": return "fpu_push(cpu, 1.44269504088896340736);"
    if mnem == "fldlg2": return "fpu_push(cpu, 0.30102999566398119521);"
    if mnem == "fldpi": return "fpu_push(cpu, 3.14159265358979323846);"
    if mnem == "fldln2": return "fpu_push(cpu, 0.69314718055994530942);"
    if mnem == "fldl2t": return "fpu_push(cpu, 3.32192809488736234787);"

    if mnem in ("fst", "fstp"):
        pop_s = " fpu_pop(cpu);" if mnem == "fstp" else ""
        if ops[0].type == cx86.X86_OP_REG:
            idx = ST_REGS[ops[0].reg]
            if mnem == "fstp":
                return f"{{ double _v = *fpu_slot(cpu, 0); *fpu_slot(cpu, {idx}) = _v; fpu_pop(cpu); }}"
            return f"*fpu_slot(cpu, {idx}) = *fpu_slot(cpu, 0);"
        ea = mem_addr_expr(ops[0])
        if ops[0].size == 4:
            return f"mem_wf32(cpu, {ea}, (float)(*fpu_slot(cpu, 0)));{pop_s}"
        if ops[0].size == 8:
            return f"mem_wf64(cpu, {ea}, *fpu_slot(cpu, 0));{pop_s}"
        if ops[0].size == 10:
            return f"mem_wf80(cpu, {ea}, *fpu_slot(cpu, 0));{pop_s}"

    if mnem in ("fist", "fistp"):
        pop_s = " fpu_pop(cpu);" if mnem == "fistp" else ""
        ea = mem_addr_expr(ops[0])
        if ops[0].size == 2:
            return f"mem_w16(cpu, {ea}, (uint16_t)(int16_t)fpu_round_int(cpu, *fpu_slot(cpu, 0)));{pop_s}"
        if ops[0].size == 4:
            return f"mem_w32(cpu, {ea}, (uint32_t)(int32_t)fpu_round_int(cpu, *fpu_slot(cpu, 0)));{pop_s}"
        if ops[0].size == 8:
            return f"mem_w64(cpu, {ea}, (uint64_t)fpu_round_int(cpu, *fpu_slot(cpu, 0)));{pop_s}"

    if mnem == "fxch":
        idx = ST_REGS[ops[-1].reg] if ops else 1
        return f"{{ double *_a = fpu_slot(cpu, 0); double *_b = fpu_slot(cpu, {idx}); double _t = *_a; *_a = *_b; *_b = _t; }}"

    if mnem in ("fadd", "faddp", "fiadd", "fsub", "fsubp", "fsubr", "fsubrp", "fisub", "fisubr",
                "fmul", "fmulp", "fimul", "fdiv", "fdivp", "fdivr", "fdivrp", "fidiv", "fidivr"):
        is_pop = mnem.endswith("p")
        is_int = mnem.startswith("fi")
        base_op = mnem.rstrip("p")
        if base_op.startswith("fi"):
            base_op = "f" + base_op[2:]
        is_rev = base_op.endswith("r")
        if is_rev:
            base_op = base_op[:-1]
        c_op = {"fadd": "+", "fsub": "-", "fmul": "*", "fdiv": "/"}[base_op]
        if len(ops) == 0:
            # Implicit st(1), st(0) with pop
            lhs, rhs = ("*fpu_slot(cpu, 0)", "*fpu_slot(cpu, 1)") if is_rev else ("*fpu_slot(cpu, 1)", "*fpu_slot(cpu, 0)")
            return f"{{ *fpu_slot(cpu, 1) = ({lhs}) {c_op} ({rhs}); fpu_pop(cpu); }}"
        if len(ops) == 1:
            if ops[0].type == cx86.X86_OP_MEM:
                val = fpu_read_mem(ops[0], is_int)
                lhs, rhs = (val, "*fpu_slot(cpu, 0)") if is_rev else ("*fpu_slot(cpu, 0)", val)
                return f"*fpu_slot(cpu, 0) = ({lhs}) {c_op} ({rhs});"
            idx = ST_REGS[ops[0].reg]
            if is_pop:
                # 1-operand popping form: fsubp st(i) == fsubp st(i), st(0): st(i) = st(i) op st(0)
                lhs, rhs = ("*fpu_slot(cpu, 0)", f"*fpu_slot(cpu, {idx})") if is_rev else (f"*fpu_slot(cpu, {idx})", "*fpu_slot(cpu, 0)")
                return f"{{ *fpu_slot(cpu, {idx}) = ({lhs}) {c_op} ({rhs}); fpu_pop(cpu); }}"
            lhs, rhs = (f"*fpu_slot(cpu, {idx})", "*fpu_slot(cpu, 0)") if is_rev else ("*fpu_slot(cpu, 0)", f"*fpu_slot(cpu, {idx})")
            return f"*fpu_slot(cpu, 0) = ({lhs}) {c_op} ({rhs});"
        if len(ops) == 2:
            d = ST_REGS[ops[0].reg]
            s = ST_REGS[ops[1].reg]
            lhs, rhs = (f"*fpu_slot(cpu, {s})", f"*fpu_slot(cpu, {d})") if is_rev else (f"*fpu_slot(cpu, {d})", f"*fpu_slot(cpu, {s})")
            pop_s = " fpu_pop(cpu);" if is_pop else ""
            return f"{{ *fpu_slot(cpu, {d}) = ({lhs}) {c_op} ({rhs});{pop_s} }}"

    if mnem in ("fcom", "fcomp", "fcompp", "fucom", "fucomp", "fucompp", "ficom", "ficomp"):
        is_int = mnem.startswith("fi")
        pops = 2 if mnem.endswith("pp") else (1 if mnem.endswith("p") else 0)
        if not ops:
            rhs = "*fpu_slot(cpu, 1)"
        elif ops[0].type == cx86.X86_OP_REG:
            rhs = f"*fpu_slot(cpu, {ST_REGS[ops[0].reg]})"
        else:
            rhs = fpu_read_mem(ops[0], is_int)
        pop_s = " fpu_pop(cpu);" * pops
        return f"{{ fpu_cmp(cpu, *fpu_slot(cpu, 0), {rhs});{pop_s} }}"

    if mnem == "ftst":
        return "fpu_cmp(cpu, *fpu_slot(cpu, 0), 0.0);"
    if mnem in ("fnstsw", "fstsw"):
        return write_op(ops[0], "fpu_get_sw(cpu)", 2)
    if mnem in ("fnstcw", "fstcw"):
        return write_op(ops[0], "cpu->fp_cw", 2)
    if mnem == "fldcw":
        return f"cpu->fp_cw = {read_op(ops[0], 2)};"
    if mnem in ("fnsave", "fsave"):
        ea = mem_addr_expr(ops[0])
        return f"fpu_save_state(cpu, {ea});"
    if mnem == "frstor":
        ea = mem_addr_expr(ops[0])
        return f"fpu_restore_state(cpu, {ea});"
    if mnem == "fxam":
        return "fpu_fxam(cpu);"
    if mnem == "fchs": return "*fpu_slot(cpu, 0) = -(*fpu_slot(cpu, 0));"
    if mnem == "fabs": return "*fpu_slot(cpu, 0) = fabs(*fpu_slot(cpu, 0));"
    if mnem == "fsqrt": return "*fpu_slot(cpu, 0) = sqrt(*fpu_slot(cpu, 0));"
    if mnem == "fsin": return "*fpu_slot(cpu, 0) = sin(*fpu_slot(cpu, 0));"
    if mnem == "fcos": return "*fpu_slot(cpu, 0) = cos(*fpu_slot(cpu, 0));"
    if mnem == "fsincos":
        return "{ double _v = *fpu_slot(cpu, 0); *fpu_slot(cpu, 0) = sin(_v); fpu_push(cpu, cos(_v)); }"
    if mnem == "fptan":
        return "{ *fpu_slot(cpu, 0) = tan(*fpu_slot(cpu, 0)); fpu_push(cpu, 1.0); }"
    if mnem == "fpatan":
        return "{ double _x = fpu_pop(cpu); *fpu_slot(cpu, 0) = atan2(*fpu_slot(cpu, 0), _x); }"
    if mnem == "f2xm1":
        return "*fpu_slot(cpu, 0) = exp2(*fpu_slot(cpu, 0)) - 1.0;"
    if mnem == "fyl2x":
        return "{ double _x = fpu_pop(cpu); *fpu_slot(cpu, 0) = (*fpu_slot(cpu, 0)) * log2(_x); }"
    if mnem == "fscale":
        return "*fpu_slot(cpu, 0) = ldexp(*fpu_slot(cpu, 0), (int)trunc(*fpu_slot(cpu, 1)));"
    if mnem in ("fprem", "fprem1"):
        fn = "remainder" if mnem == "fprem1" else "fmod"
        return f"{{ *fpu_slot(cpu, 0) = {fn}(*fpu_slot(cpu, 0), *fpu_slot(cpu, 1)); cpu->fp_sw &= ~0x0400u; }}"
    if mnem == "frndint":
        return "*fpu_slot(cpu, 0) = (double)fpu_round_int(cpu, *fpu_slot(cpu, 0));"
    if mnem in ("finit", "fninit"):
        return "cpu->fp_top = 0; cpu->fp_cw = 0x037Fu; cpu->fp_sw = 0;"
    if mnem in ("fnclex", "fclex"):
        return "cpu->fp_sw &= ~0x80FFu;"
    if mnem == "rdtsc":
        return "{ uint64_t _t = cpu->call_count * 100ull; cpu->eax = (uint32_t)_t; cpu->edx = (uint32_t)(_t >> 32); }"
    if mnem == "cpuid":
        return "{ if (cpu->eax == 0u) { cpu->eax = 1u; cpu->ebx = 0x756e6547u; cpu->edx = 0x49656e69u; cpu->ecx = 0x6c65746eu; } else if (cpu->eax == 1u) { cpu->eax = 0x00000650u; cpu->ebx = 0u; cpu->ecx = 0u; cpu->edx = 0x00808011u; } else { cpu->eax = 0u; cpu->ebx = 0u; cpu->ecx = 0u; cpu->edx = 0u; } }"
    if mnem == "xadd":
        sz = ops[0].size
        add_fn = {1: "op_add8", 2: "op_add16", 4: "op_add32"}[sz]
        ty = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t"}[sz]
        if ops[0].type == cx86.X86_OP_MEM:
            return f"{{ uint32_t _a = {mem_addr_expr(ops[0])}; {ty} _s = {read_op(ops[1], sz)}; {ty} _d = __atomic_fetch_add((volatile {ty} *)(cpu->mem + _a), _s, __ATOMIC_SEQ_CST); (void){add_fn}(cpu, _d, _s, 0); {write_op(ops[1], '_d', sz)} }}"
        return f"{{ {ty} _d = {read_op(ops[0], sz)}; {ty} _s = {read_op(ops[1], sz)}; {write_op(ops[0], f'{add_fn}(cpu, _d, _s, 0)', sz)} {write_op(ops[1], '_d', sz)} }}"
    if mnem == "cmpxchg":
        sz = ops[0].size
        sub_fn = {1: "op_sub8", 2: "op_sub16", 4: "op_sub32"}[sz]
        ty = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t"}[sz]
        acc_r = {1: "r8_lo(cpu->eax)", 2: "r16(cpu->eax)", 4: "cpu->eax"}[sz]
        acc_w = {1: "w8_lo(&cpu->eax, _d);", 2: "w16(&cpu->eax, _d);", 4: "cpu->eax = _d;"}[sz]
        if ops[0].type == cx86.X86_OP_MEM:
            return f"{{ uint32_t _a = {mem_addr_expr(ops[0])}; {ty} _acc = {acc_r}; {ty} _d = _acc; {ty} _s = {read_op(ops[1], sz)}; int _ok = __atomic_compare_exchange_n((volatile {ty} *)(cpu->mem + _a), &_d, _s, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); (void){sub_fn}(cpu, _acc, _d, 0); if (!_ok) {{ {acc_w} }} }}"
        return f"{{ {ty} _d = {read_op(ops[0], sz)}; {ty} _acc = {acc_r}; (void){sub_fn}(cpu, _acc, _d, 0); if (_acc == _d) {{ {write_op(ops[0], read_op(ops[1], sz), sz)} }} else {{ {acc_w} }} }}"
    if mnem == "cmpxchg8b":
        return f"{{ uint32_t _a = {mem_addr_expr(ops[0])}; uint64_t _exp = ((uint64_t)cpu->edx << 32) | cpu->eax; uint64_t _des = ((uint64_t)cpu->ecx << 32) | cpu->ebx; if (__atomic_compare_exchange_n((volatile uint64_t *)(cpu->mem + _a), &_exp, _des, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {{ cpu->eflags |= EFLAGS_ZF; }} else {{ cpu->eax = (uint32_t)_exp; cpu->edx = (uint32_t)(_exp >> 32); cpu->eflags &= ~EFLAGS_ZF; }} }}"
    if mnem == "rcr":
        sz = ops[0].size
        bits = sz * 8
        cnt = read_op(ops[1], 1) if len(ops) > 1 else "1u"
        return rmw_op(ops[0], lambda cur: f"op_rcr{bits}(cpu, {cur}, {cnt})", sz)
    if mnem == "xlatb":
        return "w8_lo(&cpu->eax, mem_r8(cpu, cpu->ebx + (uint32_t)r8_lo(cpu->eax)));"

    # x87 fcomi / fucomi / fcmov*
    if mnem in ("fcomi", "fucomi", "fcomip", "fucomip"):
        idx = ST_REGS[ops[1].reg] if len(ops) >= 2 else ST_REGS[ops[0].reg]
        pop_s = " fpu_pop(cpu);" if mnem.endswith("p") else ""
        return f"{{ fpu_cmpi(cpu, *fpu_slot(cpu, 0), *fpu_slot(cpu, {idx}));{pop_s} }}"
    if mnem.startswith("fcmov"):
        fcmov_cc = {
            "fcmovb": "cc_b(cpu)", "fcmove": "cc_e(cpu)", "fcmovbe": "cc_be(cpu)", "fcmovu": "cc_p(cpu)",
            "fcmovnb": "cc_ae(cpu)", "fcmovne": "cc_ne(cpu)", "fcmovnbe": "cc_a(cpu)", "fcmovnu": "cc_np(cpu)",
        }
        if mnem in fcmov_cc:
            idx = ST_REGS[ops[1].reg] if len(ops) >= 2 else ST_REGS[ops[0].reg]
            return f"if ({fcmov_cc[mnem]}) *fpu_slot(cpu, 0) = *fpu_slot(cpu, {idx});"

    # ---- SSE / SSE2 / MMX ----
    if mnem in ("emms", "femms", "lfence", "mfence", "sfence", "prefetch", "prefetchw", "pause"):
        return "/* " + mnem + " */"
    if mnem == "ldmxcsr":
        return f"cpu->mxcsr = {read_op(ops[0], 4)};"
    if mnem == "stmxcsr":
        return write_op(ops[0], "cpu->mxcsr", 4)

    def xmm_r(op): return f"cpu->xmm[{XMM_REGS[op.reg]}]"
    def mm_r(op):  return f"cpu->mm[{MM_REGS[op.reg]}]"
    def read_xmm(op):
        if op.type == cx86.X86_OP_REG: return xmm_r(op)
        return f"mem_r128(cpu, {mem_addr_expr(op)})"
    def read_mm(op):
        if op.type == cx86.X86_OP_REG: return mm_r(op)
        return f"mem_rmm(cpu, {mem_addr_expr(op)})"
    def read_ss(op):
        if op.type == cx86.X86_OP_REG: return f"{xmm_r(op)}.f[0]"
        return f"mem_rf32(cpu, {mem_addr_expr(op)})"
    def read_sd(op):
        if op.type == cx86.X86_OP_REG: return f"{xmm_r(op)}.d[0]"
        return f"mem_rf64(cpu, {mem_addr_expr(op)})"

    if mnem == "movss":
        d, s = ops[0], ops[1]
        if d.type == cx86.X86_OP_REG and s.type == cx86.X86_OP_REG:
            return f"{xmm_r(d)}.u32[0] = {xmm_r(s)}.u32[0];"
        if d.type == cx86.X86_OP_REG:
            return f"{{ {xmm_r(d)}.u64[0] = 0; {xmm_r(d)}.u64[1] = 0; {xmm_r(d)}.u32[0] = mem_r32(cpu, {mem_addr_expr(s)}); }}"
        return f"mem_w32(cpu, {mem_addr_expr(d)}, {xmm_r(s)}.u32[0]);"
    if mnem == "movsd" and len(ops) == 2:
        d, s = ops[0], ops[1]
        if d.type == cx86.X86_OP_REG and s.type == cx86.X86_OP_REG:
            return f"{xmm_r(d)}.u64[0] = {xmm_r(s)}.u64[0];"
        if d.type == cx86.X86_OP_REG:
            return f"{{ {xmm_r(d)}.u64[0] = mem_r64(cpu, {mem_addr_expr(s)}); {xmm_r(d)}.u64[1] = 0; }}"
        return f"mem_w64(cpu, {mem_addr_expr(d)}, {xmm_r(s)}.u64[0]);"
    if mnem in ("movaps", "movups", "movapd", "movupd", "movntps", "movntpd", "movdqa", "movdqu", "movntdq"):
        d, s = ops[0], ops[1]
        if d.type == cx86.X86_OP_REG:
            return f"{xmm_r(d)} = {read_xmm(s)};"
        return f"mem_w128(cpu, {mem_addr_expr(d)}, {xmm_r(s)});"
    if mnem in ("movlps", "movlpd"):
        d, s = ops[0], ops[1]
        if d.type == cx86.X86_OP_REG:
            return f"{xmm_r(d)}.u64[0] = mem_r64(cpu, {mem_addr_expr(s)});"
        return f"mem_w64(cpu, {mem_addr_expr(d)}, {xmm_r(s)}.u64[0]);"
    if mnem in ("movhps", "movhpd"):
        d, s = ops[0], ops[1]
        if d.type == cx86.X86_OP_REG:
            return f"{xmm_r(d)}.u64[1] = mem_r64(cpu, {mem_addr_expr(s)});"
        return f"mem_w64(cpu, {mem_addr_expr(d)}, {xmm_r(s)}.u64[1]);"
    if mnem == "movhlps":
        return f"{xmm_r(ops[0])}.u64[0] = {xmm_r(ops[1])}.u64[1];"
    if mnem == "movlhps":
        return f"{xmm_r(ops[0])}.u64[1] = {xmm_r(ops[1])}.u64[0];"
    if mnem == "movd":
        d, s = ops[0], ops[1]
        if d.type == cx86.X86_OP_REG and d.reg in XMM_REGS:
            return f"{{ {xmm_r(d)}.u64[0] = 0; {xmm_r(d)}.u64[1] = 0; {xmm_r(d)}.u32[0] = {read_op(s, 4)}; }}"
        if d.type == cx86.X86_OP_REG and d.reg in MM_REGS:
            return f"{mm_r(d)}.u64 = (uint64_t){read_op(s, 4)};"
        if s.reg in XMM_REGS:
            return write_op(d, f"{xmm_r(s)}.u32[0]", 4)
        return write_op(d, f"{mm_r(s)}.u32[0]", 4)
    if mnem in ("movq", "movntq"):
        d, s = ops[0], ops[1]
        if d.type == cx86.X86_OP_REG and d.reg in XMM_REGS:
            src = f"{xmm_r(s)}.u64[0]" if s.type == cx86.X86_OP_REG else f"mem_r64(cpu, {mem_addr_expr(s)})"
            return f"{{ {xmm_r(d)}.u64[0] = {src}; {xmm_r(d)}.u64[1] = 0; }}"
        if s.type == cx86.X86_OP_REG and s.reg in XMM_REGS:
            return f"mem_w64(cpu, {mem_addr_expr(d)}, {xmm_r(s)}.u64[0]);"
        if d.type == cx86.X86_OP_REG:
            return f"{mm_r(d)} = {read_mm(s)};"
        return f"mem_wmm(cpu, {mem_addr_expr(d)}, {mm_r(s)});"

    if mnem in ("comiss", "ucomiss"):
        return f"sse_comiss(cpu, {xmm_r(ops[0])}.f[0], {read_ss(ops[1])});"
    if mnem in ("comisd", "ucomisd"):
        return f"sse_comisd(cpu, {xmm_r(ops[0])}.d[0], {read_sd(ops[1])});"

    if mnem == "cvtsi2ss":
        return f"{xmm_r(ops[0])}.f[0] = (float)(int32_t){read_op(ops[1], 4)};"
    if mnem == "cvtsi2sd":
        return f"{xmm_r(ops[0])}.d[0] = (double)(int32_t){read_op(ops[1], 4)};"
    if mnem == "cvttss2si":
        return write_op(ops[0], f"(uint32_t)(int32_t){read_ss(ops[1])}", 4)
    if mnem == "cvtss2si":
        return write_op(ops[0], f"(uint32_t)(int32_t)nearbyintf({read_ss(ops[1])})", 4)
    if mnem == "cvttsd2si":
        return write_op(ops[0], f"(uint32_t)(int32_t){read_sd(ops[1])}", 4)
    if mnem == "cvtsd2si":
        return write_op(ops[0], f"(uint32_t)(int32_t)nearbyint({read_sd(ops[1])})", 4)
    if mnem == "cvtss2sd":
        return f"{xmm_r(ops[0])}.d[0] = (double){read_ss(ops[1])};"
    if mnem == "cvtsd2ss":
        return f"{xmm_r(ops[0])}.f[0] = (float){read_sd(ops[1])};"
    if mnem == "cvtps2pd":
        d, s = xmm_r(ops[0]), read_xmm(ops[1]) if ops[1].type == cx86.X86_OP_REG else None
        if s:
            return f"{{ RecompXmm _s = {s}; {d}.d[0] = (double)_s.f[0]; {d}.d[1] = (double)_s.f[1]; }}"
        return f"{{ uint32_t _a = {mem_addr_expr(ops[1])}; {d}.d[0] = (double)mem_rf32(cpu, _a); {d}.d[1] = (double)mem_rf32(cpu, _a + 4u); }}"
    if mnem == "cvtpd2ps":
        return f"{{ RecompXmm _s = {read_xmm(ops[1])}; {xmm_r(ops[0])}.f[0] = (float)_s.d[0]; {xmm_r(ops[0])}.f[1] = (float)_s.d[1]; {xmm_r(ops[0])}.u64[1] = 0; }}"
    if mnem == "cvtdq2ps":
        return f"{{ RecompXmm _s = {read_xmm(ops[1])}; for (int _i = 0; _i < 4; _i++) {xmm_r(ops[0])}.f[_i] = (float)_s.i32[_i]; }}"
    if mnem in ("cvtps2dq", "cvttps2dq"):
        fn = "(int32_t)" if mnem == "cvttps2dq" else "(int32_t)nearbyintf"
        return f"{{ RecompXmm _s = {read_xmm(ops[1])}; for (int _i = 0; _i < 4; _i++) {xmm_r(ops[0])}.i32[_i] = {fn}(_s.f[_i]); }}"

    # Scalar SSE/SSE2 arithmetic
    sse_sc_bin = {"add": "+", "sub": "-", "mul": "*", "div": "/"}
    if len(mnem) >= 4 and mnem[-2:] in ("ss", "sd") and mnem[:-2] in ("add", "sub", "mul", "div", "min", "max", "sqrt", "rsqrt", "rcp"):
        opk, suf = mnem[:-2], mnem[-2:]
        d = xmm_r(ops[0])
        is_d = (suf == "sd")
        flds = "d[0]" if is_d else "f[0]"
        src = read_sd(ops[1]) if is_d else read_ss(ops[1])
        if opk in sse_sc_bin:
            return f"{d}.{flds} = {d}.{flds} {sse_sc_bin[opk]} {src};"
        if opk == "min":
            return f"{{ {'double' if is_d else 'float'} _b = {src}; {d}.{flds} = ({d}.{flds} < _b) ? {d}.{flds} : _b; }}"
        if opk == "max":
            return f"{{ {'double' if is_d else 'float'} _b = {src}; {d}.{flds} = ({d}.{flds} > _b) ? {d}.{flds} : _b; }}"
        if opk == "sqrt":
            return f"{d}.{flds} = {'sqrt' if is_d else 'sqrtf'}({src});"
        if opk == "rsqrt":
            return f"{d}.{flds} = 1.0f / sqrtf({src});"
        if opk == "rcp":
            return f"{d}.{flds} = 1.0f / ({src});"

    # Packed SSE/SSE2 arithmetic & bitwise
    if len(mnem) >= 4 and mnem[-2:] in ("ps", "pd") and mnem[:-2] in ("add", "sub", "mul", "div", "min", "max", "sqrt", "rsqrt", "rcp", "and", "andn", "or", "xor"):
        opk, suf = mnem[:-2], mnem[-2:]
        d = xmm_r(ops[0])
        src = read_xmm(ops[1])
        if opk in ("and", "andn", "or", "xor"):
            bop = {"and": "&", "or": "|", "xor": "^"}
            if opk == "andn":
                return f"{{ RecompXmm _s = {src}; {d}.u64[0] = (~{d}.u64[0]) & _s.u64[0]; {d}.u64[1] = (~{d}.u64[1]) & _s.u64[1]; }}"
            return f"{{ RecompXmm _s = {src}; {d}.u64[0] {bop[opk]}= _s.u64[0]; {d}.u64[1] {bop[opk]}= _s.u64[1]; }}"
        n = 2 if suf == "pd" else 4
        fl = "d" if suf == "pd" else "f"
        if opk in sse_sc_bin:
            return f"{{ RecompXmm _s = {src}; for (int _i = 0; _i < {n}; _i++) {d}.{fl}[_i] {sse_sc_bin[opk]}= _s.{fl}[_i]; }}"
        if opk == "min":
            return f"{{ RecompXmm _s = {src}; for (int _i = 0; _i < {n}; _i++) {d}.{fl}[_i] = ({d}.{fl}[_i] < _s.{fl}[_i]) ? {d}.{fl}[_i] : _s.{fl}[_i]; }}"
        if opk == "max":
            return f"{{ RecompXmm _s = {src}; for (int _i = 0; _i < {n}; _i++) {d}.{fl}[_i] = ({d}.{fl}[_i] > _s.{fl}[_i]) ? {d}.{fl}[_i] : _s.{fl}[_i]; }}"
        if opk == "sqrt":
            fn = "sqrt" if suf == "pd" else "sqrtf"
            return f"{{ RecompXmm _s = {src}; for (int _i = 0; _i < {n}; _i++) {d}.{fl}[_i] = {fn}(_s.{fl}[_i]); }}"
        if opk == "rsqrt":
            return f"{{ RecompXmm _s = {src}; for (int _i = 0; _i < 4; _i++) {d}.f[_i] = 1.0f / sqrtf(_s.f[_i]); }}"
        if opk == "rcp":
            return f"{{ RecompXmm _s = {src}; for (int _i = 0; _i < 4; _i++) {d}.f[_i] = 1.0f / _s.f[_i]; }}"

    if mnem == "shufps":
        return f"{xmm_r(ops[0])} = sse_shufps({xmm_r(ops[0])}, {read_xmm(ops[1])}, 0x{ops[2].imm & 0xFF:02x}u);"
    if mnem == "shufpd":
        return f"{xmm_r(ops[0])} = sse_shufpd({xmm_r(ops[0])}, {read_xmm(ops[1])}, 0x{ops[2].imm & 0xFF:02x}u);"
    if mnem == "unpcklps":
        return f"{{ RecompXmm _a = {xmm_r(ops[0])}, _b = {read_xmm(ops[1])}; {xmm_r(ops[0])}.u32[0]=_a.u32[0]; {xmm_r(ops[0])}.u32[1]=_b.u32[0]; {xmm_r(ops[0])}.u32[2]=_a.u32[1]; {xmm_r(ops[0])}.u32[3]=_b.u32[1]; }}"
    if mnem == "unpckhps":
        return f"{{ RecompXmm _a = {xmm_r(ops[0])}, _b = {read_xmm(ops[1])}; {xmm_r(ops[0])}.u32[0]=_a.u32[2]; {xmm_r(ops[0])}.u32[1]=_b.u32[2]; {xmm_r(ops[0])}.u32[2]=_a.u32[3]; {xmm_r(ops[0])}.u32[3]=_b.u32[3]; }}"
    if mnem == "unpcklpd":
        return f"{xmm_r(ops[0])}.u64[1] = ({read_xmm(ops[1])}).u64[0];"
    if mnem == "unpckhpd":
        return f"{{ RecompXmm _a = {xmm_r(ops[0])}, _b = {read_xmm(ops[1])}; {xmm_r(ops[0])}.u64[0]=_a.u64[1]; {xmm_r(ops[0])}.u64[1]=_b.u64[1]; }}"
    if mnem == "cmpps":
        p = ops[2].imm & 7
        return f"{{ RecompXmm _s = {read_xmm(ops[1])}; for (int _i = 0; _i < 4; _i++) {xmm_r(ops[0])}.u32[_i] = sse_cmp_f32({xmm_r(ops[0])}.f[_i], _s.f[_i], {p}u); }}"
    if mnem == "cmppd":
        p = ops[2].imm & 7
        return f"{{ RecompXmm _s = {read_xmm(ops[1])}; for (int _i = 0; _i < 2; _i++) {xmm_r(ops[0])}.u64[_i] = sse_cmp_f64({xmm_r(ops[0])}.d[_i], _s.d[_i], {p}u); }}"
    if mnem == "cmpss":
        return f"{xmm_r(ops[0])}.u32[0] = sse_cmp_f32({xmm_r(ops[0])}.f[0], {read_ss(ops[1])}, {ops[2].imm & 7}u);"
    if mnem == "cmpsd" and len(ops) == 3:
        return f"{xmm_r(ops[0])}.u64[0] = sse_cmp_f64({xmm_r(ops[0])}.d[0], {read_sd(ops[1])}, {ops[2].imm & 7}u);"
    if mnem == "movmskps":
        return f"{{ RecompXmm _s = {xmm_r(ops[1])}; uint32_t _m = ((_s.u32[0]>>31)&1u) | (((_s.u32[1]>>31)&1u)<<1) | (((_s.u32[2]>>31)&1u)<<2) | (((_s.u32[3]>>31)&1u)<<3); {write_op(ops[0], '_m', 4)} }}"
    if mnem == "movmskpd":
        return f"{{ RecompXmm _s = {xmm_r(ops[1])}; uint32_t _m = (uint32_t)(((_s.u64[0]>>63)&1u) | (((_s.u64[1]>>63)&1u)<<1)); {write_op(ops[0], '_m', 4)} }}"

    # MMX / SSE2 packed integer ops
    if ops and ops[0].type == cx86.X86_OP_REG and (ops[0].reg in MM_REGS or ops[0].reg in XMM_REGS):
        is_x = ops[0].reg in XMM_REGS
        d = xmm_r(ops[0]) if is_x else mm_r(ops[0])
        vt = "RecompXmm" if is_x else "RecompMm"
        rd_s = (lambda o: read_xmm(o)) if is_x else (lambda o: read_mm(o))
        nw = 8 if is_x else 4
        nd = 4 if is_x else 2
        nb = 16 if is_x else 8
        if mnem in ("pxor", "por", "pand", "pandn"):
            if is_x:
                if mnem == "pandn": return f"{{ RecompXmm _s = {rd_s(ops[1])}; {d}.u64[0] = (~{d}.u64[0]) & _s.u64[0]; {d}.u64[1] = (~{d}.u64[1]) & _s.u64[1]; }}"
                op_c = {"pxor": "^", "por": "|", "pand": "&"}[mnem]
                return f"{{ RecompXmm _s = {rd_s(ops[1])}; {d}.u64[0] {op_c}= _s.u64[0]; {d}.u64[1] {op_c}= _s.u64[1]; }}"
            else:
                if mnem == "pandn": return f"{d}.u64 = (~{d}.u64) & ({rd_s(ops[1])}).u64;"
                op_c = {"pxor": "^", "por": "|", "pand": "&"}[mnem]
                return f"{d}.u64 {op_c}= ({rd_s(ops[1])}).u64;"
        if mnem == "paddw":   return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nw};_i++) {d}.u16[_i] = (uint16_t)({d}.u16[_i] + _s.u16[_i]); }}"
        if mnem == "psubw":   return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nw};_i++) {d}.u16[_i] = (uint16_t)({d}.u16[_i] - _s.u16[_i]); }}"
        if mnem == "paddb":   return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nb};_i++) {d}.u8[_i] = (uint8_t)({d}.u8[_i] + _s.u8[_i]); }}"
        if mnem == "psubb":   return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nb};_i++) {d}.u8[_i] = (uint8_t)({d}.u8[_i] - _s.u8[_i]); }}"
        if mnem == "paddd":   return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nd};_i++) {d}.u32[_i] += _s.u32[_i]; }}"
        if mnem == "psubd":   return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nd};_i++) {d}.u32[_i] -= _s.u32[_i]; }}"
        if mnem == "paddsw":  return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nw};_i++) {d}.i16[_i] = sat_i16((int32_t){d}.i16[_i] + (int32_t)_s.i16[_i]); }}"
        if mnem == "psubsw":  return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nw};_i++) {d}.i16[_i] = sat_i16((int32_t){d}.i16[_i] - (int32_t)_s.i16[_i]); }}"
        if mnem == "paddusb": return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nb};_i++) {{ uint32_t _t = (uint32_t){d}.u8[_i] + (uint32_t)_s.u8[_i]; {d}.u8[_i] = (_t > 255u) ? 255u : (uint8_t)_t; }} }}"
        if mnem == "psubusb": return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nb};_i++) {{ int32_t _t = (int32_t){d}.u8[_i] - (int32_t)_s.u8[_i]; {d}.u8[_i] = (_t < 0) ? 0u : (uint8_t)_t; }} }}"
        if mnem == "pmullw":  return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nw};_i++) {d}.i16[_i] = (int16_t)({d}.i16[_i] * _s.i16[_i]); }}"
        if mnem == "pmulhw":  return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nw};_i++) {d}.i16[_i] = (int16_t)(((int32_t){d}.i16[_i] * (int32_t)_s.i16[_i]) >> 16); }}"
        if mnem == "pmulhuw": return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nw};_i++) {d}.u16[_i] = (uint16_t)(((uint32_t){d}.u16[_i] * (uint32_t)_s.u16[_i]) >> 16); }}"
        if mnem == "pminsw":  return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nw};_i++) {d}.i16[_i] = ({d}.i16[_i] < _s.i16[_i]) ? {d}.i16[_i] : _s.i16[_i]; }}"
        if mnem == "pmaxsw":  return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nw};_i++) {d}.i16[_i] = ({d}.i16[_i] > _s.i16[_i]) ? {d}.i16[_i] : _s.i16[_i]; }}"
        if mnem == "pminub":  return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nb};_i++) {d}.u8[_i] = ({d}.u8[_i] < _s.u8[_i]) ? {d}.u8[_i] : _s.u8[_i]; }}"
        if mnem == "pmaxub":  return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nb};_i++) {d}.u8[_i] = ({d}.u8[_i] > _s.u8[_i]) ? {d}.u8[_i] : _s.u8[_i]; }}"
        if mnem == "pcmpgtw": return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nw};_i++) {d}.u16[_i] = ({d}.i16[_i] > _s.i16[_i]) ? 0xFFFFu : 0u; }}"
        if mnem == "pcmpeqw": return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nw};_i++) {d}.u16[_i] = ({d}.u16[_i] == _s.u16[_i]) ? 0xFFFFu : 0u; }}"
        if mnem == "pcmpgtd": return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nd};_i++) {d}.u32[_i] = ({d}.i32[_i] > _s.i32[_i]) ? 0xFFFFFFFFu : 0u; }}"
        if mnem == "pcmpeqd": return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nd};_i++) {d}.u32[_i] = ({d}.u32[_i] == _s.u32[_i]) ? 0xFFFFFFFFu : 0u; }}"
        if mnem == "pcmpeqb": return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nb};_i++) {d}.u8[_i] = ({d}.u8[_i] == _s.u8[_i]) ? 0xFFu : 0u; }}"
        if mnem == "pcmpgtb": return f"{{ {vt} _s = {rd_s(ops[1])}; for (int _i=0;_i<{nb};_i++) {d}.u8[_i] = ({d}.i8[_i] > _s.i8[_i]) ? 0xFFu : 0u; }}"
        if mnem == "punpcklwd": return f"{{ {vt} _a = {d}, _b = {rd_s(ops[1])}; for (int _i=0;_i<{nw//2};_i++) {{ {d}.u16[_i*2]=_a.u16[_i]; {d}.u16[_i*2+1]=_b.u16[_i]; }} }}"
        if mnem == "punpckhwd": return f"{{ {vt} _a = {d}, _b = {rd_s(ops[1])}; for (int _i=0;_i<{nw//2};_i++) {{ {d}.u16[_i*2]=_a.u16[_i+{nw//2}]; {d}.u16[_i*2+1]=_b.u16[_i+{nw//2}]; }} }}"
        if mnem == "punpckldq": return f"{{ {vt} _a = {d}, _b = {rd_s(ops[1])}; for (int _i=0;_i<{nd//2};_i++) {{ {d}.u32[_i*2]=_a.u32[_i]; {d}.u32[_i*2+1]=_b.u32[_i]; }} }}"
        if mnem == "punpckhdq": return f"{{ {vt} _a = {d}, _b = {rd_s(ops[1])}; for (int _i=0;_i<{nd//2};_i++) {{ {d}.u32[_i*2]=_a.u32[_i+{nd//2}]; {d}.u32[_i*2+1]=_b.u32[_i+{nd//2}]; }} }}"
        if mnem == "punpcklbw": return f"{{ {vt} _a = {d}, _b = {rd_s(ops[1])}; for (int _i=0;_i<{nb//2};_i++) {{ {d}.u8[_i*2]=_a.u8[_i]; {d}.u8[_i*2+1]=_b.u8[_i]; }} }}"
        if mnem == "punpckhbw": return f"{{ {vt} _a = {d}, _b = {rd_s(ops[1])}; for (int _i=0;_i<{nb//2};_i++) {{ {d}.u8[_i*2]=_a.u8[_i+{nb//2}]; {d}.u8[_i*2+1]=_b.u8[_i+{nb//2}]; }} }}"
        if mnem in ("psrlw", "psllw", "psraw", "psrld", "pslld", "psrad", "psrlq", "psllq"):
            cnt = f"{ops[1].imm & 0xFF}u" if ops[1].type == cx86.X86_OP_IMM else f"({rd_s(ops[1])}).u32[0]"
            if mnem == "psrlw": return f"{{ uint32_t _c = {cnt}; for (int _i=0;_i<{nw};_i++) {d}.u16[_i] = (_c < 16u) ? (uint16_t)({d}.u16[_i] >> _c) : 0u; }}"
            if mnem == "psllw": return f"{{ uint32_t _c = {cnt}; for (int _i=0;_i<{nw};_i++) {d}.u16[_i] = (_c < 16u) ? (uint16_t)({d}.u16[_i] << _c) : 0u; }}"
            if mnem == "psraw": return f"{{ uint32_t _c = {cnt}; if (_c > 15u) _c = 15u; for (int _i=0;_i<{nw};_i++) {d}.i16[_i] = (int16_t)({d}.i16[_i] >> _c); }}"
            if mnem == "psrld": return f"{{ uint32_t _c = {cnt}; for (int _i=0;_i<{nd};_i++) {d}.u32[_i] = (_c < 32u) ? ({d}.u32[_i] >> _c) : 0u; }}"
            if mnem == "pslld": return f"{{ uint32_t _c = {cnt}; for (int _i=0;_i<{nd};_i++) {d}.u32[_i] = (_c < 32u) ? ({d}.u32[_i] << _c) : 0u; }}"
            if mnem == "psrad": return f"{{ uint32_t _c = {cnt}; if (_c > 31u) _c = 31u; for (int _i=0;_i<{nd};_i++) {d}.i32[_i] = ({d}.i32[_i] >> _c); }}"
            if mnem == "psrlq":
                if vt == "RecompXmm": return f"{{ uint32_t _c = {cnt}; for (int _i=0;_i<2;_i++) {d}.u64[_i] = (_c < 64u) ? ({d}.u64[_i] >> _c) : 0ull; }}"
                return f"{{ uint32_t _c = {cnt}; {d}.u64 = (_c < 64u) ? ({d}.u64 >> _c) : 0ull; }}"
            if mnem == "psllq":
                if vt == "RecompXmm": return f"{{ uint32_t _c = {cnt}; for (int _i=0;_i<2;_i++) {d}.u64[_i] = (_c < 64u) ? ({d}.u64[_i] << _c) : 0ull; }}"
                return f"{{ uint32_t _c = {cnt}; {d}.u64 = (_c < 64u) ? ({d}.u64 << _c) : 0ull; }}"
        if mnem == "pshufd":
            imm = ops[2].imm & 0xFF
            return f"{{ RecompXmm _s = {rd_s(ops[1])}; {d}.u32[0]=_s.u32[{imm&3}]; {d}.u32[1]=_s.u32[{(imm>>2)&3}]; {d}.u32[2]=_s.u32[{(imm>>4)&3}]; {d}.u32[3]=_s.u32[{(imm>>6)&3}]; }}"
        if mnem == "pshufw":
            imm = ops[2].imm & 0xFF
            return f"{{ RecompMm _s = {rd_s(ops[1])}; {d}.u16[0]=_s.u16[{imm&3}]; {d}.u16[1]=_s.u16[{(imm>>2)&3}]; {d}.u16[2]=_s.u16[{(imm>>4)&3}]; {d}.u16[3]=_s.u16[{(imm>>6)&3}]; }}"
        if mnem == "packuswb":
            return f"{{ {vt} _a = {d}, _b = {rd_s(ops[1])}; for (int _i=0;_i<{nw};_i++) {{ int16_t _v = _a.i16[_i]; {d}.u8[_i] = _v < 0 ? 0 : (_v > 255 ? 255 : (uint8_t)_v); _v = _b.i16[_i]; {d}.u8[_i+{nw}] = _v < 0 ? 0 : (_v > 255 ? 255 : (uint8_t)_v); }} }}"
        if mnem == "packsswb":
            return f"{{ {vt} _a = {d}, _b = {rd_s(ops[1])}; for (int _i=0;_i<{nw};_i++) {{ int16_t _v = _a.i16[_i]; {d}.i8[_i] = _v < -128 ? -128 : (_v > 127 ? 127 : (int8_t)_v); _v = _b.i16[_i]; {d}.i8[_i+{nw}] = _v < -128 ? -128 : (_v > 127 ? 127 : (int8_t)_v); }} }}"
        if mnem == "packssdw":
            return f"{{ {vt} _a = {d}, _b = {rd_s(ops[1])}; for (int _i=0;_i<{nd};_i++) {{ {d}.i16[_i] = sat_i16(_a.i32[_i]); {d}.i16[_i+{nd}] = sat_i16(_b.i32[_i]); }} }}"
        if mnem == "pmaddwd":
            return f"{{ {vt} _a = {d}, _b = {rd_s(ops[1])}; for (int _i=0;_i<{nd};_i++) {d}.i32[_i] = (int32_t)_a.i16[_i*2]*(int32_t)_b.i16[_i*2] + (int32_t)_a.i16[_i*2+1]*(int32_t)_b.i16[_i*2+1]; }}"

    # Fallback
    unimpl_counts[mnem] += 1
    esc = f"{ins.mnemonic} {ins.op_str}".replace('"', '\\"')
    return f"recomp_unimplemented(cpu, 0x{pc:08x}u, \"{esc}\"); return;"


SETJMP3_VA = 0
LONGJMP_VA = 0

# ---------------------------------------------------------------------------
# Whole-binary discovery & code generation
# ---------------------------------------------------------------------------
def discover_and_lift(pe_specs, out_dir: Path, num_chunks: int = 16):
    global SETJMP3_VA, LONGJMP_VA
    t0 = time.time()
    pes = [load_pe(path, ov_base) for (path, ov_base) in pe_specs]
    SETJMP3_VA = 0
    LONGJMP_VA = 0
    _sj_pat = b"\x8b\x54\x24\x04\x89\x2a\x89\x5a\x04\x89\x7a\x08\x89\x72\x0c"
    _lj_pat = b"\x8b\x5c\x24\x04\x8b\x2b\x8b\x73\x18\x64\x3b"
    for p in pes:
        img = bytes(p["image"])
        for lo, hi in p["code_ranges"]:
            s_off = lo - p["base"]
            e_off = hi - p["base"]
            if not SETJMP3_VA:
                idx = img.find(_sj_pat, s_off, e_off)
                if idx >= 0:
                    SETJMP3_VA = p["base"] + idx
            if not LONGJMP_VA:
                idx = img.find(_lj_pat, s_off, e_off)
                if idx >= 0:
                    LONGJMP_VA = p["base"] + idx
    if SETJMP3_VA or LONGJMP_VA:
        print(f"[lift] Detected MSVC6 setjmp3=0x{SETJMP3_VA:08x} longjmp=0x{LONGJMP_VA:08x}")
    code_ranges = []
    iat = {}
    for p in pes:
        code_ranges.extend(p["code_ranges"])
        iat.update(p["iat"])

    def find_pe(addr: int):
        for p in pes:
            if p["base"] <= addr < p["base"] + p["size"]:
                return p
        return None

    def rd_u32_any(addr: int):
        p = find_pe(addr)
        if p is None:
            return None
        return rd_u32(p["image"], p["base"], addr)

    md = None
    if not USE_PURE:
        md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
        md.detail = True

    ins_cache = {}
    def disasm_one(addr: int):
        if addr in ins_cache:
            return ins_cache[addr]
        p = find_pe(addr)
        if p is None:
            return None
        off = addr - p["base"]
        image = p["image"]
        if off < 0 or off >= len(image):
            return None
        if USE_PURE:
            ins = cx86.decode_one(image, off, addr)
            if ins is not None:
                ins_cache[addr] = ins
                return ins
            return None
        for ins in md.disasm(image[off : off + 16], addr, count=1):
            ins_cache[addr] = ins
            return ins
        return None

    # Pass 1: Recursive descent + switch table recovery (including mov reg, [idx*4+tbl]; jmp reg)
    funcs = set()
    queue = collections.deque()
    for p in pes:
        if in_ranges(p["entry"], code_ranges) and p["entry"] not in funcs:
            funcs.add(p["entry"])
            queue.append(p["entry"])
        for exp_va in p["exports"]:
            if exp_va not in funcs:
                funcs.add(exp_va)
                queue.append(exp_va)
    visited_global = set()
    switch_targets = {}  # jmp_addr -> list of targets
    code_ptrs = set()

    def scan_switch_table(tbl: int, mod_ranges, allow_neg: bool = False):
        targets = []
        if allow_neg:
            for idx in range(-32, 0):
                t = rd_u32_any(tbl + idx * 4)
                if t is not None and in_ranges(t, mod_ranges):
                    targets.append(t)
        started = False
        for idx in range(512):
            t = rd_u32_any(tbl + idx * 4)
            if t is None or not in_ranges(t, mod_ranges):
                if not started and idx < 64:
                    continue
                break
            started = True
            targets.append(t)
        return targets

    def explore_from(start: int):
        start_pe = find_pe(start)
        mod_ranges = start_pe["code_ranges"] if start_pe else code_ranges
        work = collections.deque([start])
        prev_mov_tbl = {}  # reg -> table_addr (persists across blocks in function)
        while work:
            pc = work.popleft()
            while pc not in visited_global and in_ranges(pc, mod_ranges):
                ins = disasm_one(pc)
                if ins is None:
                    break
                visited_global.add(pc)
                mnem = ins.mnemonic
                ops = ins.operands

                if mnem in ("mov", "push", "lea"):
                    for op in ops:
                        if op.type == cx86.X86_OP_IMM:
                            v = op.imm & 0xFFFFFFFF
                            if in_ranges(v, mod_ranges):
                                code_ptrs.add(v)

                # Track mov reg, [idx*4 + tbl] for subsequent jmp reg
                if (
                    mnem == "mov"
                    and len(ops) == 2
                    and ops[0].type == cx86.X86_OP_REG
                    and ops[1].type == cx86.X86_OP_MEM
                    and ops[1].mem.scale == 4
                    and ops[1].mem.disp != 0
                ):
                    prev_mov_tbl[ops[0].reg] = ops[1].mem.disp & 0xFFFFFFFF
                elif (
                    mnem == "mov"
                    and len(ops) == 2
                    and ops[0].type == cx86.X86_OP_REG
                    and ops[1].type == cx86.X86_OP_REG
                    and ops[1].reg in prev_mov_tbl
                ):
                    prev_mov_tbl[ops[0].reg] = prev_mov_tbl[ops[1].reg]

                if mnem in ("ret", "retn", "retf", "iret", "ud2", "int3"):
                    break
                if mnem == "call":
                    if ops and ops[0].type == cx86.X86_OP_IMM:
                        t = ops[0].imm & 0xFFFFFFFF
                        if t != ins.address + ins.size and in_ranges(t, mod_ranges) and t not in funcs:
                            funcs.add(t)
                            queue.append(t)
                    elif (
                        ops
                        and ops[0].type == cx86.X86_OP_MEM
                        and ops[0].mem.base == 0
                        and ops[0].mem.index == 0
                    ):
                        slot = ops[0].mem.disp & 0xFFFFFFFF
                        if slot not in iat:
                            t = rd_u32_any(slot)
                            if t is not None and in_ranges(t, mod_ranges) and t not in funcs:
                                funcs.add(t)
                                queue.append(t)
                    pc = ins.address + ins.size
                    continue
                if mnem == "jmp":
                    if ops and ops[0].type == cx86.X86_OP_IMM:
                        t = ops[0].imm & 0xFFFFFFFF
                        if in_ranges(t, mod_ranges):
                            work.append(t)
                    elif ops and ops[0].type == cx86.X86_OP_MEM and ops[0].mem.scale == 4 and ops[0].mem.disp != 0:
                        tbl = ops[0].mem.disp & 0xFFFFFFFF
                        tgts = scan_switch_table(tbl, mod_ranges, allow_neg=True)
                        if tgts:
                            switch_targets[pc] = tgts
                            for t in tgts:
                                work.append(t)
                    elif ops and ops[0].type == cx86.X86_OP_REG and ops[0].reg in prev_mov_tbl:
                        tbl = prev_mov_tbl[ops[0].reg]
                        tgts = scan_switch_table(tbl, mod_ranges, allow_neg=False)
                        if tgts:
                            switch_targets[pc] = tgts
                            for t in tgts:
                                work.append(t)
                    break
                if mnem.startswith("j") or mnem in ("loop", "loope", "loopne", "jecxz"):
                    if ops and ops[0].type == cx86.X86_OP_IMM:
                        t = ops[0].imm & 0xFFFFFFFF
                        if in_ranges(t, mod_ranges):
                            work.append(t)
                pc = ins.address + ins.size

    while queue:
        explore_from(queue.popleft())

    # Pass 2: Seed callbacks/vtables/CRT init pointers from immediates and data sections
    covered_bytes = set()
    for pc in visited_global:
        ins = ins_cache.get(pc)
        if ins:
            for b in range(pc, pc + ins.size):
                covered_bytes.add(b)

    all_switch_targets = set()
    for tgts in switch_targets.values():
        all_switch_targets.update(tgts)

    def looks_like_prologue(addr: int) -> bool:
        if addr in all_switch_targets:
            return False
        p = find_pe(addr)
        if p is None:
            return False
        image = p["image"]
        off = addr - p["base"]
        if off < 1 or off + 4 > len(image):
            return False
        if addr in visited_global:
            # Only allow splitting at an already-visited instruction if it sits on a clean boundary
            prev_b = image[off - 1]
            return (addr & 0xF) == 0 or prev_b in (0xC3, 0xCC, 0x90)
        if addr in covered_bytes:
            return False
        prev_b = image[off - 1]
        if prev_b in (0xC3, 0xCC):
            return True
        if off >= 3 and image[off - 3] == 0xC2 and image[off - 1] == 0x00:
            return True
        if (addr & 0xF) == 0:
            return True
        b0, b1, b2 = image[off], image[off + 1], image[off + 2]
        if b0 == 0x55 and b1 == 0x8B and b2 == 0xEC: return True
        if b0 == 0x6A and b1 == 0xFF and b2 == 0x68: return True
        if (b0 == 0x83 and b1 == 0xEC) or (b0 == 0x81 and b1 == 0xEC): return True
        if b0 in (0x50, 0x51, 0x52, 0x53, 0x55, 0x56, 0x57) and (
            b1 in (0x50, 0x51, 0x52, 0x53, 0x55, 0x56, 0x57, 0x8B, 0x83, 0x81, 0x8D, 0x33, 0x31, 0xD9, 0x68, 0x6A, 0x64, 0xA1, 0xC7, 0xE8)
            or (0xB8 <= b1 <= 0xBF)
        ): return True
        if b0 == 0x8B and b1 in (0x44, 0x4C, 0x54) and b2 == 0x24: return True
        if b0 in (0xA1, 0xD9, 0xE8, 0xE9, 0xC7, 0x68, 0x33, 0x31): return True
        if 0xB8 <= b0 <= 0xBF: return True
        if b0 == 0xC3: return True
        return False

    for p in pes:
        for name, va, raw_size, is_code in p["sections"]:
            if is_code or name == ".rsrc":
                continue
            for off in range(0, raw_size - 3, 4):
                val = rd_u32(p["image"], p["base"], va + off)
                if val is not None and in_ranges(val, code_ranges) and val not in funcs and looks_like_prologue(val):
                    funcs.add(val)
                    queue.append(val)

    # Fixpoint loop: seed any newly discovered code_ptrs (e.g. eh_vector_constructor callbacks)
    for _ in range(5):
        for ptr in sorted(code_ptrs):
            if ptr not in funcs and looks_like_prologue(ptr):
                funcs.add(ptr)
                queue.append(ptr)
        if not queue:
            break
        while queue:
            explore_from(queue.popleft())
        for pc in visited_global:
            ins = ins_cache.get(pc)
            if ins:
                for b in range(pc, pc + ins.size):
                    covered_bytes.add(b)

    # Pass 2b: Embedded function/jump pointer tables inside code sections (e.g. MASM/TASM CSEG)
    for p in pes:
        for name, va, raw_size, is_code in p["sections"]:
            if not is_code:
                continue
            off = 0
            while off + 4 <= raw_size:
                cur_va = va + off
                if cur_va in covered_bytes:
                    off += 4
                    continue
                val = rd_u32(p["image"], p["base"], cur_va)
                if val is not None and in_ranges(val, p["code_ranges"]):
                    ptrs = []
                    while off + 4 <= raw_size and (va + off) not in covered_bytes:
                        v = rd_u32(p["image"], p["base"], va + off)
                        if v is not None and in_ranges(v, p["code_ranges"]):
                            ptrs.append(v)
                            off += 4
                        else:
                            break
                    if len(ptrs) >= 4:
                        for t in ptrs:
                            if t not in funcs and t not in all_switch_targets and (t not in covered_bytes or t in visited_global):
                                funcs.add(t)
                                queue.append(t)
                else:
                    off += 4
    while queue:
        explore_from(queue.popleft())
    for pc in visited_global:
        ins = ins_cache.get(pc)
        if ins:
            for b in range(pc, pc + ins.size):
                covered_bytes.add(b)

    # Pass 3: MSVC 16-byte aligned uncovered functions preceded by 0xCC (int3) or 0x90 (nop) padding
    for p in pes:
        img = p["image"]
        base = p["base"]
        for c_lo, c_hi in p["code_ranges"]:
            a = (c_lo + 15) & ~15
            while a + 4 < c_hi:
                if a not in funcs and a not in covered_bytes:
                    off = a - base
                    if off > 0 and img[off - 1] in (0xCC, 0x90) and img[off] not in (0xCC, 0x90, 0x00):
                        funcs.add(a)
                        queue.append(a)
                a += 16
    while queue:
        explore_from(queue.popleft())

    # Pass 3b: MSVC Incremental Linking Thunk (ILT) table (5-byte 0xE9 rel32 jumps at start of .text)
    for p in pes:
        img = p["image"]
        base = p["base"]
        for c_lo, c_hi in p["code_ranges"]:
            for start_off in (0, 5):
                a = c_lo + start_off
                if a + 40 < c_hi and img[a - base] == 0xE9:
                    thunks = []
                    cur = a
                    while cur + 5 <= c_hi and img[cur - base] == 0xE9:
                        rel = struct.unpack_from("<i", img, cur - base + 1)[0]
                        tgt = (cur + 5 + rel) & 0xFFFFFFFF
                        if not (c_lo <= tgt < c_hi):
                            break
                        thunks.append((cur, tgt))
                        cur += 5
                    if len(thunks) >= 8:
                        for th, tgt in thunks:
                            if th not in funcs:
                                funcs.add(th)
                                queue.append(th)
                            if tgt not in funcs:
                                funcs.add(tgt)
                                queue.append(tgt)
                        break
    while queue:
        explore_from(queue.popleft())

    sorted_funcs = sorted(funcs)
    print(f"[lift] Discovered {len(sorted_funcs)} functions, {len(visited_global)} instructions, {len(switch_targets)} switch tables ({time.time()-t0:.2f}s)")

    # Build per-function instruction sets
    out_dir.mkdir(parents=True, exist_ok=True)
    unimpl_counts = collections.Counter()

    func_bodies = []  # (addr, code_str)
    for faddr in sorted_funcs:
        # Collect local instructions reachable from faddr without crossing into another function start
        local_ins = {}
        local_labels = set([faddr])
        work = collections.deque([faddr])
        while work:
            pc = work.popleft()
            while pc not in local_ins and in_ranges(pc, code_ranges):
                if pc != faddr and pc in funcs:
                    break
                ins = disasm_one(pc)
                if ins is None:
                    break
                local_ins[pc] = ins
                mnem = ins.mnemonic
                ops = ins.operands
                if mnem in ("ret", "retn", "retf", "iret", "ud2", "int3"):
                    break
                if mnem == "jmp":
                    if ops and ops[0].type == cx86.X86_OP_IMM:
                        t = ops[0].imm & 0xFFFFFFFF
                        if in_ranges(t, code_ranges) and (t == faddr or t not in funcs):
                            local_labels.add(t)
                            work.append(t)
                    elif pc in switch_targets:
                        for t in switch_targets[pc]:
                            if in_ranges(t, code_ranges) and (t == faddr or t not in funcs):
                                local_labels.add(t)
                                work.append(t)
                    break
                if mnem != "call" and (mnem.startswith("j") or mnem in ("loop", "loope", "loopne", "jecxz")):
                    if ops and ops[0].type == cx86.X86_OP_IMM:
                        t = ops[0].imm & 0xFFFFFFFF
                        if in_ranges(t, code_ranges) and (t == faddr or t not in funcs):
                            local_labels.add(t)
                            work.append(t)
                pc = ins.address + ins.size

        # Only keep labels that actually have a decoded instruction in this function
        local_labels &= set(local_ins.keys())

        # Emit C function
        lines = [f"void fn_{faddr:08x}(RecompCpu *cpu) {{"]
        ordered_pcs = sorted(local_ins.keys())
        for i, pc in enumerate(ordered_pcs):
            ins = local_ins[pc]
            if ins.mnemonic not in ("ret", "retn", "jmp", "int3", "ud2"):
                fall = pc + ins.size
                if (i + 1 >= len(ordered_pcs) or ordered_pcs[i + 1] != fall) and fall in local_ins:
                    local_labels.add(fall)
        if ordered_pcs and ordered_pcs[0] != faddr and faddr in local_labels:
            lines.append(f"    goto L_{faddr:08x};")
        for i, pc in enumerate(ordered_pcs):
            ins = local_ins[pc]
            if pc in local_labels:
                lines.append(f"L_{pc:08x}:;")
            try:
                stmt = lift_instruction(ins, funcs, local_labels, switch_targets, iat, unimpl_counts)
            except Exception as ex:
                unimpl_counts[f"ERR:{ins.mnemonic}({ex})"] += 1
                esc = f"{ins.mnemonic} {ins.op_str}".replace('"', '\\"')
                stmt = f"recomp_unimplemented(cpu, 0x{pc:08x}u, \"{esc}\"); return;"
            lines.append(f"    {stmt}")
            # If next instruction in linear order isn't pc + ins.size and this ins falls through
            mnem = ins.mnemonic
            if mnem not in ("ret", "retn", "jmp", "int3", "ud2"):
                fall = pc + ins.size
                if i + 1 >= len(ordered_pcs) or ordered_pcs[i + 1] != fall:
                    if fall in local_labels:
                        lines.append(f"    goto L_{fall:08x};")
                    elif fall in funcs:
                        lines.append(f"    recomp_call(cpu, 0x{fall:08x}u); return;")
        lines.append("}")
        func_bodies.append((faddr, "\n".join(lines)))

    # Write funcs.h
    with open(out_dir / "funcs.h", "w") as f:
        f.write("#ifndef RECOMP_FUNCS_H\n#define RECOMP_FUNCS_H\n#include \"recomp_cpu.h\"\n")
        for addr, _ in func_bodies:
            f.write(f"void fn_{addr:08x}(RecompCpu *cpu);\n")
        f.write("#endif\n")

    # Write sharded chunks
    chunk_size = (len(func_bodies) + num_chunks - 1) // num_chunks
    for ci in range(num_chunks):
        sub = func_bodies[ci * chunk_size : (ci + 1) * chunk_size]
        with open(out_dir / f"chunk_{ci:02d}.c", "w") as f:
            f.write('#include "recomp_cpu.h"\n#include "funcs.h"\n\n')
            for _, body in sub:
                f.write(body)
                f.write("\n\n")

    # Write dispatch.c
    with open(out_dir / "dispatch.c", "w") as f:
        f.write('#include "recomp_cpu.h"\n#include "funcs.h"\n\n')
        f.write("const RecompDispatchEntry g_recomp_dispatch_table[] = {\n")
        for addr, _ in func_bodies:
            f.write(f"    {{ 0x{addr:08x}u, fn_{addr:08x} }},\n")
        f.write("};\n")
        f.write(f"const size_t g_recomp_dispatch_count = {len(func_bodies)}u;\n")

    print(f"[lift] Generated {num_chunks} chunks + dispatch.c in {out_dir} ({time.time()-t0:.2f}s)")
    if unimpl_counts:
        print(f"[lift] Unimplemented mnemonics ({sum(unimpl_counts.values())} total): {unimpl_counts.most_common(25)}")
    else:
        print("[lift] ZERO unimplemented mnemonics!")


if __name__ == "__main__":
    p = argparse.ArgumentParser()
    p.add_argument("exe", nargs="?", default="extracted/bin/fileset.IX86/Versions/Base15405/SC2.exe")
    p.add_argument("--dll", action="append", default=[], help="Extra PE DLL to lift, optionally path@0xBASE")
    p.add_argument("-o", "--out", default="generated")
    p.add_argument("-j", "--chunks", type=int, default=64)
    p.add_argument("--pure", action="store_true", help="Use pure-Python x86 decoder instead of Capstone")
    args = p.parse_args()
    specs = [(Path(args.exe), None)]
    for spec in args.dll:
        if "@" in spec:
            dpath, bstr = spec.rsplit("@", 1)
            specs.append((Path(dpath), int(bstr, 0)))
        else:
            specs.append((Path(spec), None))
    discover_and_lift(specs, Path(args.out), args.chunks)
