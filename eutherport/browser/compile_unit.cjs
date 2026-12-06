const fs = require('fs');
const path = require('path');
const vm = require('vm');

const toolsDir = process.cwd();
vm.runInThisContext(fs.readFileSync(path.join(toolsDir, 'shared.js'), 'utf8') + '\nglobalThis.CompilerAPI = API;');

const api = new CompilerAPI({
    readBuffer: async n => {
        if (n === 'sysroot.tar') return new ArrayBuffer(0);
        return Uint8Array.from(fs.readFileSync(path.join(toolsDir, n))).buffer;
    },
    compileStreaming: async n => WebAssembly.compile(fs.readFileSync(path.join(toolsDir, n))),
    hostWrite: s => process.stderr.write(s),
});

(async () => {
    await api.ready;
    const dirs = new Set();
    const ensureDir = p => {
        const parts = p.split('/');
        for (let i = 1; i < parts.length; i++) {
            const d = parts.slice(0, i).join('/');
            if (!dirs.has(d)) { api.memfs.addDirectory(d); dirs.add(d); }
        }
    };
    const addFile = (vpath, buf) => {
        ensureDir(vpath);
        api.memfs.addFile(vpath, buf);
    };

    const headers = JSON.parse(fs.readFileSync(path.join(toolsDir, 'st-headers.json'), 'utf8'));
    for (const [vpath, fpath] of Object.entries(headers)) {
        addFile(vpath, new Uint8Array(fs.readFileSync(fpath)));
    }

    const genDir = process.argv[2];
    const unit = process.argv[3]; // e.g. 'chunk_00.c' or 'dispatch.c'
    const outPath = process.argv[4];

    addFile('gen/funcs.h', new Uint8Array(fs.readFileSync(path.join(genDir, 'funcs.h'))));
    addFile('gen/' + unit, new Uint8Array(fs.readFileSync(path.join(genDir, unit))));

    const clang = await api.getModule('clang');
    const args = [
        '-cc1', '-triple', 'x86_64-unknown-freebsd12',
        '-target-cpu', 'btver2',
        '-ferror-limit', '6', '-emit-obj', '-O1',
        '-mrelocation-model', 'pic', '-pic-level', '2',
        '-std=gnu99', '-w',
        '-D__PS4__', '-D__ORBIS__', '-D_BSD_SOURCE',
        '-Iinc0', '-Igen', '-Iinc2', '-Iinc1',
        '-x', 'c', 'gen/' + unit, '-o', 'out.o',
    ];
    await api.run(clang, 'clang', ...args);
    fs.mkdirSync(path.dirname(outPath), { recursive: true });
    fs.writeFileSync(outPath, api.memfs.getFileContents('out.o'));
})().catch(e => { console.error(e); process.exitCode = 1; });
