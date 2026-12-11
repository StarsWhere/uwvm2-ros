#!/usr/bin/env python3
"""Attach a DAP IDE to the host-owned LLVM-full debugger broker.

The adapter is a host process. It never passes its broker capability, DAP
stdio, or IDE handles to the Wasm VM. Start secure_server.py,
secure_server_macos.py, or uwvm-debug-server.exe from the host first, then
attach with its private socket directory or Windows pipe and capability.
"""

import array
import base64
from bisect import bisect_left
import ctypes
from decimal import Decimal
import json
import hashlib
import math
import os
from pathlib import Path
import queue
import re
import select
import socket
import stat
import struct
import sys
import threading
import time
from urllib.parse import unquote


class LocalRequestRefusal(ValueError):
    """Local or verified read-only refusal; current authorities stay intact."""


class UnsupportedHoverFrame(LocalRequestRefusal):
    """A local frame-type refusal before any debugger/VM command is sent."""


class NativeLandingUnavailable(RuntimeError):
    """The runtime explicitly refused the optional native view of a cooperative stop."""


class UpdateCoordinatorBusy(RuntimeError):
    """Authenticated pre-dispatch refusal; only observation may poll later."""


MAX_DAP_MESSAGE = 1 << 20
MAX_COMMAND = 8448  # bounded WASIp1 text; VM retains other grammar limits
MAX_SOURCE_COMMAND = 512  # command.h::max_command_bytes; execution packet, not syntax capacity
MAX_REPLY = 65536
THREAD_RE = re.compile(r"^thread (\d+) module=(\d+) function=(\d+) byte-offset=(\d+) generation=(\d+)$")
FRAME_RE = re.compile(r"^\s*#(\d+) module=(\d+) function=(\d+)\b")
SOURCE_RE = re.compile(r"^  source (.+):(\d+):(\d+)$")
NATIVE_PC_RE = re.compile(r"^  native-pc=0x([0-9a-fA-F]{1,16})$")
LOCAL_RE = re.compile(r"^local (\d+) (.+)$")
STOP_ID_RE = re.compile(r"^stop-id ([0-9]{1,20})$")
SOURCE_STOP_RE = re.compile(r"^source-stop ([0-9]{1,20})$")
SOURCE_INTEGER_RE = re.compile(r"^([iu])(8|16|32|64)=(-?(?:0|[1-9][0-9]{0,19}))$")
SOURCE_FLOAT_RE = re.compile(r"^f(32|64) bits=0x([0-9a-fA-F]{1,16})(?: value=(.{1,64}))?$")
BREAK_RE = re.compile(r"^breakpoint (\d+)\b")
WASM_LOCATION_RE = re.compile(r"^wasm:(\d{1,20}):(\d{1,20}):(\d{1,20})$")
WASM_MEMORY_RE = re.compile(r"^wasm-memory:(\d{1,20}):(\d{1,10}):(\d{1,20})$")
EXIT_RE = re.compile(r"^guest exited: (-?\d+)$")


def parse_memory_tags_page(text, module, memory, offset, count):
    lines = text.splitlines()
    if not text.endswith("\n") or "\r" in text or len(lines) < 2 or lines[-1] != "memory-tags-end":
        raise ValueError("invalid memory tag page framing")
    match = re.fullmatch(r"Wasm memory tags module=([0-9]{1,20}) index=([0-9]{1,10}) offset=([0-9]{1,20}) bytes=([0-9]{1,10}) status=(available|disabled|unsupported-memory) memory-bytes=([0-9]{1,20}) tag-bits=([048]) first-granule=([0-9]{1,20}) count=([0-9]{1,10})", lines[0])
    if not match or tuple(map(int, match.group(1,2,3,4))) != (module,memory,offset,count):
        raise ValueError("memory tag page selector differs")
    status, memory_bytes, tag_bits, first, amount = match[5], int(match[6]), int(match[7]), int(match[8]), int(match[9])
    if memory_bytes >= 1 << 64 or first >= 1 << 64 or len(lines) != amount+2:
        raise ValueError("invalid memory tag extent")
    if status == "unsupported-memory":
        if (memory_bytes,tag_bits,first,amount) != (0,0,0,0):
            raise ValueError("unsupported memory carries fabricated tags")
    else:
        if offset > memory_bytes or count > memory_bytes-offset or first != offset//16:
            raise ValueError("memory tag range exceeds current memory")
        if status == "disabled":
            if tag_bits or amount:
                raise ValueError("disabled memory carries fabricated tags")
        elif (tag_bits not in (4,8) or memory_bytes > (1 << (28 if tag_bits == 4 else 56))
              or amount != (0 if not count else (offset+count-1)//16-first+1)):
            raise ValueError("memory tag coverage or address width differs")
    rows=[]
    for index,line in enumerate(lines[1:-1]):
        row=re.fullmatch(r"tag offset=([0-9]{1,20}) value=0x([0-9a-f]{2}) color=(#[0-9a-f]{6})",line)
        if not row or int(row[1]) != (first+index)*16 or int(row[2],16) >= 1 << tag_bits:
            raise ValueError("invalid allocation tag row")
        tag=int(row[2],16)
        # Mirror the canonical C++ palette, validating the transported RGB cue.
        hue=((tag*137)&255)*6;rise=64+(hue%256)*191//255;fall=319-rise
        rgb=((255,rise,64),(fall,255,64),(64,255,rise),(64,fall,255),(rise,64,255),(255,64,fall))[hue//256]
        color="#%02x%02x%02x" % rgb
        if row[3] != color:
            raise ValueError("allocation tag palette differs")
        rows.append({"offset":str((first+index)*16),"tag":tag,"hex":"0x%02x"%tag,"color":color})
    return {"status":status,"memoryBytes":str(memory_bytes),"tagBits":tag_bits,"granuleBytes":16,"tags":rows}


def parse_wasm_memory_page(reply, module, memory, address, count):
    """Decode one copied Wasm page; display addresses grant no host access.

    The current console uses a selector header and a fixed 16-byte hex/ASCII
    dump. Check every row against that requested guest range before publishing
    bytes. Retain the earlier bounded wire spelling for existing brokers.
    Neither format replaces the caller's before/after cooperative-stop checks.
    """
    if (type(module) is not int or not 0 <= module < 1 << 64 or
            type(memory) is not int or not 0 <= memory < 1 << 32 or
            type(address) is not int or not 0 <= address < 1 << 64 or
            type(count) is not int or not 0 <= count <= 256 or
            address > (1 << 64) - 1 - count or not isinstance(reply, str) or len(reply) > 4096):
        raise ValueError("malformed or incomplete bounded Wasm memory page")
    if reply.startswith("memory:"):
        if count == 0 and reply == "memory: <empty>\n":
            return b""
        if count and re.fullmatch(r"memory:(?: [0-9a-fA-F]{2}){" + str(count) + r"}\n", reply):
            return bytes.fromhex(reply[7:-1])
        raise ValueError("malformed or incomplete bounded Wasm memory page")
    header = f"Wasm memory module={module} index={memory} offset={address} bytes={count}\n"
    if not reply.startswith(header):
        raise ValueError("Wasm memory page selector differs from its request")
    rows = reply[len(header):].splitlines(keepends=True)
    if len(rows) != (count + 15) // 16:
        raise ValueError("malformed or incomplete bounded Wasm memory page")
    copied = bytearray()
    for index, row in enumerate(rows):
        first = index * 16
        size = min(16, count - first)
        prefix = f"0x{address + first:016x}: "
        digits = row[len(prefix):len(prefix) + size * 3]
        if not row.startswith(prefix) or re.fullmatch(r"(?:[0-9a-f]{2} ){" + str(size) + r"}", digits) is None:
            raise ValueError("malformed or out-of-range Wasm memory dump row")
        data = bytes.fromhex(digits)
        text = "".join(chr(value) if 32 <= value < 127 else "." for value in data)
        expected = prefix + digits + "   " * (16 - size) + " |" + text + "|\n"
        if row != expected:
            raise ValueError("malformed Wasm memory dump padding or ASCII")
        copied.extend(data)
    return bytes(copied)


def wasithread_state_options(arguments):
    """Closed read-only I1T metadata grammar; no spawn, grant or count mutation."""
    if type(arguments) is not dict or set(arguments) - {"selection", "start", "count", "ifStop"}:
        raise ValueError("closed I1T policy query required")
    selected = arguments.get("selection", "policy")
    if selected not in ("policy", "members"):
        raise ValueError("I1T selection must be policy or members")
    out = {"selection": selected}
    for key, default, low, high in (("start", 0, 0, (1 << 64)-9), ("count", 8, 1, 8), ("ifStop", None, 1, (1 << 64)-1)):
        value = arguments.get(key, default)
        if value is None and key == "ifStop":
            continue
        if type(value) is str and re.fullmatch(r"0|[1-9][0-9]{0,19}", value):
            value = int(value)
        if type(value) is not int or not low <= value <= high:
            raise ValueError("invalid I1T integer: " + key)
        out[key] = value
    return out


def parse_wasithread_state(reply, options, stop_id):
    if type(reply) is not str or len(reply) > 33024 or not reply.endswith("\n") or not reply.isascii():
        raise ValueError("complete bounded ASCII I1T packet required")
    lines = reply.splitlines()
    if len(lines) < 2 or lines[0] != f"wasithread stop={stop_id} selection={options['selection']} status=available":
        raise ValueError("I1T stop or selection changed, or inspection refused")
    def fields(line, prefix, keys):
        if not line.startswith(prefix + " "):
            raise ValueError("unexpected I1T row")
        pairs = [part.split("=", 1) for part in line[len(prefix)+1:].split(" ")]
        if any(len(p) != 2 for p in pairs) or len({p[0] for p in pairs}) != len(pairs):
            raise ValueError("invalid or duplicate I1T field")
        row = dict(pairs)
        if set(row) != set(keys):
            raise ValueError("I1T row fields differ")
        return row
    def number(text):
        if not re.fullmatch(r"0|[1-9][0-9]{0,19}", text) or int(text) >= 1 << 64:
            raise ValueError("invalid I1T count")
        return int(text)
    def boolean(text):
        if text not in ("0", "1"):
            raise ValueError("invalid I1T boolean")
        return text == "1"
    def label(text):
        if text == "-": return ""
        if not re.fullmatch(r"(?:[0-9a-f]{2})+", text):
            raise ValueError("invalid I1T identity encoding")
        # Module names are raw Wasm UTF-8; surrogateescape preserves bytes from
        # host filenames without interpreting them as console/HTML syntax.
        value = bytes.fromhex(text).decode("utf-8", "surrogateescape")
        if any(ord(c) < 32 or ord(c) == 127 for c in value):
            raise ValueError("control byte in I1T identity")
        return value
    page = fields(lines[-1], "page", ("first", "total", "count", "sealed"))
    first, total, count = (number(page[k]) for k in ("first", "total", "count"))
    sealed = boolean(page["sealed"])
    if first != options["start"] or count > options["count"] or count != len(lines)-2 or count != min(options["count"], max(0, total-first)):
        raise ValueError("I1T page is incomplete")
    rows = []
    for line in lines[1:-1]:
        if options["selection"] == "policy":
            row = fields(line, "policy", ("scope", "target", "enabled", "interface", "mains", "extra", "admissions", "max-extra", "max-threads", "max-spawns"))
            if row["scope"] not in ("global", "single", "group") or row["interface"] not in ("hidden", "deny", "allow"):
                raise ValueError("invalid I1T scope or exposure")
            target = label(row["target"])
            if (row["scope"] == "global") != (target == ""):
                raise ValueError("invalid I1T scope identity")
            counts = {k: str(number(row[k])) for k in ("mains", "extra", "admissions", "max-extra", "max-threads", "max-spawns")}
            rows.append({"Scope": row["scope"], "Target": target or "All otherwise unassigned modules",
                         "Enabled": boolean(row["enabled"]), "Interface": row["interface"],
                         "Main threads": counts["mains"], "Additional threads": counts["extra"], "Spawn admissions": counts["admissions"],
                         **{label_: ("unlimited" if counts[key] == str((1 << 64)-1) else counts[key]) for key, label_ in
                            (("max-extra", "Maximum extra threads"), ("max-threads", "Maximum total threads"), ("max-spawns", "Maximum spawn admissions"))}})
        else:
            row = fields(line, "member", ("scope", "target", "module"))
            target, module = label(row["target"]), label(row["module"])
            if row["scope"] not in ("single", "group") or not target or not module or row["scope"] == "single" and target != module:
                raise ValueError("invalid I1T membership")
            rows.append({"Scope": row["scope"], "Target": target, "Module": module})
    end = first + count
    return {"available": True, "status": "available", "selection": options["selection"], "rows": rows,
            "start": str(first), "total": str(total), "next": str(end), "more": end < total, "sealed": sealed, "stopId": str(stop_id)}


SCENE_SELECTIONS = ("authority", "resources", "audit", "policy")


def scene_state_options(arguments):
    """Validate the independent, closed scene metadata request grammar.

    The request conveys no capability or provider operation. Exact ASCII IDs
    cannot introduce console syntax; pagination and reply size are bounded.
    """
    if type(arguments) is not dict or set(arguments) - {"selection", "environment", "alias", "operation", "start", "count", "ifStop"}:
        raise ValueError("closed read-only scene query arguments required")
    selected = arguments.get("selection", "authority")
    if type(selected) is not str or selected not in SCENE_SELECTIONS:
        raise ValueError("unknown scene metadata selection")
    if selected == "audit" and ("environment" in arguments or "alias" in arguments):
        raise ValueError("process audit counters cannot be restricted to a scene label")
    if selected == "policy" and "alias" in arguments or selected != "policy" and "operation" in arguments:
        raise ValueError("operation filter requires scene policy, alias requires resource or authority")
    options = {"selection": selected, "start": arguments.get("start", 0), "count": arguments.get("count", 8)}
    for key, lower, upper in (("start", 0, 4096), ("count", 1, 8), ("ifStop", 1, (1 << 64)-1)):
        if key not in options and key not in arguments:
            continue
        value = arguments.get(key, options.get(key))
        if key == "ifStop" and type(value) is str and re.fullmatch(r"[1-9][0-9]{0,19}", value):
            value = int(value)
        if type(value) is not int or not lower <= value <= upper:
            raise ValueError("bounded exact scene integer required: " + key)
        options[key] = value
    for key in ("environment", "alias", "operation"):
        if key in arguments:
            value = arguments[key]
            if type(value) is not str or re.fullmatch(r"[A-Za-z0-9_.-]{1,255}", value) is None or key == "operation" and len(value) > 64:
                raise ValueError("exact scene logical identifier required: " + key)
            options[key] = value
    return options


def parse_scene_state(reply, options, stop_id):
    """Decode bounded detached scene rows; reject malformed or stale packets.

    Labels preserve exact bytes separately from display text. Diagnostic IDs
    and counters are decimal strings so editor JSON never rounds a uint64.
    Unavailable replies are errors, never complete empty resource inventories.
    """
    if type(reply) is not str or not reply.isascii() or "\r" in reply or not 0 < len(reply) <= MAX_REPLY or not reply.endswith("\n"):
        raise ValueError("complete bounded ASCII scene packet required")
    lines = reply.splitlines()
    if len(lines) < 2 or lines[0] != f"scene scope=process-owned stop={stop_id} selection={options['selection']} status=available":
        raise ValueError("scene metadata unavailable or stop/selection changed")
    token = re.compile(r'([a-z_]+)=("(?:[^"\\\x00-\x1f\x7f]|\\x[0-9a-f]{2})*"(?:\[truncated\])?|[^ "\\\x00-\x1f\x7f]+)(?: |$)')
    def fields(text):
        result = {}; cursor = 0
        while cursor < len(text):
            match = token.match(text, cursor)
            if match is None or match[1] in result:
                raise ValueError("malformed or duplicate scene field")
            result[match[1]] = match[2]; cursor = match.end()
        return result
    def integer(value, maximum=(1 << 64)-1):
        if re.fullmatch(r"0|[1-9][0-9]{0,19}", value) is None or int(value) > maximum:
            raise ValueError("invalid scene unsigned counter")
        return int(value)
    def boolean(value):
        if value not in ("0", "1"):
            raise ValueError("invalid scene boolean")
        return value == "1"
    def quoted(value, capacity):
        truncated = value.endswith("[truncated]")
        if truncated:
            raise ValueError("complete scene logical labels required")
        literal = value[:-11] if truncated else value
        if len(literal) < 2 or literal[0] != '"' or literal[-1] != '"':
            raise ValueError("quoted scene label required")
        raw = bytearray(); cursor = 1
        while cursor < len(literal)-1:
            if literal[cursor] == "\\":
                if re.fullmatch(r"\\x[0-9a-f]{2}", literal[cursor:cursor+4]) is None:
                    raise ValueError("invalid scene label escape")
                raw.append(int(literal[cursor+2:cursor+4], 16)); cursor += 4
            else:
                raw.append(ord(literal[cursor])); cursor += 1
        if len(raw) > capacity or truncated and len(raw) != capacity:
            raise ValueError("scene label exceeds bounded capacity")
        return {"text": raw.decode("utf-8", "backslashreplace"), "bytesBase64": base64.b64encode(raw).decode("ascii"), "truncated": truncated}
    texts = {"environment": 255, "alias": 255, "resource": 255, "binding": 255, "type": 32, "state": 16, "platform": 255}
    counters = {"id", "open_handles", "admissions", "refused", "sequence", "members", "size_bytes", "accepted_bytes", "reserved_bytes", "retained_receipts",
                "generation", "transition", "deadline_ns", "status_code", "lease_count", "workspace_bytes", "input_bytes", "output_bytes", "output_items",
                "sample_count", "query_count", "pending_queries", "query_bytes", "carrier_bytes",
                "emitted_records", "exported_records", "lost_records", "retained_bytes", "copy_failures"}
    flags = {"revoked", "attenuated", "retired", "armed", "immutable", "published", "durable", "callback_pending", "callback_delivered",
             "counters_saturated", "pending_page", "busy", "exit_observed", "platform_enabled", "clear_after_copy"}
    rows = []
    for line in lines[1:-1]:
        if options["selection"] == "policy":
            values = fields(line.removeprefix("policy ")) if line.startswith("policy ") else {}
            if set(values) != {"environment", "operation", "configured", "effective", "origin"}:
                raise ValueError("invalid scene policy row schema")
            env, operation = quoted(values["environment"], 255), quoted(values["operation"], 64)
            name = operation["text"]
            mode, current, origin = values["configured"], values["effective"], values["origin"]
            if env["truncated"] or operation["truncated"] or re.fullmatch(r"[A-Za-z0-9_.-]{1,64}", name) is None:
                raise ValueError("incomplete policy environment or operation")
            modes = {"hidden", "deny", "allow"}
            if mode not in modes | {"unset"} or current not in modes:
                raise ValueError("invalid scene exposure")
            if origin == "retired":
                valid = current == "hidden"
            elif mode != "unset":
                valid = origin == "explicit" and mode == current
            elif name in ("abi", "permission.report"):
                valid = origin == "self-default" and current == "allow"
            else:
                valid = origin == "default" and current == "hidden"
            if not valid or ("operation" in options and name != options["operation"]) or (
                    "environment" in options and env["text"] != options["environment"]):
                raise ValueError("policy row differs from effective rule or selector")
            if rows:
                previous = rows[-1]
                previous_key = (base64.b64decode(previous["environment"]["bytesBase64"]), previous["operation"])
                if previous_key >= (base64.b64decode(env["bytesBase64"]), name):
                    raise ValueError("duplicate or unordered scene policy row")
            rows.append({"kind": "policy", "environment": env, "operation": name,
                         "configured": mode, "effective": current, "origin": origin})
            continue
        if options["selection"] == "audit":
            if rows or not line.startswith("audit "):
                raise ValueError("one closed process audit row required")
            values = fields(line[6:])
            counts = ("admitted", "limited", "busy", "clock_failed", "sink_failed")
            if set(values) != {"configured", *counts}:
                raise ValueError("invalid process audit counter schema")
            row = {key: str(integer(values[key])) for key in counts}
            row["configured"] = boolean(values["configured"])
            if int(row["sink_failed"]) > int(row["admitted"]) or (
                    not row["configured"] and any(row[key] != "0" for key in counts)):
                raise ValueError("inconsistent process audit counters")
            rows.append(row)
            continue
        if not line.startswith("row ") or len(rows) >= options["count"]:
            raise ValueError("unexpected or excessive scene row")
        values = fields(line[4:])
        if set(values) != set(texts) | counters | flags | {"kind"}:
            raise ValueError("incomplete scene row schema")
        if values["kind"] != ("grant" if options["selection"] == "authority" else "resource"):
            raise ValueError("scene row kind differs from selected inventory")
        row = {key: quoted(values[key], capacity) for key, capacity in texts.items()}
        row.update({key: str(integer(values[key])) for key in counters})
        row.update({key: boolean(values[key]) for key in flags}); row["kind"] = values["kind"]
        platform = row["platform"]["text"]
        if platform:
            match = re.fullmatch(r"uwvm_ros_v2\.platform_extension\.[a-z][a-z0-9_-]*\.v([1-9][0-9]*)", platform)
            if (not match or int(match[1]) > 4294967295 or row["platform"]["truncated"] or
                    row["type"]["text"] not in {"device", "control", "driver"}):
                raise ValueError("invalid u2rosv2 child platform identity")
        elif row["platform_enabled"]:
            raise ValueError("platform switch has no child module")
        if row["kind"] == "resource" and row["type"]["text"] == "module.call":
            state = row["state"]["text"]
            occupied, delivered, quarantined = (int(row[k]) for k in ("open_handles", "sample_count", "query_count"))
            permitted_counters = {"members", "open_handles", "sample_count", "query_count", "reserved_bytes"}
            if (row["binding"]["text"] != "registered-message" or occupied > int(row["members"]) or
                    delivered + quarantined > occupied or row["retired"] != (state == "retired") or
                    state not in {"ready", "active", "quarantined", "retired"} or
                    not row["retired"] and (bool(quarantined) != (state == "quarantined")) or
                    any(row[k] != "0" for k in counters - permitted_counters) or
                    any(row[k] for k in flags - {"retired", "clear_after_copy"})):
                raise ValueError("invalid registered message aggregate metadata")
            for key in ("environment", "alias"):
                if key in options and row[key]["text"] != options[key]:
                    raise ValueError("scene logical identifier filter differs")
            rows.append(row)
            continue
        if row["clear_after_copy"]:
            raise ValueError("input erasure policy on another row")
        if row["kind"] == "resource" and row["type"]["text"] == "driver":
            state = row["state"]["text"]
            if (row["binding"]["text"] != "registered-driver" or int(row["status_code"]) > 2**32-1 or int(row["query_count"]) > 1 or
                    state not in {"prepared", "handshake", "ready", "pending", "result", "closed", "failed"} or
                    row["query_count"] != "0" and state not in {"closed", "failed"} or
                    any(row[key] != "0" for key in counters - {"sequence", "status_code", "query_count"}) or
                    any(row[key] for key in flags - {"platform_enabled"})):
                raise ValueError("invalid detached driver session metadata")
            for key in ("environment", "alias"):
                if key in options and row[key]["text"] != options[key]:
                    raise ValueError("scene logical identifier filter differs")
            rows.append(row)
            continue
        artifact = row["kind"] == "resource" and row["type"]["text"] == "artifact"
        if artifact != row["immutable"] or not artifact and row["size_bytes"] != "0":
            raise ValueError("inconsistent immutable artifact metadata")
        output = row["kind"] == "resource" and row["type"]["text"] == "artifact.output"
        receipt = row["kind"] == "resource" and row["type"]["text"] == "artifact.receipt"
        lifecycle = row["kind"] == "resource" and row["type"]["text"] == "lifecycle"
        buffer = row["kind"] == "resource" and row["type"]["text"] == "buffer"
        model = row["kind"] == "resource" and row["type"]["text"] == "model"
        transform = row["kind"] == "resource" and row["type"]["text"] == "transform"
        log = row["kind"] == "resource" and row["type"]["text"] == "log"
        diagnostic = row["kind"] == "resource" and row["type"]["text"] == "diagnostic"
        recording = row["kind"] == "resource" and row["type"]["text"] == "recording"
        replay = row["kind"] == "resource" and row["type"]["text"] == "replay"
        sensor = row["kind"] == "resource" and row["type"]["text"] == "sensor"
        proposal = row["kind"] == "resource" and row["type"]["text"] == "model.proposal"
        communication = row["kind"] == "resource" and row["type"]["text"] == "communication"
        parameter = row["kind"] == "resource" and row["type"]["text"] == "parameter"
        component = row["kind"] == "resource" and row["type"]["text"] == "component"
        if not component and row["exit_observed"]:
            raise ValueError("process exit observation on another row")
        bridge = row["kind"] == "resource" and row["type"]["text"] == "bridge"
        device = row["kind"] == "resource" and row["type"]["text"] in {"device", "control"}
        media = row["kind"] == "resource" and row["type"]["text"] == "media"
        if not log and (any(row[key] != "0" for key in ("emitted_records", "copy_failures")) or not media and row["exported_records"] != "0"):
            raise ValueError("log counters on another row")
        if not log and not sensor and not bridge and (row["lost_records"] != "0" or row["counters_saturated"]):
            raise ValueError("loss accounting on another row")
        if not log and not sensor and not recording and not parameter and row["retained_bytes"] != "0":
            raise ValueError("retained payload accounting on another row")
        if not diagnostic and row["pending_page"] or not diagnostic and not log and not sensor and not bridge and row["busy"]:
            raise ValueError("log/diagnostic activity on another row")
        if (not buffer and not recording and not sensor and not proposal and not device and row["lease_count"] != "0" or
                not buffer and not model and not transform and not sensor and not proposal and not parameter and not media and row["workspace_bytes"] != "0"):
            raise ValueError("buffer accounting on another row")
        if (not model and not sensor and not parameter and (row["input_bytes"] != "0" or not media and not bridge and not component and row["output_items"] != "0") or
                not model and row["output_bytes"] != "0"):
            raise ValueError("model accounting on another row")
        if (not transform and not recording and not sensor and not proposal and not parameter and not media and not bridge and not device and not component and row["sample_count"] != "0" or
                not transform and not recording and not proposal and not parameter and not bridge and not device and not component and row["query_count"] != "0" or
                not transform and any(row[key] != "0" for key in ("pending_queries", "query_bytes", "carrier_bytes"))):
            raise ValueError("transform accounting on another row")
        state = row["state"]["text"]
        if component:
            if (row["binding"]["text"] != "isolated-roles" or int(row["members"]) > 1 or int(row["open_handles"]) > 1 or
                    int(row["status_code"]) > 9 or state == "failed" and row["status_code"] == "0" or
                    row["status_code"] != "0" and state not in {"failed", "retired", "outcome_unknown"} or
                    int(row["query_count"]) > int(row["sample_count"]) or row["exit_observed"] and row["members"] != "0" or
                    state == "exited" and not row["exit_observed"] or row["retired"] != (state == "retired") or
                    state not in {"prepared", "starting", "ready", "stopping", "exited", "failed", "retired", "outcome_unknown"} or
                    any(row[key] != "0" for key in ("id", "accepted_bytes", "retained_receipts", "admissions", "refused", "sequence")) or
                    any(row[key] for key in ("revoked", "attenuated", "armed", "published", "durable"))):
                raise ValueError("invalid isolated component aggregate metadata")
        if device:
            cycle = row["type"]["text"] == "control"
            if (row["binding"]["text"] != ("framed-control" if cycle else "framed-scalar") or
                    int(row["query_count"]) > int(row["sample_count"]) or cycle and int(row["open_handles"]) > 1 or
                    not cycle and (row["sequence"] != "0" or row["generation"] != "0") or
                    state not in {"prepared", "ready", "stopping", "stop_accepted", "outcome_unknown", "retired"} or
                    row["retired"] != (state == "retired") or row["armed"] != (state == "ready") or
                    not row["retired"] and (state == "outcome_unknown") != bool(int(row["query_count"])) or
                    any(row[key] != "0" for key in ("id", "accepted_bytes", "retained_receipts", "admissions", "refused")) or
                    any(row[key] for key in ("revoked", "attenuated", "published", "durable"))):
                raise ValueError("invalid framed device/control aggregate metadata")
        if bridge:
            if (row["binding"]["text"] != "topic-forwarder" or row["members"] != "1" or int(row["open_handles"]) > 1 or
                    int(row["sample_count"]) > 1 or int(row["query_count"]) > int(row["sample_count"]) or
                    state not in {"idle", "running", "outcome_unknown", "retired"} or row["retired"] != (state == "retired") or
                    not row["retired"] and (state == "outcome_unknown") != bool(int(row["query_count"])) or
                    any(row[key] != "0" for key in ("id", "accepted_bytes", "retained_receipts", "admissions", "refused", "sequence")) or
                    any(row[key] for key in ("revoked", "attenuated", "armed", "published", "durable"))):
                raise ValueError("invalid directed topic bridge aggregate metadata")
        if media:
            if (row["binding"]["text"] != "immutable-buffer-media" or int(row["open_handles"]) > int(row["members"]) or
                    int(row["exported_records"]) > int(row["output_items"]) or state not in {"idle", "active", "retired"} or row["retired"] != (state == "retired") or
                    any(row[key] != "0" for key in ("id", "accepted_bytes", "retained_receipts", "admissions", "refused", "sequence")) or
                    any(row[key] for key in ("revoked", "attenuated", "armed", "published", "durable"))):
                raise ValueError("invalid immutable-buffer media aggregate metadata")
        if parameter:
            if (row["binding"]["text"] != "local-parameters" or state or int(row["open_handles"]) > int(row["members"]) or
                    any(row[key] != "0" for key in ("id", "accepted_bytes", "reserved_bytes", "retained_receipts", "admissions", "refused", "sequence")) or
                    any(row[key] for key in ("revoked", "attenuated", "armed", "published", "durable"))):
                raise ValueError("invalid local parameter aggregate metadata")
        if communication:
            if (row["binding"]["text"] not in {"native-communication", "native-action", "native-graph", "event-stream"} or row["members"] != "1" or
                    (row["binding"]["text"] != "event-stream" and int(row["open_handles"]) > 1) or int(row["retained_receipts"]) > 1 or
                    any(row[key] != "0" for key in ("id", "accepted_bytes", "reserved_bytes", "admissions", "refused", "sequence")) or
                    any(row[key] for key in ("revoked", "attenuated", "armed", "published", "durable")) or
                    state not in {"configured", "ready", "retired"} or row["retired"] != (state == "retired")):
                raise ValueError("invalid worker-local communication metadata")
        if recording or replay or sensor or proposal:
            if (any(row[key] != "0" for key in ("id", "accepted_bytes", "retained_receipts", "admissions", "sequence")) or
                    any(row[key] for key in ("published", "durable", "revoked", "attenuated", "armed"))):
                raise ValueError("invalid private provider aggregate metadata")
            if row["retired"] != (state == "retired") or not row["retired"] and state not in ({"active", "idle", "failed"} if sensor else {"active", "idle"}):
                raise ValueError("invalid cached private provider state")
            if recording and (row["binding"]["text"] != "private-recording" or row["refused"] != "0" or
                              int(row["retained_bytes"]) > int(row["reserved_bytes"]) or int(row["members"]) > int(row["open_handles"])):
                raise ValueError("invalid private recording counts")
            if replay and (row["binding"]["text"] != "private-replay" or row["refused"] != "0" or row["members"] != row["open_handles"]):
                raise ValueError("invalid private replay counts")
            if sensor and (row["binding"]["text"] != "bounded-sensor" or int(row["open_handles"]) > int(row["members"]) or
                           int(row["retained_bytes"]) > int(row["reserved_bytes"]) or int(row["status_code"]) > (1 << 32)-1 or
                           not row["retired"] and (state == "failed") != (row["status_code"] != "0")):
                raise ValueError("invalid bounded sensor metadata")
            if proposal and (row["binding"]["text"] != "model-proposals" or any(row[key] != "0" for key in ("open_handles", "reserved_bytes", "refused"))):
                raise ValueError("invalid inert proposal metadata")
        if log or diagnostic:
            if (state or any(row[key] != "0" for key in ("id", "open_handles", "accepted_bytes", "retained_receipts", "admissions", "sequence")) or
                    any(row[key] for key in ("published", "durable", "revoked", "attenuated", "armed"))):
                raise ValueError("invalid log/diagnostic aggregate metadata")
            if log and (row["binding"]["text"] != "private-log" or int(row["retained_bytes"]) > int(row["reserved_bytes"]) or
                        any(int(row[key]) > int(row["emitted_records"]) for key in ("exported_records", "lost_records", "members"))):
                raise ValueError("invalid private-log counters")
            if diagnostic and (row["binding"]["text"] != "local-diagnostic" or row["refused"] != "0"):
                raise ValueError("invalid diagnostic snapshot metadata")
        if buffer and (row["id"] != "0" or row["binding"]["text"] != "sealed-buffer" or
                       int(row["open_handles"]) > int(row["members"]) or state or
                       row["accepted_bytes"] != "0" or row["retained_receipts"] != "0" or row["published"] or row["durable"]):
            raise ValueError("invalid buffer aggregate metadata")
        if model and (row["id"] != "0" or row["binding"]["text"] != "local-model" or state or
                      any(row[key] != "0" for key in ("accepted_bytes", "reserved_bytes", "retained_receipts")) or row["published"] or row["durable"]):
            raise ValueError("invalid model aggregate metadata")
        if transform and (row["id"] != "0" or row["binding"]["text"] != "local-transform" or state or
                          int(row["open_handles"]) > int(row["members"]) or int(row["pending_queries"]) > int(row["query_count"]) or
                          any(row[key] != "0" for key in ("accepted_bytes", "retained_receipts", "admissions", "refused", "sequence")) or
                          any(row[key] for key in ("published", "durable", "revoked", "attenuated", "armed"))):
            raise ValueError("invalid transform aggregate metadata")
        if lifecycle:
            if (row["id"] != "0" or row["binding"]["text"] != "local-lifecycle" or row["generation"] == "0" or
                    any(row[key] != "0" for key in ("accepted_bytes", "reserved_bytes", "retained_receipts")) or row["published"] or row["durable"]):
                raise ValueError("invalid lifecycle binding metadata")
            primary = {"unconfigured", "inactive", "active", "finalized"}
            intermediate = {"configuring", "cleaning_up", "shutting_down", "activating", "deactivating", "error_processing"}
            if state not in primary | intermediate or row["callback_pending"] != (state in intermediate):
                raise ValueError("invalid lifecycle state/callback relationship")
            if row["status_code"] != "0" and (row["status_code"] not in {"110", "125"} or state != "finalized"):
                raise ValueError("invalid lifecycle completion status")
            if row["callback_pending"]:
                transition = int(row["transition"])
                if (not 0 < int(row["deadline_ns"]) < 1 << 63 or not 1 <= transition <= 7 or row["status_code"] != "0" or
                        not (state == "configuring" and transition == 1 or state == "cleaning_up" and transition == 2 or
                             state == "activating" and transition == 3 or state == "deactivating" and transition == 4 or
                             state == "shutting_down" and transition >= 5 or state == "error_processing")):
                    raise ValueError("invalid lifecycle pending transition")
            elif row["transition"] != "0" or row["deadline_ns"] != "0" or row["callback_delivered"]:
                raise ValueError("terminal lifecycle carries a pending callback")
        elif (any(row[key] != "0" for key in ("transition", "deadline_ns")) or not device and row["generation"] != "0" or not sensor and not component and row["status_code"] != "0" or
              row["callback_pending"] or row["callback_delivered"]):
            raise ValueError("lifecycle metadata on another row")
        if output or receipt:
            if state not in {"none", "staged", "published", "aborted", "removed"} or row["durable"] or row["published"] != (state == "published") or int(row["retained_receipts"]) > 1:
                raise ValueError("inconsistent volatile artifact state")
            if output and (row["id"] == "0" or state not in {"staged", "published"} or int(row["accepted_bytes"]) > int(row["reserved_bytes"])):
                raise ValueError("invalid live output identity/state")
            if receipt and (row["retained_receipts"] != "1" or row["reserved_bytes"] != "0" or
                            not (state == "none" and row["id"] == "0" and row["accepted_bytes"] == "0" or
                                 state in {"aborted", "removed"} and row["id"] != "0")):
                raise ValueError("invalid retained output receipt")
        elif not any((lifecycle, buffer, transform, log, diagnostic, recording, replay, sensor, proposal, communication, parameter, media, bridge, device, component)) and (state or any(row[key] != "0" for key in ("accepted_bytes", "reserved_bytes", "retained_receipts")) or row["published"] or row["durable"]):
            raise ValueError("transaction metadata on a non-output row")
        for key in ("environment", "alias"):
            if key in options and (row[key]["truncated"] or row[key]["text"] != options[key]):
                raise ValueError("scene logical identifier filter differs")
        rows.append(row)
    if not lines[-1].startswith("page "):
        raise ValueError("scene page trailer missing")
    page = fields(lines[-1][5:])
    if set(page) != {"total", "next", "more"}:
        raise ValueError("invalid scene page schema")
    total, next_value, more = integer(page["total"], 4096), integer(page["next"], 4096), boolean(page["more"])
    if options["selection"] == "audit" and total != 1:
        raise ValueError("missing process audit summary")
    expected_count = min(options["count"], max(0, total-options["start"]))
    if len(rows) != expected_count or next_value != (options["start"]+len(rows) if rows else 0) or more != (options["start"]+len(rows) < total):
        raise ValueError("incomplete or inconsistent scene page")
    return {"selection": options["selection"], "scope": "process-owned", "stopId": str(stop_id), "available": True,
            "status": "available", "rows": rows, "total": total, "next": next_value, "more": more,
            "start": options["start"], "payloadsRead": False, "nativeOperationsIssued": False}


ROS_SELECTIONS = ("capabilities", "sessions", "queues", "services", "actions", "parameters", "tf", "graph", "stats", "calls", "trace", "policy")
ROS_SELECTION_ALIASES = {"instances": "sessions", "events": "queues"}
ROS_ROW_TEXT = {"module": 255, "alias": 255, "op": 64, "resource": 256, "type": 192}
ROS_ROW_BOOLS = {"enabled", "alive", "revoked", "connected", "retired"}
ROS_ROW_FLOATS = {"stored_tokens", "stored_creation_tokens", "stored_byte_tokens"}
ROS_ROW_INTS = {"kind", "instance", "generation", "opens", "active_handles", "observations", "requests", "delivered",
                "audit_records", "audit_bytes", "audit_suppressed", "depth", "bytes", "pending", "pending_bytes",
                "reserved", "reserved_bytes", "high_water", "high_water_bytes", "enqueued", "dequeued", "drop_oldest",
                "drop_newest", "rejected", "backpressured", "admission_refused", "completed", "closed"}
ROS_ERROR_REASONS = {0: "success", 2: "unknown_module", 9: "bad_handle", 11: "rate_limited",
                     13: "permission_denied", 17: "conflict", 22: "invalid_argument", 90: "too_large",
                     95: "unsupported", 107: "disconnected", 110: "timeout", 125: "revoked"}


def ros_state_options(arguments):
    """Build only the bounded read-only HOST grammar, never a Guest operation.

    Instance IDs are actual ROS Host identities, not DAP thread/module ordinals.
    An events query describes queues; it never reads or consumes an envelope.
    """
    fields = {"selection", "backend", "instance", "module", "alias", "start", "count", "after", "error",
              "function", "operation", "ifStop", "scope", "target"}
    if type(arguments) is not dict or set(arguments) - fields:
        raise ValueError("closed read-only ROS query arguments required")
    requested = arguments.get("selection", "capabilities")
    selected = ROS_SELECTION_ALIASES.get(requested, requested) if type(requested) is str else None
    if selected not in ROS_SELECTIONS:
        raise ValueError("unknown bounded ROS metadata selection")
    trace = selected == "trace"
    policy = selected == "policy"
    if (not policy and any(k in arguments for k in ("scope", "target")) or
            policy and "instance" in arguments):
        raise ValueError("ROS policy selectors cannot be used with live instance queries")
    if (trace and "start" in arguments or not trace and any(k in arguments for k in ("after", "error")) or
            selected not in ("trace", "calls") and any(k in arguments for k in ("function", "operation"))):
        raise ValueError("ROS trace and state page operands cannot be mixed")
    options = {"selection": selected, "requestedSelection": requested, "start": arguments.get("start", 0),
               "count": arguments.get("count", 16 if trace else 4 if policy else 8)}
    bounds = {"instance": (1, (1 << 64)-1), "start": (0, (1 << 64)-1 if policy else 4096), "count": (1, 16 if trace else 4 if policy else 8),
              "after": (0, (1 << 64)-1), "error": (0, (1 << 32)-1), "ifStop": (1, (1 << 64)-1)}
    for key, (minimum, maximum) in bounds.items():
        if key not in arguments and key not in options:
            continue
        value = arguments.get(key, options.get(key))
        if key == "ifStop" and isinstance(value, str) and re.fullmatch(r"[1-9][0-9]{0,19}", value):
            value = int(value)
        if type(value) is not int or not minimum <= value <= maximum:
            raise ValueError("bounded exact ROS integer required: " + key)
        options[key] = value
    backend = arguments.get("backend", "all")
    if backend not in ("all", "ros1", "ros2"):
        raise ValueError("ROS backend must be all, ros1 or ros2")
    options["backend"] = backend
    if policy:
        scope = arguments.get("scope", "all")
        if scope not in ("all", "global", "single", "group"):
            raise ValueError("ROS policy scope must be all, global, single or group")
        options["scope"] = scope
    for key in ("module", "alias", "function", "operation", "target"):
        if key not in arguments:
            continue
        value = arguments[key]
        if policy and key in ("module", "target"):
            if type(value) is not str or not 0 < len(value.encode("utf-8")) <= 1024 or "\0" in value:
                raise ValueError("complete bounded UTF-8 ROS policy identity required: " + key)
            options[key] = value
            continue
        if (type(value) is not str or not 0 < len(value) <= (64 if key in ("function", "operation") else 255)
                or any(not 33 <= ord(c) <= 126 for c in value)):
            raise ValueError("exact bounded ASCII ROS filter required: " + key)
        options[key] = value
    return options


def parse_ros_state(reply, options, stop_id):
    """Decode the real bounded console formatter, preserving arbitrary name bytes.

    Unknown/duplicate keys, incomplete pages and old-stop packets fail closed.
    Text display has a separate base64 byte value and explicit truncation flag;
    it is never interpreted as a handle, address, certificate or RPC argument.
    """
    if type(reply) is not str or not reply.isascii() or "\r" in reply or not 0 < len(reply) <= MAX_REPLY or not reply.endswith("\n"):
        raise ValueError("complete bounded ASCII ROS console packet required")
    selected = options["selection"]
    lines = reply.splitlines()
    header = f"ros scope=process-owned stop={stop_id} selection={selected} status=available"
    if len(lines) < 2 or lines[0] != header:
        raise ValueError("ROS metadata is unavailable or belongs to another stop/selection")
    token = re.compile(r'([a-z_]+)=("(?:[^"\\\x00-\x1f\x7f]|\\x[0-9a-f]{2})*"(?:\[truncated\])?|<redacted>|[^ "\\\x00-\x1f\x7f]+)(?: |$)')
    def fields(text):
        result = {}; cursor = 0
        while cursor < len(text):
            match = token.match(text, cursor)
            if match is None or match[1] in result:
                raise ValueError("malformed/duplicate ROS packet field")
            result[match[1]] = match[2]; cursor = match.end()
        return result
    def integer(value, maximum=(1 << 64)-1):
        if re.fullmatch(r"0|[1-9][0-9]{0,19}", value) is None or int(value) > maximum:
            raise ValueError("invalid ROS unsigned packet counter")
        return int(value)
    def boolean(value):
        if value not in ("0", "1"):
            raise ValueError("invalid ROS packet boolean")
        return value == "1"
    def quoted(value, capacity):
        truncated = value.endswith("[truncated]")
        literal = value[:-11] if truncated else value
        if len(literal) < 2 or literal[0] != '"' or literal[-1] != '"':
            raise ValueError("quoted ROS name metadata required")
        raw = bytearray(); cursor = 1
        while cursor < len(literal)-1:
            if literal[cursor] == "\\":
                if re.fullmatch(r"\\x[0-9a-f]{2}", literal[cursor:cursor+4]) is None:
                    raise ValueError("unknown ROS name escape")
                raw.append(int(literal[cursor+2:cursor+4], 16)); cursor += 4
            else:
                raw.append(ord(literal[cursor])); cursor += 1
        if len(raw) > capacity or truncated and len(raw) != capacity:
            raise ValueError("ROS name exceeds the actual bounded field")
        return {"text": raw.decode("utf-8", "backslashreplace"), "bytesBase64": base64.b64encode(raw).decode("ascii"),
                "truncated": truncated}
    rows = []; trace = selected == "trace"; calls = selected == "calls"; current_trace = None
    for line in lines[1:-1]:
        prefix = "policy " if selected == "policy" else "call " if trace else "interface " if calls else "row "
        if not line.startswith(prefix) or len(rows) >= options["count"]:
            raise ValueError("unexpected or excessive ROS metadata row")
        values = fields(line[len(prefix):])
        if selected == "policy":
            texts = {"target": 1024, "module": 1024, "alias": 255, "key": 192, "value": 1024}
            if set(values) != set(texts) | {"kind", "backend", "scope", "configured", "enabled", "redacted", "value_offset", "value_total"}:
                raise ValueError("incomplete ROS policy row schema")
            row = {key: quoted(values[key], capacity) for key, capacity in texts.items()}
            if any(value["truncated"] for value in row.values()):
                raise ValueError("ROS policy field was truncated")
            for key in ("configured", "enabled", "redacted"):
                row[key] = boolean(values[key])
            for key in ("value_offset", "value_total"):
                row[key] = integer(values[key])
            for key, choices in (("backend", ("ros1", "ros2")), ("scope", ("global", "single", "group")),
                    ("kind", ("target", "binding", "interface", "capability", "limit", "connection"))):
                if values[key] not in choices:
                    raise ValueError("invalid ROS policy row " + key)
                row[key] = values[key]
            length = len(base64.b64decode(row["value"]["bytesBase64"], validate=True))
            if row["redacted"]:
                if row["value"]["text"] != "<redacted>" or row["value_offset"] or row["value_total"]:
                    raise ValueError("redacted ROS policy field carries data")
            elif (row["value_offset"] > row["value_total"] or length != min(1024, row["value_total"]-row["value_offset"])
                    or row["value_offset"] % 1024):
                raise ValueError("incomplete ROS policy value fragment")
            for key in ("backend", "scope"):
                if options.get(key, "all") != "all" and options[key] != row[key]:
                    raise ValueError("ROS policy filter was not applied")
            if "target" in options and row["target"]["text"] != options["target"]:
                raise ValueError("ROS policy target differs")
            if row["kind"] == "binding" and "module" in options and row["module"]["text"] != options["module"]:
                raise ValueError("ROS policy binding differs")
            if row["kind"] in ("capability", "limit") and "alias" in options and row["alias"]["text"] != options["alias"]:
                raise ValueError("ROS policy alias differs")
            rows.append(row)
            continue
        symbols = set()
        if trace:
            texts = {"module": 255, "alias": 255, "op": 64, "function": 64}
            integers = {"seq", "ns", "instance", "generation", "errno"}; bools = {"unresolved", "result_known"}; floats = set()
            # R13 prints resource and stable reason together. Keep the earlier
            # exact row schema for old brokers, but never accept a partial or
            # mixed new schema. New rows must also have the new loss footer.
            this_current_trace = bool(set(values) & {"resource", "reason"})
            if current_trace is not None and current_trace != this_current_trace:
                raise ValueError("mixed ROS trace row schemas")
            current_trace = this_current_trace
            if current_trace:
                texts["resource"] = 64
                symbols.add("reason")
        elif calls:
            texts = {"module": 255, "alias": 255, "op": 64, "function": 64}
            integers = {"instance", "generation", "calls", "errors", "incomplete", "timed", "total_ns", "min_ns", "max_ns", "window_ns"}
            bools = {"unresolved", "saturated"}; floats = set()
        else:
            texts, integers, bools, floats = dict(ROS_ROW_TEXT), set(ROS_ROW_INTS), ROS_ROW_BOOLS, ROS_ROW_FLOATS
        client_pair = {"source_alias", "client_session_label"} if trace else {"client_bindings", "client_session_label"}
        client_metadata = bool(set(values) & client_pair)
        if client_metadata:
            if not client_pair <= set(values):
                raise ValueError("incomplete optional service-client metadata group")
            if trace:
                texts["source_alias"] = 255
                integers.add("client_session_label")
                if "client_features" in values:
                    integers.add("client_features")
            else:
                integers |= client_pair
        if set(values) != set(texts) | integers | bools | floats | symbols | {"backend"}:
            raise ValueError("unknown or incomplete ROS metadata row schema")
        row = {}
        for key, capacity in texts.items():
            row[key] = None if key == "resource" and values[key] == "<redacted>" else quoted(values[key], capacity)
        if "resource" in texts:
            row["resourceRedacted"] = row["resource"] is None
        for key in integers:
            row[key] = integer(values[key], (1 << 32)-1 if key == "errno" else (1 << 64)-1)
        for key in bools:
            row[key] = boolean(values[key])
        for key in floats:
            if re.fullmatch(r"[0-9]+(?:\.[0-9]+)?(?:[eE][+-]?[0-9]+)?", values[key]) is None:
                raise ValueError("invalid stored ROS quota metadata")
            row[key] = float(values[key])
            if not math.isfinite(row[key]):
                raise ValueError("nonfinite stored ROS quota metadata")
        if values["backend"] not in ("ros1", "ros2"):
            raise ValueError("unknown actual ROS row backend")
        row["backend"] = values["backend"]
        if trace and current_trace:
            expected_reason = ROS_ERROR_REASONS.get(row["errno"], "unclassified") if row["result_known"] else "unobserved"
            if values["reason"] != expected_reason:
                raise ValueError("ROS trace reason differs from the observed result")
            row["reason"] = values["reason"]
            if row["resource"] is not None:
                raw_resource = base64.b64decode(row["resource"]["bytesBase64"], validate=True)
                if raw_resource and re.fullmatch(rb"/[A-Za-z0-9_/]*", raw_resource) is None:
                    raise ValueError("ROS trace resource is not public name metadata")
        if client_metadata:
            if trace:
                if (row["op"]["truncated"] or row["op"]["text"] != "service.available" or
                        row["function"]["truncated"] or row["function"]["text"] not in ("client.features", "client.service_available") or
                        row["source_alias"]["truncated"] or re.fullmatch(r"[A-Za-z0-9_.-]{1,255}", row["source_alias"]["text"]) is None or
                        row["source_alias"]["text"] in (".", "..") or row["source_alias"]["text"] == row["alias"]["text"]):
                    raise ValueError("optional client metadata has no exact independent source/operation")
                if "client_features" in row and (row["function"]["text"] != "client.features" or not row["result_known"] or row["errno"] or
                        row["client_features"] not in (0, 11 if row["backend"] == "ros1" else 7)):
                    raise ValueError("client feature display is not a successful actual backend feature observation")
            elif row["kind"] != 1 or not 0 < row["client_bindings"] <= 65536:
                raise ValueError("optional client state requires a bounded nonempty session ledger")
        if calls:
            if (not row["calls"] or row["errors"] > row["calls"] or (not row["saturated"] and row["incomplete"] > row["calls"]-row["errors"]) or row["timed"] > row["calls"] or
                    not row["unresolved"] and (not row["instance"] or not row["generation"]) or
                    not row["timed"] and any(row[k] for k in ("total_ns", "min_ns", "max_ns")) or
                    row["timed"] and (row["min_ns"] > row["max_ns"] or not row["saturated"] and row["max_ns"] > row["total_ns"])):
                raise ValueError("inconsistent ROS interface timing counters")
            # Saturated totals are lower bounds, not precise averages/rates.
            row["callsPerSecond"] = float(row["calls"])*1e9/row["window_ns"] if row["window_ns"] and not row["saturated"] else None
            row["meanNanoseconds"] = float(row["total_ns"])/row["timed"] if row["timed"] and not row["saturated"] else None
        if not trace and not calls:
            wanted = {1} if selected == "sessions" else {2} if selected == "queues" else {0, 1, 2} if selected == "stats" else {0}
            if row["kind"] not in wanted or not row["instance"] or not row["generation"]:
                raise ValueError("ROS metadata row kind/instance differs")
        if options["backend"] != "all" and row["backend"] != options["backend"]:
            raise ValueError("ROS backend filter was not applied")
        if "instance" in options and row["instance"] != options["instance"]:
            raise ValueError("ROS instance filter was not applied")
        for request, key in (("module", "module"), ("alias", "alias"), ("function", "function"), ("operation", "op")):
            if request in options and (row[key]["truncated"] or row[key]["text"] != options[request]):
                raise ValueError("ROS exact text filter was not applied")
        if trace and (row["seq"] <= options.get("after", 0) or rows and row["seq"] <= rows[-1]["seq"] or
                      "error" in options and (not row["result_known"] or row["errno"] != options["error"])):
            raise ValueError("ROS trace cursor/error ordering differs")
        if trace and not row["result_known"]:
            if row["errno"] != 0 or "client_features" in row:
                raise ValueError("unknown ROS result cannot assert an errno or successful feature observation")
            row["errno"] = None
        rows.append(row)
    footer = fields(lines[-1])
    footer_keys = {"total", "next", "more", "gap", "overwritten", "dropped_busy"}
    current_footer = "dropped_sequence" in footer
    if current_footer:
        footer_keys.add("dropped_sequence")
    if calls:
        footer_keys |= {"dropped_full", "dropped_labels"}
    if set(footer) != footer_keys:
        raise ValueError("complete ROS page footer required")
    if trace and rows and current_trace != current_footer:
        raise ValueError("ROS trace row and loss footer schemas differ")
    result = {key: boolean(value) if key in ("more", "gap") else integer(value) for key, value in footer.items()}
    expected_count = min(options["count"], result["total"] if trace else max(0, result["total"]-options["start"]))
    if trace:
        expected_next = rows[-1]["seq"] if rows else options.get("after", 0)
    else:
        expected_next = options["start"]+len(rows) if rows else 0
    if len(rows) != expected_count or result["next"] != expected_next or result["more"] != (result["total"] >
            (len(rows) if trace else options["start"]+len(rows))):
        raise ValueError("ROS page cardinality/cursor is incomplete")
    if calls and (result["gap"] or result["overwritten"] or result.get("dropped_sequence", 0)):
        raise ValueError("interface aggregates cannot use trace ring loss semantics")
    result.update(scope="process-owned", stopId=stop_id, selection=selected, requestedSelection=options["requestedSelection"],
                  rows=rows, start=options["start"], readOnly=True, payloadsRead=False, nativeOperationsIssued=False)
    return result


def breakpoint_condition_suffix(point):
    """Bounded HOST syntax only; the controller validates/evaluates at a real stop."""
    condition = point.get("condition", "")
    if not isinstance(condition, str) or len(condition) > 256 or any(not 32 <= ord(c) < 127 for c in condition):
        raise ValueError("condition requires at most 256 printable ASCII bytes")
    return "" if condition == "" else f" if {condition}"


def breakpoint_ignore_count(point):
    """Translate permanent thresholds; never silently downgrade unsupported policies."""
    breakpoint_condition_suffix(point)
    if "logMessage" in point and point["logMessage"] != "":
        raise ValueError("logMessage breakpoints are not implemented")
    if "hitCondition" not in point or point["hitCondition"] == "":
        return None
    condition = point["hitCondition"]
    match = re.fullmatch(r"(>=|>)\s*(0|[1-9][0-9]{0,19})", condition) if isinstance(condition, str) else None
    if match is None:
        raise ValueError("hitCondition supports only >=N or >N; exact/modulo conditions are unavailable")
    threshold = int(match.group(2))
    if threshold >= (1 << 64):
        raise ValueError("hitCondition exceeds the unsigned 64-bit hit counter")
    if match.group(1) == ">" and threshold == (1 << 64) - 1:
        raise ValueError("hitCondition >UINT64_MAX cannot be represented by the saturating hit counter")
    return max(0, threshold - 1) if match.group(1) == ">=" else threshold


def _run_source_syntax(root):
    """Drive heap parser continuations without recursive Python calls.

    A yielded generator is scheduled, never resumed by its parent. Closing the
    work list deepest first also prevents recursive destruction on bad input.
    """
    work, result = [root], None
    try:
        while work:
            try:
                child = work[-1].send(result)
            except StopIteration as completed:
                work.pop()
                result = completed.value
            else:
                work.append(child)
                result = None
        return result
    finally:
        while work:
            work.pop().close()


def _parse_source_selector(expression, start=0, primary_only=False):
    """Parse already-checked syntax DATA; return its end and selector shape.

    The explicit continuation driver owns nesting. A primary-only entry leaves
    postfix/operators for the scalar parser that owns the surrounding operand.
    This does not select a frame, type, guest address or read transaction.
    """
    cursor, steps, terminal_builtin = start, 0, False

    def space():
        nonlocal cursor
        while cursor < len(expression) and expression[cursor] == " ":
            cursor += 1

    def identifier(numeric_member=False):
        nonlocal cursor
        if cursor == len(expression):
            raise ValueError("source expression identifier required")
        first = expression[cursor]
        numeric = numeric_member and "0" <= first <= "9"
        if not numeric and first != "_" and not ("a" <= first <= "z" or "A" <= first <= "Z"):
            raise ValueError("source expression identifier required")
        cursor += 1
        while cursor < len(expression):
            char = expression[cursor]
            if numeric:
                valid = "0" <= char <= "9"
            else:
                valid = char == "_" or "a" <= char <= "z" or "A" <= char <= "Z" or "0" <= char <= "9"
            if not valid:
                break
            cursor += 1

    def add_steps(count):
        nonlocal steps
        steps += count

    def primary(depth):
        nonlocal cursor, terminal_builtin
        space()
        if cursor == len(expression):
            raise ValueError("source expression operand required")
        if expression[cursor] == "(":
            cursor += 1
            (yield unary(depth + 1))
            space()
            if cursor == len(expression) or expression[cursor] != ")":
                raise ValueError("source expression closing parenthesis required")
            cursor += 1
            return
        begin = cursor
        identifier()
        # Namespace separators and root segments are adjacent in the actual
        # C++ grammar. Validate before normalization; "ns ::p"/"ns:: p" fail.
        while cursor < len(expression) and expression[cursor] == ":":
            if not expression.startswith("::", cursor):
                raise ValueError("source expression namespace separator malformed")
            cursor += 2
            identifier()
        root = expression[begin:cursor]
        if root in ("len", "cap"):
            space()
            if cursor < len(expression) and expression[cursor] == "(":
                cursor += 1
                (yield unary(depth + 1))
                if terminal_builtin:
                    raise ValueError("Go builtin argument requires one producer reference")
                space()
                if cursor == len(expression) or expression[cursor] != ")":
                    raise ValueError("Go builtin closing parenthesis required")
                cursor += 1
                add_steps(1)
                terminal_builtin = True

    def postfix(depth):
        nonlocal cursor
        (yield primary(depth))
        while True:
            space()
            if cursor == len(expression):
                return
            char = expression[cursor]
            if terminal_builtin and char in ".[-":
                raise ValueError("Go builtin scalar has no source postfix")
            if expression.startswith(".*", cursor):
                add_steps(1)
                cursor += 2
            elif char in (".", "-"):
                arrow = char == "-"
                if arrow and not expression.startswith("->", cursor):
                    raise ValueError("source expression arrow malformed")
                add_steps(2 if arrow else 1)
                cursor += 2 if arrow else 1
                space()
                identifier(numeric_member=True)
            elif char == "[":
                add_steps(1)
                cursor += 1
                space()
                start = cursor
                if cursor < len(expression) and expression[cursor] == "-":
                    cursor += 1
                digits = cursor
                while cursor < len(expression) and "0" <= expression[cursor] <= "9":
                    cursor += 1
                if cursor == digits or cursor - digits > 1 and expression[digits] == "0":
                    raise ValueError("source expression canonical decimal index required")
                # Canonical i64 indices cannot have more than 19 digits.
                # Reject by semantic width before Python's decimal-int limit.
                if cursor - digits > 19:
                    raise ValueError("source expression index exceeds signed 64-bit range")
                index = int(expression[start:cursor])
                if not -(1 << 63) <= index < (1 << 63):
                    raise ValueError("source expression index exceeds signed 64-bit range")
                space()
                if cursor == len(expression) or expression[cursor] != "]":
                    raise ValueError("source expression closing bracket required")
                cursor += 1
            else:
                return  # An owning primary alone consumes its closing ')'.

    def unary(depth):
        nonlocal cursor
        space()
        if cursor == len(expression):
            raise ValueError("source expression operand required")
        if expression[cursor] != "*":
            (yield postfix(depth))
            return
        cursor += 1
        (yield unary(depth + 1))  # Postfix binds before this dereference: *p[1].
        if terminal_builtin:
            raise ValueError("Go builtin scalar cannot be dereferenced")
        add_steps(1)

    _run_source_syntax(primary(0) if primary_only else unary(0))
    return cursor, steps, terminal_builtin


def validate_source_expression(expression):
    """Admit read-only selector syntax DATA; runtime read/packet quotas differ."""
    if (not isinstance(expression, str) or not expression
            or any(not 32 <= ord(char) < 127 for char in expression)):
        raise ValueError("printable ASCII read-only source expression required")
    cursor, _, _ = _parse_source_selector(expression)
    if cursor != len(expression):
        raise ValueError("source expression has unsupported trailing tokens")
    # Normalize spaces only after the complete selector grammar accepts them.
    return expression.replace(" ", "")


def validate_source_evaluation_expression(expression):
    """Admit read-only scalar syntax DATA before any broker I/O.

    Selector-only queries retain their established grammar and normalization.
    Scalar expressions keep their original spaces (Rust `as`, builtin types,
    character literals). This parser never evaluates, reads or creates a
    pointer; type, arithmetic and coherent guest-copy checks remain in the VM.
    """
    try:
        normalized = validate_source_expression(expression)
        # The scalar parser reserves a root sizeof token even when a selector
        # parser could read it as an identifier. Preserve keyword prefixes.
        if re.match(r"[*(]*sizeof(?:$|[^A-Za-z_0-9])", normalized):
            raise ValueError("sizeof requires its complete scalar operand")
        return normalized
    except ValueError:
        pass
    if (not isinstance(expression, str) or not expression
            or any(not 32 <= ord(char) < 127 for char in expression)):
        raise ValueError("printable ASCII read-only source expression required")
    numeric_types = {
        "float", "f32", "float32", "double", "f64", "float64", "bool", "_Bool",
        "char8_t", "char16_t", "char32_t", "char", "signed char", "i8", "int8", "unsigned char", "u8", "uint8", "byte",
        "short", "short int", "i16", "int16", "unsigned short", "u16", "uint16",
        "int", "signed int", "i32", "int32", "rune", "unsigned", "unsigned int", "u32", "uint32",
        "long long", "long long int", "i64", "int64", "unsigned long long", "u64", "uint64",
        "long", "long int", "isize", "intptr_t", "unsigned long", "usize", "uintptr_t", "size_t", "uint",
    }
    # Expand only the standard finite integer-specifier combinations, in any
    # order. The Zig-specific set below remains separate.
    from itertools import permutations
    for sign in ((), ("signed",), ("unsigned",)):
        for words in (("char",), ("int",), ("short",), ("short", "int"),
                      ("long",), ("long", "int"), ("long", "long"), ("long", "long", "int")):
            numeric_types.update(" ".join(order) for order in permutations(sign + words))
    numeric_types.add("signed")
    zig_types = {"i8", "u8", "i16", "u16", "i32", "u32", "i64", "u64", "isize", "usize", "f32", "f64"}
    operators = (("or", 1), ("and", 2), ("||", 1), ("&&", 2), ("|", 3), ("^", 4), ("&^", 10), ("&", 5),
                 ("==", 6), ("!=", 6), ("<=", 7), (">=", 7), ("<<", 8), (">>", 8),
                 ("<", 7), (">", 7), ("+", 9), ("-", 9), ("*", 10), ("/", 10), ("%", 10))
    decimal_digits = r"[0-9](?:['_]?[0-9])*"
    cursor, nodes = 0, 0

    def space():
        nonlocal cursor
        while cursor < len(expression) and expression[cursor] == " ":
            cursor += 1

    def consume(token):
        nonlocal cursor
        space()
        if expression.startswith(token, cursor):
            cursor += len(token)
            return True
        return False

    def named_open(name, opening):
        nonlocal cursor
        saved = cursor
        if consume(name) and consume(opening):
            return True
        cursor = saved
        return False

    def typename(text):
        # Keep word boundaries. The printable-ASCII gate above remains in force.
        return " ".join(text.split())

    def builtin_close(start, closing):
        end = start
        while end < len(expression) and expression[end] != closing:
            char = expression[end]
            if char != " " and char != "_" and not char.isalnum():
                return -1  # A nested operand is not a builtin type spelling.
            end += 1
        return end if end < len(expression) else -1

    def finite_u64(digits, base):
        significant = digits.lstrip("0") or "0"
        # These limits come from the exact unsigned 64-bit numeric carrier.
        if len(significant) > {2: 64, 8: 22, 10: 20, 16: 16}[base]:
            raise ValueError("source integer literal exceeds unsigned 64-bit range")
        value = int(significant, base)
        if value >= 1 << 64:
            raise ValueError("source integer literal exceeds unsigned 64-bit range")
        return value

    def rust_candidate(start):
        # Avoid quadratic regex backtracking on long non-Rust radix tokens.
        # Only an exact suffix and valid radix alphabet reach that same grammar.
        end = start
        while end < len(expression):
            char = expression[end]
            if char.isalnum() or char in "_'." or (char in "+-" and end > start and expression[end-1] in "eE"):
                end += 1
            else:
                break
        suffix = re.compile(r"(?:[iu](?:8|16|32|64|size)|f32|f64)$").search(expression, start, end)
        if suffix is None:
            return False
        body = start
        radix = expression[start:start+2]
        allowed = "0123456789_.eE+-"
        if radix in ("0x", "0b", "0o"):
            body += 2
            allowed = {"0x": "0123456789abcdefABCDEF_", "0b": "01_", "0o": "01234567_"}[radix]
        return all(expression[index] in allowed for index in range(body, suffix.start()))

    def append():
        nonlocal nodes
        nodes += 1

    def require(token):
        if not consume(token):
            raise ValueError("source scalar expression delimiter required")

    def selector(text):
        normalized = validate_source_expression(text.strip())
        # A scalar leaf starts with a producer identifier. Unary dereference
        # is handled below so arithmetic can never manufacture a read plan.
        if not re.match(r"[A-Za-z_]", normalized):
            raise ValueError("source scalar reference requires a producer name")
        append()
        return normalized.count(".") + normalized.count("->") * 2 + normalized.count("[")

    def postfix(steps):
        nonlocal cursor
        changed = False
        while True:
            space()
            if expression.startswith(".*", cursor):
                cursor += 2
                cost = 1
            elif expression.startswith("->", cursor) or expression.startswith(".", cursor):
                cost = 2 if expression.startswith("->", cursor) else 1
                cursor += cost
                space()
                member = re.compile(r"(?:[0-9]+|[A-Za-z_][A-Za-z_0-9]*)").match(expression, cursor)
                if member is None:
                    raise ValueError("source scalar reference member required")
                cursor += len(member[0])
            elif expression.startswith("[", cursor):
                cursor += 1
                end = expression.find("]", cursor)
                token = expression[cursor:end].strip() if end >= 0 else ""
                if not re.fullmatch(r"-?(?:0|[1-9][0-9]*)", token):
                    raise ValueError("source scalar reference canonical decimal index required")
                if len(token.removeprefix("-")) > 19 or not -(1 << 63) <= int(token) < (1 << 63):
                    raise ValueError("source scalar reference index exceeds signed 64-bit range")
                cursor = end + 1
                cost = 1
            else:
                break
            steps += cost
            changed = True
        if changed:
            append()
        return steps

    def character(start):
        # Shared bounded ASCII token grammar, also used by sizeof's delimiter
        # probe. Numeric escapes consume their longest allowed digit sequence.
        prefix = next((p for p in ("u8", "u", "U") if expression.startswith(p + "'", start)), "")
        width = {"u8": 8, "u": 16, "U": 32}.get(prefix, 0)
        pos = start + len(prefix) + 1
        universal = False
        if pos >= len(expression):
            raise ValueError("character literal operand required")
        char = expression[pos]
        pos += 1
        if char == "\\":
            if pos >= len(expression):
                raise ValueError("character literal escape required")
            escaped = expression[pos]
            pos += 1
            if not width and escaped == "u" and expression[pos:pos + 1] == "{":
                universal = True
                pos += 1
                digits = ""
                while pos < len(expression) and expression[pos] != "}":
                    c = expression[pos]
                    pos += 1
                    if c == "_" and digits:
                        continue
                    if c not in "0123456789abcdefABCDEF" or len(digits) == 6:
                        raise ValueError("finite Rust Unicode escape required")
                    digits += c
                if not digits or pos >= len(expression):
                    raise ValueError("complete Rust Unicode escape required")
                pos += 1
                value = int(digits, 16)
            elif width and escaped in "uU":
                universal = True
                count = 4 if escaped == "u" else 8
                digits = expression[pos:pos + count]
                if len(digits) != count or any(c not in "0123456789abcdefABCDEF" for c in digits):
                    raise ValueError("fixed Unicode character escape requires complete hex digits")
                value = int(digits, 16)
                pos += count
            elif escaped == "x" or escaped in "01234567":
                begin = pos if escaped == "x" else pos - 1
                pos = begin
                digits = "0123456789abcdefABCDEF" if escaped == "x" else "01234567"
                while pos < len(expression) and expression[pos] in digits:
                    if escaped != "x" and pos - begin == 3:
                        break
                    pos += 1
                if pos == begin:
                    raise ValueError("numeric character escape requires digits")
                value = finite_u64(expression[begin:pos], 16 if escaped == "x" else 8)
            else:
                simple = {"a": 7, "b": 8, "f": 12, "n": 10, "r": 13, "t": 9, "v": 11,
                          "\\": 92, "'": 39, '"': 34, "?": 63}
                if escaped not in simple:
                    raise ValueError("unsupported character literal escape")
                value = simple[escaped]
        else:
            if char in "'\n\r":
                raise ValueError("unsupported character literal character")
            value = ord(char)
        limit = (1 << width) - 1 if width else 0x10ffff if universal else 127
        if (value > limit or (universal and (value > 0x10ffff or 0xd800 <= value <= 0xdfff
                                               or (width == 8 and value >= 128)))
                or pos >= len(expression) or expression[pos] != "'"):
            raise ValueError("one bounded ASCII character value required")
        return pos + 1

    def primary(depth):
        nonlocal cursor
        space()
        if cursor == len(expression):
            raise ValueError("source scalar expression operand required")
        builtin = re.compile(r"(?:len|cap)\s*\(").match(expression, cursor)
        if builtin:
            cursor, _, _ = _parse_source_selector(expression, cursor, primary_only=True)
            append()
            return None  # A builtin scalar never gains selector postfix syntax.
        if re.compile(r"sizeof\b").match(expression, cursor):
            cursor += 6
            if not consume("("):
                (yield unary(depth + 1))
                append()
                return None
            end = builtin_close(cursor, ")")
            if end >= 0 and typename(expression[cursor:end]) in numeric_types:
                cursor = end + 1
            else:
                (yield parse(1, depth + 1))
                require(")")
            append()
            return None
        for name, opening, closing, types in (("@as", "(", ",", zig_types), ("static_cast", "<", ">", numeric_types)):
            if named_open(name, opening):
                end = expression.find(closing, cursor)
                if end < 0 or typename(expression[cursor:end]) not in types:
                    raise ValueError("only builtin numeric conversions are available")
                cursor = end + 1
                if name == "static_cast":
                    require("(")
                (yield parse(1, depth + 1))
                require(")")
                append()
                return None
        if consume("("):
            end = builtin_close(cursor, ")")
            if end >= 0 and typename(expression[cursor:end]) in numeric_types:
                cursor = end + 1
                (yield unary(depth + 1))
                append()
                return None
            reference_steps = (yield parse(1, depth + 1))
            require(")")
            return postfix(reference_steps) if reference_steps is not None else None
        name = re.compile(r"[A-Za-z_][A-Za-z_0-9]*").match(expression, cursor)
        if name:
            saved = cursor
            cursor += len(name[0])
            if name[0] in numeric_types and consume("("):
                (yield parse(1, depth + 1))
                require(")")
                append()
                return None
            if name[0] in ("true", "false"):
                append()
                return None
            cursor = saved
        if expression[cursor] == "'" or any(expression.startswith(p + "'", cursor) for p in ("u8", "u", "U")):
            cursor = character(cursor)
            append()
            return None
        if expression[cursor].isdigit() or expression[cursor] == ".":
            # Admission is a union of finite language spellings, not CU
            # authority. The VM reparses in the real selected Rust frame.
            rust_digits = r"[0-9][0-9_]*"
            rust_suffix = r"(?:[iu](?:8|16|32|64|size)|f32|f64)"
            rust_real = rf"(?:{rust_digits}\.[0-9][0-9_]*(?:[eE][+-]?_*{rust_digits})?|{rust_digits}[eE][+-]?_*{rust_digits})"
            rust_number = (re.compile(rf"(?P<content>0x[0-9a-fA-F_]*[0-9a-fA-F][0-9a-fA-F_]*|0b[01_]*[01][01_]*|0o[0-7_]*[0-7][0-7_]*|{rust_real}|{rust_digits})(?P<suffix>{rust_suffix})(?![A-Za-z0-9_\'.])").match(expression, cursor) if rust_candidate(cursor) else None)
            if rust_number and rust_number["content"].startswith(("0x", "0b", "0o")) and rust_number["suffix"] in ("f32", "f64"):
                rust_number = None  # hex f32/f64 may be digits, never a radix float suffix
            if rust_number:
                content = rust_number["content"].replace("_", "")
                suffix = rust_number["suffix"] or ""
                radix = {"0x": 16, "0b": 2, "0o": 8}.get(content[:2], 10)
                floating = suffix in ("f32", "f64") or radix == 10 and ("." in content or "e" in content.lower())
                if floating:
                    if radix != 10 or suffix and suffix not in ("f32", "f64"):
                        raise ValueError("finite Rust floating suffix required")
                    number = float(content)
                    if not math.isfinite(number):
                        raise ValueError("finite Rust floating literal required")
                    # Rust permits a floating literal to round to signed zero.
                    # This suffix union admits syntax; the selected CU and
                    # target-precision value remain authoritative in the VM.
                    if suffix == "f32":
                        try:
                            packed = struct.pack("!f", number)
                        except OverflowError:
                            raise ValueError("finite Rust float32 literal required") from None
                        narrowed = struct.unpack("!f", packed)[0]
                        if not math.isfinite(narrowed):
                            raise ValueError("finite Rust float32 literal required")
                elif finite_u64(content[2:] if radix != 10 else content, radix) >= 1 << 64:
                    raise ValueError("Rust literal exceeds finite 64-bit carrier")
                cursor += len(rust_number[0])
                append()
                return None
            real = re.compile(rf"(?:(?:{decimal_digits}\.(?:{decimal_digits})?|\.{decimal_digits})(?:[eE][+-]?{decimal_digits})?|{decimal_digits}[eE][+-]?{decimal_digits})[fF]?").match(expression, cursor)
            if real:
                literal = real[0]
                normalized = literal.rstrip("fF").replace("_", "").replace("'", "")
                number = float(normalized)
                if not math.isfinite(number):
                    raise ValueError("finite source float literal required")
                significand = re.split("[eE]", normalized, maxsplit=1)[0]
                nonzero = any(c in "123456789" for c in significand)
                if number == 0.0 and nonzero:
                    raise ValueError("source float literal underflows its target")
                if literal[-1] in "fF":
                    # Nearest-even binary32 overflows at 2**128 - 2**103.
                    # A binary64 parse can round a just-below decimal onto this
                    # exact boundary. Compare its original decimal only there,
                    # keeping finite values that round to FLT_MAX available.
                    overflow = (1 << 128) - (1 << 103)
                    if number > overflow or (number == overflow and Decimal(normalized) >= overflow):
                        raise ValueError("finite source float32 literal required")
                    underflow = math.ldexp(1.0, -150)
                    if number < underflow and nonzero:
                        raise ValueError("source float32 literal underflows its target")
                    if number == underflow and Decimal(normalized) <= Decimal.from_float(underflow):
                        raise ValueError("source float32 literal underflows its target")
                cursor += len(literal)
                append()
                return None
            number = re.compile(r"(?:0[xX]_?[0-9a-fA-F](?:[0-9a-fA-F]|['_](?=[0-9a-fA-F]))*|0[bB]_?[01](?:[01]|['_](?=[01]))*|0[oO]_?[0-7](?:[0-7]|['_](?=[0-7]))*|[0-9](?:[0-9]|['_](?=[0-9]))*)(?:[uU](?:ll|LL|[lL])?|(?:ll|LL|[lL])[uU]?)?").match(expression, cursor)
            if number is None:
                raise ValueError("source numeric literal required")
            literal = number[0]
            digits = re.sub(r"[uUlL]+$", "", literal).replace("_", "").replace("'", "")
            base = 16 if digits[:2].lower() == "0x" else 2 if digits[:2].lower() == "0b" else 8 if digits[:2].lower() == "0o" or len(digits) > 1 and digits[0] == "0" else 10
            if finite_u64(digits[2:] if digits[:2].lower() in ("0x", "0b", "0o") else digits, base) >= 1 << 64:
                raise ValueError("source integer literal exceeds unsigned 64-bit range")
            cursor += len(literal)
            append()
            return None
        start, brackets = cursor, 0
        while cursor < len(expression):
            char = expression[cursor]
            if not brackets and char == " ":
                look = cursor
                while look < len(expression) and expression[look] == " ":
                    look += 1
                if re.compile(r"(?:as |(?:and|or)\b)").match(expression, look):
                    break
                cursor = look
                continue
            if not brackets and expression.startswith((".*", "->"), cursor):
                cursor += 2
                continue
            if char == "[":
                brackets += 1
            elif char == "]":
                if not brackets:
                    break
                brackets -= 1
            if not brackets and expression.startswith("::", cursor):
                cursor += 2
                continue
            if not brackets and char in "():+*/%<>?,=!&^|~-":
                break
            cursor += 1
        return selector(expression[start:cursor])

    def unary(depth):
        space()
        if expression.startswith(("++", "--"), cursor):
            raise ValueError("source increment/decrement is unavailable")
        if consume("*"):
            steps = (yield unary(depth + 1))
            if steps is None:
                raise ValueError("source dereference requires a producer reference")
            append()
            return steps + 1
        for prefix in ("+", "-", "~", "!"):
            if consume(prefix):
                (yield unary(depth + 1))
                append()
                return None
        return (yield primary(depth))

    def parse(minimum, depth):
        nonlocal cursor
        reference_steps = (yield unary(depth + 1))
        while True:
            space()
            if minimum <= 11 and expression.startswith("as ", cursor):
                cursor += 3
                space()
                name = re.compile(r"[A-Za-z_][A-Za-z_0-9]*").match(expression, cursor)
                if name is None or name[0] not in numeric_types:
                    raise ValueError("only builtin numeric conversions are available")
                cursor += len(name[0])
                append()
                reference_steps = None
                continue
            if expression.startswith(("++", "--"), cursor):
                raise ValueError("source increment/decrement is unavailable")
            # Lexical recognition carries no language authority: the backend
            # checks the selected frame's genuine CU/producer language.
            candidate = next(((token, rank) for token, rank in operators
                              if expression.startswith(token, cursor) and
                              (token not in ("and", "or") or
                               not re.compile(r"[A-Za-z_0-9]").match(expression, cursor + len(token)))), None)
            if candidate is None or candidate[1] < minimum:
                break
            cursor += len(candidate[0])
            (yield parse(candidate[1] + 1, depth + 1))
            append()
            reference_steps = None
        if minimum == 1 and consume("?"):
            (yield parse(1, depth + 1))
            require(":")
            (yield parse(1, depth + 1))
            append()
            reference_steps = None
        return reference_steps

    _run_source_syntax(parse(1, 0))
    space()
    if cursor != len(expression):
        raise ValueError("source scalar expression has unsupported trailing tokens")
    return expression.strip()

def _validate_source_metadata_label(label):
    """Count the formatter's original bytes without unescaping display text.

    escaped_metadata_text emits <=4096 input bytes: printable ASCII except
    quote/backslash verbatim, those two as two-byte escapes, and all remaining
    bytes as lowercase fixed-width \\xHH. A truncation suffix is extra only
    after exactly 4096 original bytes. No decoded label becomes a command,
    expression, path or address; this only bounds a display field.
    """
    input_limit = 4096
    truncated = "... (truncated)"
    if len(label) > 4 * input_limit + len(truncated):
        raise ValueError("source-variable label exceeds its bound")
    cursor, input_bytes = 0, 0
    while cursor < len(label):
        if input_bytes == input_limit:
            if label[cursor:] == truncated:
                return
            raise ValueError("source-variable label exceeds its bound")
        char = label[cursor]
        if char == "\\":
            if len(label) - cursor < 2:
                raise ValueError("malformed escaped source-variable label")
            escaped = label[cursor + 1]
            if escaped in ('\\', '"'):
                cursor += 2
            elif escaped == "x" and len(label) - cursor >= 4:
                first, second = label[cursor + 2], label[cursor + 3]
                # The public CPO uses hex<false,true>(unsigned char): two
                # lowercase digits, only for C0/DEL/non-ASCII source bytes.
                if (first not in "0123456789abcdef" or second not in "0123456789abcdef"
                        or not (first in "0189abcdef" or (first == "7" and second == "f"))):
                    raise ValueError("malformed escaped source-variable label")
                cursor += 4
            else:
                raise ValueError("malformed escaped source-variable label")
        elif 32 <= ord(char) < 127 and char != '"':
            cursor += 1
        else:
            raise ValueError("unescaped source-variable control byte")
        input_bytes += 1


def validate_source_evaluation_reply(text, expected_stop, expected_thread=None):
    """Check the detached print packet before publishing its copied display.

    Values/objects/origin receipts remain opaque text. This check grants no
    expression, memory or frame authority; genuine pre/post status is required.
    """
    unsigned_id(expected_stop, "source stop identifier")
    if (not isinstance(text, str) or not text.endswith("\n")
            or len(text.encode("utf-8")) > MAX_REPLY
            or any(not 32 <= ord(char) < 127 for char in text if char != "\n")):
        raise ValueError("malformed source-evaluation reply")
    lines = text[:-1].split("\n")
    match = SOURCE_STOP_RE.fullmatch(lines[0]) if lines else None
    object_header = re.fullmatch(r"source-value stop=([0-9]{1,20}) name=(.+)", lines[0]) if lines else None
    identity = match or object_header
    if (identity is None or int(identity.group(1)) != expected_stop or len(lines) < 2
            or any(not line.strip() or line == "source-stop" or line.startswith(("source-stop ", "source-value stop=", "source-type stop=")) for line in lines[1:])):
        raise ValueError("source-evaluation reply belongs to a different or unidentified stop")
    if object_header is not None:
        if (len(lines) < 3 or lines[-1] != "source-value end" or not object_header[2].strip()
                or any(line in ("source-value end", "source-type end") for line in lines[1:-1])):
            raise ValueError("source-object display is incomplete or contains duplicate trailers")
    elif any(line in ("source-value end", "source-type end") for line in lines[1:]):
        raise ValueError("source numeric packet contains an unrelated object trailer")
    if expected_thread is not None:
        unsigned_id(expected_thread, "source participant identifier")
    origins = [line for line in lines[1:] if line.startswith("source-origin ")]
    if len(origins) > 1:
        raise ValueError("duplicate source-origin display receipt")
    for line in origins:
        origin = re.fullmatch(r"source-origin stop=([0-9]{1,20}) thread=([0-9]{1,20}) .+", line)
        if (origin is None or int(origin[1]) != expected_stop or int(origin[2]) >= 1 << 64
                or expected_thread is not None and int(origin[2]) != expected_thread):
            raise ValueError("source-origin display belongs to a different stop or participant")


def source_float_display(match):
    """Check detached decimal and IEEE carrier agree; grant display only.

    Decimal ratios are rounded once with IEEE ties to even. Going through the
    host binary64 before packing binary32 can double-round midpoint neighbors.
    NaN text carries its class only: its sign and payload stay in copied bits.
    Legacy bits-only packets retain their opaque spelling.
    """
    width, hexadecimal, spelling = match.groups()
    width = int(width)
    if len(hexadecimal) > width // 4:
        raise ValueError("source float bits exceed their actual width")
    bits = int(hexadecimal, 16)
    if spelling is None:
        return None
    fraction = 23 if width == 32 else 52
    exponent_bits = 8 if width == 32 else 11
    exponent_mask = (1 << exponent_bits) - 1
    exponent = (bits >> fraction) & exponent_mask
    payload = bits & ((1 << fraction) - 1)
    sign = bits >> (width - 1)
    if spelling in ("nan", "-nan"):
        if exponent != exponent_mask or payload == 0:
            raise ValueError("source NaN spelling disagrees with its actual bits")
        return spelling
    if spelling in ("inf", "-inf"):
        if exponent != exponent_mask or payload != 0 or sign != spelling.startswith("-"):
            raise ValueError("source infinity spelling disagrees with its actual bits")
        return spelling
    if re.fullmatch(r"-?(?:0|[1-9][0-9]{0,23})(?:\.[0-9]{1,24})?"
                    r"(?:[eE][+-]?[0-9]{1,4})?", spelling) is None:
        raise ValueError("malformed bounded source floating display")
    if exponent == exponent_mask:
        raise ValueError("finite source spelling disagrees with its actual bits")
    decimal = Decimal(spelling)
    decimal_sign = int(decimal.is_signed())
    if not decimal:
        rounded = decimal_sign << (width - 1)
    else:
        minimum, maximum, bias = (-126, 127, 127) if width == 32 else (-1022, 1023, 1023)
        # Reject huge exponents before materializing an unbounded power of ten.
        low, high = (-46, 38) if width == 32 else (-324, 308)
        if not low <= decimal.adjusted() <= high:
            raise ValueError("source decimal overflows or underflows its actual width")
        numerator, denominator = decimal.copy_abs().as_integer_ratio()
        power = numerator.bit_length() - denominator.bit_length()
        if ((power >= 0 and numerator < denominator << power)
                or (power < 0 and numerator << -power < denominator)):
            power -= 1
        effective_power = max(power, minimum)
        scale = effective_power - fraction
        if scale >= 0:
            denominator <<= scale
        else:
            numerator <<= -scale
        significand, remainder = divmod(numerator, denominator)
        if 2 * remainder > denominator or (2 * remainder == denominator and significand & 1):
            significand += 1
        if significand == 0:
            raise ValueError("nonzero source decimal underflows its actual width")
        if significand >= 1 << (fraction + 1):
            significand >>= 1
            effective_power += 1
        if effective_power > maximum:
            raise ValueError("finite source decimal overflows its actual width")
        if significand < 1 << fraction:
            rounded = significand
        else:
            rounded = ((effective_power + bias) << fraction) | (significand - (1 << fraction))
        rounded |= decimal_sign << (width - 1)
    if rounded != bits:
        raise ValueError("source decimal disagrees with its actual IEEE bits")
    return spelling


def source_evaluation_display(text):
    """Project bounded copied scalar roots into DAP display fields only.

    Called after the complete packet and real pre/post stop have been checked.
    Compound/unknown packets keep their opaque display. No query, expression,
    address or expansion authority is derived from these formatter labels.
    """
    body = {"result": text.rstrip("\n"), "variablesReference": 0,
            "presentationHint": {"attributes": ["readOnly"]}}
    rows = text.rstrip("\n").split("\n")
    numeric_stop = SOURCE_STOP_RE.fullmatch(rows[0]) if rows else None
    if numeric_stop is not None:
        stop = int(numeric_stop[1])
        validate_source_evaluation_reply(text, stop)
        values = [line for line in rows[1:] if not line.startswith("source-origin ")]
        if len(values) == 1 and re.fullmatch(r"source (?:parameter|local) [A-Za-z_][A-Za-z0-9_]{0,127} type=.+ = (?:[iu](?:8|16|32|64)=|bool=|f(?:32|64) bits=0x).+", values[0]):
            # The current frame and complete pre/post stop were checked by the
            # caller. Decode this detached single scalar, retaining its producer
            # type label; a label never becomes a read or expansion capability.
            packet = rows[0] + "\n" + values[0] + "\n"
            value, = parse_source_values(packet, stop)
            floating = SOURCE_FLOAT_RE.fullmatch(values[0].rsplit(" = ", 1)[1])
            if floating is not None:
                if floating.group(3) is None:
                    return body
                display = value["value"]
            else:
                display = value["value"]
            body.update(result=display, type=value["type"])
        return body
    if len(rows) != 3 or not rows[0].startswith("source-value stop=") or rows[-1] != "source-value end":
        return body
    scalar = re.fullmatch(r"(object|\$(?:len|cap|expression)): type=(bool|float|double), "
                          r"offset=0, bytes=(1|2|4|8), value=(.{1,64})", rows[1])
    if scalar is not None:
        label, kind, size, spelling = scalar.groups()
        if label == "object" and re.fullmatch(
                r"source-value stop=[0-9]{1,20} name=[A-Za-z_][A-Za-z0-9_]{0,127}", rows[0]) is None:
            return body
        if label not in ("$expression", "object") or int(size) != {"bool": 1, "float": 4, "double": 8}[kind]:
            raise ValueError("copied scalar display has an inconsistent type or width")
        if kind == "bool":
            if spelling not in ("true", "false"):
                raise ValueError("copied Boolean display requires its actual truth spelling")
        elif spelling not in ("inf", "-inf", "nan", "-nan"):
            # Preserve the formatter's spelling, including -0 and IEEE special
            # values. NaN text supplies no sign/payload bits or other authority.
            # Shortest FLT_MAX decimals can exceed its exact mathematical value
            # while still rounding to FLT_MAX; validate the actual IEEE width.
            if re.fullmatch(r"-?(?:0|[1-9][0-9]{0,23})(?:\.[0-9]{1,24})?"
                            r"(?:[eE][+-]?[0-9]{1,4})?", spelling) is None:
                raise ValueError("malformed bounded copied floating display")
            number = float(spelling)
            if not math.isfinite(number):
                raise ValueError("finite copied decimal overflows binary64")
            if kind == "float":
                try:
                    number = struct.unpack("!f", struct.pack("!f", number))[0]
                except OverflowError:
                    raise ValueError("finite copied decimal overflows binary32") from None
                if not math.isfinite(number):
                    raise ValueError("finite copied decimal overflows binary32")
            if number == 0.0 and Decimal(spelling) != 0:
                raise ValueError("nonzero copied decimal underflows its actual IEEE width")
        body.update(result=spelling, type=kind)
        return body
    if rows[1].startswith(tuple(f"{label}: type={kind}," for label in ("object", "$len", "$cap", "$expression")
                                for kind in ("bool", "float", "double"))):
        raise ValueError("malformed bounded copied scalar display")
    # Only canonical copied primitives emitted by the controller are admitted.
    # Long carries its explicit guest width; labels never supply ABI/type facts.
    integer_types = {
        "int": ((1, 2, 4, 8), False), "unsigned int": ((4,), True),
        "signed integer": ((1, 2, 4, 8), False), "unsigned integer": ((1, 2, 4, 8), True),
        "Rust char": ((4,), True), "char8_t": ((1,), True), "char16_t": ((2,), True), "char32_t": ((4,), True),
        "signed char": ((1,), False), "unsigned char": ((1,), True),
        "short": ((2,), False), "unsigned short": ((2,), True),
        "long": ((4, 8), False), "unsigned long": ((4, 8), True),
        "long long": ((8,), False), "unsigned long long": ((8,), True),
    }
    root = re.fullmatch(r"(object|\$(?:len|cap|expression)): type=(int|unsigned int|signed integer|unsigned integer|"
                        r"Rust char|char8_t|char16_t|char32_t|signed char|unsigned char|short|unsigned short|long|unsigned long|long long|unsigned long long), "
                        r"offset=0, bytes=(1|2|4|8), value=(0|-?[1-9][0-9]{0,19})", rows[1])
    if root is None:
        if rows[1].startswith(tuple(f"{label}: type={kind}," for label in ("object", "$len", "$cap", "$expression")
                                    for kind in integer_types)):
            raise ValueError("malformed finite integer display")
        return body
    label, kind, size, spelling = root.groups()
    if label == "object" and re.fullmatch(
            r"source-value stop=[0-9]{1,20} name=[A-Za-z_][A-Za-z0-9_]{0,127}", rows[0]) is None:
        return body
    if label in ("$len", "$cap") and kind != "int":
        raise ValueError("inconsistent finite integer display type")
    sizes, unsigned = integer_types[kind]
    if int(size) not in sizes:
        raise ValueError("finite integer display requires its canonical primitive width")
    width, value = int(size) * 8, int(spelling)
    lower, upper = (0, (1 << width) - 1) if unsigned else (-(1 << (width - 1)), (1 << (width - 1)) - 1)
    if kind == "Rust char" and (value > 0x10ffff or 0xd800 <= value <= 0xdfff):
        raise ValueError("Rust char requires an actual Unicode scalar")
    if not lower <= value <= upper or label in ("$len", "$cap") and value < 0:
        raise ValueError("finite integer display exceeds its actual width")
    body.update(result=spelling, type="char" if kind == "Rust char" else kind)
    return body


def _summarize_copied_variants(nodes):
    """Bounded summaries of already selected copied DATA, with original views.

    Each nested selection needs its own validated variant-part/active branch.
    No ABI inference, payload selection, selector, pointer follow or query is
    performed. Incomplete payloads retain only the proven outer case name.
    """
    def selected(owner):
        if (owner['variant_role'] or owner['copied_value'] or owner['variant_reason']
                or len(owner['children']) != 1):
            return None
        group = nodes[owner['children'][0]]
        if group['variant_role'] != 'variant-part' or group['variant_reason']:
            return None
        active = [nodes[i] for i in group['children'] if nodes[i]['variant_role'] == 'active-variant']
        if len(active) != 1 or active[0]['variant_reason']:
            return None
        branch = active[0]
        case = branch['name']
        if len(case.encode('utf-8')) > 256:
            return None
        roots = branch['children']
        charge = 1 + len(group['children'])
        # Keep the canonical case wrapper in the expansion tree.
        if len(roots) == 1:
            wrapper = nodes[roots[0]]
            if (wrapper['name'] == case and wrapper['type'] == case
                    and not wrapper['copied_value'] and not wrapper['variant_role']
                    and not wrapper['variant_reason']):
                roots = wrapper['children']; charge += 1
        return case, roots, charge

    def label(path):
        text = ''
        for part in path:
            text += part if part.startswith('[') or not text else '.' + part
        return text

    def summary(selection, budget, depth):
        case, roots, charge = selection
        budget[0] += charge
        if budget[0] > 64 or depth > 8:
            return case, False
        pending = [(i, ()) for i in reversed(roots)]
        fields, paths = [], set()
        while pending:
            index, prefix = pending.pop(); node = nodes[index]; budget[0] += 1
            path = prefix + (node['name'],)
            if (budget[0] > 64 or depth + len(path) > 8 or node['variant_role'] or node['variant_reason']
                    or re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]{0,127}|\[(?:0|[1-9][0-9]{0,19})\]", node['name']) is None):
                return case, False
            if node['children']:
                if node['copied_value']:
                    return case, False
                nested = selected(node)
                if nested is None:
                    pending.extend((i, path) for i in reversed(node['children']))
                    continue
                value, complete = summary(nested, budget, depth + len(path))
                if not complete:
                    return case, False
            elif node['copied_value']:
                value = node['value']
            elif node['size'] == 0:
                continue
            else:
                return case, False
            if path in paths or budget[1] >= 32:
                return case, False
            paths.add(path); budget[1] += 1
            fields.append(label(path) + ': ' + value)
            candidate = case + ' { ' + ', '.join(fields) + ' }'
            if len(candidate.encode('utf-8')) > 256:
                return case, False
        return (case + ' { ' + ', '.join(fields) + ' }' if fields else case), True

    for owner in nodes:
        selection = selected(owner)
        if selection is not None:
            owner['value'], _ = summary(selection, [0, 0], 0)


def _source_pretty_display(encoded):
    """Remove one validated quoted-field layer for display only.

    The complete structural packet and canonical metadata escapes were already
    checked. Hex escapes stay visible, including controls and non-ASCII bytes.
    This string never enters a path, expression, selector or broker command.
    """
    return re.sub(r'\\(["\\])', lambda match: match[1], encoded)


def parse_source_object_display(text, expected_stop, expected_thread):
    """Parse a complete copied tree for presentation, never for queries.

    Labels and guest pointer spellings remain opaque. No selector, evaluateName,
    memoryReference or pointer-following permission is reconstructed from them.
    Extended/omitted historical packets keep their original unexpandable display.
    A pretty summary is separately validated opaque display; it does not discard
    any already copied children or turn their offsets into read selectors.
    """
    validate_source_evaluation_reply(text, expected_stop, expected_thread)
    rows = text[:-1].split("\n")
    if not rows[0].startswith("source-value stop="):
        return None
    if any(row.startswith("source-object output-truncated ") for row in rows[1:-1]):
        return None
    if re.match(r"(?:\$len|\$cap|\$expression): type=", rows[1]):
        return None  # Preserve the stricter finite builtin/expression grammar.
    if len(rows) - 2 > 1024:
        raise ValueError("source object exceeds its copied node budget")
    nodes, ancestry = [], []
    pattern = re.compile(r"( *)(.+?): type=(.+?), offset=(0|[1-9][0-9]{0,19}), bytes=(0|[1-9][0-9]{0,19})(.*)")
    pretty_pattern = re.compile(r', pretty="((?:[\x20-\x21\x23-\x5b\x5d-\x7e]|\\(?:["\\]|x[0-9a-f]{2}))*)"')
    for row in rows[1:-1]:
        # Parse the structural header first, then consume only the two known
        # prefix flags. A quoted summary may contain every historical delimiter
        # (including ", text="); it must never be partitioned as structural DATA.
        match = pattern.fullmatch(row)
        if match is None:
            return None
        spaces, name, kind, offset, size, suffix = match.groups()
        structural = row[:match.start(6)]
        if (len(spaces) % 2 or len(spaces) > 64 or name != name.strip()
                or structural.count(": type=") != 1 or structural.count(", offset=") != 1 or structural.count(", bytes=") != 1):
            raise ValueError("ambiguous source object row")
        _validate_source_metadata_label(name)
        _validate_source_metadata_label(kind)
        detached = suffix.startswith(", copied-child")
        if detached:
            suffix = suffix.removeprefix(", copied-child")
            if suffix and not suffix.startswith(", "):
                raise ValueError("malformed copied-child source flag")
        pretty = None
        if suffix.startswith(", pretty="):
            summary = pretty_pattern.match(suffix)
            if summary is None:
                raise ValueError("malformed quoted source pretty summary")
            pretty = summary[1]
            _validate_source_metadata_label(pretty)
            suffix = suffix[summary.end():]
            if suffix and not suffix.startswith(", "):
                raise ValueError("malformed source pretty suffix")
        if suffix.startswith((", copied-child", ", pretty")):
            raise ValueError("duplicate or reordered source presentation flags")
        # Historical text is unquoted. Its truncation/omission decorations do
        # not revoke the independent copied tree when a valid pretty summary is
        # present. They remain display DATA and can never mint a query selector.
        suffix, separator, copied_text = suffix.partition(", text=")
        if separator:
            incomplete = (copied_text.endswith(" (truncated)")
                          or re.search(r", omitted-elements=[0-9]+$", copied_text) is not None)
            if incomplete and pretty is None:
                return None
            if incomplete:
                omitted = re.search(r", omitted-elements=(0|[1-9][0-9]{0,19})$", copied_text)
                if omitted is not None:
                    if int(omitted[1]) >= 1 << 64:
                        raise ValueError("source omitted-element count exceeds its bound")
                    copied_text = copied_text[:omitted.start()]
                copied_text = copied_text.removesuffix(" (truncated)")
            _validate_source_metadata_label(copied_text)
        elif pretty is not None:
            omitted = re.search(r", omitted-elements=(0|[1-9][0-9]{0,19})$", suffix)
            if omitted is not None:
                if int(omitted[1]) >= 1 << 64:
                    raise ValueError("source omitted-element count exceeds its bound")
                suffix = suffix[:omitted.start()]
        depth, offset, size = len(spaces) // 2, int(offset), int(size)
        if offset >= 1 << 64 or size > 65536 or offset + size >= 1 << 64:
            raise ValueError("source object extent exceeds its bounded guest image")
        if (not nodes and depth != 0 or nodes and depth == 0 or depth > len(ancestry)):
            raise ValueError("source object tree has an invalid parent")
        parent = ancestry[depth - 1] if depth else None
        if detached and parent is None:
            raise ValueError("a copied-child requires an existing source parent")
        if parent is not None:
            owner = nodes[parent]
            if not detached and (offset < owner['offset'] or offset + size > owner['offset'] + owner['size']):
                raise ValueError("source object child exceeds its copied parent")
        variant = re.fullmatch(r", (variant-part|active-variant)(, default)?(?:, unavailable=(.+))?", suffix)
        role, reason = None, None
        if variant is not None:
            role, default, reason = variant.groups()
            # These flags describe the VM's already selected copied tree.
            # They grant no discriminant evaluation, payload selection or
            # pointer/read authority to the adapter.
            if kind != "unavailable" or separator:
                return None
            if parent is None or offset != owner['offset'] or size != owner['size']:
                raise ValueError("variant display must cover its copied owner")
            if role == "variant-part":
                if name != "<variant-part>" or default or owner['variant_role'] == "variant-part":
                    return None
                value = "variant-part"
            else:
                if owner['variant_role'] != "variant-part" or owner['variant_reason']:
                    raise ValueError("active variant lacks an available copied variant part")
                if any(nodes[i]['variant_role'] == "active-variant" for i in owner['children']):
                    raise ValueError("copied variant part has multiple active branches")
                value = "active variant" + (" (default)" if default else "")
            if reason:
                reasons = ({"variant discriminant or selector is unavailable", "variant selectors are ambiguous"}
                           if role == "variant-part" else
                           {"variant discriminant or selector is unavailable", "nested variant layout is unavailable"})
                if reason not in reasons:
                    return None
                value += ", unavailable (" + reason + ")"
        elif suffix.startswith(", value="):
            value = suffix.removeprefix(", value=")
            if not value:
                raise ValueError("invalid source object scalar display")
            # An enum annotation is emitted only after an integer value by the
            # VM formatter. Validate the complete numeric width and original
            # escaped label bytes; retain both as read-only display DATA.
            # Enumerator names are never decoded or used as query selectors.
            enumeration = re.fullmatch(r"(0|-?[1-9][0-9]{0,19}) \((.+)\)", value)
            if enumeration is not None:
                number, enumerator = enumeration.groups()
                if (size not in (1, 2, 4, 8)
                        or not -(1 << (size * 8 - 1)) <= int(number) < 1 << (size * 8)):
                    raise ValueError("enum display is outside its copied integer width")
                _validate_source_metadata_label(enumerator)
                if enumerator.endswith("... (truncated)"):
                    return None  # A partial name cannot qualify a complete tree.
            elif len(value) > 4096:
                raise ValueError("invalid source object scalar display")
            # Other scalar kinds have no ABI tag in this text protocol.
            elif value.startswith("guest:"):
                pointer = re.fullmatch(r"guest:0x([0-9a-fA-F]{1,16})", value)
                if pointer is None or size not in (4, 8) or int(pointer[1], 16) >= 1 << (size * 8):
                    raise ValueError("invalid copied guest pointer display")
            elif re.fullmatch(r"-?[0-9]+", value):
                if (size not in (1, 2, 4, 8) or not re.fullmatch(r"0|-?[1-9][0-9]{0,19}", value)
                        or not -(1 << (size * 8 - 1)) <= int(value) < 1 << (size * 8)):
                    # The text packet has no scalar encoding. A typedef can
                    # name a float whose formatter prints -0 or a large decimal.
                    # Keep its complete original display; infer no integer ABI.
                    return None
            elif value not in ("true", "false"):
                # Unknown scalar decorations and variant metadata retain
                # their complete raw display.
                if not re.fullmatch(r"[-+]?(?:inf|nan|(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)(?:[eE][-+]?[0-9]+)?)", value):
                    return None
        elif suffix.startswith(", unavailable="):
            reason = suffix.removeprefix(", unavailable=")
            if not reason or len(reason) > 4096:
                raise ValueError("invalid source object unavailability display")
            value = "unavailable (" + reason + ")"
        elif not suffix:
            value = kind
        else:
            return None
        if separator:
            if suffix and not suffix.startswith(", value=guest:"):
                return None  # No text decoration of unknown scalar/reason rows.
            quoted = '"' + copied_text + '"'
            value = value + " " + quoted if suffix else quoted
        index = len(nodes)
        nodes.append(dict(name=name, type=kind, value=value, offset=offset, size=size,
                          children=[], variant_role=role, variant_reason=reason,
                          copied_value=suffix.startswith(", value=") or bool(separator),
                          pretty=pretty, detached_copy=detached,
                          indexed=re.fullmatch(r"\[(?:0|[1-9][0-9]{0,19})\]", name) is not None))
        if parent is not None:
            nodes[parent]['children'].append(index)
        ancestry[depth:] = [index]
    _summarize_copied_variants(nodes)
    return nodes


def parse_source_values(text, expected_stop):
    """Display finite copied values; labels grant no expression/address access.

    Never unescape metadata into paths or commands. The console grammar has no
    quoted fields, so ambiguous delimiter-bearing labels fail without a prefix.
    """
    unsigned_id(expected_stop, "source stop identifier")
    if not isinstance(text, str) or not text.endswith("\n") or "\r" in text or len(text.encode("utf-8")) > MAX_REPLY:
        raise ValueError("malformed source-value reply")
    lines = text[:-1].split("\n")
    if any(any(not 32 <= ord(char) < 127 for char in line) for line in lines):
        raise ValueError("unescaped source-value control byte")
    match = SOURCE_STOP_RE.fullmatch(lines[0]) if lines else None
    if match is None or int(match.group(1)) != expected_stop:
        raise ValueError("source-value reply belongs to a different or unidentified stop")
    rows = lines[1:]
    truncated = None
    if rows and rows[-1].startswith("source-variables "):
        trailer = re.fullmatch(r"source-variables shown=([0-9]{1,4}) total=([0-9]{1,4}) truncated=true", rows[-1])
        if trailer is None:
            raise ValueError("invalid source-variable truncation trailer")
        shown, total = map(int, trailer.groups())
        rows = rows[:-1]
        if shown != len(rows) or not 0 <= shown < total <= 1024:
            raise ValueError("source-variable truncation count mismatch")
        truncated = total - shown
    if truncated is None and rows == ["no active source variables"]:
        return []
    if truncated is None and len(rows) == 1 and rows[0].startswith("source locals unavailable: "):
        if not 0 < len(rows[0].removeprefix("source locals unavailable: ")) <= 4096:
            raise ValueError("invalid source unavailability reason")
        return [{"name": "<source locals>", "value": rows[0].removeprefix("source locals unavailable: "),
                 "type": "unavailable", "variablesReference": 0,
                 "presentationHint": {"attributes": ["readOnly"]}}]
    if (not rows and truncated is None) or len(rows) > 1024:
        raise ValueError("invalid source-variable count")
    variables = []
    for line in rows:
        if any(not 32 <= ord(char) < 127 for char in line):
            raise ValueError("unescaped source-variable control byte")
        if line.startswith("source parameter "):
            label = line.removeprefix("source parameter ")
        elif line.startswith("source local "):
            label = line.removeprefix("source local ")
        else:
            raise ValueError("malformed source-variable row")
        if label.count(" type=") != 1 or label.count(" = ") != 1:
            raise ValueError("ambiguous source-variable label")
        name, typed = label.split(" type=", 1)
        type_name, value = typed.split(" = ", 1)
        # Bound original formatter bytes, not just the expanded ASCII width.
        # Leave escapes intact: source labels grant no read/evaluate authority.
        _validate_source_metadata_label(name)
        _validate_source_metadata_label(type_name)
        if value in ("bool=true", "bool=false"):
            value = value.removeprefix("bool=")
        elif match := SOURCE_INTEGER_RE.fullmatch(value):
            width, number = int(match.group(2)), int(match.group(3))
            lower, upper = (-(1 << (width - 1)), (1 << (width - 1)) - 1) if match.group(1) == "i" else (0, (1 << width) - 1)
            if not lower <= number <= upper or (match.group(1) == "u" and match.group(3).startswith("-")):
                raise ValueError("source integer is outside its actual width")
            value = match.group(3)
        elif match := SOURCE_FLOAT_RE.fullmatch(value):
            spelling = source_float_display(match)
            if spelling is not None:
                value = spelling
        elif value.startswith("unavailable (") and value.endswith(")") and 14 < len(value) <= 4096:
            pass
        else:
            raise ValueError("unsupported or malformed source-variable value")
        variables.append({"name": name or "<anonymous>", "type": type_name, "value": value,
                          "variablesReference": 0, "presentationHint": {"attributes": ["readOnly"]}})
    if truncated is not None:
        variables.append({"name": "<source locals truncated>", "value": f"{truncated} additional variables; use print NAME to inspect",
                          "type": "unavailable", "variablesReference": 0,
                          "presentationHint": {"attributes": ["readOnly"]}})
    return variables


# These are bounded detached Wasm DATA. Query-local graph numbers are never
# converted to VM addresses, object tokens, expressions or restore permission.
_WASM_STATE_HEADER = re.compile(r"Wasm state thread=([0-9]{1,20}) module=([0-9]{1,20}) epoch=([0-9]{1,20}) first=([0-9]{1,20}) total=([0-9]{1,20})")
_WASM_TYPE = r"(?:unknown|i32|i64|f32|f64|v128|\(ref (?:null )?(?:func|extern|any|eq|i31|struct|array|exn|noexn|nofunc|noextern|none|type-index=[0-9]{1,10} module=[0-9]{1,20})\))"
_WASM_VALUE = re.compile(r"(" + _WASM_TYPE + r") = (.+)")
_WASM_REFERENCE = re.compile(r"(struct|array|exception|opaque host-reference|extern-wrapper) #([0-9]{1,3})")
_WASM_UNAVAILABLE = {
    "no current value", "local is not initialized", "typed site is incomplete",
    "reference identity could not be resolved", "actual reference root borrow is unavailable",
    "opaque host payload is not inspectable",
}
_WASM_STATE_UNAVAILABLE = {
    "requires LLVM-JIT full", "typed value observation was not reserved before compilation",
    "requires a current cooperative Wasm stop", "stop or code generation is stale",
    "participant is not in the actual stopped cohort", "the complete current participant cohort was not captured",
    "current activation ownership is unavailable", "this control or exception site has no complete typed packet",
    "actual GC root and store borrowing is unavailable", "foreign state cannot be borrowed safely",
    "invalid Wasm state selector", "Wasm index or page is out of range", "bounded Wasm state query exceeded its quota",
    "Wasm state copy allocation failed", "invalid copied Wasm state data",
}


def _wasm_value(text):
    match = _WASM_VALUE.fullmatch(text)
    if match is None:
        raise ValueError("invalid typed Wasm value")
    kind, value = match.groups()
    referenced = None
    if kind.startswith("(ref "):
        if match := re.search(r"type-index=([0-9]+) module=([0-9]+)", kind):
            if int(match[1]) >= 1 << 32 or int(match[2]) >= 1 << 64:
                raise ValueError("Wasm reference declaration exceeds its width")
    if value.startswith("unavailable (") and value.endswith(")"):
        if value[13:-1] not in _WASM_UNAVAILABLE:
            raise ValueError("unknown typed Wasm unavailability reason")
    elif kind == "unknown":
        raise ValueError("unknown declaration cannot carry an available value")
    elif kind in ("i32", "i64"):
        if kind == "i32" and (match := re.fullmatch(r"packed-u(8|16)=([0-9]{1,5})", value)):
            if not 0 <= int(match[2]) < 1 << int(match[1]):
                raise ValueError("invalid packed GC field")
        elif (match := re.fullmatch(r"-?(?:0|[1-9][0-9]{0,19})", value)):
            width = 32 if kind == "i32" else 64
            if not -(1 << (width - 1)) <= int(value) < (1 << (width - 1)):
                raise ValueError("invalid Wasm integer")
        else:
            raise ValueError("invalid Wasm integer value")
    elif kind in ("f32", "f64"):
        width = 8 if kind == "f32" else 16
        if re.fullmatch(r"bits=0x[0-9a-f]{1," + str(width) + r"}", value) is None:
            raise ValueError("invalid preserved Wasm floating-point bits")
    elif kind == "v128":
        if re.fullmatch(r"bytes=[0-9a-f]{32}", value) is None:
            raise ValueError("invalid Wasm SIMD carrier")
    elif value == "null":
        if not kind.startswith("(ref null "):
            raise ValueError("non-nullable Wasm reference is null")
    elif match := _WASM_REFERENCE.fullmatch(value):
        referenced = (int(match[2]), match[1])
        if not 1 <= referenced[0] <= 128:
            raise ValueError("Wasm graph reference outside bounded dense objects")
    elif match := re.fullmatch(r"i31 signed=(-?[0-9]{1,10}) unsigned=([0-9]{1,10})", value):
        signed, unsigned = map(int, match.groups())
        if not 0 <= unsigned < (1 << 31) or signed != (unsigned if unsigned < 1 << 30 else unsigned - (1 << 31)):
            raise ValueError("Wasm i31 signed and unsigned representations differ")
    elif match := re.fullmatch(r"function module=([0-9]{1,20}) index=([0-9]{1,20})", value):
        if any(int(number) >= 1 << 64 for number in match.groups()):
            raise ValueError("invalid Wasm function identity labels")
    elif value != "function identity unavailable":
        raise ValueError("unknown typed Wasm reference value")
    return {"type": kind, "value": value, "object": referenced}


_WASM_LAYOUT_SELECTIONS = ("controls", "handlers", "control-params", "control-results", "handler-params")
_WASM_VALUE_SELECTIONS = ("locals", "operands", "saved", "globals", "table")
_WASM_OPERAND_SNAPSHOT_NOTE = "Note: Last Wasm safepoint snapshot; may differ from current native state."
_WASM_PRETRAP_INPUT_NOTE = "Note: Pre-trap Wasm inputs; no instruction result."
_WASM_UNCAUGHT_INPUT_NOTE = "Note: Uncaught Wasm snapshot; stack has not unwound."


def parse_wasm_layout(text, selected, thread, module, first, stop_id, index=0, count=64):
    """Finite copied lexical DATA, never native caught state or restore authority."""
    unsigned_id(thread, "Wasm layout thread"); unsigned_id(stop_id, "Wasm layout stop")
    if (selected not in _WASM_LAYOUT_SELECTIONS or type(module) is not int or not 0 <= module < 1 << 64
            or type(first) is not int or not 0 <= first < 1 << 64 or type(index) is not int or not 0 <= index < 1 << 64
            or (selected in ("controls", "handlers") and index != 0)
            or type(count) is not int or not 1 <= count <= 64 or not isinstance(text, str)
            or not text.endswith("\n") or len(text) > 33024 or any(not 32 <= ord(c) < 127 for c in text if c != "\n")):
        raise ValueError("invalid bounded lexical Wasm page")
    lines = text[:-1].split("\n")
    if not lines or lines[0] != f"wasm-stop {stop_id}":
        raise ValueError("Wasm layout belongs to a different stop")
    if len(lines) == 2 and lines[1].startswith("Wasm state unavailable: "):
        reason = lines[1].removeprefix("Wasm state unavailable: ")
        if reason not in _WASM_STATE_UNAVAILABLE: raise ValueError("unknown Wasm layout unavailability")
        return {"unavailable": reason, "rows": [], "objects": [], "total": 0, "truncated": False}
    head = _WASM_STATE_HEADER.fullmatch(lines[1]) if len(lines) > 1 else None
    if head is None: raise ValueError("complete Wasm layout header required")
    actual_thread, actual_module, epoch, actual_first, total = map(int, head.groups())
    if (actual_thread != thread or actual_first != first or not 0 < epoch < 1 << 64
            or any(number >= 1 << 64 for number in (actual_thread, actual_module, total)) or first > total):
        raise ValueError("Wasm layout differs from requested actual stop")
    shown = min(count, total-first); more = shown != total-first
    if len(lines) != 2+shown+int(more): raise ValueError("Wasm lexical page is incomplete")
    if more and lines[-1] != f"Wasm layout page next={first+shown}":
        raise ValueError("Wasm layout continuation differs from original indices")
    rows = []
    for ordinal, line in enumerate(lines[2:2+shown], first):
        if selected == "controls":
            match = re.fullmatch(r"control ([0-9]{1,20}) kind=(function|block|loop|if-then|if-else) entry=([0-9]{1,20}) end=([0-9]{1,20}) height=([0-9]{1,20}) saved-first=([0-9]{1,20}) saved-count=([0-9]{1,20}) params=([0-9]{1,20}) results=([0-9]{1,20})", line)
            if match is None: raise ValueError("malformed Wasm control declaration")
            number, kind, *numbers = match.groups(); numbers = list(map(int, numbers))
            if (int(number) != ordinal or any(n >= 1 << 64 for n in numbers) or numbers[0] > numbers[1]
                    or numbers[4] > numbers[5] or numbers[4] >= (1 << 64)-numbers[3] or (kind not in ("if-then", "if-else") and numbers[4] != 0)
                    or (kind == "function" and ordinal != 0)):
                raise ValueError("invalid bounded Wasm control declaration")
            name, type_name = f"control {number}", "lexical Wasm control"
        elif selected == "handlers":
            match = re.fullmatch(r"handler ([0-9]{1,20}) catch=(catch|catch-ref|catch-all|catch-all-ref) tag-index=([0-9]{1,20}) target-control=([0-9]{1,20}) target-offset=([0-9]{1,20}) params=([0-9]{1,20})", line)
            if match is None: raise ValueError("malformed Wasm handler declaration")
            number, kind, *numbers = match.groups(); numbers = list(map(int, numbers))
            if int(number) != ordinal or any(n >= 1 << 64 for n in numbers) or (kind.startswith("catch-all") and (numbers[0] != 0 or numbers[3] != 0)):
                raise ValueError("invalid bounded Wasm handler declaration")
            name, type_name = f"handler {number}", "lexical Wasm handler clause"
        else:
            prefix = f"{'handler' if selected == 'handler-params' else 'control'} {index} {'result' if selected == 'control-results' else 'parameter'} "
            match = re.fullmatch(re.escape(prefix)+r"([0-9]{1,20}) ("+_WASM_TYPE+r")", line)
            if match is None or int(match[1]) != ordinal or match[2] == "unknown":
                raise ValueError("invalid original-index Wasm declaration type")
            if typed := re.search(r"type-index=([0-9]+) module=([0-9]+)",match[2]):
                if int(typed[1]) >= 1 << 32 or int(typed[2]) >= 1 << 64:
                    raise ValueError("Wasm declaration exceeds its exact width")
            name, type_name = prefix+match[1], match[2]
        fields = None
        if selected == 'controls':
            fields = {'Kind': kind, 'Instructions': {'Entry offset': hex(numbers[0]), 'End offset': hex(numbers[1])},
                      'Outer operand height': numbers[2],
                      'Saved parameters': {'First index': numbers[3], 'Count': numbers[4]},
                      'Parameter types': {'Count': numbers[5]}, 'Result types': {'Count': numbers[6]}}
        elif selected == 'handlers':
            fields = {'Catch kind': kind, 'Tag index': None if kind.startswith('catch-all') else numbers[0],
                      'Target': {'Control index': numbers[1], 'Instruction offset': hex(numbers[2])},
                      'Parameter types': {'Count': numbers[3]}}
        rows.append({"name": name, "index": ordinal, "type": type_name,
                     "value": kind if fields is not None else "declared type", "fields": fields,
                     "object": None})
    return {"rows": rows, "objects": [], "total": total, "module": actual_module, "epoch": epoch, "truncated": more}


def parse_wasm_path(text, stop_id, expected_depth, expected_session=None, expected_handle=None, members=False):
    """Bounded path DATA header, never a runtime/GC/native permission."""
    unsigned_id(stop_id, "Wasm path stop")
    if (not isinstance(text, str) or not text.endswith("\n") or len(text.encode("utf-8")) > 33280
            or any(not 32 <= ord(c) < 127 for c in text if c != "\n")
            or type(expected_depth) is not int or not 0 <= expected_depth <= 4096):
        raise ValueError("invalid bounded Wasm path reply")
    if text.startswith("Wasm path unavailable: "):
        reason = text[:-1].removeprefix("Wasm path unavailable: ")
        if reason not in _WASM_STATE_UNAVAILABLE:
            raise ValueError("unknown Wasm path unavailability")
        return {"unavailable": reason}, None
    lines = text[:-1].split("\n")
    match = re.fullmatch(r"Wasm path session=([0-9]{1,20}) handle=([0-9]{1,20}) depth=([0-9]{1,4}) view=3 protocol=1", lines[1]) if len(lines) > 1 else None
    if lines[0] != f"wasm-stop {stop_id}" or match is None:
        raise ValueError("complete current Wasm path/view/protocol header required")
    session, handle, depth = map(int, match.groups())
    if (not 0 < session < 1 << 64 or not 0 < handle < 1 << 64 or depth != expected_depth
            or (expected_session is not None and session != expected_session)
            or (expected_handle is not None and handle != expected_handle)
            or (not members and len(lines) != 2) or (members and len(lines) < 3)):
        raise ValueError("Wasm path belongs to a different session, root path or stop")
    packet = "\n".join([lines[0], *lines[2:]]) + "\n" if members else None
    return {"session": session, "handle": handle, "depth": depth}, packet


def parse_wasm_state(text, selected, thread, module, first, stop_id, table=0,
                     member_first=0, member_count=0, path=(), path_token=None):
    """Decode finite copied DATA; original root/path is reborrowed each query.

    Dense object numbers are reply-local labels only. Runtime authority remains
    the actual current cohort, canonical captures, host close, N GC leases and
    store publication. Adapter status before/after retains the complete stop.
    """
    unsigned_id(thread, "Wasm state thread")
    unsigned_id(stop_id, "Wasm state stop")
    member_mode = member_count != 0
    compressed = path_token is not None
    if compressed and (not member_mode or not isinstance(path, (tuple, list)) or not isinstance(path_token, tuple) or len(path_token) != 3
            or any(type(n) is not int for n in path_token) or not 0 < path_token[0] < 1 << 64
            or not 0 < path_token[1] < 1 << 64 or path_token[2] != len(path)):
        raise ValueError("invalid original-path compression labels")
    if (selected not in _WASM_VALUE_SELECTIONS or type(module) is not int or not 0 <= module < 1 << 64
            or type(first) is not int or not 0 <= first < 1 << 64 or type(table) is not int or not 0 <= table < 1 << 64
            or type(member_first) is not int or not 0 <= member_first < 1 << 64
            or type(member_count) is not int or not 0 <= member_count <= 64
            or not isinstance(path, (tuple, list)) or len(path) > (4096 if compressed else 16)
            or any(type(index) is not int or not 0 <= index < 1 << 64 for index in path)
            or (not member_mode and (member_first != 0 or path))
            or not isinstance(text, str) or not text.endswith("\n") or len(text.encode("utf-8")) > 33024
            or any(not 32 <= ord(c) < 127 for c in text if c != "\n")):
        raise ValueError("invalid bounded Wasm state packet")
    lines = text[:-1].split("\n")
    if not lines or lines[0] != f"wasm-stop {stop_id}":
        raise ValueError("Wasm state packet belongs to a different stop")
    begin = 1
    input_note = lines[begin] if len(lines) > begin and lines[begin] in (_WASM_PRETRAP_INPUT_NOTE, _WASM_UNCAUGHT_INPUT_NOTE) else None
    pretrap = input_note is not None
    if pretrap:
        if selected != "operands":
            raise ValueError("terminal Wasm snapshot note requires an operand page")
        begin += 1
    if len(lines) == begin + 1 and lines[begin].startswith("Wasm state unavailable: "):
        reason = lines[begin].removeprefix("Wasm state unavailable: ")
        if reason not in _WASM_STATE_UNAVAILABLE:
            raise ValueError("unknown Wasm state unavailability reason")
        result = {"unavailable": reason, "rows": [], "objects": [], "total": 0, "truncated": False}
        if pretrap:
            result["snapshotNote"] = input_note
        return result
    head = _WASM_STATE_HEADER.fullmatch(lines[begin]) if len(lines) > begin else None
    if head is None:
        raise ValueError("complete typed Wasm state header required")
    actual_thread, actual_module, epoch, actual_first, total = map(int, head.groups())
    if (actual_thread != thread or (selected in ("globals", "table") and actual_module != module)
            or actual_first != first or not 0 < epoch < 1 << 64 or any(n >= 1 << 64 for n in (actual_thread, actual_module, total))
            or first > total):
        raise ValueError("Wasm state page differs from requested actual stop")
    result = {"rows": [], "objects": [], "total": total, "module": actual_module, "epoch": epoch, "truncated": False}
    if pretrap:
        result["snapshotNote"] = input_note
    begin += 1
    if len(lines) > begin and lines[begin] == _WASM_OPERAND_SNAPSHOT_NOTE:
        if selected != "operands":
            raise ValueError("operand snapshot note requires an operand page")
        result["snapshotNote"] = (input_note + "\n" if pretrap else "") + _WASM_OPERAND_SNAPSHOT_NOTE
        begin += 1
    if member_mode:
        meta = re.fullmatch(r"Wasm members object=([0-9]{1,3}) first=([0-9]{1,20}) count=([0-9]{1,2}) path=(.+)", lines[begin]) if len(lines) > begin else None
        spelling = (f"@{path_token[0]}:{path_token[1]} depth={path_token[2]}" if compressed else
                    ",".join(map(str, path)) if path else "-")
        if (meta is None or not 1 <= int(meta[1]) <= 128 or int(meta[2]) != member_first
                or int(meta[3]) != member_count or meta[4] != spelling):
            raise ValueError("Wasm member page differs from its original root and path")
        result["selected_object"] = int(meta[1]); begin += 1
    current = None
    members = 0
    trailer = None
    object_map = {}
    for line in lines[begin:]:
        if match := re.fullmatch(r"Wasm state truncated: rows=([0-9]{1,2}) objects=([0-9]{1,3})", line):
            if trailer is not None or tuple(map(int, match.groups())) != (len(result["rows"]), len(result["objects"])):
                raise ValueError("Wasm state truncation counts differ")
            trailer = line; result["truncated"] = True
            continue
        if trailer is not None:
            raise ValueError("Wasm state data follows truncation trailer")
        if line.startswith("object #"):
            match = re.fullmatch(r"object #([0-9]{1,3}) (.+) members=([0-9]{1,20})(?: first=([0-9]{1,20}) next=([0-9]{1,20}) more=(yes|no))?", line)
            if (match is None or not 1 <= int(match[1]) <= 128 or int(match[1]) in object_map
                    or len(object_map) == 128 or int(match[3]) >= 1 << 64 or (member_mode and match[4] is None)):
                raise ValueError("invalid bounded dense Wasm object")
            if member_mode:
                if not result["objects"] and int(match[1]) != result["selected_object"]:
                    raise ValueError("selected member page must precede metadata")
            elif int(match[1]) != len(result["objects"]) + 1:
                raise ValueError("ordinary Wasm graph is not dense and ordered")
            label = match[2]; kind = label.split(" ", 1)[0]
            if kind in ("struct", "array"):
                meta = re.fullmatch(r"(struct|array) module=([0-9]{1,20}) type=([0-9]{1,10})", label)
                if meta is None or int(meta[2]) >= 1 << 64 or int(meta[3]) >= 1 << 32:
                    raise ValueError("invalid GC object type identity")
            elif kind == "exception":
                if label != "exception tag identity unavailable":
                    meta = re.fullmatch(r"exception tag-module=([0-9]{1,20}) tag=([0-9]{1,20})", label)
                    if meta is None or any(int(n) >= 1 << 64 for n in meta.groups()):
                        raise ValueError("invalid exception tag identity")
            elif label == "opaque host-reference (payload unavailable)":
                kind = "opaque host-reference"
                if int(match[3]) != 0:
                    raise ValueError("opaque host-reference payload cannot be inspected")
            elif label == "extern-wrapper":
                if int(match[3]) != 1:
                    raise ValueError("external wrapper cardinality invalid")
            else:
                raise ValueError("unknown copied Wasm object kind")
            first_member = int(match[4]) if match[4] is not None else 0
            next_member = int(match[5]) if match[5] is not None else None
            if first_member > int(match[3]) or (next_member is not None and not first_member <= next_member <= int(match[3])):
                raise ValueError("invalid original-index Wasm member extent")
            current = {"id": int(match[1]), "kind": kind, "label": label, "total": int(match[3]), "members": [],
                       "first": first_member, "next": next_member, "more": match[6] == "yes", "paged": match[4] is not None,
                       "marker": None, "truncated": False}
            object_map[current["id"]] = current; result["objects"].append(current)
        elif line in ("  members truncated", "  metadata only; expand through the original root and member path",
                      "  member page; continue with original root/path and next", "  final member page; earlier members are outside this window"):
            if current is None or current["marker"] is not None:
                raise ValueError("invalid duplicate GC member marker")
            current["marker"] = line
        elif line.startswith("  "):
            match = re.fullmatch(r"  ([0-9]{1,20}) (.+?)(?: (mutable|immutable))?", line)
            if (current is None or match is None or current["marker"] is not None
                    or int(match[1]) != current["first"] + len(current["members"]) or members == 256):
                raise ValueError("invalid copied original-index GC member")
            value = _wasm_value(match[2]); value["name"] = f"[{match[1]}]"; value["index"] = int(match[1])
            if match[3] is not None: value["mutable"] = match[3] == "mutable"
            current["members"].append(value); members += 1
        else:
            prefix = f"table {table} element " if selected == "table" else {"locals": "local ", "operands": "operand ", "saved": "saved-parameter ", "globals": "global "}[selected]
            match = re.fullmatch(re.escape(prefix) + r"([0-9]{1,20}) (.+)", line)
            if current is not None or match is None or len(result["rows"]) == 64 or int(match[1]) != first + len(result["rows"]):
                raise ValueError("invalid original-index Wasm value row")
            value = _wasm_value(match[2]); value["name"] = prefix + match[1]; value["index"] = int(match[1])
            result["rows"].append(value)
    if len(result["rows"]) > total - first or (member_mode and len(result["rows"]) != 1):
        raise ValueError("Wasm page row count exceeds actual cardinality")
    if sorted(object_map) != list(range(1, len(object_map) + 1)):
        raise ValueError("Wasm object labels are not bounded and dense")
    result["objects"] = [object_map[index] for index in range(1, len(object_map) + 1)]
    if member_mode and result["selected_object"] not in object_map:
        raise ValueError("selected rooted member object is absent")
    if compressed and (len(result["objects"]) > 2 + member_count or result["selected_object"] > 2
            or result["rows"][0]["object"] is None or result["rows"][0]["object"][0] != 1
            or result["rows"][0]["object"][1] == "opaque host-reference"):
        raise ValueError("compressed original path must retain only root/current shallow metadata")
    for obj in result["objects"]:
        n = len(obj["members"])
        if n > obj["total"] - obj["first"]:
            raise ValueError("GC member count exceeds actual cardinality")
        if obj["paged"]:
            if obj["next"] != obj["first"] + n or obj["more"] != (obj["next"] != obj["total"]):
                raise ValueError("GC member window skips or rewinds a member")
            selected_object = member_mode and obj["id"] == result["selected_object"]
            if selected_object:
                if (obj["kind"] == "opaque host-reference" or obj["first"] != member_first
                        or n != min(member_count, obj["total"] - member_first)):
                    raise ValueError("selected GC page differs from the requested exact window")
            elif member_mode and (n != 0 or obj["first"] != 0):
                raise ValueError("shallow rooted page unexpectedly contains child members")
            marker = ("  metadata only; expand through the original root and member path" if member_mode and not selected_object and obj["total"] != 0 else
                      "  member page; continue with original root/path and next" if obj["more"] else
                      "  final member page; earlier members are outside this window" if obj["first"] != 0 else None)
            if obj["marker"] != marker:
                raise ValueError("GC member pagination marker differs from its exact extent")
            obj["truncated"] = obj["first"] != 0 or n != obj["total"]
        else:
            # Legacy complete formatter packets remain readable during upgrade.
            obj["next"] = n; obj["more"] = n != obj["total"]
            obj["truncated"] = obj["marker"] == "  members truncated"
            if obj["truncated"] != obj["more"]:
                raise ValueError("legacy GC member count differs from actual cardinality")
    for value in result["rows"] + [v for obj in result["objects"] for v in obj["members"]]:
        if value["object"] is not None:
            number, kind = value["object"]
            if number not in object_map or object_map[number]["kind"] != kind:
                raise ValueError("Wasm graph points to an absent or differently typed object")
    for obj in result["objects"]:
        if obj["kind"] != "extern-wrapper": continue
        seen = set(); current = obj
        while current["kind"] == "extern-wrapper":
            if current["id"] in seen: raise ValueError("external wrapper-only reference cycle")
            seen.add(current["id"])
            if not current["members"]: break
            destination = current["members"][0]["object"]
            if destination is None: break
            current = object_map[destination[0]]
    return result



_WASIP1_STATUS = frozenset(("ok", "invalid request", "requires LLVM JIT full", "requires current cooperative stop",
    "state observation not selected", "stale stop or generation", "incomplete or unauthenticated cohort",
    "host activity is busy or untracked", "WASIp1 environment unavailable", "text storage is unowned, ambiguous or over limit",
    "guest descriptor unavailable", "descriptor rights changed", "cannot increase descriptor capabilities", "entry not found",
    "debug resource limit", "allocation failed", "resource rollback unavailable", "native resource operation failed"))
_WASIP1_TEXT = re.compile(r'(?:[!#-\[\]-~]|\\x[0-9a-f]{2})*')


def parse_wasip1_state(text, selected, module, first, count, stop_id):
    """Detached bounded WASIp1 display; no native handle/path or replay authority."""
    if (not isinstance(text, str) or not text.isascii() or not text.endswith("\n") or "\r" in text
            or len(text) > 33024 or selected not in ("args", "env", "fds", "preopens", "policy")):
        raise ValueError("malformed bounded WASIp1 state reply")
    lines = text.splitlines()
    if len(lines) < 2 or lines[0] != f"wasip1-stop {stop_id}":
        raise ValueError("WASIp1 state belongs to a different stop")
    header = re.fullmatch(r"wasip1 module=([0-9]{1,20}) status=(.+) epoch=([0-9]{1,20}) applied=([01]) shared-environment=([01]) total=([0-9]{1,20})", lines[1])
    if (header is None or int(header[1]) != module or header[2] not in _WASIP1_STATUS
            or int(header[3]) >= 1 << 64 or int(header[6]) >= 1 << 64 or header[4] != "0"):
        raise ValueError("invalid read-only WASIp1 header")
    result = {"moduleId": module, "runtimeEpoch": int(header[3]), "status": header[2],
        "available": header[2] == "ok", "sharedEnvironment": header[5] == "1", "total": int(header[6]), "variables": [], "more": False, "next": first}
    if header[2] != "ok":
        if len(lines) != 2 or result["total"] != 0:
            raise ValueError("unavailable WASIp1 query contains state")
        return result
    if result["runtimeEpoch"] == 0 or result["total"] > (4096 if selected in ("args", "env") else 65536):
        raise ValueError("unbounded WASIp1 runtime cardinality")
    raw_bytes = 0
    def check_text(value):
        nonlocal raw_bytes
        if _WASIP1_TEXT.fullmatch(value) is None:
            raise ValueError("WASIp1 text is not canonically escaped")
        # Four printed bytes represent one raw byte; the printer never emits
        # bare quotes, spaces, backslashes, controls or non-ASCII bytes.
        n = len(value) - 3 * value.count("\\x")
        if n > 4096 or raw_bytes + n > 4096:
            raise ValueError("WASIp1 copied-text budget exceeded")
        raw_bytes += n
    for line in lines[2:]:
        if result["more"]:
            raise ValueError("WASIp1 state follows its pagination trailer")
        if line.startswith("    current-path="):
            path = re.fullmatch(r'    current-path=(?:"(.*)" \(live native handle\)|(unavailable \(no cached pathname used\)))', line)
            if selected not in ("fds", "preopens") or not result["variables"] or path is None or "currentPath" in result["variables"][-1]:
                raise ValueError("invalid WASIp1 descriptor path observation")
            if path[1] is not None:
                check_text(path[1])
            # Observation only: never used as an authority to reopen/delete a
            # host file. Guest descriptor edits still require current rights.
            result["variables"][-1]["currentPath"] = path[1]
            continue
        if trailer := re.fullmatch(r"  more next=([0-9]{1,20})", line):
            value = int(trailer[1])
            expected = first if not result["variables"] else result["next"]
            if value != expected or value >= 1 << 64:
                raise ValueError("WASIp1 pagination skips or rewinds a row")
            result["more"] = True
            continue
        if len(result["variables"]) == count or len(result["variables"]) == 64:
            raise ValueError("WASIp1 row count exceeds requested page")
        if selected in ("args", "env", "policy"):
            row = re.fullmatch(r'  \[([0-9]{1,20})\] "(.*)"', line)
            expected = first + len(result["variables"])
            if row is None or int(row[1]) != expected or expected >= result["total"]:
                raise ValueError("WASIp1 text row is not the original index")
            check_text(row[2]); result["next"] = expected + 1
            result["variables"].append({"name": f"[{expected}]", "value": '"' + row[2] + '"',
                "type": "argument bytes" if selected == "args" else "environment bytes", "variablesReference": 0})
        else:
            row = re.fullmatch(r'  fd=([0-9]{1,10}) storage-kind=(file|file observer|directory|socket|socket observer) rights-base=0x([0-9a-f]{1,16}) rights-inheriting=0x([0-9a-f]{1,16}) preopened=([01])(?: guest-name="(.*)")?(?: managed-resource=([0-9]{1,20}))?', line)
            if (row is None or int(row[1]) > 0x7fffffff or int(row[1]) < result["next"]
                    or (row[7] is not None and int(row[7]) >= 1 << 64) or (row[5] == "1") != (row[6] is not None) or (selected == "preopens" and row[5] != "1")):
                raise ValueError("invalid sorted guest WASIp1 descriptor")
            if row[6] is not None: check_text(row[6])
            number = int(row[1]); result["next"] = number + 1
            result["variables"].append({"name": f"fd {number}", "value": line.strip(), "type": "guest descriptor metadata",
                "variablesReference": 0, "descriptor": number, "rightsBase": int(row[3], 16), "rightsInheriting": int(row[4], 16),
                "preopened": row[5] == "1", "managedResource": int(row[7] or 0), "storageKind": row[2], "guestName": row[6]})
    if len(result["variables"]) > result["total"]:
        raise ValueError("WASIp1 rows exceed actual cardinality")
    for variable in result["variables"]:
        variable["presentationHint"] = {"attributes": ["readOnly"]}
    return result


def parse_inline_labels(text, selected_thread):
    """Copy bounded console inline labels; no frame/value/address authority.

    format_reply emits current-physical metadata inner-to-outer before #0.
    Keep escaped text literal. The unquoted display grammar must fail closed
    when a name or path contains its call-site delimiter ambiguously.
    """
    unsigned_id(selected_thread, "inline selected thread")
    if (not isinstance(text, str) or not text.endswith("\n") or "\r" in text
            or len(text.encode("utf-8")) > MAX_REPLY):
        raise ValueError("malformed inline-display reply")
    labels, current, thread_count, frame_started, unavailable, strings = [], None, 0, False, False, 0
    for line in text[:-1].split("\n"):
        if match := THREAD_RE.fullmatch(line):
            thread_count += 1
            current = int(match.group(1))
        elif line.startswith("  #"):
            frame_started = True
        elif line.startswith("  inline "):
            if current != selected_thread or thread_count != 1 or frame_started:
                raise ValueError("inline display does not precede its selected physical frame")
            if any(ord(char) < 32 or ord(char) == 127 for char in line):
                raise ValueError("unescaped inline-display control byte")
            label = line.removeprefix("  inline ")
            if label.startswith("metadata unavailable: "):
                if labels or unavailable or not 0 < len(label) <= 4096:
                    raise ValueError("ambiguous inline metadata availability")
                unavailable = True
                continue
            if unavailable or len(labels) >= 64 or label.count(" call-site ") > 1:
                raise ValueError("ambiguous or excessive inline display")
            if " call-site " in label:
                name, site = label.split(" call-site ", 1)
                match = re.fullmatch(r"(.+):([0-9]{1,20}):([0-9]{1,20})", site)
                if (match is None or any(int(value) >= 1 << 64 for value in match.groups()[1:])
                        or len(match.group(1).encode("utf-8")) > 4096):
                    raise ValueError("invalid inline call-site display")
            else:
                name = label
            if len(name.encode("utf-8")) > 4096:
                raise ValueError("inline name exceeds its display bound")
            strings += len(label.encode("utf-8"))
            if strings > 16384:
                raise ValueError("inline display string budget exceeded")
            labels.append(label or "<anonymous>")
    if thread_count != 1 or current != selected_thread:
        raise ValueError("inline display selected-thread binding differs")
    return labels


def parse_source_frames(text, thread, stop_id, *, with_page=False, wasm=False):
    """Stop-bound labels from the complete canonical chain, in bounded pages."""
    lines = text.splitlines()
    prefix = "wasm-frames" if wasm else "source-frames"
    header = re.fullmatch(prefix + r" stop=([0-9]{1,20}) thread=([0-9]{1,20}) selected=([0-9]{1,20}) count=([0-9]{1,3})(?: total=([0-9]{1,20}) first=([0-9]{1,20}) physical=([0-9]{1,20}))?", lines[0]) if lines else None
    if header is None or len(lines) < 2 or lines[-1] != prefix + " end":
        raise ValueError("complete authenticated frame reply required")
    actual_stop, actual_thread, selected, count = map(int, header.groups()[:4])
    paged = header[5] is not None
    total, first, physical = map(int, header.groups()[4:]) if paged else (count, 0, None)
    if (any(value >= 1 << 64 for value in (actual_stop, actual_thread, selected, count, total, first))
            or actual_stop != stop_id or actual_thread != thread or not 0 < total
            or not 0 <= selected < total or not 0 <= count <= 128 or not 0 <= first <= total
            or count > total - first or len(lines) != count + 2
            or (paged and not 0 <= physical < total)):
        raise ValueError("frame page differs from actual identified stop")
    rows = []
    found_physical = False
    for line in lines[1:-1]:
        match = re.fullmatch(r"  frame ([0-9]{1,20}) kind=(inline|physical|caller) module=([0-9]{1,20}) function=([0-9]{1,20}) generation=([0-9]{1,20}) runtime-epoch=([0-9]{1,20}) scope-unit=([0-9]{1,20}) scope-offset=([0-9]{1,20}) variables=(current|caller-unavailable) name=(.*)", line)
        if match is None:
            raise ValueError("malformed frame row")
        ordinal, kind, module, function, generation, epoch, unit, offset, availability, name = match.groups()
        numbers = tuple(map(int, (ordinal, module, function, generation, epoch, unit, offset)))
        if (numbers[0] != first + len(rows) or any(value >= 1 << 64 for value in numbers) or numbers[3] == 0 or numbers[4] == 0
                or len(name.encode("utf-8")) > 1024 or any(ord(c) < 32 or ord(c) == 127 for c in name)):
            raise ValueError("frame row bound or identity invalid")
        if paged:
            expected = "inline" if numbers[0] < physical else "physical" if numbers[0] == physical else "caller"
            if kind != expected or (kind != "caller" and availability != "current"):
                raise ValueError("frame role differs from canonical physical ordinal")
        elif kind == "physical":
            if found_physical or availability != "current":
                raise ValueError("exactly one current physical frame required")
            found_physical = True
        elif kind == "inline":
            if found_physical or availability != "current":
                raise ValueError("inline frames must precede the current physical frame")
        elif not found_physical:
            raise ValueError("caller must follow the current physical frame")
        if kind == "caller" and availability == "current" and (wasm or numbers[6] == 0):
            # Only the source producer can qualify a saved caller through its
            # authenticated frame-memory callback. Identity-only Wasm pages
            # and caller labels without a concrete DIE grant no source read.
            raise ValueError("saved caller requires authenticated source scope metadata")
        rows.append({"ordinal": numbers[0], "kind": kind, "module": numbers[1], "function": numbers[2],
                     "generation": numbers[3], "runtime_epoch": numbers[4], "scope": (numbers[5], numbers[6]),
                     "current": availability == "current", "name": name, "stop_id": stop_id, "thread": thread})
    if not paged and not found_physical:
        raise ValueError("actual current physical source frame missing")
    page = {"rows": rows, "total": total, "first": first, "selected": selected, "physical": physical}
    return page if with_page else rows


def unsigned_id(value, name):
    # DAP IDs are JSON integers. Reject bool, floats, strings and containers
    # before a request can change the VM's debugger state.
    if type(value) is not int or not 0 < value < (1 << 64):
        raise ValueError(f"valid {name} required")
    return value


def exact(stream, length):
    data = bytearray()
    while len(data) != length:
        part = stream.read(length - len(data))
        if not part:
            raise EOFError("DAP input closed")
        data.extend(part)
    return bytes(data)


def read_dap(stream):
    total = 0
    length = None
    while True:
        line = stream.readline(4097)
        if not line:
            if total == 0:
                return None
            raise EOFError("incomplete DAP header")
        total += len(line)
        if total > 4096 or not line.endswith(b"\r\n"):
            raise ValueError("invalid DAP header")
        if line == b"\r\n":
            break
        name, separator, value = line[:-2].partition(b": ")
        if separator != b": ":
            raise ValueError("invalid DAP header field")
        if name.lower() == b"content-type" and value == b"application/vscode-jsonrpc; charset=utf-8":
            continue
        if name.lower() != b"content-length" or length is not None:
            raise ValueError("invalid DAP Content-Length")
        if not value.isdigit() or len(value) > 7:
            raise ValueError("invalid DAP message length")
        length = int(value)
    if length is None or length < 2 or length > MAX_DAP_MESSAGE:
        raise ValueError("DAP message length out of bounds")
    message = json.loads(exact(stream, length))
    if not isinstance(message, dict) or message.get("type") != "request":
        raise ValueError("expected DAP request")
    if type(message.get("seq")) is not int or not 0 < message["seq"] < (1 << 31):
        raise ValueError("invalid DAP request sequence")
    if not isinstance(message.get("command"), str) or len(message["command"]) > 128:
        raise ValueError("invalid DAP command")
    if "arguments" in message and not isinstance(message["arguments"], dict):
        raise ValueError("invalid DAP arguments")
    return message


def private_capability(directory):
    root = Path(directory).absolute()
    try:
        info = root.lstat()
    except FileNotFoundError as error:
        raise ValueError("The debug broker directory no longer exists. Start the host-owned broker task before attaching, "
                         "or import a runtime launch profile for F5.") from error
    if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.geteuid() or info.st_mode & 0o077:
        raise ValueError("debug broker directory must be real and owner-only")
    flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0)
    try:
        fd = os.open(root / "capability", flags)
    except FileNotFoundError as error:
        raise ValueError("The debug broker is no longer running. Start the host-owned broker task before attaching, "
                         "or import a runtime launch profile so F5 starts a new session after the program exits.") from error
    try:
        info = os.fstat(fd)
        if not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid() or info.st_mode & 0o077:
            raise ValueError("debug broker capability must be private")
        capability = os.read(fd, 33)
        if len(capability) != 32:
            raise ValueError("invalid debug broker capability")
    finally:
        os.close(fd)
    return root, capability


def startup_timeout_seconds(value):
    if value is None:
        return None
    try:
        converted = float(value) if type(value) in (int, float) else math.nan
    except OverflowError:
        converted = math.inf
    if not math.isfinite(converted) or converted <= 0:
        raise ValueError("startupTimeoutSeconds must be a positive finite number or omitted")
    return converted


class UnixBroker:
    def __init__(self, directory):
        root, capability = private_capability(directory)
        kind = socket.SOCK_SEQPACKET if sys.platform == "linux" else socket.SOCK_STREAM
        self.channel = socket.socket(socket.AF_UNIX, kind)
        self.channel.settimeout(8)
        try:
            from private_unix_socket import connect_private
            try:
                connect_private(self.channel, root / "control.sock")
            except (FileNotFoundError, ConnectionRefusedError) as error:
                raise ValueError("The debug broker is no longer accepting connections. Restart the host-owned broker task "
                                 "before attaching; a finished session cannot reuse its previous connection.") from error
            self.send_raw(capability)
            if self.receive_raw() != b"ready\n":
                raise ValueError("debug broker rejected the capability")
            self.first_request = True
            self.startup_timeout = None
        except BaseException:
            self.channel.close()
            raise

    def send_raw(self, data):
        if sys.platform == "linux":
            if self.channel.send(data) != len(data):
                raise ConnectionError("short broker packet")
        else:
            self.channel.sendall(struct.pack("!I", len(data)) + data)

    def receive_raw(self):
        if sys.platform == "linux":
            data = self._recv_checked(MAX_REPLY)
            if not data:
                raise ConnectionError("broker channel closed")
            return data
        header = self._recv_exact(4)
        length = struct.unpack("!I", header)[0]
        if not 0 < length <= MAX_REPLY:
            raise ConnectionError("invalid broker reply length")
        return self._recv_exact(length)

    def _recv_exact(self, length):
        result = bytearray()
        while len(result) != length:
            part = self._recv_checked(length - len(result))
            if not part:
                raise ConnectionError("broker channel closed")
            result.extend(part)
        return bytes(result)

    def _recv_checked(self, capacity):
        data, ancillary, flags, _ = self.channel.recvmsg(
            capacity, socket.CMSG_SPACE(16 * array.array("i").itemsize))
        for level, kind, payload in ancillary:
            if level == socket.SOL_SOCKET and kind == socket.SCM_RIGHTS:
                rights = array.array("i")
                rights.frombytes(payload[:len(payload) - len(payload) % rights.itemsize])
                for descriptor in rights:
                    os.close(descriptor)
        if ancillary or flags & (socket.MSG_TRUNC | socket.MSG_CTRUNC):
            raise ConnectionError("broker sent ancillary rights or a truncated packet")
        return data

    def request(self, command):
        data = command.encode("utf-8")
        if not 0 < len(data) <= MAX_COMMAND:
            raise ValueError("debug command exceeds 8448 UTF-8 input bytes")
        # Initial Linux full-JIT readiness is event-driven. Authentication and
        # subsequent commands retain their independent transport deadlines.
        startup, self.first_request = self.first_request, False
        startup = startup and sys.platform == "linux"
        # Restore validates and recompiles an entire archive before the atomic
        # publication. Its duration depends on module size; a socket timeout
        # must not discard a legitimate in-flight management reply.
        restoring = command.split()[:2] == ["dump", "restore"]
        self.channel.settimeout(None if startup or restoring else 8)
        try:
            self.send_raw(data)
            if startup:
                timeout = startup_timeout_seconds(getattr(self, "startup_timeout", None))
                deadline = None if timeout is None else time.monotonic() + timeout
                watched = select.poll()
                watched.register(self.channel.fileno(), select.POLLIN | select.POLLHUP | select.POLLERR)
                while True:
                    remaining = None if deadline is None else max(0.0, deadline - time.monotonic())
                    milliseconds = None if remaining is None else math.ceil(min(2147483.647, remaining) * 1000)
                    if watched.poll(milliseconds):
                        break
                    if deadline is not None and time.monotonic() >= deadline:
                        raise TimeoutError("VM startup exceeded the explicit IDE deadline")
            return self.receive_raw().decode("utf-8", "replace")
        except BaseException:
            # A timed-out packet has no sequence number. Retire this connection
            # rather than letting its eventual reply answer another request.
            self.channel.close()
            raise
        finally:
            if self.channel.fileno() >= 0:
                self.channel.settimeout(8)

    def close(self):
        try:
            self.channel.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.channel.close()


class WindowsBroker:
    def __init__(self, pipe_name, capability):
        if not pipe_name.startswith("\\\\.\\pipe\\uwvm-debug-host-"):
            raise ValueError("invalid Windows debug broker pipe")
        secret = bytes.fromhex(capability)
        if len(secret) != 32:
            raise ValueError("invalid Windows debug broker capability")
        from ctypes import wintypes
        api = ctypes.WinDLL("kernel32", use_last_error=True)
        self.api = api
        self.wintypes = wintypes
        api.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
                                    wintypes.LPVOID, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
        api.CreateFileW.restype = wintypes.HANDLE
        api.SetNamedPipeHandleState.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD),
                                                 wintypes.LPVOID, wintypes.LPVOID]
        api.SetNamedPipeHandleState.restype = wintypes.BOOL
        api.ReadFile.argtypes = [wintypes.HANDLE, wintypes.LPVOID, wintypes.DWORD,
                                 ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID]
        api.ReadFile.restype = wintypes.BOOL
        api.WriteFile.argtypes = [wintypes.HANDLE, wintypes.LPCVOID, wintypes.DWORD,
                                  ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID]
        api.WriteFile.restype = wintypes.BOOL
        api.CloseHandle.argtypes = [wintypes.HANDLE]
        api.CloseHandle.restype = wintypes.BOOL
        handle = api.CreateFileW(pipe_name, 0xC0000000, 0, None, 3, 0, None)
        if handle in (None, ctypes.c_void_p(-1).value):
            raise OSError(ctypes.get_last_error(), "open Windows debug broker")
        self.handle = handle
        try:
            mode = wintypes.DWORD(2)  # PIPE_READMODE_MESSAGE
            if not api.SetNamedPipeHandleState(handle, ctypes.byref(mode), None, None):
                raise OSError(ctypes.get_last_error(), "set broker message mode")
            self.send_raw(secret)
            if self.receive_raw() != b"ready\n":
                raise ValueError("debug broker rejected the capability")
        except BaseException:
            self.close()
            raise

    def send_raw(self, data):
        payload = ctypes.create_string_buffer(data)
        written = self.wintypes.DWORD()
        if not self.api.WriteFile(self.handle, payload, len(data), ctypes.byref(written), None) or written.value != len(data):
            raise OSError(ctypes.get_last_error(), "write Windows debug broker")

    def receive_raw(self):
        buffer = ctypes.create_string_buffer(MAX_REPLY)
        count = self.wintypes.DWORD()
        if not self.api.ReadFile(self.handle, buffer, MAX_REPLY, ctypes.byref(count), None) or not count.value:
            raise OSError(ctypes.get_last_error(), "read Windows debug broker")
        return buffer.raw[:count.value]

    def request(self, command):
        data = command.encode("utf-8")
        if not 0 < len(data) <= MAX_COMMAND:
            raise ValueError("debug command exceeds 8448 UTF-8 input bytes")
        self.send_raw(data)
        return self.receive_raw().decode("utf-8", "replace")

    def close(self):
        if getattr(self, "handle", None) is not None:
            self.api.CloseHandle(self.handle)
            self.handle = None


def parse_native_disassembly(text, location, count):
    """Accept exact bounded controller output; no address is accepted as input.

    Real runtime ownership is verified by the code-copy API, not this parser.
    The public stop label only detects stale replies. Unavailable trailing rows
    are DAP invalid filler with no address or byte disclosure. The wire PC is
    checked for continuity internally; it is not a decoded instruction.
    """
    if (type(count) is not int or not 1 <= count <= 32 or not isinstance(text, str)
            or not text.endswith("\n") or "\r" in text or len(text.encode("utf-8")) > MAX_REPLY
            or any(ord(character) < 32 and character != "\n" or ord(character) == 127 for character in text)):
        raise ValueError("malformed native-disassembly reply")
    lines = text.splitlines()
    if len(lines) != count + 2 or lines[-1] != "native-disassembly-end":
        raise ValueError("incomplete native-disassembly reply")
    header = re.fullmatch(r"native-disassembly stop=([0-9]{1,20}) thread=([0-9]{1,20}) module=([0-9]{1,20}) "
                          r"function=([0-9]{1,20}) function-generation=([0-9]{1,20}) runtime-epoch=([0-9]{1,20})(?: origin=(?:native-instruction-stop|safepoint-code-view))?", lines[0])
    if header is None:
        raise ValueError("invalid native-disassembly identity")
    stop, thread, module, function, generation, epoch = map(int, header.groups())
    if (not 0 < stop < 1 << 64 or not 0 < thread < 1 << 64 or not 0 <= module < 1 << 64
            or not 0 <= function < 1 << 64 or not 0 < generation < 1 << 64 or not 0 < epoch < 1 << 64
            or (stop, thread, module, function, epoch) !=
               (location["stop_id"], location["id"], location["module"], location["function"], location["generation"])):
        raise ValueError("native-disassembly reply belongs to another stop/code owner")
    pc = int(location["native_pc"], 16)
    instructions = []
    unavailable = False
    owner_begin = None
    total_bytes = 0
    for index, line in enumerate(lines[1:-1]):
        row = re.fullmatch(r"  instruction ([0-9]{1,2}) pc=0x([0-9a-fA-F]{1,16})(?: function-offset=([0-9]{1,20}) bytes=([0-9a-fA-F]{2}(?: [0-9a-fA-F]{2}){0,31})  (.{1,1024})| (unavailable))", line)
        if row is None or int(row[1]) != index or int(row[2], 16) != pc or pc == 0:
            raise ValueError("invalid or noncontiguous native-disassembly row")
        if row[6] is not None:
            unavailable = True
            instructions.append({"address": "-1", "instruction": "<unavailable instruction>",
                                 "presentationHint": "invalid"})
            continue
        if unavailable:
            raise ValueError("decoded row follows unavailable native boundary")
        function_offset = int(row[3])
        if function_offset >= pc:
            raise ValueError("native instruction has an invalid function offset")
        current_begin = pc - function_offset
        if owner_begin is not None and current_begin != owner_begin:
            raise ValueError("native instruction changed its function owner")
        owner_begin = current_begin
        raw = row[4].split(" ")
        total_bytes += len(raw)
        if total_bytes > 1024 or pc > (1 << 64) - 1 - len(raw):
            raise ValueError("native-disassembly code extent overflow")
        instructions.append({"address": f"0x{pc:x}", "instructionBytes": " ".join(raw).lower(),
                             "instruction": row[5], "presentationHint": "normal"})
        pc += len(raw)
    return instructions


def parse_native_disassembly_range(text, location, count, byte_offset, instruction_offset, resolve_symbols):
    """Exact owned-function protocol, not an address or expression evaluator."""
    if (type(count) is not int or not 1 <= count <= 32 or not isinstance(text, str)
            or not text.endswith("\n") or "\r" in text or len(text.encode("utf-8")) > MAX_REPLY
            or any(ord(c) < 32 and c != "\n" or ord(c) == 127 for c in text)):
        raise ValueError("malformed owned-function disassembly reply")
    lines = text[:-1].split("\n")
    if not lines or lines[-1] != "native-disassembly-end":
        raise ValueError("incomplete owned-function disassembly reply")
    header = re.fullmatch(r"native-disassembly-range stop=([0-9]{1,20}) thread=([0-9]{1,20}) module=([0-9]{1,20}) "
                          r"function=([0-9]{1,20}) function-generation=([0-9]{1,20}) runtime-epoch=([0-9]{1,20}) "
                          r"(?:origin=(?:native-instruction-stop|safepoint-code-view) )?reference-pc=0x([0-9a-fA-F]{1,16}) owner-begin=0x([0-9a-fA-F]{1,16}) owner-end=0x([0-9a-fA-F]{1,16}) "
                          r"byte-offset=(-?[0-9]{1,20}) instruction-offset=(-?[0-9]{1,20}) resolve-symbols=([01])", lines[0])
    if header is None:
        raise ValueError("invalid owned-function disassembly header")
    stop, thread, module, function, generation, epoch = map(int, header.groups()[:6])
    pc, begin, end = (int(value, 16) for value in header.groups()[6:9])
    if (not 0 < stop < 1 << 64 or not 0 < thread < 1 << 64 or not 0 <= module < 1 << 64
            or not 0 <= function < 1 << 64 or not 0 < generation < 1 << 64 or not 0 < epoch < 1 << 64
            or (stop, thread, module, function, epoch) !=
               (location["stop_id"], location["id"], location["module"], location["function"], location["generation"])
            or not 0 < begin <= pc < end < 1 << 64
            or not -(1 << 63) <= byte_offset < 1 << 63 or not -(1 << 63) <= instruction_offset < 1 << 63
            or ("native_pc" in location and pc != int(location["native_pc"], 16))
            or tuple(map(int, header.groups()[9:])) != (byte_offset, instruction_offset, int(resolve_symbols))):
        raise ValueError("owned-function reply belongs to another stop, owner or offset")
    identity = (stop, thread, module, function, generation, epoch, pc, begin, end)
    rows = lines[1:-1]
    name = None
    if rows and rows[0].startswith("native-function-name "):
        if not resolve_symbols:
            raise ValueError("unsolicited native symbol name")
        name = rows.pop(0).removeprefix("native-function-name ")
        if not name or len(name.encode("utf-8")) > 1024:
            raise ValueError("native symbol name exceeds bounded escaped display")
    # Escaped optional display name is kept separate from permissions, but
    # all pages must still reflect the same name attempt/omission.
    identity += (name,)
    if len(rows) != count:
        raise ValueError("owned-function instruction count differs")
    instructions, previous_end, had_normal, trailing = [], None, False, False
    for index, line in enumerate(rows):
        invalid = re.fullmatch(r"  instruction ([0-9]{1,2}) unavailable", line)
        if invalid is not None:
            if int(invalid[1]) != index:
                raise ValueError("invalid filler index")
            if had_normal or (byte_offset == 0 and instruction_offset == 0):
                trailing = True
            instructions.append({"address": "-1", "instruction": "<unavailable instruction>", "presentationHint": "invalid"})
            continue
        row = re.fullmatch(r"  instruction ([0-9]{1,2}) function-offset=([0-9]{1,20}) pc=0x([0-9a-fA-F]{1,16}) bytes=([0-9a-fA-F]{2}(?: [0-9a-fA-F]{2}){0,31})  (.{1,1024})", line)
        if row is None or int(row[1]) != index or trailing:
            raise ValueError("malformed or resumed-after-gap instruction row")
        address = int(row[3], 16)
        if int(row[2]) != address - begin:
            raise ValueError("native function offset differs from its owner boundary")
        raw = row[4].split(" ")
        if not begin <= address < end or len(raw) > end - address or (previous_end is not None and address != previous_end):
            raise ValueError("instruction extends outside actual owner or skips a boundary")
        previous_end, had_normal = address + len(raw), True
        instruction = {"address": f"0x{address:x}", "instructionBytes": " ".join(raw).lower(),
                       "instruction": row[5], "presentationHint": "normal"}
        if name is not None:
            instruction["symbol"] = name
        instructions.append(instruction)
    if byte_offset == 0 and instruction_offset == 0 and (not instructions or
            (instructions[0]["presentationHint"] == "normal" and int(instructions[0]["address"], 16) != pc)):
        raise ValueError("current stopped PC was not actually decoded")
    return identity, instructions


def parse_status(text):
    state = "running"
    reason = "pause"
    threads = []
    current = None
    exit_code = None
    native_stop = False
    native_breakpoint_stop = False
    native_breakpoint = None
    breakpoint_hit = None
    uncaught_stop = False
    uncaught_thread = None
    stop_id = None
    for line in text.splitlines():
        if line.startswith("stopped: "):
            state = "stopped"
            uncaught_stop = line == "stopped: Uncaught Wasm exception before unwind; continue propagates"
            reason = ("data breakpoint" if "data watchpoint" in line else "exception" if uncaught_stop or line == "stopped: Wasm trap after failure; pre-trap operands; continue terminates" else
                      "breakpoint" if "breakpoint" in line else "step" if "step" in line else "pause")
            native_breakpoint_stop = line == "stopped: native breakpoint"
            native_stop = line in ("stopped: native data watchpoint", "stopped: native instruction step", "stopped: native breakpoint",
                                   "stopped: first Wasm instruction JIT entry", "stopped: execution relocated", "stopped: native inspection")
            if line in ("stopped: first Wasm instruction", "stopped: first Wasm instruction JIT entry"):
                reason = "entry"
        elif line.startswith("prepared;"):
            state, reason = "stopped", "entry"
        elif line == "running":
            state = "running"
        elif line == "debug domain closed":
            state = "closed"
        elif match := EXIT_RE.match(line):
            state, exit_code = "exited", int(match.group(1))
        elif line.startswith("native-breakpoint "):
            if (not native_breakpoint_stop or state != "stopped" or native_breakpoint is not None
                    or stop_id is not None or threads or not re.fullmatch(r"native-breakpoint [1-9][0-9]*", line)):
                raise ValueError("invalid native breakpoint identity")
            native_breakpoint = unsigned_id(int(line.split()[1]), "native breakpoint")
        elif line.startswith("breakpoint-hit "):
            match = re.fullmatch(r"breakpoint-hit thread=([1-9][0-9]*) levels=(source|wasm|source,wasm)", line)
            if match is None or state != "stopped" or reason != "breakpoint" or native_stop or breakpoint_hit is not None or stop_id is not None or threads:
                raise ValueError("invalid breakpoint hit provenance")
            breakpoint_hit = (unsigned_id(int(match[1]), "breakpoint participant"), match[2].split(","))
        elif line.startswith("uncaught-thread "):
            if not uncaught_stop or uncaught_thread is not None or threads or not re.fullmatch(r"uncaught-thread [1-9][0-9]*", line):
                raise ValueError("invalid uncaught Wasm participant")
            uncaught_thread = unsigned_id(int(line.split()[1]), "uncaught participant")
        elif line.startswith("stop-id "):
            match = STOP_ID_RE.fullmatch(line)
            if match is None or state != "stopped" or stop_id is not None or threads:
                raise ValueError("invalid or ambiguous stopped identity")
            stop_id = unsigned_id(int(match.group(1)), "stop identifier")
        elif match := THREAD_RE.match(line):
            current = {"id": int(match.group(1)), "module": int(match.group(2)),
                       "function": int(match.group(3)), "offset": int(match.group(4)),
                       "generation": int(match.group(5))}
            if stop_id is not None:
                current["stop_id"] = stop_id
            if current["id"] == uncaught_thread:
                current["uncaught_exception"] = True
            threads.append(current)
        elif current is not None and (match := SOURCE_RE.match(line)):
            current["source"] = {"path": match.group(1), "line": int(match.group(2)),
                                 "column": int(match.group(3))}
        elif line.startswith("  native-operation="):
            if (current is None or "native_pc" in current or current.get("retained_host") or
                    line != "  native-operation=pending; Wasm call retained; native stack and assembly unavailable"):
                raise ValueError("invalid retained native operation provenance")
            current["retained_host"] = True
        elif line.startswith("  native-wasm provenance=exact ") and current is not None and "native_pc" in current:
            match = re.fullmatch(r"  native-wasm provenance=exact module=([0-9]{1,20}) function=([0-9]{1,20}) byte-offset=([0-9]{1,20}) function-generation=([0-9]{1,20}) runtime-epoch=([0-9]{1,20})", line)
            if match is None or "native_wasm" in current:
                raise ValueError("invalid or repeated native Wasm position")
            module, function, offset, generation, epoch = map(int, match.groups())
            if (max(module, function, offset, generation, epoch) >= 1 << 64 or min(generation, epoch) == 0
                    or (module, function, epoch) != (current["module"], current["function"], current["generation"])):
                raise ValueError("native Wasm position belongs to another code owner")
            current["native_wasm"] = dict(module=module, function=function, offset=offset, generation=generation, epoch=epoch)
        elif line.startswith("  source-position="):
            if current is None or not ("source" in current or "native_source" in current) or line not in ("  source-position=exact", "  source-position=next") or "source_exact" in current:
                raise ValueError("invalid source position provenance")
            current["source_exact"] = line.endswith("=exact")
        elif line.startswith("  native-wasm-start="):
            if current is None or "native_wasm" not in current or line not in ("  native-wasm-start=yes", "  native-wasm-start=no") or "native_wasm_start" in current:
                raise ValueError("invalid native Wasm instruction boundary")
            current["native_wasm_start"] = line.endswith("=yes")
        elif line.startswith("  native-source ") and current is not None and "native_pc" in current:
            match = re.fullmatch(r"  native-source (.+):(\d+):(\d+)", line)
            if match is not None:
                current["native_source"] = {"path": match[1], "line": int(match[2]), "column": int(match[3])}
        elif line.startswith("  native-pc="):
            match = NATIVE_PC_RE.fullmatch(line)
            if (current is None or state != "stopped" or not native_stop or match is None
                    or int(match.group(1), 16) == 0 or "native_pc" in current
                    or current["id"] == 0 or current["generation"] == 0
                    or any(current[key] >= 1 << 64
                           for key in ("id", "module", "function", "offset", "generation"))):
                raise ValueError("invalid native stopped-thread location")
            # Only the authenticated controller's complete stopped reply supplies
            # this PC. It is display metadata, never an address-reading capability.
            current["native_pc"] = f"0x{int(match.group(1), 16):x}"
    if uncaught_stop and (uncaught_thread is None or sum(t.get("uncaught_exception", False) for t in threads) != 1):
        raise ValueError("uncaught Wasm stop lacks its actual participant")
    native_threads = [thread for thread in threads if "native_pc" in thread]
    if any(t.get("retained_host") and "native_pc" in t for t in threads):
        raise ValueError("pending native operation is not a JIT assembly stop")
    if native_breakpoint_stop and (native_breakpoint is None or stop_id is None or len(native_threads) != 1):
        raise ValueError("native breakpoint stop lacks its actual identity or participant")
    if (len(native_threads) > 1 or any("source" in thread for thread in native_threads)
            or (native_threads and (state != "stopped" or not native_stop))
            or (native_threads and len({thread["id"] for thread in threads}) != len(threads))):
        raise ValueError("ambiguous native stopped-thread location")
    if breakpoint_hit is not None:
        matches = [thread for thread in threads if thread["id"] == breakpoint_hit[0]]
        if stop_id is None or len(matches) != 1:
            raise ValueError("breakpoint hit lacks its actual stopped participant")
        matches[0]["breakpoint_levels"] = breakpoint_hit[1]
    if native_breakpoint_stop:
        native_threads[0]["breakpoint_levels"] = ["native"]
        native_threads[0]["breakpoint_id"] = native_breakpoint
    return state, reason, threads, exit_code



# Exact public register vocabulary shared with native_registers.h. The sets
# describe copied display values; they never authorize reading a target address.
def native_register_layout(architecture):
    gp, fp, forbidden, pc, bits = {
        "x86_64": (["rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "rsp"] + [f"r{i}" for i in range(8, 16)] + ["rip", "rflags"],
                   [f"xmm{i}" for i in range(16)] + [f"st{i}" for i in range(8)] + ["fcw", "fsw", "ftw", "fop", "mxcsr", "mxcsr_mask"],
                   {"rbp", "rsp", "rflags", *[f"st{i}" for i in range(8)], "fcw", "fsw", "ftw", "fop", "mxcsr", "mxcsr_mask"}, "rip", (64,)),
        "aarch64": ([f"x{i}" for i in range(29)] + ["fp", "lr", "sp", "pc", "cpsr"], [f"v{i}" for i in range(32)],
                    {"x18", "fp", "lr", "sp", "cpsr"}, "pc", (64,)),
        "i686": (["eax", "ebx", "ecx", "edx", "esi", "edi", "ebp", "esp", "eip", "eflags"], [f"xmm{i}" for i in range(8)],
                 {"ebp", "esp", "eflags"}, "eip", (32,)),
        "powerpc": ([f"r{i}" for i in range(32)] + ["pc", "msr", "lr", "ctr", "cr", "xer"], [f"f{i}" for i in range(32)] + [f"v{i}" for i in range(32)],
                    {"r1", "r2", "r13", "r31", "msr", "lr", "ctr", "cr", "xer"}, "pc", (32, 64)),
        "mips64": (["zero", "at", "v0", "v1"] + [f"a{i}" for i in range(8)] + [f"t{i}" for i in range(4)] + [f"s{i}" for i in range(8)] + ["t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra", "pc", "status", "hi", "lo"],
                   [f"f{i}" for i in range(32)], {"zero", "k0", "k1", "gp", "sp", "fp", "ra", "status", "hi", "lo"}, "pc", (64,)),
        "riscv64": (["zero", "ra", "sp", "gp", "tp", "t0", "t1", "t2", "s0", "s1"] + [f"a{i}" for i in range(8)] + [f"s{i}" for i in range(2, 12)] + ["t3", "t4", "t5", "t6", "pc", "status"],
                    [f"f{i}" for i in range(32)], {"zero", "ra", "sp", "gp", "tp", "s0", "status"}, "pc", (64,)),
        "loongarch64": (["zero", "ra", "tp", "sp"] + [f"a{i}" for i in range(8)] + [f"t{i}" for i in range(9)] + ["r21", "fp"] + [f"s{i}" for i in range(9)] + ["pc", "status"],
                       [f"f{i}" for i in range(32)], {"zero", "ra", "tp", "sp", "r21", "fp", "status"}, "pc", (64,)),
        "sparc64": ([f"{bank}{i}" for bank in "goli" for i in range(8)] + ["pc", "npc", "tstate", "y"], [f"d{i}" for i in range(32)] + [f"f{i}" for i in range(32)],
                    {"g0", "g6", "g7", "o6", "o7", "i6", "i7", "npc", "tstate", "y"}, "pc", (64,)),
        "s390x": ([f"r{i}" for i in range(16)] + ["pc", "psw"], [f"f{i}" for i in range(16)], {"r14", "r15", "psw"}, "pc", (64,)),
        "arm": ([f"r{i}" for i in range(13)] + ["sp", "lr", "pc", "cpsr"], [f"d{i}" for i in range(32)], {"r11", "sp", "lr", "cpsr"}, "pc", (32,)),
    }.get(architecture, (None, None, None, None, None))
    if gp is None:
        raise ValueError("unsupported native register architecture")
    return gp, fp, forbidden, pc, bits


def parse_native_registers(text, location):
    """Strict read-only numeric projection, never a process memory reference."""
    if not isinstance(text, str) or len(text) > 16384:
        raise ValueError("bounded native register reply required")
    lines = text.splitlines()
    if len(lines) < 3 or lines[-1] != "native-registers end":
        raise ValueError("incomplete native register reply")
    header = re.fullmatch(r"native-registers stop=([0-9]{1,20}) thread=([0-9]{1,20}) frame=0 module=([0-9]{1,20}) function=([0-9]{1,20}) generation=([0-9]{1,20}) epoch=([0-9]{1,20}) architecture=([a-z0-9_]+)(?: word-bits=(32|64))?", lines[0])
    if header is None:
        raise ValueError("invalid native register identity")
    stop, thread, module, function, generation, epoch = map(int, header.groups()[:6])
    if (any(not 0 <= value < 1 << 64 for value in (stop, thread, module, function, generation, epoch))
            or min(stop, thread, generation, epoch) == 0
            or (stop, thread, module, function, epoch) != (location["stop_id"], location["id"], location["module"], location["function"], location["generation"])):
        raise ValueError("native register reply belongs to another stop or owner")
    architecture = header[7]
    gp, fp, forbidden, pc_name, allowed_bits = native_register_layout(architecture)
    if header[8] is None and architecture not in ("x86_64", "aarch64"):
        raise ValueError("explicit target word width required")
    word_bits = int(header[8] or 64)
    if word_bits not in allowed_bits:
        raise ValueError("native word width disagrees with architecture")
    # The historical AArch64 all-register reply contained GPRs only.
    names = gp if header[8] is None and architecture == "aarch64" else gp + fp
    if len(lines) != len(names) + 2:
        raise ValueError("short or excessive native register set")
    values = []
    for expected, line in zip(names, lines[1:-1]):
        row = re.fullmatch(r"  ([a-z][a-z0-9_]*)=(unavailable|0x[?0-9a-fA-F]{8,32})", line)
        if row is None or row[1] != expected:
            raise ValueError("invalid, duplicated or reordered native register")
        value = row[2]
        if value != "unavailable":
            if expected in forbidden:
                raise ValueError("unqualified native control or runtime register")
            width = (32 if expected.startswith(("xmm", "v")) or architecture == "loongarch64" else
                     8 if architecture == "sparc64" and expected.startswith("f") else 16) if expected in fp else word_bits // 4
            digits = value[2:]
            if len(digits) != width or not re.fullmatch(r"(?:\?{0}|\?{8}|\?{16}|\?{24})[0-9a-fA-F]+", digits):
                raise ValueError("invalid partial numeric register bits")
            known = len(digits.lstrip("?"))
            if known not in (8, 16, 32) or known > width:
                raise ValueError("unqualified upper numeric register bits")
        if expected == pc_name and (value == "unavailable" or "?" in value or int(value, 16) != int(location["native_pc"], 16)):
            raise ValueError("native register PC disagrees with the actual stop")
        reason = ("Hidden: runtime/control register; no Wasm numeric value is exposed" if expected in forbidden else
                  "No live Wasm numeric register location is recorded at this instruction") if value == "unavailable" else (
                  "Only the displayed bits have a current Wasm numeric location; ? bits remain hidden" if "?" in value else
                  "Current owned JIT instruction address" if expected == pc_name else "Current Wasm numeric register bits")
        values.append({"name": expected, "value": value.lower(), "type": "JIT PC" if expected == pc_name else "register bits",
                       "variablesReference": 0, "uwvmAvailability": reason,
                       "presentationHint": {"attributes": ["readOnly"]}})
    return architecture, values


def native_register_selector(expression, architecture):
    if not isinstance(expression, str) or len(expression) > 32 or re.fullmatch(r"\$?[a-z][a-z0-9_]*(?:\([0-7]\))?", expression) is None:
        raise ValueError("a single native register name is required; address expressions are unavailable")
    name = expression.removeprefix("$")
    if architecture == "x86_64":
        name = {"pc": "rip", "sp": "rsp", "fp": "rbp", "eflags": "rflags", "flags": "rflags", "ps": "rflags"}.get(name, name)
        if re.fullmatch(r"st\([0-7]\)", name): name = "st" + name[3]
    elif architecture == "aarch64":
        name = {"x29": "fp", "x30": "lr", "flags": "cpsr", "ps": "cpsr"}.get(name, name)
    elif architecture == "i686":
        name = {"pc": "eip", "sp": "esp", "fp": "ebp", "flags": "eflags", "ps": "eflags"}.get(name, name)
    else:
        name = {"sp": {"powerpc": "r1", "riscv64": "sp", "sparc64": "o6", "s390x": "r15"}.get(architecture, "sp"),
                "fp": {"powerpc": "r31", "riscv64": "s0", "sparc64": "i6", "arm": "r11"}.get(architecture, "fp")}.get(name, name)
    return name


def compile_source_map(value):
    """Host launch configuration only; never interpret a guest path as a map."""
    if not isinstance(value, dict):
        raise ValueError("sourceMap must map compiler source roots to local absolute directories")
    result = []
    for original, local in value.items():
        roots = []
        for root in (original, local):
            if (not isinstance(root, str) or not root or
                    any(ord(c) < 32 or ord(c) == 127 for c in root)):
                raise ValueError("sourceMap roots must be nonempty paths without control characters")
            root = root.replace("\\", "/")
            if not (root.startswith("/") or re.match(r"^[A-Za-z]:/", root)):
                raise ValueError("sourceMap roots must be absolute")
            if any(part in (".", "..") for part in root.split("/")) or "//" in root:
                raise ValueError("sourceMap roots must be normalized")
            roots.append(root.rstrip("/") or "/")
        if any(roots[0] == old[0] or roots[1] == old[1] for old in result):
            raise ValueError("sourceMap roots must have an unambiguous reverse mapping")
        result.append(tuple(roots))
    return tuple(result)


def map_source_path(path, mappings, reverse=False):
    """Map complete path components in either direction; longest root wins."""
    normalized = path.replace("\\", "/")
    pairs = [(b, a) if reverse else (a, b) for a, b in mappings]
    for original, local in sorted(pairs, key=lambda pair: len(pair[0]), reverse=True):
        prefix = original.rstrip("/") + "/"
        if normalized == original or normalized.startswith(prefix):
            suffix = "" if normalized == original else normalized[len(prefix):]
            if any(part in (".", "..") for part in suffix.split("/")):
                raise ValueError("mapped source path contains a traversal component")
            return local.rstrip("/") + ("/" + suffix if suffix else "") or "/"
    return path


DEBUG_PERMISSIONS = ("full", "read-only", "limited", "none")


def debug_capabilities(permission, step_level="source", threaded=False):
    full = permission == "full" and not threaded
    inspect = permission in ("full", "read-only") and not threaded
    return {"supportsConfigurationDoneRequest": True, "supportsEvaluateForHovers": inspect and step_level != "wasm",
            "supportsSteppingGranularity": full, "supportsStepBack": full, "supportsInstructionBreakpoints": full,
            "supportsHitConditionalBreakpoints": full, "supportsConditionalBreakpoints": full,
            "supportsLogPoints": False, "supportsDataBreakpoints": full,
            "supportsSetVariable": full, "supportsReadMemoryRequest": inspect,
            "supportsWriteMemoryRequest": full, "supportsDisassembleRequest": inspect,
            "supportsTerminateRequest": False, "supportsCancelRequest": True, "supportsANSIStyling": True}


def snapshot_binding_integer(value, bits, name):
    if isinstance(value, str) and re.fullmatch(r"0|[1-9][0-9]*", value):
        value = int(value)
    if type(value) is not int or not 0 <= value < (1 << bits):
        raise ValueError(name + " is out of range")
    return value


def parse_host_interfaces(text, first=0):
    """Bounded launch metadata only: never native addresses or driver code."""
    if len(text) > 65536:
        raise ValueError("host interface inventory exceeds the transport limit")
    lines = text.splitlines()
    header = re.fullmatch(r"host-interfaces schema=1 first=([0-9]+) total=([0-9]+) count=([0-9]+) more=([01])", lines[0] if lines else "")
    if not header:
        raise ValueError("VM did not report host interface build metadata")
    start, total, count, more = map(int, header.groups())
    if (start != first or max(start, total) >= 1 << 64 or count > min(32, max(0, total - start))
            or (start < total and count == 0) or bool(more) != (start + count < total)):
        raise ValueError("invalid host interface inventory page")
    builds = {}
    for line in lines[1:5]:
        match = re.fullmatch(r"interface (u2rosv1-ros1|u2rosv1-ros2|u2rosv2|preloaddl) built=([01])", line)
        if not match or match[1] in builds:
            raise ValueError("invalid host interface build row")
        builds[match[1]] = match[2] == "1"
    if len(builds) != 4 or len(lines) != 5 + count or total and not builds["preloaddl"]:
        raise ValueError("incomplete host interface inventory")
    libraries = []
    for line in lines[5:]:
        match = re.fullmatch(r"library index=([0-9]+) functions=([0-9]+) signature-verified=([01]) name-hex=(-|[0-9a-f]{2,8192}) name-truncated=([01]) path-hex=(-|[0-9a-f]{2,8192}) path-truncated=([01])", line)
        if not match or int(match[1]) != start + len(libraries) or int(match[2]) >= 1 << 64:
            raise ValueError("invalid preload library metadata")
        def fragment(encoded, truncated):
            raw = b"" if encoded == "-" else bytes.fromhex(encoded)
            return {"text": raw.decode("utf-8", "backslashreplace"), "bytesBase64": base64.b64encode(raw).decode("ascii"), "truncated": truncated == "1"}
        libraries.append({"index": match[1], "functions": match[2], "signatureVerified": match[3] == "1",
                          "name": fragment(match[4], match[5]), "path": fragment(match[6], match[7])})
    return {"builds": builds, "libraries": libraries, "first": str(start), "total": str(total), "more": bool(more), "next": str(start + count)}


def dap_permission_allowed(permission, command):
    if command in ("initialize", "attach", "disconnect", "cancel", "configurationDone"):
        return True
    if permission == "none":
        return False
    if command == "uwvm/signedUpdate":
        return True  # Separate provisioned capability, never a debugger grant.
    if permission == "full":
        return True
    if permission == "limited":
        return command in ("threads", "stackTrace", "scopes", "evaluate", "uwvm/diagnostics", "uwvm/dump", "uwvm/dumpPolicy", "uwvm/permissions")
    return command not in ("pause", "continue", "next", "stepIn", "stepOut", "stepBack", "reverseContinue", "restart", "terminate",
                           "goto", "gotoTargets", "setVariable", "setExpression", "writeMemory", "setBreakpoints",
                           "setFunctionBreakpoints", "setInstructionBreakpoints", "setDataBreakpoints", "setExceptionBreakpoints",
                           "uwvm/wasip1Edit", "uwvm/breakpointControl", "uwvm/editorBreakpoints", "uwvm/breakpointCreate", "uwvm/jump", "uwvm/nativeEntry", "uwvm/restoreSnapshot", "uwvm/recordSnapshot", "uwvm/threadReplay")


def read_snapshot_history(send, args):
    """Read only authenticated detached DATA, on the VM host, including remotely.

    Each chunk is bound to one immutable history serial. A world replacement
    during transfer rejects the request instead of mixing two environments.
    """
    if not isinstance(args, dict):
        raise ValueError("history arguments must be an object")
    opening = "path" in args
    text = "dump history"
    if opening:
        if set(args) - {"path", "event"}:
            raise ValueError("opening history accepts only path and event")
        path = args["path"]
        if not isinstance(path, str) or not (path.startswith('/') or re.match(r'^[A-Za-z]:[\\/]', path) or path.startswith('\\\\')) or any(ord(c) < 32 or ord(c) == 127 for c in path):
            raise ValueError("history path must be absolute on the VM host without control characters")
        event = snapshot_binding_integer(args.get("event", "0"), 64, "history event")
        text += f" open {event} {path}"
    elif args:
        if set(args) != {"kind", "id"} or args["kind"] not in ("wasip1", "ros1", "ros2", "rosv2"):
            raise ValueError("history selection requires kind and id")
        selected_identifier = snapshot_binding_integer(args["id"], 64, "history id")
    header = send(text)
    lines = header.splitlines()
    match = re.fullmatch(r"snapshot-history serial=([1-9][0-9]*) position=(origin|checkpoint) event=(0|[1-9][0-9]*) instruction=(0|[1-9][0-9]*) recording=([0-9a-f]{32})(?: samples=([1-9][0-9]*) cursor=([1-9][0-9]*))?; historical data, no live resource access", lines[0] if lines else "")
    if not match:
        raise ValueError(header.strip() or "historical environments are unavailable")
    serial, position, event, instruction, recording, sample_count, cursor = match.groups()
    event = str(snapshot_binding_integer(event, 64, "history event"))
    instruction = str(snapshot_binding_integer(instruction, 64, "history instruction"))
    if (position == "origin") != (event == "0") or (position == "origin" and instruction != "0"):
        raise ValueError("invalid historical environment position")
    serial_number = snapshot_binding_integer(serial, 64, "history serial")
    rows, previous = [], None
    for line in lines[1:]:
        row = re.fullmatch(r"environment kind=(6|7|8|12) id=(0|[1-9][0-9]*) bytes=([1-9][0-9]*)", line)
        if not row:
            raise ValueError("invalid historical environment index")
        kind, identifier, size = map(int, row.groups())
        if identifier >= 1 << 64 or size >= 1 << 64 or (previous is not None and (kind, identifier) <= previous):
            raise ValueError("invalid historical environment identity")
        previous = kind, identifier
        rows.append({"kind": {6: "wasip1", 7: "ros1", 8: "ros2", 12: "rosv2"}[kind], "id": str(identifier), "bytes": str(size)})
    result = {"historical": True, "position": position, "event": event, "instruction": instruction, "recording": recording,
              "serial": str(serial_number), "environments": rows, "restoreAuthority": False}
    if sample_count is not None:
        sample_count = snapshot_binding_integer(sample_count, 64, "environment sample count")
        cursor = snapshot_binding_integer(cursor, 64, "environment journal cursor")
        if int(event) >= sample_count:
            raise ValueError("environment sample lies outside the archive")
        result.update(threaded=True, sampleCount=str(sample_count), cursor=str(cursor))
    if not args or opening:
        return result
    identifier = selected_identifier
    row = next((r for r in rows if r["kind"] == args["kind"] and int(r["id"]) == identifier), None)
    if row is None:
        raise ValueError("historical environment is not present")
    kind, size = {"wasip1": 6, "ros1": 7, "ros2": 8, "rosv2": 12}[args["kind"]], int(row["bytes"])
    payload = bytearray()
    while len(payload) < size:
        offset, count = len(payload), min(4096, size - len(payload))
        reply = send(f"dump history {serial} {kind} {identifier} {offset} {count}")
        prefix = f"snapshot-history-bytes serial={serial} kind={kind} id={identifier} offset={offset} count={count} hex="
        if not reply.startswith(prefix) or not re.fullmatch(r"[0-9a-f]{" + str(count * 2) + r"}\n", reply[len(prefix):]):
            raise ValueError("historical data changed or the VM refused this read")
        payload.extend(bytes.fromhex(reply[len(prefix):].strip()))
    # Check the serial again even if the archive was replaced after the last
    # chunk. No fallback to any live WASI or ROS inspection command is allowed.
    if send("dump history") != header:
        raise ValueError("historical environment changed during transfer")
    from snapshot import wasip1, ros
    environment = wasip1(payload) if kind == 6 else ros(payload)
    expected_backend = 3 if kind == 12 else kind - 6
    if environment["recording"] != recording or (kind == 6 and int(environment["module"]) != identifier) or (kind != 6 and environment["backend"] != expected_backend):
        raise ValueError("historical environment payload identity differs from index")
    result["environment"] = environment
    return result


class Adapter:
    def __init__(self, output, wasm_source_session=None, complete_editor_breakpoints=False):
        if wasm_source_session is not None and (not isinstance(wasm_source_session, str) or
                re.fullmatch(r"[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}", wasm_source_session) is None):
            raise ValueError("valid host IDE source session required")
        self.wasm_source_session = wasm_source_session
        self.wasm_source_uris = {}
        self.wasm_documents = {}  # Immutable code DATA; never a stopped-value authority.
        self.wasm_document_keys = {}
        self.wasm_metadata_cache = {}
        self.structured_views = {}
        self.wasm_layout_groups = {}
        self.wasm_table_groups = {}
        self.frame_details = {}
        self.stack_frame_ids = {}
        self.mutation_stop_key = None
        self.output = output
        self.sequence = 1
        self.broker = None
        self.update_socket_dir = None
        self.pending_update = None
        self.snapshot_restore_pending = False
        self.threaded_profile = False
        self.thread_replay_terminal_code = None
        self.update_results = queue.Queue()
        self.debug_permissions = "full"  # No transport authority until authenticated attach.
        self.limited_stop_id = 0
        self.startup_lock = threading.Lock()
        self.startup_request = None
        self.startup_broker = None
        self.startup_canceled = False
        self.threads = []
        self.state = "detached"
        self.stop_key = None
        # Capabilities retire on an uncertain read; a repeated observation of
        # the SAME VM stop must not steal focus or reopen a closed editor.
        self.notified_stop_key = None
        self.wasm_view_visible = True
        self.entry_frame = None
        self.native_reference_origins = {}
        self.breakpoints = {}
        self.instruction_breakpoints = []
        self.instruction_breakpoint_specs = {}
        self.breakpoint_inventory = {}
        self.breakpoint_displays = {}
        self.breakpoint_locations = {}
        self.source_breakpoint_specs = {}
        self.editor_breakpoint_paths = set()
        self.complete_editor_breakpoints = complete_editor_breakpoints
        self.client_ansi_styling = False
        self.published_breakpoints = set()
        self.source_breakpoint_ids = set()
        self.last_step_kind = None
        self.disassembly_view_visible = False
        self.native_instruction_addresses = {}
        self.data_breakpoint_handles = {}
        self.data_breakpoints = {}
        self.frames = {}
        self.wasm_source_lines = {}
        self.source_map = ()
        self.scopes = {}
        self.wasm_local_scope_stops = {}
        self.native_frames = set()
        self.native_register_scopes = {}
        self.native_code_refs = {}
        self.native_code_diagnostic_emitted = False
        self.source_frames = set()
        self.source_frame_ordinals = {}
        self.source_scope_stops = {}
        self.source_object_views = {}
        self.source_scope_frames = {}
        self.source_pointer_views = {}
        self.source_object_nodes = self.source_object_bytes = 0
        self.wasm_scope_stops = {}
        self.wasip1_scope_stops = {}
        self.ros_scope_stops = {}
        self.host_trace_views = {}
        self.host_trace_view_epoch = None
        self.wasm_object_views = {}
        self.deep_wasm_paths = {}
        self.wasm_path_indices = 0
        self.next_reference = 1
        self.module_id = 0
        self.step_level = "source"
        self.step_level_locked = False
        self.breakpoint_view_level = None
        self.inline_frames = set()
        self.finished = False
        self.configuration_complete = False
        self.resume_on_entry = False
        self.attach_entry_key = None
        self.stop_description = None
        self.supports_memory_event = False
        self.supports_invalidated_event = False
        self.supports_variable_type = False

    def note_input(self, request):
        """Reader-thread cancellation only; responses/state stay serialized."""
        closing = None
        with self.startup_lock:
            command = None if request is None else request.get("command")
            if command == "attach" and self.startup_request is None:
                self.startup_request = request["seq"]
                self.startup_canceled = False
            elif self.startup_request is not None:
                args = {} if request is None else request.get("arguments") or {}
                matching_cancel = (command == "cancel" and isinstance(args, dict) and
                    not set(args) - {"requestId", "progressId"} and
                    type(args.get("requestId")) is int and 0 < args["requestId"] < 1 << 31 and
                    args["requestId"] == self.startup_request)
                if request is None or command == "disconnect" or matching_cancel:
                    self.startup_canceled = True
                    closing = self.startup_broker
        if closing is not None:
            closing.close()

    def begin_startup(self, sequence):
        with self.startup_lock:
            if self.startup_request is None:
                self.startup_request = sequence
                self.startup_canceled = False
            if self.startup_request != sequence or self.startup_canceled:
                raise RuntimeError("debugger startup canceled by the IDE")

    def bind_startup_broker(self, sequence, broker):
        with self.startup_lock:
            if self.startup_request != sequence or self.startup_canceled:
                raise RuntimeError("debugger startup canceled by the IDE")
            self.startup_broker = broker

    def commit_startup_broker(self, sequence, broker):
        with self.startup_lock:
            if self.startup_request != sequence or self.startup_canceled:
                raise RuntimeError("debugger startup canceled by the IDE")
            self.broker = broker
            self.startup_request = None
            self.startup_broker = None
            self.startup_canceled = False

    def finish_startup(self, sequence):
        with self.startup_lock:
            if self.startup_request == sequence:
                self.startup_request = None
                self.startup_broker = None
                self.startup_canceled = False

    def emit(self, message):
        message["seq"] = self.sequence
        self.sequence += 1
        payload = json.dumps(message, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
        self.output.write(b"Content-Length: " + str(len(payload)).encode("ascii") + b"\r\n\r\n" + payload)
        self.output.flush()

    @staticmethod
    def literal_ansi_text(value):
        # Only adapter-owned annotations may style an IDE. Guest/host strings
        # remain visible data rather than escape-sequence display instructions.
        return re.sub(r'[\x1b\x80-\x9f]', lambda match: '\\x' + format(ord(match[0]), '02x'), value)

    def respond(self, request, body=None, error=None):
        result = {"type": "response", "request_seq": request["seq"],
                  "command": request["command"], "success": error is None}
        if error is not None:
            result["message"] = str(error)
        if body is not None:
            if request['command'] == 'stackTrace' and isinstance(body, dict):
                frames = []
                for original in body.get('stackFrames', []):
                    row = dict(original)
                    # Standard Disassembly is exclusively native JIT code.
                    # Wasm has its own generation-bound document/editor.
                    if str(row.get('instructionPointerReference', '')).startswith('wasm:'):
                        row.pop('instructionPointerReference', None)
                    if self.wasm_source_session and row.get("uwvmSourceLocation"):
                        # Native source markers have one owner at every level.
                        # Keep the independent Wasm editor projection without
                        # adding frames or changing their execution authority.
                        projection = row["uwvmSourceLocation"]
                        if row.get("source", {}).get("path", "").startswith("uwvm-wasm:"):
                            row["uwvmWasmLocation"] = {"source": row["source"], "line": row["line"], "column": row["column"]}
                        if row.get("source", {}).get("path") != projection["path"]:
                            row["source"] = {"name": Path(projection["path"]).name, "path": projection["path"]}
                        row["line"], row["column"] = projection["line"], projection["column"]
                    if (not self.wasm_view_visible and
                            (row.get('source', {}).get('sourceReference') in self.wasm_documents or
                              row.get('source', {}).get('path', '').startswith('uwvm-wasm:'))):
                        row.pop('source', None)
                        row['line'], row['column'] = 0, 0
                    source_path = row.get("source", {}).get("path", "")
                    if self.wasm_source_session and "uwvmSourceExact" in row and (source_path.startswith(("/", "file:", "\\\\")) or re.match(r"^[A-Za-z]:[\\/]", source_path)):
                        # Preserve the authentic DAP location for CALL STACK,
                        # native source navigation and other editor tools. The
                        # extension suppresses its own marker when this frame
                        # already gives VS Code ownership of the source row.
                        row["uwvmSourceLocation"] = {"path": row["source"]["path"], "line": row["line"], "column": row["column"]}
                    if self.wasm_source_session and (self.breakpoint_view_level or self.step_level) != "native" and not self.disassembly_view_visible:
                        row.pop("instructionPointerReference", None)
                    frames.append(row)
                body = dict(body, stackFrames=frames)
            if request['command'] == 'variables' and isinstance(body, dict) and 'variables' in body:
                rows = []
                for item in body['variables']:
                    row = dict(item); warning = row.pop('_uwvmWarning', False)
                    if self.client_ansi_styling and isinstance(row.get('value'), str):
                        row['value'] = self.literal_ansi_text(row['value'])
                        if warning: row['value'] = '\x1b[31m' + row['value'] + '\x1b[0m'
                    rows.append(row)
                body = dict(body, variables=rows)
            if self.client_ansi_styling and request['command'] in ('evaluate', 'setVariable', 'setExpression') and isinstance(body, dict):
                body = dict(body)
                for field in ('value', 'result'):
                    if isinstance(body.get(field), str): body[field] = self.literal_ansi_text(body[field])
            result["body"] = body
        self.emit(result)

    def event(self, name, body=None, *, force=False):
        if name == 'stopped':
            # VS Code can lose a stop sent before configurationDone. Keep the
            # actual stopped identity, then publish once the client is ready.
            if not self.configuration_complete or self.stop_key is None:
                return
            if not force and self.notified_stop_key == self.stop_key:
                return
            self.notified_stop_key = self.stop_key
            body = dict(body or {})
            if self.threads and self.threads[0].get('stop_id'):
                body['uwvmStopId'] = str(self.threads[0]['stop_id'])
            hit = next((t for t in self.threads if t.get("breakpoint_levels")), None)
            if self.breakpoint_view_level and hit is not None:
                body.update(threadId=hit["id"], uwvmBreakpointLevel=self.breakpoint_view_level,
                            uwvmStopId=str(hit["stop_id"]))
                if hit.get("breakpoint_id"): body["hitBreakpointIds"] = [hit["breakpoint_id"]]
            if not self.threads and self.stop_key[0] == 'entry' and self.debug_permissions != 'limited':
                body['threadId'] = (1 << 31) - 1
                body.setdefault('description', 'Initial Wasm entry — Continue starts execution')
        result = {"type": "event", "event": name}
        if body is not None:
            if name == 'output' and self.client_ansi_styling and isinstance(body.get('output'), str):
                body = dict(body, output=self.literal_ansi_text(body['output']))
            result["body"] = body
        self.emit(result)

    def refresh_presentation_stop(self):
        # Callers authenticate status before acknowledging their request.
        # Publication cannot perform another fallible broker operation after
        # the success response has already gone to the client.
        if self.state != "stopped" or self.stop_key is None:
            return
        body = {"reason": "pause", "allThreadsStopped": True, "uwvmPresentationChange": True}
        if self.threads:
            selected = next((row for row in self.threads if row.get("breakpoint_levels")), self.threads[0])
            body["threadId"] = selected["id"]
        self.event("stopped", body, force=True)

    def command(self, text):
        if self.broker is None:
            raise ValueError("attach to a host debug broker first")
        # A timeout or transport failure can happen after an actual resume.
        # Retire stopped references before every console spelling that can
        # advance execution, including aliases sent through DAP evaluate.
        words = text.split()
        if words[:1] == ["thread-history"] and self.debug_permissions != "full":
            raise ValueError("thread execution recording and replay require full permission")
        if words[:2] == ["thread-history", "replay"]:
            self.invalidate_stop()
        if self.debug_permissions != "full":
            # The VM repeats this admission independently. Do not send an
            # execution-changing REPL alias merely because evaluate is readable.
            if words and words[0] in ("pause", "continue", "c", "resume", "step", "s", "next", "n",
                    "ni", "nexti", "finish", "fin", "run", "r", "start", "startw", "starti", "restart",
                    "kill", "jump", "goto", "advance", "return", "replace", "wasm-script", "inspect"):
                raise ValueError("debugger permission " + self.debug_permissions + " denies execution control")
            if (words[:1] in (["set"], ["unset"]) or words[:3] in
                    (["trace", "host", "on"], ["trace", "host", "off"], ["trace", "host", "clear"],
                     ["trace", "wasip1", "on"], ["trace", "wasip1", "off"], ["trace", "wasip1", "clear"],
                     ["trace", "ros", "on"], ["trace", "ros", "off"])):
                raise ValueError("debugger permission " + self.debug_permissions + " denies state modification")
        # The VM has only the exact "replace" spelling (no replacement alias).
        # Retire before sending even a malformed/failed replacement: its reply
        # may fail after publication or transport loss. Old IDs never resurrect.
        replacing = bool(words and words[0] == "replace")
        restoring = words[:2] in (["dump", "restore"], ["dump", "replay"])
        if words[:2] == ["dump", "record"] and self.debug_permissions != "full":
            raise ValueError("recording execution requires full debugger permission")
        if self.snapshot_restore_pending and not (words == ["dump", "restore", "continue"] or words == ["dump", "policy"]):
            raise LocalRequestRefusal("snapshot restoration is pending; use dump restore continue before accessing execution state")
        if restoring and self.debug_permissions != "full":
            raise ValueError("restoring execution requires full debugger permission")
        # A bounded VM script may commit an ABI-checked replacement in any
        # child. Retire BEFORE sending the whole batch, including malformed,
        # rejected or diagnostic-only batches. Do not infer child success or a
        # new pause/generation from its transcript or truncated display.
        scripted = bool(words and words[0] == "wasm-script")
        # Printer policy can change copied values without advancing the actual
        # guest stop. Retire before a possibly committed configuration; a fresh
        # authoritative status/frame query must mint replacement opaque labels.
        printer_configuration = (words[:2] == ["set", "print"] or
                                 words[:1] == ["pretty-printer"] and words[1:2] != ["list"])
        if replacing or restoring or scripted or printer_configuration or words and words[0] in ("continue", "c", "step", "s", "ni", "nexti", "finish", "fin", "quit", "q", "inspect"):
            self.invalidate_stop()
            self.last_step_kind = None
        if restoring:
            # An uncertain transport result may follow real old-worker retirement.
            # Do not poll its temporarily closed domain as process termination,
            # or republish stale threads/values before the new stop is verified.
            self.snapshot_restore_pending = True
            self.state = "restoring"
            self.threads = []
        try:
            reply = self.broker.request(text)
        except (OSError, ValueError, RuntimeError, ConnectionError):
            self.invalidate_stop()
            raise
        if restoring:
            completed = re.fullmatch(r"snapshot-restored stop=([1-9][0-9]{0,19}) epoch=([1-9][0-9]{0,19}) source=(ready|unavailable); guest paused; external effects are not rewound\n", reply)
            reattached = re.fullmatch(r"snapshot-reattached stop=([1-9][0-9]{0,19}) epoch=([1-9][0-9]{0,19}); original native operation retained; guest paused; no external operation repeated\n", reply)
            rejected = re.fullmatch(
                r"error: snapshot-restore rejected phase=([0-9]{1,10}) detail=([0-9]{1,10}) preparation=([0-9]{1,10})"
                r"(?P<engine> engine-error=[0-9]{1,10} resource=[0-9]{1,10} stage=(?:module|parse|lower|verify|optimize|qualify|emit|resolve|freeze)"
                r" native-bytes=[0-9]{1,20}(?: module=[0-9]{1,20}(?: function=[0-9]{1,20})?)?)?"
                r" state-error=[0-9]+ applied=0 retained=1; original stopped world retained; inspect status before further management\n", reply)
            if rejected and rejected["engine"] and rejected.group(1, 2, 3) != ("6", "11", "6"):
                rejected = None
            # Only authenticated preflight refusals can reopen read access.
            # A failed/pending publication or an unknown outcome must keep old
            # references retired even when its reply says applied=0.
            retained = rejected and (1 <= int(rejected[1]) <= 5 or
                                     int(rejected[1]) == 6 and int(rejected[2]) == 11)
            acknowledged = completed or reattached
            if acknowledged and all(int(acknowledged[i]) < 1 << 64 for i in (1, 2)) or retained:
                self.snapshot_restore_pending = False
        if reply.startswith("error: "):
            # A missing optional source frame table is a read-only refusal.
            # stackTrace reobserves the complete stop before publishing its
            # fallback. Repeated reads must not retire already issued native
            # code/frame references for that same stopped generation.
            if (words[:1] == ["frames"] and len(words) in (3, 5)
                    and reply == "error: current source frames unavailable: valid embedded -g DWARF and a current private source/activation capture are required\n"):
                raise RuntimeError(reply.strip())
            if (words[:1] == ["disassemble-range"] and len(words) == 7
                    and words[3:] == ["1", "0", "0", "0"]
                    and reply in ("error: native disassembly range is unavailable\n",
                                  "error: native disassembly unavailable: current private stop, live code owner or qualified native decoder is unavailable\n")):
                # Optional landing qualification rechecks the complete stop
                # before accepting this refusal. Ordinary disassembly requests
                # still fail closed through handle()'s RuntimeError path.
                raise NativeLandingUnavailable(reply.strip())
            had_stop = self.stop_key is not None
            self.invalidate_stop()
            if reply in ("error: signed update coordinator is busy", "error: signed update coordinator is busy\n"):
                if had_stop and self.supports_invalidated_event:
                    self.event("invalidated", {"areas": ["stacks", "variables"]})
                raise UpdateCoordinatorBusy(reply.strip())
            raise RuntimeError(reply.strip())
        if replacing:
            # Replacement text carries only the replaced function generation,
            # not a current stop. Fetch genuine complete status synchronously;
            # a queued scopes/variables request must not rely on idle polling.
            try:
                refreshed = self.command("status")
                # parse_status intentionally treats unrecognized historical text
                # as running. A replacement refresh must not use that fallback
                # or emit a stopped event before its complete identity exists.
                lines = refreshed.splitlines()
                state, _, threads, _ = parse_status(refreshed)
                if (not lines or not lines[0].startswith("stopped: ") or
                        sum(line.startswith("stopped: ") for line in lines) != 1 or
                        state != "stopped" or not threads):
                    raise ValueError("no complete authoritative stopped snapshot after replacement")
                for thread in threads:
                    unsigned_id(thread["id"], "replacement stopped participant")
                    unsigned_id(thread["generation"], "replacement runtime generation")
                    unsigned_id(thread.get("stop_id"), "replacement stop identifier")
                    if any(not 0 <= thread[key] < (1 << 64) for key in ("module", "function", "offset")):
                        raise ValueError("replacement stopped location is out of range")
                if (len({thread["id"] for thread in threads}) != len(threads) or
                        len({thread["stop_id"] for thread in threads}) != 1):
                    raise ValueError("ambiguous replacement stopped identity")
                self.observe(refreshed)
            except (OSError, ValueError, RuntimeError) as error:
                self.invalidate_stop()
                raise RuntimeError("replacement acknowledged; stop refresh failed; "
                                   "all debugger references remain retired: " + str(error)) from error
        return reply

    def wasm_metadata(self, module, kind="summary", first=0, count=1):
        families = {"summary": 1, "functions": 2, "globals": 3, "tables": 4, "memories": 5}
        if (kind not in families or type(module) is not int or not 0 <= module < 1 << 64
                or type(first) is not int or not 0 <= first < 1 << 64
                or type(count) is not int or not 1 <= count <= 32
                or kind == "summary" and (first != 0 or count != 1)):
            raise ValueError("invalid Wasm metadata selection")
        self.observe(self.command("status"), notify=False)
        expected = self.stop_key
        if self.state != "stopped" or expected is None or not self.threads:
            raise ValueError("Wasm metadata requires a current stop")
        location = self.threads[0]
        key = (expected, module, kind, first, count)
        if key in self.wasm_metadata_cache:
            return self.wasm_metadata_cache[key]
        text = self.command(f"wasm-meta {location['id']} {location['stop_id']} {module} {kind} {first} {count}")
        lines = text.splitlines()
        head = re.fullmatch(r"wasm-meta thread=(\d+) stop=(\d+) module=(\d+) epoch=(\d+) kind=(\d+) functions=(\d+) globals=(\d+) tables=(\d+) memories=(\d+) bits=(32|64) first=(\d+) count=(\d+)", lines[0] if lines else "")
        if head is None or not text.endswith("\n"):
            raise ValueError("complete Wasm module inventory required")
        h = list(map(int, head.groups()))
        if (any(n >= 1 << 64 for n in h) or h[:5] != [location['id'], location['stop_id'], module, location['generation'], families[kind]]
                or h[10] != first or len(lines) != h[11]+1):
            raise ValueError("Wasm inventory identity differs from the actual stop")
        summary = dict(zip(("functions", "globals", "tables", "memories"), h[5:9]))
        total = 0 if kind == "summary" else summary[kind]
        if first > total or h[11] > min(count, total-first) or (total > first and h[11] == 0):
            raise ValueError("Wasm inventory page cardinality differs")
        rows = []
        for index, line in enumerate(lines[1:], first):
            match = re.fullmatch(r"wasm-item index=(\d+) imported=([01]) bits=(0|32|64) name=(-|(?:[0-9a-f]{2})+)", line)
            if (match is None or int(match[1]) != index or
                    (int(match[3]) not in (32, 64) if kind == "memories" else int(match[3]) != 0)):
                raise ValueError("invalid Wasm inventory row")
            name = "" if match[4] == "-" else bytes.fromhex(match[4]).decode("utf-8", errors="replace")
            if any(ord(c) < 32 or ord(c) == 127 for c in name):
                raise ValueError("control character in Wasm display name")
            rows.append(dict(index=index, name=name, imported=match[2] == "1", addressBits=int(match[3])))
        self.observe(self.command("status"), notify=False)
        if self.state != "stopped" or self.stop_key != expected:
            raise ValueError("Wasm module inventory stop retired during copy")
        result = dict(module=str(module), epoch=str(h[3]), stopId=str(h[1]), addressBits=h[9],
                      total=total, first=first, rows=rows, **summary)
        self.wasm_metadata_cache[key] = result
        return result

    def wasm_function_name(self, module, function):
        page = self.wasm_metadata(module, 'functions', (function//32)*32, 32)
        item = next((row for row in page['rows'] if row['index'] == function), None)
        # A long-name transport page can be shorter than 32 entries.
        if item is None:
            page = self.wasm_metadata(module, 'functions', function, 1)
            item = page['rows'][0] if page['rows'] else None
        return item['name'] if item is not None and item['name'] else f'func {function}'

    @staticmethod
    def wasm_code_location(location):
        """Code display only. A native trap never restores cooperative values."""
        if "native_pc" not in location:
            return location
        mapped = location.get("native_wasm")
        if (not mapped or (mapped["module"], mapped["function"], mapped["epoch"]) !=
                (location["module"], location["function"], location["generation"])):
            raise LocalRequestRefusal("No authenticated Wasm code position at this native instruction")
        return dict(location, offset=mapped["offset"])

    def ensure_wasm_document(self, location):
        location = self.wasm_code_location(location)
        expected = self.stop_key
        source = f"wasm:{location['module']}:{location['function']}:{location['offset']}"
        packet = self.wasm_disassembly(source, 1, with_metadata=True, thread_id=location["id"], code_only=True)
        identity = packet["identity"]
        key = (location['module'], location['function'], identity[4], identity[5])
        reference = self.wasm_document_keys.get(key)
        if reference is not None:
            return reference, self.wasm_documents[reference]
        metadata = self.wasm_metadata(location['module'])
        rows, instruction, extent = [], 0, identity[7]
        # Copy the complete function in bounded transport pages. No UI page
        # quota truncates a function; only the authenticated code extent ends it.
        while True:
            page = self.wasm_disassembly(source, 32, -location['offset'], instruction, with_metadata=True, thread_id=location['id'], code_only=True)
            if page['identity'][:8] != identity[:8]:
                raise ValueError("Wasm code generation changed while building the document")
            for row in page['instructions']:
                if row.get('presentationHint') == 'invalid':
                    break
                if int(row['address']) != (int(rows[-1]['address'])+rows[-1]['_size'] if rows else 0):
                    raise ValueError("incomplete Wasm function instruction document")
                rows.append(row)
            if rows and int(rows[-1]['address'])+rows[-1]['_size'] == extent:
                break
            if len(rows) != instruction+32:
                raise ValueError("Wasm instruction document ended before the real function end")
            instruction += 32
        if self.stop_key != expected:
            raise ValueError("Wasm document stop retired during copy")
        columns = []
        width = metadata['addressBits']//4
        for row in rows:
            code, marker, comment = row['instruction'].partition(';')
            mnemonic, _, operands = code.strip().partition(' ')
            columns.append((f"0x{int(row['address']):0{width}x}", mnemonic, operands.strip(),
                            '; '+comment.strip() if marker else ''))
        mw = max((len(r[1]) for r in columns), default=0)
        ow = max((len(r[2]) for r in columns), default=0)
        content = f";; module {key[0]} func {key[1]}\n" + '\n'.join(
            (f";; {offset}  {mnemonic:<{mw}}  {operands:<{ow}}  {comment}").rstrip()
            for offset, mnemonic, operands, comment in columns) + '\n'
        reference = self.new_reference()
        document = dict(module=key[0], function=key[1], epoch=key[2], generation=key[3],
                        content=content, digest=hashlib.sha256(content.encode('utf-8')).hexdigest(),
                        lines=[None]+[int(r['address']) for r in rows], addressBits=metadata['addressBits'],
                        safeLines=[i+2 for i, r in enumerate(rows) if r['_safe']])
        self.wasm_documents[reference] = document
        self.wasm_document_keys[key] = reference
        return reference, document

    def source_statement_exact(self, thread):
        """Exactness comes from authenticated code/line metadata, never the
        selected step level, a previous request or a coincident breakpoint."""
        return thread.get("source_exact", False)

    def selected_location(self, args):
        self.observe(self.command("status"), notify=False)
        candidates = self.threads
        if "threadId" in args:
            thread = unsigned_id(args["threadId"], "thread")
            candidates = [t for t in candidates if t["id"] == thread]
        if self.state != "stopped" or self.stop_key is None or not candidates:
            raise LocalRequestRefusal("Select a current stopped participant")
        location = next((t for t in candidates if t.get("breakpoint_levels")), candidates[0])
        if "ifStop" in args and str(args["ifStop"]) != str(location.get("stop_id")):
            raise LocalRequestRefusal("This navigation or value belongs to an earlier stop")
        return location

    def code_location(self, level, location):
        if level == "source":
            source = location.get("native_source") if "native_wasm" in location else location.get("source")
            if not source: raise LocalRequestRefusal("No source position was captured for this instruction")
            return {"level": level, "source": {"path": map_source_path(source["path"], self.source_map)},
                    "line": source["line"], "column": max(1, source["column"]), "exact": self.source_statement_exact(location)}
        if level == "native":
            if "native_pc" in location:
                frame = self.stack_frame_reference("native", location["id"], location["module"], location["function"])
                self.frames[frame] = (location["id"], -1, location["module"], location["function"])
                self.native_frames.add(frame)
                reference = f"uwvm-native-stop:{frame}"
            else:
                reference = self.qualify_native_code_reference(location)
                if reference is None: raise LocalRequestRefusal("No current owned JIT instruction was captured")
            return {"level": level, "instructionReference": reference, "current": True}
        if level != "wasm": raise LocalRequestRefusal("Select source, wasm or native")
        location = self.wasm_code_location(location)
        if "native_pc" in location:
            source = self.wasm_document_source(None, location)
            return {"level": level, "source": source, "line": self.wasm_document_line(source, location["offset"]), "column": 1}
        frame = self.stack_frame_reference("wasm", location["id"], 0, location["module"], location["function"])
        self.frames[frame] = (location["id"], 0, location["module"], location["function"])
        source = self.wasm_document_source(frame, location)
        return {"level": level, "source": source, "line": self.wasm_document_line(source, location["offset"]), "column": 1}

    def watch_value(self, args):
        level, expression = args.get("level"), args.get("expression")
        if not isinstance(expression, str) or not expression:
            raise LocalRequestRefusal("A watch expression is required")
        if level == "wasm":
            match = re.fullmatch(r"(local|operand|global)\[([0-9]+)\]|table\[([0-9]+)\]\[([0-9]+)\]", expression)
            if not match: raise LocalRequestRefusal("Use local[N], operand[N], global[N] or table[T][N]")
            if any(len(v) > 20 or int(v) >= 1 << 64 for v in (match[2], match[3], match[4]) if v is not None):
                raise LocalRequestRefusal("Wasm watch indices must fit u64")
        elif level == "source":
            try:
                expression = validate_source_evaluation_expression(expression)
            except ValueError as error:
                raise LocalRequestRefusal(str(error)) from error
        elif level == "native":
            try:
                native_register_selector(expression, "x86_64")
            except ValueError as error:
                raise LocalRequestRefusal(str(error)) from error
        else: raise LocalRequestRefusal("Select source, wasm or native")
        location = self.selected_location(args)
        expected = self.stop_key
        if level == "native":
            if "native_pc" not in location: raise LocalRequestRefusal("Capture a current JIT register stop first")
            frame = self.stack_frame_reference("native", location["id"], location["module"], location["function"])
            self.frames[frame] = (location["id"], -1, location["module"], location["function"])
            self.native_frames.add(frame)
            architecture, values = self.query_native_registers(frame)
            selected = native_register_selector(expression, architecture)
            value = next((v for v in values if v["name"] == selected), None)
            if value is None: raise LocalRequestRefusal("Register is absent on this architecture")
            result = {"result": value["value"], "type": value.get("type", "register"), "variablesReference": 0}
        elif level == "wasm":
            if "native_pc" in location: raise LocalRequestRefusal("Wasm values require a current cooperative stop")
            selected = {"local": "locals", "operand": "operands", "global": "globals"}.get(match[1], "table")
            table, index = (int(match[3]), int(match[4])) if selected == "table" else (0, int(match[2]))
            selection = (location["id"], location["module"], 0, selected, table)
            values = self.paged_wasm_scope(expected, selection, index, 1, include_notice=False)
            if len(values) != 1 or values[0].get("type") == "unavailable":
                raise LocalRequestRefusal(values[0]["value"] if values else "Index is outside this Wasm state")
            result = dict(values[0]); result["result"] = result.pop("value"); result.pop("name", None)
        else:
            if "native_pc" in location: raise LocalRequestRefusal("Source values require a current source activation")
            rows = parse_source_frames(self.command(f"frames {location['id']} {location['stop_id']}"), location["id"], location["stop_id"])
            row = rows[0]
            if not row["current"]: raise LocalRequestRefusal("Source values were not captured")
            frame = self.stack_frame_reference("source", location["id"], row["ordinal"], row["module"], row["function"], row["kind"])
            self.frames[frame] = (location["id"], 0 if row["kind"] == "physical" else -2, row["module"], row["function"])
            self.source_frame_ordinals[frame] = (expected, row); self.source_frames.add(frame)
            text = self.source_watch_packet(expected, frame, row, expression)
            result = self.source_object_display(text, expected, frame, row)
        self.observe(self.command("status"), notify=False)
        if self.stop_key != expected: raise LocalRequestRefusal("The watch stop retired during evaluation")
        return dict(result, stopId=str(location["stop_id"]), threadId=location["id"], level=level)

    def current_positions(self):
        """Position of the stop at every level, with exact/next semantics:
        a cooperative stop is exact at Wasm and assembly, and exact at source
        only at a statement start; a native stop is exact at assembly only."""
        self.observe(self.command("status"), notify=False)
        if self.state != "stopped" or self.stop_key is None or not self.threads:
            return {"state": self.state}
        if self.debug_permissions in ("full", "read-only"):
            self.sync_breakpoints()
        thread = next((row for row in self.threads if row.get("breakpoint_levels")),
                      next((row for row in self.threads if "native_pc" in row), self.threads[0]))
        native = "native_pc" in thread
        if native:
            place = thread.get("native_wasm")
            wasm = dict(place, exact=thread.get("native_wasm_start", False), provenance="exact") if place else None
            # A previous cooperative location cannot identify this native PC.
            # Show no source/Wasm pointer when the current provenance is absent.
            src = thread.get("native_source") if place else None
            source_exact = self.source_statement_exact(thread)
        else:
            wasm = {"module": thread["module"], "function": thread["function"], "offset": thread["offset"], "exact": not thread.get("retained_host", False)}
            src, source_exact = thread.get("source"), self.source_statement_exact(thread)
        source = None
        if src and self.debug_permissions in ("full", "read-only"):
            try:
                local = map_source_path(src["path"], self.source_map)
            except ValueError:
                local = None
            if local:
                source = {"path": local, "line": src["line"], "column": src["column"], "exact": source_exact}
        # A cooperative stop has no live native PC in its status packet. Still
        # qualify the current JIT owner for every inspectable stop, rather than
        # waiting for the IDE to open Disassembly. Source/Wasm markers and the
        # native view then share one exact, authenticated instruction identity.
        # The opaque reference is display-only; the adapter revalidates stop,
        # generation and owner on every disassemble request. This path is only
        # reached while debugging, so it cannot add work to normal execution.
        asm_reference = None
        if not native and not thread.get("retained_host") and self.debug_permissions in ("full", "read-only"):
            asm_reference = self.qualify_native_code_reference(thread)
        asm = ({"exact": True, "provenance": "llvm-jit", "nativePc": thread["native_pc"]} if native else
               {"exact": True, "provenance": "llvm-jit", "instructionReference": asm_reference} if asm_reference else None)
        result = {"state": "stopped", "threadId": thread["id"], "native": native, "level": self.step_level, "displayLevel": self.breakpoint_view_level or self.step_level,
                  "wasm": {key: str(value) if key in ("module", "function", "offset", "generation", "epoch") else value for key, value in wasm.items()} if wasm else None,
                  "source": source, "asm": asm}
        if thread.get("stop_id"):
            result["stopId"] = str(thread["stop_id"])
        if native:
            result["nativePc"] = thread["native_pc"]
            result["asmPc"] = thread["native_pc"]
            result["nativeOwner"] = {
                "module": str(thread["module"]),
                "function": str(thread["function"]),
                "lastWasmOffset": str(thread["offset"]),
            }
            if self.wasm_source_session:
                snap = self.query_boundary_snapshot_dict(thread)
                if snap.get("available"):
                    result["boundarySnapshot"] = {
                        "available": True,
                        "valid": True,
                        "module": snap.get("module"),
                        "function": snap.get("function"),
                        "wasmOffset": snap.get("wasmOffset"),
                        "boundaryStopId": snap.get("boundaryStopId"),
                        "source": snap.get("source"),
                        "sourceLocals": snap.get("sourceLocals", []),
                        "locals": snap.get("wasmLocals", []),
                    }
        # Only an EXACT pointer can be moved, and only where the runtime can
        # relocate: today that is the native PC at an assembly stop, inside the
        # same JIT function (the VM refuses Wasm/source relocation because it
        # cannot yet restore operand/control stacks at a resumable landing).
        full = self.debug_permissions == "full"
        denied = "Moving the execution pointer needs full debugger permission."
        # The runtime implements native PC relocation for macOS arm64 only
        # (llvm_jit_debug_relocate_native_pc_host_api); elsewhere it refuses.
        # The adapter runs on the VM host, so this is the VM host platform.
        import platform as _platform
        relocates = sys.platform == "darwin" and _platform.machine() in ("arm64", "aarch64")
        result["movable"] = {"asm": full and native and relocates, "wasm": False, "source": False}
        result["moveReason"] = {
            "asm": denied if not full else "This runtime build cannot move the native pointer on " + sys.platform + "/" + _platform.machine() + " (relocation is implemented for macOS arm64)." if not relocates
                   else "" if native else "Capture the current JIT instruction using Registers; relocation requires a native instruction stop.",
            "wasm": denied if not full else "This runtime cannot move the Wasm pointer yet: it would need the operand and control stacks restored at a resumable JIT landing.",
            "source": denied if not full else "This runtime cannot move the source pointer yet: it would need the operand and control stacks restored at a resumable JIT landing."}
        return result

    def wasm_document_source(self, frame_reference, location):
        reference, document = self.ensure_wasm_document(location)
        return self.stored_wasm_source(reference, document)

    def stored_wasm_source(self, reference, document):
        suffix = f"/module-{document['module']}/function-{document['function']}/code-{document['epoch']}-{document['generation']}.uwvm-wat"
        name = f"module {document['module']} func {document['function']}.wat"
        if self.wasm_source_session is None:
            document['source'] = {"name": name, "sourceReference": reference, "path": "/uwvm-wasm"+suffix}
            return document['source']
        uri = f"uwvm-wasm:{suffix}?session={self.wasm_source_session}&ref={reference}"
        self.wasm_source_uris[uri] = reference
        document['source'] = {"name": name, "sourceReference": 0, "path": uri}
        return document['source']

    def wasm_document_reference(self, path):
        if not isinstance(path, str) or not path.startswith("uwvm-wasm:"):
            return None
        reference = self.wasm_source_uris.get(unquote(path))
        if reference is None or reference not in self.wasm_documents:
            raise ValueError("unknown Wasm document URI")
        return reference

    def current_wasm_document(self, reference, if_stop=None, thread_id=None, *, code_only=False):
        document = self.wasm_documents.get(reference)
        if document is None:
            raise ValueError("unknown Wasm document")
        self.observe(self.command('status'), notify=False)
        expected = self.stop_key
        candidates = [t for t in self.threads if (t['module'], t['function'], t['generation']) ==
                      (document['module'], document['function'], document['epoch']) and (code_only or 'native_pc' not in t)
                      and (thread_id is None or t['id'] == thread_id)]
        if self.state != 'stopped' or expected is None or not candidates:
            raise LocalRequestRefusal("document has no current Wasm activation")
        # Content is session/generation stable; values are always rebound to a
        # genuine current participant. A stale hover carries its exact stop ID.
        location = self.wasm_code_location(candidates[0])
        if if_stop is not None and str(location['stop_id']) != if_stop:
            raise ValueError("Wasm document inspection belongs to an earlier stop")
        packet = self.wasm_disassembly(f"wasm:{location['module']}:{location['function']}:{location['offset']}", 1, with_metadata=True, thread_id=location['id'], code_only=code_only)
        if packet['identity'][5] != document['generation'] or self.stop_key != expected:
            raise ValueError("Wasm document code generation has retired")
        return document, location, expected

    @staticmethod
    def wasm_offset_line(document, offset):
        lines = document['lines']
        index = bisect_left(lines, offset, 1)
        return index+1 if index < len(lines) and lines[index] == offset else None

    def wasm_document_line(self, source, offset):
        reference = source.get('sourceReference') or self.wasm_document_reference(source.get('path'))
        line = self.wasm_offset_line(self.wasm_documents[reference], offset)
        if line is None: raise ValueError('current Wasm PC is absent from the instruction document')
        return line

    def invalidate_stop(self):
        self.breakpoint_view_level = None
        self.mutation_stop_key = None
        self.stop_key = None
        self.entry_frame = None
        self.native_reference_origins.clear()
        self.data_breakpoint_handles.clear()
        self.frames.clear()
        self.stack_frame_ids.clear()
        self.wasm_metadata_cache.clear(); self.structured_views.clear(); self.wasm_layout_groups.clear(); self.wasm_table_groups.clear(); self.frame_details.clear()
        self.scopes.clear()
        self.wasm_local_scope_stops.clear()
        self.native_frames.clear()
        self.native_register_scopes.clear()
        self.native_code_refs.clear()
        self.native_instruction_addresses.clear()
        self.source_frames.clear()
        self.source_frame_ordinals.clear()
        self.source_scope_stops.clear()
        self.source_object_views.clear()
        self.source_scope_frames.clear()
        self.source_pointer_views.clear()
        self.source_object_nodes = self.source_object_bytes = 0
        self.wasm_scope_stops.clear()
        self.wasip1_scope_stops.clear()
        self.ros_scope_stops.clear()
        self.host_trace_views.clear()
        self.wasm_object_views.clear(); self.deep_wasm_paths.clear(); self.wasm_path_indices = 0
        self.inline_frames.clear()

    def source_object_display(self, text, expected_key, frame_id, row):
        nodes = parse_source_object_display(text, row['stop_id'], row['thread'])
        if nodes is None:
            return source_evaluation_display(text)
        if not nodes:
            raise ValueError("empty source object display")
        retained = any(node['children'] for node in nodes)
        byte_count = len(text.encode('utf-8'))
        if retained and (self.source_object_nodes + len(nodes) > 8192 or self.source_object_bytes + byte_count > 512 * 1024):
            raise ValueError("copied source object views exceed the per-stop budget")
        references = [self.new_reference() if node['children'] else 0 for node in nodes]
        variables = []
        for index, node in enumerate(nodes):
            variable = dict(name=node['name'], type=node['type'],
                            value=_source_pretty_display(node['pretty']) if node.get('pretty') is not None else node['value'],
                            variablesReference=references[index], presentationHint={'attributes': ['readOnly']})
            if node['children']:
                variable['namedVariables'] = sum(not nodes[child]['indexed'] for child in node['children'])
                variable['indexedVariables'] = sum(nodes[child]['indexed'] for child in node['children'])
            if not self.supports_variable_type:
                variable.pop('type')
            variables.append(variable)
        # Allocate references only after the entire immutable copied image has
        # passed validation. Expansion serves this snapshot and issues status
        # checks only; labels cannot cause another print/read/dereference.
        for index, node in enumerate(nodes):
            if references[index]:
                self.source_object_views[references[index]] = (expected_key, frame_id,
                    tuple((dict(variables[child]), nodes[child]['indexed']) for child in node['children']))
        if retained:
            self.source_object_nodes += len(nodes)
            self.source_object_bytes += byte_count
        body = dict(variables[0]);body['result'] = body.pop('value');body.pop('name')
        return body

    def source_watch_packet(self, expected_key, frame_id, row, expression):
        """Evaluate in the authenticated source frame; keep optional failures local."""
        spelling = f"print-frame {row['thread']} {row['stop_id']} {row['ordinal']} {expression}"
        if len(spelling.encode("ascii")) > MAX_SOURCE_COMMAND:
            raise LocalRequestRefusal("source evaluation exceeds the controller's 512-byte command packet capacity")
        def current():
            if (self.state != "stopped" or self.stop_key != expected_key
                    or self.source_frame_ordinals.get(frame_id) != (expected_key, row)):
                raise ValueError("selected source frame retired during value copy")
        self.observe(self.command("status"), notify=False);current()
        # Only this exact read-only refusal is optional. A complete second
        # status must still authenticate the same stop before preserving IDs.
        result = self.broker.request(spelling)
        unavailable = "error: source value unavailable: current captured location, layout or single unshared local-memory read is unavailable\n"
        if isinstance(result, str) and result.startswith("error: ") and result != unavailable:
            raise RuntimeError(result.strip())
        self.observe(self.command("status"), notify=False);current()
        if result == unavailable:
            raise LocalRequestRefusal(result.strip())
        validate_source_evaluation_reply(result, row["stop_id"], row["thread"])
        return result

    def source_root_packet(self, expected_key, frame_id, row, name, dereference=False):
        """Read only a reselected current symbol; never use copied address bits."""
        if (not isinstance(name, str) or re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]{0,127}", name) is None
                or name in ("true", "false", "nil", "len", "cap", "sizeof", "alignof")
                or not row["current"]):
            raise ValueError("an actual current source symbol is required")
        def current():
            if (self.state != "stopped" or self.stop_key != expected_key
                    or self.source_frame_ordinals.get(frame_id) != (expected_key, row)
                    or frame_id in self.native_frames):
                raise ValueError("source symbol belongs to a retired source frame")
        self.observe(self.command("status"), notify=False);current()
        # Only this finite spelling can take the optional read path. Logical
        # unavailability is NOT permission to retry a transport/malformed error.
        expression = ("*" if dereference else "") + name
        try:
            reply = self.broker.request(f"print-frame {row['thread']} {row['stop_id']} {row['ordinal']} {expression}")
        except (OSError, ValueError, RuntimeError, ConnectionError):
            self.invalidate_stop()
            raise
        self.observe(self.command("status"), notify=False);current()
        unavailable = "error: source value unavailable: current captured location, layout or single unshared local-memory read is unavailable\n"
        if reply == unavailable:
            return None
        if not isinstance(reply, str) or reply.startswith("error: "):
            raise ValueError("source symbol read failed: " + str(reply).strip())
        validate_source_evaluation_reply(reply, row["stop_id"], row["thread"])
        if not reply.startswith(f"source-value stop={row['stop_id']} name={expression}\n"):
            return None  # Numeric/extended packets keep their original scope row.
        nodes = parse_source_object_display(reply, row["stop_id"], row["thread"])
        return (reply, nodes) if nodes else None

    def source_scope_objects(self, reference, expected_key, row, variables, all_variables):
        frame_id = self.source_scope_frames.get(reference)
        if frame_id is None:
            return variables  # A legacy display label grants no frame selection.
        counts = {}
        for variable in all_variables:
            counts[variable["name"]] = counts.get(variable["name"], 0) + 1
        reads, projected_bytes, result = 0, 0, []
        for variable in variables:
            name = variable["name"]
            if (reads >= 32 or counts[name] != 1
                    or variable["value"] != "unavailable (unsupported or unknown scalar type)"
                    or re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]{0,127}", name) is None
                    or name in ("true", "false", "nil", "len", "cap", "sizeof", "alignof")):
                result.append(variable);continue
            reads += 1
            packet = self.source_root_packet(expected_key, frame_id, row, name)
            if packet is None:
                result.append(variable);continue
            text, nodes = packet
            # Bound the extra scope reply metadata before creating any views.
            cost = len(nodes[0]["type"]) * 2 + len(nodes[0]["value"]) * 2 + 256
            if projected_bytes + cost > 65536:
                result.append(variable);continue
            projected_bytes += cost
            display = self.source_object_display(text, expected_key, frame_id, row)
            value = dict(display);value["name"] = name;value["value"] = value.pop("result")
            # Pointer values are only display. A lazy view stores the original
            # validated symbol/frame, never an offset decoded from these bits.
            if re.fullmatch(r"guest:0x[0-9a-fA-F]{1,16}", value["value"]) and int(value["value"][8:], 16) != 0:
                size = len(text.encode("utf-8"))
                if self.source_object_nodes + 1 > 8192 or self.source_object_bytes + size > 512 * 1024:
                    raise ValueError("source pointer views exceed the per-stop budget")
                pointer = self.new_reference()
                self.source_pointer_views[pointer] = (expected_key, frame_id, row, name)
                self.source_object_nodes += 1;self.source_object_bytes += size
                value["variablesReference"] = pointer
            result.append(value)
        return result

    def source_pointer_members(self, reference):
        expected_key, frame_id, row, name = self.source_pointer_views[reference]
        packet = self.source_root_packet(expected_key, frame_id, row, name, dereference=True)
        if reference not in self.source_pointer_views:
            raise ValueError("source pointer view retired during its read")
        if packet is None:
            value = dict(name="<unavailable>", value="pointee has no supported captured layout or guest-memory read",
                         variablesReference=0, presentationHint={"attributes": ["readOnly"]})
            copied = ((value, False),)
        else:
            text, _ = packet
            display = self.source_object_display(text, expected_key, frame_id, row)
            copied_reference = display["variablesReference"]
            if copied_reference:
                _, _, copied = self.source_object_views.pop(copied_reference)
            else:
                size = len(text.encode("utf-8"))
                if self.source_object_nodes + 1 > 8192 or self.source_object_bytes + size > 512 * 1024:
                    raise ValueError("copied source pointees exceed the per-stop budget")
                self.source_object_nodes += 1;self.source_object_bytes += size
                value = dict(display);value["name"] = "*";value["value"] = value.pop("result")
                copied = ((value, False),)
        # From this point expansion serves the copied snapshot only. Member
        # labels and nested pointers cannot create another read recipe.
        self.source_object_views[reference] = (expected_key, frame_id, copied)
        del self.source_pointer_views[reference]

    def query_native_registers(self, frame_id):
        frame = self.frames.get(frame_id)
        expected_key = self.stop_key
        if frame_id not in self.native_frames or frame is None or frame[1] != -1 or expected_key is None:
            raise ValueError("current native frame required")
        self.observe(self.command("status"), notify=False)
        if self.state != "stopped" or self.stop_key != expected_key or frame_id not in self.native_frames:
            raise ValueError("native registers belong to a retired stop")
        locations = [row for row in self.threads if row["id"] == frame[0]]
        if len(locations) != 1 or "stop_id" not in locations[0] or "native_pc" not in locations[0]:
            raise ValueError("identified native instruction stop required")
        architecture, values = parse_native_registers(self.command(f"info registers {frame[0]} {locations[0]['stop_id']} all"), locations[0])
        self.observe(self.command("status"), notify=False)
        if self.state != "stopped" or self.stop_key != expected_key or frame_id not in self.native_frames:
            raise ValueError("native registers retired during copy")
        return architecture, values

    def current_frame(self, frame_id):
        frame = self.frames.get(frame_id)
        expected_key = self.stop_key
        if frame is None or expected_key is None:
            raise LocalRequestRefusal("stale or unknown stack frame")
        # A different controller can advance the VM before the adapter's idle
        # poll. Never publish a new scope or source from a cached stopped label.
        self.observe(self.command("status"), notify=False)
        if self.state != "stopped" or self.stop_key != expected_key or frame_id not in self.frames:
            raise LocalRequestRefusal("stack frame belongs to a retired stop")
        return frame

    def stack_frame_reference(self, *identity):
        # Repeated stackTrace requests at one authenticated stop must preserve
        # frame identity, including the native instruction reference. VS Code
        # compares this identity to distinguish the current (yellow) frame from
        # a selected caller (green). invalidate_stop retires the entire map.
        if self.stop_key is None:
            raise LocalRequestRefusal("stack frame requires a current stop")
        reference = self.stack_frame_ids.get(identity)
        if reference is None:
            reference = self.new_reference()
            self.stack_frame_ids[identity] = reference
        return reference

    def new_reference(self):
        # DAP frame/scope references are session-unique signed 32-bit IDs.
        # Exhaustion refuses a new reference; it must never wrap to an old ID.
        if not 0 < self.next_reference <= (1 << 31) - 1:
            raise ValueError("DAP stopped-reference space exhausted")
        reference = self.next_reference
        self.next_reference += 1
        return reference

    def _decode_status(self, reply):
        try:
            if self.debug_permissions == "limited":
                match = re.fullmatch(r"limited status=([0-4]) stop-id ([0-9]+) participants=([0-9]+) reason=([0-9]+) exit-status=([0-9]+)\n", reply)
                if match is None:
                    raise ValueError("invalid limited diagnostic status")
                state, stop, count, reason, code = map(int, match.groups())
                if any(n >= 1 << 64 for n in (stop, count, reason, code)):
                    raise ValueError("limited diagnostic integer exceeds u64")
                self.limited_stop_id = stop
                self.event("uwvm/diagnostics", {"permissions": "limited", "stopId": stop,
                           "participants": count, "reason": reason, "redacted": True})
                return ("running", "running", "stopped", "exited", "closed")[state], "exception", [], code
            first = reply.splitlines()[0] if reply else ''
            self.threaded_profile = any(re.fullmatch(r"threaded-profile events=[0-9]+ cursor=[0-9]+ journal=[0-6]", line) for line in reply.splitlines())
            self.stop_description = first.removeprefix('stopped: ') if first.startswith('stopped: ') else ('Initial Wasm entry' if first.startswith('prepared;') else None)
            return parse_status(reply)
        except ValueError:
            self.invalidate_stop()
            raise

    def observe(self, reply, notify=True):
        return self._commit_status(self._decode_status(reply), notify)

    def _commit_status(self, snapshot, notify=True):
        # Only a previously decoded snapshot reaches this publication path.
        state, reason, threads, code = snapshot
        self.threads = threads
        self.state = state
        if state == "stopped":
            self.thread_replay_terminal_code = None
            key = (("limited", self.limited_stop_id) if self.debug_permissions == "limited" else
                   (reason, tuple((t["id"], t["module"], t["function"], t["offset"],
                                  t["generation"], t.get("native_pc"), t.get("stop_id")) for t in threads)))
            changed = key != self.stop_key
            if changed:
                self.stop_key = key
                self.mutation_stop_key = None
                self.breakpoint_view_level = None
                hit = next((row for row in threads if row.get("breakpoint_levels")), None) if reason == "breakpoint" else None
                if hit is not None:
                    hit_levels = hit["breakpoint_levels"]
                    # Simultaneous hits keep the selected level when it is one
                    # of the actual hits; otherwise prefer their reported order.
                    level = self.step_level if self.step_level in hit_levels else hit_levels[0]
                    self.breakpoint_view_level = level
                    if level == "wasm": self.wasm_view_visible = True
                    if not self.step_level_locked and level != self.step_level:
                        self.step_level = level
                        self.event("uwvm/stepLevel", {"level": level, "locked": False})
                        self.event("capabilities", {"capabilities": debug_capabilities(self.debug_permissions, level, self.threaded_profile)})
                self.entry_frame = None
                self.native_reference_origins.clear()
                self.data_breakpoint_handles.clear()
                self.frames.clear()
                self.stack_frame_ids.clear()
                self.wasm_metadata_cache.clear(); self.structured_views.clear(); self.wasm_layout_groups.clear(); self.wasm_table_groups.clear(); self.frame_details.clear()
                self.scopes.clear()
                self.wasm_local_scope_stops.clear()
                self.native_frames.clear()
                self.native_register_scopes.clear()
                self.native_code_refs.clear()
                self.native_instruction_addresses.clear()
                self.source_frames.clear()
                self.source_frame_ordinals.clear()
                self.source_scope_stops.clear()
                self.source_object_views.clear()
                self.source_scope_frames.clear()
                self.source_pointer_views.clear()
                self.source_object_nodes = self.source_object_bytes = 0
                self.wasm_scope_stops.clear()
                self.wasip1_scope_stops.clear()
                self.ros_scope_stops.clear()
                self.wasm_object_views.clear(); self.deep_wasm_paths.clear(); self.wasm_path_indices = 0
                self.inline_frames.clear()
                # DAP clients can retain an old frame/scope ID across stops.
                # Keep IDs session-unique so an old request cannot alias a
                # different frame after this snapshot is replaced.
            if notify:
                event = {"reason": reason, "allThreadsStopped": True}
                if self.stop_description and self.debug_permissions != 'limited': event['description'] = self.stop_description
                if threads:
                    selected = next((row for row in threads if row.get("breakpoint_levels")), threads[0])
                    event["threadId"] = selected["id"]
                    if self.breakpoint_view_level:
                        event["uwvmBreakpointLevel"] = self.breakpoint_view_level
                        event["uwvmStopId"] = str(selected["stop_id"])
                        if selected.get("breakpoint_id"): event["hitBreakpointIds"] = [selected["breakpoint_id"]]
                self.event("stopped", event)
            return changed
        elif state == "exited":
            self.invalidate_stop()
            if self.threaded_profile:
                # The Guest cohort joined, but the authenticated host session
                # still owns its recording and can reconstruct it. Terminated
                # would make a normal IDE tear down that replay entry point.
                if self.thread_replay_terminal_code != code:
                    self.thread_replay_terminal_code = code
                    self.event("uwvm/threadReplay", {"state": "joined", "exitCode": code or 0,
                                                      "stopId": "0", "canReplay": True})
                    self.event("output", {"category": "console", "output":
                        f"WASI Threads cohort exited ({code or 0}); recording and replay remain available.\n"})
                return False
            if not self.finished:
                self.finished = True
                self.event("exited", {"exitCode": code or 0})
                self.event("terminated")
        elif state == "running":
            self.thread_replay_terminal_code = None
            self.invalidate_stop()
        elif state == "closed":
            self.invalidate_stop()
            if not self.finished:
                self.finished = True
                self.event("terminated")
        return False

    def sync_breakpoints(self):
        if self.threaded_profile: return []
        if self.debug_permissions not in ('full', 'read-only') or self.state != 'stopped': return []
        text = self.command('info breakpoints')
        rows = []
        if text != 'no breakpoints\n':
            for line in text.splitlines():
                m = re.fullmatch(r'breakpoint (\d+) module=(\d+) function=(\d+) kind=(asm|wasm|source) byte-offset=(\d+) temporary=(yes|no) enabled=(yes|no) hits=(\d+) ignore=(\d+)(?: condition=(.*))?', line)
                if m is None: raise ValueError('invalid breakpoint inventory')
                identifier, module, function, offset, hits, ignore = (int(m[i]) for i in (1, 2, 3, 5, 8, 9))
                if not identifier or any(v >= 1 << 64 for v in (identifier, module, function, offset, hits, ignore)):
                    raise ValueError('breakpoint identity exceeds its exact width')
                rows.append(dict(id=identifier, module=str(module), function=str(function), kind='asm' if m[4]=='asm' else 'wasm', origin=m[4],
                    offset=str(offset), temporary=m[6]=='yes', enabled=m[7]=='yes', hits=str(hits),
                    ignore=str(ignore), condition=m[10] or ''))
        if len({r['id'] for r in rows}) != len(rows): raise ValueError('ambiguous breakpoint inventory')
        inventory = {r['id']: r for r in rows}
        displays = {}
        for row in rows:
            identifier = row['id']
            display = dict(id=identifier, verified=True, **self.breakpoint_locations.get(identifier, {}))
            if row['kind'] == 'wasm' and 'source' not in display:
                for doc in reversed(tuple(self.wasm_documents.values())):
                    if (doc['module'], doc['function']) == (int(row['module']), int(row['function'])) and 'source' in doc and self.wasm_offset_line(doc, int(row['offset'])) is not None:
                        display.update(source=doc['source'], line=self.wasm_offset_line(doc, int(row['offset'])))
                        break
                display.setdefault('instructionReference', f"wasm:{row['module']}:{row['function']}:{row['offset']}")
            display['message'] = ('Enabled' if row['enabled'] else 'Disabled') + (' · temporary' if row['temporary'] else '')
            # Level of the point as the user created it: a source line, a Wasm
            # instruction or an owned JIT instruction. The VM stores source
            # points as Wasm-offset points, so the adapter keeps their origin.
            location_path = (display.get('source') or {}).get('path', '')
            row['level'] = ('asm' if row['kind'] == 'asm' else
                            'source' if row.get('origin') == 'source' or identifier in self.source_breakpoint_ids or
                                (location_path and not location_path.startswith(('uwvm-wasm:', '/uwvm-wasm/'))) else 'wasm')
            if row['level'] == 'source' and 'source' in display:
                row['source'] = {'path': display['source'].get('path'), 'line': display.get('line')}
            displays[identifier] = display
            if self.breakpoint_displays.get(identifier) != display:
                if identifier in self.published_breakpoints or ('source' in display and not self.complete_editor_breakpoints):
                    self.event('breakpoint', {'reason': 'changed' if identifier in self.published_breakpoints else 'new', 'breakpoint': display})
                    self.published_breakpoints.add(identifier)
            if 'source' in display:
                self.breakpoint_locations[identifier] = {key: display[key] for key in ('source', 'line') if key in display}
        for identifier in self.breakpoint_inventory.keys()-inventory.keys():
            self.event('breakpoint', {'reason': 'removed', 'breakpoint': {'id': identifier}})
            self.breakpoint_locations.pop(identifier, None)
            self.source_breakpoint_specs.pop(identifier, None)
            self.source_breakpoint_ids.discard(identifier)
            self.published_breakpoints.discard(identifier)
        if inventory != self.breakpoint_inventory or displays != self.breakpoint_displays:
            self.event('uwvm/breakpoints', {'available': True, 'rows': rows, 'locations': {str(k): v for k, v in displays.items()}})
        self.breakpoint_inventory, self.breakpoint_displays = inventory, displays
        return rows

    def canonical_breakpoint_source(self, source):
        if not isinstance(source, dict): raise ValueError('source object required')
        path = source.get('path')
        if not isinstance(path, str) or not path or any(ord(c) < 32 for c in path):
            raise ValueError('source path required')
        reference = self.wasm_document_reference(path)
        if reference is not None:
            if source.get('sourceReference', 0) not in (0, reference):
                raise ValueError('Wasm document URI/reference mismatch')
            # VS Code percent-encodes the URI query when it sends DAP requests.
            # One immutable document must still have exactly one owner key.
            return dict(self.wasm_documents[reference]['source'])
        return source

    def describe_source_breakpoints(self, source, points):
        # A complete-state editor sends both enabled and disabled points through
        # uwvm/editorBreakpoints. Its standard DAP traffic can be an old echo of
        # our own SourceBreakpoint API update. Acknowledge it without mutation.
        if not isinstance(points, list): raise ValueError('invalid source breakpoint inventory')
        for point in points:
            if not isinstance(point, dict) or type(point.get('line')) is not int or not 0 < point['line'] < 1 << 64:
                raise ValueError('valid source lines required')
            breakpoint_ignore_count(point)
            breakpoint_condition_suffix(point)
        self.sync_breakpoints()
        result = []
        for point in points:
            matches = [identifier for identifier, location in self.breakpoint_locations.items()
                       if identifier in self.breakpoint_inventory and location.get('source', {}).get('path') == source['path']
                       and location.get('line') == point['line']]
            if len(matches) == 1:
                self.published_breakpoints.add(matches[0])
                result.append(dict(id=matches[0], verified=True, line=point['line']))
            else:
                result.append(dict(verified=False, line=point['line'], message=(
                    'Waiting for the complete editor breakpoint state' if not matches else
                    'Multiple runtime breakpoints share this line; use the Breakpoints window')))
        return result

    def reconcile_source_breakpoints(self, source, points, *, preserve_missing=False, publish_response=True):
        if not isinstance(source, dict) or not isinstance(points, list):
            raise ValueError('invalid source breakpoint inventory')
        path = source.get('path')
        if not isinstance(path, str) or not path or any(ord(c) < 32 for c in path):
            raise ValueError('source path required')
        # Validate the complete request before changing an existing point.
        prepared = []
        for point in points:
            if not isinstance(point, dict) or type(point.get('line')) is not int or not 0 < point['line'] < 1 << 64:
                raise ValueError('valid source lines required')
            if type(point.get('enabled', True)) is not bool:
                raise ValueError('enabled must be boolean')
            prepared.append((point, breakpoint_ignore_count(point) or 0, point.get('condition', '')))
        self.sync_breakpoints()
        owned = set(self.breakpoints.get(path, []))
        # Adopt console points at this actual document coordinate. Reuse keeps
        # their hit counts, one-shot policy and callbacks intact.
        owned.update(identifier for identifier, location in self.breakpoint_locations.items()
                     if location.get('source', {}).get('path') == path)
        owned &= self.breakpoint_inventory.keys()
        remaining, keep, registered = set(owned), set(), []
        for point, ignore, condition in prepared:
            line = point['line']
            try:
                matches = [identifier for identifier in remaining
                           if self.breakpoint_locations.get(identifier, {}).get('line') == line]
                if len(matches) > 1:
                    keep.update(matches); remaining.difference_update(matches)
                    raise ValueError('multiple runtime breakpoints share this source line; select their IDs in the Breakpoints window')
                if matches:
                    identifier = matches[0]; remaining.remove(identifier); keep.add(identifier)
                    row = self.breakpoint_inventory[identifier]
                    if row['condition'] != condition:
                        self.command(f'condition {identifier}' + (' '+condition if condition else ''))
                    old_spec = self.source_breakpoint_specs.get(identifier)
                    # ignore is a remaining count. Never reset it just because
                    # VS Code repeats the same requested hit threshold.
                    if (old_spec is None and int(row['ignore']) != ignore) or (old_spec is not None and old_spec[1] != ignore):
                        self.command(f'ignore {identifier} {ignore}')
                    if row['enabled'] != point.get('enabled', True):
                        self.command(('enable ' if point.get('enabled', True) else 'disable ')+str(identifier))
                else:
                    ref = self.wasm_document_reference(path)
                    explicit = source.get('sourceReference', 0)
                    if ref is not None and explicit not in (0, ref): raise ValueError('Wasm document URI/reference mismatch')
                    suffix = (f' ignore {ignore}' if ignore else '')+breakpoint_condition_suffix(point)
                    if explicit or ref is not None:
                        document, _, _ = self.current_wasm_document(unsigned_id(explicit or ref, 'Wasm source reference'))
                        if line > len(document['lines']) or document['lines'][line-1] is None:
                            raise ValueError('select an executable Wasm instruction line')
                        reply = self.command(f"breakwasm {document['module']} {document['function']} {document['lines'][line-1]}{suffix}")
                    else:
                        compiler_path = map_source_path(path, self.source_map, reverse=True)
                        reply = self.command(f'breaksource {self.module_id} {compiler_path}:{line}{suffix}')
                    match = BREAK_RE.match(reply)
                    if match is None: raise RuntimeError(reply.strip())
                    identifier = int(match[1]); keep.add(identifier)
                    self.breakpoint_locations[identifier] = dict(source=dict(source), line=line)
                    if not (explicit or ref is not None): self.source_breakpoint_ids.add(identifier)
                    if not point.get('enabled', True): self.command(f'disable {identifier}')
                self.source_breakpoint_specs[identifier] = (condition, ignore)
                if publish_response: self.published_breakpoints.add(identifier)
                registered.append(dict(id=identifier, verified=True, line=line))
            except (ValueError, RuntimeError) as error:
                registered.append(dict(verified=False, line=line, message=str(error)))
        for identifier in remaining:
            if preserve_missing:
                if self.breakpoint_inventory[identifier]['enabled']: self.command(f'disable {identifier}')
                keep.add(identifier)
            else:
                self.command(f'delete {identifier}')
                self.source_breakpoint_specs.pop(identifier, None)
        self.breakpoints[path] = list(sorted(keep))
        return registered

    def native_breakpoint(self, point):
        reference, displacement = point.get('instructionReference'), point.get('offset', 0)
        if (not isinstance(reference, str) or type(displacement) is not int or
                not -(1 << 63) <= displacement < (1 << 63)):
            raise ValueError('a current displayed Wasm JIT instruction is required')
        origin = None
        if re.fullmatch(r'0x[0-9a-fA-F]{1,16}', reference):
            address = int(reference, 16) + displacement
        elif re.fullmatch(r'uwvm-native-(?:stop|code):[1-9][0-9]{0,9}', reference):
            origin = self.native_reference_origins.get(reference)
            if origin is None or origin[0] != self.stop_key:
                raise ValueError('native instruction reference belongs to a retired or undisplayed stop')
            address = origin[1][6] + displacement
        else:
            raise ValueError('a current displayed Wasm JIT instruction is required')
        if not 0 < address < (1 << 64):
            raise ValueError('native instruction displacement exceeds its address width')
        saved = self.native_instruction_addresses.get(address)
        if saved is None: raise ValueError('native breakpoint address was not issued by the current owned disassembly')
        expected, location, identity = saved
        if origin is not None and (origin[0] != expected or origin[1] != identity[:9]):
            raise ValueError('instruction displacement crosses its authenticated JIT owner')
        self.observe(self.command('status'), notify=False)
        if self.stop_key != expected or self.native_instruction_addresses.get(address) != saved:
            raise ValueError('native instruction belongs to a retired stop')
        if not self.threads or self.threads[0]['id'] != location['id']:
            raise ValueError('native breakpoint creation requires the controller-selected current participant')
        if (self.wasm_source_session and "native_pc" not in self.threads[0]
                and self.debug_permissions == "full" and len(self.threads) == 1
                and "stop_id" in self.threads[0]):
            cur_t = self.threads[0]
            cap_reply = self.command(f"inspect asm {cur_t['id']} {cur_t['stop_id']}")
            cap_snap = self._decode_status(cap_reply)
            if cap_snap[0] == "stopped" and len(cap_snap[2]) == 1 and "native_pc" in cap_snap[2][0]:
                self._commit_status(cap_snap, notify=False)
                location = self.threads[0]
        fresh, _ = self.native_range_page(location, 1, 0, 0, False)
        if fresh[:9] != identity[:9]: raise ValueError('native function owner or generation changed')
        ignore = breakpoint_ignore_count(point)
        suffix = ('' if ignore is None else f' ignore {ignore}')+breakpoint_condition_suffix(point)
        reply = self.command(f"breakasm {address-identity[7]}{suffix}")
        matched = BREAK_RE.match(reply)
        if not matched: raise ValueError(reply.strip())
        identifier = int(matched[1]);self.instruction_breakpoints.append(identifier)
        display = {'instructionReference': reference, 'offset': displacement}
        self.breakpoint_locations[identifier] = display
        return dict(id=identifier, verified=True, **display)

    def poll(self):
        self.finish_update_requests()
        if self.snapshot_restore_pending:
            return
        if self.broker is not None and not self.finished:
            try:
                self.observe(self.command("status"))
                self.sync_breakpoints()
            except UpdateCoordinatorBusy:
                # PREPARE's actual drain/compilation owns the native management
                # lock. This exact reply proves status was not dispatched. Keep
                # the authenticated connection and poll observation later; no
                # execution-changing command or update frame is resubmitted.
                pass

    def begin_update_request(self, request, frame):
        if self.pending_update is not None:
            raise ValueError("an independent update request is already pending; no request was submitted")
        from signed_update import submit
        directory = self.update_socket_dir
        self.invalidate_stop()
        self.pending_update = request

        def forward_once():
            try:
                result = submit(directory, frame)
            except Exception as error:
                self.update_results.put((request, None, str(error)))
            else:
                self.update_results.put((request, result, None))

        # The update channel has its own authenticated transport. Its worker
        # never touches the debug broker, adapter state, or DAP output. A call
        # stopped at a guest breakpoint must still accept IDE continue. EOF
        # does not cancel/replay the decision: the host relay drains its reply
        # even if this daemon's original client disappears.
        try:
            threading.Thread(target=forward_once, daemon=True).start()
        except Exception:
            self.pending_update = None
            raise

    def finish_update_requests(self):
        try:
            request, result, error = self.update_results.get_nowait()
        except queue.Empty:
            return
        if request is not self.pending_update:
            raise RuntimeError("independent update completion identity differs")
        self.pending_update = None
        self.invalidate_stop()
        if self.supports_invalidated_event:
            self.event("invalidated", {"areas": ["stacks", "variables"]})
        self.respond(request, result, error)


    def native_range_page(self, location, count, byte_offset, instruction_offset, resolve_symbols):
        text = self.command(f"disassemble-range {location['id']} {location['stop_id']} {count} "
                            f"{byte_offset} {instruction_offset} {int(resolve_symbols)}")
        return parse_native_disassembly_range(text, location, count, byte_offset, instruction_offset, resolve_symbols)

    def qualify_native_code_reference(self, location):
        # A top physical cooperative frame gets code display permission only
        # after a REAL private-owner readonly query, not from its Wasm offset.
        expected_key = self.stop_key
        if expected_key is None or "stop_id" not in location or "native_pc" in location:
            return None
        try:
            identity, rows = self.native_range_page(location, 1, 0, 0, False)
            self.observe(self.command("status"), notify=False)
            current = [entry for entry in self.threads if entry["id"] == location["id"]]
            if (self.state != "stopped" or self.stop_key != expected_key or current != [location]
                    or len(rows) != 1):
                return None
            reference = next((ref for ref, saved in self.native_code_refs.items()
                              if saved == (location["id"], expected_key, identity)), None)
            if reference is None: reference = self.new_reference()
            self.native_code_refs[reference] = (location["id"], expected_key, identity)
            return f"uwvm-native-code:{reference}"
        except NativeLandingUnavailable:
            # Full stop identity must still match after the optional read.
            self.observe(self.command("status"), notify=False)
            if (self.state != "stopped" or self.stop_key != expected_key
                    or [entry for entry in self.threads if entry["id"] == location["id"]] != [location]):
                raise ValueError("stop changed while native code was unavailable")
            return None
        except (OSError, ValueError, RuntimeError, ConnectionError) as error:
            # No qualified owner/backend is an explicit lack of code reference;
            # it never becomes a source/locals/address capability.
            if not self.native_code_diagnostic_emitted:
                self.native_code_diagnostic_emitted = True
                self.event("output", {
                    "category": "stderr",
                    "output": (
                        "Native disassembly is unavailable: the runtime did not provide "
                        "a valid stopped-code range. Build the runtime and debugger adapter "
                        "from the same revision with native debug support enabled. "
                        "An older runtime cannot supply the current range protocol. "
                        f"Details: {str(error)[:256]}\n"
                    ),
                })
            raise

    def disassemble_owned_range(self, request, args, reference, count, *, source_document=False):
        match = re.fullmatch(r"uwvm-native-(stop|code):([1-9][0-9]{0,9})", reference)
        if match is None:
            raise ValueError("current opaque native instruction reference required")
        kind, identifier = match[1], int(match[2])
        expected_key = self.stop_key
        if kind == "stop":
            frame = self.frames.get(identifier)
            if frame is None or identifier not in self.native_frames or frame[1] != -1:
                raise LocalRequestRefusal("stale native stopped-frame reference")
            thread, saved_identity = frame[0], None
        else:
            saved = self.native_code_refs.get(identifier)
            if saved is None or saved[1] != expected_key:
                raise LocalRequestRefusal("stale cooperative native-code reference")
            thread, _, saved_identity = saved
        if expected_key is None:
            raise LocalRequestRefusal("native reference has no current stop")
        self.observe(self.command("status"))
        current = [entry for entry in self.threads if entry["id"] == thread]
        if (self.state != "stopped" or self.stop_key != expected_key or len(current) != 1 or
                "stop_id" not in current[0] or
                (kind == "stop" and (identifier not in self.native_frames or "native_pc" not in current[0])) or
                (kind == "code" and (identifier not in self.native_code_refs or "native_pc" in current[0]))):
            raise ValueError("native reference belongs to a retired or unidentified stop")
        location = current[0]
        byte_offset, instruction_offset = args.get("offset", 0), args.get("instructionOffset", 0)
        resolve = args.get("resolveSymbols", False)
        identity, instructions = None, []
        for first in range(0, count, 32):
            page_count = min(32, count - first)
            # Separate fresh complete observations around EACH <=32-row page.
            # An invisible external resume+same-PC repark has a distinct stop ID.
            self.observe(self.command("status"))
            if self.state != "stopped" or self.stop_key != expected_key:
                raise ValueError("native stop changed before disassembly page")
            page_offset = instruction_offset + first
            if page_offset >= 1 << 63:
                # Later pages beyond the signed wire extent cannot name an
                # instruction in a representable owned function. Keep checking
                # the exact live stop, and emit only address-free invalid rows.
                if identity is None:
                    raise ValueError("native page has no qualified owner")
                page_identity = identity
                page = [{"address": "-1", "instruction": "<unavailable instruction>",
                         "presentationHint": "invalid"} for _ in range(page_count)]
            else:
                page_identity, page = self.native_range_page(location, page_count, byte_offset, page_offset, resolve)
            self.observe(self.command("status"))
            if (self.state != "stopped" or self.stop_key != expected_key or
                    (kind == "stop" and identifier not in self.native_frames) or
                    (kind == "code" and identifier not in self.native_code_refs)):
                raise ValueError("native stop changed during disassembly page")
            if saved_identity is not None and page_identity[:9] != saved_identity[:9]:
                raise ValueError("native code owner changed after reference qualification")
            if identity is None:
                identity = page_identity
            elif page_identity != identity:
                raise ValueError("native code owner or compilation generation changed between pages")
            instructions.extend(page)
        # Across pages the same real owner must preserve an unbroken decoded
        # region. Prefix/trailing fillers carry no invented or readable address.
        previous_end, normal, trailing, symbol = None, False, False, None
        for row in instructions:
            if row["presentationHint"] == "invalid":
                if normal or (byte_offset == 0 and instruction_offset == 0):
                    trailing = True
                continue
            if trailing:
                # Every page was still authenticated against the same stop and
                # owner above. A hidden row ends public continuity: later pages
                # contribute invalid fillers without bytes/text or invented PC.
                row.clear()
                row.update(address="-1", instruction="<unavailable instruction>", presentationHint="invalid")
                continue
            address = int(row["address"], 16)
            if previous_end is not None and address != previous_end:
                raise ValueError("native page boundaries are not contiguous")
            previous_end, normal = address + len(row["instructionBytes"].split()), True
            if "symbol" in row:
                if symbol is None:
                    symbol = row["symbol"]
                elif row["symbol"] != symbol:
                    raise ValueError("native function display name changed between pages")
        if len(instructions) != count:
            raise ValueError("native paged count differs")
        for row in instructions:
            if row.get('presentationHint') != 'invalid':
                self.native_instruction_addresses[int(row['address'], 16)] = (expected_key, dict(location), identity)
        self.native_reference_origins[reference] = (expected_key, identity[:9])
        if source_document:
            return instructions
        self.respond(request, {"instructions": instructions})

    def query_boundary_snapshot_dict(self, location):
        if "native_pc" not in location or "stop_id" not in location or self.debug_permissions not in ("full", "read-only"):
            return {"available": False, "valid": False}
        try:
            raw = self.command(f"boundary-snapshot {location['id']} {location['stop_id']}")
        except (OSError, ValueError, RuntimeError, ConnectionError):
            return {"available": False, "valid": False}
        if not raw.startswith("boundary-snapshot "):
            return {"available": False, "valid": False}
        header = raw.splitlines()[0]
        bstop_m = re.search(r"boundary-stop=(\d+)", header)
        mod_m = re.search(r"module=(\d+)", header)
        fn_m = re.search(r"function=(\d+)", header)
        off_m = re.search(r"wasm-offset=(\d+)", header)
        wasm_locals = []
        out = {
            "available": True,
            "valid": True,
            "stopId": str(location["stop_id"]),
            "boundaryStopId": bstop_m.group(1) if bstop_m else "",
            "module": mod_m.group(1) if mod_m else str(location["module"]),
            "function": fn_m.group(1) if fn_m else str(location["function"]),
            "wasmOffset": off_m.group(1) if off_m else str(location["offset"]),
            "source": None,
            "sourceLocals": [],
            "wasmLocals": wasm_locals,
            "locals": wasm_locals,
            "wasmOperands": [],
            "wasip1Fds": [],
        }
        for line in raw.splitlines()[1:]:
            if line.startswith("source-anchor "):
                ms = re.match(r'source-anchor line=(\d+) column=(\d+) file="([^"]*)"', line)
                if ms:
                    raw_file = bytes(ms.group(3), "utf-8").decode("unicode_escape", "replace")
                    try:
                        mapped = map_source_path(raw_file, self.source_map)
                    except ValueError:
                        mapped = raw_file
                    out["source"] = {"path": mapped, "line": int(ms.group(1)), "column": int(ms.group(2))}
            elif line.startswith("  source-local "):
                ms = re.match(r'  source-local param=(\d+) name="([^"]*)" type="([^"]*)" value="([^"]*)"', line)
                if ms:
                    out["sourceLocals"].append({
                        "name": ms.group(2),
                        "type": ms.group(3),
                        "value": ms.group(4),
                        "parameter": ms.group(1) == "1",
                    })
            elif line.startswith("  wasm-local "):
                out["wasmLocals"].append(line.strip()[len("wasm-local "):])
            elif line.startswith("  wasm-operand "):
                out["wasmOperands"].append(line.strip()[len("wasm-operand "):])
            elif line.startswith("  wasip1-fd "):
                out["wasip1Fds"].append(line.strip()[len("wasip1-fd "):])
        return out

    def build_asm_document(self, args):
        self.observe(self.command("status"), notify=False)
        candidates = [t for t in self.threads if "stop_id" in t]
        if self.state != "stopped" or self.stop_key is None or not candidates:
            raise LocalRequestRefusal("Assembly view requires a current stopped thread")
        if self.debug_permissions not in ("full", "read-only"):
            raise LocalRequestRefusal("Assembly view requires inspection permission")
        expected_key = self.stop_key
        req_tid = args.get("threadId")
        location = next((t for t in candidates if req_tid is not None and t["id"] == req_tid),
                        next((t for t in candidates if "native_pc" in t), candidates[0]))
        if location.get("retained_host"):
            raise LocalRequestRefusal("Assembly is unavailable while parked in a retained host call")
        self.sync_breakpoints()

        # Probe current instruction to discover owner_begin / owner_end, then binary-search
        # backward to the first owned instruction so we display the entire function cleanly.
        try:
            identity, probe = self.native_range_page(location, 1, 0, 0, True)
        except NativeLandingUnavailable as exc:
            raise LocalRequestRefusal("JIT assembly is unavailable at this stop") from exc
        if not probe or probe[0].get("presentationHint") == "invalid":
            raise LocalRequestRefusal("JIT assembly is unavailable at this stop")

        owner_begin, owner_end = identity[7], identity[8]
        active_pc = identity[6]
        module_id, func_id = identity[2], identity[3]
        func_name = probe[0].get("symbol") or self.wasm_function_name(module_id, func_id)

        # Find earliest instruction offset >= -512 inside [owner_begin, owner_end)
        lo, hi = -512, 0
        _, check_lo = self.native_range_page(location, 1, 0, lo, False)
        if check_lo and check_lo[0].get("presentationHint") != "invalid":
            first_ord = lo
        else:
            while hi - lo > 1:
                mid = (lo + hi) // 2
                _, cand = self.native_range_page(location, 1, 0, mid, False)
                if cand and cand[0].get("presentationHint") != "invalid":
                    hi = mid
                else:
                    lo = mid
            first_ord = hi

        bp_by_offset = {}
        for bid, bp in self.breakpoint_inventory.items():
            if bp.get("level") == "asm" and str(bp.get("module")) == str(module_id) and str(bp.get("function")) == str(func_id):
                try:
                    bp_by_offset[int(bp["offset"])] = {"id": bid, "enabled": bp.get("enabled", True)}
                except (KeyError, ValueError):
                    pass

        rows_out = []
        cursor = first_ord
        max_instructions = 1024
        while len(rows_out) < max_instructions:
            page_id, page = self.native_range_page(location, 32, 0, cursor, False)
            if page_id[:9] != identity[:9]:
                raise LocalRequestRefusal("JIT function owner changed while reading assembly")
            ended = False
            for r in page:
                if r.get("presentationHint") == "invalid":
                    ended = True
                    break
                addr = int(r["address"], 16)
                if not (owner_begin <= addr < owner_end):
                    ended = True
                    break
                self.native_instruction_addresses[addr] = (expected_key, dict(location), identity)
                fn_off = addr - owner_begin
                inst_txt = r.get("instruction", "")
                bp_info = bp_by_offset.get(fn_off)
                rows_out.append({
                    "pc": f"0x{addr:x}",
                    "address": f"0x{addr:x}",
                    "offset": str(fn_off),
                    "offsetHex": f"+0x{fn_off:03x}",
                    "bytes": r.get("instructionBytes", ""),
                    "instructionBytes": r.get("instructionBytes", ""),
                    "text": inst_txt,
                    "instruction": inst_txt,
                    "isCurrent": addr == active_pc,
                    "breakpoint": bp_info,
                    "breakpointId": bp_info["id"] if bp_info else None,
                    "breakpointEnabled": bp_info["enabled"] if bp_info else False,
                    **({"source": r["location"], "line": r["line"]} if r.get("location") and r.get("line") else {}),
                })
            if ended or len(page) < 32:
                break
            cursor += 32

        is_captured = "native_pc" in location
        boundary_snap = self.query_boundary_snapshot_dict(location) if is_captured else {
            "available": True,
            "valid": True,
            "module": str(module_id),
            "function": str(func_id),
            "wasmOffset": str(location.get("offset", 0)),
            "source": location.get("source"),
            "sourceLocals": [],
            "locals": [],
        }

        self.observe(self.command("status"), notify=False)
        if self.state != "stopped" or self.stop_key != expected_key:
            raise LocalRequestRefusal("Stop retired while reading assembly")

        return {
            "available": True,
            "captured": is_captured,
            "stopId": str(location["stop_id"]),
            "threadId": location["id"],
            "native": is_captured,
            "module": str(module_id),
            "function": str(func_id),
            "functionName": func_name,
            "ownerBegin": f"0x{owner_begin:x}",
            "ownerEnd": f"0x{owner_end:x}",
            "activePc": f"0x{active_pc:x}",
            "currentPc": f"0x{active_pc:x}",
            "boundarySnapshot": boundary_snap,
            "truncated": len(rows_out) >= max_instructions,
            "instructions": rows_out,
        }


    def query_wasithread_state(self, arguments):
        options = wasithread_state_options(arguments)
        expected, _, stop_id = self.cooperative_memory_stop()
        if any(item.get("stop_id") != stop_id for item in self.threads) or options.get("ifStop", stop_id) != stop_id:
            raise ValueError("I1T query requires the complete current stop")
        try:
            result = parse_wasithread_state(self.command(
                f"info wasithread {options['selection']} {options['start']} {options['count']} {stop_id}"), options, stop_id)
            self.observe(self.command("status"), notify=False)
            if self.state != "stopped" or self.stop_key != expected:
                raise ValueError("I1T query stop changed")
            return result
        except (OSError, ValueError, RuntimeError):
            self.invalidate_stop()
            raise

    def query_scene_state(self, arguments, *, expected_stop=None):
        """Copy scene metadata only inside one complete cooperative stop cohort.

        Independent debugger authorization remains enforced by command admission
        and the scene hook. No model, storage, driver or transport work is run.
        A failed copy retires references before any caller can reuse the stop.
        """
        options = scene_state_options(arguments)
        expected, _, stop_id = self.cooperative_memory_stop()
        if any(item.get("stop_id") != stop_id for item in self.threads):
            self.invalidate_stop()
            raise ValueError("scene metadata requires a complete stopped cohort")
        if expected_stop is not None and expected != expected_stop:
            raise ValueError("scene metadata belongs to a retired stop")
        if "ifStop" in options and options["ifStop"] != stop_id:
            raise ValueError("scene metadata request asserts a retired stop")
        words = ["info", "scene", options["selection"], "first="+str(options["start"]),
                 "count="+str(options["count"]), "if-stop="+str(stop_id)]
        for key in ("environment", "alias", "operation"):
            if key in options:
                words.append(key+"="+options[key])
        command = " ".join(words)
        if len(command) > 512:
            raise ValueError("scene query exceeds bounded console line")
        try:
            copied = parse_scene_state(self.command(command), options, stop_id)
            self.observe(self.command("status"), notify=False)
            if self.state != "stopped" or self.stop_key != expected:
                raise ValueError("scene metadata stop cohort changed during the copy")
            return copied
        except (OSError, ValueError, RuntimeError):
            self.invalidate_stop()
            raise

    def query_ros_state(self, arguments, *, expected_stop=None):
        """Fresh authenticated metadata query, fenced by one real stop cohort.

        There is no ROS connection/open/revoke/consume route in this request.
        A native-instruction stop cannot be used even if its PC is unchanged.
        """
        options = ros_state_options(arguments)
        expected, _, stop_id = self.cooperative_memory_stop()
        if any(item.get("stop_id") != stop_id for item in self.threads):
            self.invalidate_stop()
            raise ValueError("ROS metadata requires one complete canonical stopped cohort")
        if expected_stop is not None and expected != expected_stop:
            raise ValueError("ROS metadata scope belongs to a retired stop")
        if "ifStop" in options and options["ifStop"] != stop_id:
            raise ValueError("ROS metadata request asserts a retired stop")
        trace = options["selection"] == "trace"
        words = ["trace", "ros"] if trace else ["info", "ros", options["selection"]]
        words += ["backend="+options["backend"], "count="+str(options["count"]), "if-stop="+str(stop_id)]
        for name, wire in (("instance", "instance"), ("module", "module"), ("alias", "alias"),
                           ("function", "function"), ("operation", "op"), ("after", "after"), ("error", "error"), ("scope", "scope"), ("target", "target")):
            if name in options:
                if options["selection"] == "policy" and name in ("module", "target"):
                    words.append(wire+"-hex="+options[name].encode("utf-8").hex())
                else:
                    words.append(wire+"="+str(options[name]))
        if not trace:
            words.append("first="+str(options["start"]))
        try:
            copied = parse_ros_state(self.command(" ".join(words)), options, stop_id)
            self.observe(self.command("status"), notify=False)
            if self.state != "stopped" or self.stop_key != expected:
                raise ValueError("ROS metadata stop cohort changed during the copy")
            return copied
        except (OSError, ValueError, RuntimeError):
            self.invalidate_stop()
            raise

    def query_wasip1_state(self, selected, module, first, count, *, expected_stop=None):
        if selected not in ("args", "env", "fds", "preopens", "policy"):
            raise ValueError("WASIp1 selection must be args, env, fds, preopens or policy")
        if (type(module) is not int or not 0 <= module < 1 << 64 or type(first) is not int or not 0 <= first < 1 << 64
                or type(count) is not int or not 1 <= count <= 64):
            raise ValueError("bounded WASIp1 module and page required")
        self.observe(self.command("status"), notify=False)
        if self.state != "stopped" or not self.threads or any(item.get("native_pc") for item in self.threads):
            # This is a locally established unsupported view, not a failed
            # read. Preserve valid native frames/register/code capabilities.
            raise LocalRequestRefusal("WASIp1 state requires a current cooperative Wasm stop")
        if expected_stop is not None and self.stop_key != expected_stop:
            raise ValueError("WASIp1 scope belongs to a retired stop")
        expected = self.stop_key
        stop_id = self.threads[0].get("stop_id")
        if not stop_id or expected is None:
            raise ValueError("WASIp1 state requires a canonical current stop identifier")
        copied = parse_wasip1_state(self.command(f"info wasip1 {selected} {module} {first} {count}"), selected, module, first, count, stop_id)
        copied["stopId"] = str(stop_id)
        if selected == "policy":
            rows = []
            for variable in copied["variables"]:
                raw = variable["value"][1:-1]
                raw_bytes = re.sub(r"\\x([0-9a-f]{2})", lambda m: chr(int(m[1],16)), raw).encode("latin-1")
                decoded = raw_bytes.decode("utf-8", "backslashreplace")
                key, separator, value = decoded.partition("=")
                if not separator or not re.fullmatch(r"[a-z0-9_.-]+", key):
                    raise ValueError("invalid detached WASIp1 policy row")
                rows.append({"key": key, "value": value, "valueBytesBase64": base64.b64encode(raw_bytes.partition(b"=")[2]).decode("ascii")})
                variable.update(name=key, value=value, type="launch policy / accounting")
            copied["rows"] = rows
        self.observe(self.command("status"), notify=False)
        if self.state != "stopped" or self.stop_key != expected:
            raise ValueError("WASIp1 state retired while copying its environment")
        return copied

    def limited_threads(self):
        self.observe(self.command("status"), notify=False)
        if self.state != "stopped":
            return []
        expected = self.stop_key
        reply = self.command("threads")
        lines = reply.splitlines()
        if not lines or lines[0] != f"limited threads stop-id {self.limited_stop_id}":
            raise ValueError("limited participant census does not match the current stop")
        result = []
        for line in lines[1:]:
            match = re.fullmatch(r"participant=([1-9][0-9]{0,19})", line)
            if not match or int(match[1]) >= 1 << 64:
                raise ValueError("invalid limited participant identity")
            result.append({"id": int(match[1]), "name": "Wasm participant " + match[1] + " (limited)"})
        if len({item["id"] for item in result}) != len(result):
            raise ValueError("duplicate limited participant")
        self.observe(self.command("status"), notify=False)
        if self.state != "stopped" or self.stop_key != expected:
            raise ValueError("limited participant census retired")
        return result

    def limited_stack(self, thread, start, count):
        if thread not in {item["id"] for item in self.limited_threads()}:
            raise ValueError("limited thread is not stopped")
        expected = self.stop_key
        lines = self.command(f"bt {thread}").splitlines()
        if not lines or lines[0] != "limited Wasm backtrace (numeric coordinates only)":
            raise ValueError("invalid limited numeric backtrace")
        rows = []
        for line in lines[1:]:
            if line == "  backtrace truncated":
                if line != lines[-1]: raise ValueError("truncated backtrace trailer is not final")
                continue
            match = re.fullmatch(r"  #([0-9]+) participant=([0-9]+) module=([0-9]+) function=([0-9]+) wasm-offset=([0-9]+|unavailable)", line)
            if not match or int(match[1]) != len(rows) or int(match[2]) != thread:
                raise ValueError("limited backtrace contains a different participant or invalid coordinate")
            if any(int(match[k]) >= 1 << 64 for k in (1,2,3,4)) or (match[5] != "unavailable" and int(match[5]) >= 1 << 64):
                raise ValueError("limited backtrace coordinate is not representable")
            rows.append((match[3],match[4],match[5]))
        self.observe(self.command("status"), notify=False)
        if self.state != "stopped" or self.stop_key != expected:
            raise ValueError("limited backtrace stop retired")
        frames = []
        for module,function,offset in rows[start:start+count]:
            reference = self.new_reference()
            self.frames[reference] = (thread, expected)  # Numeric diagnostics only, never a rich frame capability.
            frames.append({"id": reference, "name": f"Wasm module {module}, function {function}, offset {offset}",
                           "line": 0, "column": 0, "presentationHint": "normal"})
        return {"stackFrames": frames, "totalFrames": len(rows)}

    def cooperative_memory_stop(self):
        """Fresh bounded participant cohort; no native address authority."""
        self.observe(self.command("status"), notify=False)
        if self.state != "stopped" or self.stop_key is None or not self.threads or any(t.get("native_pc") for t in self.threads):
            # Only status was authenticated. Native code/register authorities
            # remain valid when a linear-memory pane has no cooperative image.
            # No memory read or capability is published by this refusal.
            raise LocalRequestRefusal("Wasm memory requires a current identified cooperative stop")
        if (len(self.threads) > 256 or len({t["id"] for t in self.threads}) != len(self.threads)
                or any(not t.get("stop_id")
                       or not 0 < t["id"] < 1 << 64 or not 0 < t["generation"] < 1 << 64
                       or any(not 0 <= t[k] < 1 << 64 for k in ("module", "function", "offset"))
                       for t in self.threads)):
            raise ValueError("Wasm memory requires a current identified cooperative stop")
        return self.stop_key, min(t["id"] for t in self.threads), self.threads[0]["stop_id"]

    def export_host_trace(self, args):
        from export_host_trace import save_host_trace, SCENE_FILTERS
        if not isinstance(args, dict) or args.keys() - ({"path", "family", "ifStop"} | SCENE_FILTERS):
            raise ValueError("unknown host trace export selector")
        if "ifStop" in args and args["ifStop"] is None:
            raise ValueError("current host trace stop required")
        return save_host_trace(self.command, self.cooperative_memory_stop,
                               args.get("path"), args.get("family", "all"),
                               filters={k: v for k, v in args.items() if k in SCENE_FILTERS}, if_stop=args.get("ifStop"))

    def query_host_trace(self, args, *, byte_page=False, expected=None):
        from host_trace_view import query
        def checkpoint():
            value = self.cooperative_memory_stop()
            if expected is not None and value[0] != expected:
                raise ValueError("retired host observation view")
            return value
        try:
            return query(self.command, checkpoint, args, byte_page=byte_page)
        except LocalRequestRefusal:
            raise
        except (OSError, ValueError, RuntimeError):
            self.invalidate_stop()
            raise

    def host_trace_variable(self, title, value, view=None):
        ref = 0
        if view is not None:
            ref = self.new_reference()
            self.host_trace_views[ref] = (self.stop_key, self.host_trace_view_epoch, view)
        if isinstance(value, (dict, list, tuple)) and view is None:
            ref = self.structured_reference(value, self.stop_key)
            value = str(len(value))+(' fields' if isinstance(value, dict) else ' items')
        return {"name": title, "value": value, "variablesReference": ref,
                "presentationHint": {"attributes": ["readOnly"]}}

    def host_trace_variables(self, reference, args):
        expected, epoch, view = self.host_trace_views[reference]
        if args.get("filter") not in (None, "named", "indexed"):
            raise ValueError("invalid observation variable filter")
        start, count = args.get("start", 0), args.get("count", 0)
        if type(start) is not int or type(count) is not int or start < 0 or not 0 <= count <= 1024:
            raise ValueError("invalid observation variable page")
        if self.cooperative_memory_stop()[0] != expected or reference not in self.host_trace_views:
            raise ValueError("retired observation view")
        kind, detail = view
        # Clear can retire retained records without moving the guest. A copied
        # record is display data, never proof that it still belongs to a journal.
        journal = self.query_host_trace({"count": 1}, expected=expected)["journal"]
        if epoch is not None and journal["epoch"] != epoch:
            self.host_trace_views.pop(reference, None)
            raise ValueError("host observation journal was cleared")
        self.host_trace_view_epoch = journal["epoch"]
        leaf = self.host_trace_variable
        values = []
        if kind == "calls":
            page = self.query_host_trace(detail, expected=expected)
            values.append(leaf("Recording and loss", page["journal"]))
            for call in page["calls"]:
                values.append(leaf(call["id"] + ": " + str(call["namespace"]) + "." + str(call["function"]),
                    "returned=" + call["returned"] + " result=" + call["result"] +
                    " duration-ns=" + call["duration-ns"] + " incomplete=" + call["incomplete"], ("call", call)))
            if page["more"]:
                values.append(leaf("More calls", "after " + page["next"],
                                   ("calls", {**detail, "after": page["next"]})))
        elif kind == "call":
            for name, value in detail.items():
                values.append(leaf(name, value))
            values.append(leaf("Complete module name", "raw bytes",
                ("bytes", {"call": detail["id"], "segment": str((1 << 64)-1)})))
            if int(detail["segments"]):
                values.append(leaf("Buffers", detail["segments"] + " recorded segments",
                    ("segments", {"call": detail["id"], "total": detail["segments"], "first": 0})))
        elif kind == "segments":
            first, total = detail["first"], int(detail["total"])
            for index in range(first, min(first+8, total)):
                values.append(leaf("Segment " + str(index), "expand to read bytes",
                    ("bytes", {"call": detail["call"], "segment": str(index)})))
            if first+8 < total:
                values.append(leaf("More segments", "from " + str(first+8),
                    ("segments", {**detail, "first": first+8})))
        elif kind == "bytes":
            page = self.query_host_trace(detail, byte_page=True, expected=expected)
            for name, value in page.items():
                values.append(leaf(name, value))
            if page["more"]:
                values.append(leaf("More bytes", "offset " + page["next"],
                    ("bytes", {**detail, "offset": page["next"]})))
        else:
            raise ValueError("invalid retained observation view")
        return values[start: start+count if count else None]

    def wasm_disassembly(self, reference, count, byte_offset=0, instruction_offset=0, *, with_metadata=False, thread_id=None, code_only=False):
        match = re.fullmatch(r"wasm:([0-9]+):([0-9]+):([0-9]+)", reference or "")
        if match is None:
            raise ValueError("current Wasm instruction reference required")
        module, function, offset = map(int, match.groups())
        expected = self.stop_key
        candidates = [v for v in self.frames.values() if v[1] == 0 and v[2:] == (module, function)
                      and (thread_id is None or v[0] == thread_id)]
        if expected is None or (not candidates and not (code_only and thread_id is not None)):
            raise ValueError("retired Wasm instruction reference")
        if code_only:
            self.observe(self.command("status"), notify=False)
        else:
            self.cooperative_memory_stop()
        selected = thread_id if code_only and thread_id is not None else candidates[0][0]
        current = [self.wasm_code_location(v) for v in self.threads if v["id"] == selected]
        current = [v for v in current if (v["module"], v["function"], v["offset"]) == (module, function, offset)]
        if self.stop_key != expected or len(current) != 1:
            raise ValueError("Wasm instruction reference differs from the current stop")
        location, result, identity = current[0], [], None
        for first in range(0, count, 32):
            amount = min(32, count-first)
            text = self.command(f"wasm-code {location['id']} {location['stop_id']} {amount} {byte_offset} {instruction_offset+first}")
            lines = text.splitlines()
            head = re.fullmatch(r"wasm-code thread=(\d+) stop=(\d+) module=(\d+) function=(\d+) epoch=(\d+) generation=(\d+) pc=(\d+) size=(\d+) first=(-?\d+) count=(\d+)", lines[0] if lines else "")
            if head is None or len(lines) != amount+1:
                raise ValueError("incomplete Wasm instruction page")
            h = list(map(int, head.groups()))
            if (h[:5] != [location["id"], location["stop_id"], module, function, location["generation"]]
                    or h[5] == 0 or h[6] != offset or h[7] <= offset or h[9] != amount
                    or identity is not None and (h[:8] != identity[:8] or h[8] != identity[8]+first)):
                raise ValueError("Wasm instruction page identity changed")
            if identity is None: identity = h
            previous_end = None
            for line in lines[1:]:
                if line == "wasm-op unavailable":
                    result.append({"address": "-1", "instruction": "<outside current Wasm function>",
                                   "presentationHint": "invalid"})
                    continue
                row = re.fullmatch(r"wasm-op offset=(\d+) size=(\d+) safe=([01]) text=([ -~]+)", line)
                if row is None:
                    raise ValueError("invalid Wasm instruction row")
                at, size = int(row[1]), int(row[2])
                if size == 0 or at+size > h[7] or previous_end is not None and at != previous_end:
                    raise ValueError("Wasm instruction boundaries differ")
                previous_end = at+size
                result.append({"address": str(at), "instruction": row[4],
                               "symbol": f"wasm:{module}:{function}:{at}", "_size": size, "_safe": row[3] == "1"})
            if code_only:
                self.observe(self.command("status"), notify=False)
            else:
                self.cooperative_memory_stop()
            if self.stop_key != expected:
                raise ValueError("Wasm instruction page stop retired")
        if with_metadata:
            return {"identity": identity, "instructions": result}
        return [{k: v for k, v in row.items() if not k.startswith('_')} for row in result]

    def read_wasm_memory(self, module, memory, address, count):
        """Fresh guest selector, never a native address or cached frame capability."""
        expected, _, _ = self.cooperative_memory_stop()
        data = bytearray()
        # The console formatter copies <=256 guest bytes per request. Retain
        # the original complete cohort across every page and the final copy.
        # A zero-byte request still asks the runtime to check its actual range.
        for first in range(0, max(1, count), 256):
            self.observe(self.command("status"), notify=False)
            if self.state != "stopped" or self.stop_key != expected:
                raise ValueError("Wasm memory stop changed before a page copy")
            size = min(256, count - first)
            reply = self.command(f"memory {module} {memory} {address + first} {size}")
            copied = parse_wasm_memory_page(reply, module, memory, address + first, size)
            self.observe(self.command("status"), notify=False)
            if self.state != "stopped" or self.stop_key != expected:
                raise ValueError("Wasm memory stop changed during page copy")
            data.extend(copied)
        return bytes(data)

    def read_memory_tags(self, args):
        reference=args.get("memoryReference")
        match=WASM_MEMORY_RE.fullmatch(reference) if isinstance(reference,str) else None
        count=args.get("count",256);delta=args.get("offset",0)
        if not match or type(count) is not int or not 0<=count<=256 or type(delta) is not int:
            raise ValueError("memory tags require a Wasm memory reference and a 0..256-byte page")
        module,memory,address=map(int,match.groups());address+=delta
        if module>=1<<64 or memory>=1<<32 or not 0<=address<1<<64 or count>(1<<64)-1-address:
            raise ValueError("memory tag selector is not representable")
        include_bytes=args.get("includeBytes",False)
        if type(include_bytes) is not bool:
            raise ValueError("includeBytes must be boolean")
        expected,_,stop_id=self.cooperative_memory_stop()
        reply=self.command(f"memtags {module} {memory} {address} {count}")
        parsed=parse_memory_tags_page(reply,module,memory,address,count)
        self.observe(self.command("status"),notify=False)
        if self.state!="stopped" or self.stop_key!=expected:
            raise ValueError("memory tag stop changed during copy")
        if include_bytes:
            copied=self.read_wasm_memory(module,memory,address,count)
            if self.stop_key!=expected:
                raise ValueError("memory tag stop changed during byte copy")
            parsed["data"]=base64.b64encode(copied).decode("ascii")
        parsed.update(memoryReference=f"wasm-memory:{module}:{memory}:{address}",offset=str(address),count=count,
                      stopId=str(stop_id),nextMemoryReference=f"wasm-memory:{module}:{memory}:{address+count}" if address+count<int(parsed["memoryBytes"]) else None)
        return parsed

    def write_wasm_memory(self, module, memory, address, data, if_stop=None):
        """One complete native commit; no chunked or replayed partial writes."""
        if if_stop is not None and (not isinstance(if_stop, str) or
                re.fullmatch(r"[1-9][0-9]{0,19}", if_stop) is None or int(if_stop) >= 1 << 64):
            raise ValueError("ifStop requires a nonzero decimal stop identity")
        if not data and if_stop is None:
            self.read_wasm_memory(module, memory, address, 0)
            return
        _, participant, previous_stop = self.cooperative_memory_stop()
        if if_stop is not None and int(if_stop) != previous_stop:
            raise ValueError("memory window stop retired; refresh before editing")
        if not data:
            self.read_wasm_memory(module, memory, address, 0)
            return
        self.invalidate_stop()  # retire copied values BEFORE the single write
        try:
            condition = f" if-stop {if_stop}" if if_stop is not None else ""
            packet = self.command(f"set wasm memory {module} {memory} {participant} {address} bytes {data.hex()}{condition}")
        except (OSError, ValueError, RuntimeError, ConnectionError) as error:
            raise RuntimeError("Wasm memory write outcome is unconfirmed; inspect memory before retrying: " + str(error)) from error
        match = re.fullmatch(r"wasm-stop ([0-9]{1,20})\nWasm mutation v=3 status=(.{1,120}) applied=([01]) reason=(.{1,120}) "
                             r"runtime=([0-9]{1,20}) module=([0-9]{1,20}) target=memory index=([0-9]{1,10}) "
                             r"element=([0-9]{1,20}) bytes=([0-9]{1,3}) address-bytes=([048])\n", packet)
        if (match is None or any(int(match[k]) >= 1 << 64 for k in (1, 5, 6, 8))
                or int(match[1]) == 0 or int(match[7]) >= 1 << 32
                or (int(match[6]), int(match[7]), int(match[8])) != (module, memory, address)
                or match[2] not in {"available", *_WASM_STATE_UNAVAILABLE}
                or match[4] not in {"none", "global is immutable", "GC member is immutable",
                                   "actual value does not match the canonical destination type",
                                   "original current typed source is unavailable", "reference retention failed; destination retained its old value"}
                or (match[3] == "1") != (match[2] == "available")
                or (match[3] == "1" and (match[4] != "none" or int(match[5]) == 0
                    or int(match[1]) <= previous_stop or int(match[9]) != len(data) or match[10] == "0"))
                or (match[3] == "0" and (int(match[9]) != 0 or match[10] != "0"))):
            raise ValueError("unconfirmed Wasm memory write acknowledgement; inspect memory before retrying")
        if match[3] != "1":
            raise ValueError("Wasm memory write refused: " + match[2] + "; " + match[4])
        # The acknowledged full commit is durable even if another host resumes
        # afterward. No post-commit status/read failure may erase this success
        # or invite a blind retry. Cached labels stay retired until refreshed.
        return match[1]  # Identifies the committed stop for an optional UI read-back.

    def paged_wasip1_scope(self, expected, module, selected, first, count):
        """DAP start is a dense ordinal; producer FD cursors are guest numbers.

        Copy detached, read-only DATA under the original complete stop. Native
        handles, paths, resources and mutation authority are never borrowed.
        """
        probe = self.query_wasip1_state(selected, module, 0, 1, expected_stop=expected)
        if not probe["available"]:
            return [{"name": "WASIp1 unavailable", "value": probe["status"], "type": "unavailable",
                     "variablesReference": 0, "presentationHint": {"attributes": ["readOnly"]}}]
        total = probe["total"]
        if (len(probe["variables"]) != min(1, total) or probe["more"] != (total > 1)
                or any(t["module"] == module and t["generation"] != probe["runtimeEpoch"] for t in self.threads)):
            raise ValueError("WASIp1 scope probe differs from the original module or cardinality")
        if first >= total:
            return []
        wanted = min(count, total - first) if count else total - first
        if wanted > 1024:
            raise ValueError("WASIp1 scope exceeds 1024 rows; request an explicit bounded page")
        identity = tuple(probe[k] for k in ("moduleId", "runtimeEpoch", "sharedEnvironment", "total"))
        textual = selected in ("args", "env")
        ordinal = first if textual else 0
        cursor = ordinal
        end = first + wanted
        values = []; copied_bytes = 0; borrows = 1
        while ordinal < end:
            if borrows == 2048:
                raise ValueError("WASIp1 dense descriptor scan budget exceeded")
            limit = min(64, end - ordinal)
            page = self.query_wasip1_state(selected, module, cursor, limit, expected_stop=expected)
            borrows += 1
            if (not page["available"] or tuple(page[k] for k in ("moduleId", "runtimeEpoch", "sharedEnvironment", "total")) != identity):
                raise ValueError("WASIp1 environment changed between scope pages")
            rows = page["variables"]
            next_ordinal = ordinal + len(rows)
            if (not rows or next_ordinal > total or page["next"] <= cursor
                    or page["more"] != (next_ordinal < total)):
                raise ValueError("WASIp1 scope page is incomplete or makes no progress")
            # A legal short producer page can be limited by its 4096-byte text
            # budget. Follow the authenticated continuation until DAP's full
            # requested window is copied; never publish a truncated prefix.
            for index, row in enumerate(rows, ordinal):
                if index >= first:
                    copied_bytes += len(json.dumps(row, ensure_ascii=False, separators=(",", ":")).encode("utf-8")) + 1
                    if copied_bytes > MAX_DAP_MESSAGE - 4096:
                        raise ValueError("WASIp1 scope response exceeds its byte budget; request a smaller page")
                    values.append(row)
            ordinal, cursor = next_ordinal, page["next"]
        return values

    def edit_wasip1_state(self, args):
        module = args.get("moduleId", self.module_id)
        if type(module) is not int or not 0 <= module < 1 << 64:
            raise ValueError("bounded WASIp1 module required")
        operation = args.get("operation")
        def index():
            value = args.get("index")
            if type(value) is not int or not 0 <= value < 4096:
                raise ValueError("bounded WASIp1 argument index required")
            return value
        def text(field, key=False, binary=False):
            # Unicode is explicit UTF-8; valueHex/nameHex preserve opaque bytes.
            # Encode to one canonical hex token, with no console interpolation.
            raw = args.get(field)
            encoded = args.get(field + "Hex")
            if (field in args) == (field + "Hex" in args):
                raise ValueError("supply exactly one of " + field + " or " + field + "Hex")
            if encoded is not None:
                if not isinstance(encoded, str) or len(encoded) > 8192 or re.fullmatch(r"(?:[0-9a-fA-F]{2})*", encoded) is None:
                    raise ValueError("bounded hexadecimal WASIp1 bytes required")
                data = bytes.fromhex(encoded)
            elif isinstance(raw, str):
                data = raw.encode("utf-8")
            else:
                raise ValueError("WASIp1 text must be a string")
            if len(data) > 4096 or (not binary and b"\x00" in data) or (key and (not data or b"=" in data)):
                raise ValueError("invalid WASIp1 byte text")
            return data
        def token(data): return data.hex() if data else "-"
        if operation in ("replaceArgument", "insertArgument"):
            verb = "arg" if operation == "replaceArgument" else "arg-insert"
            spelling = f"set wasip1 {verb} {module} {index()} {token(text('value'))}"
        elif operation == "removeArgument":
            spelling = f"unset wasip1 arg {module} {index()}"
        elif operation == "setEnvironment":
            name, value = text("name", True), text("value")
            if len(name) + 1 + len(value) > 4096:
                raise ValueError("WASIp1 environment entry exceeds 4096 bytes")
            spelling = f"set wasip1 env {module} {token(name)} {token(value)}"
        elif operation == "removeEnvironment":
            spelling = f"unset wasip1 env {module} {token(text('name', True))}"
        elif operation == "createFile":
            spelling = f"set wasip1 file {module} {token(text('value', binary=True))}"
        elif operation in ("duplicateDescriptor", "closeDescriptor"):
            values = [args.get(key) for key in ("descriptor", "expectedBase", "expectedInheriting")]
            if any(type(value) is not int or not 0 <= value < 1 << 64 for value in values) or values[0] > 0x7fffffff:
                raise ValueError("unsigned guest FD and rights masks required")
            verb = "set wasip1 fd-dup" if operation == "duplicateDescriptor" else "unset wasip1 fd"
            spelling = verb + " " + str(module) + " " + " ".join(map(str, values))
        elif operation in ("exportPortableCheckpointGroup", "importPortableCheckpointGroup"):
            path = text("path")
            path.decode("utf-8")
            if not path:
                raise ValueError("nonempty checkpoint file path required")
            if "bindings" in args:
                raise ValueError("group bindings belong to each environment")
            environments = args.get("environments")
            if not isinstance(environments, list) or not 1 <= len(environments) <= 16:
                raise ValueError("1..16 target environments required")
            exporting = operation == "exportPortableCheckpointGroup"
            seen_modules, selectors, text_bytes = set(), [], len(path)
            for row in environments:
                if not isinstance(row, dict) or set(row) - {"moduleId", "bindings"}:
                    raise ValueError("environment needs moduleId and optional import bindings")
                target = row.get("moduleId")
                if type(target) is not int or not 0 <= target < 1 << 64 or target in seen_modules:
                    raise ValueError("distinct unsigned target modules required")
                seen_modules.add(target)
                mappings = row.get("bindings", [])
                if not isinstance(mappings, list) or len(mappings) > 64 or (exporting and mappings):
                    raise ValueError("at most 64 explicit import bindings per environment required")
                seen_resources, words = set(), []
                for item in mappings:
                    if not isinstance(item, dict) or set(item) != {"resource", "descriptor"}:
                        raise ValueError("binding needs resource and target guest descriptor")
                    resource, fd = item["resource"], item["descriptor"]
                    if type(resource) is not int or not 0 <= resource < 65536 or resource in seen_resources or type(fd) is not int or not 0 <= fd <= 0x7fffffff:
                        raise ValueError("invalid or duplicate portable binding")
                    seen_resources.add(resource); words.append(f"{resource}={fd}")
                bindings = ",".join(words)
                text_bytes += len(bindings)
                if text_bytes > 4096:
                    raise ValueError("group path and bindings exceed text quota")
                selectors.append(str(target) + (":" + bindings if bindings else ""))
            module = environments[0]["moduleId"]
            if "moduleId" in args and args["moduleId"] != module:
                raise ValueError("group moduleId must equal its first target")
            noun = "export-group" if exporting else "import-group"
            spelling = f"set wasip1 {noun} {token(path)} " + " ".join(selectors)
        elif operation in ("exportPortableCheckpoint", "importPortableCheckpoint"):
            path = text("path")
            path.decode("utf-8")  # Native checkpoint filenames have one UTF-8 interpretation.
            if not path:
                raise ValueError("nonempty checkpoint file path required")
            verb = "export" if operation == "exportPortableCheckpoint" else "import"
            spelling = f"set wasip1 {verb} {module} {token(path)}"
            mappings = args.get("bindings", [])
            if not isinstance(mappings, list) or len(mappings) > 64 or (verb == "export" and mappings):
                raise ValueError("at most 64 explicit import bindings required")
            seen, words = set(), []
            for item in mappings:
                if not isinstance(item, dict) or set(item) != {"resource", "descriptor"}:
                    raise ValueError("binding needs resource and target guest descriptor")
                resource, fd = item["resource"], item["descriptor"]
                if type(resource) is not int or not 0 <= resource < 65536 or resource in seen or type(fd) is not int or not 0 <= fd <= 0x7fffffff:
                    raise ValueError("invalid or duplicate portable binding")
                seen.add(resource); words.append(f"{resource}={fd}")
            if words:
                spelling += " " + ",".join(words)
        elif operation in ("saveCheckpoint", "restoreCheckpoint", "dropCheckpoint"):
            slot = args.get("slot")
            if type(slot) is not int or not 0 <= slot < 8:
                raise ValueError("WASIp1 checkpoint slot must be 0..7")
            verb = "unset" if operation == "dropCheckpoint" else "set"
            noun = "restore" if operation == "restoreCheckpoint" else "checkpoint"
            spelling = f"{verb} wasip1 {noun} {module} {slot}"
            if operation == "restoreCheckpoint":
                mode = args.get("resourceMode")
                if mode not in ("bindings", "strict"):
                    raise ValueError("explicit WASIp1 resourceMode bindings or strict required")
                spelling += " " + mode
        elif operation == "reduceRights":
            values = [args.get(key) for key in ("descriptor", "expectedBase", "expectedInheriting", "newBase", "newInheriting")]
            if any(type(value) is not int or not 0 <= value < 1 << 64 for value in values) or values[0] > 0x7fffffff:
                raise ValueError("unsigned guest FD and rights masks required")
            spelling = "set wasip1 rights " + str(module) + " " + " ".join(map(str, values))
        else:
            raise ValueError("unknown WASIp1 edit operation")
        # Account for the longest bounded stop token before any transport.
        if len(spelling.encode("utf-8")) + len(" if-stop ") + 20 > MAX_COMMAND:
            raise ValueError("WASIp1 edit exceeds the bounded command size")
        self.observe(self.command("status"), notify=False)
        if self.state != "stopped" or not self.threads or any(item.get("native_pc") for item in self.threads):
            raise ValueError("WASIp1 edit requires a current cooperative Wasm stop")
        expected, stop_id = self.stop_key, self.threads[0].get("stop_id")
        if not stop_id or expected is None or ("stopId" in args and (type(args["stopId"]) is not int or args["stopId"] != stop_id)):
            raise ValueError("WASIp1 edit belongs to a retired stop")
        self.invalidate_stop()  # before any write, including a refused mutation
        try:
            packet = self.command(spelling + f" if-stop {stop_id}")
        except (OSError, ValueError, RuntimeError, ConnectionError) as error:
            raise RuntimeError("WASIp1 edit outcome is unconfirmed; inspect state before retrying: " + str(error)) from error
        match = re.match(r"wasip1-stop ([0-9]{1,20})\nwasip1 module=([0-9]{1,20}) status=(.+) epoch=([0-9]{1,20}) applied=([01]) shared-environment=([01]) total=([0-9]{1,20})\n", packet)
        if (match is None or int(match[1]) != stop_id or int(match[2]) != module or match[3] not in _WASIP1_STATUS
                or int(match[4]) >= 1 << 64 or int(match[7]) > 65536 or ((match[5] == "1") != (match[3] == "ok"))):
            raise ValueError("malformed WASIp1 edit acknowledgement; inspect state before retrying")
        # Every edit commits on ok. Refusals must be nonapplied; accepting
        # ok/applied=0 would turn an unconfirmed mutation into an available result.
        applied = match[5] == "1"
        extra = packet[match.end():]
        details = {}
        if operation in ("createFile", "duplicateDescriptor", "closeDescriptor") and applied:
            fd = re.fullmatch(r"wasip1-fd affected=([0-9]{1,10})\n", extra)
            if fd is None or int(fd[1]) > 0x7fffffff:
                raise ValueError("malformed WASIp1 FD acknowledgement")
            details["descriptor"] = int(fd[1])
        elif operation in ("exportPortableCheckpointGroup", "importPortableCheckpointGroup") and (extra or match[3] == "ok"):
            cp = re.fullmatch(r"wasip1-portable-group environments=([0-9]{1,2}) resources=([0-9]{1,5}) format=1 content=external atomic=true\n"
                r"reminder: checkpoint Wasm and WASIp1 together at the same cooperative stop; WASIp1-only restore does not restore Wasm state.\n"
                r'(?:diagnostic="((?:[!#-\[\]-~]|\\x[0-9a-f]{2})*)"\n)?', extra)
            if (cp is None or int(cp[1]) != len(environments) or int(cp[2]) > 65536 or int(cp[2]) != int(match[7])
                    or (cp[3] and len(cp[3]) > 16384)):
                raise ValueError("malformed portable group checkpoint acknowledgement")
            details = {"environmentCount": int(cp[1]), "resources": int(cp[2]), "formatVersion": 1, "contentMode": "external",
                "groupAtomic": True, "externalIORollback": False, "wasmCheckpointRequired": True, "diagnostic": cp[3] or ""}
        elif operation in ("exportPortableCheckpoint", "importPortableCheckpoint") and (extra or match[3] == "ok"):
            cp = re.fullmatch(r"wasip1-portable resources=([0-9]{1,5}) format=1 content=external\n"
                r"reminder: checkpoint Wasm and WASIp1 together at the same cooperative stop; WASIp1-only restore does not restore Wasm state.\n"
                r'(?:diagnostic="((?:[!#-\[\]-~]|\\x[0-9a-f]{2})*)"\n)?', extra)
            if cp is None or int(cp[1]) > 65536 or int(cp[1]) != int(match[7]):
                raise ValueError("malformed portable checkpoint acknowledgement")
            details = {"resources": int(cp[1]), "formatVersion": 1, "contentMode": "external", "externalIORollback": False,
                "wasmCheckpointRequired": True, "diagnostic": cp[2] or ""}
        elif operation in ("saveCheckpoint", "restoreCheckpoint", "dropCheckpoint") and (extra or match[3] == "ok"):
            cp = re.fullmatch(r"wasip1-checkpoint slot=([0-7]) managed=([0-9]{1,5}) retained-external=([0-9]{1,5}) external-io-rollback=false\n"
                r"reminder: checkpoint Wasm and WASIp1 together at the same cooperative stop; WASIp1-only restore does not restore Wasm state.\n", extra)
            # A committed capsule always carries a recorded runtime epoch.
            if (cp is None or int(cp[1]) != slot or int(cp[2]) + int(cp[3]) > 65536
                    or (match[3] == "ok" and int(match[4]) == 0)):
                raise ValueError("malformed WASIp1 checkpoint acknowledgement")
            details = {"slot": slot, "managedResources": int(cp[2]), "retainedExternalResources": int(cp[3]),
                "externalIORollback": False, "wasmCheckpointRequired": True}
        elif extra:
            raise ValueError("unexpected WASIp1 edit acknowledgement")
        # The complete acknowledgement already determines the operation's
        # outcome. This optional observation cannot undo a confirmed commit or
        # turn a confirmed refusal into an unknown outcome. Never replay it.
        observed = True
        try:
            refreshed = self.command("status")
            snapshot = self._decode_status(refreshed)
            lines = refreshed.splitlines()
            if snapshot[0] == "stopped":
                entries = snapshot[2]
                if (not lines or not lines[0].startswith("stopped: ")
                        or sum(line.startswith("stopped: ") for line in lines) != 1
                        or not entries or len(entries) > 256
                        or len({t["id"] for t in entries}) != len(entries)
                        or any(not t.get("stop_id") or not 0 < t["id"] < 1 << 64
                               or not 0 < t["generation"] < 1 << 64
                               or any(not 0 <= t[k] < 1 << 64 for k in ("module", "function", "offset"))
                               for t in entries)):
                    raise ValueError("incomplete post-edit stopped observation")
            elif (refreshed not in ("running\n", "debug domain closed\n")
                  and not (snapshot[0] == "exited" and EXIT_RE.fullmatch(refreshed.rstrip("\n")))):
                raise ValueError("unrecognized post-edit observation")
            self._commit_status(snapshot, notify=False)
        except (OSError, ValueError, RuntimeError, ConnectionError):
            self.invalidate_stop()
            observed = False
        current = (observed and self.state == "stopped" and self.stop_key == expected
                   and not any(item.get("native_pc") for item in self.threads))
        if not observed:
            details["stopObservationDiagnostic"] = "post-edit status unavailable; operation outcome is confirmed; refresh state before further debugging"
        return {"moduleId": module, "stopId": stop_id, "status": match[3], "applied": applied,
                "available": match[3] == "ok", "stopCurrent": current, "stopObservationAvailable": observed, "runtimeEpoch": int(match[4]),
                "sharedEnvironment": match[6] == "1", "total": int(match[7]), **details}

    def query_wasm_state(self, thread, module, frame, selected, first=0, count=64, table=0, *, expected_stop=None):
        if (selected not in (*_WASM_VALUE_SELECTIONS, *_WASM_LAYOUT_SELECTIONS) or
                type(module) is not int or not 0 <= module < 1 << 64 or type(frame) is not int or not 0 <= frame < (1 << 64)
                or type(first) is not int or not 0 <= first < 1 << 64 or type(count) is not int or not 1 <= count <= 64
                or type(table) is not int or not 0 <= table < 1 << 64):
            raise ValueError("bounded Wasm state indices required")
        self.observe(self.command("status"), notify=False)
        expected_key = self.stop_key
        current = [entry for entry in self.threads if entry["id"] == thread]
        # Logical root queries acquire the current stop after refreshing status.
        # Cached scopes/objects supply their original stop and cannot rebind.
        if (self.state != "stopped" or expected_key is None or len(current) != 1
                or (expected_stop is not None and expected_key != expected_stop)
                or "native_pc" in current[0] or "stop_id" not in current[0]):
            raise ValueError("Wasm state requires a current identified cooperative stop")
        spelling = (f"locals wasm {thread} {frame} {first} {count}" if selected == "locals" else
                    f"operands {thread} {frame} {first} {count}" if selected == "operands" else
                    f"saved {thread} {frame} {first} {count}" if selected == "saved" else
                    f"{selected} {thread} {frame} {first} {count}" if selected in ("controls", "handlers") else
                    f"{selected} {thread} {frame} {table} {first} {count}" if selected in ("control-params", "control-results", "handler-params") else
                    f"globals {thread} {module} {first} {count}" if selected == "globals" else
                    f"table {thread} {module} {table} {first} {count}")
        packet = self.command(spelling)
        copied = (parse_wasm_layout(packet, selected, thread, module, first, current[0]["stop_id"], table, count)
                  if selected in _WASM_LAYOUT_SELECTIONS else parse_wasm_state(packet, selected, thread, module, first, current[0]["stop_id"], table))
        self.observe(self.command("status"), notify=False)
        if self.state != "stopped" or self.stop_key != expected_key:
            raise ValueError("Wasm state stop retired during copy")
        return expected_key, copied

    def wasm_scope_description(self, expected_key, selection):
        thread, module, frame, selected, table = selection
        _, probe = self.query_wasm_state(thread, module, frame, selected, 0, 1, table, expected_stop=expected_key)
        if 'unavailable' in probe: return probe
        location = next(entry for entry in self.threads if entry['id'] == thread)
        if (probe['module'] != module or (module == location['module'] and probe['epoch'] != location['generation'])
                or len(probe['rows']) != min(1, probe['total'])):
            raise ValueError('Wasm scope cardinality differs from its original activation')
        return probe

    def wasm_operand_notice(self, expected_key, selection, probe=None):
        if selection[3] != 'operands' or expected_key[0] != 'exception': return []
        if probe is None: probe = self.wasm_scope_description(expected_key, selection)
        notice = probe.get('snapshotNote') or 'Pre-trap inputs; this instruction produced no result.'
        return [dict(name='⚠ Snapshot', type='warning', value=notice, variablesReference=0, _uwvmWarning=True,
                     presentationHint={'kind': 'virtual', 'attributes': ['readOnly']})]

    def paged_wasm_scope(self, expected_key, selection, first, count, include_notice=True):
        # The scope keeps the original participant/module/frame/selector. Probe
        # cardinality under a fresh real borrow, then copy original indices in
        # bounded pages. Never publish a prefix across an epoch or stop change.
        thread, module, frame, selected, table = selection
        _, probe = self.query_wasm_state(thread, module, frame, selected, 0, 1, table, expected_stop=expected_key)
        if "unavailable" in probe:
            return [{"name": "<Wasm state unavailable>", "type": "unavailable", "value": probe["unavailable"],
                     "variablesReference": 0, "presentationHint": {"attributes": ["readOnly"]}}]
        total = probe["total"]
        location = next(entry for entry in self.threads if entry["id"] == thread)
        if (probe["module"] != module or (module == location["module"] and probe["epoch"] != location["generation"])
                or len(probe["rows"]) != min(1, total)):
            raise ValueError("Wasm scope cardinality probe differs from the original activation")
        remaining = max(0, total - first)
        wanted = remaining if count == 0 else min(count, remaining)
        if wanted > 1024:
            raise ValueError("more than 1024 remaining Wasm scope entries; request an explicit bounded page")
        result = []
        if first == 0 and include_notice:
            result.extend(self.wasm_operand_notice(expected_key, selection, probe))
        end = first + wanted
        while first < end:
            copied_count = min(64, end - first)
            if first == 0 and copied_count == 1:
                copied = probe
            else:
                _, copied = self.query_wasm_state(thread, module, frame, selected, first, copied_count, table,
                                                 expected_stop=expected_key)
            if ("unavailable" in copied or copied["total"] != total or copied["module"] != probe["module"]
                    or copied["epoch"] != probe["epoch"] or copied.get("snapshotNote") != probe.get("snapshotNote")
                    or len(copied["rows"]) != copied_count):
                raise ValueError("Wasm scope page changed or could not be filled; request a smaller page")
            result.extend(self.wasm_variables(copied["rows"], copied["objects"], expected_key, selection))
            first += copied_count
        return result

    def paged_wasm_locals(self, thread, expected_key, first, count):
        # The legacy locals formatter is a bounded diagnostic snapshot. Obtain
        # cardinality from the typed producer, then borrow the actual requested
        # local indices; slicing that diagnostic prefix cannot reach deep locals.
        _, probe = self.query_wasm_state(thread, 0, 0, "locals", 0, 1, expected_stop=expected_key)
        if "unavailable" in probe:
            return [{"name": "<Wasm locals unavailable>", "type": "unavailable", "value": probe["unavailable"],
                     "variablesReference": 0, "presentationHint": {"attributes": ["readOnly"]}}]
        total = probe["total"]
        location = next(entry for entry in self.threads if entry["id"] == thread)
        if (probe["module"] != location["module"] or probe["epoch"] != location["generation"]
                or len(probe["rows"]) != min(1, total)):
            raise ValueError("Wasm locals cardinality probe differs from the current activation")
        remaining = max(0, total - first)
        wanted = remaining if count == 0 else min(count, remaining)
        if wanted > 1024:
            raise ValueError("more than 1024 remaining Wasm locals; request an explicit bounded page")
        result = []
        end = first + wanted
        while first < end:
            copied_count = min(64, end - first)
            if first == 0 and copied_count == 1:
                copied = probe
            else:
                _, copied = self.query_wasm_state(thread, probe["module"], 0, "locals", first, copied_count, expected_stop=expected_key)
            if ("unavailable" in copied or copied["total"] != total or copied["module"] != probe["module"]
                    or copied["epoch"] != probe["epoch"] or len(copied["rows"]) != copied_count):
                raise ValueError("Wasm locals page changed or could not be filled; request a smaller page")
            values = self.wasm_variables(copied["rows"], copied["objects"], expected_key,
                                         (thread, copied["module"], 0, "locals", 0))
            for value in values:
                # Preserve the ordinary scope's familiar integer/float spelling
                # while retaining exact typed reference/GC expansion metadata.
                separator = "=" if value["type"] in ("i32", "i64") else " " if value["type"] in ("f32", "f64", "v128") else " = "
                value["value"] = value["type"] + separator + value["value"]
            result.extend(values)
            first += copied_count
        return result

    def query_deep_wasm_members(self, thread, module, frame, selected, table, root, path, first, count, expected_key, stop_id):
        # The cache stores original selectors+paths and scalar DATA labels only.
        # Backend rewalks the entire real root under fresh native proof EVERY
        # create/extend/page; no reply object ID or host token is an input.
        locus = (thread, module, frame, selected, table, root)
        anchors = [(anchor, token) for anchor, token in self.deep_wasm_paths.items()
                   if anchor[:7] == (expected_key, *locus) and len(anchor[7]) <= len(path)
                   and tuple(path[:len(anchor[7])]) == anchor[7]]
        previous = max(anchors, key=lambda item: len(item[0][7])) if anchors else None
        depth = len(previous[0][7]) if previous else 0
        token = previous[1] if previous else None
        while depth < len(path) or token is None:
            part = tuple(path[depth:depth + 16])
            if token is None:
                spelling = f"path create {selected} {thread} {module} {frame} {table} {root}"
            else:
                spelling = f"path extend {token['session']} {token['handle']}"
            if part: spelling += " " + " ".join(map(str, part))
            data, _ = parse_wasm_path(self.command(spelling), stop_id, depth + len(part),
                                      expected_session=token["session"] if token else None)
            self.observe(self.command("status"), notify=False)
            if self.state != "stopped" or self.stop_key != expected_key:
                raise ValueError("Wasm path stop retired during complete root reborrow")
            if "unavailable" in data:
                return {**data, "rows": [], "objects": [], "total": 0, "truncated": False}
            if token is not None:
                # Extension replaces the parent with a NEW immutable path label;
                # stale aliases of the retired predecessor cannot revive it.
                self.deep_wasm_paths = {anchor: old for anchor, old in self.deep_wasm_paths.items()
                    if (old["session"], old["handle"]) != (token["session"], token["handle"])}
            depth += len(part); token = data
            if len(self.deep_wasm_paths) == 128:
                raise ValueError("bounded Wasm path DATA cache exhausted")
            self.deep_wasm_paths[(expected_key, *locus, tuple(path[:depth]))] = token
        spelling = f"path members {token['session']} {token['handle']} {first} {count}"
        data, packet = parse_wasm_path(self.command(spelling), stop_id, len(path),
            expected_session=token["session"], expected_handle=token["handle"], members=True)
        if "unavailable" in data:
            return {**data, "rows": [], "objects": [], "total": 0, "truncated": False}
        return parse_wasm_state(packet, selected, thread, module, root, stop_id, table,
            member_first=first, member_count=count, path=path,
            path_token=(data["session"], data["handle"], data["depth"]))

    def query_wasm_members(self, thread, module, frame, selected, table, root, path, first, count, *, expected_stop=None):
        unsigned_id(thread, "Wasm member thread")
        if (selected not in _WASM_VALUE_SELECTIONS
                or type(module) is not int or not 0 <= module < 1 << 64
                or type(frame) is not int or not 0 <= frame < (1 << 64)
                or type(table) is not int or not 0 <= table < 1 << 64 or (selected != "table" and table != 0)
                or (selected in ("globals", "table") and frame != 0)
                or type(root) is not int or not 0 <= root < 1 << 64
                or type(first) is not int or not 0 <= first < 1 << 64
                or type(count) is not int or not 1 <= count <= 64
                or not isinstance(path, (list, tuple)) or len(path) > 4096
                or any(type(index) is not int or not 0 <= index < 1 << 64 for index in path)):
            raise ValueError("bounded original Wasm root, path and member page required")
        self.observe(self.command("status"), notify=False)
        expected_key = self.stop_key
        current = [entry for entry in self.threads if entry["id"] == thread]
        # Logical root queries acquire the current stop after refreshing status.
        # Cached scopes/objects supply their original stop and cannot rebind.
        if (self.state != "stopped" or expected_key is None or len(current) != 1
                or (expected_stop is not None and expected_key != expected_stop)
                or "native_pc" in current[0] or "stop_id" not in current[0]):
            raise ValueError("Wasm members require a current identified cooperative stop")
        if len(path) > 16:
            copied = self.query_deep_wasm_members(thread, module, frame, selected, table, root, path, first, count,
                expected_key, current[0]["stop_id"])
        else:
            spelling = f"members {selected} {thread} {module} {frame} {table} {root} {first} {count}"
            if path: spelling += " " + " ".join(map(str, path))
            copied = parse_wasm_state(self.command(spelling), selected, thread, module, root, current[0]["stop_id"], table,
                                      member_first=first, member_count=count, path=path)
        self.observe(self.command("status"), notify=False)
        if self.state != "stopped" or self.stop_key != expected_key:
            raise ValueError("Wasm member stop retired during copy")
        return expected_key, copied

    def paged_wasm_members(self, expected_key, displayed, anchor, first, count):
        # Cardinality is copied from a fresh complete root/path reborrow. The
        # cached graph is display DATA, never a member buffer or object token.
        thread, module, frame, selected, table, root, path = anchor
        _, probe = self.query_wasm_members(thread, module, frame, selected, table, root, path, 0, 1,
                                           expected_stop=expected_key)
        if "unavailable" in probe:
            return [{"name": "<Wasm members unavailable>", "type": "unavailable", "value": probe["unavailable"],
                     "variablesReference": 0}]
        target = probe["objects"][probe["selected_object"] - 1]
        identity = (target["kind"], target["label"], target["total"])
        if (probe["module"] != module or identity != (displayed["kind"], displayed["label"], displayed["total"])
                or len(target["members"]) != min(1, target["total"])):
            raise ValueError("Wasm member cardinality probe differs from the original object display")
        remaining = max(0, target["total"] - first)
        wanted = remaining if count == 0 else min(count, remaining)
        if wanted > 1024:
            raise ValueError("more than 1024 remaining Wasm members; request an explicit bounded page")
        result = []
        end = first + wanted
        while first < end:
            copied_count = min(64, end - first)
            if first == 0 and copied_count == 1:
                copied = probe
            else:
                _, copied = self.query_wasm_members(thread, module, frame, selected, table, root, path, first, copied_count,
                                                    expected_stop=expected_key)
            if "unavailable" in copied or (copied["module"], copied["epoch"]) != (probe["module"], probe["epoch"]):
                raise ValueError("Wasm members changed or became unavailable during pagination")
            page = copied["objects"][copied["selected_object"] - 1]
            if (page["kind"], page["label"], page["total"]) != identity or len(page["members"]) != copied_count:
                raise ValueError("Wasm member page changed or could not be filled; request a smaller page")
            result.extend(self.wasm_variables(page["members"], copied["objects"], expected_key,
                (thread, copied["module"], frame, selected, table), (root, path)))
            first += copied_count
        return result

    def structured_reference(self, value, expected):
        if not isinstance(value, (dict, list, tuple)) or not value: return 0
        ref = self.new_reference()
        self.structured_views[ref] = (expected, value)
        return ref

    def structured_variables(self, reference, first, count):
        expected, value = self.structured_views[reference]
        self.observe(self.command('status'), notify=False)
        if expected != self.stop_key or reference not in self.structured_views:
            raise ValueError('structured view belongs to a retired stop')
        items = list(value.items()) if isinstance(value, dict) else list(enumerate(value))
        result = []
        for name, child in items[first:first+count if count else None]:
            nested = isinstance(child, (dict, list, tuple))
            label = (f"{len(child)} fields" if isinstance(child, dict) else f"{len(child)} items") if nested else (
                'null' if child is None else 'true' if child is True else 'false' if child is False else str(child))
            type_name = 'object' if isinstance(child, dict) else 'array' if nested else (
                'null' if child is None else 'bool' if type(child) is bool else 'integer' if type(child) is int else 'text')
            row = dict(name=str(name), value=label, type=type_name,
                       variablesReference=self.structured_reference(child, expected),
                       presentationHint={'attributes': ['readOnly']})
            if nested and len(child) < 1 << 31:
                row['namedVariables' if isinstance(child, dict) else 'indexedVariables'] = len(child)
            layout = self.wasm_layout_groups.get(reference)
            if layout is not None and name in ('Parameter types', 'Result types'):
                locus, original_index = layout
                thread, module, frame, selection, _ = locus
                selected = ('handler-params' if selection == 'handlers' else
                            'control-params' if name == 'Parameter types' else 'control-results')
                amount = child['Count']
                ref = self.new_reference() if amount else 0
                if ref: self.wasm_scope_stops[ref] = (expected, (thread, module, frame, selected, original_index))
                row.update(value=f'{amount} declared types', variablesReference=ref)
                row.pop('namedVariables', None)
                if amount < 1 << 31: row.update(indexedVariables=amount, namedVariables=0)
            result.append(row)
        return result

    def wasm_table_variables(self, reference, first, count):
        expected, thread, module = self.wasm_table_groups[reference]
        inventory = self.wasm_metadata(module)
        if self.stop_key != expected or reference not in self.wasm_table_groups:
            raise ValueError('table inventory belongs to a retired stop')
        total = inventory['tables']; end = total if not count else min(total, first+count)
        result = []
        while first < end:
            page = self.wasm_metadata(module, 'tables', first, min(32, end-first))
            if self.stop_key != expected: raise ValueError('table inventory stop retired')
            for item in page['rows']:
                ref = self.new_reference()
                selection = (thread, module, 0, 'table', item['index'])
                self.wasm_scope_stops[ref] = (expected, selection)
                description = self.wasm_scope_description(expected, selection)
                title = f"table {item['index']}" + (': '+item['name'] if item['name'] else '')
                row = dict(name=title, value='imported reference table' if item['imported'] else 'reference table',
                    type='Wasm table', variablesReference=ref, presentationHint={'attributes': ['readOnly']})
                if 'unavailable' not in description and description['total'] < 1 << 31:
                    row.update(indexedVariables=description['total'], namedVariables=0)
                result.append(row)
            first += len(page['rows'])
        return result

    def wasm_variables(self, values, graph, expected_key, locus, parent=None):
        # Session IDs retain original root/path display metadata, never dense
        # reply object ID authority. Every expansion reborrows that exact root
        # through the current canonical cohort + hostclose + N GC lease scope.
        if len(values) > 4096 - len(self.wasm_object_views):
            raise ValueError("bounded Wasm graph reference space exhausted")
        object_map = {obj["id"]: obj for obj in graph}
        result = []
        for value in values:
            ref = 0
            anchor = (*locus, value["index"], ()) if parent is None else (*locus, parent[0], (*parent[1], value["index"]))
            if value.get('fields') is not None:
                ref = self.structured_reference(value['fields'], expected_key)
                if locus[3] in ('controls', 'handlers'):
                    self.wasm_layout_groups[ref] = (locus, value['index'])
            if value["object"] is not None:
                obj = object_map[value["object"][0]]
                if obj["kind"] != "opaque host-reference" and obj["total"] != 0 and len(anchor[-1]) <= 4096:
                    if len(anchor[-1]) > 32768 - self.wasm_path_indices:
                        raise ValueError("bounded original Wasm path DATA budget exhausted")
                    ref = self.new_reference(); self.wasm_path_indices += len(anchor[-1])
                    self.wasm_object_views[ref] = (expected_key, obj, anchor)
            item = {"name": value["name"], "type": value["type"], "value": value["value"],
                    "variablesReference": ref, "presentationHint": {"attributes": ["readOnly"]}}
            if (self.debug_permissions == "full" and expected_key is not None and expected_key[0] != "exception"
                    and (value["type"] in ("i32", "i64", "f32", "f64", "v128") or
                         (parent is not None and value["type"].startswith("(ref ")))
                    and ((parent is not None and value.get("mutable")) or
                         (parent is None and (locus[3] == "globals" or (locus[3] in ("locals", "operands") and locus[2] == 0))))):
                item.pop("presentationHint", None)
            if ref and value['object'] is not None and obj["total"] < 1 << 31:
                # DAP counts are int32 display hints, never a root, path or
                # memory capability. Larger Wasm cardinalities stay unclamped.
                item.update(indexedVariables=obj["total"], namedVariables=0)
            result.append(item)
        return result

    def selected_numeric_slot(self, reference, name):
        """Resolve a current scope, never a host address or copied value token."""
        if type(reference) is not int or not isinstance(name, str):
            raise ValueError("current Wasm scope and original slot name required")
        if reference in self.wasm_local_scope_stops:
            expected = self.wasm_local_scope_stops[reference]
            thread = self.scopes[reference]
            current = [x for x in self.threads if x["id"] == thread]
            if len(current) != 1:
                raise ValueError("Wasm participant retired")
            selection = (thread, current[0]["module"], 0, "locals", 0)
        elif reference in self.wasm_scope_stops:
            expected, selection = self.wasm_scope_stops[reference]
        else:
            raise ValueError("only current typed Wasm locals, operands and globals are mutable/watchable here")
        thread, module, frame, selected, table = selection
        if expected is None or expected[0] == "exception":
            raise ValueError("terminal snapshots are read-only")
        if selected not in ("locals", "operands", "globals"):
            raise ValueError("slot is not a mutable numeric Wasm value")
        prefix = {"locals": "local", "operands": "operand", "globals": "global"}[selected]
        match = re.fullmatch(re.escape(prefix) + r" (0|[1-9][0-9]{0,19})", name)
        if not match:
            raise ValueError("original typed slot name required")
        index = int(match[1])
        if index >= 1 << 64:
            raise ValueError("slot index overflow")
        _, copied = self.query_wasm_state(thread, module, frame, selected, index, 1, table, expected_stop=expected)
        if copied.get("unavailable") or len(copied["rows"]) != 1 or copied["rows"][0]["index"] != index:
            raise ValueError("current slot unavailable")
        row = copied["rows"][0]
        if row["type"] not in ("i32", "i64", "f32", "f64", "v128"):
            raise ValueError("numeric/vector slot required")
        return expected, selection, index, row

    @staticmethod
    def encode_numeric_value(kind, value):
        if not isinstance(value, str) or not 0 < len(value) <= 128:
            raise ValueError("bounded numeric value or bits HEX required")
        width = {"i32": 32, "f32": 32, "i64": 64, "f64": 64, "v128": 128}[kind]
        if kind == "v128" and value.startswith("bytes="):
            raw = value[6:]
            if re.fullmatch(r"[0-9a-fA-F]{32}", raw) is None:
                raise ValueError("v128 bytes= requires exactly 16 hexadecimal bytes in memory order")
            bits = int.from_bytes(bytes.fromhex(raw), "little")
        elif value.startswith(("bits ", "bits=")):
            raw = value[5:].strip()
            if re.fullmatch(r"(?:0x)?[0-9a-fA-F]+", raw) is None:
                raise ValueError("hexadecimal bit pattern required")
            bits = int(raw, 16)
            if bits >= 1 << width:
                raise ValueError("bit pattern exceeds destination width")
        elif kind.startswith("i"):
            if re.fullmatch(r"-?(?:0x[0-9a-fA-F]+|[0-9]+)", value) is None:
                raise ValueError("integer literal required")
            integer = int(value, 16 if "0x" in value else 10)
            if not -(1 << (width-1)) <= integer < (1 << width):
                raise ValueError("integer exceeds destination width")
            bits = integer % (1 << width)
        elif kind.startswith("f"):
            import struct
            if re.fullmatch(r"[+-]?(?:(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)(?:[eE][+-]?[0-9]+)?|inf|nan)", value, re.I) is None:
                raise ValueError("floating-point literal or bits HEX required")
            try:
                bits = int.from_bytes(struct.pack("<f" if width == 32 else "<d", float(value)), "little")
            except (ValueError, OverflowError):
                raise ValueError("floating-point literal is not representable")
        else:
            raise ValueError("v128 requires bits HEX")
        return f"{bits:x}" if width != 128 else f"{bits & ((1 << 64)-1):x} {bits >> 64:x}"

    def set_numeric_variable(self, arguments):
        expected, selection, index, before = self.selected_numeric_slot(arguments.get("variablesReference"), arguments.get("name"))
        thread, module, frame, selected, table = selection
        if selected != "globals" and frame != 0:
            raise ValueError("only the current top Wasm frame can be edited")
        kind = before["type"]
        encoded = self.encode_numeric_value(kind, arguments.get("value"))
        target = {"locals": "local", "operands": "operand", "globals": "global"}[selected]
        selector = f"{module} {index} {thread}" if selected == "globals" else f"{thread} {index}"
        self.invalidate_stop()
        reply = self.command(f"set wasm {target} {selector} bits {kind} {encoded}")
        acknowledgement = re.fullmatch(
            r"wasm-stop ([1-9][0-9]{0,19})\nWasm mutation v=3 status=available applied=1 reason=none "
            r"runtime=([1-9][0-9]{0,19}) module=([0-9]{1,20}) target=(local|operand|global) "
            r"index=([0-9]{1,20}) element=0 bytes=0 address-bytes=0\n", reply)
        previous_stops = {entry[-1] for entry in expected[1]}
        if (acknowledgement is None or any(int(acknowledgement[k]) >= 1 << 64 for k in (1, 2, 3, 5))
                or int(acknowledgement[1]) in previous_stops
                or (int(acknowledgement[3]), acknowledgement[4], int(acknowledgement[5])) != (module, target, index)):
            raise ValueError("Wasm edit was refused or its outcome is unconfirmed; inspect before retrying: " + reply.strip())
        _, copied = self.query_wasm_state(thread, module, frame, selected, index, 1, table)
        if len(copied["rows"]) != 1:
            raise ValueError("committed slot could not be read back")
        result = {"value": copied["rows"][0]["value"], "variablesReference": 0}
        if self.supports_variable_type:
            result["type"] = kind
        return result

    def selected_gc_member(self, reference, name, *, require_mutable=False, allow_reference=False):
        if type(reference) is not int or reference not in self.wasm_object_views or not isinstance(name, str):
            raise ValueError("current original GC member reference required")
        expected, displayed, anchor = self.wasm_object_views[reference]
        if expected is None or expected[0] == "exception":
            raise ValueError("terminal snapshots are read-only")
        match = re.fullmatch(r"\[(0|[1-9][0-9]{0,19})\]", name)
        if match is None or int(match[1]) >= 1 << 64:
            raise ValueError("original GC member index required")
        index = int(match[1])
        thread, module, frame, selected, table, root, path = anchor
        _, copied = self.query_wasm_members(thread, module, frame, selected, table, root, path, index, 1,
                                             expected_stop=expected)
        if "unavailable" in copied:
            raise ValueError("current GC member unavailable")
        current = copied["objects"][copied["selected_object"] - 1]
        if (current["kind"], current["label"], current["total"]) != (displayed["kind"], displayed["label"], displayed["total"]):
            raise ValueError("GC owner differs from original object display")
        if len(current["members"]) != 1:
            raise ValueError("current GC member unavailable")
        before = current["members"][0]
        numeric = before["type"] in ("i32", "i64", "f32", "f64", "v128")
        if (before["index"] != index or (require_mutable and not before.get("mutable"))
                or not (numeric or (allow_reference and before["type"].startswith("(ref ")))):
            raise ValueError("current numeric/vector GC member required" if not allow_reference else "current mutable typed GC member required")
        return expected, anchor, index, copied, current, before

    @staticmethod
    def encode_reference_value(value):
        # Closed Wasm-value grammar only. Dense display object numbers and
        # native addresses are never mutation sources. The VM type-checks and
        # reborrows any original selector under the target's current stop.
        if not isinstance(value, str):
            raise ValueError("Wasm reference value required")
        if value == "null":
            return value
        number = r"(?:0|[1-9][0-9]{0,19})"
        if match := re.fullmatch(r"i31 (" + number + r")", value):
            if int(match[1]) >= 1 << 31:
                raise ValueError("i31 requires an unsigned 31-bit value")
            return value
        if match := re.fullmatch(r"function (" + number + r") (" + number + r")", value):
            if any(int(part) >= 1 << 64 for part in match.groups()):
                raise ValueError("Wasm function identity exceeds its width")
            return value
        match = re.fullmatch(r"from (locals|operands|saved|globals|table|handle)((?: " + number + r"){2,3})"
                             r"(?: path((?: " + number + r"){1,16}))?", value)
        if match:
            indices = match[2].split()
            if len(indices) != (3 if match[1] == "table" else 2):
                raise ValueError("original Wasm reference selector has the wrong shape")
            if any(int(part) >= 1 << 64 for part in indices + (match[3] or "").split()):
                raise ValueError("Wasm reference selector exceeds its width")
            if match[1] == "handle" and any(int(part) == 0 for part in indices):
                raise ValueError("current nonzero Wasm path identity required")
            return value
        raise ValueError("Use null, i31 U31, function MODULE FUNCTION, or from an original Wasm root/path")

    def set_gc_member_variable(self, arguments):
        expected, anchor, index, copied, current, before = self.selected_gc_member(
            arguments.get("variablesReference"), arguments.get("name"), require_mutable=True, allow_reference=True)
        thread, module, frame, selected, table, root, path = anchor
        kind = before["type"]
        encoded = (self.encode_reference_value(arguments.get("value")) if kind.startswith("(ref ") else
                   f"bits {kind} {self.encode_numeric_value(kind, arguments.get('value'))}")
        owner = re.fullmatch(r"(?:struct|array) module=([0-9]+) type=([0-9]+)", current["label"])
        if owner is None:
            raise ValueError("current canonical GC owner required")
        stop = next(entry["stop_id"] for entry in self.threads if entry["id"] == thread)
        # Always use a VM path handle, including an empty/short path. It binds
        # the original root to the complete stop/cohort, so an external resume
        # between read and write cannot redirect the mutation to a later stop.
        bound = self.query_deep_wasm_members(thread, module, frame, selected, table, root, path,
                                             index, 1, expected, stop)
        if "unavailable" in bound:
            raise ValueError("current GC mutation path unavailable")
        target = bound["objects"][bound["selected_object"] - 1]
        if (bound["epoch"] != copied["epoch"] or target["label"] != current["label"]
                or target["members"] != current["members"]):
            raise ValueError("GC member changed while binding its original path")
        token = self.deep_wasm_paths[(expected, *anchor)]
        spelling = f"set wasm member {thread} handle {token['session']} {token['handle']} at {index} {encoded}"
        self.invalidate_stop()  # Commit may succeed before a transport failure.
        reply = self.command(spelling)
        acknowledgement = re.fullmatch(
            r"wasm-stop ([1-9][0-9]{0,19})\nWasm mutation v=3 status=available applied=1 reason=none "
            r"runtime=([1-9][0-9]{0,19}) module=([0-9]{1,20}) target=member "
            r"index=([0-9]{1,20}) element=([0-9]{1,20}) bytes=0 address-bytes=0\n", reply)
        previous_stops = {entry[-1] for entry in expected[1]}
        if (acknowledgement is None or any(int(acknowledgement[k]) >= 1 << 64 for k in range(1, 6))
                or int(acknowledgement[1]) in previous_stops
                or tuple(int(acknowledgement[k]) for k in (2, 3, 4, 5)) !=
                    (copied["epoch"], int(owner[1]), int(owner[2]), index)):
            raise ValueError("GC edit was refused or its outcome is unconfirmed; inspect before retrying: " + reply.strip())
        after_key, after = self.query_wasm_members(thread, module, frame, selected, table, root, path, index, 1)
        if ("unavailable" in after or after_key is None
                or any(entry[-1] != int(acknowledgement[1]) for entry in after_key[1])):
            raise ValueError("committed GC member could not be read back")
        rows = after["objects"][after["selected_object"] - 1]["members"]
        if len(rows) != 1 or rows[0]["type"] != kind or rows[0]["index"] != index:
            raise ValueError("committed GC member could not be read back")
        # Reference writes can create a different expansion tree. Mint its
        # new DAP references only from the post-commit root/path reborrow.
        variable = self.wasm_variables(rows, after["objects"], after_key,
                                       (thread, after["module"], frame, selected, table), (root, path))[0]
        result = {key: variable[key] for key in ("value", "variablesReference", "indexedVariables", "namedVariables")
                  if key in variable}
        if self.supports_variable_type:
            result["type"] = kind
        return result

    def data_breakpoint_info(self, arguments):
        name = arguments.get("name")
        reference = arguments.get("variablesReference", 0)
        if type(reference) is not int or reference < 0:
            raise ValueError("current Wasm scope reference required")
        if reference == 0 and isinstance(name, str):
            match = re.fullmatch(r"wasm-memory:([0-9]+):([0-9]+):([0-9]+):([0-9]+)", name)
            if not match:
                return {"dataId": None, "description": "Use a typed Wasm scope or wasm-memory:MODULE:MEMORY:OFFSET:LENGTH"}
            module, memory, offset, count = map(int, match.groups())
            if module >= 1 << 64 or memory >= 1 << 32 or not count or offset >= 1 << 64 or count >= (1 << 64)-offset:
                raise ValueError("invalid Wasm memory interval")
            self.read_wasm_memory(module, memory, offset, 0)
            self.read_wasm_memory(module, memory, offset+count, 0)
            expected = self.stop_key
            command = f"watch memory {module} {memory} {offset} {count}"
        elif reference in self.wasm_object_views:
            expected, anchor, index, copied, current, before = self.selected_gc_member(reference, name)
            thread, module, frame, selected, table, root, path = anchor
            stop = next(entry["stop_id"] for entry in self.threads if entry["id"] == thread)
            bound = self.query_deep_wasm_members(thread, module, frame, selected, table, root, path,
                                                 index, 1, expected, stop)
            if "unavailable" in bound:
                raise ValueError("current GC watch path unavailable")
            target = bound["objects"][bound["selected_object"] - 1]
            if (bound["epoch"] != copied["epoch"] or target["label"] != current["label"]
                    or target["members"] != current["members"]):
                raise ValueError("GC member changed while binding its original path")
            token = self.deep_wasm_paths[(expected, *anchor)]
            command = f"watch path members {token['session']} {token['handle']} {index} 1"
        else:
            expected, selection, index, row = self.selected_numeric_slot(reference, name)
            thread, module, frame, selected, table = selection
            command = (f"watch globals {thread} {module} {index} 1" if selected == "globals" else
                       f"watch {'locals wasm' if selected == 'locals' else 'operands'} {thread} {frame} {index} 1")
        identifier = f"wasm-data:{self.new_reference()}"
        self.data_breakpoint_handles[identifier] = (expected, command)
        return {"dataId": identifier, "description": name + " (value change)", "accessTypes": ["write"], "canPersist": False}

    def registered_data_watchpoint(self, identifier):
        """Read actual manager state; missing/disabled IDs confer no watch."""
        first = 0
        while True:
            page = self.command(f"watchpoints {first} 64")
            cursor = re.search(r"watchpoint-next=([0-9]+) total=([0-9]+)\n$", page)
            if cursor is None:
                raise ValueError("watchpoint list did not provide a complete page")
            following, total = map(int, cursor.groups())
            if not first <= following <= total < 1 << 64 or following - first > 64:
                raise ValueError("invalid watchpoint page range")
            found = re.search(rf"(?m)^watchpoint {identifier} enabled=(yes|no) ", page)
            if found:
                return found[1] == "yes"
            if following == total:
                return None
            if following <= first:
                raise ValueError("watchpoint page made no progress")
            first = following

    def set_data_breakpoints(self, arguments):
        points = arguments.get("breakpoints")
        if not isinstance(points, list):
            raise ValueError("data breakpoint list required")
        registered, retained = [], {}
        for point in points:
            try:
                if not isinstance(point, dict) or set(point)-{"dataId", "accessType", "condition", "hitCondition"}:
                    raise ValueError("invalid data breakpoint")
                if point.get("accessType", "write") != "write" or point.get("condition") or point.get("hitCondition"):
                    raise ValueError("software watches support value-changing writes; read/access/conditional watches are unavailable")
                data_id = point.get("dataId")
                if data_id in retained:
                    identifier = retained[data_id]
                elif data_id in self.data_breakpoints:
                    identifier = self.data_breakpoints[data_id]
                    enabled = self.registered_data_watchpoint(identifier)
                    if enabled is None:
                        raise ValueError("watchpoint no longer exists")
                    if not enabled:
                        raise ValueError("watched activation retired or watchpoint is disabled; select a current value")
                else:
                    expected, command = self.data_breakpoint_handles[data_id]
                    self.observe(self.command("status"), notify=False)
                    if self.state != "stopped" or self.stop_key != expected:
                        raise ValueError("data selector belongs to a retired stop")
                    packet = self.command(command)
                    match = re.fullmatch(r"watchpoint ([1-9][0-9]*) registered\n", packet)
                    if not match:
                        raise ValueError("watchpoint registration failed")
                    identifier = int(match[1])
                retained[data_id] = identifier
                registered.append({"id": identifier, "verified": True})
            except (KeyError, TypeError, ValueError, RuntimeError) as error:
                registered.append({"verified": False, "message": str(error)})
        for data_id, identifier in self.data_breakpoints.items():
            if data_id not in retained:
                # A console command or retired activation may already have
                # removed the manager point. Never retry a new registration
                # to compensate for a stale ID, or retain an orphan duplicate.
                if self.registered_data_watchpoint(identifier) is not None:
                    reply = self.command(f"watchpoints delete {identifier}")
                    if reply != "watchpoint policy updated\n":
                        raise ValueError("watchpoint deletion outcome is unconfirmed")
        self.data_breakpoints = retained
        return {"breakpoints": registered}

    def thread_history_request(self, request, args):
        """The normal DAP session controls the genuine private thread driver.

        A recording is explicit launch authority; execution state is not supplied
        by a DAP thread ID or by the archived source/environment metadata.
        """
        if self.debug_permissions != "full" or not self.threaded_profile:
            raise ValueError("a full-permission private thread session is required")
        command = request["command"]
        replay = command == "uwvm/restoreSnapshot" or command == "uwvm/threadReplay" and args.get("action") == "replay"
        action = "replay" if replay else "save" if command == "uwvm/dump" else args.get("action", "status")
        if action == "start":
            # The CLI created the origin before the first actual instruction.
            # Never silently restart an existing execution to synthesize one.
            action = "status"
        if action not in ("status", "save", "mark", "replay"):
            raise ValueError("thread history action must be status, save, mark or replay")
        text = "thread-history " + action
        if action != "status":
            stop = snapshot_binding_integer(args.get("stopId"), 64, "thread stopId")
            self.observe(self.command("status"), notify=False)
            if self.state != "exited" and (self.state != "stopped" or not self.threads or any(t.get("stop_id") != stop for t in self.threads)):
                raise ValueError("thread history requires the exact current stopped cohort")
            if self.state == "exited" and stop:
                raise ValueError("a joined terminal history uses stopId 0")
            text += " " + str(stop)
        if action in ("save", "replay"):
            path = args.get("path")
            if not isinstance(path, str) or not path.startswith('/') or any(ord(c) < 32 or ord(c) == 127 for c in path):
                raise ValueError("thread archive path must be absolute on the VM host")
            if action == "replay":
                if args.get("environment", "replay") != "replay" or args.get("bindings") or args.get("continue"):
                    raise ValueError("thread reconstruction replays recorded effects; live resource rebinding is not accepted")
                cursor = snapshot_binding_integer(args.get("cursor", "0"), 64, "thread replay cursor")
                text += " " + str(cursor)
            elif args.get("disclosure", "full") != "full":
                raise ValueError("an executable thread history requires full disclosure")
            text += " " + path
        reply = self.command(text)
        if action == "replay":
            observed = self._decode_status(reply)
            if not self.threaded_profile or observed[0] not in ("stopped", "exited", "running"):
                raise ValueError("VM did not acknowledge private thread reconstruction")
            self.respond(request, {"threaded": True, "execution": observed[0], "externalEffectsOnReplay": False, "text": reply})
            self._commit_status(observed)
        elif action == "status":
            match = re.fullmatch(r"thread-history mode=([0-6]) events=([0-9]+) cursor=([0-9]+) stop=([0-9]+)\n", reply)
            if not match: raise ValueError("invalid thread journal observation")
            self.respond(request, {"threaded": True, "mode": int(match[1]), "events": match[2], "cursor": match[3], "stopId": match[4], "text": reply})
        else:
            match = re.fullmatch(r"thread-history saved=([01]) samples=([0-9]+) retained=([01])\n", reply)
            if not match or (match[1] == "1") != (action == "save"):
                raise ValueError("invalid thread history save acknowledgement")
            self.respond(request, {"threaded": True, "saved": action == "save", "samples": match[2], "retainedNativePending": match[3] == "1",
                                   "disclosure": "full", "redacted": False, "text": reply})

    def handle(self, request):
        command = request.get("command")
        args = request.get("arguments") or {}
        if not isinstance(command, str) or not isinstance(args, dict):
            self.invalidate_stop()
            self.respond(request, error="invalid DAP request")
            return
        try:
            if not dap_permission_allowed(self.debug_permissions, command):
                raise LocalRequestRefusal("debugger permission " + self.debug_permissions + " denies " + command)
            if self.threaded_profile and command in ("uwvm/recordSnapshot", "uwvm/restoreSnapshot", "uwvm/dump", "uwvm/threadReplay"):
                self.thread_history_request(request, args)
                return
            if command == "initialize":
                if any(type(args.get(key, False)) is not bool for key in ("supportsMemoryEvent", "supportsInvalidatedEvent")):
                    raise ValueError("memory and invalidation event capabilities must be boolean")
                if type(args.get("supportsVariableType", False)) is not bool:
                    raise ValueError("variable type capability must be boolean")
                self.supports_memory_event = args.get("supportsMemoryEvent", False)
                self.supports_invalidated_event = args.get("supportsInvalidatedEvent", False)
                self.supports_variable_type = args.get("supportsVariableType", False)
                if type(args.get('supportsANSIStyling', False)) is not bool:
                    raise ValueError('ANSI styling capability must be boolean')
                self.client_ansi_styling = args.get('supportsANSIStyling', False)
                # Capabilities are conservative until the actual VM answers.
                self.respond(request, debug_capabilities("none"))
            elif command == "attach":
                if args.get("debugPermissions") == "none":
                    raise ValueError("Debugger disabled; no connection or dump is permitted")
                self.begin_startup(request["seq"])
                startup_timeout = startup_timeout_seconds(args.get("startupTimeoutSeconds"))
                if startup_timeout is not None and sys.platform != "linux":
                    raise ValueError("startupTimeoutSeconds currently requires the Linux broker")
                if self.broker is not None:
                    raise ValueError("already attached")
                stop_on_entry = args.get('stopOnEntry', True)
                if type(stop_on_entry) is not bool: raise ValueError('stopOnEntry must be boolean')
                step_level = args.get("stepLevel", "source")
                if step_level not in ("source", "wasm", "native"):
                    raise ValueError("stepLevel must be source, wasm or native")
                step_level_locked = args.get("stepLevelLocked", False)
                if type(step_level_locked) is not bool: raise ValueError("stepLevelLocked must be boolean")
                source_map = compile_source_map(args.get("sourceMap", {}))
                update_directory = args.get("updateSocketDir")
                if update_directory is not None and (sys.platform != "linux" or type(update_directory) is not str or
                        not Path(update_directory).is_absolute() or any(ord(c) < 32 for c in update_directory)):
                    raise ValueError("updateSocketDir requires an absolute independent Linux host relay directory")
                module_id = args.get("moduleId", 0)
                if type(module_id) is not int or not 0 <= module_id < (1 << 32):
                    raise ValueError("moduleId out of range")
                if sys.platform == "win32":
                    if not isinstance(args.get("pipeName"), str) or not isinstance(args.get("capability"), str):
                        raise ValueError("Windows broker pipe and capability are required")
                    broker = WindowsBroker(args["pipeName"], args["capability"])
                elif sys.platform in ("linux", "darwin"):
                    if not isinstance(args.get("socketDir"), str):
                        raise ValueError("Unix broker directory is required")
                    broker = UnixBroker(args["socketDir"])
                else:
                    raise ValueError("host platform lacks a qualified debug broker")
                try:
                    broker.startup_timeout = startup_timeout
                    self.bind_startup_broker(request["seq"], broker)
                    permission_reply = broker.request("permissions")
                    if isinstance(permission_reply, bytes):
                        permission_reply = permission_reply.decode("ascii", "strict")
                    selected = permission_reply.removeprefix("permissions ").removesuffix("\n")
                    if permission_reply != "permissions " + selected + "\n" or selected not in DEBUG_PERMISSIONS or selected == "none":
                        raise ValueError("VM did not authorize a debugger permission level")
                    expected = args.get("debugPermissions")
                    if expected is not None and (expected not in DEBUG_PERMISSIONS or expected != selected):
                        raise ValueError("IDE debugPermissions does not match the immutable VM launch permission")
                    self.debug_permissions = selected
                    initial = broker.request("status")
                    if isinstance(initial, bytes):
                        initial = initial.decode("utf-8", "replace")
                    if initial.startswith("error: "):
                        raise RuntimeError(initial.strip())
                    observation = self._decode_status(initial)
                    self.commit_startup_broker(request["seq"], broker)
                    self.update_socket_dir = update_directory
                except BaseException:
                    broker.close()
                    raise
                self.resume_on_entry = not stop_on_entry and self.debug_permissions == 'full'
                self.module_id = module_id
                self.source_map = source_map
                self.step_level = step_level
                self.step_level_locked = step_level_locked
                self.respond(request)
                self.event("capabilities", {"capabilities": debug_capabilities(self.debug_permissions, self.step_level, self.threaded_profile)})
                self.event("uwvm/permissions", {"permissions": self.debug_permissions})
                self.event("uwvm/stepLevel", {"level": self.step_level, "locked": self.step_level_locked})
                self.event("initialized")
                self._commit_status(observation, notify=not(self.resume_on_entry and observation[1] == 'entry'))
                self.attach_entry_key = self.stop_key if observation[1] == 'entry' else None
                self.event('output', {'category': 'console', 'output':
                    'Attached to the host-owned VM. Restart reconnects this attach session; it does not reset the VM.\n'})
            elif command == "uwvm/breakpoints":
                self.observe(self.command('status'), notify=False)
                if self.threaded_profile:
                    self.respond(request, {'available': False, 'state': self.state, 'reason': 'private thread replay cohort'})
                    return
                if self.state != 'stopped':
                    # Unavailable is not an empty inventory. A running guest
                    # must not make a frontend delete its retained breakpoints.
                    self.respond(request, {'available': False, 'state': self.state})
                else:
                    rows = self.sync_breakpoints()
                    self.respond(request, {'available': True, 'rows': rows, 'locations': {str(k): v for k, v in self.breakpoint_displays.items()}})
            elif command == "uwvm/breakpointControl":
                identifier = unsigned_id(args.get('id'), 'breakpoint ID')
                action = args.get('action')
                if action not in ('enable', 'disable', 'delete', 'condition', 'ignore', 'callbacks'): raise ValueError('unknown breakpoint action')
                self.sync_breakpoints()
                if identifier not in self.breakpoint_inventory: raise ValueError('breakpoint no longer exists')
                suffix = ''
                if action == 'condition':
                    expression = args.get('value', '')
                    breakpoint_condition_suffix({'condition': expression})
                    suffix = ' '+expression if expression else ''
                if action == 'callbacks':
                    value, mode = args.get('value', ''), args.get('mode', 'replace')
                    if mode not in ('replace', 'append', 'clear') or not isinstance(value, str) or any(not 32 <= ord(c) < 127 for c in value):
                        raise ValueError('printable callback commands and replace/append/clear mode required')
                    script = 'clear' if mode == 'clear' else ('append ' if mode == 'append' else '')+value
                    if not script or len(script) > 512: raise ValueError('one callback command packet holds 1..512 ASCII bytes; use append for additional packets')
                    action, suffix = 'commands', ' '+script
                if action == 'ignore':
                    value = args.get('value')
                    if not isinstance(value, str) or not re.fullmatch(r'[0-9]{1,20}', value) or int(value) >= 1 << 64: raise ValueError('unsigned ignore count required')
                    suffix = ' '+value
                reply = self.command(f'{action} {identifier}{suffix}')
                self.respond(request, {'text': reply})
                self.sync_breakpoints()
            elif command == "uwvm/breakpointCreate":
                def coordinate(name):
                    value = args.get(name)
                    if isinstance(value, str):
                        s = value.strip()
                        if s.startswith('+'): s = s[1:]
                        if re.fullmatch(r'(?:0x[0-9a-fA-F]+|[0-9]+)', s):
                            value = int(s, 16 if s.lower().startswith('0x') else 10)
                    if type(value) is not int or not 0 <= value < 1 << 64: raise ValueError(name+' must be an unsigned coordinate')
                    return value
                temporary = args.get('temporary', False)
                if type(temporary) is not bool: raise ValueError('temporary must be boolean')
                bp_level = args.get('level', 'wasm')
                condition = breakpoint_condition_suffix(args)
                ignore = breakpoint_ignore_count(args)
                suffix = (f' ignore {ignore}' if ignore is not None else '')+condition
                self.observe(self.command('status'), notify=False)
                if self.state != 'stopped': raise ValueError('breakpoint creation requires a stopped VM')
                prefix = 'tbreak ' if temporary else ''
                if bp_level == 'asm':
                    offset = coordinate('offset')
                    if (self.threads and 'native_pc' not in self.threads[0]
                            and self.debug_permissions == 'full' and len(self.threads) == 1
                            and 'stop_id' in self.threads[0]):
                        cur_t = self.threads[0]
                        cap_reply = self.command(f"inspect asm {cur_t['id']} {cur_t['stop_id']}")
                        cap_snap = self._decode_status(cap_reply)
                        if cap_snap[0] == 'stopped' and len(cap_snap[2]) == 1 and 'native_pc' in cap_snap[2][0]:
                            self._commit_status(cap_snap, notify=False)
                    reply = self.command(f'{prefix}bi {offset}{suffix}' if temporary else f'breakasm {offset}{suffix}')
                elif bp_level == 'source':
                    module = coordinate('module')
                    line_no = coordinate('line')
                    src_file = args.get('file', '')
                    if not isinstance(src_file, str) or not src_file.strip() or any(ord(c) < 32 for c in src_file):
                        raise ValueError('source file path required')
                    reply = self.command(f'{prefix}breaksrc {module} {src_file.strip()}:{line_no}{suffix}')
                else:
                    module, function, offset = (coordinate(name) for name in ('module', 'function', 'offset'))
                    reply = self.command(f'{prefix}breakwasm {module} {function} {offset}{suffix}')
                match = BREAK_RE.match(reply)
                if match is None: raise ValueError(reply.strip())
                self.respond(request, {'id': int(match[1]), 'text': reply})
                self.sync_breakpoints()
            elif command == "uwvm/breakpointCallbacks":
                identifier = unsigned_id(args.get('id'), 'breakpoint ID')
                first = args.get('start', 0)
                if type(first) is not int or not 0 <= first < 1 << 64: raise ValueError('valid callback page required')
                self.observe(self.command('status'), notify=False)
                expected = self.stop_key
                if self.state != 'stopped' or expected is None: raise ValueError('current stop required')
                self.sync_breakpoints()
                if identifier not in self.breakpoint_inventory: raise ValueError('breakpoint no longer exists')
                text = self.command(f'commands {identifier} list {first} 32')
                lines = text.splitlines()
                head = re.fullmatch(r'breakpoint ([0-9]+) callback commands=([0-9]+)', lines[0] if lines else '')
                tail = re.fullmatch(r'callback-command-next=([0-9]+) total=([0-9]+)', lines[-1] if lines else '')
                if not text.endswith('\n') or head is None or tail is None or int(head[1]) != identifier:
                    raise ValueError('complete callback command page required')
                total, next_index = int(head[2]), int(tail[1])
                if total >= 1 << 64 or first > total or int(tail[2]) != total or next_index != min(total, first+32) or len(lines) != next_index-first+2:
                    raise ValueError('invalid callback command page extent')
                rows = []
                for index, line in enumerate(lines[1:-1], first):
                    prefix = f'{index}: '
                    if not line.startswith(prefix): raise ValueError('callback command original index differs')
                    rows.append({'index': str(index), 'command': line[len(prefix):]})
                self.observe(self.command('status'), notify=False)
                if self.stop_key != expected: raise ValueError('callback page stop retired')
                self.respond(request, {'id': identifier, 'rows': rows, 'start': first, 'next': next_index, 'total': total, 'more': next_index < total})
            elif command == "uwvm/stepLevel":
                if "locked" in args and type(args["locked"]) is not bool:
                    raise ValueError("step level lock must be boolean")
                level = args.get("level", self.step_level)
                if level not in ("source", "wasm", "native"): raise ValueError("select source, wasm or native")
                if self.step_level_locked and level != self.step_level:
                    raise LocalRequestRefusal("Step level is locked. Unlock it before selecting another level.")
                changed = self.step_level != level
                if changed:
                    self.observe(self.command("status"), notify=False)
                self.step_level = level
                self.step_level_locked = args.get("locked", self.step_level_locked)
                if 'level' in args:
                    self.breakpoint_view_level = None
                    self.disassembly_view_visible = level == 'native'
                    if self.step_level == 'wasm': self.wasm_view_visible = True
                body = {'level': self.step_level, 'locked': self.step_level_locked}
                self.respond(request, body)
                if 'level' in args or 'locked' in args: self.event('uwvm/stepLevel', body)
                if changed:
                    self.event('capabilities', {'capabilities': debug_capabilities(self.debug_permissions, self.step_level, self.threaded_profile)})
                    # A presentation change does not remove the participant.
                    # Invalidating stacks makes VS Code discard its threads
                    # and can select another paused session in the meantime.
                    self.refresh_presentation_stop()
            elif command == "uwvm/watch":
                self.respond(request, self.watch_value(args))
            elif command == "uwvm/codeLocation":
                location = self.selected_location(args)
                expected = self.stop_key
                result = self.code_location(args.get("level"), location)
                if self.stop_key != expected: raise LocalRequestRefusal("The navigation stop retired")
                self.respond(request, dict(result, stopId=str(location["stop_id"]), threadId=location["id"]))
            elif command == "uwvm/breakpointLocation":
                location = self.selected_location(args)
                identifier = unsigned_id(args.get("id"), "breakpoint")
                self.sync_breakpoints()
                point = self.breakpoint_inventory.get(identifier)
                if point is None: raise LocalRequestRefusal("The breakpoint no longer exists")
                display = self.breakpoint_displays.get(identifier, {})
                level = point["level"]
                if level == "source" and display.get("source"):
                    result = dict(level="source", source=display["source"], line=display["line"], column=1)
                elif level == "wasm":
                    if (point["module"], point["function"]) != (str(location["module"]), str(location["function"])):
                        raise LocalRequestRefusal("This function has no current code capture; select its captured frame first")
                    result = self.code_location("wasm", location)
                    result["line"] = self.wasm_document_line(result["source"], int(point["offset"]))
                else:
                    raise LocalRequestRefusal("This breakpoint has no captured navigable source location")
                self.respond(request, dict(result, stopId=str(location["stop_id"]), threadId=location["id"]))
            elif command == "uwvm/positions":
                self.respond(request, self.current_positions())
            elif command == "uwvm/asmDocument":
                self.respond(request, self.build_asm_document(args))
            elif command == "uwvm/boundarySnapshot":
                self.observe(self.command("status"), notify=False)
                candidates = [t for t in self.threads if "stop_id" in t]
                if self.state != "stopped" or not candidates:
                    self.respond(request, {"available": False})
                else:
                    location = next((t for t in candidates if "native_pc" in t), candidates[0])
                    self.respond(request, self.query_boundary_snapshot_dict(location))
            elif command == "uwvm/currentWasmDocument":
                # Display-only document for the current authenticated function at
                # any step level, so the Wasm view can follow source/asm stops.
                self.observe(self.command("status"), notify=False)
                candidates = [t for t in self.threads if "stop_id" in t]
                if self.state != "stopped" or not candidates:
                    raise LocalRequestRefusal("the Wasm view needs a current Wasm stop")
                location = next((t for t in candidates if t.get("breakpoint_levels")), candidates[0])
                self.respond(request, {"source": self.wasm_document_source(None, location)})
            elif command == "uwvm/disassemblyView":
                if type(args.get("visible")) is not bool:
                    raise ValueError("Disassembly view visibility must be boolean")
                changed = self.disassembly_view_visible != args["visible"]
                if changed and args["visible"]:
                    self.observe(self.command("status"), notify=False)
                self.disassembly_view_visible = args["visible"]
                self.respond(request, {"visible": self.disassembly_view_visible})
                if (changed and args["visible"] and self.state == "stopped" and self.supports_invalidated_event
                        and any("native_pc" not in row for row in self.threads)):
                    # Cooperative frames acquire a JIT code reference on demand.
                    # Native frames already have it; invalidating them here
                    # briefly removes the top frame in VS Code and turns its
                    # current-instruction marker into a focused-frame marker.
                    self.refresh_presentation_stop()
            elif command == "uwvm/nativeEntry":
                self.observe(self.command("status"), notify=False)
                if self.state != "stopped" or self.stop_key is None or len(self.threads) != 1:
                    raise LocalRequestRefusal("Capturing native registers requires one current stopped participant")
                location = self.threads[0]
                if str(args.get("ifStop")) != str(location.get("stop_id")):
                    raise LocalRequestRefusal("Native inspection belongs to an earlier stop")
                if "native_pc" in location:
                    self.respond(request, {"stopId": str(location["stop_id"]), "captured": True})
                    return
                self.invalidate_stop()
                reply = self.command(f"inspect asm {location['id']} {location['stop_id']}")
                snapshot = self._decode_status(reply)
                if snapshot[0] != "stopped" or len(snapshot[2]) != 1 or "native_pc" not in snapshot[2][0]:
                    self._commit_status(snapshot)
                    raise LocalRequestRefusal("The runtime could not capture a current JIT instruction stop")
                self.respond(request, {"stopId": str(snapshot[2][0]["stop_id"]), "captured": True})
                self._commit_status(snapshot, notify=False)
                self.event("stopped", {"reason": "pause", "threadId": snapshot[2][0]["id"],
                    "allThreadsStopped": True, "uwvmInspectionStop": True,
                    "description": "Current JIT instruction captured for inspection"})
            elif command == "uwvm/jump":
                level, target, if_stop = args.get("level"), args.get("target"), args.get("ifStop")
                if (level not in ("src", "wasm", "asm") or not isinstance(target, str)
                        or re.fullmatch(r"\*?(?:0x[0-9a-fA-F]{1,16}|[0-9]{1,20})", target) is None
                        or (target.startswith("*") and level != "asm")):
                    raise ValueError("jump requires level src|wasm|asm and a decimal or 0x target")
                self.observe(self.command("status"), notify=False)
                if self.state != "stopped" or self.stop_key is None:
                    raise ValueError("moving the execution pointer requires a stopped guest")
                if if_stop is not None and not any(str(t.get("stop_id")) == str(if_stop) for t in self.threads):
                    raise ValueError("the dragged pointer belongs to an earlier stop; nothing was moved")
                try:
                    reply = self.command(f"jump {level} {target}")
                except RuntimeError as error:
                    # The runtime refused before moving: re-establish the
                    # unchanged stop so the IDE keeps its frames.
                    self.observe(self.command("status"), notify=False)
                    if self.supports_invalidated_event:
                        self.event("invalidated", {"areas": ["stacks", "variables"]})
                    raise ValueError(str(error).removeprefix("error: ")) from error
                self.invalidate_stop()
                self.last_step_kind = None
                observation = self._decode_status(self.command("status"))
                self.respond(request, {"text": reply.strip()})
                self._commit_status(observation)
            elif command == "uwvm/wasmView":
                if type(args.get('visible')) is not bool:
                    raise ValueError('Wasm document visibility must be boolean')
                self.wasm_view_visible = args['visible']
                self.respond(request, {'visible': self.wasm_view_visible})
            elif command == "uwvm/permissions":
                self.respond(request, {"permissions": self.debug_permissions})
            elif command == "uwvm/hostInterfaces":
                if set(args) - {"first"}:
                    raise ValueError("host interface inventory accepts only a page offset")
                first = args.get("first", "0")
                if not isinstance(first, str) or not re.fullmatch(r"0|[1-9][0-9]{0,19}", first) or int(first) >= 1 << 64:
                    raise ValueError("host interface page must be a u64 decimal")
                self.respond(request, parse_host_interfaces(self.command("info host-interfaces " + first), int(first)))
            elif command == "uwvm/dumpPolicy":
                reply = self.command("dump policy")
                match = re.fullmatch(r"dump-policy (max|force)=(none|diagnostic|full) effective=(none|diagnostic|full)\n", reply)
                if not match or (match[1] == "max" and match[2] == "none"):
                    raise ValueError("VM did not report a valid immutable dump policy")
                kind, configured, effective = match.groups()
                levels = ("none", "diagnostic", "full")
                ceiling = 1 if self.debug_permissions == "limited" else 2 if self.debug_permissions in ("full", "read-only") else 0
                selected = levels.index(configured)
                expected = selected if kind == "force" else min(selected, ceiling)
                if expected > ceiling or effective != levels[expected]:
                    raise ValueError("VM dump policy conflicts with the authenticated debugger permissions")
                options = ([] if effective == "none" else [effective] if kind == "force" else
                           ["diagnostic", "full"] if effective == "full" else ["diagnostic"])
                if self.threaded_profile:
                    options = [level for level in options if level == "full"]
                self.respond(request, {"kind": kind, "configured": configured, "effective": effective,
                                       "allowed": options, "immutable": True})
            elif command == "uwvm/diagnostics":
                if self.snapshot_restore_pending:
                    self.respond(request, {"permissions": self.debug_permissions, "restorePending": True,
                        "text": "Snapshot restoration is pending; no current stopped state is available.\n",
                        "details": {"State": "restoring", "Next action": "Continue pending restore"}, "redacted": False})
                    return
                reply = self.command("status")
                self.observe(reply, notify=False)
                details = {'State': self.state, 'Permissions': self.debug_permissions}
                if self.debug_permissions == 'limited':
                    details['Stop ID'] = str(self.limited_stop_id)
                    details['Visibility'] = 'Numeric crash diagnostics; sensitive values are withheld'
                else:
                    details['Stop reason'] = self.stop_description or (self.stop_key[0] if self.stop_key else None)
                    details['Participants'] = [{key: value for key, value in row.items() if key != 'native_pc'} for row in self.threads]
                self.respond(request, {"permissions": self.debug_permissions, "text": reply, "details": details,
                                       "redacted": self.debug_permissions == "limited", "threaded": self.threaded_profile,
                                       "cooperative": (self.state == "stopped" and bool(self.threads) and
                                                       all("native_pc" not in row for row in self.threads))})
            elif command == "uwvm/dump":
                path = args.get("path")
                stop = args.get("stopId")
                if isinstance(stop, str) and re.fullmatch(r"[1-9][0-9]{0,19}", stop):
                    stop = int(stop)
                if not isinstance(path, str) or not (path.startswith('/') or re.match(r'^[A-Za-z]:[\\/]', path) or path.startswith('\\\\')) or any(ord(c) < 32 for c in path):
                    raise ValueError("dump path must be an absolute path on the VM host without control characters")
                if type(stop) is not int or not 0 < stop < (1 << 64):
                    raise ValueError("dump requires the exact current nonzero stopId")
                disclosure = args.get("disclosure")
                if disclosure not in (None, "diagnostic", "full"):
                    raise ValueError("dump disclosure must be diagnostic or full; launch policy can only be changed at startup")
                reply = self.command("dump wasm " + ((disclosure + " ") if disclosure else "") + str(stop) + " " + path)
                saved = re.fullmatch(r"wasm-dump saved stop=([1-9][0-9]{0,19}) disclosure=(diagnostic|full); current stop retained; inspect capture completeness metadata\n", reply)
                if not saved:
                    raise ValueError(reply.strip() or "dump was not saved")
                if int(saved[1]) != stop or (disclosure is not None and saved[2] != disclosure) or (
                        self.debug_permissions == "limited" and saved[2] != "diagnostic"):
                    raise ValueError("VM dump acknowledgement does not match the requested stop or permitted disclosure")
                self.respond(request, {"text": reply, "redacted": saved[2] == "diagnostic",
                                       "disclosure": saved[2]})
            elif command == "uwvm/snapshotHistory":
                if self.debug_permissions not in ("full", "read-only"):
                    raise ValueError("historical environments require full or read-only debugger permission")
                self.respond(request, read_snapshot_history(self.command, args))
            elif command == "uwvm/recordSnapshot":
                if self.debug_permissions != "full":
                    raise ValueError("recording execution requires full debugger permission")
                action = args.get("action")
                if action not in ("start", "save", "status", "mark"):
                    raise ValueError("record action must be start, save, mark or status")
                text = "dump record " + action
                if action != "status":
                    stop = unsigned_id(snapshot_binding_integer(args.get("stopId"), 64, "record stopId"), "record stopId")
                    text += " " + str(stop)
                if action == "save":
                    path = args.get("path")
                    if not isinstance(path, str) or not (path.startswith('/') or re.match(r'^[A-Za-z]:[\\/]', path) or path.startswith('\\\\')) or any(ord(c) < 32 for c in path):
                        raise ValueError("recording path must be absolute on the VM host without control characters")
                    text += " " + path
                reply = self.command(text)
                recorded = re.fullmatch(r"snapshot-record mode=([0-5]) instructions=([0-9]+) events=([0-9]+) cursor=([0-9]+) state-error=0 journal-error=([0-9]+) saved=([01])(?: retained=(1))?; (guest stopped|guest running|pause incomplete|guest exited|debug domain closed)\n", reply)
                if not recorded:
                    raise ValueError(reply.strip() or "VM did not acknowledge the recording operation")
                execution = {"guest stopped": "stopped", "guest running": "running", "pause incomplete": "stopping",
                             "guest exited": "exited", "debug domain closed": "closed"}[recorded[8]]
                pending_native = recorded[7] == "1"
                if pending_native and (action != "save" or recorded[1] != "1" or recorded[6] != "1"):
                    raise ValueError("invalid retained native recording acknowledgement")
                if action != "status" and (execution != "stopped" or recorded[5] != "0" or
                        (action in ("start", "mark") and (recorded[1] != "1" or recorded[6] != "0")) or
                        (action == "save" and (recorded[1] != ("1" if pending_native else "2") or recorded[6] != "1"))):
                    raise ValueError("recording acknowledgement does not match the request")
                self.respond(request, {"mode": int(recorded[1]), "instructions": recorded[2], "events": recorded[3],
                    "cursor": recorded[4], "stateError": int(recorded[5]), "saved": recorded[6] == "1",
                    "execution": execution, "retainedNativePending": pending_native, "text": reply})
            elif command == "uwvm/restoreSnapshot":
                # This changes execution. Snapshot bytes never supply launch
                # authority, descriptors, a stop ticket or a native address.
                if self.debug_permissions != "full":
                    raise ValueError("restoring execution requires full debugger permission")
                continuing = args.get("continue", False)
                if type(continuing) is not bool:
                    raise ValueError("continue must be a boolean")
                if continuing:
                    if set(args) != {"continue"}:
                        raise ValueError("continuing a restore takes no new archive or bindings")
                    text = "dump restore continue"
                else:
                    path, stop, environment = args.get("path"), args.get("stopId"), args.get("environment")
                    stop = unsigned_id(snapshot_binding_integer(stop, 64, "restore stopId"), "restore stopId")
                    if environment not in ("current", "recorded", "replay"):
                        raise ValueError("explicit current, recorded or replay environment selection is required")
                    if not isinstance(path, str) or not (path.startswith('/') or re.match(r'^[A-Za-z]:[\\/]', path) or path.startswith('\\\\')) or any(ord(c) < 32 for c in path):
                        raise ValueError("snapshot path must be absolute on the VM host without control characters")
                    bindings = args.get("bindings", [])
                    if not isinstance(bindings, list) or (environment in ("current", "replay") and bindings):
                        raise ValueError("only recorded environment restoration takes descriptor bindings")
                    encoded, seen = [], set()
                    for row in bindings:
                        if not isinstance(row, dict) or set(row) != {"module", "resource", "descriptor"}:
                            raise ValueError("each binding requires module, resource and descriptor")
                        module = snapshot_binding_integer(row["module"], 64, "binding module")
                        resource = snapshot_binding_integer(row["resource"], 32, "binding resource")
                        descriptor = snapshot_binding_integer(row["descriptor"], 31, "binding descriptor")
                        if (module, resource) in seen:
                            raise ValueError("duplicate snapshot resource binding")
                        seen.add((module, resource))
                        encoded.append(f"{module}:{resource}:{descriptor}")
                    text = f"dump replay {stop} " if environment == "replay" else f"dump restore {environment} {stop} "
                    if environment == "recorded": text += (",".join(encoded) or "-") + " "
                    text += path
                reply = self.command(text)
                pending = re.fullmatch(r"snapshot-restore pending phase=([0-9]+) detail=([0-9]+) preparation=([0-9]+) state-error=([0-9]+) applied=([01]) retained=0; use dump restore continue; guest execution remains closed\n", reply)
                if pending:
                    self.respond(request, {"pending": True, "applied": pending[5] == "1",
                        "phase": int(pending[1]), "detail": int(pending[2]), "preparation": int(pending[3]),
                        "stateError": int(pending[4])})
                    return
                restored = re.fullmatch(r"snapshot-restored stop=([1-9][0-9]{0,19}) epoch=([1-9][0-9]{0,19}) source=(ready|unavailable); guest paused; external effects are not rewound\n", reply)
                reattached = re.fullmatch(r"snapshot-reattached stop=([1-9][0-9]{0,19}) epoch=([1-9][0-9]{0,19}); original native operation retained; guest paused; no external operation repeated\n", reply)
                identity = restored or reattached
                if not identity:
                    raise ValueError("VM did not acknowledge a restored stopped world")
                snapshot = self._decode_status(self.command("status"))
                if (snapshot[0] != "stopped" or not snapshot[2] or
                        len({row["id"] for row in snapshot[2]}) != len(snapshot[2]) or any(
                        row.get("stop_id") != int(identity[1]) or row.get("generation") != int(identity[2]) or
                        not 0 < row["id"] < 1 << 64 or not 0 < row["generation"] < 1 << 64 or
                        any(not 0 <= row[key] < 1 << 64 for key in ("module", "function", "offset"))
                        for row in snapshot[2])):
                    self.invalidate_stop()
                    raise ValueError("restoration committed, but the new stop could not be authenticated")
                self._commit_status(snapshot, notify=False)
                self.sync_breakpoints()
                self.respond(request, {"pending": False, "applied": True, "stopId": identity[1],
                    "epoch": identity[2], "sourceAvailable": bool(restored and restored[3] == "ready"),
                    "retainedNativePending": bool(reattached), "externalEffectsRewound": False})
                self.event("invalidated", {"areas": ["all"]})
                self._commit_status(snapshot)
            elif command == "configurationDone":
                if self.configuration_complete:
                    self.respond(request);return
                self.configuration_complete = True
                if self.resume_on_entry and self.attach_entry_key is not None:
                    self.observe(self.command('status'), notify=False)
                    if self.state == 'stopped' and self.stop_key == self.attach_entry_key:
                        rows = self.sync_breakpoints()
                        here = any(point['enabled'] and point['kind'] == 'wasm' and any(
                            (int(point['module']), int(point['function']), int(point['offset'])) ==
                            (t['module'], t['function'], t['offset']) for t in self.threads) for point in rows)
                        if not here:
                            reply = self.command('continue');observed = self._decode_status(reply)
                            self.respond(request)
                            self.event('continued', {'allThreadsContinued': True})
                            self._commit_status(observed)
                            return
                        self.respond(request)
                        self.event('stopped', {'reason': 'entry', 'description': 'Entry instruction has a configured breakpoint',
                            'threadId': self.threads[0]['id'], 'allThreadsStopped': True})
                        return
                self.respond(request)
                self.observe(self.command('status'))
            elif command == "threads":
                if self.debug_permissions == "limited":
                    self.respond(request, {"threads": self.limited_threads()})
                    return
                self.observe(self.command("status"))
                rows = [{"id": t["id"], "name": f"Wasm thread {t['id']}"} for t in self.threads]
                if not rows and self.state == 'stopped' and self.stop_key and self.stop_key[0] == 'entry':
                    rows = [{"id": (1 << 31) - 1, "name": "Initial Wasm entry — Continue to start"}]
                self.respond(request, {"threads": rows})
            elif command == "pause":
                self.observe(self.command('status'), notify=False)
                if self.state == 'stopped':
                    # An explicit Pause may repair a client's stale running
                    # display. It never resumes an already stopped guest.
                    self.respond(request)
                    body = {'reason': 'pause', 'allThreadsStopped': True}
                    if self.threads: body['threadId'] = self.threads[0]['id']
                    self.event('stopped', body, force=True)
                    return
                reply = self.command("pause")
                observation = self._decode_status(reply)
                self.respond(request)
                self._commit_status(observation)
            elif command == "continue":
                if 'wasmReference' in args:
                    if not isinstance(args.get('ifStop'), str): raise ValueError('current Wasm view stop required')
                    self.current_wasm_document(unsigned_id(args['wasmReference'], 'Wasm document reference'),
                                               args['ifStop'], unsigned_id(args.get('threadId'), 'Wasm thread'))
                thread = args.get("threadId")
                if type(thread) is not int or not 0 <= thread < (1 << 64):
                    raise ValueError("explicit Wasm threadId required")
                if args.get("singleThread", False) is not False:
                    raise ValueError("single-thread continue is unavailable")
                self.observe(self.command('status'), notify=False)
                if self.state != "stopped":
                    raise ValueError("continue requires a stopped execution domain")
                if thread == (1 << 31) - 1 and not self.threads and self.stop_key and self.stop_key[0] == 'entry':
                    thread = 0
                if thread == 0:
                    if self.threads or args.get("singleThread", False) is not False or self.stop_key is None:
                        raise ValueError("global launch resume requires an identified empty stop")
                elif not any(entry["id"] == thread for entry in self.threads):
                    raise ValueError("selected participant is not in the observed stop")
                # Resume may succeed before a transport failure. Retire all
                # stopped references before sending this state-changing command.
                self.invalidate_stop()
                self.last_step_kind = None
                reply = self.command("continue")
                observation = self._decode_status(reply)
                self.respond(request, {"allThreadsContinued": True})
                self.event("continued", {"threadId": thread or (1 << 31) - 1, "allThreadsContinued": True})
                self._commit_status(observation)
            elif command in ("stepIn", "next", "stepOut"):
                thread = unsigned_id(args.get("threadId"), "Wasm threadId")
                self.observe(self.command('status'), notify=False)
                if not self.threads and self.state == 'stopped' and self.stop_key and self.stop_key[0] == 'entry':
                    raise ValueError("Initial Wasm entry: no instruction has executed. Use Continue (F5) to start the prepared VM; stepping requires a real instruction stop.")
                if self.state != 'stopped' or self.stop_key is None:
                    raise ValueError("stepping requires an identified stopped execution domain")
                if not any(entry["id"] == thread for entry in self.threads):
                    raise ValueError("selected participant is not in the observed stop")
                granularity = args.get("granularity", "statement")
                effective_level = self.step_level
                if 'wasmReference' in args:
                    if not isinstance(args.get('ifStop'), str): raise ValueError('current Wasm view stop required')
                    self.current_wasm_document(unsigned_id(args['wasmReference'], 'Wasm document reference'), args['ifStop'], thread)
                    effective_level = 'wasm'
                if self.step_level_locked:
                    if effective_level != self.step_level or (granularity == "line" and effective_level != "source") or (granularity == "instruction" and effective_level == "source"):
                        raise ValueError("Step level is locked; the requested granularity selects another level.")
                # Source is the default IDE level: ordinary next/stepOut must
                # reach the real source policy instead of failing statement mode.
                # An unavailable source scope is an explicit controller error;
                # never call a Wasm step and describe it as source success.
                if effective_level == "wasm":
                    if granularity not in ("statement", "instruction"):
                        raise ValueError("Wasm stepping requires statement or instruction granularity")
                    policy = "" if command == "stepIn" else " over" if command == "next" else " out"
                    native = f"step wasm {thread}{policy}"
                elif granularity == "line" or granularity == "statement" and effective_level == "source":
                    policy = "into" if command == "stepIn" else "over" if command == "next" else "out"
                    native = f"step source {thread} {policy}"
                elif (granularity == "instruction" or
                      granularity == "statement" and effective_level == "native") and command in ("stepIn", "next", "stepOut"):
                    # The controller admits NI only at its real top native trap.
                    # It alone proves Wasm owner/call continuation and owns cancel
                    # and ACK; no DAP PC, frame label or Wasm/source fallback does.
                    native = (f"step asm {thread}" if command == "stepIn" else
                              f"ni {thread}" if command == "next" else f"finish asm {thread}")
                else:
                    raise ValueError("this step kind has no equivalent at the selected level/granularity")
                # An execution request may move the guest before a reply is
                # lost/canceled or repeats a display stop. Retire all old value,
                # frame and code references BEFORE contacting the broker.
                self.invalidate_stop()
                self.last_step_kind = None
                reply = self.command(native)
                self.last_step_kind = native.split()[1] if native.startswith("step ") else "asm"
                # Decode before sending success or movement events. A rejected
                # snapshot gets exactly one failure response, never success
                # followed by a second response for the same request sequence.
                observation = self._decode_status(reply)
                self.respond(request)
                if reply.startswith(("native instruction ", "native finish ", "pause/step timed out;")):
                    # A bounded native/source/Wasm step may end at a real pause
                    # without completing its requested movement. Preserve the
                    # controller's diagnostic instead of silently discarding it.
                    self.event("output", {"category": "console", "output": reply.splitlines()[0] + "\n"})
                self._commit_status(observation)
            elif command in ("stepBack", "reverseContinue"):
                if self.threaded_profile:
                    raise ValueError("private thread histories replay by journal cursor via uwvm/threadReplay")
                thread = unsigned_id(args.get("threadId"), "Wasm threadId")
                self.observe(self.command("status"), notify=False)
                if not self.threads and self.state == "stopped" and self.stop_key and self.stop_key[0] == "entry":
                    raise ValueError("Initial Wasm entry: no instruction has executed yet.")
                if self.state != "stopped" or self.stop_key is None:
                    raise ValueError("reverse execution requires an identified stopped execution domain")
                target = next((entry for entry in self.threads if entry["id"] == thread), None)
                if target is None:
                    raise ValueError("selected participant is not in the observed stop")
                if any("native_pc" in row for row in self.threads):
                    raise ValueError("Native ASM trap active: finish to a Wasm safepoint or switch to Source/Wasm level before reverse stepping.")
                stop_id = target.get("stop_id")
                if not isinstance(stop_id, int) or stop_id <= 0:
                    raise ValueError("reverse execution requires a valid nonzero stopId")
                granularity = args.get("granularity", "statement")
                effective_level = self.step_level
                if "wasmReference" in args:
                    if not isinstance(args.get("ifStop"), str):
                        raise ValueError("current Wasm view stop required")
                    self.current_wasm_document(unsigned_id(args["wasmReference"], "Wasm document reference"), args["ifStop"], thread)
                    effective_level = "wasm"
                status_reply = self.command("dump record status")
                rec_match = re.match(r"snapshot-record mode=([0-5]) instructions=([0-9]+)", status_reply)
                if rec_match:
                    rec_mode, rec_insns = int(rec_match[1]), int(rec_match[2])
                    if rec_mode == 0:
                        raise ValueError("No active execution recording or replay: start recording first (UWVM: Start Execution Recording or 'dump record start').")
                    if rec_insns == 0:
                        self.respond(request)
                        self.event("output", {"category": "console", "output": "Already at recording origin (instruction 0).\n"})
                        self.event("stopped", {"reason": "step", "description": "At recording origin", "threadId": thread, "allThreadsStopped": True}, force=True)
                        return
                if command == "reverseContinue":
                    native = f"reverse-continue {thread} {stop_id}"
                else:
                    mode = "wasm" if (effective_level == "wasm" or granularity == "instruction") else "source"
                    native = f"step-back {mode} {thread} {stop_id}"
                self.invalidate_stop()
                self.last_step_kind = "wasm" if (command == "stepBack" and mode == "wasm") else "source"
                reply = self.command(native)
                observation = self._decode_status(reply)
                self._commit_status(observation, notify=False)
                self.sync_breakpoints()
                self.respond(request)
                self.event("invalidated", {"areas": ["all"]})
                self._commit_status(observation)
            elif command == "stackTrace":
                thread = unsigned_id(args.get("threadId"), "Wasm threadId")
                start, levels = args.get("startFrame", 0), args.get("levels", 0)
                if type(start) is not int or not 0 <= start < (1 << 64) or type(levels) is not int or not 0 <= levels < (1 << 64):
                    raise ValueError("valid stack frame page required")
                page_count = min(levels or 128, 128)
                if self.debug_permissions == "limited":
                    self.respond(request, self.limited_stack(thread, start, page_count))
                    return
                total_frames = None
                # A backtrace reply contains only the requested participant.
                # Refresh the complete stop first so it cannot replace the
                # multi-thread stop key or bind another participant's PC.
                changed = self.observe(self.command("status"), notify=False)
                current = [entry for entry in self.threads if entry["id"] == thread]
                if (thread == (1 << 31) - 1 and not self.threads and self.state == 'stopped' and
                        self.stop_key and self.stop_key[0] == 'entry'):
                    if self.entry_frame is None:
                        self.entry_frame = self.new_reference()
                        self.frames[self.entry_frame] = (thread, -4, 0, 0)
                    frames = [{"id": self.entry_frame, "name": "Initial Wasm entry — Continue to start",
                               "line": 0, "column": 0, "presentationHint": "label", "canRestart": False}]
                    self.respond(request, {"stackFrames": frames[start:start+page_count], "totalFrames": 1})
                    return
                if self.state != "stopped" or len(current) != 1:
                    raise ValueError("selected thread has no complete stopped location")
                if self.threaded_profile:
                    location = current[0]
                    identifier = self.stack_frame_reference("thread-replay", thread, 0, location["module"], location["function"], "physical")
                    self.frames[identifier] = (thread, -5, location["module"], location["function"])
                    frames = [{"id": identifier, "name": f"Wasm {location['module']}:{location['function']} @ 0x{location['offset']:x}",
                               "line": 0, "column": 0, "moduleId": str(location["module"]), "presentationHint": "label", "canRestart": False}]
                    self.respond(request, {"stackFrames": frames[start:start+page_count], "totalFrames": 1})
                    return
                trace = self.command(f"bt {thread}")
                state, reason, entries, _ = parse_status(trace)
                if state != "stopped" or len(entries) != 1 or entries[0] != current[0]:
                    raise ValueError("backtrace does not match the selected stopped thread")
                source = next((t.get("source") for t in entries if t["id"] == thread), None)
                frames = []
                location = entries[0]
                display_level = self.breakpoint_view_level or self.step_level
                language_rows = []
                native_reference = None
                if display_level == "wasm" and "native_pc" not in location and "stop_id" in location:
                    expected_key = self.stop_key
                    if self.disassembly_view_visible and start == 0:
                        # Qualify BEFORE minting frames (see the source path).
                        native_reference = self.qualify_native_code_reference(location)
                        if native_reference is None:
                            self.observe(self.command("status"), notify=False)
                        if self.state != "stopped" or self.stop_key != expected_key:
                            raise ValueError("stop changed during native code qualification")
                    try:
                        page = parse_source_frames(self.command(f"frames wasm {thread} {location['stop_id']} {start} {page_count}"),
                                                   thread, location["stop_id"], with_page=True, wasm=True)
                    except RuntimeError as error:
                        self.observe(self.command("status"), notify=False)
                        if self.state != "stopped" or self.stop_key != expected_key:
                            raise ValueError("Wasm frame stop changed during query")
                        # A diagnostic bt window cannot establish the size or
                        # typed ordinals of the complete activation chain.
                        raise ValueError("complete Wasm activation page unavailable: " + str(error)) from error
                    else:
                        if page["first"] != min(start, page["total"]) or len(page["rows"]) != min(page_count, page["total"] - page["first"]):
                            raise ValueError("Wasm frame page differs from requested window")
                        self.observe(self.command("status"), notify=False)
                        if self.state != "stopped" or self.stop_key != expected_key:
                            raise ValueError("Wasm frame stop changed during query")
                        for row in page["rows"]:
                            if row["ordinal"] == 0 and (row["module"], row["function"], row["runtime_epoch"]) != (location["module"], location["function"], location["generation"]):
                                raise ValueError("current Wasm activation differs from stopped location")
                            frame_id = self.stack_frame_reference("wasm", thread, row["ordinal"], row["module"], row["function"])
                            self.frames[frame_id] = (thread, row["ordinal"], row["module"], row["function"])
                            function_name = self.wasm_function_name(row['module'], row['function'])
                            self.frame_details[frame_id] = (expected_key, dict(row, name=function_name))
                            frame = {"id": frame_id, "name": function_name,
                                     "line": 0, "column": 0, "moduleId": str(row["module"]), "canRestart": False}
                            if row["ordinal"] == 0:
                                frame["instructionPointerReference"] = native_reference or f"wasm:{location['module']}:{location['function']}:{location['offset']}"
                                frame["source"] = self.wasm_document_source(frame_id, location)
                                frame["line"], frame["column"] = self.wasm_document_line(frame['source'], location['offset']), 1
                                # Extensions use this authenticated metadata
                                # when the position endpoint is missing a
                                # source projection.  It is display metadata
                                # only; the opaque JIT reference remains the
                                # sole native disassembly capability.
                                frame["uwvmSourceExact"] = self.source_statement_exact(location)
                                if self.wasm_source_session and location.get("source"):
                                    target = self.code_location("source", location)
                                    frame["uwvmSourceLocation"] = dict(path=target["source"]["path"], line=target["line"], column=target["column"])
                                frame["uwvmPosition"] = {
                                    "wasm": {"module": str(location["module"]),
                                             "function": str(location["function"]),
                                             "offset": str(location["offset"]), "exact": True},
                                    "source": {"exact": self.source_statement_exact(location)},
                                    "asm": {"provenance": "llvm-jit", "instructionReference": native_reference}
                                }
                            frames.append(frame)
                        self.respond(request, {"stackFrames": frames, "totalFrames": page["total"]})
                        if changed:
                            self.event("stopped", {"reason": reason, "threadId": thread, "allThreadsStopped": True})
                        return
                # Source line tables may deliberately mark an instruction line 0.
                # The authenticated activation/DIE page, not a display line,
                # establishes whether source variables belong to this real stop.
                if "native_pc" not in location and "stop_id" in location:
                    expected_key = self.stop_key
                    try:
                        frame_command = f"frames {thread} {location['stop_id']}" if start == 0 else f"frames {thread} {location['stop_id']} {start} {page_count}"
                        page = parse_source_frames(self.command(frame_command), thread, location["stop_id"], with_page=True)
                        if page["first"] != min(start, page["total"]):
                            raise ValueError("source frame page differs from requested window")
                        # Reobserve the whole participant cohort after copying a
                        # source page, before publishing any opaque frame IDs.
                        self.observe(self.command("status"), notify=False)
                        if self.state != "stopped" or self.stop_key != expected_key:
                            raise ValueError("source frame stop changed during query")
                        language_rows, total_frames = page["rows"][:page_count], page["total"]
                    except RuntimeError:
                        # Metadata failure leaves Wasm backtrace labels usable;
                        # reobserve the COMPLETE real stop after command() retired
                        # its opaque references. No source variable IDs survive.
                        self.observe(self.command("status"), notify=False)
                        if self.state != "stopped" or self.stop_key != expected_key:
                            raise ValueError("source frame stop changed while metadata was unavailable")
                    if display_level == "native" or self.disassembly_view_visible and start == 0:
                        # Qualify optional native code BEFORE minting display
                        # frames. A terminal helper has no owned native landing;
                        # its refusal must not erase an otherwise authentic Wasm
                        # backtrace midway through constructing the response.
                        native_reference = self.qualify_native_code_reference(location)
                        if native_reference is None:
                            self.observe(self.command("status"), notify=False)
                        if self.state != "stopped" or self.stop_key != expected_key:
                            raise ValueError("stop changed during native code qualification")
                    for row in language_rows:
                        if row["current"] and row["kind"] != "caller" and (row["module"], row["function"], row["runtime_epoch"]) != (location["module"], location["function"], location["generation"]):
                            raise ValueError("current inline/physical frame differs from actual source activation")
                        frame_id = self.stack_frame_reference("source", thread, row["ordinal"], row["module"], row["function"], row["kind"])
                        index = 0 if row["kind"] == "physical" else -2 if row["kind"] == "inline" else -3
                        self.frames[frame_id] = (thread, index, row["module"], row["function"])
                        self.source_frame_ordinals[frame_id] = (expected_key, row)
                        if row["current"]:
                            self.source_frames.add(frame_id)
                        if row["kind"] == "inline":
                            self.inline_frames.add(frame_id)
                        frame = {"id": frame_id, "name": row["name"] or "<anonymous>", "line": 0, "column": 0,
                                 "moduleId": str(row["module"]), "canRestart": False}
                        if row["ordinal"] == 0 and source:
                            frame["source"] = {"name": Path(source["path"]).name, "path": map_source_path(source["path"], self.source_map)}
                            frame["line"], frame["column"] = source["line"], source["column"]
                            frame["uwvmSourceExact"] = self.source_statement_exact(location)
                            frame["uwvmPosition"] = {
                                "wasm": {"module": str(location["module"]),
                                         "function": str(location["function"]),
                                         "offset": str(location["offset"]), "exact": True},
                                "source": {"exact": self.source_statement_exact(location)},
                                "asm": {"provenance": "llvm-jit", "instructionReference": native_reference}
                            }
                        elif row["kind"] == "caller":
                            availability = "saved caller values" if row["current"] else "caller values unavailable"
                            frame["name"] += " · caller"
                            self.frame_details[frame_id] = (expected_key, dict(row, availability=availability))
                            frame["presentationHint"] = "label"
                        if (row["kind"] == "physical" or
                                display_level == "native" and row["kind"] == "inline" and row["current"]):
                            # The actual current physical Code PC is shared by
                            # its inline scopes; no older caller PC is invented.
                            frame["instructionPointerReference"] = (
                                f"wasm:{location['module']}:{location['function']}:{location['offset']}")
                            if native_reference is not None and (display_level == "native" or row["kind"] == "physical"):
                                frame["instructionPointerReference"] = native_reference
                        frames.append(frame)
                inline_labels = parse_inline_labels(trace, thread)
                if "native_pc" in location and inline_labels:
                    raise ValueError("native stop cannot retain inline source metadata")
                if total_frames is None and not language_rows and "native_pc" not in location and "stop_id" in location:
                    for label in inline_labels:
                        frame_id = self.stack_frame_reference("inline-label", thread, label)
                        self.frames[frame_id] = (thread, -2, location["module"], location["function"])
                        self.inline_frames.add(frame_id)
                        # Metadata labels show the real current physical frame's
                        # inner-to-outer inline chain. A call-site is not a caller
                        # Wasm PC/current line. Labels have no source read, local,
                        # expression, memory, instruction or restart capability.
                        frames.append({"id": frame_id, "name": "Inlined " + label,
                                       "line": 0, "column": 0, "presentationHint": "label",
                                       "moduleId": str(location["module"]), "canRestart": False})
                if "native_pc" in location:
                    if any(FRAME_RE.match(line) for line in trace.splitlines()):
                        raise ValueError("native stop cannot reuse a Wasm caller-frame snapshot")
                    function_name = self.wasm_function_name(location['module'], location['function'])
                    frame_id = self.stack_frame_reference("native", thread, location["module"], location["function"])
                    self.frames[frame_id] = (thread, -1, location["module"], location["function"])
                    self.native_frames.add(frame_id)
                    # This is one authenticated instruction-position label, not
                    # a reconstructed caller stack. The original Wasm offset,
                    # DWARF source and locals were invalidated by the native step.
                    # The opaque ID never accepts an address/offset. Only a fresh
                    # complete identified stop may request the bounded runtime
                    # code-copy command; no readMemory/write/breakpoint authority.
                    frames.append({"id": frame_id,
                                   "name": function_name+" · asm",
                                   "line": 1, "column": 1, "presentationHint": "normal",
                                   "source": {"name": f"module-{location['module']}-func-{location['function']}-stop-{location['stop_id']}.asm",
                                              "sourceReference": frame_id, "origin": "Current owned LLVM JIT instruction"},
                                   "moduleId": str(location["module"]), "canRestart": False,
                                   "instructionPointerReference": f"uwvm-native-stop:{frame_id}"})
                    if self.wasm_source_session:
                        # VS Code already has a native Disassembly editor.
                        # An additional .asm source opens a competing editor on
                        # every stop and steals subsequent S/W navigation.
                        frames[-1].pop('source', None)
                        frames[-1]['line'], frames[-1]['column'] = 0, 0
                    # Navigation follows the selected display level. The frame
                    # remains a native capability: source/Wasm metadata does
                    # not turn its scopes into cooperative values.
                    if display_level == 'source' and location.get('native_source'):
                        target = self.code_location('source', location)
                        frames[-1].update(source=target['source'], line=target['line'], column=target['column'],
                                          uwvmSourceExact=target['exact'])
                    elif display_level == 'wasm' and location.get('native_wasm'):
                        target = self.code_location('wasm', location)
                        frames[-1].update(source=target['source'], line=target['line'], column=1)
                    if self.wasm_source_session and location.get('native_wasm') and location.get('native_source'):
                        target = self.code_location('source', location)
                        frames[-1].update(uwvmSourceExact=target['exact'],
                                          uwvmSourceLocation=dict(path=target['source']['path'], line=target['line'], column=target['column']))
                    if self.wasm_source_session:
                        for cline in trace.splitlines():
                            pm = re.search(
                                r"physical Wasm caller module=(\d+) function=(\d+).*?\((?:authenticated frame (\d+)|one authenticated frame)\)",
                                cline,
                            )
                            if pm:
                                c_mod, c_fn = int(pm.group(1)), int(pm.group(2))
                                c_idx = int(pm.group(3)) if pm.group(3) else 1
                                c_name = self.wasm_function_name(c_mod, c_fn)
                                c_fid = self.stack_frame_reference("native-caller", thread, c_idx, c_mod, c_fn)
                                self.frames[c_fid] = (thread, -4, c_mod, c_fn)
                                frames.append({
                                    "id": c_fid,
                                    "name": f"{c_name} · caller",
                                    "line": 0,
                                    "column": 0,
                                    "presentationHint": "subtle",
                                    "moduleId": str(c_mod),
                                    "canRestart": False,
                                })
                for line in (() if total_frames is not None else trace.splitlines()):
                    match = FRAME_RE.match(line)
                    if not match:
                        continue
                    index, module, function = map(int, match.groups())
                    function_name = self.wasm_function_name(module, function)
                    frame_id = self.stack_frame_reference("trace", thread, index, module, function)
                    self.frames[frame_id] = (thread, index, module, function)
                    frame = {"id": frame_id, "name": function_name, "line": 1, "column": 1}
                    if index == 0:
                        location = next((t for t in entries if t["id"] == thread), None)
                        if location is not None:
                            frame["instructionPointerReference"] = (
                                f"wasm:{module}:{function}:{location['offset']}")
                    if index == 0 and source:
                        if "stop_id" in location:
                            self.source_frames.add(frame_id)
                        frame["source"] = {"name": Path(source["path"]).name, "path": map_source_path(source["path"], self.source_map)}
                        frame["line"], frame["column"] = source["line"], source["column"]
                        frame["uwvmSourceExact"] = self.source_statement_exact(location)
                    else:
                        frame["source"] = self.wasm_document_source(frame_id, location) if index == 0 else {"name": f"wasm module {module}"}
                        if index == 0:
                            # The generation-stable document retains the whole
                            # function; resolve the exact current instruction.
                            frame["line"], frame["column"] = self.wasm_document_line(frame['source'], location['offset']), 1
                    if index == 0 and native_reference is not None:
                        frame["instructionPointerReference"] = native_reference
                    frames.append(frame)
                if display_level == "wasm" and "native_pc" not in location:
                    for frame in frames:
                        if self.frames[frame["id"]][1] == 0:
                            if self.wasm_source_session and frame.get("source", {}).get("path") and "uwvmSourceExact" in frame:
                                frame["uwvmSourceLocation"] = dict(path=frame["source"]["path"], line=frame["line"], column=frame["column"])
                            frame["source"] = self.wasm_document_source(frame["id"], location)
                            frame["line"], frame["column"] = self.wasm_document_line(frame['source'], location['offset']), 1
                # A failed/private query cannot leave labels whose stop retired
                # while this stack display was being assembled.
                if self.state != "stopped" or any(frame["id"] not in self.frames for frame in frames):
                    raise ValueError("stop changed or native owner qualification was unavailable during stack display")
                if total_frames is None:
                    total_frames = len(frames)
                    frames = frames[start:start + page_count]
                self.respond(request, {"stackFrames": frames, "totalFrames": total_frames})
                if changed:
                    self.event("stopped", {"reason": reason, "threadId": thread,
                                           "allThreadsStopped": True})
            elif command == "disassemble":
                reference = args.get("memoryReference")
                count = args.get("instructionCount")
                if (not isinstance(reference, str) or type(count) is not int or not 1 <= count <= 512
                        or type(args.get("offset", 0)) is not int or not -(1 << 63) <= args.get("offset", 0) < 1 << 63
                        or type(args.get("instructionOffset", 0)) is not int or not -(1 << 63) <= args.get("instructionOffset", 0) < 1 << 63
                        or type(args.get("resolveSymbols", False)) is not bool):
                    raise ValueError("native disassembly requires a current opaque reference, count 1..512 and signed 64-bit offsets")
                if reference.startswith("wasm:"):
                    if not self.disassembly_view_visible:
                        # The IDE opened its Disassembly view at a Wasm/source
                        # stop: publish the owned JIT reference for the top frame.
                        self.disassembly_view_visible = True
                        if self.supports_invalidated_event:
                            self.event("invalidated", {"areas": ["stacks"]})
                    raise ValueError("Use the Wasm instruction document; Disassembly accepts only owned native JIT code")
                # Preserve the original r2 zero-offset <=32 native-stop wire
                # subset. IDE symbols, offsets, bigger windows and cooperative
                # code references always use the new exact-owner range query.
                if (reference.startswith(("uwvm-native-code:", "uwvm-native-stop:")) or count > 32 or args.get("offset", 0) != 0 or
                        args.get("instructionOffset", 0) != 0 or args.get("resolveSymbols", False)):
                    self.disassemble_owned_range(request, args, reference, count)
                    return
                if (not isinstance(reference, str) or not re.fullmatch(r"uwvm-native-stop:[1-9][0-9]{0,9}", reference)
                        or type(count) is not int or not 1 <= count <= 32
                        or any(type(args.get(name, 0)) is not int or args.get(name, 0) != 0
                               for name in ("offset", "instructionOffset"))
                        or type(args.get("resolveSymbols", False)) is not bool or args.get("resolveSymbols", False)):
                    raise ValueError("native disassembly requires a current opaque stop reference, count 1..32 and zero offsets; symbol resolution unavailable")
                frame_id = int(reference.split(":", 1)[1])
                frame = self.frames.get(frame_id)
                expected_key = self.stop_key
                if (frame is None or frame_id not in self.native_frames or frame[1] != -1 or expected_key is None):
                    raise ValueError("stale or nonnative instruction reference")
                thread = frame[0]
                cached = [entry for entry in self.threads if entry["id"] == thread]
                if len(cached) != 1 or "stop_id" not in cached[0] or "native_pc" not in cached[0]:
                    raise ValueError("legacy native display label has no identified read request")
                self.observe(self.command("status"))
                current = [entry for entry in self.threads if entry["id"] == thread]
                if (self.state != "stopped" or self.stop_key != expected_key or frame_id not in self.native_frames
                        or len(current) != 1 or "native_pc" not in current[0] or "stop_id" not in current[0]):
                    raise ValueError("native instruction reference belongs to a retired or unidentified stop")
                trace = self.command(f"bt {thread}")
                state, _, entries, _ = parse_status(trace)
                if (state != "stopped" or entries != current or any(FRAME_RE.match(line) for line in trace.splitlines())):
                    raise ValueError("native backtrace does not match the actual stopped instruction")
                location = current[0]
                text = self.command(f"disassemble {thread} {location['stop_id']} {count}")
                instructions = parse_native_disassembly(text, location, count)
                # Another authorized host could resume invisibly. Refresh after
                # the copy as well; an identical PC with a new stop ID is stale.
                self.observe(self.command("status"))
                if self.state != "stopped" or self.stop_key != expected_key or frame_id not in self.native_frames:
                    raise ValueError("native stop changed during disassembly")
                self.respond(request, {"instructions": instructions})
            elif command == "scopes":
                if self.debug_permissions == "limited":
                    self.observe(self.command("status"), notify=False)
                    frame = self.frames.get(args.get("frameId"))
                    if self.state != "stopped" or frame is None or len(frame) != 2 or frame[1] != self.stop_key:
                        raise ValueError("limited diagnostic frame retired")
                    self.respond(request, {"scopes": []})
                    self.event("output", {"category": "console", "output": "Limited debugger permission: numeric crash coordinates only; memory, registers, source and policy inspection are denied.\n"})
                    return
                frame = self.current_frame(unsigned_id(args.get("frameId"), "frameId"))
                scopes = []
                if frame[1] in (-4, -5):
                    self.respond(request, {"scopes": []})
                    return
                if args["frameId"] in self.native_frames:
                    if self.state != "stopped" or self.stop_key is None or frame[1] != -1:
                        raise ValueError("native frame belongs to a retired stop")
                    identified = [row for row in self.threads if row["id"] == frame[0] and "stop_id" in row and "native_pc" in row]
                    if len(identified) == 1:
                        reference = self.new_reference()
                        self.native_register_scopes[reference] = (self.stop_key, args["frameId"])
                        scopes.append({"name": "Registers", "presentationHint": "registers",
                                       "variablesReference": reference, "expensive": False})
                        if self.wasm_source_session:
                            snap = self.query_boundary_snapshot_dict(identified[0])
                            if snap.get("available"):
                                snap_fields = {"Safepoint Wasm Offset": f"@{snap.get('wasmOffset', '0')}"}
                                if snap.get("sourceLocals"):
                                    snap_fields["Source variables"] = {
                                        f"{item['name']} ({item['type']})": item["value"]
                                        for item in snap["sourceLocals"]
                                    }
                                if snap.get("wasmLocals"):
                                    snap_fields["Wasm locals"] = list(snap["wasmLocals"])
                                if snap.get("wasmOperands"):
                                    snap_fields["Wasm operand stack"] = list(snap["wasmOperands"])
                                snap_ref = self.structured_reference(snap_fields, self.stop_key)
                                scopes.append({
                                    "name": f"Safepoint Snapshot (@{snap.get('wasmOffset', '0')}, read-only)",
                                    "variablesReference": snap_ref,
                                    "expensive": False,
                                })
                language_frame = self.source_frame_ordinals.get(args["frameId"])
                if language_frame is not None:
                    expected_key, row = language_frame
                    if self.state != "stopped" or self.stop_key != expected_key:
                        raise ValueError("selected source frame belongs to a retired stop")
                    reference = self.new_reference()
                    self.scopes[reference] = frame[0]
                    self.source_scope_stops[reference] = (expected_key, row)
                    self.source_scope_frames[reference] = args["frameId"]
                    scopes.append({"name": "Source variables" if row["current"] else "Caller variables unavailable",
                                   "variablesReference": reference, "expensive": self.mutation_stop_key == self.stop_key})
                if (frame[1] >= 0 and self.stop_key is not None and not any(t.get('native_pc') for t in self.threads)):
                    inventory = self.wasm_metadata(frame[2])
                    for title, selected in (("Wasm locals", "locals"), ("Wasm operand stack", "operands"),
                                            ("Wasm globals", "globals"), ("Wasm control stack", "controls"),
                                            ("Wasm saved parameters", "saved"), ("Wasm exception handlers", "handlers")):
                        if selected == 'globals' and inventory['globals'] == 0: continue
                        reference = self.new_reference()
                        self.scopes[reference] = frame[0]
                        selection = (frame[0], frame[2], 0 if selected == 'globals' else frame[1], selected, 0)
                        self.wasm_scope_stops[reference] = (self.stop_key, selection)
                        description = self.wasm_scope_description(self.stop_key, selection)
                        # On an in-place edit the client restores its existing
                        # expansion state. Do not invite it to reopen the first
                        # scope unconditionally and push the edited operand out
                        # of view. These refreshed snapshots are still lazy.
                        scope = dict(name=title, variablesReference=reference,
                            expensive=selected not in ('locals', 'operands') or self.mutation_stop_key == self.stop_key)
                        if 'unavailable' not in description and description['total'] < 1 << 31:
                            scope.update(indexedVariables=description['total'], namedVariables=(
                                1 if selected == 'operands' and self.stop_key[0] == 'exception' else 0))
                        scopes.append(scope)
                    if inventory['tables']:
                        reference = self.new_reference()
                        self.wasm_table_groups[reference] = (self.stop_key, frame[0], frame[2])
                        scope = dict(name='Wasm tables', variablesReference=reference, expensive=True)
                        if inventory['tables'] < 1 << 31: scope.update(indexedVariables=inventory['tables'], namedVariables=0)
                        scopes.append(scope)
                details = self.frame_details.get(args['frameId']) or self.source_frame_ordinals.get(args['frameId'])
                fields = dict(details[1]) if details is not None else dict(thread=frame[0], module=frame[2], function=frame[3])
                if frame[1] == 0:
                    locations = [t for t in self.threads if t['id'] == frame[0]]
                    if len(locations) == 1: fields['Current instruction'] = dict(offset=hex(locations[0]['offset']), stopId=locations[0].get('stop_id'))
                reference = self.structured_reference(fields, self.stop_key)
                scopes.append(dict(name='Frame details', variablesReference=reference, expensive=True))
                self.respond(request, {"scopes": scopes})
            elif command == "uwvm/signedUpdate":
                if self.update_socket_dir is None:
                    raise ValueError("no independent update authority was provisioned; debugger permission cannot grant it")
                if set(args) != {"framePath"} or type(args["framePath"]) is not str or not Path(args["framePath"]).is_absolute():
                    raise ValueError("one absolute host framePath is required")
                if self.pending_update is not None:
                    raise ValueError("an independent update request is already pending; no request was submitted")
                from signed_update import read_frame
                self.begin_update_request(request, read_frame(args["framePath"]))
            elif command == "uwvm/memoryTags":
                self.respond(request,self.read_memory_tags(args))
            elif command == "uwvm/hostTrace":
                self.respond(request, self.query_host_trace(args))
            elif command == "uwvm/hostTraceBytes":
                self.respond(request, self.query_host_trace(args, byte_page=True))
            elif command == "uwvm/exportHostTrace":
                self.respond(request, self.export_host_trace(args))
            elif command == "uwvm/wasithreadState":
                self.respond(request, self.query_wasithread_state(args))
            elif command == "uwvm/sceneState":
                self.respond(request, self.query_scene_state(args))
            elif command == "uwvm/rosState":
                self.respond(request, self.query_ros_state(args))
            elif command == "uwvm/wasip1Edit":
                edited = self.edit_wasip1_state(args)
                self.respond(request, edited)
                if edited["applied"] and self.supports_invalidated_event:
                    self.event("invalidated", {"areas": ["stacks", "variables"]})
            elif command == "uwvm/wasip1Policy":
                self.respond(request, self.query_wasip1_state("policy", args.get("moduleId", self.module_id),
                    args.get("start", 0), args.get("count", 64)))
            elif command == "uwvm/wasip1State":
                self.respond(request, self.query_wasip1_state(args.get("selection"), args.get("moduleId", self.module_id),
                    args.get("start", 0), args.get("count", 64)))
            elif command == "uwvm/wasmState":
                thread = unsigned_id(args.get("threadId"), "Wasm state thread")
                selected = args.get("selection")
                if selected not in (*_WASM_VALUE_SELECTIONS, *_WASM_LAYOUT_SELECTIONS):
                    raise ValueError("unknown bounded Wasm state selection")
                expected_key, copied = self.query_wasm_state(thread, args.get("moduleId", self.module_id),
                    args.get("frame", 0), selected, args.get("start", 0), args.get("count", 64),
                    args.get("index", 0) if selected in ("control-params", "control-results", "handler-params") else args.get("table", 0))
                variables = self.wasm_variables(copied["rows"], copied["objects"], expected_key,
                    (thread, copied.get("module", args.get("moduleId", self.module_id)), 0 if selected in ("globals", "table") else args.get("frame", 0), selected, args.get("table", 0)))
                self.respond(request, {"variables": variables, "total": copied["total"], "truncated": copied["truncated"],
                    "unavailable": copied.get("unavailable"), "moduleId": copied.get("module"), "runtimeEpoch": copied.get("epoch"),
                    "snapshotNote": copied.get("snapshotNote")})
            elif command == "uwvm/wasmMembers":
                thread = unsigned_id(args.get("threadId"), "Wasm member thread")
                module, frame = args.get("moduleId", self.module_id), args.get("frame", 0)
                selected, table, root = args.get("selection"), args.get("table", 0), args.get("root")
                path, first, count = args.get("path", []), args.get("start", 0), args.get("count", 64)
                expected_key, copied = self.query_wasm_members(thread, module, frame, selected, table, root, path, first, count)
                if "unavailable" in copied:
                    self.respond(request, {"variables": [], "unavailable": copied["unavailable"]})
                else:
                    target = copied["objects"][copied["selected_object"] - 1]
                    variables = self.wasm_variables(target["members"], copied["objects"], expected_key,
                        (thread, copied["module"], frame, selected, table), (root, tuple(path)))
                    self.respond(request, {"variables": variables, "total": target["total"], "first": target["first"],
                        "next": target["next"], "more": target["more"], "moduleId": copied["module"], "runtimeEpoch": copied["epoch"]})
            elif command == "setVariable":
                reference = args.get("variablesReference")
                setter = (self.set_gc_member_variable if type(reference) is int and reference in self.wasm_object_views
                          else self.set_numeric_variable)
                display_level = self.breakpoint_view_level
                before = tuple((row["id"], row["module"], row["function"], row["offset"], row["generation"])
                               for row in self.threads)
                edited = setter(args)
                after = tuple((row["id"], row["module"], row["function"], row["offset"], row["generation"])
                              for row in self.threads)
                if self.state == "stopped" and self.stop_key is not None and before == after:
                    self.breakpoint_view_level = display_level
                    self.mutation_stop_key = self.stop_key
                self.respond(request, edited)
                # The mutation retired every value/frame capability and minted
                # a new stop. Publish it exactly like a step, preserving the
                # client's thread/tree identity. Invalidating "stacks" makes
                # VS Code delete all threads and discard expanded variables.
                # Do not set preserveFocusHint: that keeps VS Code's old
                # focused frame/scopes after their capabilities were retired.
                # The extension restores a visible inspector after the client
                # has selected the newly authenticated frame.
                if self.state == "stopped" and self.stop_key is not None and self.threads:
                    self.event("stopped", {"reason": "pause", "threadId": self.threads[0]["id"],
                        "allThreadsStopped": True, "uwvmStateMutation": True,
                        "description": "Variable updated; execution has not advanced"})
            elif command == "dataBreakpointInfo":
                self.respond(request, self.data_breakpoint_info(args))
            elif command == "setDataBreakpoints":
                self.respond(request, self.set_data_breakpoints(args))
            elif command == "variables":
                reference = unsigned_id(args.get("variablesReference"), "variablesReference")
                start, count = args.get('start', 0), args.get('count', 0)
                if type(start) is not int or type(count) is not int or not 0 <= start < 1 << 64 or not 0 <= count < 1 << 64:
                    raise ValueError('valid variable page indices required')
                if reference in self.structured_views:
                    self.respond(request, {'variables': self.structured_variables(reference, start, count)})
                    return
                if reference in self.wasm_table_groups:
                    self.respond(request, {'variables': self.wasm_table_variables(reference, start, count)})
                    return
                if reference in self.host_trace_views:
                    self.respond(request, {"variables": self.host_trace_variables(reference, args)})
                    return
                if reference in self.ros_scope_stops:
                    expected_key, selected = self.ros_scope_stops[reference]
                    first, count = args.get("start", 0), args.get("count", 0)
                    maximum = 4 if selected == "policy" else 8
                    if (type(first) is not int or type(count) is not int or not 0 <= first <= ((1 << 64)-1 if selected == "policy" else 4096)
                            or not 0 <= count <= maximum or args.get("filter") not in (None, "named", "indexed")):
                        raise ValueError("ROS scopes require bounded explicit metadata pages")
                    copied = self.query_ros_state({"selection": selected, "start": first, "count": count or maximum}, expected_stop=expected_key)
                    if self.stop_key != expected_key or reference not in self.ros_scope_stops:
                        raise ValueError("ROS scope retired during the metadata copy")
                    values = [{"name": str(first+index), "value": str(len(row))+" fields",
                               "type": "ROS metadata", "variablesReference": self.structured_reference(row, expected_key)}
                              for index, row in enumerate(copied["rows"])]
                    # Empty default-deny tables remain visibly empty. Clients
                    # needing the total/next cursor use the structured request;
                    # no synthetic queue/capability row is added to this scope.
                    self.respond(request, {"variables": values})
                    return
                if reference in self.wasip1_scope_stops:
                    expected_key, module, selected = self.wasip1_scope_stops[reference]
                    start, count = args.get("start", 0), args.get("count", 0)
                    if (type(start) is not int or type(count) is not int or not 0 <= start < 1 << 64 or not 0 <= count <= 1024
                            or args.get("filter") not in (None, "named", "indexed")):
                        raise ValueError("bounded dense-index WASIp1 scope pagination required")
                    self.observe(self.command("status"), notify=False)
                    if (self.state != "stopped" or self.stop_key != expected_key or reference not in self.wasip1_scope_stops
                            or any(t.get("native_pc") for t in self.threads)):
                        raise ValueError("WASIp1 scope belongs to a retired or native stop")
                    if args.get("filter") == "named":
                        self.respond(request, {"variables": []}); return
                    values = self.paged_wasip1_scope(expected_key, module, selected, start, count)
                    if self.stop_key != expected_key or reference not in self.wasip1_scope_stops:
                        raise ValueError("WASIp1 scope retired during pagination")
                    self.respond(request, {"variables": values})
                    return
                if reference in self.native_register_scopes:
                    expected_key, frame_id = self.native_register_scopes[reference]
                    if self.stop_key != expected_key or args.get("filter") not in (None, "named", "indexed"):
                        raise ValueError("retired or invalid native register scope")
                    start, count = args.get("start", 0), args.get("count", 0)
                    if type(start) is not int or type(count) is not int or not 0 <= start < 1 << 64 or not 0 <= count <= 64:
                        raise ValueError("bounded native register page required")
                    _, values = self.query_native_registers(frame_id)
                    if reference not in self.native_register_scopes or self.stop_key != expected_key:
                        raise ValueError("native register scope retired during copy")
                    # Omitted/zero count means all remaining named registers.
                    # The parser already enforces the finite architecture layout
                    # and bounded packet. AArch64 has 66 entries: a 64-entry
                    # default silently hid V30/V31 from ordinary DAP clients.
                    page = values[start:] if count == 0 else values[start:start + count]
                    self.respond(request, {"variables": [] if args.get("filter") == "indexed" else page})
                    return
                if reference in self.wasm_object_views:
                    expected_key, obj, anchor = self.wasm_object_views[reference]
                    start, count = args.get("start", 0), args.get("count", 0)
                    if (type(start) is not int or type(count) is not int or not 0 <= start < 1 << 64 or not 0 <= count <= 1024
                            or args.get("filter") not in (None, "named", "indexed")):
                        raise ValueError("bounded original-index GC member pagination required")
                    self.observe(self.command("status"), notify=False)
                    if self.state != "stopped" or self.stop_key != expected_key or reference not in self.wasm_object_views:
                        raise ValueError("Wasm object display belongs to a retired stop")
                    if args.get("filter") == "named":
                        self.respond(request, {"variables": []}); return
                    values = self.paged_wasm_members(expected_key, obj, anchor, start, count)
                    if self.stop_key != expected_key or reference not in self.wasm_object_views:
                        raise ValueError("Wasm member display retired during pagination")
                    self.respond(request, {"variables": values})
                    return
                if reference in self.wasm_scope_stops:
                    expected_key, selection = self.wasm_scope_stops[reference]
                    start, count = args.get("start", 0), args.get("count", 0)
                    if (type(start) is not int or type(count) is not int or not 0 <= start < 1 << 64 or not 0 <= count <= 1024
                            or args.get("filter") not in (None, "named", "indexed")):
                        raise ValueError("bounded original-index Wasm scope pagination required")
                    self.observe(self.command("status"), notify=False)
                    if self.state != "stopped" or self.stop_key != expected_key or reference not in self.wasm_scope_stops:
                        raise ValueError("Wasm value scope belongs to a retired stop")
                    if args.get("filter") == "named":
                        values = self.wasm_operand_notice(expected_key, selection)
                        self.respond(request, {"variables": values[start:] if count == 0 else values[start:start+count]}); return
                    values = self.paged_wasm_scope(expected_key, selection, start, count, include_notice=args.get('filter') != 'indexed')
                    if self.stop_key != expected_key or reference not in self.wasm_scope_stops:
                        raise ValueError("Wasm value scope retired during pagination")
                    self.respond(request, {"variables": values})
                    return
                if reference in self.source_pointer_views:
                    start, count = args.get("start", 0), args.get("count", 0)
                    if (type(start) is not int or type(count) is not int or not 0 <= start <= 1024
                            or not 0 <= count <= 1024 or args.get("filter") not in (None, "named", "indexed")):
                        raise ValueError("bounded source-pointer pagination required")
                    self.source_pointer_members(reference)
                if reference in self.source_object_views:
                    expected_key, frame_id, copied = self.source_object_views[reference]
                    start, count = args.get('start', 0), args.get('count', 0)
                    selected = args.get('filter')
                    if (type(start) is not int or type(count) is not int or not 0 <= start <= 1024
                            or not 0 <= count <= 1024 or selected not in (None, 'named', 'indexed')):
                        raise ValueError("bounded copied source-object pagination required")
                    self.observe(self.command('status'), notify=False)
                    if (self.state != 'stopped' or self.stop_key != expected_key
                            or reference not in self.source_object_views or frame_id not in self.source_frame_ordinals):
                        raise ValueError("source object view belongs to a retired source frame")
                    values = [dict(value) for value, indexed in copied
                              if selected is None or indexed == (selected == 'indexed')]
                    values = values[start:] if count == 0 else values[start:start + count]
                    self.observe(self.command('status'), notify=False)
                    if (self.state != 'stopped' or self.stop_key != expected_key
                            or reference not in self.source_object_views or frame_id not in self.source_frame_ordinals):
                        raise ValueError("source object view retired during pagination")
                    self.respond(request, {'variables': values})
                    return
                thread = self.scopes.get(reference)
                if thread is None:
                    raise ValueError("stale or unknown scope")
                if reference in self.source_scope_stops:
                    start, count = args.get("start", 0), args.get("count", 0)
                    if (type(start) is not int or type(count) is not int or not 0 <= start <= 1024 or not 0 <= count <= 1024
                            or args.get("filter") not in (None, "named", "indexed")):
                        raise ValueError("bounded source-variable pagination required")
                    source_scope = self.source_scope_stops[reference]
                    selected_row = source_scope[1] if isinstance(source_scope, tuple) and len(source_scope) == 2 and isinstance(source_scope[1], dict) else None
                    expected_key = source_scope[0] if selected_row is not None else source_scope
                    # A genuine complete stop must still match, even if a loop
                    # revisited exactly the same PC and function generation.
                    self.observe(self.command("status"))
                    current = [entry for entry in self.threads if entry["id"] == thread]
                    if (self.state != "stopped" or self.stop_key != expected_key or reference not in self.source_scope_stops
                            or len(current) != 1 or "native_pc" in current[0] or "stop_id" not in current[0]):
                        raise ValueError("source scope belongs to a retired stop")
                    if selected_row is not None and not selected_row["current"]:
                        self.respond(request, {"variables": [{"name": "<unavailable>", "value": "caller PC and locals were not captured",
                            "type": "unavailable", "variablesReference": 0, "presentationHint": {"attributes": ["readOnly"]}}]})
                        return
                    spelling = f"locals source {thread}" if selected_row is None else f"locals source {thread} {current[0]['stop_id']} {selected_row['ordinal']}"
                    variables = parse_source_values(self.command(spelling), current[0]["stop_id"])
                    self.observe(self.command("status"), notify=False)
                    if self.state != "stopped" or self.stop_key != expected_key or reference not in self.source_scope_stops:
                        raise ValueError("source scope retired during variable copy")
                    if args.get("filter") == "indexed":
                        variables = []
                    else:
                        # Probe only this requested page, not hidden locals.
                        all_variables = variables
                        variables = variables[start:] if count == 0 else variables[start:start + count]
                        if selected_row is not None:
                            variables = self.source_scope_objects(reference, expected_key, selected_row, variables, all_variables)
                        # The scalar copy and each optional symbol read already
                        # have their own real post-read status observation.
                        if self.state != "stopped" or self.stop_key != expected_key or reference not in self.source_scope_stops:
                            raise ValueError("source scope retired during object projection")
                    self.respond(request, {"variables": variables})
                    return
                expected_key = self.wasm_local_scope_stops.get(reference)
                if expected_key is None:
                    raise ValueError("stale or unknown Wasm local scope")
                start, count = args.get("start", 0), args.get("count", 0)
                if (type(start) is not int or type(count) is not int or not 0 <= start < 1 << 64 or not 0 <= count <= 1024
                        or args.get("filter") not in (None, "named", "indexed")):
                    raise ValueError("bounded Wasm locals pagination required")
                self.observe(self.command("status"), notify=False)
                if self.state != "stopped" or self.stop_key != expected_key or reference not in self.wasm_local_scope_stops:
                    raise ValueError("Wasm local scope belongs to a retired stop")
                if args.get("filter") == "named":
                    self.respond(request, {"variables": []})
                    return
                current = [entry for entry in self.threads if entry["id"] == thread]
                if len(current) == 1 and "stop_id" in current[0]:
                    variables = self.paged_wasm_locals(thread, expected_key, start, count)
                    if self.stop_key != expected_key or reference not in self.wasm_local_scope_stops:
                        raise ValueError("Wasm local scope retired during pagination")
                    self.respond(request, {"variables": variables})
                    return
                reply = self.command(f"locals {thread}")
                variables = []
                for line in reply.splitlines():
                    match = LOCAL_RE.match(line)
                    if match:
                        value = match.group(2)
                        variables.append({"name": f"local {match.group(1)}", "value": value,
                                          "type": value.split("=", 1)[0], "variablesReference": 0})
                self.observe(self.command("status"), notify=False)
                if self.state != "stopped" or self.stop_key != expected_key or reference not in self.wasm_local_scope_stops:
                    raise ValueError("Wasm local scope retired during copy")
                variables = variables[start:] if count == 0 else variables[start:start + count]
                self.respond(request, {"variables": variables})
            elif command == "readMemory":
                reference = args.get("memoryReference")
                match = WASM_MEMORY_RE.fullmatch(reference) if isinstance(reference, str) else None
                if match is None:
                    raise ValueError("expected wasm-memory:MODULE:MEMORY:BYTE_OFFSET")
                module, memory, address = map(int, match.groups())
                displacement = args.get("offset", 0)
                count = args.get("count")
                if type(displacement) is not int or type(count) is not int or not 0 <= count <= 65536:
                    raise ValueError("bounded Wasm memory offset and count required")
                address += displacement
                if (module >= 1 << 64 or memory >= 1 << 32 or not 0 <= address < 1 << 64
                        or address > (1 << 64) - 1 - count):
                    raise ValueError("Wasm memory range out of bounds")
                data = self.read_wasm_memory(module, memory, address, count)
                self.respond(request, {"address": str(address),
                                       "data": base64.b64encode(data).decode("ascii"),
                                       "unreadableBytes": 0})
            elif command == "writeMemory":
                reference = args.get("memoryReference")
                match = WASM_MEMORY_RE.fullmatch(reference) if isinstance(reference, str) else None
                encoded = args.get("data")
                displacement = args.get("offset", 0)
                partial = args.get("allowPartial", False)
                if (match is None or type(displacement) is not int or abs(displacement) > (1 << 53) - 1
                        or type(partial) is not bool or partial
                        or not isinstance(encoded, str) or len(encoded) > 344 or not encoded.isascii()):
                    raise ValueError("bounded guest memory write requires base64 data, signed offset and allowPartial=false")
                data = base64.b64decode(encoded, validate=True)
                if len(data) > 256 or base64.b64encode(data).decode("ascii") != encoded:
                    raise ValueError("canonical base64 for at most 256 Wasm bytes required")
                module, memory, address = map(int, match.groups())
                address += displacement
                if (module >= 1 << 64 or memory >= 1 << 32 or not 0 <= address < 1 << 64
                        or address > (1 << 64) - 1 - len(data)):
                    raise ValueError("Wasm memory write range out of bounds")
                if "ifStop" in args and args["ifStop"] is None:
                    raise ValueError("ifStop requires a nonzero decimal stop identity")
                display_level = self.breakpoint_view_level
                before = tuple((t['id'], t['module'], t['function'], t['offset'], t['generation']) for t in self.threads)
                committed_stop = self.write_wasm_memory(module, memory, address, data, if_stop=args.get("ifStop"))
                self.respond(request, {"offset": displacement, "bytesWritten": len(data),
                                       **({"stopId": committed_stop} if committed_stop is not None else {})})
                if data and self.supports_memory_event:
                    self.event("memory", {"memoryReference": reference, "offset": displacement, "count": len(data)})
                if data and self.supports_invalidated_event:
                    # The commit has already been acknowledged. A failed
                    # refresh cannot turn it into a failed write or retry it.
                    try:
                        self.observe(self.command('status'), notify=False)
                    except (OSError, ValueError, RuntimeError):
                        self.invalidate_stop()
                    after = tuple((t['id'], t['module'], t['function'], t['offset'], t['generation']) for t in self.threads)
                    if self.state == 'stopped' and self.stop_key is not None and self.threads:
                        if before == after:
                            self.breakpoint_view_level = display_level
                            self.mutation_stop_key = self.stop_key
                        self.event('stopped', {'reason': 'pause', 'threadId': self.threads[0]['id'],
                            'allThreadsStopped': True, 'uwvmStateMutation': True,
                            'description': 'Memory write committed; stopped state refreshed'})
                    else:
                        self.event("invalidated", {"areas": ["stacks", "variables"]})
            elif command == "source":
                ref = unsigned_id(args.get("sourceReference"), "sourceReference")
                supplied = args.get("source") or {}
                if not isinstance(supplied, dict): raise ValueError("invalid Wasm document source")
                uri_reference = self.wasm_document_reference(supplied.get('path'))
                if uri_reference is not None and uri_reference != ref:
                    raise ValueError("Wasm document URI/reference mismatch")
                if ref in self.native_frames:
                    # A genuine source for clients that otherwise cannot select
                    # a source-less native frame on pause/entry. The same owned
                    # JIT range query used by Disassembly supplies every byte.
                    # No previous stop, raw address or invented source line is read.
                    rows = self.disassemble_owned_range(request, {}, f"uwvm-native-stop:{ref}", 32, source_document=True)
                    content = "\n".join(row["address"] + "  " + row.get("instructionBytes", "") + "  " + row["instruction"]
                                        if row.get("presentationHint") != "invalid" else "; unavailable instruction" for row in rows) + "\n"
                    self.respond(request, {"content": content, "mimeType": "text/x-asm"})
                    return
                document = self.wasm_documents.get(ref)
                if document is None: raise ValueError("unknown Wasm instruction document")
                self.respond(request, {"content": document['content'], "mimeType": "text/x-wat"})
            elif command == "uwvm/wasmFunctionDocument":
                ref = unsigned_id(args.get('reference'), 'Wasm document reference')
                raw = args.get('index')
                if not isinstance(raw, str) or not re.fullmatch(r'(0|[1-9][0-9]{0,19})', raw) or int(raw) >= 1 << 64:
                    raise LocalRequestRefusal('A function index from the displayed instruction is required')
                document = self.wasm_documents.get(ref)
                if document is None: raise LocalRequestRefusal('Unknown instruction document')
                self.observe(self.command('status'), notify=False)
                expected = self.stop_key
                if self.state != 'stopped' or expected is None or not any(t['generation'] == document['epoch'] for t in self.threads):
                    raise LocalRequestRefusal('This instruction document belongs to a retired code generation')
                function = int(raw)
                meta = self.wasm_metadata(document['module'], 'functions', function, 1)
                if not meta['rows'] or meta['rows'][0]['imported']:
                    raise LocalRequestRefusal('This is a host import; it has no Wasm instruction body')
                candidates = [(key, doc) for key, doc in self.wasm_documents.items() if
                              (doc['module'], doc['function'], doc['epoch']) == (document['module'], function, document['epoch'])]
                if len(candidates) != 1:
                    raise LocalRequestRefusal('This function body has not been captured in this code generation. Step into it once to enable code browsing; navigation never executes the call')
                key, target = candidates[0]
                if self.stop_key != expected: raise LocalRequestRefusal('The code navigation stop retired')
                self.respond(request, {'level':'wasm', 'source': self.stored_wasm_source(key, target), 'line':2, 'column':1})
            elif command == "uwvm/wasmDocumentLayout":
                ref = unsigned_id(args.get('reference'), 'Wasm document reference')
                document = self.wasm_documents.get(ref)
                if document is None: raise LocalRequestRefusal('Unknown instruction document')
                self.respond(request, dict(reference=ref, module=str(document['module']), function=str(document['function']),
                    epoch=str(document['epoch']), generation=str(document['generation']), digest=document['digest'],
                    addressBits=document['addressBits']))
            elif command == "uwvm/wasmDocument":
                ref = unsigned_id(args.get('reference'), 'Wasm document reference')
                thread_id = unsigned_id(args['threadId'], 'Wasm thread') if 'threadId' in args else None
                document, location, _ = self.current_wasm_document(ref, args.get('ifStop'), thread_id, code_only=True)
                self.respond(request, dict(reference=ref, module=str(document['module']), function=str(document['function']),
                    epoch=str(document['epoch']), generation=str(document['generation']), stopId=str(location['stop_id']),
                    offset=str(location['offset']), line=self.wasm_offset_line(document, location['offset']), digest=document['digest'],
                    threadId=location['id'], addressBits=document['addressBits'], native="native_pc" in location,
                    exact=location.get('native_wasm_start', False) if 'native_pc' in location else True,
                    **({'safeLines': document['safeLines']} if args.get('includeLayout') is True else {})))
            elif command == "uwvm/wasmHover":
                ref = unsigned_id(args.get('reference'), 'Wasm document reference')
                if not isinstance(args.get('ifStop'), str): raise ValueError('current hover stop ID required')
                thread_id = unsigned_id(args['threadId'], 'Wasm thread') if 'threadId' in args else None
                document, location, expected = self.current_wasm_document(ref, args['ifStop'], thread_id, code_only=True)
                kind, raw = args.get('kind'), args.get('index')
                if kind not in ('function', 'local', 'global', 'table', 'memory') or not isinstance(raw, str) or not re.fullmatch(r'[0-9]{1,20}', raw) or int(raw) >= 1 << 64:
                    raise ValueError('a single original Wasm index is required')
                index, result = int(raw), dict(kind=kind, index=raw, stopId=str(location['stop_id']))
                if kind != 'local':
                    metadata = self.wasm_metadata(document['module'], ('memories' if kind == 'memory' else kind+'s'), index, 1)
                    if len(metadata['rows']) != 1: raise ValueError('Wasm object index out of range')
                    result.update(metadata['rows'][0]);result['index'] = raw
                if kind in ('local', 'global') and 'native_pc' in location:
                    result['unavailable'] = 'No cooperative value snapshot at this native instruction'
                elif kind in ('local', 'global'):
                    _, value = self.query_wasm_state(location['id'], document['module'], 0, kind+'s', index, 1, expected_stop=expected)
                    if 'unavailable' in value: result['unavailable'] = value['unavailable']
                    elif len(value['rows']) == 1:
                        row = value['rows'][0];result.update(type=row['type'], value=row['value'])
                    else: raise ValueError('Wasm value index out of range')
                self.observe(self.command('status'), notify=False)
                if self.stop_key != expected: raise ValueError('hover stop retired during copy')
                self.respond(request, result)
            elif command == "uwvm/wasmInventory":
                self.respond(request, self.wasm_metadata(args.get('moduleId', self.module_id),
                    args.get('kind', 'summary'), args.get('first', 0), args.get('count', 1)))
            elif command in ("setBreakpoints", "uwvm/editorBreakpoints"):
                source = self.canonical_breakpoint_source(args.get('source') or {})
                if command == 'uwvm/editorBreakpoints':
                    # Only the host extension supplies the complete enabled +
                    # disabled editor inventory. DAP omits disabled points.
                    if not isinstance(source, dict) or not isinstance(source.get('path'), str):
                        raise ValueError('source path required')
                    points = args.get('breakpoints', [])
                    if not isinstance(points, list) or any(not isinstance(p, dict) or type(p.get('enabled')) is not bool for p in points):
                        raise ValueError('complete editor breakpoint states required')
                    self.editor_breakpoint_paths.add(source['path'])
                    registered = self.reconcile_source_breakpoints(source, points, publish_response=False)
                elif self.complete_editor_breakpoints or source['path'] in self.editor_breakpoint_paths:
                    registered = self.describe_source_breakpoints(source, args.get('breakpoints', []))
                else:
                    registered = self.reconcile_source_breakpoints(source, args.get('breakpoints', []))
                self.respond(request, {'breakpoints': registered})
                self.sync_breakpoints()
            elif command == "setInstructionBreakpoints":
                if not isinstance(args.get("breakpoints", []), list):
                    raise ValueError("invalid instruction breakpoints")
                self.sync_breakpoints()
                previous = set(self.instruction_breakpoints)
                registered, retained = [], {}
                for point in args.get("breakpoints", []):
                    specification = json.dumps(point, sort_keys=True)
                    if specification in retained:
                        registered.append(dict(retained[specification]));continue
                    saved = self.instruction_breakpoint_specs.get(specification)
                    if saved is not None and saved['id'] in self.breakpoint_inventory:
                        # Keep the already installed VM policy across stops.
                        # This is not a new address capability: replacement or
                        # removal in the manager prevents reusing the receipt.
                        registered.append(dict(saved));retained[specification] = saved
                        continue
                    reference = point.get("instructionReference") if isinstance(point, dict) else None
                    match = WASM_LOCATION_RE.fullmatch(reference) if isinstance(reference, str) else None
                    if match is None:
                        try:
                            result = self.native_breakpoint(point if isinstance(point, dict) else {})
                            registered.append(result);retained[specification] = result
                        except (RuntimeError, ValueError) as error: registered.append({'verified': False, 'message': str(error)})
                        continue
                    module, function, byte_offset = map(int, match.groups())
                    offset = point.get("offset", 0)
                    if type(offset) is not int:
                        registered.append({"verified": False, "message": "invalid Wasm instruction offset"})
                        continue
                    byte_offset += offset
                    if any(value < 0 or value >= (1 << 64) for value in (module, function, byte_offset)):
                        registered.append({"verified": False, "message": "Wasm instruction offset out of range"})
                        continue
                    try:
                        ignore = breakpoint_ignore_count(point)
                        suffix = ("" if ignore is None else f" ignore {ignore}") + breakpoint_condition_suffix(point)
                        reply = self.command(f"breakwasm {module} {function} {byte_offset}{suffix}")
                        breakpoint = BREAK_RE.match(reply)
                        if breakpoint is None:
                            raise RuntimeError(reply.strip())
                        identifier = int(breakpoint.group(1))
                        self.instruction_breakpoints.append(identifier)
                        result = {"id": identifier, "verified": True,
                                  "instructionReference": f"wasm:{module}:{function}:{byte_offset}"}
                        registered.append(result);retained[specification] = result
                    except (RuntimeError, ValueError) as error:
                        registered.append({"verified": False, "message": str(error)})
                keep = {row['id'] for row in retained.values()}
                for identifier in previous-keep:
                    if identifier in self.breakpoint_inventory:
                        self.command(f"delete {identifier}")
                self.instruction_breakpoints = list(keep)
                self.instruction_breakpoint_specs = retained
                self.respond(request, {"breakpoints": registered})
                self.sync_breakpoints()
            elif command == "evaluate":
                expression = args.get("expression")
                if not isinstance(expression, str):
                    raise ValueError("debug console expression required")
                if expression.split()[:1] in (["rebuild"], ["rebuild-module"]):
                    raise ValueError("module rebuild requires the independent signed update coordinator; debugger permissions do not authorize updates")
                if args.get("context", "repl") == "repl" and expression.split()[:3] == ["trace", "host", "save"]:
                    import shlex
                    words = shlex.split(expression)
                    if len(words) != 4:
                        raise ValueError("usage: trace host save PATH (quote paths containing spaces)")
                    exported = self.export_host_trace({"path": words[3]})
                    self.respond(request, {"result": "Recorded calls export completed",
                                           "variablesReference": self.structured_reference(exported, self.stop_key)})
                    return
                if args.get("context") in ("watch", "hover", "variables") and expression.startswith(("wasm:", "src:", "asm:")):
                    prefix, value = expression.split(":", 1)
                    options = {"level": {"wasm": "wasm", "src": "source", "asm": "native"}[prefix], "expression": value.strip()}
                    if "frameId" in args:
                        frame = self.current_frame(args["frameId"])
                        if frame[1] not in (-2, -1, 0): raise LocalRequestRefusal("Select a current frame for an explicitly scoped watch")
                        options["threadId"] = frame[0]
                    self.respond(request, self.watch_value(options))
                    return
                language_frame = self.source_frame_ordinals.get(args.get("frameId")) if type(args.get("frameId")) is int else None
                source_context = args.get("context") in ("watch", "hover", "variables")
                if source_context and type(args.get("frameId")) is int and args["frameId"] in self.native_frames:
                    # Validate syntax before any broker command; no native
                    # dereference/arithmetic or language-evaluation fallback.
                    try:
                        native_register_selector(expression, "x86_64")
                    except ValueError as error:
                        raise LocalRequestRefusal(str(error)) from error
                    architecture, values = self.query_native_registers(args["frameId"])
                    selected = native_register_selector(expression, architecture)
                    matched = [row for row in values if row["name"] == selected]
                    if len(matched) != 1: raise LocalRequestRefusal("register unavailable on the current architecture")
                    self.respond(request, {"result": matched[0]["value"], "variablesReference": 0,
                                           "presentationHint": {"attributes": ["readOnly"]}})
                    return
                if source_context:
                    if language_frame is None:
                        # WATCH entries survive level switches and returns.
                        # A Wasm frame/document is not a source evaluation
                        # capability. Refuse only this expression, leaving the
                        # actual frame and its VARIABLES scopes usable.
                        raise UnsupportedHoverFrame("watch/hover requires an actual current opaque source frame; no console command fallback")
                    expected_key, row = language_frame
                    if not row["current"]:
                        raise LocalRequestRefusal("caller source PC and locals were not captured")
                    try:
                        source_expression = validate_source_evaluation_expression(expression)
                    except ValueError as error:
                        raise LocalRequestRefusal(str(error)) from error
                    result = self.source_watch_packet(expected_key, args["frameId"], row, source_expression)
                else:
                    if expression.lstrip().startswith(("set wasip1 ", "unset wasip1 ", "set wasm ", "wasm-script ")):
                        # A successful host-environment mutation leaves the
                        # Wasm stop in place, but copied debugger displays must
                        # retire BEFORE issuing the write. Reference numbers
                        # remain session-unique even if its stop key is unchanged.
                        self.invalidate_stop()
                    result = self.command(expression)
                words = expression.split()
                observation = self._decode_status(result) if (
                    not source_context and words and words[0] in
                    ("continue", "c", "pause", "step", "s", "ni", "nexti", "finish", "fin", "status", "wait", "inspect")) else None
                display = self.source_object_display(result, expected_key, args["frameId"], row) if source_context else {"result": result.rstrip("\n"), "variablesReference": 0}
                if source_context and not self.supports_variable_type:
                    display.pop("type", None)
                self.respond(request, display)
                if not source_context and words and words[0] in ('breaksource', 'bs', 'break', 'b', 'tbreak', 'tb'):
                    for created in re.finditer(r"^breakpoint (\d+) source=(.+):(\d+) function=\d+ byte-offset=\d+$", result, re.M):
                        identifier, compiler_path, line_number = int(created[1]), created[2], int(created[3])
                        try: local_path = map_source_path(compiler_path, self.source_map)
                        except ValueError: local_path = compiler_path
                        self.source_breakpoint_ids.add(identifier)
                        self.breakpoint_locations[identifier] = {'source': {'name': Path(local_path).name, 'path': local_path}, 'line': line_number}
                if not source_context and words and words[0] in ('breakwasm', 'bw', 'breaksource', 'bs', 'breakasm', 'bi', 'break', 'b', 'tbreak', 'tb', 'delete', 'enable', 'disable', 'condition', 'ignore', 'commands'):
                    self.sync_breakpoints()
                if observation is not None:
                    # Commit after the response, without reparsing. A terminal
                    # reply still emits exited before the endpoint's idle poll.
                    self._commit_status(observation)
            elif command == "cancel":
                if set(args) - {"requestId", "progressId"} or ("requestId" in args and
                        (type(args["requestId"]) is not int or not 0 < args["requestId"] < 1 << 31)):
                    raise ValueError("cancel requires an actual DAP requestId")
                self.note_input(request)
                self.respond(request)
            elif command == "disconnect":
                if any(args.get(key, False) is not False for key in ("terminateDebuggee", "suspendDebuggee", "restart")):
                    raise ValueError("disconnect closes observation only; Guest lifecycle changes are unavailable")
                self.invalidate_stop()
                if self.broker is not None:
                    self.broker.close()
                    self.broker = None
                self.respond(request)
                if not self.finished:
                    self.finished = True
                    self.event("terminated")
            else:
                raise ValueError(f"DAP request {command!r} is unavailable")
        except (OSError, ValueError, RuntimeError, ConnectionError, KeyError, MemoryError) as error:
            # Local unsupported views/stale UI IDs/permission refusals and
            # verified read-only unavailability must not retire unrelated
            # panes. Status already retires references when the real stop
            # changes. Uncertain VM, transport, ownership and allocation
            # failures retain their fail-closed retirement.
            if not isinstance(error, LocalRequestRefusal):
                self.invalidate_stop()
            if isinstance(error, MemoryError):
                error = RuntimeError("debug adapter allocation failed")
            failure_body = None
            if command == "attach":
                with self.startup_lock:
                    if self.startup_request == request["seq"] and self.startup_canceled:
                        # DAP defines this spelling so a requested cancellation
                        # does not appear as a spurious transport-error dialog.
                        error = RuntimeError("cancelled")
                        failure_body = {"error": {"id": 1, "format": "Debugger startup was canceled by the IDE.",
                                                  "showUser": False}}
            self.respond(request, body=failure_body, error=error)
        finally:
            if command == "attach":
                self.finish_startup(request["seq"])


def main():
    adapter = Adapter(sys.stdout.buffer, os.environ.get("UWVM_DAP_SOURCE_SESSION"),
                      os.environ.get("UWVM_DAP_EDITOR_BREAKPOINTS") == "1")
    inbox = queue.Queue()

    def input_reader():
        try:
            while True:
                request = read_dap(sys.stdin.buffer)
                adapter.note_input(request)
                inbox.put(request)
                if request is None:
                    break
        except (EOFError, ValueError, json.JSONDecodeError) as error:
            print(f"DAP input: {error}", file=sys.stderr)
            adapter.note_input(None)
            inbox.put(None)

    threading.Thread(target=input_reader, daemon=True).start()
    while True:
        adapter.finish_update_requests()
        try:
            request = inbox.get(timeout=0.25)
        except queue.Empty:
            if adapter.broker is not None and not adapter.finished:
                try:
                    adapter.poll()
                except (OSError, ValueError, RuntimeError, ConnectionError) as error:
                    print(f"debug broker: {error}", file=sys.stderr)
                    adapter.finished = True
                    adapter.invalidate_stop()
                    adapter.event("terminated")
            continue
        if request is None:
            break
        adapter.handle(request)
    if adapter.broker is not None:
        adapter.broker.close()
    adapter.invalidate_stop()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
