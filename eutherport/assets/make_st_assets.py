#!/usr/bin/env python3
"""
Generate 100% original zero-copyright artwork and 4-channel PAL ProTracker .mod ("Abyssal Sonar")
+ rendered music.ogg for Submarine Titans PS4 (EutherPort EPRT00006 / SUBT00001).
"""
import math
import os
from pathlib import Path
import struct
import subprocess
from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parents[2]
ASSETS_DIR = ROOT / "assets"
EP_ASSETS = ROOT / "eutherport/assets"
ASSETS_DIR.mkdir(parents=True, exist_ok=True)
EP_ASSETS.mkdir(parents=True, exist_ok=True)


def load_font(size: int, bold: bool = False):
    candidates = [
        "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf" if bold else "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf" if bold else "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/noto/NotoSans-Bold.ttf" if bold else "/usr/share/fonts/noto/NotoSans-Regular.ttf",
    ]
    for p in candidates:
        if os.path.exists(p):
            return ImageFont.truetype(p, size)
    return ImageFont.load_default()


def draw_submarine_silhouette(draw: ImageDraw.ImageDraw, cx: int, cy: int, scale: float, hull_col, glow_col):
    s = scale
    # Main sleek hull
    hull = [
        (cx - 140*s, cy),
        (cx - 105*s, cy - 26*s),
        (cx - 20*s, cy - 32*s),
        (cx + 85*s, cy - 22*s),
        (cx + 135*s, cy - 6*s),
        (cx + 145*s, cy + 4*s),
        (cx + 90*s, cy + 22*s),
        (cx - 35*s, cy + 28*s),
        (cx - 115*s, cy + 18*s),
    ]
    draw.polygon(hull, fill=hull_col, outline=glow_col)
    # Conning tower / sail
    sail = [
        (cx - 35*s, cy - 28*s),
        (cx - 22*s, cy - 64*s),
        (cx + 22*s, cy - 64*s),
        (cx + 35*s, cy - 26*s),
    ]
    draw.polygon(sail, fill=hull_col, outline=glow_col)
    # Tail stabilizer
    tail = [
        (cx - 135*s, cy - 4*s),
        (cx - 165*s, cy - 34*s),
        (cx - 150*s, cy),
        (cx - 165*s, cy + 32*s),
    ]
    draw.polygon(tail, fill=hull_col, outline=glow_col)
    # Glowing viewports
    for ox in (-10, 14, 38, 62):
        draw.ellipse((cx + ox*s - 6*s, cy - 6*s, cx + ox*s + 6*s, cy + 6*s), fill=glow_col)
    # Headlight beam
    beam = [
        (cx + 138*s, cy - 4*s),
        (cx + 290*s, cy - 48*s),
        (cx + 290*s, cy + 44*s),
        (cx + 138*s, cy + 6*s),
    ]
    draw.polygon(beam, fill=(24, 140, 185))


