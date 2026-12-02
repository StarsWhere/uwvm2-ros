#!/usr/bin/env python3
"""Observe actual interpreter execution without using stdout or process liveness as proof."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import select
import socket
import subprocess
import sys
import time

parser = argparse.ArgumentParser(description=__doc__)
for name in ('runtime', 'wasi_module', 'quiet_module', 'preload_module', 'forgery_module'):
    parser.add_argument(name, type=lambda value: Path(value).resolve())
parser.add_argument('--signed-module', type=lambda value: Path(value).resolve())
args = parser.parse_args()
runtime, wasi_module, quiet_module, preload_module, forgery_module = (
    args.runtime, args.wasi_module, args.quiet_module, args.preload_module, args.forgery_module)
schema = json.loads(subprocess.check_output([runtime, '--guest-execution-schema'], timeout=10))
assert schema['$id'] == 'urn:uwvm:guest-execution:v1'
def exercise(module, expect, preload=None):
    digest = hashlib.sha256(module.read_bytes()).hexdigest()
    template = subprocess.check_output([runtime, '--guest-execution-template', digest], timeout=10)
    receiver, sender = socket.socketpair()
    command = [str(runtime), '--runtime-int', '--wasm-set-main-module-name', 'app',
               '--wasip1-single-create', 'app', '--wasip1-single-enable', 'app',
               '--wasip1-single-interface', 'app', 'clock_time_get', 'allow']
    if preload:
        command += ['--wasip1-single-create', 'library', '--wasip1-single-enable', 'library',
                    '--wasip1-single-interface', 'library', 'clock_time_get', 'allow',
                    '--wasip1-single-interface', 'library', 'fd_write', 'allow',
                    '--wasm-preload-library', str(preload), 'library']
    command += ['--guest-execution-fd', str(sender.fileno()), '--run', str(module)]
    process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, pass_fds=(sender.fileno(),))
    sender.close()
    data = bytearray()
    deadline = time.monotonic() + (20 if expect else 1)
    try:
        while time.monotonic() < deadline:
            if process.poll() is not None:
                out, err = process.communicate(timeout=2)
                raise AssertionError(f'VM exited before observation: {out!r} {err!r}')
            if not select.select([receiver], [], [], .05)[0]: continue
            chunk = receiver.recv(1024)
            if not chunk: break
            data.extend(chunk)
            if len(data) > 512: raise AssertionError('unbounded observation')
        if expect:
            if not data:
                if process.poll() is None: process.terminate()
                out, err = process.communicate(timeout=5)
                raise AssertionError(f'No guest observation: stdout={out!r} stderr={err!r}')
            assert bytes(data) == template, (data, template)
            assert json.loads(data) == {'version': 1, 'kind': 'main-wasi-call', 'main_sha256': digest}
        else:
            assert not data, data
    finally:
        if process.poll() is None:
            process.terminate()
            try: process.wait(timeout=5)
            except subprocess.TimeoutExpired: process.kill(); process.wait(timeout=5)
        receiver.close()

exercise(wasi_module, True)
if args.signed_module:
    exercise(args.signed_module, True)
exercise(quiet_module, False)
exercise(quiet_module, False, preload_module)
exercise(quiet_module, False, forgery_module)
print('PASS: actual main WASI call proves execution; guest without a call produces no observation')
