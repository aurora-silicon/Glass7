#!/usr/bin/env python3
"""Deterministic DXBC Shader Model 4.0 generator and validator for Glass7 G7D11.

Assembles minimal, standards-compliant Direct3D 10/11 Shader Model 4.0 (vs_4_0
and ps_4_0) DXBC containers without requiring an installed Windows/DirectX SDK:
  - Vertex shader (vs_4_0):
      ISGN: POSITION0 (v0.xyzw), COLOR0 (v1.xyzw)
      OSGN: SV_POSITION (o0.xyzw), COLOR0 (o1.xyzw)
      SHDR: dcl_globalFlags refactoringAllowed
            dcl_input v0.xyzw
            dcl_input v1.xyzw
            dcl_output_siv o0.xyzw, position
            dcl_output o1.xyzw
            mov o0.xyzw, v0.xyzw
            mov o1.xyzw, v1.xyzw
            ret
  - Pixel shader (ps_4_0):
      ISGN: SV_POSITION (v0.xyzw, unread), COLOR0 (v1.xyzw, read)
      OSGN: SV_TARGET0 (o0.xyzw)
      SHDR: dcl_globalFlags refactoringAllowed
            dcl_input_ps linear v1.xyzw
            dcl_output o0.xyzw
            mov o0.xyzw, v1.xyzw
            ret

Computes the exact Microsoft DXBC MD5 container checksum (with both <56 and >=56
final-block padding rules), parses and validates the generated containers,
and emits g7d11_shaders.h.
"""

from __future__ import annotations

import argparse
import hashlib
import math
from pathlib import Path
import struct
import sys


# --- RFC 1321 MD5 compression + DXBC modified padding checksum ---

_MD5_SHIFTS = (
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
)
_MD5_K = tuple(int(math.floor(abs(math.sin(i + 1)) * (1 << 32))) & 0xFFFFFFFF for i in range(64))


def _rotl32(x: int, n: int) -> int:
    x &= 0xFFFFFFFF
    return ((x << n) | (x >> (32 - n))) & 0xFFFFFFFF


def _md5_transform(state: list[int], block: bytes) -> None:
    assert len(block) == 64
    m = struct.unpack("<16I", block)
    a, b, c, d = state
    for i in range(64):
        if i < 16:
            f = (b & c) | ((~b) & d)
            g = i
        elif i < 32:
            f = (d & b) | ((~d) & c)
            g = (5 * i + 1) & 15
        elif i < 48:
            f = b ^ c ^ d
            g = (3 * i + 5) & 15
        else:
            f = c ^ (b | (~d))
            g = (7 * i) & 15
        f = (f + a + _MD5_K[i] + m[g]) & 0xFFFFFFFF
        a = d
        d = c
        c = b
        b = (b + _rotl32(f, _MD5_SHIFTS[i])) & 0xFFFFFFFF
    state[0] = (state[0] + a) & 0xFFFFFFFF
    state[1] = (state[1] + b) & 0xFFFFFFFF
    state[2] = (state[2] + c) & 0xFFFFFFFF
    state[3] = (state[3] + d) & 0xFFFFFFFF


def compute_dxbc_checksum(container: bytes) -> bytes:
    """Compute the 16-byte Microsoft DXBC modified-MD5 container checksum.

    Hashes container[20:] (everything after 'DXBC' magic and 16-byte checksum).
    Matches Direct3D 10/11 runtime validation:
      - Full 64-byte chunks transformed with standard MD5 compression.
      - num_bits = len(msg) * 8; num_bits_part2 = (num_bits >> 2) | 1.
      - If rem >= 56:
          Block 1: leftover + 0x80 + zero pad to 64 bytes.
          Block 2: num_bits at dword 0, zeros, num_bits_part2 at dword 15.
      - If rem < 56:
          Single block: num_bits at dword 0, leftover at bytes 4..4+rem-1,
          0x80 at byte 4+rem, zeros to byte 59, num_bits_part2 at dword 15.
    """
    if len(container) < 32 or container[:4] != b"DXBC":
        raise ValueError("Invalid DXBC header")
    msg = container[20:]
    length = len(msg)
    num_bits = (length * 8) & 0xFFFFFFFF
    num_bits_part2 = ((num_bits >> 2) | 1) & 0xFFFFFFFF

    state = [0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476]
    full_len = length & ~63
    for off in range(0, full_len, 64):
        _md5_transform(state, msg[off:off + 64])

    leftover = msg[full_len:]
    rem = len(leftover)
    if rem >= 56:
        b1 = bytearray(64)
        b1[:rem] = leftover
        b1[rem] = 0x80
        _md5_transform(state, bytes(b1))

        b2 = bytearray(64)
        struct.pack_into("<I", b2, 0, num_bits)
        struct.pack_into("<I", b2, 60, num_bits_part2)
        _md5_transform(state, bytes(b2))
    else:
        b1 = bytearray(64)
        struct.pack_into("<I", b1, 0, num_bits)
        b1[4:4 + rem] = leftover
        b1[4 + rem] = 0x80
        struct.pack_into("<I", b1, 60, num_bits_part2)
        _md5_transform(state, bytes(b1))

    return struct.pack("<4I", *state)


