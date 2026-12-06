/*
 * Pure-JS streaming ISO9660 + Raw 2352-byte MODE2/2352 BIN + Ellipse Studios PQSetup (SETUP.DAT)
 * extractor for Submarine Titans (USA) in the EutherPort browser installer.
 * Uses File.slice() so a 727 MB disc image is never loaded into RAM.
 */
(function (global) {
  'use strict';

  function u16le(buf, off) {
    return buf[off] | (buf[off + 1] << 8);
  }
  function u32le(buf, off) {
    return (buf[off] | (buf[off + 1] << 8) | (buf[off + 2] << 16) | (buf[off + 3] << 24)) >>> 0;
  }

  function lzexeDecompress(src) {
    // Dynamic growth buffer (max uncompressed chunk is ~64 KB)
    let cap = Math.max(65536, src.length * 3);
    let out = new Uint8Array(cap);
    let olen = 0;
    let pos = 0;

    function ensure(n) {
      if (olen + n <= cap) return;
      while (olen + n > cap) cap *= 2;
      const next = new Uint8Array(cap);
      next.set(out.subarray(0, olen));
      out = next;
    }

    let bitbuf = u16le(src, pos);
    pos += 2;
    let bits = 16;

    function getBit() {
      const b = bitbuf & 1;
      bitbuf >>>= 1;
      bits -= 1;
      if (bits === 0) {
        bitbuf = u16le(src, pos);
        pos += 2;
        bits = 16;
      }
      return b;
    }

    while (true) {
      if (getBit()) {
        ensure(1);
        out[olen++] = src[pos++];
      } else {
        let disp, length;
        if (getBit()) {
          const word = u16le(src, pos);
          pos += 2;
          const hi = ((word & 0xf800) >>> 3) | (word & 0xff);
          disp = hi - 0x2000;
          length = ((word >>> 8) & 7) + 2;
          if (length === 2) {
            const cnt = src[pos++];
            if (cnt === 0) break;
            if (cnt === 1) continue;
            length = cnt + 1;
          }
        } else {
          const b1 = getBit();
          const b2 = getBit();
          length = (b1 << 1) + b2 + 2;
          disp = src[pos++] - 0x100;
        }
        ensure(length);
        for (let i = 0; i < length; i++) {
          out[olen] = out[olen + disp];
          olen++;
        }
      }
    }
    return out.subarray(0, olen);
  }

  class StreamingDisc {
    constructor(file) {
      this.file = file;
      this.rawMode = false;
    }

    async init() {
      const probe = new Uint8Array(await this.file.slice(16 * 2352, 16 * 2352 + 2352).arrayBuffer());
      if (probe.length === 2352) {
        const s2 = String.fromCharCode(probe[25], probe[26], probe[27], probe[28], probe[29]);
        const s1 = String.fromCharCode(probe[17], probe[18], probe[19], probe[20], probe[21]);
        if (s2 === 'CD001' || s1 === 'CD001') {
          this.rawMode = true;
          return;
        }
      }
      const p2 = new Uint8Array(await this.file.slice(16 * 2048, 16 * 2048 + 2048).arrayBuffer());
      const s0 = String.fromCharCode(p2[1], p2[2], p2[3], p2[4], p2[5]);
      if (s0 !== 'CD001') throw new Error('Not a valid ISO9660 or raw 2352-byte BIN image');
      this.rawMode = false;
    }

    async readRange(lba, offset, length) {
      if (length <= 0) return new Uint8Array(0);
      const startSec = lba + Math.floor(offset / 2048);
      const endSec = lba + Math.floor((offset + length - 1) / 2048);
      const count = endSec - startSec + 1;
      const rel = offset % 2048;

      if (!this.rawMode) {
        const startByte = startSec * 2048 + rel;
        return new Uint8Array(await this.file.slice(startByte, startByte + length).arrayBuffer());
      }

      const raw = new Uint8Array(await this.file.slice(startSec * 2352, (endSec + 1) * 2352).arrayBuffer());
      const out = new Uint8Array(count * 2048);
      for (let i = 0; i < count; i++) {
        const base = i * 2352;
        const hdr = raw[base + 15] === 2 ? 24 : 16;
        out.set(raw.subarray(base + hdr, base + hdr + 2048), i * 2048);
      }
      return out.subarray(rel, rel + length);
    }

    async listIsoFiles() {
      const pvd = await this.readRange(16, 0, 2048);
      const rootLba = u32le(pvd, 156 + 2);
      const rootSize = u32le(pvd, 156 + 10);
      const files = new Map();

      const walk = async (lba, size, prefix) => {
        const data = await this.readRange(lba, 0, size);
        let pos = 0;
        while (pos < data.length) {
          const recLen = data[pos];
          if (recLen === 0) {
            pos = (Math.floor(pos / 2048) + 1) * 2048;
            continue;
          }
          const extLba = u32le(data, pos + 2);
          const extSize = u32le(data, pos + 10);
          const flags = data[pos + 25];
          const nameLen = data[pos + 32];
          let name = '';
          for (let i = 0; i < nameLen; i++) name += String.fromCharCode(data[pos + 33 + i]);
          if (name !== '\x00' && name !== '\x01') {
            const clean = name.split(';')[0];
            const full = prefix + clean;
            if (flags & 2) {
              await walk(extLba, extSize, full + '/');
            } else {
              files.set(full.toUpperCase(), { path: full, lba: extLba, size: extSize });
            }
          }
          pos += recLen;
        }
      };

      await walk(rootLba, rootSize, '');
      return files;
    }

    async parseSetupDat(setupEntry) {
      const tail = await this.readRange(setupEntry.lba, setupEntry.size - 8, 8);
      const tblOff = u32le(tail, 0);
      const count = u32le(tail, 4);
      const tbl = await this.readRange(setupEntry.lba, tblOff, setupEntry.size - 8 - tblOff);

      const entries = [];
      let pos = 0;
      let off = 0x53;
      const readCstr = (buf, start, end) => {
        let s = '';
        for (let i = start; i < end && buf[i] !== 0; i++) s += String.fromCharCode(buf[i]);
        return s;
      };

      for (let i = 0; i < count; i++) {
        const recSize = u32le(tbl, pos);
        const rec = tbl.subarray(pos + 4, pos + 4 + recSize);
        pos += 4 + recSize;

        const relName = readCstr(rec, 6, 0x107).replace(/\\/g, '/');
        const subdir = readCstr(rec, 0x10b, 0x20b).replace(/\\/g, '/').replace(/^\/+|\/+$/g, '');
        const compFlag = rec[4];
        const numChunks = u32le(rec, 0x223);
        const chunks = [];
        let totalComp = 0;
        for (let c = 0; c < numChunks; c++) {
          const clen = u32le(rec, 0x22b + c * 4);
          chunks.push(clen);
          totalComp += clen;
        }
        if (relName !== '*EMPTY') {
          const fullRel = subdir ? `${subdir}/${relName}` : relName;
          entries.push({ path: fullRel, compFlag, dataOff: off, chunks, totalComp });
        }
        off += totalComp;
      }
      return entries;
    }

    async extractSetupEntry(setupEntry, item) {
      const parts = [];
      let total = 0;
      let cur = item.dataOff;
      for (const clen of item.chunks) {
        const rawChunk = await this.readRange(setupEntry.lba, cur, clen);
        cur += clen;
        const dec = item.compFlag > 0 ? lzexeDecompress(rawChunk) : rawChunk;
        parts.push(dec);
        total += dec.length;
      }
      const out = new Uint8Array(total);
      let p = 0;
      for (const part of parts) {
        out.set(part, p);
        p += part.length;
      }
      return out;
    }
  }

  global.SubTitansIso = { StreamingDisc, lzexeDecompress };
})(typeof self !== 'undefined' ? self : globalThis);
