import {WASI, File, Directory, OpenFile, ConsoleStdout, PreopenDirectory} from '@bjorn3/browser_wasi_shim';

export async function translateElf(elfBytes, filesMap, pythonWasmModule) {
    // Build virtual /work directory tree from filesMap ({'tools/startup.py': Uint8Array, ...})
    const rootMap = new Map();
    const putFile = (relPath, data) => {
        const parts = relPath.split('/');
        let dir = rootMap;
        for (let i = 0; i < parts.length - 1; i++) {
            if (!dir.has(parts[i])) dir.set(parts[i], new Directory(new Map()));
            dir = dir.get(parts[i]).contents;
        }
        dir.set(parts[parts.length - 1], new File(data));
    };
    putFile('slus_207_12.elf', elfBytes);
    for (const [k, v] of Object.entries(filesMap)) putFile(k, v);

    const work = new PreopenDirectory('/work', rootMap);
    const logs = [];
    const wasi = new WASI(
        ['python', '/work/translate.py', '/work'],
        ['PYTHONDONTWRITEBYTECODE=1'],
        [
            new OpenFile(new File([])),
            ConsoleStdout.lineBuffered(s => logs.push(s)),
            ConsoleStdout.lineBuffered(s => logs.push(s)),
            work,
        ]
    );
    const instance = await WebAssembly.instantiate(pythonWasmModule, {
        wasi_snapshot_preview1: wasi.wasiImport,
    });
    const code = wasi.start(instance);
    if (code) throw new Error('Translator failed (' + code + '):\n' + logs.join('\n'));

    // Collect /work/out recursively into a flat map
    const outFiles = {};
    const collect = (dir, prefix) => {
        for (const [name, entry] of dir.contents.entries()) {
            const p = prefix ? prefix + '/' + name : name;
            if (entry instanceof Directory) collect(entry, p);
            else if (entry instanceof File) outFiles[p] = new Uint8Array(entry.data);
        }
    };
    const outDir = work.dir.contents.get('out');
    if (!outDir) throw new Error('Translator produced no /work/out:\n' + logs.join('\n'));
    collect(outDir, '');
    return outFiles;
}
