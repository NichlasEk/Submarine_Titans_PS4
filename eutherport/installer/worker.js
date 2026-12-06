// Submarine Titans EutherPort Browser Build Worker (translate / compile / link)
importScripts('/build/shared.js', '/build/fself.js', '/build/translator.js');

async function fetchGunzip(url) {
    const resp = await fetch(url);
    if (!resp.ok) throw new Error('HTTP ' + resp.status + ' for ' + url);
    const ds = new DecompressionStream('gzip');
    const buf = await new Response(resp.body.pipeThrough(ds)).arrayBuffer();
    return new Uint8Array(buf);
}

function untar(bytes) {
    const files = {};
    let off = 0;
    const dec = new TextDecoder();
    while (off + 512 <= bytes.length) {
        const hdr = bytes.subarray(off, off + 512);
        if (hdr.every(b => b === 0)) break;
        const name = dec.decode(hdr.subarray(0, 100)).replace(/\0.*$/, '');
        const sizeStr = dec.decode(hdr.subarray(124, 136)).replace(/\0.*$/, '').trim();
        const size = parseInt(sizeStr || '0', 8);
        const type = hdr[156];
        off += 512;
        if (type === 0 || type === 48) {
            files[name] = bytes.slice(off, off + size);
        }
        off += Math.ceil(size / 512) * 512;
    }
    return files;
}

const SHA_K = new Uint32Array([
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2,
]);
function sha256Hex(bytes) {
    const u8 = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
    const len = u8.length;
    const total = ((len + 9 + 63) & ~63);
    const buf = new Uint8Array(total);
    buf.set(u8);
    buf[len] = 0x80;
    const dv = new DataView(buf.buffer);
    dv.setUint32(total - 8, Math.floor(len / 0x20000000), false);
    dv.setUint32(total - 4, (len << 3) >>> 0, false);
    let h0=0x6a09e667,h1=0xbb67ae85,h2=0x3c6ef372,h3=0xa54ff53a,h4=0x510e527f,h5=0x9b05688c,h6=0x1f83d9ab,h7=0x5be0cd19;
    const w = new Uint32Array(64);
    for (let off = 0; off < total; off += 64) {
        for (let i = 0; i < 16; i++) w[i] = dv.getUint32(off + i * 4, false);
        for (let i = 16; i < 64; i++) {
            const s0 = ((w[i-15]>>>7)|(w[i-15]<<25)) ^ ((w[i-15]>>>18)|(w[i-15]<<14)) ^ (w[i-15]>>>3);
            const s1 = ((w[i-2]>>>17)|(w[i-2]<<15)) ^ ((w[i-2]>>>19)|(w[i-2]<<13)) ^ (w[i-2]>>>10);
            w[i] = (w[i-16] + s0 + w[i-7] + s1) >>> 0;
        }
        let a=h0,b=h1,c=h2,d=h3,e=h4,f=h5,g=h6,h=h7;
        for (let i = 0; i < 64; i++) {
            const S1 = ((e>>>6)|(e<<26)) ^ ((e>>>11)|(e<<21)) ^ ((e>>>25)|(e<<7));
            const ch = (e & f) ^ (~e & g);
            const t1 = (h + S1 + ch + SHA_K[i] + w[i]) >>> 0;
            const S0 = ((a>>>2)|(a<<30)) ^ ((a>>>13)|(a<<19)) ^ ((a>>>22)|(a<<10));
            const maj = (a & b) ^ (a & c) ^ (b & c);
            const t2 = (S0 + maj) >>> 0;
            h=g; g=f; f=e; e=(d+t1)>>>0; d=c; c=b; b=a; a=(t1+t2)>>>0;
        }
        h0=(h0+a)>>>0; h1=(h1+b)>>>0; h2=(h2+c)>>>0; h3=(h3+d)>>>0;
        h4=(h4+e)>>>0; h5=(h5+f)>>>0; h6=(h6+g)>>>0; h7=(h7+h)>>>0;
    }
    return [h0,h1,h2,h3,h4,h5,h6,h7].map(x => x.toString(16).padStart(8,'0')).join('');
}

let cachedMemfsMod = null;
let cachedClangMod = null;
let cachedHeaders = null;

async function ensureCompiler(msg) {
    if (msg.memfsMod) cachedMemfsMod = msg.memfsMod;
    if (msg.clangMod) cachedClangMod = msg.clangMod;
    if (msg.headers) cachedHeaders = msg.headers;
    if (!cachedMemfsMod) cachedMemfsMod = await WebAssembly.compile(await fetchGunzip(msg.baseUrl + '/build/memfs.gz'));
    if (!cachedClangMod) cachedClangMod = await WebAssembly.compile(await fetchGunzip(msg.baseUrl + '/build/clang.gz'));
    if (!cachedHeaders) cachedHeaders = untar(await fetchGunzip(msg.baseUrl + '/build/headers.tar.gz'));
}

