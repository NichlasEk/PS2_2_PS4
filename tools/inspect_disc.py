"""Identify a PS2 boot ELF on a raw Mode 2 or cooked ISO 9660 disc."""
import argparse
import hashlib
import re
import struct


class Disc:
    def __init__(self, file):
        self.file = file
        for self.stride, self.skip in ((2048, 0), (2352, 24)):
            descriptor = self.read(16, 2048)
            if descriptor[:7] == b'\x01CD001\x01':
                self.root = self.extent(descriptor[156:])
                return
        raise ValueError('No ISO 9660 primary volume descriptor at sector 16')

    def read(self, sector, size):
        result = bytearray()
        while size:
            self.file.seek(sector * self.stride + self.skip)
            chunk = self.file.read(min(size, 2048))
            if len(chunk) != min(size, 2048):
                raise ValueError('Truncated disc extent')
            result.extend(chunk)
            size -= len(chunk)
            sector += 1
        return result

    @staticmethod
    def extent(record):
        return (struct.unpack_from('<I', record, 2)[0],
                struct.unpack_from('<I', record, 10)[0])

    def locate(self, path):
        extent = self.root
        for component in re.split(r'[\\/]+', path.strip('\\/')):
            data = self.read(*extent)
            pos = 0
            while pos < len(data):
                length = data[pos]
                if not length:
                    pos = (pos // 2048 + 1) * 2048
                    continue
                record = data[pos:pos + length]
                name = record[33:33 + record[32]].decode('ascii').split(';')[0]
                if name.upper() == component.upper().split(';')[0]:
                    extent = self.extent(record)
                    break
                pos += length
            else:
                raise ValueError(f'Missing disc entry {component}')
        return extent

    def lookup(self, path):
        return self.read(*self.locate(path))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=argparse.FileType('rb'))
    with parser.parse_args().image as image:
        digest = hashlib.file_digest(image, 'sha256').hexdigest()
        disc = Disc(image)
        config = disc.lookup('SYSTEM.CNF').decode('ascii').strip()
        print(config)
        boot = re.search(r'(?im)^\s*BOOT2\s*=\s*cdrom0:([^\r\n]+)', config)
        if not boot:
            raise ValueError('Missing BOOT2 entry')
        elf = disc.lookup(boot[1].strip())
        if elf[:6] != b'\x7fELF\x01\x01' or struct.unpack_from('<H', elf, 18)[0] != 8:
            raise ValueError('Expected a 32-bit little-endian MIPS ELF')
        entry, phoff = struct.unpack_from('<II', elf, 24)
        stride, count = struct.unpack_from('<HH', elf, 42)
        print(f'Disc sector size: {disc.stride}\nDisc SHA-256: {digest}')
        print(f'ELF size: {len(elf)}\nELF SHA-256: {hashlib.sha256(elf).hexdigest()}')
        print(f'Entry point: 0x{entry:08x}')
        for i in range(count):
            kind, offset, addr, _, size, mem, flags, _ = struct.unpack_from(
                '<8I', elf, phoff + i * stride)
            if kind == 1:
                print(f'LOAD addr=0x{addr:08x} offset=0x{offset:x} '
                      f'filesz=0x{size:x} memsz=0x{mem:x} flags={flags}')


if __name__ == '__main__':
    main()
