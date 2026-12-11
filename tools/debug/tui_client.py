#!/usr/bin/env python3
"""Host-authenticated interactive Terminal TUI debugger for UWVM2 / uwvm2-ros.

Supports two authenticated transport modes:
1. Direct launch (`--uwvm BINARY ...`): creates an authenticated AF_UNIX
   SOCK_SEQPACKET socketpair passed via `--debug-jit-control-fd`, captures
   Guest stdout/stderr/stdin into the `[io]` pane, and supports clean process
   restart while preserving Source/Wasm breakpoints.
2. Broker attach (`--socket-dir DIR`): connects to an existing `secure_server.py`
   broker directory using its owner-only 32-byte capability file.
"""

from __future__ import annotations

import argparse
import datetime as _dt
import fcntl
import os
import re
import selectors
import shlex
import signal
import socket
import stat
import struct
import subprocess
import sys
import termios
import time
import tty
import unicodedata
from pathlib import Path
from typing import Any

MAX_COMMAND = 8448
MAX_REPLY = 65536
CAPABILITY_BYTES = 32
SOCKET_NAME = "control.sock"
CAPABILITY_NAME = "capability"

def _wasi_preset_flags(ifaces: list[str], grants: list[str]) -> list[str]:
    out = ["--wasip1-global-enable"]
    for api in ifaces:
        out.extend(["--wasip1-global-interface", api, "allow"])
    for grant in grants:
        out.extend(["--wasip1-global-grant", grant])
    return out


WASI_PRESETS: dict[str, list[str]] = {
    "minimal": _wasi_preset_flags(
        ["clock_time_get", "fd_write", "proc_exit"],
        ["monotonic-clock", "stdout.write", "stderr.write", "proc-exit"],
    ),
    "standard": _wasi_preset_flags(
        [
            "args_get", "args_sizes_get", "environ_get", "environ_sizes_get",
            "clock_res_get", "clock_time_get", "fd_close", "fd_fdstat_get",
            "fd_prestat_get", "fd_prestat_dir_name", "fd_read", "fd_readdir",
            "fd_seek", "fd_tell", "fd_write", "path_open", "path_filestat_get",
            "random_get", "proc_exit",
        ],
        [
            "args", "environ", "stdin.read", "stdout.write", "stderr.write",
            "stdio.metadata", "monotonic-clock", "realtime-clock",
            "monotonic-resolution", "realtime-resolution", "random", "proc-exit",
        ],
    ),
    "tour": _wasi_preset_flags(
        [
            "args_get", "args_sizes_get", "environ_get", "environ_sizes_get",
            "fd_write", "fd_read", "fd_close", "fd_prestat_get",
            "fd_prestat_dir_name", "path_open", "fd_readdir",
            "clock_time_get", "random_get", "proc_exit",
        ],
        [
            "args", "environ", "stdin.read", "stdout.write", "stderr.write",
            "monotonic-clock", "realtime-clock", "random", "proc-exit",
        ],
    ),
}

LAYOUT_PRESETS: dict[str, list[str]] = {
    "code": ["src", "vars", "bt", "io"],
    "src": ["src", "vars", "io"],
    "wasm": ["wasm", "vars", "bt", "io"],
    "asm": ["asm", "regs", "vars", "bt", "io"],
    "registers": ["asm", "regs", "io"],
    "tri": ["src", "wasm", "asm", "regs", "vars"],
    "memory": ["src", "memory", "vars", "io"],
    "host": ["src", "host", "breaks", "io"],
    "all": ["src", "wasm", "asm", "regs", "vars", "bt"],
}

PANE_ALIASES: dict[str, str] = {
    "source": "src",
    "src": "src",
    "wasm": "wasm",
    "asm": "asm",
    "assembly": "asm",
    "reg": "regs",
    "regs": "regs",
    "register": "regs",
    "registers": "regs",
    "var": "vars",
    "vars": "vars",
    "local": "vars",
    "locals": "vars",
    "stack": "stack",
    "operands": "stack",
    "bt": "bt",
    "backtrace": "bt",
    "frames": "bt",
    "bp": "breaks",
    "breaks": "breaks",
    "breakpoints": "breaks",
    "mem": "memory",
    "memory": "memory",
    "host": "host",
    "wasip1": "host",
    "wasi": "host",
    "ros": "host",
    "io": "io",
}

ALL_COMMANDS = [
    "start", "startw", "starti", "run", "restart", "continue", "pause", "status", "quit",
    "step", "next", "finish", "sw", "nw", "fw", "si", "ni", "fi", "enter asm",
    "step-back", "sb", "rs", "reverse-continue", "rc",
    "record", "record start", "record mark", "record save", "record status", "replay", "history",
    "mode auto", "mode src", "mode wasm", "mode asm",
    "layout code", "layout src", "layout wasm", "layout asm", "layout tri", "layout memory", "layout host",
    "regs all", "regs mapped", "regs format hex", "regs format dec", "regs format float", "regs format all",
    "breaksrc", "breakwasm", "breakasm", "bi", "bw", "bs", "delete", "enable", "disable",
    "info breakpoints", "info registers", "info threads", "info modules", "info wasip1 fds", "info ros summary",
    "info scene authority 0 8", "info scene resources 0 8", "trace host on family=rosv2", "trace host off family=rosv2",
    "bt", "frame", "frames", "locals", "operands", "print", "ptype",
    "memory", "mem search", "io show", "io clear", "io input", "input", "set source", "help",
]

ANSI_RE = re.compile(r"\x1b\[[0-9;?]*[@-~]")


def strip_ansi(text: str) -> str:
    return ANSI_RE.sub("", text)


def cell_width(ch: str) -> int:
    if not ch or ord(ch) < 32:
        return 0
    if unicodedata.combining(ch):
        return 0
    return 2 if unicodedata.east_asian_width(ch) in ("W", "F") else 1


def visible_cells(text: str) -> int:
    return sum(cell_width(ch) for ch in strip_ansi(text))


def clip_styled(text: str, max_cells: int) -> str:
    if max_cells <= 0:
        return ""
    out: list[str] = []
    used = 0
    i = 0
    n = len(text)
    while i < n:
        if text[i] == "\x1b" and i + 1 < n and text[i + 1] == "[":
            m = ANSI_RE.match(text, i)
            if m:
                out.append(m.group(0))
                i = m.end()
                continue
        w = cell_width(text[i])
        if used + w > max_cells:
            break
        out.append(text[i])
        used += w
        i += 1
    out.append("\x1b[0m")
    if used < max_cells:
        out.append(" " * (max_cells - used))
    return "".join(out)


def clean_line(text: str, limit: int = 512) -> str:
    out: list[str] = []
    for ch in text[:limit]:
        code = ord(ch)
        if ch == "\t":
            out.append("    ")
        elif 32 <= code != 127:
            out.append(ch)
    return "".join(out)


def expand_interactive_alias(
    raw: str,
    *,
    thread_id: int,
    stop_id: int,
    module_id: int,
    func_id: int,
    wasm_offset: int,
    owner_begin: int,
    owner_end: int,
    source_file: str,
    step_mode: str,
) -> tuple[str | None, str | None]:
    """Translate user-friendly GDB/LLDB shorthand into canonical UWVM wire commands.

    Returns `(wire_command, local_error)`.
    """
    line = raw.strip()
    if not line:
        return None, None
    parts = line.split()
    head = parts[0]
    rest = parts[1:]

    # Mode-sensitive bare step / next / finish
    if head in ("s", "step") and not rest:
        if not thread_id:
            return None, "error: requires a stopped thread (use 'start' or 'pause' first)"
        if step_mode == "asm":
            return f"step asm {thread_id}", None
        if step_mode == "wasm":
            return f"step wasm {thread_id}", None
        return f"step source {thread_id} into", None

    if head in ("n", "next") and not rest:
        if not thread_id:
            return None, "error: requires a stopped thread (use 'start' or 'pause' first)"
        if step_mode == "asm":
            return f"ni {thread_id}", None
        if step_mode == "wasm":
            return f"step wasm {thread_id} over", None
        return f"step source {thread_id} over", None

    if head in ("fin", "finish") and not rest:
        if not thread_id:
            return None, "error: requires a stopped thread"
        if step_mode == "asm":
            return f"finish asm {thread_id}", None
        if step_mode == "wasm":
            return f"step wasm {thread_id} out", None
        return f"step source {thread_id} out", None

    # Explicit level shorthands
    if head == "sw" and len(rest) <= 1:
        tid = rest[0] if rest else (str(thread_id) if thread_id else "")
        return (f"step wasm {tid}", None) if tid else (None, "error: sw requires a stopped thread")
    if head == "nw" and len(rest) <= 1:
        tid = rest[0] if rest else (str(thread_id) if thread_id else "")
        return (f"step wasm {tid} over", None) if tid else (None, "error: nw requires a stopped thread")
    if head == "fw" and len(rest) <= 1:
        tid = rest[0] if rest else (str(thread_id) if thread_id else "")
        return (f"step wasm {tid} out", None) if tid else (None, "error: fw requires a stopped thread")
    if head in ("si", "stepi") and len(rest) <= 1:
        tid = rest[0] if rest else (str(thread_id) if thread_id else "")
        return (f"step asm {tid}", None) if tid else (None, "error: si requires a stopped thread")
    if head in ("ni", "nexti") and not rest:
        return (f"ni {thread_id}", None) if thread_id else ("ni", None)
    if head == "fi" and len(rest) <= 1:
        tid = rest[0] if rest else (str(thread_id) if thread_id else "")
        return (f"finish asm {tid}", None) if tid else ("finish asm", None)

    if head == "c" and not rest:
        return "continue", None
    if head in ("sb", "rs", "step-back") and len(rest) <= 1:
        if not thread_id or not stop_id:
            return None, "error: step-back requires a stopped thread"
        sub = rest[0].lower() if rest else ("wasm" if step_mode == "wasm" else "source")
        if sub not in ("wasm", "source"):
            return None, "error: usage: step-back [wasm|source]"
        return f"step-back {sub} {thread_id} {stop_id}", None
    if head in ("rc", "reverse-continue") and not rest:
        if not thread_id or not stop_id:
            return None, "error: reverse-continue requires a stopped thread"
        return f"reverse-continue {thread_id} {stop_id}", None
    if head == "q" and not rest:
        return "quit", None
    if head == "bt" and not rest:
        return (f"bt {thread_id}", None) if thread_id else (None, "error: bt requires a stopped thread")

    # Info aliases (`i r`, `i b`, `i t`, `info reg`)
    if head in ("i", "info") and rest:
        sub = rest[0]
        tail = rest[1:]
        if sub in ("r", "reg", "regs", "registers"):
            if not thread_id or not stop_id:
                return None, "error: info registers requires a stopped native thread"
            reg = tail[0] if tail else "all"
            return f"info registers {thread_id} {stop_id} {reg}", None
        if sub in ("b", "bp", "break", "breakpoints") and not tail:
            return "info breakpoints", None
        if sub in ("t", "threads") and not tail:
            return "info threads", None
        if sub in ("m", "modules") and len(tail) <= 1:
            return f"info modules {' '.join(tail)}".strip(), None

    if head in ("disas", "disassemble") and not rest:
        if not thread_id or not stop_id:
            return None, "error: disassemble requires a stopped thread"
        return f"disassemble {thread_id} {stop_id} 16", None

    # Friendly breakpoint shorthands:
    # - `b 25` or `b file.cpp:25` -> `breaksrc <module> <file>:<line>`
    # - `bi +0x14` or `bi 0x14` or `bi *0x7f...` -> `breakasm <decimal_offset>`
    if head in ("b", "break") and len(rest) == 1:
        spec = rest[0]
        if ":" in spec:
            return f"breaksrc {module_id} {spec}", None
        if spec.isdigit() and source_file:
            return f"breaksrc {module_id} {source_file}:{spec}", None

    if head in ("bi", "breakasm") and len(rest) == 1:
        spec = rest[0]
        if spec.startswith("*"):
            try:
                addr = int(spec[1:], 0)
            except ValueError:
                return None, f"error: invalid assembly PC '{spec}'"
            if not owner_begin or not (owner_begin <= addr < owner_end):
                return None, "error: PC is outside the current owned JIT function (enter asm first)"
            return f"breakasm {addr - owner_begin}", None
        if spec.startswith("+") or spec.lower().startswith("0x"):
            cleaned = spec[1:] if spec.startswith("+") else spec
            try:
                off = int(cleaned, 0)
            except ValueError:
                return None, f"error: invalid assembly offset '{spec}'"
            if off < 0:
                return None, "error: assembly offset must be non-negative"
            return f"breakasm {off}", None

    # `x/<count>x <offset>` memory examine shorthand
    if head.startswith("x/") or (head == "x" and rest):
        count = 64
        if head.startswith("x/"):
            m = re.match(r"^x/(\d+)", head)
            if m:
                count = max(1, min(256, int(m.group(1)) * 4))
            addr_tok = rest[0] if rest else "0"
        else:
            addr_tok = rest[0]
        try:
            offset = int(addr_tok, 0)
        except ValueError:
            return None, f"error: invalid memory offset '{addr_tok}'"
        return f"memory {module_id} 0 {offset} {count}", None

    # `d <id>` -> `delete <id>`
    if head == "d" and len(rest) == 1 and rest[0].isdigit():
        return f"delete {rest[0]}", None

    return line, None


