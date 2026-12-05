#!/usr/bin/env python3
"""The web build's retail function signatures, read from its own objects at the link (configure.py runs this).

The web build links without -sEMULATE_FUNCTION_POINTER_CASTS, so an indirect call has to name the exact wasm signature of the
function it reaches, and the decomp's virtual calls do not always (include/wasmcall.h says why and what is done about it). This
writes the table CallVirtual checks against: for each entry of the loader's code table (retail_code_table.cpp's HostCodes), the
signature of the function the objects define under that name, as the FNV-1a hash of its signature string (the parameters'
letters, '>', the result's letter: i i32, j i64, f f32, d f64, v nothing), 0 where no object defines it; and
WasmCall::CallBySignature, the switch that calls a function of each of those signatures with its arguments passed as 64-bit
words. Read from the objects rather than from a link, so the table is never one link behind the code.

    tools/wasm_signatures.py OUT.cpp CODE_TABLE.cpp OBJECT...
"""
import re
import sys
from pathlib import Path

TYPES = {0x7F: "i", 0x7E: "j", 0x7D: "f", 0x7C: "d", 0x7B: "V"}
C_TYPES = {"i": "u32", "j": "u64", "f": "f32", "d": "double"}

SYMBOL_FUNCTION = 0
SYMBOL_UNDEFINED = 0x10
SYMBOL_EXPLICIT_NAME = 0x40


def Leb(data, at):
    value = 0
    shift = 0
    while True:
        byte = data[at]
        at += 1
        value |= (byte & 0x7F) << shift
        shift += 7
        if byte < 0x80:
            return value, at


def Name(data, at):
    length, at = Leb(data, at)
    return data[at:at + length].decode("utf-8", "replace"), at + length


def ObjectSignatures(path):
    """{symbol name: signature string} for the functions an object defines"""
    data = Path(path).read_bytes()
    if data[:4] != b"\0asm":
        return {}
    at = 8
    types = []
    function_types = []  # by function index: imports first, then the object's own
    symbols = {}
    while at < len(data):
        section = data[at]
        size, at = Leb(data, at + 1)
        end = at + size
        if section == 1:
            count, at = Leb(data, at)
            for _ in range(count):
                at += 1  # 0x60
                parameters, at = Leb(data, at)
                letters = "".join(TYPES.get(data[at + k], "?") for k in range(parameters))
                at += parameters
                results, at = Leb(data, at)
                result = "".join(TYPES.get(data[at + k], "?") for k in range(results)) or "v"
                at += results
                types.append(letters + ">" + result)
        elif section == 2:
            count, at = Leb(data, at)
            for _ in range(count):
                _, at = Name(data, at)
                _, at = Name(data, at)
                kind = data[at]
                at += 1
                if kind == 0:
                    index, at = Leb(data, at)
                    function_types.append(types[index])
                elif kind == 1:
                    at += 1
                    flags, at = Leb(data, at)
                    _, at = Leb(data, at)
                    if flags & 1:
                        _, at = Leb(data, at)
                elif kind == 2:
                    flags, at = Leb(data, at)
                    _, at = Leb(data, at)
                    if flags & 1:
                        _, at = Leb(data, at)
                elif kind == 3:
                    at += 2
                elif kind == 4:
                    at += 1
                    _, at = Leb(data, at)
        elif section == 3:
            count, at = Leb(data, at)
            for _ in range(count):
                index, at = Leb(data, at)
                function_types.append(types[index])
        elif section == 0:
            name, body = Name(data, at)
            if name == "linking":
                _, body = Leb(data, body)  # version
                while body < end:
                    kind = data[body]
                    length, body = Leb(data, body + 1)
                    sub_end = body + length
                    if kind == 8:  # WASM_SYMBOL_TABLE
                        count, body = Leb(data, body)
                        for _ in range(count):
                            symbol_kind = data[body]
                            flags, body = Leb(data, body + 1)
                            if symbol_kind in (0, 2, 4, 5):  # function, global, event, table
                                index, body = Leb(data, body)
                                name = None
                                if not (flags & SYMBOL_UNDEFINED) or (flags & SYMBOL_EXPLICIT_NAME):
                                    name, body = Name(data, body)
                                if symbol_kind == SYMBOL_FUNCTION and not (flags & SYMBOL_UNDEFINED) and name:
                                    symbols[name] = function_types[index]
                            elif symbol_kind == 1:  # data
                                name, body = Name(data, body)
                                if not (flags & SYMBOL_UNDEFINED):
                                    _, body = Leb(data, body)
                                    _, body = Leb(data, body)
                                    _, body = Leb(data, body)
                            elif symbol_kind == 3:  # section
                                _, body = Leb(data, body)
                    body = sub_end
        at = end
    return symbols


def Hash(signature):
    value = 2166136261
    for character in signature.encode():
        value = ((value ^ character) * 16777619) & 0xFFFFFFFF
    return value


def main():
    out, table, objects = sys.argv[1], sys.argv[2], sys.argv[3:]
    defined = {}
    for path in objects:
        defined.update(ObjectSignatures(path))

    text = Path(table).read_text()
    labels = {match.group(2): (match.group(1), match.group(3))
              for match in re.finditer(r'(void|u8) (t_\d+)(?:\(\)|\[\]) asm\("([^"]+)"\)', text)}
    entries = [labels[match.group(1)] for match in re.finditer(r"\{0x[0-9A-F]+u, \(void\*\)&?(t_\d+)\}", text)]

    hashes = []
    signatures = set()
    for kind, name in entries:
        signature = defined.get(name) if kind == "void" else None
        if signature is None or "?" in signature or "V" in signature:
            hashes.append(0)
            continue
        hashes.append(Hash(signature))
        signatures.add(signature)

    lines = [
        "// Generated by tools/wasm_signatures.py at the link: do not edit.",
        '#include "retail_symbols.h"',
        '#include "wasmcall.h"',
        "",
        "namespace RetailSymbols",
        "{",
        "// The wasm signature of each HostCodes entry's function (0: none, or not a function), in HostCodes' order",
        "extern const u32 HostCodeSignatures[];",
        "const u32 HostCodeSignatures[] = {",
    ]
    for start in range(0, len(hashes), 8):
        lines.append("    " + ", ".join(f"0x{value:08X}u" for value in hashes[start:start + 8]) + ",")
    lines += ["};", "}", "", "u64 WasmCall::CallBySignature(u32 signature, void* function, const u64* arguments)", "{",
              "    switch (signature)", "    {"]
    for signature in sorted(signatures, key=Hash):
        parameters, result = signature.split(">")
        if len(parameters) > 12:
            continue
        c_parameters = ", ".join(C_TYPES[letter] for letter in parameters)
        c_result = "void" if result == "v" else C_TYPES[result]
        call_arguments = ", ".join(f"FromWasmBits<{C_TYPES[letter]}>(arguments[{index}])"
                                   for index, letter in enumerate(parameters))
        call = f"reinterpret_cast<{c_result} (*)({c_parameters})>(function)({call_arguments})"
        lines.append(f"    case 0x{Hash(signature):08X}u: // {signature}")
        if result == "v":
            lines.append(f"        {call};")
            lines.append("        return 0;")
        else:
            lines.append(f"        return WasmBits({call});")
    lines += ["    default:", "        __builtin_trap();", "    }", "}", ""]
    Path(out).write_text("\n".join(lines), newline="\n")


if __name__ == "__main__":
    main()
