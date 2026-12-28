#!/usr/bin/env python3
"""Complete De-SecuROM & Clean PE Builder for Westward (2007, Sandlot, v1.03 Encore).

Pipeline:
  1. Unpack Westward.exe (Fairlight LZMA1 repack of SecuROM 7 PA) via Unicorn
     up to OEP 0x004CBAB8 (or reuse cached image.bin + imports.json).
  2. Resolve all 1,886 SecuROM function redirects (ff 25 [0x00D65594..0x00D746CC]):
     - 301 pre-resolved in Fairlight's dump
     - 1,585 lazy lookup stubs in 0x00DD0000..0x00E0FFFF resolved via Unicorn
     Patch every site in-place in .text to `E9 <rel32>; 90`.
  3. Resolve all 84 SecuROM key-record `0x007AFA20` call sites across .text, .text2, .text3:
     - 80 obfuscated IAT calls -> `FF 15 <iat_va>; [E9 <ret>]; 90...`
     - 4 tiny virtualized struct-init/copy blocks -> `E8 <helper>; E9 <ret>; 90...`
       with verified native x86 helpers placed in padding at 0x00DD0000.
  4. Resolve all 184 Idiom E encrypted calls (`push ret_base ... xchg [esp], reg; add [esp+4], delta; ret`)
     via Unicorn -> patch in-place to `68 <ret_va> E9 <rel32_tgt>; 90...` (eliminating all
     `dec [0xe0xxxx]` anti-tamper counters!).
  5. Pre-classify all 230 Idiom F (`0x53c980/c9e0/cb90/cc20/ddf0` -> `0x007D53B9`) descriptors
     into `securom_f_table.json` so runtime hooks execute them in O(1) with zero SecuROM code.
  6. Emit a clean 7-section PE (~4.2 MB, dropping ~69 MB of SecuROM/Fairlight junk) preserving native VAs:
       .text   0x00401000..0x004F4000  ( 972 KB, RX)
       .rdata  0x004F4000..0x00520000  ( 176 KB, R, IAT at 0x004F4000..0x004F4378)
       .data   0x00520000..0x0052F000  (  60 KB, RW)
       .sdata  0x00D60000..0x00D74000  (  80 KB, RW — SecuROM constant/data table)
       .text2  0x00D74000..0x00DD1000  ( 372 KB, RX — Pool A + 4 synthesized helpers)
       .text3  0x03F09000..0x04163000  (1584 KB, RX — Pool B)
       .idata  0x04163000+             (reconstructed import table, 214 imports / 9 DLLs)
"""
from __future__ import annotations

import argparse
import json
import re
import struct
import sys
from pathlib import Path

import pefile
from unicorn import UC_ARCH_X86, UC_HOOK_CODE, UC_HOOK_MEM_WRITE, UC_MODE_32, Uc, UcError
from unicorn.x86_const import (
    UC_X86_REG_CS,
    UC_X86_REG_DS,
    UC_X86_REG_EAX,
    UC_X86_REG_EBP,
    UC_X86_REG_EBX,
    UC_X86_REG_ECX,
    UC_X86_REG_EDI,
    UC_X86_REG_EDX,
    UC_X86_REG_EIP,
    UC_X86_REG_ES,
    UC_X86_REG_ESI,
    UC_X86_REG_ESP,
    UC_X86_REG_FS,
    UC_X86_REG_GDTR,
    UC_X86_REG_SS,
)

IB = 0x00400000
OEP = 0x000CBAB8
FILE_ALIGN = 0x200
SECT_ALIGN = 0x1000

TEXT_RVA, TEXT_END = 0x00001000, 0x000F4000
RDATA_RVA, RDATA_END = 0x000F4000, 0x00120000
DATA_RVA, DATA_END = 0x00120000, 0x0012F000
SDATA_RVA, SDATA_END = 0x00960000, 0x00974000  # 0x00D60000..0x00D74000 (80 KB)
TEXT2_RVA, TEXT2_END = 0x00974000, 0x009D1000  # 0x00D74000..0x00DD1000 (Pool A + 4KB helpers)
TEXT3_RVA, TEXT3_END = 0x03B09000, 0x03D63000  # 0x03F09000..0x04163000 (Pool B)
IDATA_RVA = 0x03D63000                         # 0x04163000+
HELPERS_VA = IB + 0x009D0000                   # 0x00DD0000

DEFAULT_EXE = Path("/data/data/com.termux/files/home/projects/westward-1/Westward/Westward.exe")
DEFAULT_CACHE = Path("/data/data/com.termux/files/usr/tmp/opencode/wwu")
DEFAULT_OUT = Path("/data/data/com.termux/files/home/projects/westward-1/recomp")


def al(v: int, a: int) -> int:
    return (v + a - 1) // a * a


