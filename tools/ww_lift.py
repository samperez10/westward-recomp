#!/usr/bin/env python3
"""Westward (2007, Sandlot, v1.03 Encore, PE32) static lifter driver."""
from __future__ import annotations

import argparse
import json
import struct
import sys
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS_DIR))

import pefile
from capstone import CS_ARCH_X86, CS_MODE_32, Cs
from lift import lift_module

WW_NUM_TUS = 8

# Runtime hooks intercepted by runtime/ww_hooks.c (recomp_cheat_hook)
WW_HOOK_VAS: set[int] = {
    0x00499480,  # UIEditBox::SetFocus(bool) — triggers automatic Android IME show/hide
    0x00499B30,  # UIEditBox::~UIEditBox()   — clears IME if focused box is destroyed
    0x004099F0,  # StateMenu::Update()       — tracks whether player is on Main Menu
    0x0043AA90,  # TownMap::Update()         — tracks active town gameplay (steady through dialogs; hidden on splash/menu/world map)
    0x0049F940,  # UIText::SetText()         — appends " - xnote12" & renames "Exit to Windows" -> "Exit Game"
    0x004A5E10,  # CursorManager::Render()   — hides stale idle cursor sprite in Android touch mode
    0x004B9DF0,  # WString::operator=()      — appends " - xnote12" on loading screen & renames "Exit to Windows"
    0x004BAE40,  # CGapiApplication::OnStylusMove — syncs BoomtownApp mouse coords immediately
}

# Known critical seeds (in addition to OEP 0x4CBAB8 + resolved_entries.json + RTTI vtables)
WW_EXTRA_SEEDS: set[int] = {
    0x004BB160,  # WinMain stub -> jmp 0xDA5600
    0x00DA5600,  # WinMain real body
    0x004B1D70,  # Main game app launcher
    0x00404D90,  # CWestwardApp ctor
    0x004C47A0,  # CGapiApplication static WndProc
    0x004C47F0,  # CGapiApplication render thread proc
    0x004BCE50,  # BASS 2.1 STREAMFILEPROC callback
    0x004BA938,  # Game frame delta/update handler
}


def _collect_rtti_vtable_targets(pe: pefile.PE) -> set[int]:
    """Collect every function pointer inside MSVC RTTI vtables in .rdata."""
    img_base = pe.OPTIONAL_HEADER.ImageBase
    exec_ranges = [
        (img_base + s.VirtualAddress, img_base + s.VirtualAddress + s.Misc_VirtualSize)
        for s in pe.sections
        if (s.Characteristics & 0x20000020) or s.Name.startswith(b".text")
    ]

    def is_exec(va: int) -> bool:
        return any(lo <= va < hi for lo, hi in exec_ranges)

    rdata_sec = next((s for s in pe.sections if s.Name.rstrip(b"\x00") == b".rdata"), None)
    data_sec = next((s for s in pe.sections if s.Name.rstrip(b"\x00") == b".data"), None)
    if not rdata_sec or not data_sec:
        return set()

    r_va = img_base + rdata_sec.VirtualAddress
    r_data = rdata_sec.get_data()[: rdata_sec.Misc_VirtualSize]
    d_va = img_base + data_sec.VirtualAddress
    d_data = data_sec.get_data()[: data_sec.Misc_VirtualSize]

    # Locate TypeDescriptors in .data
    td_vas: set[int] = set()
    for off in range(0, len(d_data) - 8):
        if d_data[off : off + 4] in (b".?AV", b".?AU"):
            td_vas.add(d_va + off - 8)

    # Locate CompleteObjectLocators in .rdata
    col_vas: set[int] = set()
    for off in range(0, len(r_data) - 20, 4):
        sig, offset, _cd, p_td, _p_cd = struct.unpack_from("<IIIII", r_data, off)
        if sig == 0 and offset < 0x1000 and p_td in td_vas:
            col_vas.add(r_va + off)

    # Collect vtable entries immediately following COL pointers
    targets: set[int] = set()
    for off in range(0, len(r_data) - 8, 4):
        if struct.unpack_from("<I", r_data, off)[0] in col_vas:
            p = off + 4
            while p <= len(r_data) - 4:
                fn = struct.unpack_from("<I", r_data, p)[0]
                if is_exec(fn):
                    targets.add(fn)
                    p += 4
                else:
                    break
    return targets


