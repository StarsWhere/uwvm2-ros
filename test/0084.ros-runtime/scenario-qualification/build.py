#!/usr/bin/env python3
"""Reproducibly compile the four fixed communication qualification guests."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

SOURCE = Path(__file__).with_name('guest.c').resolve()
SCENARIOS = {'permission-denial': 1, 'message-surge': 2, 'deployment': 3, 'navigation-operation': 4}
FLAGS = ['--target=wasm32-unknown-unknown', '-nostdlib', '-O2', '-ffreestanding', '-fno-builtin',
         '-Wl,--no-entry', '-Wl,--export-memory', '-Wl,--initial-memory=131072',
         '-Wl,-z,stack-size=32768', '-Wl,--strip-all']


def digest(data):
    return hashlib.sha256(data).hexdigest()


def digest_file(path):
    with Path(path).open('rb') as source:
        return hashlib.file_digest(source, 'sha256').hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--clang', default='clang-18')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    compiler = Path(shutil.which(args.clang) or args.clang).resolve(strict=True)
    linker = Path(subprocess.check_output([str(compiler), '-print-prog-name=wasm-ld'], text=True).strip()).resolve(strict=True)
    version = subprocess.check_output([str(compiler), '--version'], text=True).splitlines()[0]
    manifest = {'schema': 'wros.qualification-guests.v1',
                'compiler': {'version': version, 'sha256': digest_file(compiler)}, 'linkerSha256': digest_file(linker),
                'sourceSha256': digest(SOURCE.read_bytes()), 'builderSha256': digest_file(__file__), 'flags': FLAGS, 'artifacts': {}}
    with tempfile.TemporaryDirectory(prefix='.build-', dir=output) as scratch:
        scratch = Path(scratch)
        for name, mode in SCENARIOS.items():
            builds = []
            for index in range(2):
                target = scratch / (str(index) + '-' + name + '.wasm')
                subprocess.run([str(compiler), *FLAGS, '-DSCENARIO=' + str(mode), str(SOURCE), '-o', str(target)], check=True)
                builds.append(target.read_bytes())
            if builds[0] != builds[1] or builds[0][:4] != b'\0asm':
                raise RuntimeError('Wasm build is not reproducible: ' + name)
            (output / (name + '.wasm')).write_bytes(builds[0])
            manifest['artifacts'][name] = {'sha256': digest(builds[0]), 'bytes': len(builds[0])}
    (output / 'manifest.json').write_text(json.dumps(manifest, sort_keys=True, indent=2) + '\n', encoding='utf-8')
    print(json.dumps(manifest, sort_keys=True))


if __name__ == '__main__':
    main()
