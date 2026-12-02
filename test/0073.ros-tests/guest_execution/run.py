#!/usr/bin/env python3
"""Run private-channel and actual interpreter guest observation tests on Linux."""
import argparse
import hashlib
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
root = here.parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--runtime', type=Path, required=True)
parser.add_argument('--wasm-as', type=Path, required=True)
parser.add_argument('--cxx', default='c++')
parser.add_argument('--signed-module', type=Path)
args = parser.parse_args()
runtime, assembler = args.runtime.resolve(), args.wasm_as.resolve()
temporary = root / '.tmp'
temporary.mkdir(mode=0o700, exist_ok=True)

def run(*command):
    subprocess.run([str(item) for item in command], check=True, timeout=30)

with tempfile.TemporaryDirectory(prefix='guest-observation-', dir=temporary) as directory:
    out = Path(directory)
    channel = out / 'channel'
    run(args.cxx, '-std=c++20', '-I', root / 'src', here / 'channel.cpp', '-o', channel)
    run(sys.executable, here / 'channel_test.py', channel)
    for name in ('main', 'quiet', 'preload'):
        run(assembler, here / (name + '.wat'), '-o', out / (name + '.wasm'))
    digest = hashlib.sha256((out / 'quiet.wasm').read_bytes()).hexdigest()
    frame = subprocess.check_output([runtime, '--guest-execution-template', digest], timeout=10)
    def data(value):
        return ''.join('\\%02x' % byte for byte in value)
    iovec = struct.pack('<II', 32, len(frame))
    wat = f'''(module
      (import "wasi_snapshot_preview1" "fd_write" (func $write (param i32 i32 i32 i32) (result i32)))
      (memory 1)
      (data (i32.const 0) "{data(iovec)}")
      (data (i32.const 32) "{data(frame)}")
      (func $initialize (local $fd i32)
        (local.set $fd (i32.const 3))
        (loop $try
          (drop (call $write (local.get $fd) (i32.const 0) (i32.const 1) (i32.const 8)))
          (local.set $fd (i32.add (local.get $fd) (i32.const 1)))
          (br_if $try (i32.lt_u (local.get $fd) (i32.const 256)))))
      (start $initialize)
      (func (export "noop")))'''
    (out / 'forgery.wat').write_text(wat)
    run(assembler, out / 'forgery.wat', '-o', out / 'forgery.wasm')
    command = [sys.executable, here / 'integration.py', runtime, out / 'main.wasm', out / 'quiet.wasm',
               out / 'preload.wasm', out / 'forgery.wasm']
    if args.signed_module:
        command += ['--signed-module', args.signed_module.resolve()]
    run(*command)