# --- Direct3D 10/11 SM 4.0 tokenized program format constants ---

D3D10_SB_PIXEL_SHADER = 0
D3D10_SB_VERTEX_SHADER = 1

D3D10_SB_OPCODE_MOV = 0x36
D3D10_SB_OPCODE_RET = 0x3E
D3D10_SB_OPCODE_DCL_INPUT = 0x5F
D3D10_SB_OPCODE_DCL_INPUT_PS = 0x62
D3D10_SB_OPCODE_DCL_OUTPUT = 0x65
D3D10_SB_OPCODE_DCL_OUTPUT_SIV = 0x67
D3D10_SB_OPCODE_DCL_GLOBAL_FLAGS = 0x6A

D3D10_SB_GLOBAL_FLAG_REFACTORING_ALLOWED = 1 << 11

D3D10_SB_INTERPOLATION_LINEAR = 2

D3D10_SB_OPERAND_4_COMPONENT = 2
D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE = 0
D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE = 1

D3D10_SB_OPERAND_TYPE_INPUT = 1
D3D10_SB_OPERAND_TYPE_OUTPUT = 2

D3D10_SB_OPERAND_INDEX_1D = 1
D3D10_SB_OPERAND_INDEX_IMMEDIATE32 = 0

D3D_NAME_UNDEFINED = 0
D3D_NAME_POSITION = 1
D3D_NAME_TARGET = 64

D3D_REGISTER_COMPONENT_FLOAT32 = 3


def _ver_token(prog_type: int, major: int, minor: int) -> int:
    return ((prog_type & 0xFFFF) << 16) | ((major & 0xF) << 4) | (minor & 0xF)


def _op_token(opcode: int, length_dwords: int, controls: int = 0) -> int:
    return ((length_dwords & 0x7F) << 24) | (controls & 0x00FFF800) | (opcode & 0x7FF)


def _operand_mask_1d(op_type: int, mask: int = 0xF) -> int:
    return (
        (D3D10_SB_OPERAND_4_COMPONENT << 0)
        | (D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE << 2)
        | ((mask & 0xF) << 4)
        | ((op_type & 0xFF) << 12)
        | (D3D10_SB_OPERAND_INDEX_1D << 20)
        | (D3D10_SB_OPERAND_INDEX_IMMEDIATE32 << 22)
    )


def _operand_swizzle_1d(op_type: int, x: int = 0, y: int = 1, z: int = 2, w: int = 3) -> int:
    swz = (x & 3) | ((y & 3) << 2) | ((z & 3) << 4) | ((w & 3) << 6)
    return (
        (D3D10_SB_OPERAND_4_COMPONENT << 0)
        | (D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE << 2)
        | (swz << 4)
        | ((op_type & 0xFF) << 12)
        | (D3D10_SB_OPERAND_INDEX_1D << 20)
        | (D3D10_SB_OPERAND_INDEX_IMMEDIATE32 << 22)
    )