class DebuggerTransport:
    """Authenticated SOCK_SEQPACKET transport for either direct VM spawn or broker attach."""

    def __init__(
        self,
        *,
        uwvm: Path | None = None,
        vm_args: list[str] | None = None,
        socket_dir: Path | None = None,
        wasi_preset: str | None = None,
        wasi_dirs: list[str] | None = None,
        startup_timeout: float = 30.0,
    ) -> None:
        self.uwvm = uwvm
        self.base_vm_args = list(vm_args or [])
        self.socket_dir = socket_dir
        self.wasi_preset = wasi_preset
        self.wasi_dirs = list(wasi_dirs or [])
        self.startup_timeout = startup_timeout
        self.sock: socket.socket | None = None
        self.proc: subprocess.Popen[bytes] | None = None
        self.guest_stdin_w: int | None = None
        self.guest_stdout_r: int | None = None
        self.guest_stderr_r: int | None = None
        self.first_request = True
        self.io_records: list[str] = []
        self.saved_breakpoints: list[str] = []

    @property
    def owns_process(self) -> bool:
        return self.uwvm is not None

    def _build_vm_argv(self, child_fd: int) -> list[str]:
        args = list(self.base_vm_args)
        if args and args[0] == "--":
            args.pop(0)
        has_rdbg = any(a in ("-Rdbg", "--runtime-debug") for a in args)
        has_compiler = any(a in ("-Raot", "-Rcc", "--runtime-compiler") for a in args)
        is_ros = self.uwvm is not None and "ros" in self.uwvm.name
        prefix: list[str] = ["--debug-jit-control-fd", str(child_fd)]
        if not has_rdbg:
            prefix.append("-Rdbg")
        if not has_compiler:
            if is_ros:
                prefix.extend(["-Raot", "-Rct", "0", "-Rllvm-cache-path", "disable"])
            else:
                prefix.extend(["-Rcc", "jit", "-Rcm", "full", "-Rct", "0", "-Rllvm-cache-path", "disable"])
        extra_wasi: list[str] = []
        if self.wasi_preset and self.wasi_preset in WASI_PRESETS:
            extra_wasi.extend(WASI_PRESETS[self.wasi_preset])
        for spec in self.wasi_dirs:
            if "::" in spec:
                host_p, guest_p = spec.split("::", 1)
            else:
                host_p, guest_p = spec, "/sandbox"
            if guest_p in ("", "."):
                guest_p = "/sandbox"
            extra_wasi.extend([
                "--wasip1-global-mount-dir", guest_p, host_p,
                "--wasip1-global-mount-dir-rights", guest_p, "268435455", "268435455",
            ])
        if extra_wasi:
            if "--run" in args:
                idx = args.index("--run")
                args = args[:idx] + extra_wasi + args[idx:]
            elif args and not args[-1].startswith("-"):
                args = args[:-1] + extra_wasi + [args[-1]]
            else:
                args = extra_wasi + args
        return [str(self.uwvm), *prefix, *args]

    def start(self) -> None:
        self.close()
        self.first_request = True
        if self.uwvm is not None:
            host_sock, vm_sock = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
            if hasattr(socket, "SO_PASSCRED"):
                vm_sock.setsockopt(socket.SOL_SOCKET, socket.SO_PASSCRED, 1)
            os.set_inheritable(vm_sock.fileno(), True)
            in_r, in_w = os.pipe()
            out_r, out_w = os.pipe()
            err_r, err_w = os.pipe()
            for rfd in (out_r, err_r):
                fl = fcntl.fcntl(rfd, fcntl.F_GETFL)
                fcntl.fcntl(rfd, fcntl.F_SETFL, fl | os.O_NONBLOCK)
            try:
                argv = self._build_vm_argv(vm_sock.fileno())
                self.proc = subprocess.Popen(
                    argv,
                    stdin=in_r,
                    stdout=out_w,
                    stderr=err_w,
                    pass_fds=(vm_sock.fileno(),),
                )
            finally:
                vm_sock.close()
                os.close(in_r)
                os.close(out_w)
                os.close(err_w)
            self.sock = host_sock
            self.guest_stdin_w = in_w
            self.guest_stdout_r = out_r
            self.guest_stderr_r = err_r
            return

        if self.socket_dir is None:
            raise RuntimeError("either --uwvm or --socket-dir is required")
        directory = self.socket_dir
        st = os.lstat(directory)
        if not stat.S_ISDIR(st.st_mode) or st.st_uid != os.geteuid() or (st.st_mode & 0o077):
            raise RuntimeError("socket directory must be owner-only (0700)")
        cap_fd = os.open(directory / CAPABILITY_NAME, os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0))
        try:
            info = os.fstat(cap_fd)
            if not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid() or (info.st_mode & 0o077):
                raise RuntimeError("capability file is not private")
            capability = os.read(cap_fd, CAPABILITY_BYTES + 1)
            if len(capability) != CAPABILITY_BYTES:
                raise RuntimeError("invalid debugger capability size")
        finally:
            os.close(cap_fd)
        chan = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        chan.settimeout(8.0)
        chan.connect(str(directory / SOCKET_NAME))
        chan.sendall(capability)
        ready = chan.recv(MAX_REPLY)
        if ready != b"ready\n":
            chan.close()
            raise RuntimeError("debugger capability authentication rejected")
        self.sock = chan

    def drain_guest_io(self) -> bool:
        changed = False
        now = _dt.datetime.now(_dt.timezone.utc).astimezone().isoformat(timespec="seconds")
        for label, fd_attr in (("stdout", "guest_stdout_r"), ("stderr", "guest_stderr_r")):
            fd = getattr(self, fd_attr)
            if fd is None:
                continue
            while True:
                try:
                    chunk = os.read(fd, 8192)
                except BlockingIOError:
                    break
                except OSError:
                    chunk = b""
                if not chunk:
                    if chunk == b"":
                        try:
                            os.close(fd)
                        except OSError:
                            pass
                        setattr(self, fd_attr, None)
                    break
                text = chunk.decode("utf-8", "replace")
                for line in text.splitlines() or [""]:
                    self.io_records.append(f"[{now}] [{label}] {clean_line(line, 400)}")
                    if len(self.io_records) > 500:
                        self.io_records = self.io_records[-500:]
                changed = True
        return changed

    def queue_guest_input(self, line: str) -> bool:
        if self.guest_stdin_w is None:
            return False
        payload = (line + "\n").encode("utf-8", "replace")
        try:
            os.write(self.guest_stdin_w, payload)
            now = _dt.datetime.now(_dt.timezone.utc).astimezone().isoformat(timespec="seconds")
            self.io_records.append(f"[{now}] [stdin] {clean_line(line, 400)}")
            return True
        except OSError:
            return False

    def request(self, command: str, timeout: float | None = None) -> str:
        if self.sock is None:
            return "error: debugger channel closed\n"
        encoded = command.encode("utf-8", "replace")
        if not (0 < len(encoded) <= MAX_COMMAND):
            return "error: command must contain 1..8448 bytes\n"
        effective_timeout = timeout if timeout is not None else (self.startup_timeout if self.first_request else 8.0)
        self.first_request = False
        self.sock.settimeout(effective_timeout)
        try:
            self.sock.sendall(encoded)
            reply = self.sock.recv(MAX_REPLY)
        except socket.timeout:
            return "error: debugger request timed out\n"
        except OSError as exc:
            self.drain_guest_io()
            if self.proc is not None and self.proc.poll() is not None:
                return f"guest exited: {self.proc.returncode}\n"
            return f"error: debugger channel closed ({exc})\n"
        self.drain_guest_io()
        if not reply:
            if self.proc is not None and self.proc.poll() is not None:
                return f"guest exited: {self.proc.returncode}\n"
            return "error: debugger server closed\n"
        return reply.decode("utf-8", "replace")

    def close(self) -> None:
        self.drain_guest_io()
        if self.sock is not None:
            try:
                if not self.owns_process:
                    self.sock.settimeout(0.5)
                    self.sock.sendall(b"disconnect")
            except OSError:
                pass
            try:
                self.sock.close()
            except OSError:
                pass
            self.sock = None
        for attr in ("guest_stdin_w", "guest_stdout_r", "guest_stderr_r"):
            fd = getattr(self, attr)
            if fd is not None:
                try:
                    os.close(fd)
                except OSError:
                    pass
                setattr(self, attr, None)
        if self.proc is not None:
            if self.proc.poll() is None:
                self.proc.terminate()
                try:
                    self.proc.wait(timeout=2.0)
                except subprocess.TimeoutExpired:
                    self.proc.kill()
                    self.proc.wait(timeout=2.0)
            self.proc = None


