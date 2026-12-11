"""Run the current SDK v2 guest and CLI regressions on a source-built Linux VM."""
import argparse
from pathlib import Path
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vm", required=True, type=Path)
    parser.add_argument("--sdk-root", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--guest-cc", required=True)
    parser.add_argument("--wasm-ld", required=True, type=Path)
    parser.add_argument("--wat2wasm", required=True)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[3]
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    vm = args.vm.resolve(strict=True)
    guest = out / "sdk-v2-abi.wasm"
    include = args.sdk_root.resolve(strict=True) / "include/u2rosv2/universal/c"
    subprocess.run([args.guest_cc, "--target=wasm32-unknown-unknown", "-fuse-ld=" + str(args.wasm_ld.absolute()),
                    "-Oz", "-ffreestanding", "-nostdlib", "-Wl,--no-entry", "-Wl,--export=_start",
                    "-I", include, root / "test/0084.ros-runtime/sdk_v2_abi.c", "-o", guest], check=True)
    for engine in ("int", "aot"):
        command = [vm, "--runtime-" + engine, "--debug-fault-action", "exit", "-Wname", "main"]
        if engine == "aot":
            command += ["--runtime-llvm-jit-cache-path", "disable", "--runtime-compile-threads", "0"]
        bound = ["--ros-scene-create", "robot", "--ros-scene-bind", "robot", "main"]
        interface = [*bound, "--ros-scene-interface", "robot", "abi"]
        for name, policy, value, expected, diagnostic in (
            ("unbound", [], "2", 127, b"ROS scene interface is hidden"),
            ("bound", bound, "2", 0, b""),
            ("allowed", [*interface, "allow"], "2", 0, b""),
            ("denied", [*interface, "deny"], "13", 0, b""),
            ("wrong-version", [*interface, "allow"], "3", 120, b"[crash] unreachable"),
        ):
            result = subprocess.run([*command, *policy, "-Wstart", "0", value, "--run", guest],
                                    capture_output=True, timeout=45)
            (out / f"sdk-v2-{engine}-{name}.stderr").write_bytes(result.stderr)
            if result.returncode != expected or diagnostic not in result.stderr:
                raise RuntimeError(f"SDK v2 ABI on {engine} ({name}): exit {result.returncode}, {result.stderr!r}")
        tests = root / "test"
        for script, flags in (
            (tests / "0017.runtime/run_launch_configuration_edges.py", ["--vm", vm, "--fd-tests"]),
            (tests / "0017.runtime/run_module_memory_pages.py", ["--vm", vm, "--wat2wasm", args.wat2wasm]),
            (tests / "0073.ros-tests/support/source/ros/regression.py",
             ["--uwvm", vm, "--wat2wasm", args.wat2wasm, "--expect-native-preload-disabled"]),
        ):
            subprocess.run([sys.executable, "-B", script, *flags, "--engine", engine,
                            "--out", out / f"{script.stem}-{engine}"], check=True)


if __name__ == "__main__":
    main()