def build_sig_chunk(params: list[tuple[str, int, int, int, int, int, int]]) -> bytes:
    """Build an ISGN or OSGN chunk payload.

    Each tuple is:
      (semantic_name, semantic_index, system_value, comp_type, register, mask, rw_mask)
    """
    count = len(params)
    header_size = 8
    elem_size = 24
    str_base = header_size + count * elem_size

    strings = bytearray()
    offsets: list[int] = []
    for name, *_ in params:
        offsets.append(str_base + len(strings))
        strings += name.encode("ascii") + b"\x00"

    # Pad string table to 4-byte alignment (0xAB matches FXC convention).
    while (len(strings) % 4) != 0:
        strings.append(0xAB)

    out = bytearray()
    out += struct.pack("<II", count, header_size)
    for off, (_, sem_idx, sys_val, comp_type, reg, mask, rw_mask) in zip(offsets, params):
        out += struct.pack(
            "<IIIIIBBH",
            off,
            sem_idx,
            sys_val,
            comp_type,
            reg,
            mask & 0xFF,
            rw_mask & 0xFF,
            0,
        )
    out += strings
    assert (len(out) % 4) == 0
    return bytes(out)


def build_shdr_chunk(prog_type: int, major: int, minor: int, body_dwords: list[int]) -> bytes:
    total_dwords = 2 + len(body_dwords)
    tokens = [_ver_token(prog_type, major, minor), total_dwords, *body_dwords]
    return struct.pack(f"<{len(tokens)}I", *tokens)


def build_dxbc(chunks: list[tuple[bytes, bytes]]) -> bytes:
    """Wrap (fourcc, payload) pairs into a signed DXBC container."""
    part_count = len(chunks)
    header_size = 32 + 4 * part_count
    offsets: list[int] = []
    cur = header_size
    for fourcc, payload in chunks:
        assert len(fourcc) == 4
        assert (len(payload) % 4) == 0
        offsets.append(cur)
        cur += 8 + len(payload)
    total_size = cur

    buf = bytearray()
    buf += b"DXBC"
    buf += b"\x00" * 16  # Checksum placeholder
    buf += struct.pack("<HHII", 1, 0, total_size, part_count)
    for off in offsets:
        buf += struct.pack("<I", off)
    for fourcc, payload in chunks:
        buf += fourcc
        buf += struct.pack("<I", len(payload))
        buf += payload

    assert len(buf) == total_size
    checksum = compute_dxbc_checksum(bytes(buf))
    buf[4:20] = checksum
    return bytes(buf)


def build_vertex_shader() -> bytes:
    isgn = build_sig_chunk([
        ("POSITION", 0, D3D_NAME_UNDEFINED, D3D_REGISTER_COMPONENT_FLOAT32, 0, 0x0F, 0x0F),
        ("COLOR",    0, D3D_NAME_UNDEFINED, D3D_REGISTER_COMPONENT_FLOAT32, 1, 0x0F, 0x0F),
    ])
    osgn = build_sig_chunk([
        ("SV_POSITION", 0, D3D_NAME_POSITION,  D3D_REGISTER_COMPONENT_FLOAT32, 0, 0x0F, 0x00),
        ("COLOR",       0, D3D_NAME_UNDEFINED, D3D_REGISTER_COMPONENT_FLOAT32, 1, 0x0F, 0x00),
    ])
    v_mask = _operand_mask_1d(D3D10_SB_OPERAND_TYPE_INPUT, 0xF)
    o_mask = _operand_mask_1d(D3D10_SB_OPERAND_TYPE_OUTPUT, 0xF)
    v_swz = _operand_swizzle_1d(D3D10_SB_OPERAND_TYPE_INPUT, 0, 1, 2, 3)

    assert v_mask == 0x001010F2
    assert o_mask == 0x001020F2
    assert v_swz == 0x00101E46

    body = [
        # dcl_globalFlags refactoringAllowed
        _op_token(D3D10_SB_OPCODE_DCL_GLOBAL_FLAGS, 1, D3D10_SB_GLOBAL_FLAG_REFACTORING_ALLOWED),
        # dcl_input v0.xyzw
        _op_token(D3D10_SB_OPCODE_DCL_INPUT, 3), v_mask, 0,
        # dcl_input v1.xyzw
        _op_token(D3D10_SB_OPCODE_DCL_INPUT, 3), v_mask, 1,
        # dcl_output_siv o0.xyzw, position
        _op_token(D3D10_SB_OPCODE_DCL_OUTPUT_SIV, 4), o_mask, 0, D3D_NAME_POSITION,
        # dcl_output o1.xyzw
        _op_token(D3D10_SB_OPCODE_DCL_OUTPUT, 3), o_mask, 1,
        # mov o0.xyzw, v0.xyzw
        _op_token(D3D10_SB_OPCODE_MOV, 5), o_mask, 0, v_swz, 0,
        # mov o1.xyzw, v1.xyzw
        _op_token(D3D10_SB_OPCODE_MOV, 5), o_mask, 1, v_swz, 1,
        # ret
        _op_token(D3D10_SB_OPCODE_RET, 1),
    ]
    shdr = build_shdr_chunk(D3D10_SB_VERTEX_SHADER, 4, 0, body)
    return build_dxbc([(b"ISGN", isgn), (b"OSGN", osgn), (b"SHDR", shdr)])


