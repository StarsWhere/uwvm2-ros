#!/usr/bin/env python3
"""Build the fixed recovery timer and import-free crash qualification modules."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
from build import FLAGS, digest_file


# The isolated crash executes the ordinary Wasm unreachable opcode.
PREFIX = '0061736d0100000001040160000003020100070a01065f73746172740000'
MODULES = {
    'wasm-crash-isolation': PREFIX + '0a05010300000b',
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--clang', default='clang-19')
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    manifest = {'schema': 'wros.qualification-guests.v1', 'suite': 'lifecycle',
                'builderSha256': hashlib.sha256(Path(__file__).read_bytes()).hexdigest(), 'artifacts': {}}
    source = Path(__file__).with_name('recovery.c').resolve()
    compiler = Path(shutil.which(args.clang) or args.clang).resolve(strict=True)
    linker = Path(subprocess.check_output([str(compiler), '-print-prog-name=wasm-ld'], text=True).strip()).resolve(strict=True)
    manifest.update(sourceSha256=digest_file(source), compilerSha256=digest_file(compiler),
                    linkerSha256=digest_file(linker), flags=FLAGS)
    recovery = output/'deployment-recovery.wasm'
    subprocess.run([str(compiler), *FLAGS, str(source), '-o', str(recovery)], check=True)
    with tempfile.TemporaryDirectory(dir=output) as temporary:
        rebuilt = Path(temporary)/'recovery.wasm'
        subprocess.run([str(compiler), *FLAGS, str(source), '-o', str(rebuilt)], check=True)
        if digest_file(recovery) != digest_file(rebuilt):
            raise ValueError('Recovery module is not reproducible')
    manifest['artifacts']['deployment-recovery'] = {'sha256': digest_file(recovery), 'bytes': recovery.stat().st_size}
    for name, image in MODULES.items():
        data = bytes.fromhex(image)
        (output / (name + '.wasm')).write_bytes(data)
        manifest['artifacts'][name] = {'sha256': hashlib.sha256(data).hexdigest(), 'bytes': len(data)}
    (output / 'manifest.json').write_text(json.dumps(manifest, sort_keys=True, indent=2) + '\n', encoding='utf-8')
    print(json.dumps(manifest, sort_keys=True))


if __name__ == '__main__':
    main()