function makeApi(wasmMap, stderrOut) {
    return new API({
        readBuffer: async name => {
            if (name === 'sysroot.tar') return new ArrayBuffer(0);
            throw new Error('Unexpected readBuffer: ' + name);
        },
        compileStreaming: async name => {
            if (wasmMap[name]) return wasmMap[name];
            throw new Error('Unexpected compileStreaming: ' + name);
        },
        hostWrite: s => { if (stderrOut) stderrOut.push(s); },
    });
}

function populateFiles(memfs, fileMap) {
    const dirs = new Set();
    for (const [vpath, bytes] of Object.entries(fileMap)) {
        const parts = vpath.split('/');
        for (let i = 1; i < parts.length; i++) {
            const d = parts.slice(0, i).join('/');
            if (!dirs.has(d)) { memfs.addDirectory(d); dirs.add(d); }
        }
        memfs.addFile(vpath, bytes);
    }
}

self.onmessage = async (ev) => {
    const msg = ev.data;
    try {
        if (msg.type === 'translate') {
            const [pyBytes, toolsTar] = await Promise.all([
                fetchGunzip(msg.baseUrl + '/build/python.wasm.gz'),
                fetchGunzip(msg.baseUrl + '/build/tools.tar.gz'),
            ]);
            const filesMap = untar(toolsTar);
            const pyMod = await WebAssembly.compile(pyBytes);
            const out = await GradiusTranslator.translateElf(msg.exeBytes, filesMap, pyMod);
            self.postMessage({ id: msg.id, ok: true, out });
            return;
        }

        if (msg.type === 'compile') {
            await ensureCompiler(msg);
            const stderr = [];
            const api = makeApi({ memfs: cachedMemfsMod, clang: cachedClangMod }, stderr);
            await api.ready;
            populateFiles(api.memfs, cachedHeaders);
            if (msg.extraFiles) populateFiles(api.memfs, msg.extraFiles);

            const args = [
                '-cc1', '-triple', 'x86_64-unknown-freebsd12',
                '-target-cpu', 'btver2',
                '-ferror-limit', '6', '-emit-obj', '-O1',
                '-mrelocation-model', 'pic', '-pic-level', '2',
                '-std=gnu99', '-w',
                '-D__PS4__', '-D__ORBIS__', '-D_BSD_SOURCE',
                '-Iinc0', '-Igen', '-Iinc2', '-Iinc1',
                '-x', 'c', 'gen/' + msg.unit, '-o', 'out.o',
            ];
            const clang = await api.getModule('clang');
            try {
                await api.run(clang, 'clang', ...args);
            } catch (e) {
                throw new Error('Compile failed for ' + msg.unit + ': ' + (stderr.join('').slice(-600) || String(e)));
            }
            const obj = new Uint8Array(api.memfs.getFileContents('out.o'));
            const sha = sha256Hex(obj);
            self.postMessage({ id: msg.id, ok: true, objName: msg.objName, bytes: obj, sha }, [obj.buffer]);
            return;
        }

        if (msg.type === 'link') {
            if (msg.memfsMod) cachedMemfsMod = msg.memfsMod;
            if (!cachedMemfsMod) cachedMemfsMod = await WebAssembly.compile(await fetchGunzip(msg.baseUrl + '/build/memfs.gz'));
            const [lldBytes, linkTar, fselfBytes, pipeBytes] = await Promise.all([
                fetchGunzip(msg.baseUrl + '/build/lld.gz'),
                fetchGunzip(msg.baseUrl + '/build/link.tar.gz'),
                fetchGunzip(msg.baseUrl + '/build/create-fself.wasm.gz'),
                fetchGunzip(msg.baseUrl + '/build/pipeline.json.gz'),
            ]);
            const pipe = JSON.parse(new TextDecoder().decode(pipeBytes));
            const linkFiles = untar(linkTar);
            const lldMod = await WebAssembly.compile(lldBytes);
            const stderr = [];
            const api = makeApi({ memfs: cachedMemfsMod, lld: lldMod }, stderr);
            await api.ready;
            for (const [k, v] of Object.entries(linkFiles)) api.memfs.addFile(k, v);
            for (const [k, v] of Object.entries(msg.objects)) api.memfs.addFile(k, v);

            const lld = await api.getModule('lld');
            try {
                await api.run(lld, 'wasm-ld', '-flavor', 'gnu', ...pipe.args, '-o', 'st.elf');
            } catch (e) {
                throw new Error('Link failed: ' + (stderr.join('').slice(-600) || String(e)));
            }
            const elf = new Uint8Array(api.memfs.getFileContents('st.elf'));
            const fselfMod = await WebAssembly.compile(fselfBytes);
            const sdkLibs = pipe.sdk_libs.map(name => [name, linkFiles[name]]);
            const eboot = await GradiusFself.convertElf(elf, sdkLibs, fselfMod);
            const sha = sha256Hex(eboot);
            self.postMessage({ id: msg.id, ok: true, eboot, sha }, [eboot.buffer]);
            return;
        }
    } catch (err) {
        self.postMessage({ id: msg.id, ok: false, error: err && err.message ? err.message : String(err) });
    }
};
