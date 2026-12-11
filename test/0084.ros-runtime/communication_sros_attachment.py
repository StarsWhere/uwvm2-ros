#!/usr/bin/env python3
"""Exercise the real isolated SROS worker control handshake in a private netns."""
import ctypes
import fcntl
import hashlib
import json
import os
from pathlib import Path
import select
import socket
import struct
import subprocess
import time
import traceback

HERE = Path('/tmp/fixture')
MAGIC = 0x43534f52564d5755
U64 = lambda n: struct.pack('<Q', n)
def blob(data): return U64(len(data)) + data

def run():
    # Configure only this freshly created network namespace's loopback.
    with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as configurator:
        request=struct.pack('16sH14x',b'lo',0)
        current=fcntl.ioctl(configurator.fileno(),0x8913,request)
        flags=struct.unpack('16sH14x',current)[1]
        fcntl.ioctl(configurator.fileno(),0x8914,struct.pack('16sH14x',b'lo',flags|1))
    profile = (HERE/'worker.bin').read_bytes()
    digest = hashlib.sha256(profile).digest()
    descriptor = os.memfd_create('scenario-profile', os.MFD_ALLOW_SEALING | os.MFD_CLOEXEC)
    os.write(descriptor, profile)
    fcntl.fcntl(descriptor, fcntl.F_ADD_SEALS, fcntl.F_SEAL_SEAL | fcntl.F_SEAL_SHRINK | fcntl.F_SEAL_GROW | fcntl.F_SEAL_WRITE)
    runtime, worker = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET | socket.SOCK_CLOEXEC)
    runtime.setsockopt(socket.SOL_SOCKET, socket.SO_PASSCRED, 1)
    worker.setsockopt(socket.SOL_SOCKET, socket.SO_PASSCRED, 1)
    audit_parent, audit_worker = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET | socket.SOCK_CLOEXEC)
    runtime_fds, worker_fds = [], []
    for i in range(7):
        read, write = os.pipe2(os.O_NONBLOCK | os.O_CLOEXEC)
        runtime_writes = i in (0, 3, 5)
        runtime_fds.append(write if runtime_writes else read)
        worker_fds.append(read if runtime_writes else write)
    gate_read, gate_write = os.pipe2(os.O_CLOEXEC)
    ready_read, ready_write = os.pipe2(os.O_CLOEXEC)
    pid_read, pid_write = os.pipe2(os.O_CLOEXEC)
    time_fd = os.open('/proc/self/ns/time', os.O_RDONLY | os.O_CLOEXEC)
    initial_net_fd = os.open('/proc/1/ns/net', os.O_RDONLY | os.O_CLOEXEC)
    namespace = os.stat('/proc/self/ns/net')
    ids = [bytes([i])*16 for i in range(1,6)]
    contract = bytes([6])*32
    def observer_identity():
        os.setgroups([]);os.setgid(10003);os.setuid(10003)
    os.mkdir('/tmp/wros-observer-log',0o700);os.chown('/tmp/wros-observer-log',10003,10003)
    observer_env=dict(os.environ,ROS_DOMAIN_ID='74',RMW_IMPLEMENTATION='rmw_fastrtps_cpp',ROS_SECURITY_ENABLE='true',
        ROS_SECURITY_STRATEGY='Enforce',ROS_SECURITY_KEYSTORE='/run/wros/dds/observer',ROS_AUTOMATIC_DISCOVERY_RANGE='SYSTEM_DEFAULT',
        FASTRTPS_DEFAULT_PROFILES_FILE='/opt/wasmros/trust/sros-loopback.xml',ROS_LOG_DIR='/tmp/wros-observer-log')
    observer=subprocess.Popen(['/usr/bin/python3',str(HERE/'communication_sros_observer.py')],preexec_fn=observer_identity,
                              env=observer_env,stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
    runtime_pid = os.fork()
    if runtime_pid == 0:
        try:
            os.close(gate_write)
            for fd in (ready_read,ready_write,pid_read,pid_write,descriptor,time_fd,initial_net_fd,*worker_fds): os.close(fd)
            worker.close();audit_parent.close();audit_worker.close()
            os.setgroups([]); os.setgid(10001); os.setuid(10001)
            if os.read(gate_read,1) != b'G': os._exit(20)
            body = blob(b'scenario-sros') + blob(digest)
            for i, fd in enumerate(runtime_fds):
                info = os.fstat(fd)
                body += b''.join(map(U64, (i, info.st_dev, info.st_ino, int(i in (0,3,5)))))
            body += U64(65536)
            expiry = time.monotonic_ns() + 60_000_000_000
            header = struct.pack('<QQQQ',MAGIC,176,1,0)+b''.join(ids)+contract+struct.pack('<QQQQ',0,expiry,len(body),0)
            assert len(header) == 176
            for send, expect in ((1,2),(3,4)):
                packet=header[:16]+U64(send)+header[24:]+body
                runtime.send(packet)
                reply=runtime.recv(2048)
                assert reply==packet[:16]+U64(expect)+packet[24:]
            runtime.send(header[:16]+U64(6)+header[24:]+body)
            def read_exact(fd,amount):
                result=b'';until=time.monotonic()+20
                while len(result)<amount:
                    delay=until-time.monotonic()
                    if delay<=0 or not select.select([fd],[],[],delay)[0]: raise TimeoutError('RPC reply')
                    chunk=os.read(fd,amount-len(result))
                    if not chunk: raise EOFError('RPC reply')
                    result+=chunk
                return result
            def rpc(sequence,action,binding,payload=b'',allow_again=False):
                packet=struct.pack('<6Q',0x514552534f525755,123,sequence,action,binding,len(payload))+payload
                assert os.write(runtime_fds[0],packet)==len(packet)
                magic,generation,actual,status,effect,size=struct.unpack('<6Q',read_exact(runtime_fds[1],48))
                assert (magic,generation,actual)==(0x505245534f525755,123,sequence),(magic,generation,actual,status,effect,size)
                assert status==0 or allow_again and status==11,(status,effect,size)
                return status,effect,read_exact(runtime_fds[1],size)
            # Definitions are context, node, UInt64 type, subscription, publisher.
            assert len(rpc(1,3,4)[2])==8
            assert len(rpc(2,3,5)[2])==8
            sample=b'\x00\x01\x00\x00'+struct.pack('<Q',42)
            sequence=3;until=time.monotonic()+30
            while True:
                status,effect,delivery=rpc(sequence,25,4,U64(1)+U64(time.monotonic_ns()+2_000_000_000),True)
                sequence+=1
                if status==0:break
                if time.monotonic()>until:raise TimeoutError('SROS sample')
                time.sleep(0.1)
            assert sample in delivery
            status,effect,receipt=rpc(sequence,4,5,blob(sample)+U64(time.monotonic_ns()+5_000_000_000))
            assert effect==1 and receipt
            time.sleep(2)
            runtime.send(header[:16]+U64(5)+header[24:]+body)
            runtime.settimeout(10)
            assert runtime.recv(1)==b''
            os._exit(0)
        except BaseException:
            traceback.print_exc()
            os._exit(21)
    os.close(gate_read)
    def lower():
        os.setgroups([]); os.setgid(10009); os.setuid(10009)
        if ctypes.CDLL(None, use_errno=True).prctl(38,1,0,0,0) != 0: os._exit(22)
    argv = ['/tmp/scenario-sros-worker',str(worker.fileno()),str(ready_write),str(pid_read),
            *map(str,worker_fds),str(descriptor),str(len(profile)),digest.hex(),'scenario-sros','65536',
            str(namespace.st_dev),str(namespace.st_ino),str(time_fd),str(audit_worker.fileno()),
            *(item.hex() for item in ids),contract.hex(),str(initial_net_fd)]
    passed = [worker.fileno(),ready_write,pid_read,*worker_fds,descriptor,time_fd,audit_worker.fileno(),initial_net_fd]
    child = subprocess.Popen(argv, pass_fds=passed, preexec_fn=lower, stdin=subprocess.DEVNULL,
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    os.close(ready_write);os.close(pid_read)
    worker.close();runtime.close();audit_worker.close()
    for fd in worker_fds: os.close(fd)
    for i,fd in enumerate(runtime_fds):
        if i!=2: os.close(fd)
    os.write(pid_write,U64(runtime_pid));os.close(pid_write)
    if not select.select([ready_read],[],[],20)[0]: raise RuntimeError('worker readiness timed out')
    marker=os.read(ready_read,1)
    if marker!=b'R' or os.read(ready_read,1)!=b'':
        raise RuntimeError(f'worker readiness failed: {marker!r}, exit={child.poll()}')
    os.close(ready_read);os.write(gate_write,b'G');os.close(gate_write)
    _,status=os.waitpid(runtime_pid,0)
    if status!=0:
        try: diagnostic=os.read(runtime_fds[2],65536)
        except BlockingIOError: diagnostic=b''
        if observer.poll() is None: observer.terminate()
        observed=observer.communicate(timeout=10)[0]
        raise RuntimeError(f'runtime fixture failed: {status}; worker={child.poll()}; diagnostics={diagnostic.decode(errors="replace")}; observer={observed.decode(errors="replace")}')
    code=child.wait(timeout=15)
    observer_output=observer.communicate(timeout=45)[0]
    if observer.returncode: raise RuntimeError(f'independent SROS observer failed: {observer_output.decode(errors="replace")}')
    diagnostic=b''
    try:
        while True:
            chunk=os.read(runtime_fds[2],65536)
            if not chunk: break
            diagnostic+=chunk
    except BlockingIOError: pass
    if code: raise RuntimeError(f'worker exit {code}: {diagnostic.decode(errors="replace")}')
    audit_parent.settimeout(5)
    received=[json.loads(audit_parent.recv(2048)) for _ in range(3)]
    assert [(x['action'],x['topic']) for x in received]==[
        ('subscribe','/wros/test/ready/challenge'),('take','/wros/test/ready/challenge'),('publish','/wros/test/ready/ack')]
    assert received[0]['payloadSha256'] is None and all(x['payloadSha256']==hashlib.sha256(struct.pack('<Q',42)).hexdigest() for x in received[1:])
    assert [x['eventSequence'] for x in received]==[1,2,3] and all(x['generation']==123 for x in received)
    print('PASS real SROS worker attachment, bidirectional DDS data, protected audit and release')

if __name__ == '__main__': run()
