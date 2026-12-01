// Gradius V EutherPort Browser Build Worker (translate / compile / link)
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
        if (type === 0 || type === 48) { // regular file
            files[name] = bytes.slice(off, off + size);
        }
        off += Math.ceil(size / 512) * 512;
    }
    return files;
}

async function sha256Hex(bytes) {
    const dig = await crypto.subtle.digest('SHA-256', bytes);
    return Array.from(new Uint8Array(dig)).map(b => b.toString(16).padStart(2, '0')).join('');
}

let cachedMemfs = null;
let cachedClangMod = null;
let cachedHeaders = null;

async function ensureCompiler(baseUrl) {
    if (!cachedMemfs) cachedMemfs = await fetchGunzip(baseUrl + '/build/memfs.gz');
    if (!cachedClangMod) {
        const wasm = await fetchGunzip(baseUrl + '/build/clang.gz');
        cachedClangMod = await WebAssembly.compile(wasm);
    }
    if (!cachedHeaders) {
        const tarBytes = await fetchGunzip(baseUrl + '/build/headers.tar.gz');
        cachedHeaders = untar(tarBytes);
    }
}

function makeApi(baseUrl, wasmMap) {
    return new API({
        readBuffer: async name => {
            if (name === 'memfs') return cachedMemfs.buffer.slice(0);
            if (name === 'sysroot.tar') return new ArrayBuffer(0);
            throw new Error('Unexpected readBuffer: ' + name);
        },
        compileStreaming: async name => {
            if (wasmMap[name]) return wasmMap[name];
            throw new Error('Unexpected compileStreaming: ' + name);
        },
        hostWrite: () => {},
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
            self.postMessage({ id: msg.id, status: 'Laddar WASI Python-translator...' });
            const [pyBytes, toolsTar] = await Promise.all([
                fetchGunzip(msg.baseUrl + '/build/python.wasm.gz'),
                fetchGunzip(msg.baseUrl + '/build/tools.tar.gz'),
            ]);
            const filesMap = untar(toolsTar);
            const pyMod = await WebAssembly.compile(pyBytes);
            self.postMessage({ id: msg.id, status: 'Översätter EE + VU1 från SLUS_207.12 (tar ~45s)...' });
            const out = await GradiusTranslator.translateElf(msg.elfBytes, filesMap, pyMod);
            self.postMessage({ id: msg.id, ok: true, out });
            return;
        }

        if (msg.type === 'compile') {
            await ensureCompiler(msg.baseUrl);
            const api = makeApi(msg.baseUrl, { clang: cachedClangMod });
            await api.ready;
            populateFiles(api.memfs, cachedHeaders);
            if (msg.extraFiles) populateFiles(api.memfs, msg.extraFiles);

            const common = [
                '-cc1', '-triple', 'x86_64-unknown-freebsd12',
                '-target-cpu', 'btver2', '-target-feature', '+sse4.1',
                '-ferror-limit', '6', '-emit-obj', '-O2',
                '-mrelocation-model', 'pic', '-pic-level', '2',
                '-ffunction-sections', '-fdata-sections',
                '-D__PS4__', '-D__ORBIS__', '-D_BSD_SOURCE', '-D_LIBCPP_HAS_NO_LOCALE',
            ];
            let args;
            if (msg.mode === 'page') {
                args = [...common, '-std=c11', '-DPS2RECOMP_KERNEL',
                    '-Iinc0', '-Igen', '-Iinc7', '-Iinc6', '-x', 'c', 'gen/' + msg.unit, '-o', 'out.o'];
            } else if (msg.mode === 'startup') {
                args = [...common, '-std=c11', '-DPS2RECOMP_KERNEL',
                    '-Iinc0', '-Igen', '-Iinc7', '-Iinc6', '-x', 'c', 'inc0/startup_probe.c', '-o', 'out.o'];
            } else {
                args = [...common, '-std=gnu++2a', '-fno-rtti',
                    '-Iinc1', '-Iinc2', '-Iinc3', '-Iinc4', '-Iinc5', '-Iinc7', '-Iinc6',
                    '-x', 'c++', 'gen/' + msg.unit, '-o', 'out.o'];
            }
            const clang = await api.getModule('clang');
            await api.run(clang, 'clang', ...args);
            const obj = new Uint8Array(api.memfs.getFileContents('out.o'));
            const sha = await sha256Hex(obj);
            self.postMessage({ id: msg.id, ok: true, objName: msg.objName, bytes: obj, sha }, [obj.buffer]);
            return;
        }

        if (msg.type === 'link') {
            if (!cachedMemfs) cachedMemfs = await fetchGunzip(msg.baseUrl + '/build/memfs.gz');
            const [lldBytes, linkTar, fselfBytes, pipeBytes] = await Promise.all([
                fetchGunzip(msg.baseUrl + '/build/lld.gz'),
                fetchGunzip(msg.baseUrl + '/build/link.tar.gz'),
                fetchGunzip(msg.baseUrl + '/build/create-fself.wasm.gz'),
                fetchGunzip(msg.baseUrl + '/build/pipeline.json.gz'),
            ]);
            const pipe = JSON.parse(new TextDecoder().decode(pipeBytes));
            const linkFiles = untar(linkTar);
            const lldMod = await WebAssembly.compile(lldBytes);
            const api = makeApi(msg.baseUrl, { lld: lldMod });
            await api.ready;
            for (const [k, v] of Object.entries(linkFiles)) api.memfs.addFile(k, v);
            for (const [k, v] of Object.entries(msg.objects)) api.memfs.addFile(k, v);

            const lld = await api.getModule('lld');
            await api.run(lld, 'wasm-ld', '-flavor', 'gnu', ...pipe.args, '-o', 'gradius_v.elf');
            const elf = new Uint8Array(api.memfs.getFileContents('gradius_v.elf'));

            const fselfMod = await WebAssembly.compile(fselfBytes);
            const sdkLibs = pipe.sdk_libs.map(name => [name, linkFiles[name]]);
            const eboot = await GradiusFself.convertElf(elf, sdkLibs, fselfMod);
            const sha = await sha256Hex(eboot);
            self.postMessage({ id: msg.id, ok: true, eboot, sha }, [eboot.buffer]);
            return;
        }
    } catch (err) {
        self.postMessage({ id: msg.id, ok: false, error: String(err && err.stack || err) });
    }
};