def build_pixel_shader() -> bytes:
    isgn = build_sig_chunk([
        ("SV_POSITION", 0, D3D_NAME_POSITION,  D3D_REGISTER_COMPONENT_FLOAT32, 0, 0x0F, 0x00),
        ("COLOR",       0, D3D_NAME_UNDEFINED, D3D_REGISTER_COMPONENT_FLOAT32, 1, 0x0F, 0x0F),
    ])
    osgn = build_sig_chunk([
        ("SV_TARGET", 0, D3D_NAME_TARGET, D3D_REGISTER_COMPONENT_FLOAT32, 0, 0x0F, 0x00),
    ])
    v_mask = _operand_mask_1d(D3D10_SB_OPERAND_TYPE_INPUT, 0xF)
    o_mask = _operand_mask_1d(D3D10_SB_OPERAND_TYPE_OUTPUT, 0xF)
    v_swz = _operand_swizzle_1d(D3D10_SB_OPERAND_TYPE_INPUT, 0, 1, 2, 3)

    body = [
        # dcl_globalFlags refactoringAllowed
        _op_token(D3D10_SB_OPCODE_DCL_GLOBAL_FLAGS, 1, D3D10_SB_GLOBAL_FLAG_REFACTORING_ALLOWED),
        # dcl_input_ps linear v1.xyzw
        _op_token(D3D10_SB_OPCODE_DCL_INPUT_PS, 3, D3D10_SB_INTERPOLATION_LINEAR << 11), v_mask, 1,
        # dcl_output o0.xyzw
        _op_token(D3D10_SB_OPCODE_DCL_OUTPUT, 3), o_mask, 0,
        # mov o0.xyzw, v1.xyzw
        _op_token(D3D10_SB_OPCODE_MOV, 5), o_mask, 0, v_swz, 1,
        # ret
        _op_token(D3D10_SB_OPCODE_RET, 1),
    ]
    shdr = build_shdr_chunk(D3D10_SB_PIXEL_SHADER, 4, 0, body)
    return build_dxbc([(b"ISGN", isgn), (b"OSGN", osgn), (b"SHDR", shdr)])


# --- Independent parser & structural validator ---

