#!/usr/bin/env python3
"""Build and package the clean EutherPort Submarine Titans PS4 Installer PKG (zero copyrighted game code/data)."""
import argparse
import gzip
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import xml.etree.ElementTree as ET
from PIL import Image

ROOT = Path(__file__).resolve().parents[1]  # Dungeon_Keeper2_2_PS4/
TOOLS = ROOT / "build-eutherport/browser-compiler"
OUT = ROOT / "build-eutherport/installer-pkg"
APP = OUT / "app"
BUILD_ASSETS = APP / "build"


def make_tar_gz(members: dict[str, Path], dest: Path):
    buf = io.BytesIO()
    dirs = set()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.GNU_FORMAT) as tf:
        for arcname, src in sorted(members.items()):
            for parent in reversed(Path(arcname).parents):
                if parent == Path(".") or parent in dirs:
                    continue
                ti = tarfile.TarInfo(parent.as_posix())
                ti.type = tarfile.DIRTYPE
                tf.addfile(ti)
                dirs.add(parent)
            tf.add(src, arcname=arcname, recursive=False)
    dest.write_bytes(gzip.compress(buf.getvalue(), compresslevel=5, mtime=0))


def gzip_file(src: Path, dest: Path):
    dest.write_bytes(gzip.compress(src.read_bytes(), compresslevel=5, mtime=0))


def find_pkgtool(sdk: Path) -> Path:
    for c in (
        sdk / "bin/linux/PkgTool.Core",
        Path("/run/media/nichlas/Kingston1TB/ps4-scummvm/PkgTool.Core-linux-x64-0.2.231/PkgTool.Core"),
    ):
        if c.is_file() and os.access(c, os.X_OK):
            return c
    raise SystemExit("Missing PkgTool.Core")


