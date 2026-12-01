const fs = require('fs');
const path = require('path');
const vm = require('vm');

const toolsDir = process.cwd();
const rootDir = path.resolve(toolsDir, '../..');
vm.runInThisContext(fs.readFileSync(path.join(toolsDir, 'shared.js'), 'utf8') + '\nglobalThis.CompilerAPI = API;');

const api = new CompilerAPI({
    readBuffer: async n => Uint8Array.from(fs.readFileSync(path.join(toolsDir, n))).buffer,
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

    const headers = JSON.parse(fs.readFileSync(path.join(toolsDir, 'gradius-headers.json'), 'utf8'));
    for (const [vpath, fpath] of Object.entries(headers)) {
        addFile(vpath, new Uint8Array(fs.readFileSync(fpath)));
    }

    const mode = process.argv[2]; // 'page' | 'startup' | 'vu1'
    const unit = process.argv[3]; // e.g. 'run_page_10.c' | 'startup_probe.c' | 'GradiusVu1Unity.cpp'
    const outPath = process.argv[4];

    const clang = await api.getModule('clang');
    const common = [
        '-cc1', '-triple', 'x86_64-unknown-freebsd12',
        '-target-cpu', 'btver2', '-target-feature', '+sse4.1',
        '-ferror-limit', '6', '-emit-obj', '-O2',
        '-mrelocation-model', 'pic', '-pic-level', '2',
        '-ffunction-sections', '-fdata-sections',
        '-D__PS4__', '-D__ORBIS__', '-D_BSD_SOURCE', '-D_LIBCPP_HAS_NO_LOCALE',
    ];

    if (mode === 'page') {
        addFile('gen/' + unit, new Uint8Array(fs.readFileSync(path.join(rootDir, 'build/dispatch', unit))));
        await api.run(clang, 'clang', ...common,
            '-std=c11', '-DPS2RECOMP_KERNEL',
            '-Iinc0', '-Igen', '-Iinc7', '-Iinc6',
            '-x', 'c', 'gen/' + unit, '-o', 'out.o');
    } else if (mode === 'startup') {
        // Add all generated *.inc files from build/ and build/dispatch/
        for (const f of fs.readdirSync(path.join(rootDir, 'build'))) {
            if (f.endsWith('.inc')) {
                addFile('gen/' + f, new Uint8Array(fs.readFileSync(path.join(rootDir, 'build', f))));
            }
        }
        for (const f of fs.readdirSync(path.join(rootDir, 'build/dispatch'))) {
            if (f.endsWith('.inc') || f.endsWith('.h')) {
                addFile('gen/' + f, new Uint8Array(fs.readFileSync(path.join(rootDir, 'build/dispatch', f))));
            }
        }
        await api.run(clang, 'clang', ...common,
            '-std=c11', '-DPS2RECOMP_KERNEL',
            '-Iinc0', '-Igen', '-Iinc7', '-Iinc6',
            '-x', 'c', 'inc0/startup_probe.c', '-o', 'out.o');
    } else if (mode === 'vu1') {
        let src = fs.readFileSync(path.join(rootDir, 'build/game-ps4/gen', unit), 'utf8');
        src = src.replace(/#include ".*\/(ps2_vu1_(?:upper|lower)\.cpp)"/g, '#include "$1"');
        addFile('gen/' + unit, new TextEncoder().encode(src));
        await api.run(clang, 'clang', ...common,
            '-std=gnu++2a', '-fno-rtti',
            '-Iinc1', '-Iinc2', '-Iinc3', '-Iinc4',
            '-Iinc5', '-Iinc7', '-Iinc6',
            '-x', 'c++', 'gen/' + unit, '-o', 'out.o');
    } else {
        throw new Error('Unknown mode: ' + mode);
    }

    fs.mkdirSync(path.dirname(outPath), { recursive: true });
    fs.writeFileSync(outPath, api.memfs.getFileContents('out.o'));
})().catch(e => { console.error(e); process.exitCode = 1; });