def parse_and_validate_dxbc(blob: bytes, expected_stage: str) -> dict:
    """Parse a DXBC container from scratch and validate every structural rule."""
    if len(blob) < 32 or (len(blob) % 4) != 0:
        raise AssertionError(f"bad DXBC length {len(blob)}")
    magic = blob[:4]
    if magic != b"DXBC":
        raise AssertionError(f"bad magic {magic!r}")
    stored_hash = blob[4:20]
    computed_hash = compute_dxbc_checksum(blob)
    if stored_hash != computed_hash:
        raise AssertionError("DXBC MD5 checksum mismatch")

    ver_major, ver_minor, total_size, part_count = struct.unpack_from("<HHII", blob, 20)
    if (ver_major, ver_minor) != (1, 0):
        raise AssertionError(f"unexpected container version {ver_major}.{ver_minor}")
    if total_size != len(blob):
        raise AssertionError(f"size header {total_size} != {len(blob)}")

    offsets = struct.unpack_from(f"<{part_count}I", blob, 32)
    parts: dict[str, bytes] = {}
    for off in offsets:
        if off + 8 > len(blob) or (off % 4) != 0:
            raise AssertionError(f"invalid part offset {off}")
        fourcc = blob[off:off + 4].decode("ascii")
        psize, = struct.unpack_from("<I", blob, off + 4)
        if off + 8 + psize > len(blob) or (psize % 4) != 0:
            raise AssertionError(f"invalid part size {psize} for {fourcc}")
        parts[fourcc] = blob[off + 8:off + 8 + psize]

    for req in ("ISGN", "OSGN", "SHDR"):
        if req not in parts:
            raise AssertionError(f"missing required chunk {req}")

    def decode_sig(data: bytes) -> list[dict]:
        count, first_off = struct.unpack_from("<II", data, 0)
        if first_off != 8:
            raise AssertionError(f"unexpected sig offset {first_off}")
        elems = []
        for i in range(count):
            name_off, sem_idx, sys_val, comp, reg, mask, rw, pad = struct.unpack_from(
                "<IIIIIBBH", data, 8 + i * 24
            )
            if pad != 0:
                raise AssertionError(f"non-zero sig pad {pad}")
            nul = data.index(0, name_off)
            sem_name = data[name_off:nul].decode("ascii")
            elems.append({
                "name": sem_name,
                "index": sem_idx,
                "sysval": sys_val,
                "comp": comp,
                "reg": reg,
                "mask": mask,
                "rw_mask": rw,
            })
        return elems

    isgn = decode_sig(parts["ISGN"])
    osgn = decode_sig(parts["OSGN"])

    shdr = parts["SHDR"]
    dwords = struct.unpack(f"<{len(shdr) // 4}I", shdr)
    ver_tok, total_dwords = dwords[0], dwords[1]
    if total_dwords != len(dwords):
        raise AssertionError(f"SHDR dword count {total_dwords} != {len(dwords)}")
    prog_type = (ver_tok >> 16) & 0xFFFF
    sm_major = (ver_tok >> 4) & 0xF
    sm_minor = ver_tok & 0xF
    stage = {0: "ps", 1: "vs"}.get(prog_type, f"type_{prog_type}")
    if stage != expected_stage or (sm_major, sm_minor) != (4, 0):
        raise AssertionError(f"unexpected shader target {stage}_{sm_major}_{sm_minor}")

    disasm: list[str] = [f"{stage}_{sm_major}_{sm_minor}"]
    idx = 2
    saw_ret = False
    while idx < len(dwords):
        tok = dwords[idx]
        op = tok & 0x7FF
        inst_len = (tok >> 24) & 0x7F
        if inst_len == 0 or idx + inst_len > len(dwords):
            raise AssertionError(f"invalid instruction length {inst_len} at dword {idx}")
        ins = dwords[idx:idx + inst_len]
        if op == D3D10_SB_OPCODE_DCL_GLOBAL_FLAGS:
            assert inst_len == 1 and (tok & D3D10_SB_GLOBAL_FLAG_REFACTORING_ALLOWED)
            disasm.append("dcl_globalFlags refactoringAllowed")
        elif op == D3D10_SB_OPCODE_DCL_INPUT:
            assert inst_len == 3 and ins[1] == 0x001010F2
            disasm.append(f"dcl_input v{ins[2]}.xyzw")
        elif op == D3D10_SB_OPCODE_DCL_INPUT_PS:
            interp = (tok >> 11) & 0xF
            assert inst_len == 3 and interp == D3D10_SB_INTERPOLATION_LINEAR and ins[1] == 0x001010F2
            disasm.append(f"dcl_input_ps linear v{ins[2]}.xyzw")
        elif op == D3D10_SB_OPCODE_DCL_OUTPUT:
            assert inst_len == 3 and ins[1] == 0x001020F2
            disasm.append(f"dcl_output o{ins[2]}.xyzw")
        elif op == D3D10_SB_OPCODE_DCL_OUTPUT_SIV:
            assert inst_len == 4 and ins[1] == 0x001020F2 and ins[3] == D3D_NAME_POSITION
            disasm.append(f"dcl_output_siv o{ins[2]}.xyzw, position")
        elif op == D3D10_SB_OPCODE_MOV:
            assert inst_len == 5 and ins[1] == 0x001020F2 and ins[3] == 0x00101E46
            disasm.append(f"mov o{ins[2]}.xyzw, v{ins[4]}.xyzw")
        elif op == D3D10_SB_OPCODE_RET:
            assert inst_len == 1
            saw_ret = True
            disasm.append("ret")
        else:
            raise AssertionError(f"unexpected opcode 0x{op:x} at dword {idx}")
        idx += inst_len

    if not saw_ret:
        raise AssertionError("shader missing ret instruction")

    return {
        "stage": f"{stage}_{sm_major}_{sm_minor}",
        "size": len(blob),
        "dxbc_md5": stored_hash.hex(),
        "sha256": hashlib.sha256(blob).hexdigest(),
        "isgn": isgn,
        "osgn": osgn,
        "disasm": disasm,
    }