def make_icon(path: Path):
    w, h = 512, 512
    img = Image.new("RGB", (w, h), (3, 14, 28))
    draw = ImageDraw.Draw(img)
    # Abyssal vertical gradient
    for y in range(h):
        t = y / (h - 1)
        r = int(4 + 10 * (1 - t))
        g = int(18 + 52 * (1 - t))
        b = int(38 + 86 * (1 - t))
        draw.line([(0, y), (w, y)], fill=(r, g, b))
    # Sonar rings
    cx, cy = 256, 230
    for rad in (60, 115, 170, 225):
        draw.ellipse((cx - rad, cy - rad, cx + rad, cy + rad), outline=(18, 120, 155), width=2)
    draw.line([(cx - 235, cy), (cx + 235, cy)], fill=(14, 90, 120), width=1)
    draw.line([(cx, cy - 235), (cx, cy + 235)], fill=(14, 90, 120), width=1)
    # Sonar sweep wedge
    draw.pieslice((cx - 225, cy - 225, cx + 225, cy + 225), 295, 345, fill=(10, 88, 115))
    # Submarine silhouette
    draw_submarine_silhouette(draw, 236, 235, 1.05, (8, 30, 52), (72, 235, 255))
    # Title banner
    draw.rectangle((0, 392, w, h), fill=(4, 16, 30))
    draw.line([(0, 392), (w, 392)], fill=(56, 224, 255), width=3)
    f_big = load_font(42, bold=True)
    f_sub = load_font(22, bold=True)
    draw.text((w // 2, 424), "SUBMARINE TITANS", fill=(110, 244, 255), font=f_big, anchor="mm")
    draw.text((w // 2, 474), "EUTHERPORT · PLAYSTATION 4", fill=(170, 220, 235), font=f_sub, anchor="mm")
    img.save(path, "PNG")


def make_pic1(path: Path, with_controls: bool = True):
    w, h = 1920, 1080
    img = Image.new("RGB", (w, h), (2, 12, 24))
    draw = ImageDraw.Draw(img)
    # Deep-ocean gradient
    for y in range(h):
        t = y / (h - 1)
        r = int(3 + 12 * (1 - t) ** 1.6)
        g = int(14 + 68 * (1 - t) ** 1.3)
        b = int(30 + 110 * (1 - t) ** 1.1)
        draw.line([(0, y), (w, y)], fill=(r, g, b))
    # Caustic light beams from surface
    for i in range(7):
        x0 = 160 + i * 270
        draw.polygon([(x0, 0), (x0 + 90, 0), (x0 - 140, 760), (x0 - 260, 760)], fill=(8, 48, 78))
    # Large sonar grid right side
    cx, cy = 1380, 470
    for rad in (120, 220, 320, 420):
        draw.ellipse((cx - rad, cy - rad, cx + rad, cy + rad), outline=(22, 130, 168), width=2)
    draw.line([(cx - 440, cy), (cx + 440, cy)], fill=(16, 95, 130), width=2)
    draw.line([(cx, cy - 440), (cx, cy + 440)], fill=(16, 95, 130), width=2)
    draw.pieslice((cx - 420, cy - 420, cx + 420, cy + 420), 300, 350, fill=(10, 78, 108))
    # Fleet silhouettes
    draw_submarine_silhouette(draw, 1280, 460, 2.0, (7, 26, 46), (76, 238, 255))
    draw_submarine_silhouette(draw, 1520, 310, 0.85, (10, 34, 58), (88, 255, 196))
    draw_submarine_silhouette(draw, 1080, 620, 0.75, (10, 34, 58), (255, 188, 72))

    if with_controls:
        f_title = load_font(78, bold=True)
        f_sub = load_font(30, bold=True)
        f_hdr = load_font(28, bold=True)
        f_txt = load_font(24, bold=False)
        draw.text((96, 110), "SUBMARINE TITANS", fill=(116, 246, 255), font=f_title)
        draw.text((100, 200), "NATIVE STATIC RECOMPILATION · OPENORBIS PS4 (EUTHERPORT)", fill=(168, 224, 240), font=f_sub)
        # DualShock 4 Control Card
        card = (96, 285, 860, 960)
        draw.rounded_rectangle(card, radius=20, fill=(5, 22, 38), outline=(48, 210, 245), width=3)
        draw.text((132, 318), "DUALSHOCK 4 · TACTICAL RTS CONTROLS", fill=(90, 245, 255), font=f_hdr)
        draw.line([(132, 362), (824, 362)], fill=(28, 130, 165), width=2)
        controls = [
            ("Left Stick / D-Pad", "Scroll Ocean Map"),
            ("Right Stick", "Move Tactical Cursor"),
            ("Cross (X)", "Left Click · Select / Confirm"),
            ("Circle (O)", "Right Click · Move / Attack / Cancel"),
            ("L2 / R2", "Precision Cursor · Shift / Multi-Select"),
            ("L1 / R1", "Change Depth Level (5 Ocean Layers)"),
            ("Tap L3", "PS4 Virtual Keyboard (Names / Saves)"),
            ("L3 + R3", "Submarine Titans PS4 Menu (16:9 / Speed)"),
            ("Triangle", "Toggle Music Mute (Installer)"),
            ("Options", "Game Menu / Pause (ESC)"),
        ]
        y = 392
        for btn, desc in controls:
            draw.text((136, y), btn, fill=(102, 242, 255), font=f_hdr)
            draw.text((345, y + 3), desc, fill=(224, 244, 250), font=f_txt)
            y += 54

    img.save(path, "PNG" if path.suffix.lower() == ".png" else "JPEG", quality=92)


def compose_abyssal_sonar_mod(mod_path: Path):
    """Compose an original 4-channel PAL ProTracker .mod ('Abyssal Sonar') in pure Python."""
    # 4 crisp synthesized 8-bit signed samples:
    # 1: Sonar Ping (pure sine + shimmer harmonic with smooth exponential decay)
    # 2: Deep Sub Bass (warm triangle + sine)
    # 3: Abyssal Pad / Arp (soft saw-sine blend)
    # 4: Hydro Snare/Tick (filtered noise burst)
    def make_sample_sonar():
        n = 4096
        out = bytearray()
        for i in range(n):
            t = i / n
            env = math.exp(-4.2 * t)
            v = math.sin(2 * math.pi * 16 * t) * 0.75 + math.sin(2 * math.pi * 32 * t) * 0.25
            s = max(-127, min(127, int(v * env * 118)))
            out.append(s & 0xFF)
        return bytes(out)

    def make_sample_bass():
        n = 512
        out = bytearray()
        for i in range(n):
            t = (i / n) * 2.0 * math.pi
            v = 0.7 * math.sin(t) + 0.3 * math.sin(2 * t)
            s = max(-127, min(127, int(v * 116)))
            out.append(s & 0xFF)
        return bytes(out)

    def make_sample_arp():
        n = 256
        out = bytearray()
        for i in range(n):
            t = i / n
            v = 0.6 * math.sin(2 * math.pi * t) + 0.4 * (1.0 - 2.0 * t)
            s = max(-127, min(127, int(v * 98)))
            out.append(s & 0xFF)
        return bytes(out)

    def make_sample_perc():
        n = 1024
        out = bytearray()
        seed = 0x13579BDF
        for i in range(n):
            seed = (seed * 1103515245 + 12345) & 0x7FFFFFFF
            noise = ((seed >> 16) & 0xFF) / 127.5 - 1.0
            env = math.exp(-9.0 * (i / n))
            s = max(-127, min(127, int(noise * env * 100)))
            out.append(s & 0xFF)
        return bytes(out)

    samples = [
        ("ABYSSAL SONAR PING", make_sample_sonar(), 60, 0, 2),
        ("DEEP SUB BASS",      make_sample_bass(),  58, 0, 512),
        ("OCEANIC ARP",        make_sample_arp(),   42, 0, 256),
        ("HYDRO TICK",         make_sample_perc(),  36, 0, 2),
    ]

    # Standard ProTracker Amiga periods (C-2..B-3)
    P = {
        "D-2": 381, "E-2": 339, "F-2": 320, "G-2": 285, "A-2": 254, "A#2": 240, "C-3": 214,
        "D-3": 190, "E-3": 170, "F-3": 160, "G-3": 143, "A-3": 127, "C-4": 107,
    }

    def pack_cell(sample: int, period: int, eff: int = 0, param: int = 0) -> bytes:
        b0 = (sample & 0xF0) | ((period >> 8) & 0x0F)
        b1 = period & 0xFF
        b2 = ((sample & 0x0F) << 4) | (eff & 0x0F)
        b3 = param & 0xFF
        return bytes((b0, b1, b2, b3))

    # 4 atmospheric D-minor deep-sea patterns (64 rows each)
    prog = [
        ("D-2", ["D-3", "F-3", "A-3", "C-4"]),
        ("A#2", ["A#2", "D-3", "F-3", "A-3"]),
        ("G-2", ["G-2", "A#2", "D-3", "G-3"]),
        ("A-2", ["A-2", "C-3", "E-3", "A-3"]),
    ]
    melody = [
        {0: "A-3", 12: "F-3", 16: "G-3", 28: "D-3", 32: "A-3", 44: "C-4", 48: "A-3", 56: "F-3"},
        {0: "F-3", 16: "D-3", 24: "F-3", 32: "G-3", 48: "A-3", 56: "F-3"},
        {0: "G-3", 12: "A-3", 16: "A#2", 32: "G-3", 44: "F-3", 48: "D-3"},
        {0: "E-3", 16: "A-3", 24: "G-3", 32: "F-3", 44: "E-3", 48: "D-3"},
    ]

    patterns = []
    for pat_idx in range(4):
        pat = bytearray()
        bass_note, arp_notes = prog[pat_idx]
        mel = melody[pat_idx]
        for row in range(64):
            # Ch 0: Sonar ping melody (with speed set on row 0)
            if row in mel:
                eff, par = (0xF, 7) if (pat_idx == 0 and row == 0) else (0, 0)
                pat.extend(pack_cell(1, P[mel[row]], eff, par))
            else:
                eff, par = (0xF, 7) if (pat_idx == 0 and row == 0) else (0, 0)
                pat.extend(pack_cell(0, 0, eff, par))
            # Ch 1: Deep sub bass pulse every 8 rows
            if row % 8 == 0:
                pat.extend(pack_cell(2, P[bass_note], 0xC, 54 if row % 16 == 0 else 42))
            else:
                pat.extend(pack_cell(0, 0, 0, 0))
            # Ch 2: Oceanic arpeggio every 4 rows
            if row % 4 == 0:
                an = arp_notes[(row // 4) % len(arp_notes)]
                pat.extend(pack_cell(3, P[an], 0xC, 34))
            else:
                pat.extend(pack_cell(0, 0, 0, 0))
            # Ch 3: Hydro percussion tick on offbeats
            if row % 8 == 4 or (row % 16 == 14):
                pat.extend(pack_cell(4, 214, 0xC, 30))
            else:
                pat.extend(pack_cell(0, 0, 0, 0))
        patterns.append(bytes(pat))

    # Build ProTracker M.K. MOD header
    out = bytearray()
    out.extend(b"Abyssal Sonar (ST)".ljust(20, b"\x00")[:20])
    for i in range(31):
        if i < len(samples):
            name, data, vol, rep_off, rep_len = samples[i]
            out.extend(name.encode("ascii").ljust(22, b"\x00")[:22])
            out.extend(struct.pack(">HBBHH", len(data) // 2, 0, vol, rep_off // 2, max(1, rep_len // 2)))
        else:
            out.extend(b"\x00" * 22 + struct.pack(">HBBHH", 0, 0, 0, 0, 1))
    order = [0, 1, 2, 3]
    out.append(len(order))
    out.append(127)
    out.extend(bytes(order) + b"\x00" * (128 - len(order)))
    out.extend(b"M.K.")
    for pat in patterns:
        out.extend(pat)
    for _, data, _, _, _ in samples:
        out.extend(data)

    mod_path.write_bytes(bytes(out))
    print(f"[assets] Composed {mod_path} ({len(out)} bytes)")


def main():
    make_icon(ASSETS_DIR / "icon0.png")
    make_icon(EP_ASSETS / "icon0.png")
    make_icon(EP_ASSETS / "art.png")
    make_pic1(ASSETS_DIR / "pic1.png", with_controls=True)
    make_pic1(EP_ASSETS / "pic1.png", with_controls=True)
    make_pic1(EP_ASSETS / "bg.jpg", with_controls=False)

    mod_path = EP_ASSETS / "abyssal-sonar.mod"
    compose_abyssal_sonar_mod(mod_path)

    ogg_path = EP_ASSETS / "music.ogg"
    wav_tmp = Path("/tmp/abyssal_sonar.wav")
    if subprocess.run(["which", "openmpt123"], stdout=subprocess.DEVNULL).returncode == 0:
        subprocess.run(["openmpt123", "--force", "--output", str(wav_tmp), str(mod_path)], check=True)
        subprocess.run(["ffmpeg", "-y", "-i", str(wav_tmp), "-c:a", "libvorbis", "-q:a", "5", str(ogg_path)],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        wav_tmp.unlink(missing_ok=True)
        print(f"[assets] Rendered {ogg_path} ({ogg_path.stat().st_size} bytes)")
    else:
        print("[assets] Warning: openmpt123 not found, skipping music.ogg render")


if __name__ == "__main__":
    main()
