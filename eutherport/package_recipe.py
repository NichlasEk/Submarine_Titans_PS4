#!/usr/bin/env python3
"""Create a StarCraft: Brood War EutherPort PKG recipe with eboot.bin completely stripped (0 bytes of game code)."""
import argparse
import hashlib
import hmac
import mmap
from pathlib import Path
import struct
import tempfile

from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes


def prepare(pkg: Path, eboot: Path, output: Path):
    with pkg.open("rb") as source, mmap.mmap(source.fileno(), 0, access=mmap.ACCESS_READ) as data:
        pfs = struct.unpack_from(">Q", data, 0x410)[0]
        if not 0 < pfs < len(data) or (len(data) - pfs) % 4096:
            raise ValueError("Invalid PFS geometry")
        sha = lambda value: hashlib.sha256(value).digest()
        entry_key = sha(sha(struct.pack(">I", 1)) + sha(data[64:112]) + b"0" * 32)
        aes = hmac.digest(entry_key, struct.pack("<I", 1) + data[pfs + 0x370:pfs + 0x380], "sha256")
        key = aes[16:] + aes[:16]

        spans = []
        with tempfile.TemporaryFile(dir=output.parent) as plain:
            for pos in range(pfs, len(data), 4096):
                sector = ((pos - pfs) // 4096).to_bytes(16, "little")
                dec = Cipher(algorithms.AES(key), modes.XTS(sector)).decryptor()
                plain.write(dec.update(data[pos:pos + 4096]) + dec.finalize())
            plain.flush()
            with mmap.mmap(plain.fileno(), 0, access=mmap.ACCESS_READ) as image:
                size = eboot.stat().st_size
                with eboot.open("rb") as src:
                    first = src.read(min(65536, size))
                    start = image.find(first)
                    if len(first) < 4096 or start < 0 or start % 4096 or image.find(first, start + 1) >= 0:
                        raise ValueError(f"Cannot isolate {eboot.name} in package")
                    src.seek(0)
                    for off in range(0, size, 1 << 20):
                        blk = src.read(1 << 20)
                        if blk != image[start + off:start + off + len(blk)]:
                            raise ValueError(f"Fragmented {eboot.name} in package")
                    end = (start + size + 4095) & ~4095
                    if any(image[start + size:end]):
                        raise ValueError(f"Nonzero sector padding after {eboot.name}")
                    spans.append((pfs + start, pfs + end, 1, size))

        pkg_sha = hashlib.file_digest(source, "sha256").digest()
        output.parent.mkdir(parents=True, exist_ok=True)
        with output.open("wb") as out:
            out.write(b"SCBWPKG1" + struct.pack("<QQ", len(data), pfs) + pkg_sha + key)
            cursor = 0
            for start, end, kind, size in sorted(spans):
                out.write(struct.pack("<BQ", 0, start - cursor))
                out.write(data[cursor:start])
                out.write(struct.pack("<BQ", kind, size))
                cursor = end
            out.write(struct.pack("<BQ", 0, len(data) - cursor))
            out.write(data[cursor:])
        print(f"Wrote {output} ({output.stat().st_size} bytes, pkg={len(data)} bytes, sha256={pkg_sha.hex()})")


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("pkg", type=Path)
    ap.add_argument("eboot", type=Path)
    ap.add_argument("output", type=Path)
    args = ap.parse_args()
    prepare(args.pkg, args.eboot, args.output)