def format_c_array(name: str, data: bytes) -> str:
    lines = [f"static const unsigned char {name}[{len(data)}] = {{"]
    for i in range(0, len(data), 12):
        chunk = data[i:i + 12]
        hexes = ", ".join(f"0x{b:02X}u" for b in chunk)
        lines.append(f"    {hexes},")
    lines.append("};")
    return "\n".join(lines)


def generate_header(vs: bytes, ps: bytes, vs_info: dict, ps_info: dict) -> str:
    vs_dis = "\n".join(f" *   {line}" for line in vs_info["disasm"])
    ps_dis = "\n".join(f" *   {line}" for line in ps_info["disasm"])
    return (
        "/* SPDX-License-Identifier: MIT\n"
        " * Generated by tools/d3d11/gen_shaders.py -- do not hand-edit.\n"
        " * Checked Shader Model 4.0 (vs_4_0 / ps_4_0) DXBC containers for G7D11.EXE.\n"
        " *\n"
        f" * Vertex shader ({vs_info['stage']}, {vs_info['size']} bytes, dxbc_md5={vs_info['dxbc_md5']}):\n"
        f"{vs_dis}\n"
        " *\n"
        f" * Pixel shader ({ps_info['stage']}, {ps_info['size']} bytes, dxbc_md5={ps_info['dxbc_md5']}):\n"
        f"{ps_dis}\n"
        " */\n"
        "#ifndef G7D11_SHADERS_H\n"
        "#define G7D11_SHADERS_H\n\n"
        + format_c_array("g7d11_vs_4_0", vs)
        + "\n\n"
        + format_c_array("g7d11_ps_4_0", ps)
        + "\n\n#endif /* G7D11_SHADERS_H */\n"
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, help="Output C header path")
    parser.add_argument("--check", type=Path, help="Verify existing C header matches byte-for-byte")
    parser.add_argument("--dump-dir", type=Path, help="Optional directory to emit raw .dxbc blobs")
    args = parser.parse_args()

    vs = build_vertex_shader()
    ps = build_pixel_shader()
    vs_info = parse_and_validate_dxbc(vs, "vs")
    ps_info = parse_and_validate_dxbc(ps, "ps")

    # Verify VS OSGN -> PS ISGN linkage element-by-element.
    if len(vs_info["osgn"]) != len(ps_info["isgn"]):
        raise AssertionError("VS OSGN / PS ISGN element count mismatch")
    for vo, pi in zip(vs_info["osgn"], ps_info["isgn"]):
        for key in ("name", "index", "sysval", "comp", "reg", "mask"):
            if vo[key] != pi[key]:
                raise AssertionError(f"VS->PS linkage mismatch on {key}: {vo} vs {pi}")

    header = generate_header(vs, ps, vs_info, ps_info)
    if args.dump_dir is not None:
        args.dump_dir.mkdir(parents=True, exist_ok=True)
        (args.dump_dir / "vs_4_0.dxbc").write_bytes(vs)
        (args.dump_dir / "ps_4_0.dxbc").write_bytes(ps)

    if args.out is not None:
        args.out.write_text(header, encoding="ascii")
    if args.check is not None:
        existing = args.check.read_text(encoding="ascii")
        if existing != header:
            print("ERROR: g7d11_shaders.h is out of date with gen_shaders.py", file=sys.stderr)
            return 1

    print(
        f"shaders_ok=1 vs_bytes={len(vs)} vs_md5={vs_info['dxbc_md5']} "
        f"ps_bytes={len(ps)} ps_md5={ps_info['dxbc_md5']}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