_GOOD_START_MNEMS = {
    "push", "mov", "sub", "lea", "xor", "cmp", "test", "fld", "movzx", "movsx",
    "jmp", "call", "ret", "retn", "and", "or", "inc", "dec", "add", "fldz",
    "fld1", "fild", "nop",
}
_BAD_BODY_MNEMS = {
    "int3", "hlt", "in", "out", "insb", "outsb", "iret", "iretd", "cli", "sti",
    "arpl", "bound", "aam", "aad", "daa", "das", "aaa", "aas", "into", "les",
    "lds", "salc", "icebp", "ud2",
}


def _collect_securom_f_exec_targets(pe: pefile.PE, sf_path: Path) -> set[int]:
    """Seed executable function pointers decrypted by SecuROM Idiom F (e.g. event callbacks like 0x00466c40)."""
    if not sf_path.is_file():
        return set()
    img_base = pe.OPTIONAL_HEADER.ImageBase
    exec_ranges = [
        (img_base + s.VirtualAddress, img_base + s.VirtualAddress + s.Misc_VirtualSize)
        for s in pe.sections
        if s.Name.rstrip(b"\x00") in (b".text", b".text2", b".text3")
    ]
    targets: set[int] = set()
    for e in json.loads(sf_path.read_text()):
        for key in ("eax", "imm"):
            v = int(e[key], 0)
            if any(lo <= v < hi for lo, hi in exec_ranges):
                targets.add(v)
    return targets


