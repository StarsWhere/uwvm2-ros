#!/usr/bin/env python3
"""Exercise launch admission, initializer limits, and guest faults through the CLI.

Check each refusal's status and diagnostic. The optional inherited-FD probes
require a Linux LLVM-full product.
"""
import argparse
import hashlib
import json
from pathlib import Path
import resource
import shlex
import signal
import socket
import subprocess


def u(value):
    result = bytearray()
    while True:
        byte = value & 127
        value >>= 7
        result.append(byte | (128 if value else 0))
        if not value:
            return bytes(result)


def section(number, data):
    return bytes([number]) + u(len(data)) + data


def module(memories=1, code=b"", wide=False, minimum=1, maximum=8, params=b""):
    body = b"\0" + code + b"\x0b"
    wasm = b"\0asm\x01\0\0\0" + section(1, b"\x01\x60" + u(len(params)) + params + b"\0")
    wasm += section(3, b"\x01\0")
    if memories:
        wasm += section(5, u(memories) + (u(5 if wide else 1) + u(minimum) + u(maximum)) * memories)
    return wasm + section(7, b"\x01\x06_start\0\0") + section(10, b"\x01" + u(len(body)) + body)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vm", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--engine", choices=("int", "aot"), required=True)
    parser.add_argument("--runner", default="", help="e.g. 'qemu-aarch64 -L SYSROOT -cpu max'")
    parser.add_argument("--fd-tests", action="store_true")
    args = parser.parse_args()
    args.vm = args.vm.resolve()
    args.out = args.out.resolve()
    args.out.mkdir(parents=True, exist_ok=False)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    fixtures = {
        "ok": module(), "none": module(0), "multi": module(2), "mem64": module(wide=True),
        # Require memory.size == 0 and memory.grow(1) == -1 under a 0:0 policy.
        "zero": module(minimum=0, code=b"\x3f\0\x04\x40\0\x0b\x41\x01\x40\0\x41\x7f\x47\x04\x40\0\x0b"),
        "argument": module(params=b"\x7f", code=b"\x20\0\x41\x2a\x47\x04\x40\0\x0b"),
        "last-byte": module(code=b"\x41\xff\xff\x03\x2d\0\0\x1a"),
        "unaligned": module(code=b"\x41\x01\x28\0\0\x1a"),
        "oob-byte": module(code=b"\x41\x80\x80\x04\x2d\0\0\x1a"),
        "grow-fail": module(maximum=1, code=b"\x41\x01\x40\0\x41\x7f\x47\x04\x40\0\x0b"),
    }
    for name, data in fixtures.items():
        (args.out / (name + ".wasm")).write_bytes(data)
    base = shlex.split(args.runner) + [str(args.vm), "--runtime-" + args.engine,
        "--wasm-policy-global", "parser.multi-memory", "on", "--wasm-policy-global", "parser.memory64", "on",
        "--wasip1-single-create", "main", "--wasip1-single-enable", "main"]
    if args.engine == "aot":
        base += ["--runtime-llvm-jit-cache-path", "disable", "--runtime-compile-threads", "0"]
    rows = []

    def run(name, fixture="ok", flags=(), expected=0, diagnostic="", entry=True, fd=None, native_crash=False):
        naming = [] if "-Wname" in flags else ["--wasm-set-main-module-name", "main"]
        command = base + naming + list(flags) + (["-Wstart", "0"] if entry else [])
        command += ["--run", str(args.out / (fixture + ".wasm"))]
        result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                timeout=90, pass_fds=() if fd is None else (fd,))
        output = result.stderr.decode("utf-8", "replace")
        exit_ok = result.returncode == expected
        if native_crash:
            exit_ok = result.returncode in (-signal.SIGILL, -signal.SIGTRAP, -signal.SIGABRT)
        passed = exit_ok and diagnostic.lower() in output.lower()
        if expected in (120, 121, 122, 123):
            category={120:"unreachable",121:"execution",122:"memory-protection",123:"runtime-internal"}[expected]
            passed = passed and f"uwvm: [crash] {category}\n" in output and f"\n  Exit status: {expected}\n" in output and '\"schema\"' not in output
        for stream, data in (("stdout", result.stdout), ("stderr", result.stderr)):
            (args.out / (name + "." + stream)).write_bytes(data)
        rows.append(dict(name=name, command=command, exit=result.returncode, expected="crash signal" if native_crash else expected,
                         diagnostic=diagnostic, passed=passed, fixture_sha256=hashlib.sha256(fixtures[fixture]).hexdigest()))

    run("control")
    for option in ("-Wmemlim", "--wasm-set-memory-limit"):
        suffix = "short" if option == "-Wmemlim" else "long"
        run("unknown-module-" + suffix, flags=[option, "missing", "0", "1", "1"], expected=126, diagnostic="Unknown Wasm policy module: missing")
        for index in ("all", "0"):
            run("excessive-min-" + index + "-" + suffix, flags=[option, "main", index, "100000", "100000"],
                expected=127, diagnostic="linear memory exceeds the configured byte budget")
        run("memory-index-" + suffix, fixture="multi", flags=[option, "main", "5", "1", "1"], expected=126, diagnostic="Unknown local memory definition: main [5]")
        run("no-memory-all-" + suffix, fixture="none", flags=[option, "main", "all", "1", "1"], expected=126, diagnostic="module defines none")
        run("no-memory-0-" + suffix, fixture="none", flags=[option, "main", "0", "1", "1"], expected=126, diagnostic="Unknown local memory definition: main [0]")
        run("valid-memory-index-" + suffix, fixture="multi", flags=[option, "main", "1", "1", "1"])
        run("max-is-cap-" + suffix, flags=[option, "main", "all", "1", "4294967295"])
    run("renamed-module", flags=["-Wname", "renamed", "-Wmemlim", "main", "all", "1", "1"], expected=126, diagnostic="Unknown Wasm policy module: main")
    run("quota-runtime_modules", flags=["--wasm-process-initializer-limit", "runtime_modules", "0"],
        expected=126, diagnostic="requested module graph exceeds the process runtime_modules limit")
    for quota in ("local_defined_memories", "local_defined_functions", "local_defined_codes"):
        run("quota-" + quota, flags=["--wasm-process-initializer-limit", quota, "0"], expected=126, diagnostic="reserve limit exceeded")
    run("zero-unused-quota", fixture="none", flags=["--wasm-policy-single", "main", "init.local-defined-memories", "0"])
    # The preloaded peer defines one memory. The two-memory main needs its single override.
    group = ["--wasm-preload-library", str(args.out / "ok.wasm"), "peer",
             "--wasm-policy-global", "init.local-defined-memories", "0",
             "--wasm-policy-group", "workers", "init.local-defined-memories", "1",
             "--wasm-policy-group-add-module", "workers", "peer"]
    single = ["--wasm-policy-single", "main", "init.local-defined-memories", "2"]
    run("group-single", fixture="multi", flags=group + single)
    run("single-before-group", fixture="multi", flags=single + group)
    run("group-limit", fixture="multi", flags=group + ["--wasm-policy-group-add-module", "workers", "main"],
        expected=126, diagnostic="reserve limit exceeded")
    run("process-ceiling", fixture="multi", flags=group + single +
        ["--wasm-process-initializer-limit", "local_defined_memories", "1"],
        expected=126, diagnostic="reserve limit exceeded")
    run("zero-memory-min", fixture="zero", flags=["-Wmemlim", "main", "all", "0", "0"])
    run("maximum-below-declared-min", flags=["-Wmemlim", "main", "all", "0", "0"],
        expected=127, diagnostic="configured maximum is below the declared minimum")
    run("minimum-above-declared-max", flags=["-Wmemlim", "main", "0", "9", "9"],
        expected=127, diagnostic="configured minimum exceeds the declared maximum")
    # A small explicit budget tests memory64 admission on either host word size.
    run("memory64-min", fixture="mem64", flags=["--wasm-set-resource-limit", "initializer", "allocation-bytes", "65536",
        "-Wmemlim", "main", "all", "2", "2"], expected=127, diagnostic="linear memory exceeds the configured byte budget")
    image = args.vm.read_bytes()
    if image[:4] == b"\x7fELF":
        pages = "16777217" if image[4] == 2 else "4097"
        run("memory64-large-min", fixture="mem64", flags=["--wasm-set-resource-limit", "initializer", "allocation-bytes", "65536",
            "-Wmemlim", "main", "all", pages, pages], expected=127, diagnostic="linear memory exceeds the configured byte budget")
    for option in ("-Wstart", "--wasm-set-start-func"):
        suffix = "short" if option == "-Wstart" else "long"
        for index in ("1", "4294967295"):
            run("entry-index-" + index + "-" + suffix, flags=[option, index], entry=False, expected=126, diagnostic="--wasm-set-start-func")
        run("entry-arity-" + suffix, flags=[option, "0", "i32", "42"], entry=False, expected=126, diagnostic="argument count mismatch")
        run("entry-bad-argument-" + suffix, fixture="argument", flags=[option, "0", "bogus"], entry=False, expected=126, diagnostic="--wasm-set-start-func")
        run("entry-good-argument-" + suffix, fixture="argument", flags=[option, "0", "42"], entry=False)
    for fixture in ("last-byte", "unaligned", "grow-fail"):
        run("semantics-" + fixture, fixture=fixture)
    run("semantics-oob-byte", fixture="oob-byte", flags=["--debug-fault-action", "exit"],
        expected=121, diagnostic="memory access out of bounds")
    run("semantics-oob-default-crash", fixture="oob-byte", native_crash=True,
        expected=121, diagnostic="memory access out of bounds")
    run("strict-limit-failure", fixture="grow-fail", flags=["-Wmemstrict"])
    if args.fd_tests:
        for endpoint in ("--diagnostic-control-fd", "--debug-jit-control-fd"):
            for permission in ("none", "limited", "read-only", "full"):
                host, vm = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
                with host, vm:
                    diagnostic = ""
                    if args.engine == "int" and endpoint == "--debug-jit-control-fd":
                        diagnostic = "requires supported Linux or macOS, native threads, and LLVM JIT full run mode"
                    elif permission == "none":
                        diagnostic = "denies all"
                    elif args.engine == "int":
                        diagnostic = "diagnostics require enabled debugger permissions, LLVM full"
                    run(endpoint[2:] + "-" + permission,
                        flags=["--debug-permissions", permission, endpoint, str(vm.fileno())], fd=vm.fileno(),
                        expected=126 if diagnostic else 0, diagnostic=diagnostic)
    report = dict(binary=str(args.vm), binary_sha256=hashlib.sha256(image).hexdigest(),
                  passed=sum(row["passed"] for row in rows), total=len(rows), cases=rows)
    (args.out / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps({key: report[key] for key in ("passed", "total", "binary_sha256")}))
    for row in rows:
        if not row["passed"]:
            print("FAIL", row["name"], "exit", row["exit"], "expected", row["expected"])
    return 0 if report["passed"] == report["total"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