def unpack_westward_exe(exe_path: Path) -> tuple[bytes, list[list]]:
    """Run Fairlight's LZMA1 stub under Unicorn up to OEP and return (image_bytes, imports)."""
    data = exe_path.read_bytes()
    pe = pefile.PE(data=data)
    entry_va = IB + pe.OPTIONAL_HEADER.AddressOfEntryPoint
    oep_va = IB + OEP

    orig_slots: dict[int, tuple[str, str]] = {}
    for e in pe.DIRECTORY_ENTRY_IMPORT:
        dll = e.dll.decode("latin1")
        for imp in e.imports:
            fn = imp.name.decode("latin1") if imp.name else f"#{imp.ordinal}"
            orig_slots[imp.address] = (dll, fn)

    mu = Uc(UC_ARCH_X86, UC_MODE_32)
    mu.mem_map(IB, 0x4A00000)
    mu.mem_write(IB, data[:0x1000])
    for s in pe.sections:
        raw = s.get_data()
        if raw:
            mu.mem_write(IB + s.VirtualAddress, raw)

    mu.mem_map(0x20000000, 0x200000)
    mu.reg_write(UC_X86_REG_ESP, 0x20180000)

    thunk_base = 0x50000000
    mu.mem_map(thunk_base, 0x10000)
    mu.mem_write(thunk_base, b"\xc3" * 0x10000)
    names: dict[tuple[str, str], int] = {}
    rev_names: dict[int, tuple[str, str]] = {}
    nxt = [0]

    def thunk_for(k: tuple[str, str]) -> int:
        if k not in names:
            addr = thunk_base + nxt[0]
            names[k] = addr
            rev_names[addr] = k
            nxt[0] += 16
        return names[k]

    for va, pair in orig_slots.items():
        mu.mem_write(va, struct.pack("<I", thunk_for(pair)))

    def cstr(a: int) -> str:
        out = bytearray()
        while len(out) < 256:
            b = mu.mem_read(a, 1)[0]
            if b == 0:
                break
            out.append(b)
            a += 1
        return out.decode("latin1")

    loaded: dict[int, str] = {}
    resolved_imports: list[list] = []

    def hook_api(uc: Uc, addr: int, size: int, ud) -> None:
        k = rev_names.get(addr)
        if k is None:
            return
        _, fn = k
        esp = uc.reg_read(UC_X86_REG_ESP)

        def arg(i: int) -> int:
            return struct.unpack("<I", uc.mem_read(esp + 4 + 4 * i, 4))[0]

        ea = 0
        n = 0
        if fn == "LoadLibraryA":
            nm = cstr(arg(0))
            ea = 0x60000000 + len(loaded) * 0x10000
            loaded[ea] = nm
            n = 1
        elif fn == "GetProcAddress":
            h = arg(0)
            p = arg(1)
            nm = cstr(p) if p > 0x10000 else f"#{p}"
            dll = loaded.get(h, "?")
            ea = thunk_for((dll, nm))
            n = 2
            resolved_imports.append([dll, nm, uc.reg_read(UC_X86_REG_EBX)])
        elif fn == "VirtualProtect":
            if arg(3):
                uc.mem_write(arg(3), struct.pack("<I", 4))
            ea = 1
            n = 4
        else:
            uc.emu_stop()
            return
        ret = struct.unpack("<I", uc.mem_read(esp, 4))[0]
        uc.reg_write(UC_X86_REG_EAX, ea)
        uc.reg_write(UC_X86_REG_ESP, esp + 4 + 4 * n)
        uc.reg_write(UC_X86_REG_EIP, ret)

    mu.hook_add(UC_HOOK_CODE, hook_api, begin=thunk_base, end=thunk_base + 0x10000)
    reached = [False]
    mu.hook_add(UC_HOOK_CODE, lambda u, a, s, d: (reached.__setitem__(0, True), u.emu_stop()), begin=oep_va, end=oep_va)

    print(f"[unpack] Running Unicorn from {hex(entry_va)} -> OEP {hex(oep_va)}...", flush=True)
    mu.emu_start(entry_va, 0)
    if not reached[0]:
        raise RuntimeError(f"Unicorn did not reach OEP {hex(oep_va)} (stopped at {hex(mu.reg_read(UC_X86_REG_EIP))})")
    img_bytes = bytes(mu.mem_read(IB, 0x4A00000))
    print(f"[unpack] Reached OEP! Recovered {len(resolved_imports)} imports.", flush=True)
    return img_bytes, resolved_imports


def make_gdt_unicorn(img: bytes) -> Uc:
    """Create a 32-bit Unicorn instance with flat CS/DS/ES/SS and FS->TEB->PEB->ImageBase."""
    mu = Uc(UC_ARCH_X86, UC_MODE_32)
    mu.mem_map(IB, 0x4A00000)
    mu.mem_write(IB, img)

    teb = 0x7FFDF000
    peb = 0x7FFDE000
    gdt_va = 0x7FFD0000
    mu.mem_map(0x7FFD0000, 0x20000)
    mu.mem_write(teb + 0x18, struct.pack("<I", teb))
    mu.mem_write(teb + 0x30, struct.pack("<I", peb))
    mu.mem_write(peb + 0x08, struct.pack("<I", IB))

    def gdt_entry(base: int, limit: int, access: int, flags: int) -> bytes:
        e = (
            (limit & 0xFFFF)
            | ((base & 0xFFFFFF) << 16)
            | (access << 40)
            | (((limit >> 16) & 0xF) << 48)
            | (flags << 52)
            | (((base >> 24) & 0xFF) << 56)
        )
        return struct.pack("<Q", e)

    gdt = (
        b"\x00" * 8
        + gdt_entry(0, 0xFFFFF, 0x9A, 0xC)
        + gdt_entry(0, 0xFFFFF, 0x92, 0xC)
        + gdt_entry(teb, 0xFFF, 0x92, 0x4)
    )
    mu.mem_write(gdt_va, gdt)
    mu.reg_write(UC_X86_REG_GDTR, (0, gdt_va, len(gdt) - 1, 0))
    mu.reg_write(UC_X86_REG_CS, 0x08)
    mu.reg_write(UC_X86_REG_DS, 0x10)
    mu.reg_write(UC_X86_REG_ES, 0x10)
    mu.reg_write(UC_X86_REG_SS, 0x10)
    mu.reg_write(UC_X86_REG_FS, 0x18)
    mu.mem_map(0x20000000, 0x200000)
    return mu


def build_devirt_helpers() -> dict[int, bytes]:
    """Assemble the 4 tiny verified SecuROM-virtualized struct-init/copy blocks as clean native x86."""
    helpers: dict[int, bytes] = {}

    b1 = bytearray()
    for off in list(range(0x04, 0x44, 4)) + [0x6C, 0x70, 0x74]:
        b1 += bytes([0x89, 0x7E, off])
    b1 += b"\xc3"
    helpers[0x00D75015] = bytes(b1)

    b2 = bytearray()
    for k in range(7):
        b2 += b"\x89\x9e" + struct.pack("<I", 0x280 + k * 0x40)
    for k in range(8):
        b2 += bytes([0x8B, 0x50, 0x48 + k * 4])
        b2 += b"\x89\x96" + struct.pack("<I", 0x288 + k * 0x40)
    b2 += bytes([0x8B, 0x48, 0x5C, 0x8B, 0x50, 0x60, 0x8B, 0x40, 0x64, 0xC3])
    helpers[0x00DAC820] = bytes(b2)

    b3 = bytearray()
    for off in range(0x00, 0x24, 4):
        if off == 0:
            b3 += b"\x8b\x07\x89\x06"
        else:
            b3 += bytes([0x8B, 0x47, off, 0x89, 0x46, off])
    b3 += bytes([0x8B, 0x47, 0x18, 0x8B, 0x57, 0x20, 0x8D, 0x4F, 0x28, 0xC3])
    helpers[0x04122008] = bytes(b3)

    b4 = bytearray()
    for off in range(0x38, 0x64, 4):
        b4 += bytes([0x8B, 0x47, off, 0x89, 0x46, off])
    b4 += bytes([0x8B, 0x4F, 0x58, 0x8B, 0x57, 0x5C, 0x8B, 0x47, 0x60, 0xC3])
    helpers[0x0412203D] = bytes(b4)

    return helpers


