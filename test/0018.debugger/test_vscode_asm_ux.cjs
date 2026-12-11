"use strict";
// Regression tests for ASM mode auto-capture, UWVM Assembly view, Wasm boundary
// anchoring during ASM steps, Register step-to-step diffing, Memory live search,
// and multi-level/batch Breakpoint controls.

const assert = require("node:assert/strict");
const path = require("node:path");
const {createController} = require("../../tools/debug/inspection_ui");
const debugTools = require("../../tools/debug/debug_tools");
const asmViewMod = require("../../tools/debug/asm_view");
const wasmViewMod = require("../../tools/debug/wasm_view");

const disposable = {dispose() {}};
const tick = (ms = 30) => new Promise(resolve => setTimeout(resolve, ms));

(async () => {
  let stop = 10, native = false, stepLevel = "source", capturedCalls = 0;
  let regRax = "0x0000000000000001";
  const bpRows = [];
  const commands = new Map(), webviews = [], customEditors = new Map();

  class Emitter {
    constructor() { this.fns = new Set(); this.event = fn => { this.fns.add(fn); return {dispose: () => this.fns.delete(fn)}; }; }
    fire(v) { for (const fn of [...this.fns]) fn(v); }
    dispose() { this.fns.clear(); }
  }
  const onChangeSession = new Emitter();

  const session = {
    id: "11223344-5566-7788-99aa-bbccddeeff00",
    type: "uwvm-llvm-full",
    name: "asm-ux-test",
    async customRequest(command, args = {}) {
      if (command === "uwvm/permissions") return {permissions: "full"};
      if (command === "uwvm/hostInterfaces") return {builds: {}, libraries: [], first: "0", total: "0", next: "0", more: false};
      if (command === "uwvm/stepLevel") {
        if (args.level) stepLevel = args.level;
        return {level: stepLevel, locked: false};
      }
      if (command === "uwvm/diagnostics") {
        return {cooperative: !native, text: `stopped: step\nstop-id ${stop}\n`};
      }
      if (command === "uwvm/positions") {
        return {
          state: "stopped", threadId: 1, stopId: String(stop), native, level: stepLevel,
          wasm: native ? undefined : {module: "0", function: "2", offset: "4", exact: true},
          nativePc: native ? "0x401004" : undefined,
          asmPc: native ? "0x401004" : undefined,
          nativeOwner: native ? {module: "0", function: "2", lastWasmOffset: "4"} : undefined,
          boundarySnapshot: native ? {available: true, valid: true, module: "0", function: "2", wasmOffset: "4", source: {path: "/tmp/demo.cpp", line: 9}} : undefined
        };
      }
      if (command === "uwvm/nativeEntry") {
        assert.equal(args.ifStop, String(stop));
        capturedCalls++;
        native = true;
        stop++;
        return {native: true, stopId: String(stop)};
      }
      if (command === "uwvm/boundarySnapshot") {
        return native
          ? {available: true, valid: true, module: "0", function: "2", wasmOffset: "4", source: {path: "/tmp/demo.cpp", line: 9}, sourceLocals: [{name: "x", value: "42"}]}
          : {available: false, valid: false};
      }
      if (command === "uwvm/asmDocument") {
        return {
          available: true, captured: native, native, stopId: String(stop), threadId: 1,
          module: "0", function: "2", functionName: "compute",
          currentPc: "0x401004", activePc: "0x401004",
          boundarySnapshot: {available: true, valid: true, module: "0", function: "2", wasmOffset: "4", source: {path: "/tmp/demo.cpp", line: 9}},
          instructions: [
            {address: "0x401000", pc: "0x401000", offset: "0", instruction: "mov eax, edi", text: "mov eax, edi"},
            {address: "0x401004", pc: "0x401004", offset: "4", instruction: "add eax, 3", text: "add eax, 3"}
          ]
        };
      }
      if (command === "uwvm/wasmInventory") {
        if (args.kind === "memories") return {stopId: String(stop), rows: [{index: 0, addressBits: 32}]};
        return {stopId: String(stop), functions: 4, globals: 0, tables: 0, memories: 1, addressBits: 32, rows: [{index: 2, name: "compute", imported: false}]};
      }
      if (command === "threads") return {threads: [{id: 1, name: "Wasm 1"}]};
      if (command === "stackTrace") return {stackFrames: [{id: 100, name: "compute [JIT]"}]};
      if (command === "scopes") return {scopes: native ? [{name: "Registers", presentationHint: "registers", variablesReference: 200}] : []};
      if (command === "variables") {
        return {variables: [
          {name: "rip", value: "0x0000000000401004", uwvmAvailability: "mapped"},
          {name: "rax", value: regRax, uwvmAvailability: "mapped"},
          {name: "rsp", value: "<unavailable>", uwvmAvailability: "unavailable"}
        ]};
      }
      if (command === "uwvm/memoryTags") {
        return {memoryReference: args.memoryReference, offset: "0", count: 0, stopId: String(stop), status: "disabled", memoryBytes: "65536", tags: [], data: ""};
      }
      if (command === "readMemory") {
        const buf = Buffer.alloc(args.count, 0);
        Buffer.from("HELLO_UWVM_SEARCH", "utf8").copy(buf, 128);
        return {address: "0", data: buf.toString("base64"), unreadableBytes: 0};
      }
      if (command === "uwvm/breakpoints") return {available: true, state: "stopped", rows: bpRows, locations: {}};
      if (command === "uwvm/breakpointCreate") {
        bpRows.push({id: bpRows.length + 1, level: args.level || "wasm", kind: args.level === "asm" ? "asm" : "wasm", module: 0, function: 2, offset: 4, enabled: true, hits: 0, ignore: 0, condition: ""});
        return {id: bpRows.length};
      }
      if (command === "uwvm/breakpointControl") {
        const idx = bpRows.findIndex(r => r.id === args.id);
        if (idx >= 0) {
          if (args.action === "delete") bpRows.splice(idx, 1);
          if (args.action === "disable") bpRows[idx].enabled = false;
          if (args.action === "enable") bpRows[idx].enabled = true;
        }
        return {text: "ok"};
      }
      if (command === "uwvm/wasmDocumentLayout") {
        const content = ";; module 0 func 2\n;; 0x00000000  local.get 0\n;; 0x00000004  i32.const 3\n;; 0x00000006  i32.add\n;; 0x00000007  end\n";
        const digest = require("node:crypto").createHash("sha256").update(content, "utf8").digest("hex");
        return {reference: 5, module: "0", function: "2", epoch: "1", generation: "1", digest, addressBits: 32};
      }
      if (command === "uwvm/wasmDocument") {
        const content = ";; module 0 func 2\n;; 0x00000000  local.get 0\n;; 0x00000004  i32.const 3\n;; 0x00000006  i32.add\n;; 0x00000007  end\n";
        const digest = require("node:crypto").createHash("sha256").update(content, "utf8").digest("hex");
        return {reference: 5, module: "0", function: "2", epoch: "1", generation: "1", threadId: 1, stopId: String(stop), digest, safeLines: [2, 3, 4, 5], line: 3, offset: "4", native: false};
      }
      if (command === "uwvm/wasmHover") return {stopId: String(stop), name: "compute"};
      if (command === "uwvm/wasmView") return {};
      throw new Error("Unexpected command: " + command);
    }
  };

  function makePanel(kind, title) {
    const p = {
      kind, title, viewColumn: 1, active: true, visible: true, messages: [],
      webview: {
        cspSource: "test", asWebviewUri: x => x, postMessage: m => p.messages.push(m),
        onDidReceiveMessage: fn => (p.receive = fn, disposable)
      },
      onDidChangeViewState: () => disposable,
      onDidDispose: fn => (p.end = fn, disposable),
      reveal() {}, dispose() { p.end?.(); }
    };
    webviews.push(p);
    return p;
  }

  const vscode = {
    EventEmitter: Emitter,
    StatusBarAlignment: {Left: 1},
    ViewColumn: {One: 1, Two: 2, Three: 3, Active: -1, Beside: -2},
    ThemeIcon: class {}, ThemeColor: class {}, MarkdownString: class {}, SourceBreakpoint: class {},
    TreeItem: class { constructor(l) { this.label = l; } },
    TreeItemCollapsibleState: {None: 0, Collapsed: 1, Expanded: 2},
    Uri: {
      file: p => ({scheme: "file", fsPath: p, toString: () => p}),
      parse: s => { const u = new URL(s); return {scheme: "uwvm-wasm", authority: "", path: u.pathname, query: u.search.slice(1), fragment: "", toString: () => s}; }
    },
    workspace: {getConfiguration: () => ({get: (_k, d) => d})},
    commands: {
      registerCommand: (n, fn) => (commands.set(n, fn), disposable),
      executeCommand: async (n, ...a) => commands.has(n) ? commands.get(n)(...a) : undefined
    },
    window: {
      tabGroups: {activeTabGroup: {tabs: [], viewColumn: 1}, all: []},
      createWebviewPanel: (k, t) => makePanel(k, t),
      registerTreeDataProvider: () => disposable,
      registerCustomEditorProvider: (k, p) => (customEditors.set(k, p), disposable)
    },
    debug: {
      activeDebugSession: session, breakpoints: [],
      onDidChangeActiveDebugSession: onChangeSession.event,
      onDidTerminateDebugSession: () => disposable,
      onDidChangeBreakpoints: () => disposable,
      registerDebugAdapterTrackerFactory: () => disposable
    }
  };

  const extPath = path.resolve(__dirname, "../../tools/debug");
  const context = {extensionPath: extPath, subscriptions: []};
  const sessions = new Map([[session.id, session]]);

  const inspection = createController(vscode, context, sessions);
  const wasmView = wasmViewMod.register(vscode, context, sessions);
  const asmView = asmViewMod.register(vscode, context, sessions);
  const tools = debugTools.register(vscode, context, sessions, inspection, wasmView, asmView);
  await tools.refresh(session);

  // 1. Open Wasm view at cooperative stop
  const wasmContent = ";; module 0 func 2\n;; 0x00000000  local.get 0\n;; 0x00000004  i32.const 3\n;; 0x00000006  i32.add\n;; 0x00000007  end\n";
  const wasmLines = wasmContent.split("\n");
  const wasmUri = {
    scheme: "uwvm-wasm", authority: "", path: "/module-0/function-2/code-1-1.uwvm-wat",
    query: `session=${session.id}&ref=5`, fragment: "",
    toString() { return `${this.scheme}:${this.path}?${this.query}`; }
  };
  const wasmDoc = {
    uri: wasmUri,
    lineCount: wasmLines.length, lineAt: i => ({text: wasmLines[i] || ""}), getText: () => wasmContent
  };
  const wasmPanel = makePanel("uwvm.wasmInstructions", "Wasm");
  await customEditors.get("uwvm.wasmInstructions").resolveCustomTextEditor(wasmDoc, wasmPanel);
  await wasmPanel.receive({action: "ready"});
  await tick();

  // 2. Switch to ASM (`uwvm.levelAsm`) -> auto-captures `uwvm/nativeEntry` & opens UWVM Assembly!
  assert.equal(native, false);
  await commands.get("uwvm.levelAsm")();
  assert.equal(native, true, "uwvm.levelAsm auto-captures JIT stop");
  assert.equal(capturedCalls, 1);

  const asmPanel = webviews.find(w => w.kind === "uwvm.assemblyView");
  assert(asmPanel, "UWVM Assembly view opened");
  await asmPanel.receive({action: "ready"});
  await tick();
  assert.equal(asmPanel.messages.filter(m => m.action === "document").at(-1).captured, true);

  // 3. Wasm view retains boundary anchor during intermediate ASM stop!
  wasmView.positions(session, await session.customRequest("uwvm/positions", {}));
  const wasmState = wasmPanel.messages.filter(m => m.action === "state").at(-1);
  assert.equal(wasmState.next?.line, 3, "Wasm view anchors to enclosing boundary offset 4 (line 3)");
  assert.equal(wasmState.next?.provenance, "boundary");

  // 4. Registers window tracks changed values across ASM steps!
  const regPanel = await inspection.open("registers");
  regPanel.receive({action: "ready"});
  await tick();
  regRax = "0x000000000000002a";
  stop++;
  const regView1 = regPanel.messages.filter(m => m.action === "view").at(-1).view;
  regPanel.receive({action: "refresh", epoch: regView1.epoch});
  await tick();
  const regView2 = regPanel.messages.filter(m => m.action === "view").at(-1).view;
  const raxRow = regView2.registers.rows.find(r => r.name === "rax");
  assert.equal(raxRow.changed, true);
  assert.equal(raxRow.previousValue, "0x0000000000000001");
  assert.equal(regView2.registers.boundary?.valid, true);

  // 5. Breakpoint multi-level creation & batch control
  const bpPanel = await inspection.open("breakpoints");
  bpPanel.receive({action: "ready"});
  await tick();
  let bpView = bpPanel.messages.filter(m => m.action === "view").at(-1).view;
  bpPanel.receive({action: "breakpoint-create", epoch: bpView.epoch, fields: {level: "asm", module: "0", function: "2", offset: "+0x4"}});
  await tick();
  bpView = bpPanel.messages.filter(m => m.action === "view").at(-1).view;
  assert.equal(bpView.breakpoints.rows.length, 1);
  assert.equal(bpView.breakpoints.rows[0].level, "asm");
  bpPanel.receive({action: "breakpoint-batch", epoch: bpView.epoch, batchAction: "disable"});
  await tick();
  bpView = bpPanel.messages.filter(m => m.action === "view").at(-1).view;
  assert.equal(bpView.breakpoints.rows[0].enabled, false);

  // 6. Cooperative Memory search (`mem-search`)
  native = false;
  stop++;
  const memPanel = await inspection.open("memory");
  memPanel.receive({action: "ready"});
  await tick();
  const memView = memPanel.messages.filter(m => m.action === "view").at(-1).view;
  memPanel.receive({action: "mem-search", epoch: memView.epoch, query: "HELLO_UWVM_SEARCH", mode: "text"});
  await tick(60);
  const searchMsg = memPanel.messages.find(m => m.action === "mem-search-results");
  assert(searchMsg && searchMsg.matches.some(m => m.offset === "128"), "Memory search finds UTF-8 pattern");

  inspection.dispose();
  console.log("PASS ASM auto-capture, UWVM Assembly view, Wasm boundary anchor, Register diff, Memory search & Breakpoint batch");
})().catch(err => {
  console.error(err);
  process.exitCode = 1;
});
