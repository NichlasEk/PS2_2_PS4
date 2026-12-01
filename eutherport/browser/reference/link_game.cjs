const fs = require('fs');
const path = require('path');
const vm = require('vm');
const crypto = require('crypto');

const toolsDir = process.cwd();
vm.runInThisContext(fs.readFileSync(path.join(toolsDir, 'shared.js'), 'utf8') + '\nglobalThis.CompilerAPI = API;');
vm.runInThisContext(fs.readFileSync(path.join(toolsDir, 'fself.js'), 'utf8'));

const api = new CompilerAPI({
    readBuffer: async n => Uint8Array.from(fs.readFileSync(path.join(toolsDir, n))).buffer,
    compileStreaming: async n => WebAssembly.compile(fs.readFileSync(path.join(toolsDir, n))),
    hostWrite: s => process.stderr.write(s),
});

(async () => {
    await api.ready;
    const meta = JSON.parse(fs.readFileSync(path.join(toolsDir, 'link-args.json'), 'utf8'));
    const linkDir = path.join(toolsDir, 'link-inputs');
    const objDir = path.join(toolsDir, 'objects');

    for (const f of fs.readdirSync(linkDir)) {
        api.memfs.addFile(f, new Uint8Array(fs.readFileSync(path.join(linkDir, f))));
    }
    for (const objName of meta.private_objs) {
        api.memfs.addFile(objName, new Uint8Array(fs.readFileSync(path.join(objDir, objName))));
    }

    const lld = await api.getModule('lld');
    console.log('Linking Gradius V ELF in WASM LLD...');
    await api.run(lld, 'wasm-ld', '-flavor', 'gnu', ...meta.args, '-o', 'gradius_v.elf');
    const elf = new Uint8Array(api.memfs.getFileContents('gradius_v.elf'));
    console.log(`Linked gradius_v.elf (${elf.length} bytes)`);

    const fselfMod = await WebAssembly.compile(fs.readFileSync(path.join(toolsDir, 'create-fself.wasm')));
    const sdkLibs = meta.sdk_libs.map(name => [name, new Uint8Array(fs.readFileSync(path.join(linkDir, name)))]);
    console.log('Converting ELF to FSELF (eboot.bin) in WASM create-fself...');
    const eboot = await GradiusFself.convertElf(elf, sdkLibs, fselfMod);

    const fixtureDir = path.join(toolsDir, 'fixture');
    fs.mkdirSync(fixtureDir, { recursive: true });
    fs.writeFileSync(path.join(fixtureDir, 'gradius_v.elf'), elf);
    fs.writeFileSync(path.join(fixtureDir, 'eboot.bin'), eboot);
    const sha = crypto.createHash('sha256').update(eboot).digest('hex');
    fs.writeFileSync(path.join(fixtureDir, 'executable.tsv'), `${eboot.length} ${sha}\n`);
    console.log(`Wrote fixture/eboot.bin (${eboot.length} bytes, sha256=${sha})`);
})().catch(e => { console.error(e); process.exitCode = 1; });
