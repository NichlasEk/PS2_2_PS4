import {WASI, File, OpenFile, ConsoleStdout, PreopenDirectory} from '@bjorn3/browser_wasi_shim';

export async function convertElf(elf, libraries, module) {
    const work = new PreopenDirectory('/work', [['game', new File(elf)]]);
    const lib = new PreopenDirectory('/sdk/lib', libraries.map(([name, bytes]) => [name, new File(bytes)]));
    const errors = [];
    const wasi = new WASI(['create-fself', '-in', '/work/game', '-out', '/work/game.oelf',
        '--eboot', '/work/eboot.bin', '--paid', '0x3800000000000011'], ['OO_PS4_TOOLCHAIN=/sdk'],
        [new OpenFile(new File([])), ConsoleStdout.lineBuffered(s => errors.push(s)),
        ConsoleStdout.lineBuffered(s => errors.push(s)), work, lib]);
    const instance = await WebAssembly.instantiate(module, {wasi_snapshot_preview1:wasi.wasiImport});
    if (wasi.start(instance)) throw Error(errors.join('\n') || 'Could not create eboot.bin');
    return work.dir.contents.get('eboot.bin').data;
}