class TuiDebuggerApp:
    """Full-screen interactive TUI debugger with S/W/A modes, register diffing, and mouse UX."""

    def __init__(self, transport: DebuggerTransport, *, source_dir: Path | None = None, auto_start: bool = True) -> None:
        self.transport = transport
        self.source_dir = source_dir
        self.auto_start = auto_start

        self.layout_name = "code"
        self.panes: list[str] = list(LAYOUT_PRESETS["code"])
        self.focused_idx = 0
        self.focus_command = False
        self.step_mode = "auto"  # auto | src | wasm | asm

        self.permissions = "full"
        self.execution = "stopped"
        self.stop_reason_line = ""
        self.stop_id = 0
        self.threads: list[dict[str, Any]] = []
        self.selected_thread_id = 0

        self.source_override: Path | None = None
        self.source_cache: dict[str, list[str]] = {}
        self.func_name_cache: dict[tuple[int, int], str] = {}

        self.show_all_regs = False
        self.reg_format = "all"  # hex | dec | float | all
        self.prev_regs: dict[str, str] = {}
        self.curr_regs: dict[str, str] = {}
        self.curr_regs_stop = 0

        self.mem_offset = 0
        self.mem_count = 128
        self.mem_bytes = b""
        self.mem_sel_start: int | None = None
        self.mem_sel_end: int | None = None
        self.mem_search_hits: list[int] = []

        self.asm_owner_begin = 0
        self.asm_owner_end = 0
        self.asm_rows_meta: list[int] = []  # pc per rendered line
        self.src_rows_meta: list[int] = []  # line number per rendered line
        self.wasm_rows_meta: list[int] = []  # wasm offset per rendered line
        self.bp_source_map: dict[int, tuple[int, str, int]] = {}  # bp_id -> (mod, file, line)
        self.record_status: dict[str, int] = {"mode": 0, "instructions": 0, "events": 0, "cursor": 0}
        self.last_record_path: str = ""

        self.pane_lines: dict[str, list[str]] = {k: [] for k in set(PANE_ALIASES.values())}
        self.pane_scroll: dict[str, int] = {k: 0 for k in set(PANE_ALIASES.values())}
        self.boxes: list[tuple[str, int, int, int, int]] = []  # (pane, x, y, w, h) 1-based
        self.cmd_box: tuple[int, int, int, int] = (0, 0, 0, 0)
        self.toolbar_buttons: list[tuple[int, int, str]] = []  # (col_start, col_end, command)

        self.transcript: list[str] = [
            "\x1b[96mUWVM2 Authenticated TUI Debugger\x1b[0m — F5 Cont · F9 BP · F10 Over · F11 Into · Shift+F11 Out · Enter repeats",
            "Click \x1b[93m[S·Source] [W·Wasm] [A·ASM]\x1b[0m or type \x1b[96mmode asm\x1b[0m / \x1b[96mlayout tri\x1b[0m / \x1b[96mhelp\x1b[0m.",
        ]
        self.log_scroll = 0

        self.edit_buf = ""
        self.cursor = 0
        self.history: list[str] = []
        self.hist_idx = 0
        self.draft = ""
        self.repeat_cmd = ""

        self.running_tui = True
        self.resized = True
        self.prev_frame: list[str] = []

    def log(self, text: str) -> None:
        for line in text.rstrip("\n").splitlines():
            if line.startswith("error:"):
                self.transcript.append(f"\x1b[91m{clean_line(line, 500)}\x1b[0m")
            else:
                self.transcript.append(clean_line(line, 500))
        if len(self.transcript) > 400:
            self.transcript = self.transcript[-400:]
        self.log_scroll = 0

    def active_thread(self) -> dict[str, Any] | None:
        if not self.threads:
            return None
        for t in self.threads:
            if t["id"] == self.selected_thread_id:
                return t
        return self.threads[0]

    def resolve_func_name(self, module_id: int, func_id: int) -> str:
        key = (module_id, func_id)
        if key in self.func_name_cache:
            return self.func_name_cache[key]
        if not self.stop_id or not self.threads:
            return f"func#{func_id}"
        tid = self.threads[0]["id"]
        reply = self.transport.request(f"wasm-meta {tid} {self.stop_id} {module_id} functions {func_id} 1")
        m = re.search(r'name="([^"]*)"', reply)
        name = m.group(1) if m and m.group(1) else f"func#{func_id}"
        self.func_name_cache[key] = name
        return name

    @staticmethod
    def _find_wasm_entry_func(wasm_path: Path) -> int | None:
        """Read Wasm Export section (section 7) to locate `_start` or `main` function index."""
        try:
            data = wasm_path.read_bytes()
        except OSError:
            return None
        if len(data) < 8 or data[:4] != b"\x00asm":
            return None

        def read_leb(buf: bytes, pos: int) -> tuple[int, int]:
            val = shift = 0
            while pos < len(buf):
                b = buf[pos]
                pos += 1
                val |= (b & 0x7F) << shift
                if (b & 0x80) == 0:
                    return val, pos
                shift += 7
            return val, pos

        i = 8
        exports: dict[str, int] = {}
        while i < len(data):
            sec_id = data[i]
            i += 1
            sec_len, i = read_leb(data, i)
            sec_end = i + sec_len
            if sec_id == 7 and sec_end <= len(data):
                count, p = read_leb(data, i)
                for _ in range(count):
                    if p >= sec_end:
                        break
                    name_len, p = read_leb(data, p)
                    name = data[p : p + name_len].decode("utf-8", "replace")
                    p += name_len
                    if p >= sec_end:
                        break
                    kind = data[p]
                    p += 1
                    idx, p = read_leb(data, p)
                    if kind == 0:
                        exports[name] = idx
                break
            i = sec_end
        for preferred in ("main", "__main_argc_argv", "_start"):
            if preferred in exports:
                return exports[preferred]
        return next(iter(exports.values()), None)

    def _discover_wasm_path(self) -> Path | None:
        args = self.transport.base_vm_args
        if "--run" in args:
            idx = args.index("--run")
            if idx + 1 < len(args):
                p = Path(args[idx + 1])
                if p.is_file():
                    return p
        for token in reversed(args):
            if token.endswith(".wasm") and Path(token).is_file():
                return Path(token)
        return None

    def bootstrap_session(self) -> None:
        perm_reply = self.transport.request("permissions")
        if perm_reply.startswith("permissions "):
            self.permissions = perm_reply.split()[1].strip()
        st = self.transport.request("status")
        self._parse_status(st)
        if (
            self.auto_start
            and self.permissions == "full"
            and self.execution == "stopped"
            and "prepared; no Wasm instruction executed" in st
        ):
            wasm_file = self._discover_wasm_path()
            entry_fn = self._find_wasm_entry_func(wasm_file) if wasm_file else None
            if entry_fn is not None:
                bp_rep = self.transport.request(f"breakwasm 0 {entry_fn} 0")
                m = re.match(r"breakpoint\s+(\d+)\b", bp_rep)
                if m:
                    bp_id = m.group(1)
                    cont_rep = self.transport.request("continue")
                    self._parse_status(cont_rep)
                    if self.execution == "running":
                        wait_rep = self.transport.request("wait", timeout=10.0)
                        self._parse_status(wait_rep)
                    self.transport.request(f"delete {bp_id}")
                    st2 = self.transport.request("status")
                    self._parse_status(st2)
                    self.log(f"Stopped at entry function #{entry_fn}.")
                    self.refresh_all_panes()
                    return
            self.log("Prepared at Wasm launch barrier — set breakpoints (`bs` / `bw`) and press F5 (`continue`).")
        self.refresh_all_panes()

    def _parse_status(self, text: str) -> None:
        lines = [l.rstrip("\r") for l in text.splitlines() if l.strip()]
        if not lines:
            return
        first = lines[0]
        self.stop_reason_line = first
        if first.startswith("stopped:") or first.startswith("prepared;"):
            self.execution = "stopped"
        elif first.startswith("running"):
            self.execution = "running"
            self.stop_id = 0
            self.threads = []
            return
        elif first.startswith("guest exited:"):
            self.execution = "exited"
            self.stop_id = 0
            self.threads = []
            return
        elif first.startswith("debug domain closed"):
            self.execution = "closed"
            self.stop_id = 0
            self.threads = []
            return

        stop_id = 0
        threads: list[dict[str, Any]] = []
        cur: dict[str, Any] | None = None
        for line in lines[1:]:
            if line.startswith("stop-id "):
                try:
                    stop_id = int(line.split()[1])
                except ValueError:
                    pass
            elif line.startswith("thread "):
                m = re.match(
                    r"thread (\d+) module=(\d+) function=(\d+) byte-offset=(\d+) generation=(\d+)",
                    line,
                )
                if m:
                    cur = {
                        "id": int(m.group(1)),
                        "module": int(m.group(2)),
                        "function": int(m.group(3)),
                        "offset": int(m.group(4)),
                        "generation": int(m.group(5)),
                        "native_pc": 0,
                        "native_wasm_offset": None,
                        "source_file": "",
                        "source_line": 0,
                        "source_statement": False,
                    }
                    threads.append(cur)
            elif cur is not None:
                s = line.strip()
                if s.startswith("native-pc=0x"):
                    try:
                        cur["native_pc"] = int(s.split("=", 1)[1], 16)
                    except ValueError:
                        pass
                elif s.startswith("native-wasm exact"):
                    mw = re.search(r"wasm-offset=(\d+)", s)
                    if mw:
                        cur["native_wasm_offset"] = int(mw.group(1))
                elif s.startswith("source ") and "line=" in s and "file=" in s:
                    ms = re.match(
                        r"source (statement|intermediate) line=(\d+) column=(\d+) file=(.+)$",
                        s,
                    )
                    if ms:
                        cur["source_statement"] = ms.group(1) == "statement"
                        cur["source_line"] = int(ms.group(2))
                        cur["source_file"] = ms.group(4)

        if stop_id:
            self.stop_id = stop_id
        self.threads = threads
        if threads and all(t["id"] != self.selected_thread_id for t in threads):
            self.selected_thread_id = threads[0]["id"]

    def ensure_native_entry(self) -> bool:
        th = self.active_thread()
        if not th or self.execution != "stopped" or not self.stop_id:
            return False
        if th["native_pc"]:
            return True
        if self.permissions != "full" or len(self.threads) != 1:
            return False
        reply = self.transport.request(f"inspect asm {th['id']} {self.stop_id}")
        if not reply.startswith("error:"):
            self._parse_status(reply)
            return bool(self.active_thread() and self.active_thread()["native_pc"])
        return False

    def _fetch_boundary_snapshot(self, tid: int) -> dict[str, Any]:
        snap: dict[str, Any] = {
            "valid": False,
            "wasm_offset": None,
            "source_file": "",
            "source_line": 0,
            "wasm_locals": [],
            "wasm_operands": [],
            "source_locals": [],
            "wasip1_fds": [],
        }
        if not self.stop_id:
            return snap
        raw = self.transport.request(f"boundary-snapshot {tid} {self.stop_id}")
        if not raw.startswith("boundary-snapshot "):
            return snap
        snap["valid"] = True
        for line in raw.splitlines():
            if line.startswith("boundary-snapshot "):
                mo = re.search(r"wasm-offset=(\d+)", line)
                if mo:
                    snap["wasm_offset"] = int(mo.group(1))
            elif line.startswith("source-anchor "):
                ms = re.match(r'source-anchor line=(\d+) column=(\d+) file="([^"]*)"', line)
                if ms:
                    snap["source_line"] = int(ms.group(1))
                    snap["source_file"] = bytes(ms.group(3), "utf-8").decode("unicode_escape", "replace")
            elif line.startswith("  wasm-local "):
                snap["wasm_locals"].append(line.strip()[len("wasm-local "):])
            elif line.startswith("  wasm-operand "):
                snap["wasm_operands"].append(line.strip()[len("wasm-operand "):])
            elif line.startswith("  source-local "):
                ms = re.match(
                    r'  source-local param=(\d+) name="([^"]*)" type="([^"]*)" value="([^"]*)"',
                    line,
                )
                if ms:
                    snap["source_locals"].append(
                        (ms.group(2), ms.group(3), ms.group(4), ms.group(1) == "1")
                    )
            elif line.startswith("  wasip1-fd "):
                snap["wasip1_fds"].append(line.strip()[len("wasip1-fd "):])
        return snap

    def _parse_breakpoints(self) -> list[dict[str, Any]]:
        if self.permissions == "none":
            return []
        raw = self.transport.request("info breakpoints")
        out: list[dict[str, Any]] = []
        seen_ids: set[int] = set()
        for line in raw.splitlines():
            if not line.startswith("breakpoint "):
                continue
            bp_id_m = re.match(r"breakpoint (\d+)\s+(.*)$", line)
            if not bp_id_m:
                continue
            bid = int(bp_id_m.group(1))
            seen_ids.add(bid)
            rest = bp_id_m.group(2)
            en_m = re.search(r"enabled=(yes|no|1|0)", rest)
            enabled = en_m.group(1) in ("yes", "1") if en_m else ("disabled" not in rest)
            kind_m = re.search(r"kind=(asm|source|wasm)", rest)
            if kind_m:
                kind = kind_m.group(1)
            else:
                kind = "asm" if " asm " in f" {rest} " else ("source" if "source" in rest or "file=" in rest else "wasm")
            mod_m = re.search(r"module=(\d+)", rest)
            fn_m = re.search(r"function=(\d+)", rest)
            off_m = re.search(r"(?:function-offset|byte-offset|offset)=(\d+)", rest)
            line_m = re.search(r"line=(\d+)", rest)
            hits_m = re.search(r"hits=(\d+)", rest)
            mapped_src = self.bp_source_map.get(bid)
            src_line = int(line_m.group(1)) if line_m else (mapped_src[2] if mapped_src else 0)
            src_file = mapped_src[1] if mapped_src else ""
            out.append({
                "id": bid,
                "kind": kind,
                "enabled": enabled,
                "module": int(mod_m.group(1)) if mod_m else 0,
                "function": int(fn_m.group(1)) if fn_m else 0,
                "offset": int(off_m.group(1)) if off_m else -1,
                "line": src_line,
                "file": src_file,
                "hits": int(hits_m.group(1)) if hits_m else 0,
                "raw": rest,
            })
        for old_id in list(self.bp_source_map):
            if old_id not in seen_ids:
                self.bp_source_map.pop(old_id, None)
        return out

    def _load_source_lines(self, raw_path: str) -> tuple[str, list[str]]:
        candidates: list[Path] = []
        if self.source_override is not None:
            candidates.append(self.source_override)
        p = Path(raw_path)
        candidates.append(p)
        if self.source_dir is not None:
            candidates.append(self.source_dir / p.name)
            candidates.append(self.source_dir / raw_path.lstrip("/"))
        for cand in candidates:
            key = str(cand)
            if key in self.source_cache:
                return key, self.source_cache[key]
            try:
                if cand.is_file():
                    data = cand.read_text("utf-8", "replace").splitlines()
                    self.source_cache[key] = data
                    return key, data
            except OSError:
                continue
        return raw_path, []

    def refresh_all_panes(self) -> None:
        self.transport.drain_guest_io()
        st = self.transport.request("status")
        self._parse_status(st)
        if self.permissions == "full":
            rec_raw = self.transport.request("dump record status")
            rm = re.match(r"snapshot-record mode=(\d+) instructions=(\d+) events=(\d+) cursor=(\d+)", rec_raw)
            if rm:
                self.record_status = {
                    "mode": int(rm.group(1)),
                    "instructions": int(rm.group(2)),
                    "events": int(rm.group(3)),
                    "cursor": int(rm.group(4)),
                }

        self.pane_lines["io"] = list(self.transport.io_records) or ["\x1b[90m(No guest stdout/stderr yet — use 'input TEXT' to queue stdin)\x1b[0m"]

        th = self.active_thread()
        if self.execution != "stopped" or not th or not self.stop_id:
            msg = [f"\x1b[90m({self.execution} — {clean_line(self.stop_reason_line, 120)})\x1b[0m"]
            for p in ("src", "wasm", "asm", "regs", "vars", "stack", "bt", "breaks", "memory", "host"):
                self.pane_lines[p] = list(msg)
            return

        tid = th["id"]
        mod = th["module"]
        fn = th["function"]
        fn_name = self.resolve_func_name(mod, fn)
        is_native = bool(th["native_pc"])
        boundary = self._fetch_boundary_snapshot(tid) if is_native else {"valid": False}
        bps = self._parse_breakpoints()

        # 1. Source pane
        src_file = th["source_file"] or (boundary.get("source_file", "") if boundary["valid"] else "")
        src_line = th["source_line"] or (boundary.get("source_line", 0) if boundary["valid"] else 0)
        self.src_rows_meta = []
        if src_file and src_line > 0:
            disp_path, file_lines = self._load_source_lines(src_file)
            tag = " \x1b[90m(safepoint anchor)\x1b[0m" if (is_native and not th["source_file"]) else ""
            lines_out = [f"\x1b[96m{Path(disp_path).name}\x1b[0m:{src_line} · \x1b[94m{fn_name}\x1b[0m{tag}"]
            self.src_rows_meta.append(0)
            if file_lines:
                bp_lines = {b["line"] for b in bps if b["kind"] == "source" and b["enabled"] and b["line"] > 0}
                start_ln = max(1, src_line - 6)
                end_ln = min(len(file_lines), start_ln + 36)
                for ln in range(start_ln, end_ln + 1):
                    here = ln == src_line
                    has_bp = ln in bp_lines
                    mark = "\x1b[91m●\x1b[0m" if has_bp else " "
                    arrow = ("\x1b[93m=>\x1b[0m" if th["source_statement"] and not is_native else "\x1b[96m~>\x1b[0m") if here else "  "
                    code = clean_line(file_lines[ln - 1], 240)
                    if here:
                        lines_out.append(f"{mark}{arrow} \x1b[93m{ln:4d}\x1b[0m │ \x1b[1;97m{code}\x1b[0m")
                    else:
                        lines_out.append(f"{mark}{arrow} \x1b[90m{ln:4d}\x1b[0m │ {code}")
                    self.src_rows_meta.append(ln)
            else:
                lines_out.append(f"\x1b[90mSource file not found locally ({src_file}); use 'set source PATH'\x1b[0m")
            self.pane_lines["src"] = lines_out
        else:
            self.pane_lines["src"] = [
                f"\x1b[94m{fn_name}\x1b[0m [module {mod} · func {fn} · wasm @{th['offset']}]",
                "\x1b[90m(No DWARF source line mapped at this stop — switch to [W·Wasm] or [A·ASM])\x1b[0m",
            ]

        # 2. Wasm pane (anchored even at intermediate ASM stops!)
        self.wasm_rows_meta = []
        if "wasm" in self.panes:
            wasm_raw = self.transport.request(f"wasm-code {tid} {self.stop_id} 24 0 -4")
            if wasm_raw.startswith("wasm-code "):
                w_lines = [f"\x1b[94m{fn_name}\x1b[0m [module {mod} · func {fn}]"]
                self.wasm_rows_meta.append(-1)
                head_pc_m = re.search(r"pc=(\d+)", wasm_raw.splitlines()[0])
                active_w_off = int(head_pc_m.group(1)) if head_pc_m else th["offset"]
                bp_offs = {b["offset"] for b in bps if b["kind"] == "wasm" and b["module"] == mod and b["function"] == fn and b["enabled"]}
                for row in wasm_raw.splitlines()[1:]:
                    m = re.match(r"wasm-op offset=(\d+) size=(\d+) safe=(\d+) text=(.*)$", row)
                    if not m:
                        continue
                    off = int(m.group(1))
                    safe = m.group(3) == "1"
                    op_txt = clean_line(m.group(4), 200)
                    here = off == active_w_off
                    mark = "\x1b[91m●\x1b[0m" if off in bp_offs else ("·" if safe else " ")
                    arrow = ("\x1b[96m~>\x1b[0m" if is_native else "\x1b[93m=>\x1b[0m") if here else "  "
                    style = "\x1b[1;97m" if here else ""
                    w_lines.append(f"{mark}{arrow} \x1b[90m@{off:<5d}\x1b[0m │ {style}{op_txt}\x1b[0m")
                    self.wasm_rows_meta.append(off)
                self.pane_lines["wasm"] = w_lines
            else:
                anchor_off = th["native_wasm_offset"] if th["native_wasm_offset"] is not None else (boundary.get("wasm_offset") if boundary["valid"] else th["offset"])
                self.pane_lines["wasm"] = [
                    f"\x1b[94m{fn_name}\x1b[0m [module {mod} · func {fn} · safepoint @{anchor_off}]",
                    "\x1b[90m(Intermediate JIT machine instruction between Wasm opcode boundaries)\x1b[0m",
                ]

        # 3. ASM pane
        self.asm_rows_meta = []
        if "asm" in self.panes:
            asm_raw = self.transport.request(f"disassemble-range {tid} {self.stop_id} 24 0 -4 1")
            if asm_raw.startswith(("disassemble ", "native-disassembly-range ")):
                hdr = asm_raw.splitlines()[0]
                ob_m = re.search(r"owner[-_]begin=0x([0-9a-fA-F]+)", hdr)
                oe_m = re.search(r"owner[-_]end=0x([0-9a-fA-F]+)", hdr)
                pc_m = re.search(r"(?:reference-pc|pc)=0x([0-9a-fA-F]+)", hdr)
                self.asm_owner_begin = int(ob_m.group(1), 16) if ob_m else 0
                self.asm_owner_end = int(oe_m.group(1), 16) if oe_m else 0
                cur_pc = int(pc_m.group(1), 16) if pc_m else th["native_pc"]
                mode_badge = "\x1b[92m[TRAP ACTIVE]\x1b[0m" if is_native else "\x1b[90m[PREVIEW — click [A·ASM] to capture]\x1b[0m"
                a_lines = [f"\x1b[94m{fn_name}\x1b[0m [0x{self.asm_owner_begin:x}..0x{self.asm_owner_end:x}] {mode_badge}"]
                self.asm_rows_meta.append(0)
                bp_asm_offs = {b["offset"] for b in bps if b["kind"] == "asm" and b["module"] == mod and b["function"] == fn and b["enabled"]}
                for row in asm_raw.splitlines()[1:]:
                    if row.startswith(("native-function-name ", "native-disassembly-end")):
                        continue
                    pm = re.search(r"pc=0x([0-9a-fA-F]+)", row)
                    if not pm:
                        continue
                    pc_val = int(pm.group(1), 16)
                    if self.asm_owner_begin and not (self.asm_owner_begin <= pc_val < self.asm_owner_end):
                        continue
                    fn_off = pc_val - self.asm_owner_begin if self.asm_owner_begin else 0
                    tm = re.search(r"text=([^\t\n]+)", row)
                    if tm:
                        txt = clean_line(tm.group(1).strip(), 160)
                    else:
                        bm = re.search(r"bytes=(?:[0-9a-fA-F]{2}(?: [0-9a-fA-F]{2})*)?\s\s(.*)$", row)
                        txt = clean_line(bm.group(1).strip(), 160) if bm else "<runtime boundary>"
                    dest_m = re.search(r"branch_pc=0x([0-9a-fA-F]+)", row)
                    dest_str = ""
                    if dest_m and self.asm_owner_begin:
                        d_pc = int(dest_m.group(1), 16)
                        if self.asm_owner_begin <= d_pc < self.asm_owner_end:
                            dest_str = f" \x1b[95m→ +0x{d_pc - self.asm_owner_begin:x}\x1b[0m"
                    here = pc_val == cur_pc
                    mark = "\x1b[91m●\x1b[0m" if fn_off in bp_asm_offs else " "
                    arrow = ("\x1b[93m=>\x1b[0m" if is_native else "\x1b[96m~>\x1b[0m") if here else "  "
                    style = "\x1b[1;97m" if here else ""
                    a_lines.append(
                        f"{mark}{arrow} \x1b[90m0x{pc_val:012x}\x1b[0m \x1b[36m<+0x{fn_off:03x}>\x1b[0m │ {style}{txt}\x1b[0m{dest_str}"
                    )
                    self.asm_rows_meta.append(pc_val)
                self.pane_lines["asm"] = a_lines
            else:
                self.pane_lines["asm"] = ["\x1b[90m(JIT assembly unavailable at this stop)\x1b[0m"]

        # 4. Registers pane
        if "regs" in self.panes:
            if not is_native:
                self.prev_regs.clear()
                self.curr_regs.clear()
                self.curr_regs_stop = 0
                self.pane_lines["regs"] = [
                    "\x1b[93mWasm cooperative stop\x1b[0m — native trap not yet active.",
                    "Click \x1b[1;96m[A·ASM]\x1b[0m in the top bar or run \x1b[96mmode asm\x1b[0m / \x1b[96msi\x1b[0m to capture JIT registers!",
                ]
            else:
                reg_raw = self.transport.request(f"info registers {tid} {self.stop_id} all")
                parsed_regs: list[tuple[str, str]] = []
                for rline in reg_raw.splitlines():
                    if "=" not in rline or rline.startswith(("native-registers ", "reply ", "error:")):
                        continue
                    k, v = rline.strip().split("=", 1)
                    parsed_regs.append((k.strip(), v.strip()))
                avail_map = {k: v for k, v in parsed_regs if v != "unavailable"}
                if self.curr_regs_stop != self.stop_id and avail_map:
                    if self.curr_regs:
                        self.prev_regs = dict(self.curr_regs)
                    self.curr_regs = dict(avail_map)
                    self.curr_regs_stop = self.stop_id

                r_lines = [
                    f"\x1b[92m● Active Mapped ({len(avail_map)})\x1b[0m · fmt:{self.reg_format} · "
                    f"{'showing all' if self.show_all_regs else 'hiding unmapped'} ('regs all' to toggle)"
                ]
                for k, v in parsed_regs:
                    if v == "unavailable":
                        if self.show_all_regs:
                            r_lines.append(f"  \x1b[90m{k:<8s} = unavailable (unmapped / ABI-protected)\x1b[0m")
                        continue
                    changed = k in self.prev_regs and self.prev_regs[k] != v
                    decoded = self._format_register_value(v)
                    diff_badge = f" \x1b[95m← {self.prev_regs[k]}\x1b[0m" if changed else ""
                    star = "\x1b[93m★\x1b[0m" if changed else " "
                    val_col = "\x1b[1;93m" if changed else "\x1b[97m"
                    r_lines.append(f"{star} \x1b[96m{k:<7s}\x1b[0m = {val_col}{decoded}\x1b[0m{diff_badge}")
                if len(avail_map) == 1:
                    r_lines.append("  \x1b[90m(At prologue/poll instruction — step into body for live GPR/XMM locals)\x1b[0m")
                self.pane_lines["regs"] = r_lines

        # 5. Variables & Operand Stack panes (`vars` and `stack`)
        if "vars" in self.panes or "stack" in self.panes:
            v_lines: list[str] = []
            s_lines: list[str] = []
            if is_native:
                if boundary["valid"]:
                    badge = f"\x1b[96m⏱ Safepoint Snapshot @{boundary['wasm_offset']}\x1b[0m"
                    v_lines.append(badge)
                    s_lines.append(badge)
                    if boundary["source_locals"]:
                        v_lines.append("\x1b[94m── Source Variables ──\x1b[0m")
                        for name, typ, val, is_param in boundary["source_locals"]:
                            ptag = " \x1b[90m[param]\x1b[0m" if is_param else ""
                            v_lines.append(f"  \x1b[94m{typ}\x1b[0m \x1b[96m{name}\x1b[0m = \x1b[93m{val}\x1b[0m{ptag}")
                    v_lines.append("\x1b[94m── Wasm Locals ──\x1b[0m")
                    for wl in boundary["wasm_locals"] or ["(none)"]:
                        v_lines.append(f"  {clean_line(wl, 200)}")
                    if "stack" not in self.panes:
                        v_lines.append("\x1b[94m── Operand Stack ──\x1b[0m")
                        for wo in boundary["wasm_operands"] or ["(empty stack)"]:
                            v_lines.append(f"  {clean_line(wo, 200)}")
                    for wo in boundary["wasm_operands"] or ["(empty stack)"]:
                        s_lines.append(f"  {clean_line(wo, 200)}")
                else:
                    v_lines.append("\x1b[90m(No boundary snapshot — started directly at native instruction)\x1b[0m")
                    s_lines.append("\x1b[90m(No boundary snapshot)\x1b[0m")
            else:
                src_raw = self.transport.request(f"locals source {tid} {self.stop_id} 0")
                if src_raw.startswith("source-locals ") and "available=1" in src_raw.splitlines()[0]:
                    s_vars = [l.strip() for l in src_raw.splitlines()[1:] if l.strip() and not l.startswith("source-")]
                    if s_vars:
                        v_lines.append("\x1b[94m── Source Variables ──\x1b[0m")
                        for sv in s_vars:
                            v_lines.append(f"  \x1b[96m{clean_line(sv, 220)}\x1b[0m")
                w_loc = self.transport.request(f"locals wasm {tid} 0 0 32")
                v_lines.append("\x1b[94m── Wasm Locals ──\x1b[0m")
                loc_rows = [l.strip() for l in w_loc.splitlines()[1:] if l.strip().startswith("local[") or l.strip().startswith("[") or "=" in l]
                for lr in loc_rows[:24] or ["(no locals)"]:
                    v_lines.append(f"  {clean_line(lr, 220)}")
                w_ops = self.transport.request(f"operands {tid} 0 0 32")
                op_rows = [l.strip() for l in w_ops.splitlines()[1:] if l.strip() and not l.startswith("wasm-state")]
                for orow in op_rows[:24] or ["(empty operand stack)"]:
                    s_lines.append(f"  {clean_line(orow, 220)}")
                if "stack" not in self.panes:
                    v_lines.append("\x1b[94m── Operand Stack ──\x1b[0m")
                    v_lines.extend(s_lines)
            self.pane_lines["vars"] = v_lines
            self.pane_lines["stack"] = s_lines

        # 6. Call Stack (`bt`) — includes physical Wasm callers at ASM stops!
        if "bt" in self.panes:
            bt_raw = self.transport.request(f"bt {tid}")
            bt_lines: list[str] = []
            if is_native:
                bt_lines.append(
                    f"\x1b[93m#0\x1b[0m \x1b[1;97m{fn_name}\x1b[0m [JIT 0x{th['native_pc']:x} · module {mod} fn {fn}]"
                )
                for line in bt_raw.splitlines():
                    pm = re.search(
                        r"physical Wasm caller module=(\d+) function=(\d+).*?\(authenticated frame (\d+)\)",
                        line,
                    )
                    if pm:
                        c_mod, c_fn, c_idx = int(pm.group(1)), int(pm.group(2)), int(pm.group(3))
                        c_name = self.resolve_func_name(c_mod, c_fn)
                        bt_lines.append(f"\x1b[96m#{c_idx}\x1b[0m {c_name} [module {c_mod} · func {c_fn} · physical caller]")
                if len(bt_lines) == 1:
                    bt_lines.append("  \x1b[90m(Root Wasm entry frame)\x1b[0m")
            else:
                for line in bt_raw.splitlines():
                    s = line.strip()
                    if s.startswith("#"):
                        if s.startswith("#0 "):
                            mfn = re.search(r"function=(\d+)", s)
                            msym = re.search(r"\s([A-Za-z_][A-Za-z0-9_:(, )*]*)\s*(?:at\b|$)", s)
                            if msym:
                                self.func_name_cache[(mod, int(mfn.group(1)) if mfn else fn)] = msym.group(1).strip()
                        bt_lines.append(f"\x1b[96m{clean_line(s, 220)}\x1b[0m")
                    elif s.startswith("inline "):
                        bt_lines.append(f"  \x1b[95m↳ {clean_line(s, 200)}\x1b[0m")
                if not bt_lines:
                    bt_lines.append(f"#0 {fn_name} [module {mod} · func {fn} · @{th['offset']}]")
            self.pane_lines["bt"] = bt_lines

        # 7. Breakpoints (`breaks`)
        if "breaks" in self.panes:
            b_lines = [f"\x1b[94mBreakpoints ({len(bps)})\x1b[0m — click code gutter or use bs/bw/bi"]
            for b in bps or []:
                chk = "\x1b[92m[✓]\x1b[0m" if b["enabled"] else "\x1b[90m[ ]\x1b[0m"
                b_lines.append(f" {chk} #{b['id']} ({b['kind']}) {clean_line(b['raw'], 180)}")
            if not bps:
                b_lines.append("  \x1b[90m(No active breakpoints)\x1b[0m")
            self.pane_lines["breaks"] = b_lines

        # 8. Linear Memory (`memory`)
        if "memory" in self.panes:
            mem_raw = self.transport.request(f"memory {mod} 0 {self.mem_offset} {self.mem_count}")
            hex_bytes = bytearray()
            for mline in mem_raw.splitlines():
                hm = re.match(r"^\s*0x[0-9a-fA-F]+:\s+([0-9a-fA-F ]+)", mline)
                if hm:
                    for tok in hm.group(1).split():
                        if len(tok) == 2:
                            try:
                                hex_bytes.append(int(tok, 16))
                            except ValueError:
                                pass
            if hex_bytes:
                self.mem_bytes = bytes(hex_bytes)
            m_lines = [
                f"\x1b[94mLinear Memory\x1b[0m @ 0x{self.mem_offset:08x} ({len(self.mem_bytes)} B) · 'mem search <hex|\"str\">'"
            ]
            if self.mem_sel_start is not None and self.mem_bytes:
                lo = max(0, min(self.mem_sel_start, len(self.mem_bytes) - 1))
                hi = max(lo, min((self.mem_sel_end or lo), len(self.mem_bytes) - 1))
                chunk = self.mem_bytes[lo : hi + 1]
                m_lines.append(f"  \x1b[93mSelected +0x{lo:x} ({len(chunk)}B):\x1b[0m {self._decode_mem_slice(chunk)}")
            for row_off in range(0, len(self.mem_bytes), 16):
                row_b = self.mem_bytes[row_off : row_off + 16]
                addr = self.mem_offset + row_off
                hx = " ".join(
                    f"\x1b[7;93m{b:02x}\x1b[0m"
                    if (self.mem_sel_start is not None and self.mem_sel_start <= row_off + idx <= (self.mem_sel_end or self.mem_sel_start))
                    else f"{b:02x}"
                    for idx, b in enumerate(row_b)
                )
                pad = "   " * (16 - len(row_b))
                asc = "".join(chr(b) if 32 <= b < 127 else "." for b in row_b)
                m_lines.append(f" \x1b[90m0x{addr:08x}\x1b[0m │ {hx}{pad} │ \x1b[92m{asc}\x1b[0m")
            if not self.mem_bytes:
                m_lines.append("  \x1b[90m(Memory unavailable or out of range)\x1b[0m")
            self.pane_lines["memory"] = m_lines

        # 9. Host (`wasip1` / `ros`)
        if "host" in self.panes:
            h_lines = ["\x1b[94m── WASIp1 Descriptors ──\x1b[0m"]
            if is_native and boundary["valid"] and boundary["wasip1_fds"]:
                h_lines.append("  \x1b[96m(Safepoint Snapshot)\x1b[0m")
                for fd_line in boundary["wasip1_fds"]:
                    h_lines.append(f"  {clean_line(fd_line, 200)}")
            else:
                fds_raw = self.transport.request(f"info wasip1 fds {mod} 0 32")
                for fl in fds_raw.splitlines():
                    if fl.strip().startswith("fd=") or fl.strip().startswith("current-path="):
                        h_lines.append(f"  {clean_line(fl.strip(), 200)}")
            ros_raw = self.transport.request("info ros summary")
            if ros_raw and not ros_raw.startswith("error:"):
                h_lines.append("\x1b[94m── u2rosv1 Runtime ──\x1b[0m")
                for rl in ros_raw.splitlines()[:6]:
                    h_lines.append(f"  {clean_line(rl, 200)}")
            scene_raw = self.transport.request(f"info scene authority 0 8 {self.stop_id}")
            if scene_raw and not scene_raw.startswith("error:") and "available=1" in scene_raw.splitlines()[0]:
                h_lines.append("\x1b[94m── u2rosv2 Scene Authority ──\x1b[0m")
                for sl in scene_raw.splitlines()[:8]:
                    h_lines.append(f"  {clean_line(sl, 200)}")
            self.pane_lines["host"] = h_lines

    def _format_register_value(self, raw_val: str) -> str:
        if not raw_val.startswith("0x") or "?" in raw_val:
            # Handle partially masked i32 registers like 0x????????0000002a!
            if raw_val.startswith("0x") and "?" in raw_val:
                known_hex = raw_val[2:].lstrip("?")
                if known_hex:
                    try:
                        low = int(known_hex, 16)
                        if self.reg_format == "dec":
                            return f"{low} ({raw_val})"
                        if self.reg_format == "all":
                            s32 = low - 0x100000000 if (len(known_hex) == 8 and low >= 0x80000000) else low
                            return f"{raw_val} (u32:{low} i32:{s32})"
                    except ValueError:
                        pass
            return raw_val
        try:
            u = int(raw_val, 16)
        except ValueError:
            return raw_val
        hex_digits = len(raw_val) - 2
        if self.reg_format == "hex":
            return raw_val
        if hex_digits <= 16:
            s64 = u - (1 << 64) if u >= (1 << 63) else u
            if self.reg_format == "dec":
                return f"{u} (i64:{s64})"
            if self.reg_format == "float":
                try:
                    f64 = struct.unpack("<d", struct.pack("<Q", u & ((1 << 64) - 1)))[0]
                    return f"{f64:.6g} ({raw_val})"
                except struct.error:
                    return raw_val
            return f"{raw_val}  \x1b[90m({s64})\x1b[0m"
        # 128-bit XMM/vector register: decode f64x2 and i32x4 lanes!
        try:
            b16 = u.to_bytes(16, "little")
            d0, d1 = struct.unpack("<2d", b16)
            i0, i1, i2, i3 = struct.unpack("<4i", b16)
            if self.reg_format == "float":
                return f"f64x2[{d0:.5g}, {d1:.5g}]"
            if self.reg_format == "dec":
                return f"i32x4[{i0}, {i1}, {i2}, {i3}]"
            return f"{raw_val} \x1b[90mf64[{d0:.4g},{d1:.4g}] i32[{i0},{i1},{i2},{i3}]\x1b[0m"
        except (OverflowError, struct.error):
            return raw_val

    @staticmethod
    def _decode_mem_slice(data: bytes) -> str:
        parts = [f"hex={data[:8].hex(' ')}"]
        if len(data) >= 1:
            parts.append(f"u8={data[0]}")
        if len(data) >= 4:
            b4 = data[:4]
            i32 = struct.unpack("<i", b4)[0]
            u32 = struct.unpack("<I", b4)[0]
            f32 = struct.unpack("<f", b4)[0]
            parts.append(f"i32={i32} u32=0x{u32:x} f32={f32:.4g}")
        if len(data) >= 8:
            b8 = data[:8]
            i64 = struct.unpack("<q", b8)[0]
            f64 = struct.unpack("<d", b8)[0]
            parts.append(f"i64={i64} f64={f64:.5g}")
        return " · ".join(parts)

    def execute_user_command(self, raw_cmd: str, *, from_repeat: bool = False) -> None:
        cmd = raw_cmd.strip()
        if not cmd:
            if self.repeat_cmd:
                self.execute_user_command(self.repeat_cmd, from_repeat=True)
            return
        if not from_repeat:
            if not self.history or self.history[-1] != cmd:
                self.history.append(cmd)
                if len(self.history) > 64:
                    self.history.pop(0)
            self.hist_idx = len(self.history)
            self.log(f"\x1b[95m(uwvm-tui)\x1b[0m {cmd}")

        parts = cmd.split()
        head = parts[0].lower()

        # Pure UI / client commands preserve `self.repeat_cmd`!
        if head in ("q", "quit", "exit") and len(parts) == 1:
            if self.permissions == "full":
                self.transport.request("quit", timeout=1.5)
            self.running_tui = False
            return

        if head == "help" and len(parts) == 1:
            self.log(
                "Modes: mode auto|src|wasm|asm · Layouts: layout code|src|wasm|asm|tri|memory|host|<panes...>\n"
                "Stepping: s/n/finish (follows mode), sw/nw/fw (Wasm), si/ni/fi (ASM), sb/step-back, rc/reverse-continue, c, restart\n"
                "Recording: record [start|mark|save <path>|status|toggle], replay <path>, history [open <path> [ev] | <wasip1|ros1|ros2|rosv2> <id>]\n"
                "Inspect: regs all|mapped|format <hex|dec|float|all>, b <file:line>, bi <+0xOFF|*0xPC>, mem search <q>, input <stdin>"
            )
            return

        if head == "mode":
            if len(parts) == 1:
                self.log(f"Active step mode: {self.step_mode}")
                return
            target = parts[1].lower()
            if target not in ("auto", "src", "wasm", "asm"):
                self.log("error: usage: mode auto|src|wasm|asm")
                return
            self.step_mode = target
            if target == "src":
                self.panes = list(LAYOUT_PRESETS["code"])
                self.layout_name = "code"
            elif target == "wasm":
                self.panes = list(LAYOUT_PRESETS["wasm"])
                self.layout_name = "wasm"
            elif target == "asm":
                self.panes = list(LAYOUT_PRESETS["asm"])
                self.layout_name = "asm"
                if self.ensure_native_entry():
                    self.log("Switched to ASM mode — JIT instruction trap & live registers captured.")
                else:
                    self.log("Switched to ASM mode.")
            self.focused_idx = 0
            self.refresh_all_panes()
            return

        if head == "enter" and parts[1:] == ["asm"]:
            if self.ensure_native_entry():
                self.log("Captured current JIT instruction trap — registers & bi breakpoints ready.")
            else:
                self.log("error: unable to capture JIT trap (requires 1 stopped thread & full permission)")
            self.refresh_all_panes()
            return

        if head == "layout":
            if len(parts) == 1:
                self.log(f"Layout: {self.layout_name} ({' '.join(self.panes)})")
                return
            if len(parts) == 2 and parts[1].lower() in LAYOUT_PRESETS:
                self.layout_name = parts[1].lower()
                self.panes = list(LAYOUT_PRESETS[self.layout_name])
                if self.layout_name in ("asm", "registers"):
                    self.ensure_native_entry()
                self.focused_idx = 0
                self.refresh_all_panes()
                return
            chosen: list[str] = []
            for p in parts[1:]:
                canon = PANE_ALIASES.get(p.lower())
                if not canon:
                    self.log(f"error: unknown pane '{p}'; available: src wasm asm regs vars stack bt breaks memory host io")
                    return
                if canon not in chosen:
                    chosen.append(canon)
            self.layout_name = "custom"
            self.panes = chosen[:6]
            self.focused_idx = 0
            self.refresh_all_panes()
            return

        if head in ("regs", "registers") and len(parts) >= 2:
            sub = parts[1].lower()
            if sub == "all":
                self.show_all_regs = not self.show_all_regs
                self.refresh_all_panes()
                return
            if sub == "mapped":
                self.show_all_regs = False
                self.refresh_all_panes()
                return
            if sub == "format" and len(parts) == 3 and parts[2].lower() in ("hex", "dec", "float", "all"):
                self.reg_format = parts[2].lower()
                self.refresh_all_panes()
                return

        if head == "focus" and len(parts) == 2:
            tgt = parts[1].lower()
            if tgt == "cmd":
                self.focus_command = True
            elif tgt == "next":
                self.focused_idx = (self.focused_idx + 1) % max(1, len(self.panes))
                self.focus_command = False
            elif PANE_ALIASES.get(tgt) in self.panes:
                self.focused_idx = self.panes.index(PANE_ALIASES[tgt])
                self.focus_command = False
            return

        if head == "scroll" and len(parts) >= 3:
            pane = PANE_ALIASES.get(parts[1].lower(), parts[1].lower())
            down = parts[2].lower() == "down"
            amt = int(parts[3]) if len(parts) >= 4 and parts[3].isdigit() else 4
            if pane in ("cmd", "commands"):
                max_log = max(0, len(self.transcript) - 3)
                self.log_scroll = max(0, min(max_log, self.log_scroll + (-amt if down else amt)))
                return
            max_s = max(0, len(self.pane_lines.get(pane, [])) - 2)
            cur_s = self.pane_scroll.get(pane, 0)
            self.pane_scroll[pane] = max(0, min(max_s, cur_s + (amt if down else -amt)))
            return

        if head == "set" and len(parts) >= 3 and parts[1] == "source":
            p = Path(cmd.split(None, 2)[2])
            self.source_override = p
            self.source_cache.clear()
            self.log(f"Source override set to {p}")
            self.refresh_all_panes()
            return

        if head == "input" or (head == "io" and len(parts) >= 2 and parts[1] == "input"):
            text_arg = cmd.split(None, 1)[1] if head == "input" and len(parts) >= 2 else (cmd.split(None, 2)[2] if len(parts) >= 3 else "")
            if self.transport.queue_guest_input(text_arg):
                self.log(f"Queued guest stdin: {text_arg!r}")
            else:
                self.log("error: guest stdin pipe is only available in direct --uwvm launch mode")
            self.refresh_all_panes()
            return

        if head == "io" and len(parts) == 2 and parts[1] in ("clear", "show"):
            if parts[1] == "clear":
                self.transport.io_records.clear()
                self.refresh_all_panes()
            else:
                for r in self.transport.io_records:
                    self.log(r)
            return

        if head == "mem" and len(parts) >= 3 and parts[1] == "search":
            query_str = cmd.split(None, 2)[2].strip()
            if len(query_str) >= 2 and query_str[0] == query_str[-1] and query_str[0] in ('"', "'"):
                needle = query_str[1:-1].encode("utf-8")
            elif query_str.lower().startswith("0x") or (
                re.fullmatch(r"[0-9a-fA-F\s_]+", query_str) is not None
                and len(re.sub(r"[\s_]", "", query_str)) % 2 == 0
            ):
                clean_hex = re.sub(r"[\s_]", "", query_str[2:] if query_str.lower().startswith("0x") else query_str)
                try:
                    needle = bytes.fromhex(clean_hex)
                except ValueError:
                    self.log(f"error: invalid hexadecimal search pattern '{query_str}'")
                    return
            else:
                needle = query_str.encode("utf-8")
            if not needle:
                self.log("error: search pattern cannot be empty")
                return
            th = self.active_thread()
            mod = th["module"] if th else 0
            found_at = -1
            for base in range(0, 65536, 256):
                raw_m = self.transport.request(f"memory {mod} 0 {base} 256")
                buf = bytearray()
                for ml in raw_m.splitlines():
                    hm = re.match(r"^\s*0x[0-9a-fA-F]+:\s+([0-9a-fA-F ]+)", ml)
                    if hm:
                        buf.extend(int(t, 16) for t in hm.group(1).split() if len(t) == 2)
                idx = bytes(buf).find(needle)
                if idx != -1:
                    found_at = base + idx
                    break
            if found_at >= 0:
                self.mem_offset = (found_at // 16) * 16
                self.mem_sel_start = found_at - self.mem_offset
                self.mem_sel_end = self.mem_sel_start + len(needle) - 1
                if "memory" not in self.panes:
                    self.panes = list(LAYOUT_PRESETS["memory"])
                self.log(f"Found pattern at linear memory 0x{found_at:x}!")
                self.refresh_all_panes()
            else:
                self.log("Pattern not found in first 64 KiB of linear memory.")
            return

        if head == "record":
            sub = parts[1].lower() if len(parts) >= 2 else "toggle"
            if sub == "toggle":
                sub = "start" if self.record_status.get("mode", 0) == 0 else "status"
            if sub == "status":
                rep = self.transport.request("dump record status")
                self.log(rep.strip() or "error: unable to read record status")
                self.refresh_all_panes()
                return
            if not self.stop_id or self.execution != "stopped":
                self.log("error: pause at a cooperative stop before changing execution recording")
                return
            if sub in ("start", "mark"):
                rep = self.transport.request(f"dump record {sub} {self.stop_id}")
                self.log(rep.strip())
                self.refresh_all_panes()
                return
            if sub == "save":
                out_path = cmd.split(None, 2)[2].strip() if len(parts) >= 3 else self.last_record_path
                if not out_path:
                    self.log("error: usage: record save /absolute/path/recording.uwsnap")
                    return
                self.last_record_path = out_path
                rep = self.transport.request(f"dump record save {self.stop_id} {out_path}")
                self.log(rep.strip())
                self.refresh_all_panes()
                return
            self.log("error: usage: record [start|mark|save <path>|status]")
            return

        if head == "replay":
            out_path = cmd.split(None, 1)[1].strip() if len(parts) >= 2 else self.last_record_path
            if not out_path:
                self.log("error: usage: replay /absolute/path/recording.uwsnap")
                return
            if not self.stop_id or self.execution != "stopped":
                self.log("error: pause at a cooperative stop before starting replay")
                return
            rep = self.transport.request(f"dump replay {self.stop_id} {out_path}")
            self.log(rep.strip())
            self.refresh_all_panes()
            return

        if head == "history":
            if len(parts) == 1:
                rep = self.transport.request("dump history")
                self.log(rep.strip())
                return
            if parts[1] == "open" and len(parts) >= 3:
                ev = parts[3] if len(parts) >= 4 and parts[3].isdigit() else "0"
                p = parts[2]
                rep = self.transport.request(f"dump history open {ev} {p}")
                self.log(rep.strip())
                return
            if len(parts) == 3 and parts[1] in ("wasip1", "ros1", "ros2", "rosv2") and parts[2].isdigit():
                try:
                    from dap_adapter import read_snapshot_history
                    hist = read_snapshot_history(self.transport.request, {"kind": parts[1], "id": parts[2]})
                    env = hist.get("environment", {})
                    if parts[1] == "wasip1":
                        self.log(f"Historical WASIp1 mod={env.get('module')} args={env.get('argumentCount')} env={env.get('environmentCount')} fds={env.get('descriptorCount')}")
                    else:
                        groups = env.get("groups", [])
                        self.log(f"Historical {parts[1]} backend={env.get('backend')} groups={len(groups)} rec={hist.get('recording')}")
                        for g in groups[:6]:
                            self.log(f"  group '{g.get('name') or 'global'}' registered={g.get('registered')} caps={len(g.get('capabilities', []))} handles={len(g.get('handles', []))}")
                except Exception as exc:
                    self.log(f"error: {exc}")
                return
            self.log("error: usage: history | history open <path> [event] | history <wasip1|ros1|ros2|rosv2> <id>")
            return

        if head in ("restart", "run", "start", "startw", "starti") and len(parts) == 1:
            if not self.transport.owns_process:
                self.log("error: restart/run requires direct --uwvm launch mode (attached broker preserves its live VM)")
                return
            # Save current persistent Source/Wasm breakpoints and relaunch cleanly!
            saved: list[tuple[str, bool, tuple[int, str, int] | None]] = []
            for b in self._parse_breakpoints():
                if b["kind"] == "source" and b["file"] and b["line"] > 0:
                    saved.append((f"breaksrc {b['module']} {b['file']}:{b['line']}", b["enabled"], (b["module"], b["file"], b["line"])))
                elif b["kind"] == "wasm" and b["offset"] >= 0:
                    saved.append((f"breakwasm {b['module']} {b['function']} {b['offset']}", b["enabled"], None))
            self.bp_source_map.clear()
            self.transport.start()
            self.prev_regs.clear()
            self.curr_regs.clear()
            self.curr_regs_stop = 0
            self.bootstrap_session()
            for bcmd, en, src_info in saved:
                brep = self.transport.request(bcmd)
                bm = re.match(r"breakpoint\s+(\d+)\b", brep)
                if bm:
                    new_id = int(bm.group(1))
                    if src_info is not None:
                        self.bp_source_map[new_id] = src_info
                    if not en:
                        self.transport.request(f"disable {new_id}")
            if head == "starti":
                self.ensure_native_entry()
            elif head == "run":
                r = self.transport.request("continue")
                self._parse_status(r)
            self.log(f"Session restarted ({head}); {len(saved)} breakpoint(s) restored.")
            self.refresh_all_panes()
            return

        if head == "toggle-bp":
            self._toggle_current_breakpoint()
            return

        # Expand aliases & dispatch to VM controller
        th = self.active_thread()
        wire, err = expand_interactive_alias(
            cmd,
            thread_id=th["id"] if th else 0,
            stop_id=self.stop_id,
            module_id=th["module"] if th else 0,
            func_id=th["function"] if th else 0,
            wasm_offset=th["offset"] if th else 0,
            owner_begin=self.asm_owner_begin,
            owner_end=self.asm_owner_end,
            source_file=th["source_file"] if th else "",
            step_mode=self.step_mode,
        )
        if err:
            self.log(err)
            return
        if not wire:
            return

        # Auto-capture native entry if user runs `bi ...` before entering native trap!
        if wire.startswith("breakasm ") and th and not th["native_pc"]:
            self.ensure_native_entry()

        repeatable = any(
            wire.startswith(p)
            for p in ("step ", "step-back ", "ni", "finish asm", "disassemble", "info ", "bt", "locals ", "operands ", "memory ", "print ")
        )
        self.repeat_cmd = cmd if repeatable else ""

        if wire.startswith("memory "):
            mp = wire.split()
            if len(mp) == 5 and mp[3].isdigit() and mp[4].isdigit():
                self.mem_offset = int(mp[3])
                self.mem_count = int(mp[4])

        reply = self.transport.request(wire, timeout=30.0 if wire in ("continue", "reverse-continue") or wire.startswith(("step-back ", "reverse-continue ")) else 8.0)
        if wire.startswith("breaksrc "):
            bm = re.match(r"breakpoint\s+(\d+)\b", reply)
            spec_m = re.match(r"^breaksrc\s+(\d+)\s+(.+):(\d+)$", wire)
            if bm and spec_m:
                self.bp_source_map[int(bm.group(1))] = (int(spec_m.group(1)), spec_m.group(2), int(spec_m.group(3)))
        self._parse_status(reply)
        summary = [l for l in reply.splitlines() if not l.startswith(("  ", "thread "))][:6]
        if summary:
            self.log("\n".join(summary))
        self.refresh_all_panes()

    def _toggle_current_breakpoint(self) -> None:
        th = self.active_thread()
        if not th:
            return
        if self.step_mode == "asm" or th["native_pc"]:
            if not th["native_pc"] and not self.ensure_native_entry():
                return
            th = self.active_thread()
            if th and self.asm_owner_begin:
                self._toggle_pane_breakpoint("asm", th["native_pc"])
        elif self.step_mode == "wasm" or not th["source_file"]:
            self._toggle_pane_breakpoint("wasm", th["offset"])
        else:
            self._toggle_pane_breakpoint("src", th["source_line"])

    def _toggle_pane_breakpoint(self, pane: str, value: int) -> None:
        th = self.active_thread()
        if not th or value < 0:
            return
        bps = self._parse_breakpoints()
        mod, fn = th["module"], th["function"]
        if pane == "src" and value > 0:
            for b in bps:
                if b["kind"] == "source" and b["line"] == value:
                    self.transport.request(f"delete {b['id']}")
                    self.log(f"Removed source breakpoint #{b['id']} at line {value}")
                    self.refresh_all_panes()
                    return
            src_f = str(self.source_override) if self.source_override else th["source_file"]
            if src_f:
                r = self.transport.request(f"breaksrc {mod} {src_f}:{value}")
                bm = re.match(r"breakpoint\s+(\d+)\b", r)
                if bm:
                    self.bp_source_map[int(bm.group(1))] = (mod, src_f, value)
                self.log(r.strip())
                self.refresh_all_panes()
        elif pane == "wasm":
            for b in bps:
                if b["kind"] == "wasm" and b["module"] == mod and b["function"] == fn and b["offset"] == value:
                    self.transport.request(f"delete {b['id']}")
                    self.log(f"Removed Wasm breakpoint #{b['id']} @{value}")
                    self.refresh_all_panes()
                    return
            r = self.transport.request(f"breakwasm {mod} {fn} {value}")
            self.log(r.strip())
            self.refresh_all_panes()
        elif pane == "asm" and value > 0:
            if not th["native_pc"] and not self.ensure_native_entry():
                self.log("error: assembly breakpoints require full permission & stopped thread")
                return
            if not self.asm_owner_begin or not (self.asm_owner_begin <= value < self.asm_owner_end):
                return
            off = value - self.asm_owner_begin
            for b in self._parse_breakpoints():
                if b["kind"] == "asm" and b["module"] == mod and b["function"] == fn and b["offset"] == off:
                    self.transport.request(f"delete {b['id']}")
                    self.log(f"Removed assembly breakpoint #{b['id']} <+0x{off:x}>")
                    self.refresh_all_panes()
                    return
            r = self.transport.request(f"breakasm {off}")
            self.log(r.strip())
            self.refresh_all_panes()

    def _compute_geometry(self, cols: int, rows: int) -> tuple[list[tuple[str, int, int, int, int]], tuple[int, int, int, int]]:
        cmd_h = max(5, min(8, rows // 4))
        body_top = 3
        body_h = max(4, rows - 3 - cmd_h)
        n = len(self.panes)
        boxes: list[tuple[str, int, int, int, int]] = []
        if n == 1:
            boxes.append((self.panes[0], 1, body_top, cols, body_h))
        elif n == 2:
            w1 = cols // 2
            boxes.append((self.panes[0], 1, body_top, w1, body_h))
            boxes.append((self.panes[1], 1 + w1, body_top, cols - w1, body_h))
        elif n == 3:
            w1 = int(cols * 0.54)
            w2 = cols - w1
            h1 = body_h // 2
            boxes.append((self.panes[0], 1, body_top, w1, body_h))
            boxes.append((self.panes[1], 1 + w1, body_top, w2, h1))
            boxes.append((self.panes[2], 1 + w1, body_top + h1, w2, body_h - h1))
        else:
            # 2x2 or 3-col top + bottom split for 4..6 panes!
            top_n = (n + 1) // 2
            bot_n = n - top_n
            h_top = int(body_h * 0.58)
            h_bot = body_h - h_top
            x = 1
            for i in range(top_n):
                w = (cols - (x - 1)) if i + 1 == top_n else (cols // top_n)
                boxes.append((self.panes[i], x, body_top, w, h_top))
                x += w
            x = 1
            for i in range(bot_n):
                w = (cols - (x - 1)) if i + 1 == bot_n else (cols // bot_n)
                boxes.append((self.panes[top_n + i], x, body_top + h_top, w, h_bot))
                x += w
        cmd_box = (1, body_top + body_h, cols, cmd_h)
        return boxes, cmd_box

    def render_frame(self, cols: int, rows: int) -> bytes:
        if cols < 40 or rows < 14:
            self.boxes = []
            self.toolbar_buttons = []
            self.cmd_box = (0, 0, 0, 0)
            msg = clip_styled(" UWVM TUI: enlarge terminal (min 40x14) or press Ctrl+D ", max(1, cols))
            bot = clip_styled(f"(uwvm-tui) {self.edit_buf}", max(1, cols))
            clr = "\x1b[2J" if (self.resized or len(self.prev_frame) != rows) else ""
            self.prev_frame = []
            self.resized = False
            return f"\x1b[?25l{clr}\x1b[1;1H{msg}\x1b[{max(1, rows)};1H{bot}\x1b[?25h".encode("utf-8")

        next_rows = [""] * rows
        # Row 1: Interactive Toolbar
        self.toolbar_buttons = []
        bar_plain = " UWVM "
        bar_styled = "\x1b[48;5;236;97;1m UWVM \x1b[0m\x1b[48;5;235m"
        col_pos = len(bar_plain) + 1

        def add_btn(label: str, action: str, active: bool = False) -> None:
            nonlocal col_pos, bar_styled
            w_lbl = visible_cells(label)
            start_c = col_pos
            end_c = start_c + w_lbl - 1
            if end_c <= cols:
                self.toolbar_buttons.append((start_c, end_c, action))
            if active:
                bar_styled += f"\x1b[48;5;31;97;1m{label}\x1b[0m\x1b[48;5;235m "
            else:
                bar_styled += f"\x1b[48;5;238;96m{label}\x1b[0m\x1b[48;5;235m "
            col_pos = end_c + 2

        add_btn("[S·Src]", "mode src", self.step_mode == "src")
        add_btn("[W·Wasm]", "mode wasm", self.step_mode == "wasm")
        add_btn("[A·ASM]", "mode asm", self.step_mode == "asm")
        add_btn("[Tri]", "layout tri", self.layout_name == "tri")
        add_btn("[Mem]", "layout memory", self.layout_name == "memory")
        if self.execution == "running":
            add_btn("[⏸Pause]", "pause", True)
        else:
            add_btn("[▶Cont]", "continue")
        add_btn("[⏪Back]", "step-back")
        add_btn("[↷Over]", "next")
        add_btn("[↓Into]", "step")
        add_btn("[↑Out]", "finish")
        add_btn("[⏺Rec]", "record toggle", self.record_status.get("mode", 0) == 1)
        if self.transport.owns_process:
            add_btn("[⟳Run]", "restart")
        next_rows[0] = clip_styled(bar_styled, cols)

        # Row 2: Live Telemetry Bar
        th = self.active_thread()
        rmode = self.record_status.get("mode", 0)
        rec_badge = ""
        if rmode == 1:
            rec_badge = f" \x1b[41;97;1m ⏺ REC {self.record_status.get('instructions', 0)}i \x1b[0m"
        elif rmode in (2, 3, 4):
            rec_badge = f" \x1b[45;97;1m ⏪ REPLAY {self.record_status.get('instructions', 0)}i \x1b[0m"
        if self.execution == "stopped" and th:
            lvl = "ASM TRAP" if th["native_pc"] else ("SOURCE" if th["source_statement"] else "WASM")
            badge = f"\x1b[42;30;1m ● {lvl} \x1b[0m{rec_badge}"
            fn = self.func_name_cache.get((th["module"], th["function"]), f"fn#{th['function']}")
            pc_part = f" · rip=0x{th['native_pc']:x}" if th["native_pc"] else ""
            src_part = f" · {Path(th['source_file']).name}:{th['source_line']}" if th["source_file"] else ""
            status_line = (
                f"{badge} stop=#{self.stop_id} · perm={self.permissions} · T{th['id']}/{len(self.threads)} · "
                f"\x1b[96m{fn}\x1b[0m [{th['module']}:{th['function']} @{th['offset']}]{src_part}{pc_part}"
            )
        else:
            badge = "\x1b[43;30;1m ▶ RUN \x1b[0m" if self.execution == "running" else f"\x1b[41;97;1m ■ {self.execution.upper()} \x1b[0m"
            status_line = f"{badge}{rec_badge} perm={self.permissions} · {clean_line(self.stop_reason_line, 100)}"
        next_rows[1] = clip_styled(status_line, cols)

        # Panes
        self.boxes, cmd_box = self._compute_geometry(cols, rows)
        self.cmd_box = cmd_box
        for idx, (pane, bx, by, bw, bh) in enumerate(self.boxes):
            active = (not self.focus_command) and (idx == self.focused_idx)
            p_lines = self.pane_lines.get(pane, [])
            max_sc = max(0, len(p_lines) - max(1, bh - 2))
            clamped_sc = max(0, min(max_sc, self.pane_scroll.get(pane, 0)))
            self.pane_scroll[pane] = clamped_sc
            self._draw_box(next_rows, pane, bx, by, bw, bh, active, p_lines, clamped_sc)

        # Command transcript box
        cx, cy, cw, ch = cmd_box
        vis_cmd = max(1, ch - 2)
        total_t = len(self.transcript)
        self.log_scroll = max(0, min(max(0, total_t - vis_cmd), self.log_scroll))
        start_t = max(0, total_t - vis_cmd - self.log_scroll)
        self._draw_box(next_rows, "commands", cx, cy, cw, ch, self.focus_command, self.transcript[start_t : start_t + vis_cmd], 0)

        # Bottom prompt row (wide-char / CJK cell-aware!)
        prompt = f"(uwvm:{self.step_mode}) "
        p_cells = visible_cells(prompt)
        avail_in = max(1, cols - p_cells - 1)
        scroll_in = 0
        while scroll_in < self.cursor and visible_cells(self.edit_buf[scroll_in : self.cursor]) >= avail_in:
            scroll_in += 1
        vis_chars: list[str] = []
        used_in = 0
        for ch_c in self.edit_buf[scroll_in:]:
            cw_c = cell_width(ch_c)
            if used_in + cw_c > avail_in:
                break
            vis_chars.append(ch_c)
            used_in += cw_c
        vis_edit = "".join(vis_chars)
        next_rows[rows - 1] = clip_styled(f"\x1b[95;1m{prompt}\x1b[0m{vis_edit}", cols)
        caret_col = min(cols, p_cells + visible_cells(self.edit_buf[scroll_in : self.cursor]) + 1)

        out = ["\x1b[?2026h\x1b[?25l"]
        full = self.resized or len(self.prev_frame) != rows
        if full:
            out.append("\x1b[2J")
        for r in range(rows):
            if full or self.prev_frame[r] != next_rows[r]:
                out.append(f"\x1b[{r + 1};1H{next_rows[r]}")
        self.prev_frame = next_rows
        self.resized = False
        out.append(f"\x1b[{rows};{caret_col}H\x1b[?25h\x1b[?2026l")
        return "".join(out).encode("utf-8")

    @staticmethod
    def _draw_box(
        canvas: list[str],
        title: str,
        x: int,
        y: int,
        w: int,
        h: int,
        active: bool,
        lines: list[str],
        scroll: int,
    ) -> None:
        if w < 6 or h < 2:
            return
        bcol = "\x1b[95m" if active else "\x1b[90m"
        star = " *" if active else ""
        hdr_label = f" [{title}{star}] "
        if len(hdr_label) > w - 2:
            hdr_label = hdr_label[: max(0, w - 2)]
        fill_len = max(0, w - 2 - len(hdr_label))
        top_str = f"{bcol}╭{hdr_label}{'─' * fill_len}╮\x1b[0m"
        bot_str = f"{bcol}╰{'─' * max(0, w - 2)}╯\x1b[0m"

        def put_slice(row_idx: int, segment: str) -> None:
            if not (0 <= row_idx < len(canvas)):
                return
            if x == 1 and w >= visible_cells(canvas[row_idx]):
                canvas[row_idx] = segment
            else:
                # Position segment at column x via cursor escape
                canvas[row_idx] = f"{canvas[row_idx]}\x1b[{row_idx + 1};{x}H{segment}"

        put_slice(y - 1, top_str)
        inner_w = max(1, w - 4)
        body_rows = max(0, h - 2)
        for i in range(body_rows):
            src_idx = scroll + i
            content = lines[src_idx] if src_idx < len(lines) else ""
            clipped = clip_styled(content, inner_w)
            put_slice(y + i, f"{bcol}│\x1b[0m {clipped} {bcol}│\x1b[0m")
        if h >= 2:
            put_slice(y + h - 2, bot_str)

    def handle_mouse(self, btn: int, col: int, row: int, released: bool) -> None:
        if row == 1 and not released and (btn & 3) == 0 and (btn & 96) == 0:
            for c0, c1, action in self.toolbar_buttons:
                if c0 <= col <= c1:
                    self.execute_user_command(action)
                    return

        cx, cy, cw, ch = self.cmd_box
        if cw > 0 and cx <= col < cx + cw and cy <= row < cy + ch:
            if (btn & 64) != 0:
                down = (btn & 1) != 0
                self.focus_command = True
                max_log = max(0, len(self.transcript) - max(1, ch - 2))
                self.log_scroll = max(0, min(max_log, self.log_scroll + (-3 if down else 3)))
                return
            if not released and (btn & 3) == 0:
                self.focus_command = True
            return

        for idx, (pane, bx, by, bw, bh) in enumerate(self.boxes):
            if bx <= col < bx + bw and by <= row < by + bh:
                if (btn & 64) != 0:  # Wheel scroll!
                    down = (btn & 1) != 0
                    self.focused_idx = idx
                    self.focus_command = False
                    max_s = max(0, len(self.pane_lines.get(pane, [])) - max(1, bh - 2))
                    self.pane_scroll[pane] = max(0, min(max_s, self.pane_scroll.get(pane, 0) + (3 if down else -3)))
                    return
                if released or (btn & 3) != 0:
                    return
                self.focused_idx = idx
                self.focus_command = False
                line_idx = self.pane_scroll.get(pane, 0) + (row - by - 1)
                # Left gutter click in src / wasm / asm toggles breakpoint!
                if pane in ("src", "wasm", "asm") and row > by and row < by + bh - 1 and col <= bx + 6:
                    meta = self.src_rows_meta if pane == "src" else (self.wasm_rows_meta if pane == "wasm" else self.asm_rows_meta)
                    if 0 <= line_idx < len(meta):
                        self._toggle_pane_breakpoint(pane, meta[line_idx])
                    return
                # Memory byte click decodes bytes!
                if pane == "memory" and line_idx >= 1 and self.mem_bytes:
                    rel_col = col - bx - 15
                    if 0 <= rel_col < 48:
                        byte_in_row = rel_col // 3
                        off_idx = (line_idx - (2 if self.mem_sel_start is not None else 1)) * 16 + byte_in_row
                        if 0 <= off_idx < len(self.mem_bytes):
                            self.mem_sel_start = off_idx
                            self.mem_sel_end = min(len(self.mem_bytes) - 1, off_idx + 3)
                            self.refresh_all_panes()
                return

    def _complete_tab(self) -> None:
        prefix = self.edit_buf[: self.cursor]
        matches = [c for c in ALL_COMMANDS if c.startswith(prefix)]
        if len(matches) == 1:
            self.edit_buf = matches[0] + (" " if not matches[0].endswith(" ") else "")
            self.cursor = len(self.edit_buf)
        elif len(matches) > 1:
            common = os.path.commonprefix(matches)
            if len(common) > len(prefix):
                self.edit_buf = common + self.edit_buf[self.cursor :]
                self.cursor = len(common)
            else:
                self.log("Completions: " + "  ".join(matches[:12]))

    def run_interactive(self) -> int:
        fd = sys.stdin.fileno()
        if not os.isatty(fd):
            raise RuntimeError("TUI requires an interactive TTY")
        old_tty = termios.tcgetattr(fd)

        def get_size() -> tuple[int, int]:
            try:
                h, w, _, _ = struct.unpack("HHHH", fcntl.ioctl(sys.stdout.fileno(), termios.TIOCGWINSZ, b"\x00" * 8))
                return (w or 80, h or 24)
            except OSError:
                return (80, 24)

        winch_flag = [False]
        prev_winch = signal.getsignal(signal.SIGWINCH)

        def on_winch(_sig: int, _frm: Any) -> None:
            winch_flag[0] = True

        signal.signal(signal.SIGWINCH, on_winch)
        try:
            tty.setraw(fd)
            os.write(sys.stdout.fileno(), b"\x1b[?1049h\x1b[2J\x1b[H\x1b[?1000h\x1b[?1006h")
            self.bootstrap_session()
            cols, rows = get_size()
            os.write(sys.stdout.fileno(), self.render_frame(cols, rows))

            sel = selectors.DefaultSelector()
            sel.register(fd, selectors.EVENT_READ)
            in_buf = bytearray()

            while self.running_tui:
                events = sel.select(timeout=0.08)
                dirty = False
                if winch_flag[0]:
                    winch_flag[0] = False
                    self.resized = True
                    dirty = True
                if self.transport.drain_guest_io():
                    self.pane_lines["io"] = list(self.transport.io_records)
                    dirty = True
                if self.execution == "running":
                    st_poll = self.transport.request("status", timeout=0.5)
                    self._parse_status(st_poll)
                    if self.execution != "running":
                        if self.stop_reason_line:
                            self.log(self.stop_reason_line)
                        self.refresh_all_panes()
                        dirty = True

                if events:
                    chunk = os.read(fd, 1024)
                    if not chunk:
                        break
                    in_buf.extend(chunk)
                    dirty = True

                while in_buf and self.running_tui:
                    b0 = in_buf[0]
                    if b0 == 0x1B:  # ESC / CSI / SS3
                        if len(in_buf) == 1:
                            if not events:
                                del in_buf[:1]
                                self.focus_command = False
                                dirty = True
                            break
                        if in_buf[1] in (ord("["), ord("O")):
                            m_end = -1
                            aborted = False
                            for k in range(2, len(in_buf)):
                                bk = in_buf[k]
                                if 0x40 <= bk <= 0x7E:
                                    m_end = k
                                    break
                                if bk < 0x20 or bk > 0x7E:
                                    del in_buf[:k]
                                    aborted = True
                                    break
                            if aborted:
                                continue
                            if m_end == -1:
                                if len(in_buf) > 64 or not events:
                                    del in_buf[:]
                                break
                            seq = bytes(in_buf[: m_end + 1]).decode("latin1")
                            del in_buf[: m_end + 1]
                            self._handle_escape(seq)
                            continue
                        if in_buf[1] in (ord("b"), ord("f")):
                            del in_buf[:2]
                            continue
                        del in_buf[:1]
                        continue

                    del in_buf[:1]
                    if b0 in (13, 10):  # Enter
                        submitted = self.edit_buf
                        self.edit_buf = ""
                        self.cursor = 0
                        self.execute_user_command(submitted)
                    elif b0 == 3:  # Ctrl+C
                        if self.edit_buf:
                            self.edit_buf = ""
                            self.cursor = 0
                        elif self.execution == "running":
                            r = self.transport.request("pause")
                            self._parse_status(r)
                            self.refresh_all_panes()
                    elif b0 == 4:  # Ctrl+D
                        if not self.edit_buf:
                            self.execute_user_command("quit")
                    elif b0 == 9:  # Tab
                        self._complete_tab()
                    elif b0 == 12:  # Ctrl+L
                        self.resized = True
                    elif b0 == 1:  # Ctrl+A
                        self.cursor = 0
                    elif b0 == 5:  # Ctrl+E
                        self.cursor = len(self.edit_buf)
                    elif b0 == 21:  # Ctrl+U (kill to start, or clear whole line if already at start)
                        self.edit_buf = "" if self.cursor == 0 else self.edit_buf[self.cursor :]
                        self.cursor = 0
                    elif b0 == 11:  # Ctrl+K
                        self.edit_buf = self.edit_buf[: self.cursor]
                    elif b0 in (127, 8):  # Backspace
                        if self.cursor > 0:
                            self.edit_buf = self.edit_buf[: self.cursor - 1] + self.edit_buf[self.cursor :]
                            self.cursor -= 1
                    elif b0 == 24:  # Ctrl+X chord
                        if in_buf:
                            nxt = in_buf.pop(0)
                            if nxt in (ord("o"), ord("O")):
                                self.focused_idx = (self.focused_idx + 1) % max(1, len(self.panes))
                                self.focus_command = False
                            elif nxt in (ord("a"), ord("A"), 1):
                                self.execute_user_command("quit")
                    elif b0 >= 32:
                        # Decode UTF-8 sequence if multi-byte (wait if split across read chunks)
                        need = 3 if b0 >= 0xF0 else (2 if b0 >= 0xE0 else (1 if b0 >= 0xC0 else 0))
                        if need > 0 and len(in_buf) < need and events:
                            in_buf.insert(0, b0)
                            break
                        raw_ch = bytearray([b0])
                        while need > 0 and in_buf and (in_buf[0] & 0xC0) == 0x80:
                            raw_ch.append(in_buf.pop(0))
                            need -= 1
                        ch = raw_ch.decode("utf-8", "replace")
                        self.edit_buf = self.edit_buf[: self.cursor] + ch + self.edit_buf[self.cursor :]
                        self.cursor += len(ch)

                if dirty and self.running_tui:
                    cols, rows = get_size()
                    os.write(sys.stdout.fileno(), self.render_frame(cols, rows))
            sel.close()
            return 0
        finally:
            signal.signal(signal.SIGWINCH, prev_winch)
            try:
                os.write(sys.stdout.fileno(), b"\x1b[?1006l\x1b[?1000l\x1b[?25h\x1b[0m\x1b[?1049l")
            except OSError:
                pass
            try:
                termios.tcsetattr(fd, termios.TCSADRAIN, old_tty)
            except termios.error:
                pass

    def _handle_escape(self, seq: str) -> None:
        if seq.startswith("\x1b[<") and seq[-1] in ("M", "m"):
            parts = seq[3:-1].split(";")
            if len(parts) == 3 and all(p.isdigit() for p in parts):
                self.handle_mouse(int(parts[0]), int(parts[1]), int(parts[2]), seq[-1] == "m")
            return
        body = seq[2:]
        if body == "A":  # Up history
            if self.history and self.hist_idx > 0:
                if self.hist_idx == len(self.history):
                    self.draft = self.edit_buf
                self.hist_idx -= 1
                self.edit_buf = self.history[self.hist_idx]
                self.cursor = len(self.edit_buf)
        elif body == "B":  # Down history
            if self.hist_idx < len(self.history):
                self.hist_idx += 1
                self.edit_buf = self.draft if self.hist_idx == len(self.history) else self.history[self.hist_idx]
                self.cursor = len(self.edit_buf)
        elif body == "C":
            self.cursor = min(len(self.edit_buf), self.cursor + 1)
        elif body == "D":
            self.cursor = max(0, self.cursor - 1)
        elif body in ("H", "1~", "7~"):
            self.cursor = 0
        elif body in ("F", "4~", "8~"):
            self.cursor = len(self.edit_buf)
        elif body == "3~":
            if self.cursor < len(self.edit_buf):
                self.edit_buf = self.edit_buf[: self.cursor] + self.edit_buf[self.cursor + 1 :]
        elif body == "Z":  # Shift+Tab cycles focus
            self.focused_idx = (self.focused_idx + 1) % max(1, len(self.panes))
            self.focus_command = False
        elif body in ("5~", "6~"):  # PgUp / PgDn
            if self.focus_command:
                delta_log = -6 if body == "6~" else 6
                max_log = max(0, len(self.transcript) - 3)
                self.log_scroll = max(0, min(max_log, self.log_scroll + delta_log))
            else:
                pane = self.panes[self.focused_idx] if self.panes else "src"
                delta = 6 if body == "6~" else -6
                max_s = max(0, len(self.pane_lines.get(pane, [])) - 2)
                self.pane_scroll[pane] = max(0, min(max_s, self.pane_scroll.get(pane, 0) + delta))
        elif body == "15~":  # F5 Continue
            self.execute_user_command("continue")
        elif body == "20~":  # F9 Toggle Breakpoint
            self.execute_user_command("toggle-bp")
        elif body == "21~":  # F10 Step Over
            self.execute_user_command("next")
        elif body == "23~":  # F11 Step Into
            self.execute_user_command("step")
        elif body in ("23;2~", "24~", "1;2S"):  # Shift+F11 / F12 Step Out
            self.execute_user_command("finish")


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--uwvm", type=Path, help="UWVM binary to launch directly over authenticated SOCK_SEQPACKET")
    group.add_argument("--socket-dir", type=Path, help="existing secure_server.py owner-only broker directory")
    parser.add_argument("--wasi-preset", choices=sorted(WASI_PRESETS), help="optional WASIp1 capability preset for direct launch")
    parser.add_argument("--wasi-dir", dest="wasi_dirs", action="append", default=[], help="optional host[::guest] preopen mount for direct launch")
    parser.add_argument("--source-dir", type=Path, help="optional directory to search for DWARF source files")
    parser.add_argument("--no-auto-start", action="store_true", help="remain at prepared pre-entry state until explicit start")
    parser.add_argument("--startup-timeout", type=float, default=30.0)
    parser.add_argument("vm_args", nargs=argparse.REMAINDER, help="VM arguments and .wasm path (after --)")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_arg_parser().parse_args(argv)
    transport = DebuggerTransport(
        uwvm=args.uwvm,
        vm_args=args.vm_args,
        socket_dir=args.socket_dir,
        wasi_preset=args.wasi_preset,
        wasi_dirs=args.wasi_dirs,
        startup_timeout=args.startup_timeout,
    )
    try:
        transport.start()
        app = TuiDebuggerApp(transport, source_dir=args.source_dir, auto_start=not args.no_auto_start)
        return app.run_interactive()
    except KeyboardInterrupt:
        return 130
    except (OSError, RuntimeError) as exc:
        print(f"uwvm-tui: {exc}", file=sys.stderr)
        return 1
    finally:
        transport.close()


if __name__ == "__main__":
    raise SystemExit(main())
