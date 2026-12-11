"use strict";

// One-click Wasm Quick Debug & Integrated Terminal TUI launcher for VS Code.
// Spawns an authenticated secure_server.py broker using a private runtime socket
// directory and attaches uwvm-llvm-full automatically without manual CLI setup.
const path = require("path");
const fs = require("fs");
const os = require("os");
const {spawn} = require("child_process");

function register(vscode, context, sessions) {
  if (!vscode.window || typeof vscode.window.createWebviewPanel !== "function") return;
  const managedBrokers = new Map();
  const add = d => context.subscriptions.push(d);

  function findUwvmBinary() {
    const repoRoot = path.resolve(context.extensionPath, "../..");
    const candidates = [
      process.env.UWVM_BINARY,
      path.join(repoRoot, ".tmp/debugger-ux-20261201/build/uwvm2-ros"),
      path.join(repoRoot, "build/uwvm2-ros"),
      "/usr/local/bin/uwvm2-ros",
      "/usr/bin/uwvm2-ros"
    ].filter(Boolean);
    for (const c of candidates) {
      try { if (fs.statSync(c).isFile()) return c; } catch (_) {}
    }
    return undefined;
  }

  async function pickWasmFile() {
    const uris = await vscode.window.showOpenDialog({
      canSelectMany: false,
      openLabel: "Debug Wasm",
      filters: {"WebAssembly Binary": ["wasm"], "All Files": ["*"]}
    });
    return uris && uris[0] ? uris[0].fsPath : undefined;
  }

  add(vscode.commands.registerCommand("uwvm.launchWasm", async (inputPath) => {
    const wasmPath = typeof inputPath === "string" && inputPath ? inputPath : await pickWasmFile();
    if (!wasmPath) return;
    let uwvmBin = findUwvmBinary();
    if (!uwvmBin) {
      const picked = await vscode.window.showOpenDialog({canSelectMany: false, openLabel: "Select uwvm2-ros Binary"});
      if (!picked || !picked[0]) return;
      uwvmBin = picked[0].fsPath;
    }
    const stdIfaces = [
      "args_get", "args_sizes_get", "environ_get", "environ_sizes_get",
      "clock_res_get", "clock_time_get", "fd_close", "fd_fdstat_get",
      "fd_prestat_get", "fd_prestat_dir_name", "fd_read", "fd_readdir",
      "fd_seek", "fd_tell", "fd_write", "path_open", "path_filestat_get", "random_get", "proc_exit"
    ].flatMap(fn => ["--wasip1-global-interface", fn, "allow"]);
    const stdGrants = [
      "args", "environ", "stdin.read", "stdout.write", "stderr.write",
      "stdio.metadata", "monotonic-clock", "realtime-clock", "random", "proc-exit"
    ].flatMap(g => ["--wasip1-global-grant", g]);
    const basePolicy = ["--wasip1-global-enable"];
    const preset = await vscode.window.showQuickPick([
      {label: "Standard WASIp1 (stdio + args + env + clock + random)", preset: "standard", args: [...basePolicy, ...stdIfaces, ...stdGrants]},
      {label: "Full WASIp1 + Wasm Directory Preopen (/sandbox)", preset: "dir", args: [...basePolicy, ...stdIfaces, ...stdGrants, "--wasip1-global-mount-dir", "/sandbox", path.dirname(wasmPath), "--wasip1-global-mount-dir-rights", "/sandbox", "268435455", "268435455"]},
      {label: "Zero-Host Minimal Sandbox", preset: "minimal", args: [...basePolicy, "--wasip1-global-interface", "fd_write", "allow", "--wasip1-global-interface", "proc_exit", "allow", "--wasip1-global-grant", "stdout.write", "--wasip1-global-grant", "proc-exit"]}
    ], {title: "UWVM Quick Debug · Host Capabilities", placeHolder: "Choose WASI capability policy for this session"});
    if (!preset) return;

    const baseTmp = fs.existsSync(path.resolve(context.extensionPath, "../../.tmp"))
      ? path.resolve(context.extensionPath, "../../.tmp")
      : os.tmpdir();
    const socketDir = fs.mkdtempSync(path.join(baseTmp, "uwvm-vscode-dbg-"));
    fs.chmodSync(socketDir, 0o700);

    const python = process.platform === "win32" ? "python" : "python3";
    const serverScript = path.join(context.extensionPath, "secure_server.py");
    const isRos = path.basename(uwvmBin).includes("ros");
    const jitFlags = isRos
      ? ["-Rdbg", "-Raot", "-Rct", "0", "-Rllvm-cache-path", "disable"]
      : ["-Rdbg", "-Rcc", "jit", "-Rcm", "full", "-Rct", "0", "-Rllvm-cache-path", "disable"];
    const child = spawn(python, [
      serverScript, "serve", "--uwvm", uwvmBin, "--socket-dir", socketDir, "--",
      ...jitFlags, ...preset.args, "--run", wasmPath
    ], {stdio: ["ignore", "pipe", "pipe"]});

    const cleanupFailedStart = () => {
      try { child.kill("SIGTERM"); } catch (_) {}
      setTimeout(() => { try { fs.rmSync(socketDir, {recursive: true, force: true}); } catch (_) {} }, 300);
    };
    try {
      await new Promise((resolve, reject) => {
        let stderr = "";
        const timer = setTimeout(() => reject(new Error("Timed out waiting for UWVM debug broker.")), 8000);
        child.stdout.on("data", chunk => {
          if (String(chunk).includes("debug server:")) { clearTimeout(timer); resolve(); }
        });
        child.stderr.on("data", chunk => { stderr += String(chunk); });
        child.on("exit", code => {
          clearTimeout(timer);
          reject(new Error("UWVM broker exited early (code " + code + "): " + stderr.trim()));
        });
      });
    } catch (err) {
      cleanupFailedStart();
      throw err;
    }

    const started = await vscode.debug.startDebugging(undefined, {
      type: "uwvm-llvm-full",
      request: "attach",
      name: "UWVM: " + path.basename(wasmPath),
      socketDir,
      pythonPath: python,
      debugPermissions: "full",
      stepLevel: "source"
    });
    if (!started) {
      cleanupFailedStart();
      throw new Error("VS Code did not start the UWVM attach session.");
    }
    managedBrokers.set(socketDir, child);
  }));

  add(vscode.commands.registerCommand("uwvm.openTerminalTui", async () => {
    if (!vscode.window.createTerminal) throw new Error("Integrated terminal is unavailable in this host.");
    const active = vscode.debug.activeDebugSession;
    const python = process.platform === "win32" ? "python" : "python3";
    const tuiScript = path.join(context.extensionPath, "tui_client.py");
    if (active && active.type === "uwvm-llvm-full" && sessions.get(active.id) === active && active.configuration?.socketDir) {
      const term = vscode.window.createTerminal({name: "UWVM TUI · " + active.name});
      term.show();
      term.sendText(`${JSON.stringify(python)} ${JSON.stringify(tuiScript)} --socket-dir ${JSON.stringify(active.configuration.socketDir)}`);
      return;
    }
    const wasmPath = await pickWasmFile();
    if (!wasmPath) return;
    const uwvmBin = findUwvmBinary() || "uwvm2-ros";
    const term = vscode.window.createTerminal({name: "UWVM TUI · " + path.basename(wasmPath)});
    term.show();
    term.sendText(`${JSON.stringify(python)} ${JSON.stringify(tuiScript)} --uwvm ${JSON.stringify(uwvmBin)} --wasi-preset standard -- --run ${JSON.stringify(wasmPath)}`);
  }));

  add(vscode.debug.onDidTerminateDebugSession(session => {
    const dir = session?.configuration?.socketDir;
    const child = dir && managedBrokers.get(dir);
    if (child) {
      managedBrokers.delete(dir);
      try { child.kill("SIGTERM"); } catch (_) {}
      setTimeout(() => { try { fs.rmSync(dir, {recursive: true, force: true}); } catch (_) {} }, 500);
    }
  }));
  add({dispose() {
    for (const [dir, child] of managedBrokers) {
      try { child.kill("SIGTERM"); } catch (_) {}
      try { fs.rmSync(dir, {recursive: true, force: true}); } catch (_) {}
    }
    managedBrokers.clear();
  }});
}

module.exports = {register};
