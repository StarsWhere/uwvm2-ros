#!/usr/bin/env python3
"""Check the real runtime's supervisor gate before any command execution."""
import argparse
import ctypes
import os
from pathlib import Path
import select
import subprocess
import tempfile
import time

parser=argparse.ArgumentParser();parser.add_argument('--runtime',required=True);args=parser.parse_args()
def no_new_privileges():
    if ctypes.CDLL(None,use_errno=True).prctl(38,1,0,0,0)!=0:
        raise OSError(ctypes.get_errno(), 'PR_SET_NO_NEW_PRIVS')
for token,expected in ((b'G',True),(b'X',False),(b'GG',False),(b'',False)):
    read,write=os.pipe2(os.O_CLOEXEC)
    process=subprocess.Popen([args.runtime,'--scenario-start-fd',str(read),'--version'],pass_fds=[read],stdout=subprocess.PIPE,stderr=subprocess.PIPE,preexec_fn=no_new_privileges)
    os.close(read)
    assert not select.select([process.stdout,process.stderr],[],[],0.1)[0], 'runtime produced output before its supervisor token'
    if token:os.write(write,token)
    os.close(write)
    stdout,stderr=process.communicate(timeout=15)
    assert (process.returncode==0)==expected,(token,process.returncode,stderr)
    if expected:assert b'2.0.3' in stdout+stderr
    else:assert not stdout and not stderr
repo=Path(__file__).resolve().parents[2]
(repo/'.tmp').mkdir(exist_ok=True)
with tempfile.TemporaryDirectory(prefix='scenario-gate-',dir=repo/'.tmp') as temporary:
    # A valid, nonterminating Wasm loop keeps the real runtime alive while we
    # inspect its kernel-enforced filter count after the supervisor opens it.
    module=Path(temporary)/'loop.wasm'
    module.write_bytes(bytes.fromhex('0061736d0100000001040160000003020100070a01065f737461727400000a0901070003400c000b0b'))
    read,write=os.pipe2(os.O_CLOEXEC)
    command=[args.runtime,'--scenario-start-fd',str(read),'--runtime-int',
      '--wasip1-single-create','main','--wasip1-single-enable','main',
      '--wasm-set-main-module-name','main','-Wstart','0','--run',str(module)]
    process=subprocess.Popen(command,pass_fds=[read],stdout=subprocess.PIPE,stderr=subprocess.PIPE,preexec_fn=no_new_privileges)
    os.close(read)
    def status():
        return dict(line.split(':',1) for line in Path(f'/proc/{process.pid}/status').read_text().splitlines() if ':' in line)
    try:
        before=status()
        assert before['NoNewPrivs'].strip()=='1'
        assert not select.select([process.stdout,process.stderr],[],[],0.1)[0]
        os.write(write,b'G');os.close(write);write=-1
        deadline=time.monotonic()+5
        while time.monotonic()<deadline:
            assert process.poll() is None, process.communicate()
            after=status()
            if int(after['Seccomp_filters'])==int(before['Seccomp_filters'])+1:break
            time.sleep(.01)
        else:raise AssertionError('runtime did not install its second seccomp filter')
        time.sleep(.1)
        assert process.poll() is None,process.communicate()
    finally:
        if write>=0:os.close(write)
        if process.poll() is None:process.kill()
        process.communicate(timeout=5)
    print('PASS real runtime installs an inherited seccomp filter before executing Wasm')
print('PASS runtime startup gate blocks, consumes once and rejects malformed tokens')
