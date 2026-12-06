#!/usr/bin/env python3
"""
Extract Submarine Titans (USA) CD-ROM image (raw 2352-byte MODE2/2352 BIN or 2048-byte ISO)
and decompress Ellipse Studios PQSetup (SETUP.DAT) archive into an installed game directory.

Zero-copyright pure-Python tool (no external dependencies).
"""
import os
import struct
import sys


class DiscImage:
    def __init__(self, path: str):
        self.f = open(path, "rb")
        self.f.seek(0, os.SEEK_END)
        self.size = self.f.tell()
        # Detect raw 2352-byte BIN vs 2048-byte ISO
        self.f.seek(16 * 2352)
        raw = self.f.read(2352)
        if len(raw) == 2352 and (raw[24+1:24+6] == b"CD001" or raw[16+1:16+6] == b"CD001"):
            self.raw_mode = True
        else:
            self.raw_mode = False

    def close(self):
        self.f.close()

    def read_sector(self, lba: int) -> bytes:
        if self.raw_mode:
            self.f.seek(lba * 2352)
            raw = self.f.read(2352)
            return raw[24:24+2048] if raw[15] == 2 else raw[16:16+2048]
        self.f.seek(lba * 2048)
        return self.f.read(2048)

    def read_range(self, lba: int, offset: int, length: int) -> bytes:
        if length <= 0:
            return b""
        start_sec = lba + (offset // 2048)
        end_sec = lba + ((offset + length - 1) // 2048)
        out = bytearray()
        for s in range(start_sec, end_sec + 1):
            out.extend(self.read_sector(s))
        rel = offset % 2048
        return bytes(out[rel:rel+length])

    def list_iso_files(self) -> dict:
        pvd = self.read_sector(16)
        assert pvd[1:6] == b"CD001", "Not a valid ISO9660 image"
        root_rec = pvd[156:190]
        root_lba = struct.unpack_from("<I", root_rec, 2)[0]
        root_size = struct.unpack_from("<I", root_rec, 10)[0]
        files = {}

        def walk(lba, size, prefix=""):
            data = self.read_range(lba, 0, size)
            pos = 0
            while pos < len(data):
                rec_len = data[pos]
                if rec_len == 0:
                    pos = ((pos // 2048) + 1) * 2048
                    continue
                ext_lba = struct.unpack_from("<I", data, pos + 2)[0]
                ext_size = struct.unpack_from("<I", data, pos + 10)[0]
                flags = data[pos + 25]
                name_len = data[pos + 32]
                name = data[pos + 33:pos + 33 + name_len].decode("ascii", errors="replace")
                if name not in ("\x00", "\x01"):
                    clean = name.split(";")[0]
                    full = f"{prefix}{clean}"
                    if flags & 2:
                        walk(ext_lba, ext_size, full + "/")
                    else:
                        files[full] = (ext_lba, ext_size)
                pos += rec_len

        walk(root_lba, root_size)
        return files


def lzexe_decompress(src: bytes) -> bytes:
    """Decompress a single PQSetup LZEXE-style compressed chunk."""
    out = bytearray()
    pos = 0
    bitbuf = struct.unpack_from("<H", src, pos)[0]
    pos += 2
    bits = 16

    while True:
        # inline get_bit() for speed
        b = bitbuf & 1
        bitbuf >>= 1
        bits -= 1
        if bits == 0:
            bitbuf = struct.unpack_from("<H", src, pos)[0]
            pos += 2
            bits = 16

        if b:
            out.append(src[pos])
            pos += 1
        else:
            b = bitbuf & 1
            bitbuf >>= 1
            bits -= 1
            if bits == 0:
                bitbuf = struct.unpack_from("<H", src, pos)[0]
                pos += 2
                bits = 16

            if b:
                word = struct.unpack_from("<H", src, pos)[0]
                pos += 2
                hi = ((word & 0xF800) >> 3) | (word & 0xFF)
                disp = hi - 0x2000
                length = ((word >> 8) & 7) + 2
                if length == 2:
                    cnt = src[pos]
                    pos += 1
                    if cnt == 0:
                        break
                    if cnt == 1:
                        continue
                    length = cnt + 1
            else:
                b1 = bitbuf & 1
                bitbuf >>= 1
                bits -= 1
                if bits == 0:
                    bitbuf = struct.unpack_from("<H", src, pos)[0]
                    pos += 2
                    bits = 16
                b2 = bitbuf & 1
                bitbuf >>= 1
                bits -= 1
                if bits == 0:
                    bitbuf = struct.unpack_from("<H", src, pos)[0]
                    pos += 2
                    bits = 16
                length = (b1 << 1) + b2 + 2
                disp = src[pos] - 0x100
                pos += 1

            for _ in range(length):
                out.append(out[len(out) + disp])

    return bytes(out)


def extract_all(image_path: str, out_dir: str, skip_video: bool = False):
    disc = DiscImage(image_path)
    try:
        iso_files = disc.list_iso_files()
        os.makedirs(out_dir, exist_ok=True)

        # 1. Extract PQSetup SETUP.DAT
        setup_lba, setup_size = iso_files["SETUP.DAT"]
        tbl_off, count = struct.unpack("<II", disc.read_range(setup_lba, setup_size - 8, 8))
        tbl = disc.read_range(setup_lba, tbl_off, setup_size - 8 - tbl_off)
        print(f"[extract] SETUP.DAT: {count} files, table at 0x{tbl_off:x}")

        pos = 0
        off = 0x53
        for i in range(count):
            rec_size = struct.unpack_from("<I", tbl, pos)[0]
            rec = tbl[pos + 4:pos + 4 + rec_size]
            pos += 4 + rec_size
            rel_name = rec[6:0x107].split(b"\x00", 1)[0].decode("latin1").replace("\\", "/")
            subdir = rec[0x10B:0x20B].split(b"\x00", 1)[0].decode("latin1").replace("\\", "/").strip("/")
            comp_flag = rec[4]
            num_chunks = struct.unpack_from("<I", rec, 0x223)[0]
            chunks = struct.unpack_from(f"<{num_chunks}I", rec, 0x22B)
            total_comp = sum(chunks)

            if rel_name == "*EMPTY":
                if subdir:
                    os.makedirs(os.path.join(out_dir, subdir), exist_ok=True)
                off += total_comp
                continue

            full_rel = f"{subdir}/{rel_name}" if subdir else rel_name
            dst_path = os.path.join(out_dir, full_rel)
            os.makedirs(os.path.dirname(dst_path), exist_ok=True)
            if not os.path.exists(dst_path):
                out_data = bytearray()
                cur = off
                for clen in chunks:
                    raw_chunk = disc.read_range(setup_lba, cur, clen)
                    cur += clen
                    if comp_flag > 0:
                        out_data.extend(lzexe_decompress(raw_chunk))
                    else:
                        out_data.extend(raw_chunk)
                with open(dst_path, "wb") as wf:
                    wf.write(out_data)
            off += total_comp
            if (i + 1) % 50 == 0 or i + 1 == count:
                print(f"[extract] SETUP.DAT: {i + 1}/{count} ({full_rel})")

        # 2. Copy CD DATA/, SOUND/, MUSIC/, VIDEO/ directories (full install layout per SETUP.INF)
        cd_dirs = ["DATA/", "SOUND/", "MUSIC/"]
        if not skip_video:
            cd_dirs.append("VIDEO/")

        for iso_path, (lba, size) in sorted(iso_files.items()):
            if not any(iso_path.startswith(d) for d in cd_dirs):
                continue
            # Normalize ISO9660 8.3 name ST_CRE~1.AVI -> ST_CREDITS.AVI per SETUP.INF
            norm_path = iso_path.replace("ST_CRE~1.AVI", "ST_CREDITS.AVI")
            dst_path = os.path.join(out_dir, norm_path)
            os.makedirs(os.path.dirname(dst_path), exist_ok=True)
            if os.path.exists(dst_path) and os.path.getsize(dst_path) == size:
                continue
            print(f"[extract] CD {norm_path} ({size:,} bytes)")
            with open(dst_path, "wb") as wf:
                rem = size
                off_f = 0
                while rem > 0:
                    blk = min(rem, 2048 * 256)
                    wf.write(disc.read_range(lba, off_f, blk))
                    off_f += blk
                    rem -= blk
    finally:
        disc.close()
    print(f"[extract] Done -> {out_dir}")


if __name__ == "__main__":
    img = sys.argv[1] if len(sys.argv) > 1 else "data/Submarine Titans (USA).bin"
    out = sys.argv[2] if len(sys.argv) > 2 else "extracted"
    skip_vid = "--skip-video" in sys.argv
    extract_all(img, out, skip_video=skip_vid)