def _collect_cc_aligned_functions(pe: pefile.PE) -> set[int]:
    """Sweep 16-byte 0xCC-padded MSVC functions across .text/.text2/.text3 so SecuROM-encrypted callbacks are never missed."""
    img_base = pe.OPTIONAL_HEADER.ImageBase
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    text_sec = next((s for s in pe.sections if s.Name.rstrip(b"\x00") == b".text"), None)
    text_lo = (img_base + text_sec.VirtualAddress) if text_sec else 0x00401000
    text_hi = (text_lo + text_sec.Misc_VirtualSize) if text_sec else 0x004F4000

    found: set[int] = set()
    for sec in pe.sections:
        if sec.Name.rstrip(b"\x00") not in (b".text", b".text2", b".text3"):
            continue
        sva = img_base + sec.VirtualAddress
        data = sec.get_data()[: sec.Misc_VirtualSize]
        n = len(data)
        for off in range(16, n - 16, 16):
            if data[off - 1] != 0xCC:
                continue
            b0 = data[off]
            if b0 in (0xCC, 0x00, 0x90):
                continue
            w0 = struct.unpack_from("<I", data, off)[0]
            if text_lo <= w0 < text_hi:
                continue
            va = sva + off
            insns = list(md.disasm(data[off : min(n, off + 64)], va))
            if not insns or insns[0].mnemonic not in _GOOD_START_MNEMS:
                continue
            ok = True
            for ins in insns[:12]:
                if ins.mnemonic in _BAD_BODY_MNEMS:
                    ok = False
                    break
                if ins.mnemonic in ("ret", "retn", "jmp"):
                    break
            if ok:
                found.add(va)
    return found


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path, help="Path to clean de-SecuROM Westward_unpacked.exe")
    parser.add_argument("-o", "--out", type=Path, required=True, help="Output directory for generated C")
    parser.add_argument("--resolved-entries", type=Path, default=None, help="Optional resolved_entries.json from deobf_pe.py")
    args = parser.parse_args()

    pe = pefile.PE(str(args.exe))
    seeds = set(WW_EXTRA_SEEDS)
    rtti_targets = _collect_rtti_vtable_targets(pe)
    seeds.update(rtti_targets)

    sf_path = args.exe.parent / "securom_f_table.json"
    sf_targets = _collect_securom_f_exec_targets(pe, sf_path)
    seeds.update(sf_targets)

    cc_targets = _collect_cc_aligned_functions(pe)

    re_path = args.resolved_entries or (args.exe.parent / "resolved_entries.json")
    resolved_count = 0
    if re_path.is_file():
        re_list = [int(x, 0) for x in json.loads(re_path.read_text())]
        resolved_count = len(re_list)
        seeds.update(re_list)

    print(
        f"[ww_lift] Seeds: extra={len(WW_EXTRA_SEEDS)}, rtti_vtables={len(rtti_targets)}, "
        f"securom_f_exec={len(sf_targets)}, cc_optional={len(cc_targets)}, "
        f"resolved_securom={resolved_count}, required_total={len(seeds)}",
        flush=True,
    )

    out_exe = args.out / "exe"
    result = lift_module(
        pe,
        "exe",
        out_exe,
        seeds,
        {},
        WW_NUM_TUS,
        prefix="ww",
        static_setjmp_va=0,
        static_longjmp_va=0,
        hook_vas=WW_HOOK_VAS,
        fn_prefix="",
        optional_seeds=cc_targets,
    )

    header = [
        "#pragma once",
        f"#define WW_EXE_IMAGE_BASE 0x{result['image_base']:08x}u",
        f"#define WW_EXE_IMAGE_SIZE 0x{result['image_size']:08x}u",
        f"#define WW_EXE_ENTRY {result['oep']}u",
    ]
    (args.out / "ww_images.h").write_text("\n".join(header) + "\n")

    # Prefer unpatched Harvard-architecture orig_image.bin so SecuROM code-as-data reads match original bytes
    orig_img = args.exe.parent / "orig_image.bin"
    if orig_img.is_file():
        (out_exe / "image.bin").write_bytes(orig_img.read_bytes())
        result["image_bin_bytes"] = orig_img.stat().st_size

    # Emit generated/securom_f_table.h from securom_f_table.json (if present)
    sf_path = args.exe.parent / "securom_f_table.json"
    if sf_path.is_file():
        op_enum = {
            "none": 0, "set": 1, "add": 2, "xor": 3, "neg_add": 4,
            "shl": 5, "shr": 6, "sar": 7, "rol": 8, "ror": 9,
        }
        sf_list = sorted(json.loads(sf_path.read_text()), key=lambda e: int(e["desc"], 0))
        sf_lines = [
            "#pragma once",
            "#include <stdint.h>",
            "typedef struct { uint32_t desc; uint32_t eax; uint8_t op; int32_t off; uint32_t imm; } WWSecuromFEntry;",
            f"static const WWSecuromFEntry k_securom_f_table[{len(sf_list)}] = {{",
        ]
        for e in sf_list:
            d = int(e["desc"], 0)
            ea = int(e["eax"], 0)
            op = op_enum[e["op"]]
            off = int(e["off"])
            imm = int(e["imm"], 0)
            sf_lines.append(f"    {{ 0x{d:08x}u, 0x{ea:08x}u, {op}u, {off}, 0x{imm:08x}u }},")
        sf_lines += ["};", f"#define WW_SECUROM_F_COUNT {len(sf_list)}u"]
        (args.out / "securom_f_table.h").write_text("\n".join(sf_lines) + "\n")
    print(
        f"[ww_lift] LIFT OK: oep={result['oep']} funcs={result['functions']} "
        f"insns={result['emitted_instructions']} securom_calls={result['securom_calls_lifted']} "
        f"tus={result['tus']} simd={sum(result['simd_emitted'].values())} "
        f"unhandled={sum(result['unhandled_mnemonics'].values())} "
        f"image_bin={result['image_bin_bytes']:,}B",
        flush=True,
    )


if __name__ == "__main__":
    main()
