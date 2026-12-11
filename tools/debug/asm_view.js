"use strict";

// Dedicated UWVM JIT Assembly panel. Displays full function-scoped machine
// disassembly (both live captured native stops and cooperative previews),
// inline Wasm/Source safepoint context, 1-click ASM breakpoints, and capture.
const path = require("path");
const fs = require("fs");
const crypto = require("crypto");

function register(vscode, context, sessions) {
  if (!vscode.window || typeof vscode.window.createWebviewPanel !== "function") return undefined;
  const history = require("./navigation_history").get(sessions);
  const panels = new Set();
  const add = d => context.subscriptions.push(d);

  const activeSession = () => {
    const s = vscode.debug.activeDebugSession;
    return s && s.type === "uwvm-llvm-full" && sessions.get(s.id) === s ? s : undefined;
  };

  function post(m, message) {
    if (m.ready && !m.disposed) void m.panel.webview.postMessage({...message, revision: m.revision});
  }

  async function refresh(m) {
    if (m.disposed || !m.ready) return;
    if (m.busy) { m.refreshAgain = true; return; }
    m.busy = true;
    const stamp = ++m.revision;
    try {
      const session = m.session && sessions.get(m.session.id) === m.session ? m.session : activeSession();
      if (!session) {
        post(m, {action: "document", available: false, reason: "No active UWVM debug session."});
        return;
      }
      m.session = session;
      const permReply = await session.customRequest("uwvm/permissions", {});
      if (m.disposed || m.revision !== stamp) return;
      const permission = permReply?.permissions || "none";
      if (!["full", "read-only"].includes(permission)) {
        post(m, {action: "document", available: false, permission, sessionName: session.name,
          reason: "JIT assembly inspection requires full or read-only debugger permission."});
        return;
      }
      const doc = await session.customRequest("uwvm/asmDocument", m.selector || {});
      if (m.disposed || m.revision !== stamp) return;
      let functionName = "";
      if (doc?.available && doc.module !== undefined && doc.function !== undefined) {
        try {
          const inv = await session.customRequest("uwvm/wasmInventory", {moduleId: Number(doc.module), kind: "functions", first: Number(doc.function), count: 1});
          if (inv?.rows?.[0]?.name) functionName = inv.rows[0].name;
        } catch (_) {}
      }
      m.lastDoc = doc;
      m.permission = permission;
      post(m, {action: "document", ...doc, permission, sessionName: session.name, functionName});
    } catch (error) {
      if (!m.disposed && m.revision === stamp) {
        post(m, {action: "document", available: false, reason: String(error?.message || error)});
      }
    } finally {
      m.busy = false;
      if (m.refreshAgain) { m.refreshAgain = false; void refresh(m); }
    }
  }

  async function handleMessage(m, msg) {
    if (!msg || typeof msg.action !== "string" || m.disposed) return;
    try {
      if (msg.action === "ready") {
        m.ready = true;
        if (history && m.session) post(m, {action: "navigation", ...history.state(m.session)});
        await refresh(m);
        return;
      }
      if (["navigate-back", "navigate-forward"].includes(msg.action)) {
        if (m.session) await history?.move(msg.action === "navigate-back" ? -1 : 1, m.session);
        return;
      }
      if (msg.action === "open-registers") {
        await vscode.commands.executeCommand("uwvm.openRegisters");
        return;
      }
      if (msg.action === "open-wasm") {
        await vscode.commands.executeCommand("uwvm.openWasmInstructions");
        return;
      }
      if (msg.action === "open-source") {
        const src = m.lastDoc?.boundarySnapshot?.source;
        if (src?.path && path.isAbsolute(src.path) && Number.isSafeInteger(src.line) && src.line > 0) {
          const doc = await vscode.workspace.openTextDocument(vscode.Uri.file(src.path));
          const pos = new vscode.Position(Math.min(src.line - 1, Math.max(0, doc.lineCount - 1)), Math.max(0, (src.column || 1) - 1));
          await vscode.window.showTextDocument(doc, {viewColumn: vscode.ViewColumn.One, preview: true, selection: new vscode.Range(pos, pos)});
        }
        return;
      }
      const session = m.session && sessions.get(m.session.id) === m.session ? m.session : activeSession();
      if (!session) throw new Error("No active UWVM debug session.");
      if (m.mutating) return;
      m.mutating = true;
      try {
        if (msg.action === "capture") {
          const pos = await session.customRequest("uwvm/positions", {});
          if (pos?.state === "stopped" && pos.stopId && !pos.native) {
            await session.customRequest("uwvm/nativeEntry", {ifStop: pos.stopId});
          }
          await refresh(m);
          return;
        }
        if (["continue", "next", "stepIn", "stepOut"].includes(msg.action)) {
          if (vscode.debug.activeDebugSession !== session) throw new Error("Select this session before stepping.");
          if (msg.action !== "continue") {
            const levelReply = await session.customRequest("uwvm/stepLevel", {});
            if (levelReply?.level !== "native") {
              if (levelReply?.locked) throw new Error("Step level is locked to " + levelReply.level + "; unlock it before stepping assembly.");
              await session.customRequest("uwvm/stepLevel", {level: "native"});
            }
            const pos = await session.customRequest("uwvm/positions", {});
            if (pos?.state === "stopped" && pos.stopId && !pos.native) {
              await session.customRequest("uwvm/nativeEntry", {ifStop: pos.stopId});
            }
          }
          await vscode.commands.executeCommand({
            continue: "workbench.action.debug.continue",
            next: "workbench.action.debug.stepOver",
            stepIn: "workbench.action.debug.stepInto",
            stepOut: "workbench.action.debug.stepOut"
          }[msg.action]);
          return;
        }
        if (msg.action === "breakpoint") {
          if (m.permission !== "full") throw new Error("Setting assembly breakpoints requires full debugger permission.");
          if (msg.id !== undefined && msg.id !== null) {
            const action = msg.shift ? (msg.enabled ? "disable" : "enable") : "delete";
            await session.customRequest("uwvm/breakpointControl", {id: Number(msg.id), action});
            post(m, {action: "notice", message: "Assembly breakpoint #" + msg.id + " " + action + "d."});
          } else if (m.lastDoc?.available) {
            await session.customRequest("uwvm/breakpointCreate", {
              level: "asm", module: m.lastDoc.module, function: m.lastDoc.function, offset: "+0x" + BigInt(msg.offset || "0").toString(16)
            });
            post(m, {action: "notice", message: "Assembly breakpoint set at +0x" + BigInt(msg.offset || "0").toString(16) + "."});
          }
          await refresh(m);
        }
      } finally {
        m.mutating = false;
      }
    } catch (error) {
      post(m, {action: "notice", message: String(error?.message || error), error: true});
    }
  }

  async function open(options = {}) {
    const session = (options.sessionId && sessions.get(options.sessionId)) || activeSession();
    const existing = [...panels].find(p => !p.disposed && (!session || p.session === session));
    const viewColumn = options.viewColumn || vscode.ViewColumn.Beside;
    if (existing) {
      existing.selector = options.module !== undefined && options.function !== undefined
        ? {module: options.module, function: options.function} : undefined;
      existing.panel.reveal(options.viewColumn || existing.panel.viewColumn || viewColumn, !!options.preserveFocus);
      await refresh(existing);
      return existing.panel;
    }
    const panel = vscode.window.createWebviewPanel(
      "uwvm.assemblyView", "UWVM Assembly",
      {viewColumn, preserveFocus: !!options.preserveFocus},
      {enableScripts: true, retainContextWhenHidden: true, localResourceRoots: [vscode.Uri.file(context.extensionPath)]}
    );
    panel.iconPath = new vscode.ThemeIcon("chip");
    const m = {panel, session, selector: undefined, ready: false, disposed: false, revision: 0, busy: false, mutating: false};
    panels.add(m);
    const nonce = crypto.randomBytes(18).toString("hex");
    const asset = name => panel.webview.asWebviewUri(vscode.Uri.file(path.join(context.extensionPath, name))).toString();
    panel.webview.html = fs.readFileSync(path.join(context.extensionPath, "asm_view.html"), "utf8")
      .replaceAll("__NONCE__", nonce)
      .replaceAll("__CSP__", panel.webview.cspSource)
      .replaceAll("__CSS__", asset("asm_view.css"))
      .replaceAll("__SCRIPT__", asset("asm_view_webview.js"));
    add(panel);
    add(panel.webview.onDidReceiveMessage(msg => void handleMessage(m, msg)));
    const historySub = history && session ? history.subscribe(() => post(m, {action: "navigation", ...history.state(session)})) : undefined;
    if (historySub) add(historySub);
    add(panel.onDidDispose(() => { m.disposed = true; panels.delete(m); historySub?.dispose(); }));
    return panel;
  }

  add(vscode.commands.registerCommand("uwvm.openAssembly", opts => open(opts || {})));
  add(vscode.commands.registerCommand("uwvm.openTriView", async () => {
    const session = activeSession();
    if (!session) throw new Error("Start or attach a UWVM debug session first.");
    try {
      const srcLoc = await session.customRequest("uwvm/codeLocation", {level: "source"});
      if (srcLoc?.source?.path) await require("./code_navigation").reveal(vscode, session, srcLoc, {preserveFocus: true});
    } catch (_) {}
    try {
      await vscode.commands.executeCommand("uwvm.openWasmInstructions", {sessionId: session.id, preserveFocus: true, viewColumn: vscode.ViewColumn.Two});
    } catch (_) {}
    await open({sessionId: session.id, preserveFocus: false, viewColumn: vscode.ViewColumn.Three});
  }));

  if (vscode.debug.registerDebugAdapterTrackerFactory) {
    add(vscode.debug.registerDebugAdapterTrackerFactory("uwvm-llvm-full", {
      createDebugAdapterTracker(session) {
        return {
          onDidSendMessage(packet) {
            if (packet.type !== "event") return;
            if (["continued", "exited", "terminated"].includes(packet.event)) {
              for (const m of panels) {
                if (!m.disposed && m.session?.id === session.id) {
                  m.revision++;
                  post(m, {action: "running", reason: packet.event === "continued" ? "Guest running…" : "Guest exited."});
                }
              }
              return;
            }
            if (["stopped", "invalidated", "uwvm/breakpoints"].includes(packet.event)) {
              for (const m of panels) {
                if (!m.disposed && (!m.session || m.session.id === session.id)) {
                  m.session = session;
                  m.selector = undefined;
                  setTimeout(() => void refresh(m), 25);
                }
              }
            }
          }
        };
      }
    }));
  }
  add(vscode.debug.onDidTerminateDebugSession(session => {
    for (const m of panels) if (m.session?.id === session.id) { m.session = undefined; void refresh(m); }
  }));

  return {open};
}

module.exports = {register};
