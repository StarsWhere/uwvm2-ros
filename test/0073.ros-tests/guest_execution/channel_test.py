#!/usr/bin/env python3
"""Exercise the inherited guest-observation socket; a real VM test is separate."""
import json
import os
import socket
import subprocess
import sys

binary = sys.argv[1]
def receive(mode):
    receiver, writer = socket.socketpair()
    child = subprocess.run([binary, str(writer.fileno()), mode], pass_fds=(writer.fileno(),), timeout=10)
    writer.close()
    receiver.settimeout(10)
    data = bytearray()
    while chunk := receiver.recv(4096):
        data.extend(chunk)
    receiver.close()
    return child.returncode, bytes(data)

code, value = receive('emit')
assert code == 0
assert value.endswith(b'\n') and value.count(b'\n') == 1
assert json.loads(value) == {'version': 1, 'kind': 'main-wasi-call', 'main_sha256': 'ab' + '00' * 31}
code, value = receive('unarmed')
assert code == 0 and value == b''
read, write = os.pipe()
try:
    result = subprocess.run([binary, str(write), 'emit'], pass_fds=(write,), timeout=10)
    assert result.returncode == 2
finally:
    os.close(read)
    os.close(write)
print('PASS: private socket, arming, one-shot frame and invalid pipe')
