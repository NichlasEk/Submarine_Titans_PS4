#!/usr/bin/env bash
set -euo pipefail
script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
recomp_dir="$(cd -- "$script_dir/.." && pwd)"

export OO_PS4_TOOLCHAIN="${OO_PS4_TOOLCHAIN:-/opt/openorbis/OpenOrbis/PS4Toolchain}"
stack_dir="${PS4_STACK:-/run/media/nichlas/Kingston1TB/ScummVM-PS4/.tools/opengnm-stack}"
if [[ -z "${CREATE_FSELF:-}" ]]; then
    if [[ -x "/run/media/nichlas/Kingston1TB/ps4-scummvm/oo-deps/create-fself/cmd/create-fself/create-fself" ]]; then
        fself_tool="/run/media/nichlas/Kingston1TB/ps4-scummvm/oo-deps/create-fself/cmd/create-fself/create-fself"
    else
        fself_tool="$OO_PS4_TOOLCHAIN/bin/linux/create-fself"
    fi
else
    fself_tool="$CREATE_FSELF"
fi

cmake -S "$recomp_dir" -B "$recomp_dir/build-ps4" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$recomp_dir/cmake/openorbis.cmake" \
    -DPS4_STACK="$stack_dir"

cmake --build "$recomp_dir/build-ps4" -j"$(nproc)"

if [[ -x "$fself_tool" ]]; then
    mkdir -p "$recomp_dir/build-ps4/runtime"
    "$fself_tool" \
        -in="$recomp_dir/build-ps4/st_recomp.elf" \
        -out="$recomp_dir/build-ps4/runtime/st_recomp.oelf" \
        --eboot "$recomp_dir/build-ps4/runtime/eboot.bin" \
        --paid 0x3800000000000011
    ls -lh "$recomp_dir/build-ps4/st_recomp.elf" "$recomp_dir/build-ps4/runtime/eboot.bin"
    sha256sum "$recomp_dir/build-ps4/runtime/eboot.bin"
fi
