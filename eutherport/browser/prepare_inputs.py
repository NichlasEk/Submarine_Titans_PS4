#!/usr/bin/env python3
"""Stage WASM browser toolchain, public headers, and clean runtime objects for Submarine Titans EutherPort."""
import json
import os
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[2]  # SC_2_PS4/
BUILD_PS4 = ROOT / "build-ps4"
TOOLS = ROOT / "build-eutherport/browser-compiler"
SRC_WASM = Path("/run/media/nichlas/Kingston1TB/PS2_2_PS4/build/browser-compiler")
SDK = Path(os.environ.get("OO_PS4_TOOLCHAIN", "/opt/openorbis/OpenOrbis/PS4Toolchain"))
HEADERS = next(SRC_WASM.glob("clang-*/lib/Headers"))

BASE_DIRS = [
    ROOT / "runtime",
    SDK / "include",
    HEADERS,
]


def dep_files(src: Path):
    cmd = [
        "clang",
        "--target=x86_64-pc-freebsd12-elf",
        "-nostdinc",
        "-std=gnu99",
        "-D__PS4__", "-D__ORBIS__", "-D_BSD_SOURCE",
        "-march=btver2",
        f"-I{ROOT / 'runtime'}",
        f"-I{ROOT / 'generated'}",
        "-isystem", str(SDK / "include"),
        "-resource-dir", str(HEADERS.parent),
        "-isystem", str(HEADERS),
        "-M", str(src),
    ]
    out = subprocess.check_output(cmd, text=True)
    return out.replace("\\\n", " ").split(": ", 1)[1].split()


def main():
    TOOLS.mkdir(parents=True, exist_ok=True)
    for name in ("clang", "lld", "memfs", "python.wasm", "create-fself.wasm", "shared.js", "fself.js", "translator.js"):
        dst = TOOLS / name
        if not dst.exists():
            shutil.copyfile(SRC_WASM / name, dst)

    # 1. Collect public header dependencies for lifted C99 chunks
    fmap = {}
    for src in (ROOT / "generated/chunk_00.c", ROOT / "generated/dispatch.c"):
        for dep in dep_files(src):
            f = Path(dep).resolve()
            if f.is_relative_to(ROOT / "generated"):
                continue  # generated per-user in browser
            for i, base in enumerate(BASE_DIRS):
                if f.is_relative_to(base):
                    fmap[f"inc{i}/" + f.relative_to(base).as_posix()] = str(f)
                    break
    (TOOLS / "st-headers.json").write_text(json.dumps(fmap, indent=2, sort_keys=True))
    print(f"Collected {len(fmap)} public header files -> {TOOLS / 'st-headers.json'}")

    # 2. Collect clean precompiled PS4 runtime objects + OpenOrbis SDK libs (NO Vulkan/OpenGNM needed!)
    link_dir = TOOLS / "link-inputs"
    if link_dir.exists():
        shutil.rmtree(link_dir)
    link_dir.mkdir(parents=True)

    obj_root = BUILD_PS4 / "CMakeFiles/st_recomp.dir"
    clean_obj_paths = [
        obj_root / "runtime/main.c.o",
        obj_root / "runtime/recomp_runtime.c.o",
        obj_root / "runtime/recomp_win32.c.o",
        obj_root / "runtime/recomp_win32_sc.c.o",
        obj_root / "runtime/recomp_win32_st.c.o",
        obj_root / "runtime/recomp_com.c.o",
        obj_root / "hal/hal_ps4_vk.c.o",
    ]
    clean_objs = []
    for p in clean_obj_paths:
        if not p.exists():
            raise FileNotFoundError(f"Missing clean runtime object: {p}")
        dst = link_dir / p.name
        shutil.copyfile(p, dst)
        subprocess.run(["llvm-strip", "--strip-debug", str(dst)], check=True)
        clean_objs.append(p.name)

    shutil.copyfile(SDK / "lib/crt1.o", link_dir / "crt1.o")
    shutil.copyfile(SDK / "link.x", link_dir / "link.x")

    sdk_lib_names = [
        "SceVideoOut", "SceAudioOut", "ScePad",
        "SceUserService", "SceSystemService",
        "c", "kernel",
    ]
    sdk_libs = []
    for name in sdk_lib_names:
        found = next((SDK / "lib" / f"lib{name}{ext}" for ext in (".so", ".a") if (SDK / "lib" / f"lib{name}{ext}").exists()), None)
        if not found:
            raise FileNotFoundError(f"Missing SDK lib: lib{name}")
        shutil.copyfile(found, link_dir / found.name)
        sdk_libs.append(found.name)

    private_objs = ["dispatch.o"] + [f"chunk_{i:02d}.o" for i in range(16)]
    link_args = [
        "-m", "elf_x86_64", "-pie", "--eh-frame-hdr",
        "-z", "max-page-size=0x4000",
        "-T", "link.x",
        "crt1.o",
        *clean_objs,
        *private_objs,
        *sdk_libs,
    ]
    (TOOLS / "link-args.json").write_text(json.dumps({
        "args": link_args,
        "clean_objs": clean_objs,
        "private_objs": private_objs,
        "sdk_libs": sdk_libs,
    }, indent=2))
    print(f"Staged {len(clean_objs)} clean runtime objs + {len(sdk_libs)} SDK libs")


if __name__ == "__main__":
    main()
