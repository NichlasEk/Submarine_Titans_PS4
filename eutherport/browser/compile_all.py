#!/usr/bin/env python3
"""Lift Submarine Titans (ST.exe) using pure-Python decoder and compile all 17 C99 units in WASM Clang."""
import concurrent.futures
import hashlib
from pathlib import Path
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[2]
TOOLS = ROOT / "build-eutherport/browser-compiler"
GEN_DIR = TOOLS / "pure-gen"
OBJ_DIR = TOOLS / "objects"
COMPILE_CJS = Path(__file__).resolve().parent / "compile_unit.cjs"


def compile_one(unit: str):
    obj_name = unit[:-2] + ".o"
    out = OBJ_DIR / obj_name
    t0 = time.time()
    subprocess.run(["node", str(COMPILE_CJS), str(GEN_DIR), unit, str(out)], cwd=TOOLS, check=True)
    data = out.read_bytes()
    sha = hashlib.sha256(data).hexdigest()
    print(f"  [wasm-clang] {obj_name:12s} {len(data):9d} B  {sha[:16]}... ({time.time()-t0:.1f}s)")
    return obj_name, len(data), sha


def main():
    t0 = time.time()
    st_exe = ROOT / "extracted/ST.exe"
    subprocess.run([
        sys.executable, str(ROOT / "tools/lift_x86.py"), "--pure",
        str(st_exe), "-o", str(GEN_DIR), "-j", "16",
    ], check=True)

    OBJ_DIR.mkdir(parents=True, exist_ok=True)
    units = ["dispatch.c"] + [f"chunk_{i:02d}.c" for i in range(16)]
    results = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
        for res in ex.map(compile_one, units):
            results.append(res)
    results.sort()
    (TOOLS / "objects.tsv").write_text("".join(f"{n} {sz} {h}\n" for n, sz, h in results))
    print(f"Compiled all {len(results)} units in {time.time()-t0:.1f}s -> {TOOLS / 'objects.tsv'}")


if __name__ == "__main__":
    main()
