"""Build the pinned EERecomp analyzer and map the verified Gradius V executable."""
import argparse
from pathlib import Path
import subprocess

from startup import ROOT, read_gradius_elf


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('disc', type=Path)
    elf = read_gradius_elf(parser.parse_args().disc)
    build = ROOT/'build'/'ee-map'
    build.mkdir(parents=True, exist_ok=True)
    binary = build/'gradius-v.elf'
    binary.write_bytes(elf)
    subprocess.run(['bash', ROOT/'tools/fetch_external.sh'], check=True)
    subprocess.run(['cmake', '-G', 'Ninja', '-S', ROOT/'external/PS2-Recomp-Tool',
                    '-B', build, '-DEE_BUILD_TESTS=OFF', '-DEE_BUILD_STUDIO=OFF',
                    '-DEE_BUILD_LAUNCHER=OFF', '-DEE_BUILD_ETOOLS=OFF'], check=True)
    subprocess.run(['cmake', '--build', build, '--target', 'ee-analyze', '-j4'], check=True)
    subprocess.run([build/'tools/ee-analyze/ee-analyze', binary, '--csv', build/'functions.csv'],
                   check=True)


if __name__ == '__main__':
    main()