def build_reference_game_pkg(eboot_path: Path, ref_dir: Path, sdk: Path, pkg_tool: Path) -> Path:
    """Build the private reference game PKG from WASM-linked eboot.bin so we can strip eboot.bin into game.recipe."""
    stage = ref_dir / "stage"
    if stage.exists():
        shutil.rmtree(stage)
    (stage / "sce_sys/about").mkdir(parents=True)
    (stage / "sce_module").mkdir(parents=True)

    shutil.copyfile(eboot_path, stage / "eboot.bin")
    shutil.copyfile(ROOT / "assets/icon0.png", stage / "sce_sys/icon0.png")
    shutil.copyfile(ROOT / "assets/pic1.png", stage / "sce_sys/pic1.png")
    hello = sdk / "samples/hello_world"
    shutil.copyfile(hello / "sce_sys/about/right.sprx", stage / "sce_sys/about/right.sprx")
    for prx in ("libc.prx", "libSceFios2.prx"):
        shutil.copyfile(hello / "sce_module" / prx, stage / "sce_module" / prx)

    cid = "IV0000-SUBT00001_00-SUBMARINETITANS1"
    sfo = "sce_sys/param.sfo"

    def run_s(*cmd):
        subprocess.run(cmd, cwd=stage, check=True)

    run_s(str(pkg_tool), "sfo_new", sfo)
    for key, val in dict(
        APP_TYPE=1, ATTRIBUTE=0, DOWNLOAD_DATA_SIZE=0, SYSTEM_VER=0,
        APP_VER="01.00", VERSION="01.00", CATEGORY="gd",
        CONTENT_ID=cid, TITLE_ID="SUBT00001", TITLE="Submarine Titans",
    ).items():
        is_int = isinstance(val, int)
        maxsz = 4 if is_int else dict(CONTENT_ID=48, TITLE_ID=12, TITLE=128, CATEGORY=4).get(key, 8)
        run_s(str(pkg_tool), "sfo_setentry", sfo, key,
              "--type", "Integer" if is_int else "Utf8",
              "--maxsize", str(maxsz), "--value", str(val))

    all_files = sorted(p.relative_to(stage).as_posix() for p in stage.rglob("*") if p.is_file())
    run_s(str(sdk / "bin/linux/create-gp4"), "-out", "game.gp4",
          f"--content-id={cid}", "--files", " ".join(all_files))
    gp4 = stage / "game.gp4"
    tree = ET.parse(gp4)
    rootdir = tree.getroot().find("rootdir")
    rootdir.clear()
    for fn in all_files:
        cur = rootdir
        for part in Path(fn).parts[:-1]:
            child = next((e for e in cur if e.get("targ_name") == part), None)
            if child is None:
                child = ET.SubElement(cur, "dir", targ_name=part)
            cur = child
    ET.indent(tree)
    tree.write(gp4, encoding="utf-8", xml_declaration=True)

    run_s(str(pkg_tool), "pkg_build", "game.gp4", str(ref_dir))
    pkg = ref_dir / f"{cid}.pkg"
    subprocess.run([str(pkg_tool), "pkg_validate", str(pkg)], check=True)
    return pkg


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("provisioner", type=Path,
                    default=Path("/run/media/nichlas/Kingston1TB/EutherPort/PS4/OrbisRecompProvisioner"),
                    nargs="?")
    args = ap.parse_args()
    ep = args.provisioner.resolve(strict=True)
    sdk = Path(os.environ.get("OO_PS4_TOOLCHAIN", "/opt/openorbis/OpenOrbis/PS4Toolchain"))
    os.environ["OO_PS4_TOOLCHAIN"] = str(sdk)
    os.environ.setdefault("DOTNET_BUNDLE_EXTRACT_BASE_DIR", str(OUT / "dotnet-cache"))
    pkg_tool = find_pkgtool(sdk)

    OUT.mkdir(parents=True, exist_ok=True)

    # 1. Build reference game PKG from WASM-linked eboot.bin & strip eboot.bin -> game.recipe
    fixture_eboot = TOOLS / "fixture/eboot.bin"
    ref_pkg = build_reference_game_pkg(fixture_eboot, OUT / "ref-game-pkg", sdk, pkg_tool)
    recipe_path = TOOLS / "fixture/game.recipe"
    subprocess.run([sys.executable, str(ROOT / "eutherport/package_recipe.py"),
                    str(ref_pkg), str(fixture_eboot), str(recipe_path)], check=True)

    # 2. Build PS4 installer eboot.bin + host binary for automated verification
    subprocess.run([
        "cmake", "-S", str(ROOT / "eutherport/installer"), "-B", str(OUT / "cmake-ps4"), "-G", "Ninja",
        f"-DEUTHERPORT_ROOT={ep}",
        f"-DCMAKE_TOOLCHAIN_FILE={ep}/cmake/OrbisToolchain.cmake",
        "-DCMAKE_BUILD_TYPE=Release",
    ], check=True)
    subprocess.run(["cmake", "--build", str(OUT / "cmake-ps4"), "--target", "st_installer", "-j8"], check=True)

    subprocess.run([
        "cmake", "-S", str(ROOT / "eutherport/installer"), "-B", str(OUT / "cmake-host"), "-G", "Ninja",
        f"-DEUTHERPORT_ROOT={ep}", "-DCMAKE_BUILD_TYPE=Release",
    ], check=True)
    subprocess.run(["cmake", "--build", str(OUT / "cmake-host"), "--target", "st_installer", "-j8"], check=True)

    # 3. Stage app0 directory (ZERO copyrighted game code or assets!)
    if APP.exists():
        shutil.rmtree(APP)
    (APP / "sce_sys/about").mkdir(parents=True)
    (APP / "sce_module").mkdir(parents=True)
    BUILD_ASSETS.mkdir(parents=True)

    ps4_app = OUT / "cmake-ps4/app"
    hello = sdk / "samples/hello_world"
    shutil.copyfile(ps4_app / "eboot.bin", APP / "eboot.bin")
    for prx in ("libc.prx", "libSceFios2.prx"):
        src_prx = ps4_app / "sce_module" / prx
        if not src_prx.exists():
            src_prx = hello / "sce_module" / prx
        shutil.copyfile(src_prx, APP / "sce_module" / prx)
    shutil.copyfile(hello / "sce_sys/about/right.sprx", APP / "sce_sys/about/right.sprx")

    # Original Submarine Titans EutherPort artwork
    with Image.open(ROOT / "eutherport/assets/icon0.png") as cover:
        resized = cover.convert("RGB").resize((512, 512), Image.Resampling.LANCZOS)
        resized.save(APP / "sce_sys/icon0.png")
    shutil.copyfile(ROOT / "eutherport/assets/art.png", APP / "art.png")
    with Image.open(ROOT / "eutherport/assets/art.png") as art:
        (APP / "st.bgra").write_bytes(
            art.convert("RGBA").resize((192, 192), Image.Resampling.LANCZOS).tobytes("raw", "BGRA")
        )
    shutil.copyfile(ROOT / "eutherport/assets/pic1.png", APP / "sce_sys/pic1.png")
    shutil.copyfile(ROOT / "eutherport/assets/bg.jpg", APP / "bg.jpg")

    # Original Abyssal Sonar music (.mod for PS4 + .ogg for PC browser)
    shutil.copyfile(ROOT / "eutherport/assets/abyssal-sonar.mod", APP / "abyssal-sonar.mod")
    shutil.copyfile(ROOT / "eutherport/assets/music.ogg", APP / "music.ogg")

    # Browser UI + stripped game.recipe
    shutil.copyfile(ROOT / "eutherport/installer/site.html", APP / "site.html")
    shutil.copyfile(recipe_path, APP / "game.recipe")

    # Browser toolchain assets into app/build/
    headers = {k: Path(v) for k, v in json.loads((TOOLS / "st-headers.json").read_text()).items()}
    make_tar_gz(headers, BUILD_ASSETS / "headers.tar.gz")

    link_meta = json.loads((TOOLS / "link-args.json").read_text())
    link_dir = TOOLS / "link-inputs"
    link_members = {p.name: p for p in link_dir.iterdir() if p.is_file()}
    for name in link_members:
        if name.startswith("chunk_") or name == "dispatch.o":
            raise ValueError(f"Private object leaked into link.tar.gz: {name}")
    make_tar_gz(link_members, BUILD_ASSETS / "link.tar.gz")

    tools_members = {
        "translate.py": ROOT / "eutherport/browser/translate.py",
        "lift_x86.py": ROOT / "tools/lift_x86.py",
        "x86_decode.py": ROOT / "tools/x86_decode.py",
    }
    make_tar_gz(tools_members, BUILD_ASSETS / "tools.tar.gz")

    (BUILD_ASSETS / "pipeline.json.gz").write_bytes(gzip.compress(
        json.dumps({"args": link_meta["args"], "sdk_libs": link_meta["sdk_libs"]}, separators=(",", ":")).encode(),
        compresslevel=5, mtime=0,
    ))

    for wasm_name in ("clang", "lld", "memfs", "python.wasm", "create-fself.wasm"):
        gzip_file(TOOLS / wasm_name, BUILD_ASSETS / (wasm_name + ".gz"))

    for js_name in ("shared.js", "fself.js", "translator.js"):
        shutil.copyfile(TOOLS / js_name, BUILD_ASSETS / js_name)
    shutil.copyfile(ROOT / "eutherport/installer/worker.js", BUILD_ASSETS / "worker.js")
    shutil.copyfile(ROOT / "eutherport/installer/iso_st.js", BUILD_ASSETS / "iso_st.js")
    shutil.copyfile(TOOLS / "objects.tsv", BUILD_ASSETS / "objects.tsv")
    shutil.copyfile(TOOLS / "fixture/executable.tsv", BUILD_ASSETS / "executable.tsv")

    # 4. Build param.sfo, GP4, and installer PKG
    cid = "IV0000-EPRT00006_00-SUBTITANINST0001"
    sfo = "sce_sys/param.sfo"

    def run_app(*cmd):
        subprocess.run(cmd, cwd=APP, check=True)

    run_app(str(pkg_tool), "sfo_new", sfo)
    for key, val in dict(
        APP_TYPE=1, ATTRIBUTE=0, DOWNLOAD_DATA_SIZE=0, SYSTEM_VER=0,
        APP_VER="01.00", VERSION="01.00", CATEGORY="gd",
        CONTENT_ID=cid, TITLE_ID="EPRT00006", TITLE="EutherPort Submarine Titans Installer",
    ).items():
        is_int = isinstance(val, int)
        maxsz = 4 if is_int else dict(CONTENT_ID=48, TITLE_ID=12, TITLE=128, CATEGORY=4).get(key, 8)
        run_app(str(pkg_tool), "sfo_setentry", sfo, key,
                "--type", "Integer" if is_int else "Utf8",
                "--maxsize", str(maxsz), "--value", str(val))

    all_files = sorted(p.relative_to(APP).as_posix() for p in APP.rglob("*") if p.is_file())
    run_app(str(sdk / "bin/linux/create-gp4"), "-out", "installer.gp4",
            f"--content-id={cid}", "--files", " ".join(all_files))
    gp4 = APP / "installer.gp4"
    tree = ET.parse(gp4)
    rootdir = tree.getroot().find("rootdir")
    rootdir.clear()
    for fn in all_files:
        cur = rootdir
        for part in Path(fn).parts[:-1]:
            child = next((e for e in cur if e.get("targ_name") == part), None)
            if child is None:
                child = ET.SubElement(cur, "dir", targ_name=part)
            cur = child
    ET.indent(tree)
    tree.write(gp4, encoding="utf-8", xml_declaration=True)

    run_app(str(pkg_tool), "pkg_build", "installer.gp4", str(OUT))
    pkg = OUT / f"{cid}.pkg"
    subprocess.run([str(pkg_tool), "pkg_validate", str(pkg)], check=True)
    print(f"\nSUCCESS: Built & validated {pkg} ({pkg.stat().st_size / (1024*1024):.1f} MB)")
    print(f"SHA-256: {hashlib.sha256(pkg.read_bytes()).hexdigest()}")


if __name__ == "__main__":
    main()