def classify_idiom_f(mu: Uc, bufs: list[bytes]) -> list[dict]:
    """Classify all Idiom F (0x007D53B9) descriptors into exact O(1) ops."""
    descs: set[int] = set()
    for buf in bufs:
        for m in re.finditer(rb"\x68(....)", buf, re.DOTALL):
            v = struct.unpack("<I", m.group(1))[0]
            if 0x00D6A000 <= v < 0x00D72630:
                nxt = buf[m.end() : m.end() + 64]
                if re.search(rb"(?:\xff[\xd0-\xd7]|\xeb\xff|\xe8|\xe9)", nxt):
                    descs.add(v)

    def rol32(x: int, n: int) -> int:
        return ((x << n) | (x >> (32 - n))) & 0xFFFFFFFF if n else x

    def ror32(x: int, n: int) -> int:
        return ((x >> n) | (x << (32 - n))) & 0xFFFFFFFF if n else x

    def sar32(x: int, n: int) -> int:
        return ((x if x < 0x80000000 else x - 0x100000000) >> n) & 0xFFFFFFFF

    def classify_word(pairs: list[tuple[int, int]]) -> tuple[str, int]:
        xs = [p[0] for p in pairs]
        ys = [p[1] for p in pairs]
        if all(y == ys[0] for y in ys):
            return ("set", ys[0])
        d_add = (ys[0] - xs[0]) & 0xFFFFFFFF
        if all(((x + d_add) & 0xFFFFFFFF) == y for x, y in pairs):
            return ("add", d_add)
        d_xor = xs[0] ^ ys[0]
        if all((x ^ d_xor) == y for x, y in pairs):
            return ("xor", d_xor)
        d_neg = (ys[0] + xs[0]) & 0xFFFFFFFF
        if all(((d_neg - x) & 0xFFFFFFFF) == y for x, y in pairs):
            return ("neg_add", d_neg)
        for n in range(1, 32):
            if all(((x << n) & 0xFFFFFFFF) == y for x, y in pairs):
                return ("shl", n)
            if all((x >> n) == y for x, y in pairs):
                return ("shr", n)
            if all(sar32(x, n) == y for x, y in pairs):
                return ("sar", n)
            if all(rol32(x, n) == y for x, y in pairs):
                return ("rol", n)
            if all(ror32(x, n) == y for x, y in pairs):
                return ("ror", n)
        raise RuntimeError(f"Unclassified Idiom F word transform: {pairs}")

    # Map a 1 MB probe arena so Idiom F struct-field writes at ANY offset (e.g. +0x30, +0xCEC) are captured!
    PROBE_BASE = 0x30000000
    PROBE_SIZE = 0x100000
    PTR = 0x30080000
    mu.mem_map(PROBE_BASE, PROBE_SIZE)
    writes: list[tuple[int, int]] = []

    def on_write(uc, access, addr, size, val, user):
        if PROBE_BASE <= addr < PROBE_BASE + PROBE_SIZE:
            writes.append((addr - PTR, size))

    hk = mu.hook_add(UC_HOOK_MEM_WRITE, on_write)
    entries: list[dict] = []
    for d in sorted(descs):
        # First pass: discover which offset (if any) this descriptor writes
        writes.clear()
        mu.reg_write(UC_X86_REG_ESP, 0x20180000)
        mu.mem_write(0x20180000, struct.pack("<III", 0xDEAD0001, d, PTR))
        mu.emu_start(0x007D53B9, 0xDEAD0001, count=50000)
        eax0 = mu.reg_read(UC_X86_REG_EAX)
        unique_writes = sorted(set(writes))
        if not unique_writes:
            entries.append({"desc": hex(d), "eax": hex(eax0), "op": "none", "off": 0, "imm": "0x0"})
            continue
        if len(unique_writes) != 1 or unique_writes[0][1] != 4:
            raise RuntimeError(f"Unsupported Idiom F write pattern for {hex(d)}: {unique_writes}")
        off = unique_writes[0][0]
        target_va = PTR + off
        pairs: list[tuple[int, int]] = []
        for fill in (0x00000000, 0x11223344, 0x85667788):
            mu.mem_write(target_va, struct.pack("<I", fill))
            mu.reg_write(UC_X86_REG_ESP, 0x20180000)
            mu.mem_write(0x20180000, struct.pack("<III", 0xDEAD0001, d, PTR))
            mu.emu_start(0x007D53B9, 0xDEAD0001, count=50000)
            assert mu.reg_read(UC_X86_REG_EAX) == eax0
            out_val = struct.unpack("<I", mu.mem_read(target_va, 4))[0]
            pairs.append((fill, out_val))
        op_name, op_imm = classify_word(pairs)
        entries.append({"desc": hex(d), "eax": hex(eax0), "op": op_name, "off": off, "imm": hex(op_imm)})
    mu.hook_del(hk)
    return entries


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=DEFAULT_EXE, help="Path to packed Westward.exe")
    parser.add_argument("--cache", type=Path, default=DEFAULT_CACHE, help="Optional dir with cached image.bin + imports.json")
    parser.add_argument("--out", type=Path, default=DEFAULT_OUT, help="Output dir for Westward_unpacked.exe & manifests")
    parser.add_argument("--force-unpack", action="store_true", help="Ignore cached image.bin and unpack Westward.exe fresh")
    args = parser.parse_args()

    cache_img = args.cache / "image.bin"
    cache_imp = args.cache / "imports.json"
    if not args.force_unpack and cache_img.is_file() and cache_imp.is_file():
        print(f"[load] Using cached {cache_img}", flush=True)
        img = cache_img.read_bytes()
        imp = json.loads(cache_imp.read_text())
    else:
        img, imp = unpack_westward_exe(args.exe)

    iat_set = {slot for _, _, slot in imp}
    thunk_to_iat = {struct.unpack_from("<I", img, slot - IB)[0]: (dll, name, slot) for dll, name, slot in imp}

    def in_clean_code(va: int) -> bool:
        rva = va - IB
        return (TEXT_RVA <= rva < TEXT_END) or (TEXT2_RVA <= rva < TEXT2_END) or (TEXT3_RVA <= rva < TEXT3_END)

    # --- 1. Resolve all 1,886 non-IAT ff 25 redirects in .text
    direct_redirects: list[tuple[int, int]] = []
    lazy_stubs: list[tuple[int, int]] = []
    for m in re.finditer(b"\xff\x25", img[TEXT_RVA:TEXT_END]):
        rva = TEXT_RVA + m.start()
        slot_va = struct.unpack_from("<I", img, rva + 2)[0]
        if IB <= slot_va < IB + len(img) and slot_va not in iat_set:
            val = struct.unpack_from("<I", img, slot_va - IB)[0]
            if 0x00DD0000 <= val < 0x00E10000:
                lazy_stubs.append((IB + rva, val))
            else:
                direct_redirects.append((IB + rva, val))

    print(f"[securom] Resolving {len(direct_redirects)} pre-resolved + {len(lazy_stubs)} lazy ff25 redirects...", flush=True)
    mu = make_gdt_unicorn(img)
    res_target: list[int | None] = [None]
    step_count = [0]

    def hook_ret4(uc: Uc, addr: int, size: int, ud) -> None:
        step_count[0] += 1
        if addr == 0x0457A769:
            esp = uc.reg_read(UC_X86_REG_ESP)
            res_target[0] = struct.unpack("<I", uc.mem_read(esp, 4))[0]
            uc.emu_stop()
        elif step_count[0] > 30000:
            res_target[0] = None
            uc.emu_stop()

    h_ret4 = mu.hook_add(UC_HOOK_CODE, hook_ret4)
    resolved_redirects: list[tuple[int, int]] = list(direct_redirects)
    for site_va, stub_va in lazy_stubs:
        res_target[0] = None
        step_count[0] = 0
        mu.reg_write(UC_X86_REG_ESP, 0x20180000)
        mu.mem_write(0x20180000, struct.pack("<I", 0xDEAD0001))
        try:
            mu.emu_start(stub_va, 0xDEAD0001)
        except UcError:
            pass
        if res_target[0] is None or not in_clean_code(res_target[0]):
            raise RuntimeError(f"Failed to resolve redirect {hex(site_va)} -> {hex(stub_va)} (got {res_target[0]})")
        resolved_redirects.append((site_va, res_target[0]))
    mu.hook_del(h_ret4)
    print(f"[securom] Resolved {len(lazy_stubs)}/{len(lazy_stubs)} lazy redirects (0 failures).", flush=True)

    # Commit all lazy-decrypted .sdata (4,210B) and .text2 (1,498B) writes produced by 0x7AFA20!
    img = bytes(mu.mem_read(IB, 0x4A00000))

    # --- 2. Slice clean sections
    text = bytearray(img[TEXT_RVA:TEXT_END])
    rdata = bytearray(img[RDATA_RVA:RDATA_END])
    data_sec = bytearray(img[DATA_RVA:DATA_END])
    sdata = bytearray(img[SDATA_RVA:SDATA_END])
    text2 = bytearray(img[TEXT2_RVA : TEXT2_END - 0x1000]) + bytearray(0x1000)
    text3 = bytearray(img[TEXT3_RVA:TEXT3_END])

    def write_va(va: int, patch: bytes) -> None:
        rva = va - IB
        if TEXT_RVA <= rva < TEXT_END:
            text[rva - TEXT_RVA : rva - TEXT_RVA + len(patch)] = patch
        elif TEXT2_RVA <= rva < TEXT2_END:
            text2[rva - TEXT2_RVA : rva - TEXT2_RVA + len(patch)] = patch
        elif TEXT3_RVA <= rva < TEXT3_END:
            text3[rva - TEXT3_RVA : rva - TEXT3_RVA + len(patch)] = patch
        else:
            raise ValueError(f"write_va out of clean code range: {hex(va)}")

    for site_va, tgt_va in resolved_redirects:
        rel = (tgt_va - (site_va + 5)) & 0xFFFFFFFF
        write_va(site_va, b"\xe9" + struct.pack("<I", rel) + b"\x90")

    # --- 3. Place the 4 synthesized x86 helpers at HELPERS_VA (0x00DD0000)
    devirt_helpers = build_devirt_helpers()
    helper_vas: dict[int, int] = {}
    h_cur = HELPERS_VA
    for site_start, code in devirt_helpers.items():
        helper_vas[site_start] = h_cur
        write_va(h_cur, code)
        h_cur = al(h_cur + len(code), 16)

    # --- 4. Resolve & patch ALL 84 SecuROM key-record `0x007AFA20` sites
    key_sites: list[tuple[int, int]] = []
    for lo, hi in [(TEXT_RVA, TEXT_END), (TEXT2_RVA, TEXT2_END - 0x1000), (TEXT3_RVA, TEXT3_END)]:
        buf = img[lo:hi]
        for m in re.finditer(rb"\x68(....)", buf, re.DOTALL):
            kv = struct.unpack("<I", m.group(1))[0]
            if 0x00401000 <= kv < 0x004F4000:
                koff = kv - IB
                if img[koff + 4 : koff + 16] == b"\x00" * 12 and img[koff : koff + 4] != b"\x00" * 4:
                    key_sites.append((IB + lo + m.start(), kv))

    print(f"[securom] Resolving {len(key_sites)} key-record 0x7AFA20 sites...", flush=True)
    patched_key_iat = 0
    patched_key_helper = 0
    for va, kv in key_sites:
        chunk = img[va - IB : va - IB + 64]
        start = va - 5 if (img[va - IB - 5] == 0x68 and b"\x81\x74\x24\x08" in chunk[:15]) else va

        if va in helper_vas:
            # 15 or 16 bytes: push key; push ret; (jmp 7afa20 | push 7afa20; ret)
            ret_va = struct.unpack_from("<I", chunk, 6)[0]
            site_len = 16 if chunk[10:16] == b"\x68\x20\xfa\x7a\x00\xc3" else 15
            hva = helper_vas[va]
            rel_call = (hva - (va + 5)) & 0xFFFFFFFF
            rel_jmp = (ret_va - (va + 10)) & 0xFFFFFFFF
            patch = (b"\xe8" + struct.pack("<I", rel_call) + b"\xe9" + struct.pack("<I", rel_jmp)).ljust(site_len, b"\x90")
            write_va(va, patch)
            patched_key_helper += 1
            continue

        # Determine site end & ret_va
        if chunk[5] == 0x68 and chunk[10:16] == b"\x68\x20\xfa\x7a\x00\xc3":
            ret_va = struct.unpack_from("<I", chunk, 6)[0]
            end_va = va + 16
        elif chunk[5] == 0x68 and chunk[10] == 0xE9 and ((va + 15 + struct.unpack_from("<i", chunk, 11)[0]) & 0xFFFFFFFF) == 0x007AFA20:
            ret_va = struct.unpack_from("<I", chunk, 6)[0]
            end_va = va + 15
        else:
            m_call = re.search(rb"(?:\xeb\xff[\xd0-\xd7]|\xff[\xd0-\xd7])", chunk[5:60])
            if not m_call:
                raise RuntimeError(f"Could not find call end for key site {hex(va)}")
            end_va = va + 5 + m_call.end()
            ret_va = end_va

        # Resolve IAT target directly by invoking 0x007AFA20 with [esp]=ret_va, [esp+4]=kv
        mu_i = make_gdt_unicorn(img)
        mu_i.reg_write(UC_X86_REG_ESP, 0x20180000)
        mu_i.mem_write(0x20180000, struct.pack("<II", ret_va, kv))
        try:
            mu_i.emu_start(0x007AFA20, ret_va, count=50000)
        except UcError:
            pass
        eip = mu_i.reg_read(UC_X86_REG_EIP)
        if eip not in thunk_to_iat:
            raise RuntimeError(f"Key site {hex(va)} (key={hex(kv)}) did not resolve to IAT (eip={hex(eip)})")
        _, _, iat_va = thunk_to_iat[eip]
        site_len = end_va - start
        if ret_va == end_va:
            # 6-byte `call dword ptr [iat_va]` + NOPs
            patch = (b"\xff\x15" + struct.pack("<I", iat_va)).ljust(site_len, b"\x90")
        else:
            # 6-byte `call dword ptr [iat_va]` + 5-byte `jmp rel32_ret` + NOPs
            rel_jmp = (ret_va - (start + 11)) & 0xFFFFFFFF
            patch = (b"\xff\x15" + struct.pack("<I", iat_va) + b"\xe9" + struct.pack("<I", rel_jmp)).ljust(site_len, b"\x90")
        write_va(start, patch)
        patched_key_iat += 1
    print(f"[securom] Patched {patched_key_iat} IAT + {patched_key_helper} helper key-record sites (0 failures).", flush=True)

    # --- 5. Resolve & patch ALL Idiom E encrypted calls (`... add [esp+4], delta; ret`, both xchg and 3-XOR-swap variants)
    SF_HELPERS = (0x0053C980, 0x0053C9E0, 0x0053CB90, 0x0053CC20, 0x0053DDF0)
    idiom_e_count = 0
    idiom_e_targets: set[int] = set()
    mu_e = make_gdt_unicorn(img)
    for lo, hi in [(TEXT_RVA, TEXT_END), (TEXT2_RVA, TEXT2_END - 0x1000), (TEXT3_RVA, TEXT3_END)]:
        buf = img[lo:hi]
        for m in re.finditer(rb"\x81\x44\x24\x04(....)(.{0,8}?)\xc3", buf, re.DOTALL):
            add_va = IB + lo + m.start()
            ret_insn_va = IB + lo + m.end() - 1
            delta = struct.unpack("<I", m.group(1))[0]
            cands = []
            for back in range(6, 140):
                p = m.start() - back
                if p >= 0 and buf[p] == 0x68:
                    rb = struct.unpack_from("<I", buf, p + 1)[0]
                    rv = (rb + delta) & 0xFFFFFFFF
                    if ret_insn_va + 1 <= rv <= ret_insn_va + 64:
                        cands.append((IB + lo + p, rv))
            if not cands:
                raise RuntimeError(f"Idiom E at {hex(add_va)}: could not locate push ret_base")
            start_va, ret_va = cands[-1]
            mu_e.mem_write(0x2017FF00, b"\x00" * 0x200)
            mu_e.reg_write(UC_X86_REG_ESP, 0x20180000)
            mu_e.emu_start(start_va, ret_insn_va, count=1000)
            if mu_e.reg_read(UC_X86_REG_EIP) != ret_insn_va:
                raise RuntimeError(f"Idiom E at {hex(start_va)} stopped early at {hex(mu_e.reg_read(UC_X86_REG_EIP))}")
            esp = mu_e.reg_read(UC_X86_REG_ESP)
            tgt, rv_got = struct.unpack("<II", mu_e.mem_read(esp, 8))
            if rv_got != ret_va or (not in_clean_code(tgt) and tgt not in SF_HELPERS):
                raise RuntimeError(f"Idiom E at {hex(start_va)} invalid result tgt={hex(tgt)} rv={hex(rv_got)} exp={hex(ret_va)}")
            site_len = (ret_insn_va + 1) - start_va
            assert site_len >= 10
            if tgt in SF_HELPERS:
                # Emit `call rel32_tgt; jmp rel32_ret; nop...` so lift.py doesn't tail-return out of caller!
                rel_call = (tgt - (start_va + 5)) & 0xFFFFFFFF
                rel_jmp = (ret_va - (start_va + 10)) & 0xFFFFFFFF
                patch = (b"\xe8" + struct.pack("<I", rel_call) + b"\xe9" + struct.pack("<I", rel_jmp)).ljust(site_len, b"\x90")
            else:
                # Patch cleanly to `push ret_va; jmp rel32_tgt; nop...` (lifted directly by lift.py peephole B!)
                rel_jmp = (tgt - (start_va + 10)) & 0xFFFFFFFF
                patch = (b"\x68" + struct.pack("<I", ret_va) + b"\xe9" + struct.pack("<I", rel_jmp)).ljust(site_len, b"\x90")
            write_va(start_va, patch)
            if in_clean_code(tgt):
                idiom_e_targets.add(tgt)
            idiom_e_count += 1
    print(f"[securom] Patched {idiom_e_count}/{idiom_e_count} Idiom E encrypted calls (0 failures).", flush=True)

    # --- 6A. Neutralize all `eb ff d0..d7` overlapping anti-disassembly jumps -> `90 ff d0..d7`
    ebff_count = 0
    for sec_buf in (text, text2, text3):
        for m in re.finditer(rb"\xeb\xff[\xd0-\xd7]", sec_buf):
            sec_buf[m.start()] = 0x90
            ebff_count += 1
    print(f"[securom] Neutralized {ebff_count} overlapping 'eb ff d0..d7' jumps.", flush=True)

    # --- 6B. Neutralize all `push X; ...; add [esp], delta; ...; (jmp 0x53xxxx | push reg; ret)` Idiom F call wrappers
    addesp_count = 0
    SF_HELPERS = (0x0053C980, 0x0053C9E0, 0x0053CB90, 0x0053CC20, 0x0053DDF0)
    for sec_buf, sec_rva in ((text, TEXT_RVA), (text2, TEXT2_RVA), (text3, TEXT3_RVA)):
        for m in re.finditer(rb"\x81\x04\x24(....)", sec_buf, re.DOTALL):
            x_off = m.start()
            x_va = IB + sec_rva + x_off
            delta = struct.unpack("<i", m.group(1))[0]
            if not (8 <= delta <= 64):
                continue
            # Case 1: direct `e9 <rel32>` to 0x53xxxx inside [x_off+7 .. x_off+delta)
            tgt_va = None
            ret_insn_off = None
            for p in range(x_off + 7, min(len(sec_buf) - 5, x_off + delta)):
                if sec_buf[p] == 0xE9:
                    rel = struct.unpack_from("<i", sec_buf, p + 1)[0]
                    cand = (IB + sec_rva + p + 5 + rel) & 0xFFFFFFFF
                    if cand in SF_HELPERS:
                        tgt_va = cand
                        break
            # Case 2: `push reg; ...; ret` (`c3`) within 16 bytes after `add [esp], delta`
            if tgt_va is None:
                c3 = sec_buf.find(b"\xc3", x_off + 7, min(len(sec_buf), x_off + 20))
                if c3 >= 0:
                    ret_insn_off = c3
            if tgt_va is None and ret_insn_off is None:
                continue
            # Find preceding `push <va_push>` (`68 <va_push>`) where va_push + delta lands right after jmp/ret
            p_off = -1
            va_push = 0
            ret_va = 0
            min_rv = (IB + sec_rva + ret_insn_off + 1) if ret_insn_off is not None else (x_va + 7)
            max_rv = min_rv + 64
            for back in range(5, 80):
                p = x_off - back
                if p >= 0 and sec_buf[p] == 0x68:
                    vp = struct.unpack_from("<I", sec_buf, p + 1)[0]
                    rv = (vp + delta) & 0xFFFFFFFF
                    if min_rv <= rv <= max_rv and (IB + sec_rva + p) < vp <= x_va:
                        # Handle `push X; push X; ret` where the first push is 5 bytes earlier!
                        if p >= 5 and sec_buf[p - 5 : p] == sec_buf[p : p + 5]:
                            p -= 5
                        p_off = p
                        va_push = vp
                        ret_va = rv
                        break
            if p_off < 0:
                raise RuntimeError(f"Could not find preceding push for add [esp], delta wrapper at {hex(x_va)}")
            start_va = IB + sec_rva + p_off
            if tgt_va is None:
                # Emulate start_va .. ret_insn_va in Unicorn to recover exact 0x53xxxx target!
                ret_insn_va = IB + sec_rva + ret_insn_off
                mu_e.mem_write(0x2017FF00, b"\x00" * 0x200)
                mu_e.reg_write(UC_X86_REG_ESP, 0x20180000)
                mu_e.emu_start(start_va, ret_insn_va, count=1000)
                if mu_e.reg_read(UC_X86_REG_EIP) != ret_insn_va:
                    raise RuntimeError(f"add [esp] wrapper at {hex(start_va)} stopped early at {hex(mu_e.reg_read(UC_X86_REG_EIP))}")
                esp = mu_e.reg_read(UC_X86_REG_ESP)
                tgt_got, rv_got = struct.unpack("<II", mu_e.mem_read(esp, 8))
                if rv_got != ret_va or tgt_got not in SF_HELPERS:
                    raise RuntimeError(f"add [esp] wrapper at {hex(start_va)} bad tgt={hex(tgt_got)} rv={hex(rv_got)} exp={hex(ret_va)}")
                tgt_va = tgt_got
                end_off = ret_insn_off + 1
            else:
                end_off = (ret_va - IB) - sec_rva
            site_len = end_off - p_off
            assert site_len >= 10
            # Emit `call rel32_tgt; jmp rel32_ret; nop...` so lift.py calls 0x53xxxx and jumps cleanly to ret_va!
            rel_call = (tgt_va - (start_va + 5)) & 0xFFFFFFFF
            rel_jmp = (ret_va - (start_va + 10)) & 0xFFFFFFFF
            patch = (b"\xe8" + struct.pack("<I", rel_call) + b"\xe9" + struct.pack("<I", rel_jmp)).ljust(site_len, b"\x90")
            sec_buf[p_off:end_off] = patch
            addesp_count += 1
    print(f"[securom] Neutralized {addesp_count} 'add [esp], delta' Idiom F call wrappers.", flush=True)

    # --- 6C. Neutralize all Idiom G obfuscated jumps (`push reg; [pushfd]; ...; (xchg|3xor) [esp(+4)], reg; [popfd]; ret`)
    idiom_g_count = 0
    idiom_g_targets: set[int] = set()
    IDIOM_G_PATS = [
        (rb"\x87([\x04\x0c\x14\x1c\x2c\x34\x3c])\x24\xc3", False),
        (rb"\x87([\x44\x4c\x54\x5c\x6c\x74\x7c])\x24\x04\x9d\xc3", True),
        (rb"\x31([\x04\x0c\x14\x1c\x2c\x34\x3c])\x24.{0,6}?\x33[\x04\x0c\x14\x1c\x2c\x34\x3c]\x24\xc3", False),
        (rb"\x31([\x44\x4c\x54\x5c\x6c\x74\x7c])\x24\x04.{0,6}?\x33[\x44\x4c\x54\x5c\x6c\x74\x7c]\x24\x04\x9d\xc3", True),
    ]
    for sec_buf, sec_rva in ((text, TEXT_RVA), (text2, TEXT2_RVA), (text3, TEXT3_RVA)):
        for pat, has_popfd in IDIOM_G_PATS:
            for m in re.finditer(pat, sec_buf, re.DOTALL):
                reg_idx = (m.group(1)[0] >> 3) & 7
                ret_off = m.end() - 1
                ret_va = IB + sec_rva + ret_off
                push_byte = 0x50 + reg_idx
                # Search backwards for matching `push reg` (+ optional `pushfd` 0x9c)
                start_off = -1
                for back in range(6, 48):
                    p = m.start() - back
                    if p >= 0 and sec_buf[p] == push_byte:
                        if has_popfd and (p + 1 >= len(sec_buf) or sec_buf[p + 1] != 0x9C):
                            continue
                        # Verify by emulating in Unicorn!
                        s_va = IB + sec_rva + p
                        mu_e.mem_write(0x2017FF00, b"\x00" * 0x200)
                        mu_e.reg_write(UC_X86_REG_ESP, 0x20180000)
                        try:
                            mu_e.emu_start(s_va, ret_va, count=200)
                        except UcError:
                            continue
                        if mu_e.reg_read(UC_X86_REG_EIP) == ret_va and mu_e.reg_read(UC_X86_REG_ESP) == 0x2017FFFC:
                            tgt = struct.unpack("<I", mu_e.mem_read(0x2017FFFC, 4))[0]
                            if in_clean_code(tgt):
                                start_off = p
                                break
                if start_off < 0:
                    raise RuntimeError(f"Idiom G at {hex(ret_va)} (reg={reg_idx}) failed to resolve")
                s_va = IB + sec_rva + start_off
                site_len = (ret_off + 1) - start_off
                assert site_len >= 5
                rel_jmp = (tgt - (s_va + 5)) & 0xFFFFFFFF
                sec_buf[start_off : ret_off + 1] = (b"\xe9" + struct.pack("<I", rel_jmp)).ljust(site_len, b"\x90")
                idiom_g_targets.add(tgt)
                idiom_g_count += 1
    print(f"[securom] Neutralized {idiom_g_count} Idiom G obfuscated jmp-via-ret sites (0 failures).", flush=True)

    # --- 6D. Classify ALL Idiom F descriptors AFTER Pass 5, 6B, 6C (scanning patched code buffers!)
    mu_f = make_gdt_unicorn(img)
    idiom_f_entries = classify_idiom_f(mu_f, [bytes(text), bytes(text2), bytes(text3)])
    print(f"[securom] Classified {len(idiom_f_entries)}/{len(idiom_f_entries)} Idiom F descriptors (0 failures).", flush=True)

    # Verify ZERO remaining references to 0x007AFA20 in clean code
    pat_7afa20 = struct.pack("<I", 0x007AFA20)
    for sec_name, sec_buf, sec_rva in [(".text", text, TEXT_RVA), (".text2", text2, TEXT2_RVA), (".text3", text3, TEXT3_RVA)]:
        if pat_7afa20 in sec_buf:
            raise RuntimeError(f"Residual imm32 0x7AFA20 found in {sec_name}")
        for off in range(len(sec_buf) - 5):
            if sec_buf[off] in (0xE8, 0xE9):
                rel = struct.unpack_from("<i", sec_buf, off + 1)[0]
                if ((IB + sec_rva + off + 5 + rel) & 0xFFFFFFFF) == 0x007AFA20:
                    raise RuntimeError(f"Residual E8/E9 to 0x7AFA20 in {sec_name} at {hex(IB + sec_rva + off)}")

    # --- 7. Rebuild .idata pointing at the real IAT (0xF4000..0xF4378 inside .rdata)
    groups: dict[str, list[tuple[int, str]]] = {}
    for dll, name, slot in imp:
        groups.setdefault(dll, []).append((slot - IB, name))
    for d in groups:
        groups[d].sort(key=lambda x: x[0])
    order = sorted(groups, key=lambda d: groups[d][0][0])

    desc_size = 20 * (len(order) + 1)
    names_rva: dict[str, int] = {}
    hn_rva: dict[tuple[str, str], int] = {}
    ilt_rva: dict[str, int] = {}

    cursor = IDATA_RVA + desc_size
    for d in order:
        names_rva[d] = cursor
        cursor += len(d.encode("latin1")) + 1
        if cursor % 2:
            cursor += 1
    for d in order:
        for _, name in groups[d]:
            hn_rva[(d, name)] = cursor
            cursor += 2 + len(name.encode("latin1")) + 1
            if cursor % 2:
                cursor += 1
    for d in order:
        ilt_rva[d] = cursor
        cursor += 4 * (len(groups[d]) + 1)
    idata_end = cursor
    size_image = al(idata_end, SECT_ALIGN)

    idata = bytearray(al(idata_end - IDATA_RVA, FILE_ALIGN))

    def put_idata(rva: int, b: bytes) -> None:
        idata[rva - IDATA_RVA : rva - IDATA_RVA + len(b)] = b

    for i, d in enumerate(order):
        base = IDATA_RVA + i * 20
        struct.pack_into("<IIIII", idata, base - IDATA_RVA, ilt_rva[d], 0, 0, names_rva[d], groups[d][0][0])
    for d in order:
        put_idata(names_rva[d], d.encode("latin1") + b"\x00")
    for (d, name), rva in hn_rva.items():
        put_idata(rva, struct.pack("<H", 0) + name.encode("latin1") + b"\x00")
    for d in order:
        ents = [hn_rva[(d, n)] for _, n in groups[d]] + [0]
        put_idata(ilt_rva[d], struct.pack(f"<{len(ents)}I", *ents))

    for d in order:
        for slot_rva, name in groups[d]:
            struct.pack_into("<I", rdata, slot_rva - RDATA_RVA, hn_rva[(d, name)])

    # --- 8. Assemble 7-section PE32 headers
    sections = [
        (".text", text, TEXT_RVA, 0x60000020),
        (".rdata", rdata, RDATA_RVA, 0x40000040),
        (".data", data_sec, DATA_RVA, 0xC0000040),
        (".sdata", sdata, SDATA_RVA, 0xC0000040),
        (".text2", text2, TEXT2_RVA, 0x60000020),
        (".text3", text3, TEXT3_RVA, 0x60000020),
        (".idata", idata[: idata_end - IDATA_RVA], IDATA_RVA, 0xC0000040),
    ]

    e_lfanew = 0x80
    dos = bytearray(0x40)
    dos[0:2] = b"MZ"
    struct.pack_into("<H", dos, 2, 0x90)
    struct.pack_into("<H", dos, 4, 3)
    struct.pack_into("<H", dos, 8, 4)
    struct.pack_into("<H", dos, 0x18, 0x40)
    struct.pack_into("<I", dos, 0x3C, e_lfanew)
    stub = bytes(0x40)

    file_hdr = struct.pack("<HHIIIHH", 0x14C, len(sections), 0, 0, 0, 0xE0, 0x0102)
    opt = bytearray(0xE0)
    struct.pack_into("<H", opt, 0, 0x10B)
    opt[2] = 8
    opt[3] = 0
    code_sz = sum(al(len(b), FILE_ALIGN) for _, b, _, c in sections if c & 0x20)
    init_sz = sum(al(len(b), FILE_ALIGN) for _, b, _, c in sections if not (c & 0x20))
    struct.pack_into("<I", opt, 4, code_sz)
    struct.pack_into("<I", opt, 8, init_sz)
    struct.pack_into("<I", opt, 12, 0)
    struct.pack_into("<I", opt, 16, OEP)
    struct.pack_into("<I", opt, 20, TEXT_RVA)
    struct.pack_into("<I", opt, 24, RDATA_RVA)
    struct.pack_into("<I", opt, 28, IB)
    struct.pack_into("<I", opt, 32, SECT_ALIGN)
    struct.pack_into("<I", opt, 36, FILE_ALIGN)
    struct.pack_into("<HHHHHH", opt, 40, 4, 0, 0, 0, 4, 0)
    struct.pack_into("<I", opt, 52, 0)
    struct.pack_into("<I", opt, 56, size_image)
    struct.pack_into("<I", opt, 60, 0x1000)
    struct.pack_into("<I", opt, 64, 0)
    struct.pack_into("<H", opt, 68, 2)
    struct.pack_into("<H", opt, 70, 0)
    struct.pack_into("<IIII", opt, 72, 0x100000, 0x1000, 0x100000, 0x1000)
    struct.pack_into("<I", opt, 88, 0)
    struct.pack_into("<I", opt, 92, 16)
    iat_rva_min = min(slot - IB for _, _, slot in imp)
    iat_rva_max = max(slot - IB for _, _, slot in imp) + 4
    struct.pack_into("<II", opt, 96 + 1 * 8, IDATA_RVA, desc_size)
    struct.pack_into("<II", opt, 96 + 12 * 8, iat_rva_min, iat_rva_max - iat_rva_min)

    hdr = bytearray(bytes(dos) + stub + b"PE\x00\x00" + file_hdr + bytes(opt))
    raw_cursor = 0x1000
    body = bytearray()
    for name, buf, rva, chars in sections:
        vsz = len(buf)
        rawsz = al(vsz, FILE_ALIGN)
        hdr += struct.pack("<8sIIIIIIHHI", name.encode("ascii").ljust(8, b"\x00"), vsz, rva, rawsz, raw_cursor, 0, 0, 0, 0, chars)
        body += bytes(buf).ljust(rawsz, b"\x00")
        raw_cursor += rawsz
    hdr = hdr.ljust(0x1000, b"\x00")

    pe_bytes = bytes(hdr) + bytes(body)
    args.out.mkdir(parents=True, exist_ok=True)
    dest = args.out / "Westward_unpacked.exe"
    dest.write_bytes(pe_bytes)

    check_pe = pefile.PE(data=pe_bytes)
    imp_count = sum(len(e.imports) for e in check_pe.DIRECTORY_ENTRY_IMPORT)
    assert imp_count == len(imp), f"Import count mismatch: {imp_count} != {len(imp)}"

    manifest = {
        "oep": hex(OEP),
        "winmain_stub": hex(0x004BB160),
        "winmain_body": hex(0x00DA5600),
        "imports": len(imp),
        "dlls": order,
        "sections": [
            {"name": name, "va": hex(IB + rva), "rva": hex(rva), "size": hex(len(buf)), "exec": bool(chars & 0x20)}
            for name, buf, rva, chars in sections
        ],
        "resolved_redirects": len(resolved_redirects),
        "patched_key_iat": patched_key_iat,
        "patched_key_helper": patched_key_helper,
        "patched_idiom_e": idiom_e_count,
        "idiom_f_descriptors": len(idiom_f_entries),
        "helpers": {hex(k): hex(v) for k, v in helper_vas.items()},
        "size_of_image": hex(size_image),
        "file_size": len(pe_bytes),
    }
    (args.out / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    resolved_entries = sorted({tgt for _, tgt in resolved_redirects} | set(helper_vas.values()) | idiom_e_targets)
    (args.out / "resolved_entries.json").write_text(json.dumps([hex(x) for x in resolved_entries], indent=1) + "\n")
    (args.out / "securom_f_table.json").write_text(json.dumps(idiom_f_entries, indent=1) + "\n")

    # Emit Harvard-architecture data image (WWIM) with UNPATCHED post-lazy_stubs code bytes so
    # SecuROM code-as-data constant/checksum reads (e.g. `adc ecx, [0xd9a5d4]`) read exact original bytes!
    rdata_wwim = bytearray(rdata)
    for d in order:
        for slot_rva, _ in groups[d]:
            struct.pack_into("<I", rdata_wwim, slot_rva - RDATA_RVA, IB + slot_rva)
    orig_sections = [
        # Preserve original Westward.exe PE header at 0x400000..0x401000 so SecuROM header reads
        # (e.g. `xor ecx, [0x400120]` in sub_40a0b6) produce the exact runtime global pointer!
        (0, 0x1000, img[0:0x1000], 0x40000040),
        (TEXT_RVA, TEXT_END - TEXT_RVA, img[TEXT_RVA:TEXT_END], 0x60000020),
        (RDATA_RVA, len(rdata_wwim), bytes(rdata_wwim), 0x40000040),
        (DATA_RVA, len(data_sec), bytes(data_sec), 0xC0000040),
        # SecuROM code-as-data constant/anti-tamper pages referenced by lifted code (104 KB total)
        (0x0053C000 - IB, 0x2000, img[0x0053C000 - IB : 0x0053E000 - IB], 0xC0000040),
        (0x00786000 - IB, 0x1000, img[0x00786000 - IB : 0x00787000 - IB], 0xC0000040),
        (0x007D5000 - IB, 0x1000, img[0x007D5000 - IB : 0x007D6000 - IB], 0xC0000040),
        (0x007DA000 - IB, 0x1000, img[0x007DA000 - IB : 0x007DB000 - IB], 0xC0000040),
        (SDATA_RVA, len(sdata), bytes(sdata), 0xC0000040),
        (TEXT2_RVA, TEXT2_END - TEXT2_RVA, img[TEXT2_RVA : TEXT2_END - 0x1000] + bytes(0x1000), 0x60000020),
        (0x00DFD000 - IB, 0x15000, img[0x00DFD000 - IB : 0x00E12000 - IB], 0xC0000040),
        (TEXT3_RVA, TEXT3_END - TEXT3_RVA, img[TEXT3_RVA:TEXT3_END], 0x60000020),
        (IDATA_RVA, idata_end - IDATA_RVA, bytes(idata[: idata_end - IDATA_RVA]), 0xC0000040),
    ]
    wwim = bytearray(b"WWIM" + struct.pack("<III", IB, size_image, len(orig_sections)))
    cur_off = 16 + 20 * len(orig_sections)
    for rva, vsz, sb, chars in orig_sections:
        wwim += struct.pack("<IIIII", rva, vsz, cur_off, len(sb), chars)
        cur_off += len(sb)
    for _, _, sb, _ in orig_sections:
        wwim += sb
    (args.out / "orig_image.bin").write_bytes(bytes(wwim))

    print(f"\n[OK] Wrote {dest} ({len(pe_bytes):,} bytes, {len(sections)} sections, {imp_count} imports, orig_image={len(wwim):,}B)")
    print(f"     Redirects={len(resolved_redirects)} | KeyIAT={patched_key_iat} | Helpers={patched_key_helper} | IdiomE={idiom_e_count} | IdiomF={len(idiom_f_entries)}")


if __name__ == "__main__":
    main()
