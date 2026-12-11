"use strict";
// UWVM JIT Assembly webview: virtualized machine listing with 1-click ASM
// breakpoints, live/preview PC indicator, safepoint context bar, search & jump.
(() => {
  const api = acquireVsCodeApi();
  const code = document.getElementById("code"), rail = document.getElementById("rail-rows"),
    body = document.getElementById("code-rows"), space = document.getElementById("space"),
    ctxBar = document.getElementById("context-bar"), searchInput = document.getElementById("search"),
    searchCount = document.getElementById("search-count"), captureBtn = document.getElementById("capture-btn"),
    bytesBtn = document.getElementById("bytes-btn");
  let rows = [], state = {available: false}, revision = 0, rowHeight = 20, charWidth = 8, base = 0, segment = 4096;
  let drawn = new Map(), selection = 0, anchor = 0, showBytes = false, matches = [], matchCursor = -1, lastFollowKey = "";
  const byOffset = new Map(), byPc = new Map();
  const post = message => api.postMessage({...message, revision});
  const el = (tag, cls, text) => { const n = document.createElement(tag); if (cls) n.className = cls; if (text !== undefined) n.textContent = text; return n; };

  const REG_RE = /\b(r(?:ip|ax|bx|cx|dx|si|di|bp|sp|8|9|10|11|12|13|14|15)[dwb]?|e(?:ip|ax|bx|cx|dx|si|di|bp|sp)|[abcd][hlx]|(?:si|di|bp|sp)l|[xyz]mm(?:[0-9]|[12][0-9]|3[01])|[wx](?:[0-9]|[12][0-9]|30)|sp|lr|fp|pc|[vdsq](?:[0-9]|[12][0-9]|3[01]))\b/gi;
  const BRANCH_RE = /^(?:j[a-z]+|call[q]?|ret[q]?|loop[a-z]*|b(?:\.[a-z]+)?|bl|blr|cbz|cbnz|tbz|tbnz|ud2|int3|brk)$/i;
  const STACK_RE = /^(?:push[a-z]*|pop[a-z]*|enter|leave|stp|ldp)$/i;

  function notice(text, error = false) {
    const node = document.getElementById("notice");
    node.textContent = text || ""; node.classList.toggle("error", error); node.hidden = !text;
  }
  function measure() {
    const probe = el("span", "", "0000000000");
    probe.style.cssText = "position:absolute;visibility:hidden;white-space:pre";
    code.append(probe); charWidth = probe.getBoundingClientRect().width / 10 || 8; probe.remove();
    const font = parseFloat(getComputedStyle(code).fontSize) || 13;
    rowHeight = Math.max(18, Math.round(font * 1.5));
    document.documentElement.style.setProperty("--row-height", rowHeight + "px");
    segment = Math.max(256, Math.floor(6_000_000 / rowHeight));
    space.style.height = Math.min(segment, Math.max(0, rows.length - base)) * rowHeight + "px";
  }
  function setBase(first) {
    base = Math.max(0, Math.min(first, Math.max(0, rows.length - segment)));
    drawn.clear(); body.replaceChildren(); rail.replaceChildren();
    space.style.height = Math.min(segment, Math.max(0, rows.length - base)) * rowHeight + "px";
  }
  function go(index) {
    if (!rows.length) return;
    index = Math.max(0, Math.min(index, rows.length - 1));
    if (index < base || index >= base + segment) setBase(Math.max(0, index - Math.floor(segment / 2)));
    const top = (index - base) * rowHeight, bottom = top + rowHeight;
    if (top < code.scrollTop || bottom > code.scrollTop + code.clientHeight)
      code.scrollTop = Math.max(0, top - code.clientHeight * 0.35);
    selection = anchor = index; draw();
  }

  function renderOperands(container, row) {
    const text = row.operands || "";
    if (!text) return;
    // Detect direct branch PC or relative offset targets inside this function
    const hexMatch = /^(0x[0-9a-f]+)$/i.exec(text.trim());
    if (hexMatch && byPc.has(hexMatch[1].toLowerCase())) {
      const targetIdx = byPc.get(hexMatch[1].toLowerCase()), targetRow = rows[targetIdx];
      const link = el("span", "tok-target", text + " <+0x" + BigInt(targetRow.offset).toString(16) + ">");
      link.title = "Jump to instruction at +0x" + BigInt(targetRow.offset).toString(16);
      link.dataset.targetIndex = String(targetIdx);
      container.append(link);
      return;
    }
    let cursor = 0;
    const tokenRe = new RegExp(REG_RE.source + "|(-?0x[0-9a-f]+|\\b[0-9]+\\b)", "gi");
    for (const m of text.matchAll(tokenRe)) {
      if (m.index > cursor) container.append(document.createTextNode(text.slice(cursor, m.index)));
      if (m[1]) {
        const reg = el("span", "tok-reg", m[0]);
        reg.title = "Open Registers window";
        reg.dataset.reg = m[0].toLowerCase();
        container.append(reg);
      } else {
        const imm = m[0];
        if (/^0x[0-9a-f]+$/i.test(imm) && byPc.has(imm.toLowerCase())) {
          const targetIdx = byPc.get(imm.toLowerCase()), targetRow = rows[targetIdx];
          const link = el("span", "tok-target", imm + " <+0x" + BigInt(targetRow.offset).toString(16) + ">");
          link.dataset.targetIndex = String(targetIdx);
          container.append(link);
        } else {
          container.append(el("span", "tok-imm", imm));
        }
      }
      cursor = m.index + m[0].length;
    }
    if (cursor < text.length) container.append(document.createTextNode(text.slice(cursor)));
  }

  function splitInstruction(raw) {
    const trimmed = String(raw || "").trim();
    const spaceAt = trimmed.search(/\s/);
    return spaceAt < 0 ? [trimmed, ""] : [trimmed.slice(0, spaceAt), trimmed.slice(spaceAt).trim()];
  }

  function createRow(index) {
    const row = rows[index], [mnem, ops] = splitInstruction(row.instruction);
    row.mnemonic = mnem; row.operands = ops;
    const text = el("div", "row"), gutter = el("div", "rail-row"), bp = el("button", "breakpoint"), pc = el("span", "pc");
    text.dataset.index = gutter.dataset.index = String(index);
    bp.type = "button"; bp.dataset.index = String(index);
    const glyph = document.createElementNS("http://www.w3.org/2000/svg", "svg"), p = document.createElementNS("http://www.w3.org/2000/svg", "path");
    glyph.setAttribute("viewBox", "0 0 16 16"); glyph.setAttribute("aria-hidden", "true");
    p.setAttribute("d", "M8.879 14H5c-1.103 0-2-.897-2-2V4c0-1.103.897-2 2-2h3.879a2.01 2.01 0 0 1 1.414.586l4.212 4.212c.321.321.498.748.498 1.202 0 .454-.177.881-.498 1.202l-4.212 4.212A2.01 2.01 0 0 1 8.879 14Z");
    glyph.append(p); pc.append(glyph);
    const dot = el("span", "dot"); dot.setAttribute("aria-hidden", "true");
    bp.append(dot, pc);
    const off = el("span", "offset", "+0x" + BigInt(row.offset || "0").toString(16));
    const addr = el("span", "pc-addr", row.address);
    gutter.append(bp, off, addr);

    const bytes = el("span", "bytes", row.instructionBytes || "");
    const mClass = BRANCH_RE.test(mnem) ? "branch" : STACK_RE.test(mnem) ? "stack" : "";
    const mnemNode = el("span", "mnemonic" + (mClass ? " " + mClass : ""), mnem);
    const opsNode = el("span", "operands");
    renderOperands(opsNode, row);
    text.append(bytes, mnemNode, opsNode);
    if (row.wasmOffset !== undefined || row.line) {
      const parts = [];
      if (row.wasmOffset !== undefined) parts.push("wasm @0x" + BigInt(row.wasmOffset).toString(16));
      if (row.source && row.line) parts.push(String(row.source.name || row.source.path || "").split(/[\\/]/).pop() + ":" + row.line);
      if (parts.length) text.append(el("span", "prov-tag", parts.join(" · ")));
    }
    return {text, gutter, bp, pc};
  }

  const matchSet = new Set();
  function styleRow(index, pair) {
    const row = rows[index];
    const isCurrent = !!state.currentPc && row.address.toLowerCase() === state.currentPc.toLowerCase();
    const isExact = isCurrent && state.captured === true;
    const isPreview = isCurrent && !state.captured;
    const isMatch = matchSet.has(index);
    for (const node of [pair.text, pair.gutter]) {
      node.classList.toggle("current", isExact);
      node.classList.toggle("preview-pc", isPreview);
      node.classList.toggle("match", isMatch);
      node.classList.toggle("selected", index >= Math.min(anchor, selection) && index <= Math.max(anchor, selection));
    }
    pair.pc.hidden = !isCurrent;
    pair.pc.classList.toggle("preview", isPreview);
    pair.pc.title = isExact ? "Captured JIT instruction stop (" + row.address + ")" : isPreview ? "Next JIT instruction at current cooperative stop · click Capture JIT to trap here" : "";
    const bp = row.breakpoint;
    pair.bp.className = "breakpoint " + (!bp ? "empty" : bp.enabled ? "enabled" : "disabled");
    pair.bp.disabled = state.permission !== "full" || !state.available;
    pair.bp.title = bp ? (bp.enabled ? "Assembly breakpoint #" + bp.id + " (click to remove, Shift-click to disable)" : "Disabled assembly breakpoint #" + bp.id + " (click to remove, Shift-click to enable)")
      : state.permission === "full" ? "Click to toggle assembly breakpoint at +0x" + BigInt(row.offset || "0").toString(16) : "Full permission required to set breakpoints";
  }

  function draw() {
    if (!rows.length) { body.replaceChildren(); rail.replaceChildren(); drawn.clear(); return; }
    const first = Math.max(base, base + Math.floor(code.scrollTop / rowHeight) - 8),
      last = Math.min(rows.length, base + segment, base + Math.ceil((code.scrollTop + code.clientHeight) / rowHeight) + 8);
    for (const [idx, pair] of drawn) if (idx < first || idx >= last) { pair.text.remove(); pair.gutter.remove(); drawn.delete(idx); }
    for (let i = first; i < last; ++i) {
      let pair = drawn.get(i);
      if (!pair) { pair = createRow(i); drawn.set(i, pair); body.append(pair.text); rail.append(pair.gutter); }
      pair.text.style.top = pair.gutter.style.top = (i - base) * rowHeight + "px";
      styleRow(i, pair);
    }
    rail.style.transform = "translateY(" + (-code.scrollTop) + "px)";
  }

  function updateSearch(query, jumpFirst = false) {
    matches = []; matchSet.clear(); matchCursor = -1;
    const needle = String(query || "").trim().toLowerCase();
    if (needle) {
      rows.forEach((row, idx) => {
        const hay = (row.address + " +0x" + BigInt(row.offset || "0").toString(16) + " " + row.instruction + " " + (row.instructionBytes || "")).toLowerCase();
        if (hay.includes(needle)) { matches.push(idx); matchSet.add(idx); }
      });
    }
    searchCount.textContent = needle ? (matches.length ? "1/" + matches.length : "0") : "";
    if (jumpFirst && matches.length) { matchCursor = 0; go(matches[0]); }
    else draw();
  }

  function stepMatch(delta) {
    if (!matches.length) return;
    matchCursor = (matchCursor + delta + matches.length) % matches.length;
    searchCount.textContent = (matchCursor + 1) + "/" + matches.length;
    go(matches[matchCursor]);
  }

  function renderContextBar() {
    const snap = state.boundarySnapshot;
    if (!snap || !snap.valid) { ctxBar.hidden = true; ctxBar.replaceChildren(); return; }
    ctxBar.replaceChildren();
    ctxBar.append(el("span", "ctx-chip", state.captured ? "Safepoint Context" : "Cooperative Stop"));
    if (snap.wasmOffset !== undefined) {
      const wasmLink = el("a", "ctx-link", "func " + snap.function + " @0x" + BigInt(snap.wasmOffset).toString(16));
      wasmLink.title = "Open enclosing Wasm Instructions view";
      wasmLink.dataset.action = "open-wasm";
      ctxBar.append(wasmLink);
    }
    if (snap.source && snap.source.path && snap.source.line) {
      const baseName = String(snap.source.path).split(/[\\/]/).pop() + ":" + snap.source.line;
      const srcLink = el("a", "ctx-link", baseName);
      srcLink.title = snap.source.path + ":" + snap.source.line + " (click to open source)";
      srcLink.dataset.action = "open-source";
      ctxBar.append(srcLink);
    }
    const preview = [...(snap.sourceLocals || []).slice(0, 3).map(v => v.name + "=" + v.value),
      ...(snap.locals || []).slice(0, 3).map(v => "local[" + v.index + "]=" + v.value)].slice(0, 4);
    if (preview.length) ctxBar.append(el("span", "ctx-vars", preview.join("  ·  ")));
    ctxBar.hidden = false;
  }

  code.addEventListener("scroll", () => draw(), {passive: true});
  document.getElementById("rail").addEventListener("wheel", e => { code.scrollTop += e.deltaY; e.preventDefault(); }, {passive: false});
  searchInput.addEventListener("input", () => updateSearch(searchInput.value, true));
  searchInput.addEventListener("keydown", e => {
    if (e.key === "Enter") { e.preventDefault(); stepMatch(e.shiftKey ? -1 : 1); }
    if (e.key === "Escape") { searchInput.value = ""; updateSearch(""); code.focus({preventScroll: true}); }
  });

  document.getElementById("jump").addEventListener("submit", e => {
    e.preventDefault();
    const raw = document.getElementById("address").value.trim().toLowerCase();
    if (!raw) return;
    if (raw.startsWith("+")) {
      const clean = raw.slice(1);
      try {
        const off = BigInt(clean).toString();
        if (byOffset.has(off)) { notice(""); go(byOffset.get(off)); return; }
      } catch (_) {}
      notice("No instruction starts at offset " + raw + " in this function.", true); return;
    }
    if (byPc.has(raw)) { notice(""); go(byPc.get(raw)); return; }
    try {
      const val = BigInt(raw).toString();
      if (byOffset.has(val)) { notice(""); go(byOffset.get(val)); return; }
    } catch (_) {}
    notice("Enter +0xOFFSET or an instruction PC in this function.", true);
  });

  document.addEventListener("click", e => {
    const actionNode = e.target.closest("[data-action]");
    if (actionNode) {
      const act = actionNode.dataset.action;
      if (act === "toggle-bytes") {
        showBytes = !showBytes;
        document.body.dataset.bytes = String(showBytes);
        bytesBtn.setAttribute("aria-pressed", String(showBytes));
        draw(); return;
      }
      if (act === "follow") {
        const idx = state.currentPc ? byPc.get(state.currentPc.toLowerCase()) : undefined;
        if (idx !== undefined) go(idx);
        return;
      }
      post({action: act}); return;
    }
    const bpBtn = e.target.closest("button.breakpoint");
    if (bpBtn && !bpBtn.disabled) {
      const row = rows[Number(bpBtn.dataset.index)];
      if (row) post({action: "breakpoint", offset: row.offset, id: row.breakpoint && row.breakpoint.id, shift: e.shiftKey, enabled: row.breakpoint && row.breakpoint.enabled});
      return;
    }
    const targetNode = e.target.closest("[data-target-index]");
    if (targetNode) { go(Number(targetNode.dataset.targetIndex)); return; }
    const regNode = e.target.closest("[data-reg]");
    if (regNode) { post({action: "open-registers"}); return; }
    const rowNode = e.target.closest("[data-index]");
    if (rowNode) { selection = Number(rowNode.dataset.index); if (!e.shiftKey) anchor = selection; draw(); code.focus({preventScroll: true}); }
  });

  document.addEventListener("keydown", e => {
    if ((e.ctrlKey || e.metaKey) && e.key.toLowerCase() === "f") { e.preventDefault(); searchInput.focus(); searchInput.select(); return; }
    if ((e.ctrlKey || e.metaKey) && e.key.toLowerCase() === "g") { e.preventDefault(); const a = document.getElementById("address"); a.focus(); a.select(); return; }
    if (e.target instanceof HTMLInputElement) return;
    if (e.key === "F9" && rows[selection] && state.permission === "full") {
      e.preventDefault();
      const row = rows[selection];
      post({action: "breakpoint", offset: row.offset, id: row.breakpoint && row.breakpoint.id, shift: e.shiftKey, enabled: row.breakpoint && row.breakpoint.enabled});
      return;
    }
    if (e.key === "ArrowDown" || e.key === "ArrowUp") { e.preventDefault(); go(selection + (e.key === "ArrowDown" ? 1 : -1)); }
    if (e.key === "Home") { e.preventDefault(); go(0); }
    if (e.key === "End") { e.preventDefault(); go(rows.length - 1); }
  });

  window.addEventListener("message", event => {
    const msg = event.data;
    if (!msg || (msg.revision !== undefined && msg.revision < revision)) return;
    if (msg.revision !== undefined) revision = msg.revision;
    if (msg.action === "navigation") {
      for (const [name, key] of [["navigate-back", "back"], ["navigate-forward", "forward"]]) {
        const btn = document.querySelector('[data-action="' + name + '"]');
        if (btn) btn.disabled = !msg[key];
      }
      return;
    }
    if (msg.action === "notice") { notice(msg.message, !!msg.error); return; }
    if (msg.action === "running") {
      state.available = false;
      captureBtn.hidden = true;
      for (const btn of document.querySelectorAll(".step-btn")) btn.disabled = true;
      document.getElementById("status").textContent = msg.reason || "Guest running…";
      draw();
      return;
    }
    if (msg.action === "document") {
      state = msg;
      rows = Array.isArray(msg.instructions) ? msg.instructions : [];
      byOffset.clear(); byPc.clear();
      rows.forEach((r, idx) => {
        byOffset.set(String(r.offset || "0"), idx);
        if (r.address) byPc.set(String(r.address).toLowerCase(), idx);
      });
      const maxMnem = rows.reduce((m, r) => Math.max(m, splitInstruction(r.instruction)[0].length), 6);
      document.documentElement.style.setProperty("--mnemonic-width", (maxMnem + 2) + "ch");
      document.getElementById("identity").textContent = msg.available
        ? (msg.sessionName ? msg.sessionName + " · " : "") + "module " + msg.module + " · func " + msg.function + (msg.functionName ? " · " + msg.functionName : "") + " (" + rows.length + " insns)"
        : (msg.sessionName || "UWVM Assembly");
      document.getElementById("status").textContent = !msg.available
        ? (msg.reason || "Pause the guest at a Wasm or Assembly stop to inspect compiled JIT instructions.")
        : msg.captured
          ? "Captured JIT stop · PC " + msg.currentPc + " · thread " + msg.threadId + " · stop " + msg.stopId + " · Registers & ASM stepping live"
          : "Cooperative preview · next JIT entry " + (msg.currentPc || "") + " · stop " + msg.stopId + " · click Capture JIT or switch to A · Assembly for live registers";
      captureBtn.hidden = !msg.available || !!msg.captured || msg.permission !== "full";
      for (const btn of document.querySelectorAll(".step-btn")) btn.disabled = !msg.available || msg.permission !== "full";
      renderContextBar();
      drawn.clear(); body.replaceChildren(); rail.replaceChildren(); measure();
      if (searchInput.value.trim()) updateSearch(searchInput.value, false);
      const followKey = msg.stopId + ":" + (msg.currentPc || "");
      const pcIdx = msg.currentPc ? byPc.get(String(msg.currentPc).toLowerCase()) : undefined;
      if (pcIdx !== undefined && followKey !== lastFollowKey) { lastFollowKey = followKey; go(pcIdx); }
      else draw();
    }
  });

  new ResizeObserver(() => { measure(); draw(); }).observe(code);
  post({action: "ready"});
})();
