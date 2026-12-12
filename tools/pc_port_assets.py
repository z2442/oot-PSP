#!/usr/bin/env python3
"""PC (x86-64) asset pipeline. See docs/pc-port.md, "Asset pipeline for 64-bit".

Maintainer-only (needs extracted/ and both reference object sets from
`make pc-port-reference-objects`):

    python3 tools/pc_port_assets.py build ntsc-1.0

The PSP pipeline produces 32-bit native segments (D32): ROM layout, native byte
order. This tool lays every native asset segment out again with 64-bit
structure layout (D64) and derives a "widen" recipe that maps D32 to D64:

* Both compilers' DWARF type trees are walked in parallel per asset symbol, so
  every output byte is copied from D32, zero/sign filled, or is a relocated
  pointer whose segmented address is stored as metadata. No ROM bytes are
  stored in the recipe.
* Texture/TLUT ranges (PSP "texture words") are restored from the ROM segment
  before stage 2, so D64 textures are in N64 byte order. Only their offsets are
  stored.

The first-launch builder applies stage 1 (OPZ4, ROM -> D32, regenerated here
from the current PSP objects), restores texture ranges from the ROM segment,
and then applies stage 2 (OPW1, D32 -> D64).
"""

from __future__ import annotations

import argparse
import bisect
import concurrent.futures
import os
import re
import struct
import subprocess
import sys
import tempfile
import zipfile
import zlib
from dataclasses import dataclass, field
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from tools import psp_port_asset_segments as pas  # noqa: E402
from tools import psp_port_asset_snapshot as pss  # noqa: E402
from tools import psp_port_asset_tables as psp_asset_tables  # noqa: E402
from tools import psp_port_audio_tables as psp_audio_tables  # noqa: E402

EXTERNAL_VROM_BASE = 0x20000000
EXTERNAL_VROM_ALIGN = 16
NATIVE_ASSET_FLAG = 1
PACKED_ASSET_FILENAME = "oot_pc_assets.bin"
PC_OBJDUMP = "x86_64-w64-mingw32-objdump"
PSP_OBJDUMP = "psp-objdump"

IMAGE_REL_AMD64_ADDR64 = 1
IMAGE_SCN_CNT_UNINITIALIZED_DATA = 0x80
IMAGE_SYM_CLASS_EXTERNAL = 2
IMAGE_SYM_CLASS_STATIC = 3

# Stage-2 op codes (OPW1).
OP_FILL0 = 0
OP_FILLFF = 1
OP_COPY = 2
OP_PTR = 3


class PipelineError(Exception):
    pass


# --------------------------------------------------------------------------- COFF


@dataclass
class CoffSection:
    index: int  # 1-based, as used by symbol SectionNumber
    name: str
    size: int
    characteristics: int
    data: bytes
    relocs: list[tuple[int, int, int]]  # (offset, symbol index, type)

    @property
    def alignment(self) -> int:
        bits = (self.characteristics >> 20) & 0xF
        return 1 << (bits - 1) if bits else 16


@dataclass
class CoffSymbol:
    index: int
    name: str
    value: int
    section: int
    storage_class: int


class CoffObject:
    def __init__(self, path: Path) -> None:
        self.path = path
        data = path.read_bytes()
        machine, nsec, _ts, symptr, nsyms, opt_size, _ch = struct.unpack_from("<HHIIIHH", data, 0)
        if machine != 0x8664:
            raise PipelineError(f"{path}: not an x86-64 COFF object")
        strtab_off = symptr + 18 * nsyms
        strtab = data[strtab_off:]

        def long_name(offset: int) -> str:
            end = strtab.index(b"\0", offset)
            return strtab[offset:end].decode()

        self.sections: dict[int, CoffSection] = {}
        for i in range(nsec):
            off = 20 + opt_size + 40 * i
            raw_name = data[off : off + 8].rstrip(b"\0").decode()
            (_vsize, _vaddr, raw_size, raw_ptr, reloc_ptr, _ln_ptr, nrel, _nln, ch) = struct.unpack_from(
                "<IIIIIIHHI", data, off + 8
            )
            name = long_name(int(raw_name[1:])) if raw_name.startswith("/") else raw_name
            if ch & IMAGE_SCN_CNT_UNINITIALIZED_DATA:
                body = bytes(raw_size)
            else:
                body = data[raw_ptr : raw_ptr + raw_size]
            relocs = [struct.unpack_from("<IIH", data, reloc_ptr + 10 * r) for r in range(nrel)]
            self.sections[i + 1] = CoffSection(i + 1, name, raw_size, ch, body, relocs)

        self.symbols: dict[int, CoffSymbol] = {}
        i = 0
        while i < nsyms:
            off = symptr + 18 * i
            if data[off : off + 4] == b"\0\0\0\0":
                name = long_name(struct.unpack_from("<I", data, off + 4)[0])
            else:
                name = data[off : off + 8].rstrip(b"\0").decode()
            value, secnum, _typ, scl, naux = struct.unpack_from("<IhHBB", data, off + 8)
            self.symbols[i] = CoffSymbol(i, name, value, secnum, scl)
            i += 1 + naux

        # Data symbols: named, defined in an allocated data section.
        self.data_symbols: dict[str, CoffSymbol] = {}
        by_section: dict[int, list[CoffSymbol]] = {}
        for sym in self.symbols.values():
            if sym.section <= 0 or sym.storage_class not in (IMAGE_SYM_CLASS_EXTERNAL, IMAGE_SYM_CLASS_STATIC):
                continue
            sec = self.sections.get(sym.section)
            if sec is None or sym.name == sec.name or sym.name.startswith("."):
                continue
            if not (sec.name.startswith(".data") or sec.name.startswith(".rdata") or sec.name.startswith(".bss")):
                continue
            self.data_symbols[sym.name] = sym
            by_section.setdefault(sym.section, []).append(sym)
        self.section_symbols = {k: sorted(v, key=lambda s: s.value) for k, v in by_section.items()}

    def symbol_extent(self, sym: CoffSymbol) -> int:
        """Size of a data symbol from section layout (exact with -fdata-sections)."""
        peers = self.section_symbols[sym.section]
        pos = peers.index(sym)
        end = peers[pos + 1].value if pos + 1 < len(peers) else self.sections[sym.section].size
        return end - sym.value


# --------------------------------------------------------------------------- DWARF

DIE_RE = re.compile(r"^\s*<(\d+)><([0-9a-f]+)>: Abbrev Number: (\d+)(?: \((DW_TAG_\w+)\))?")
ATTR_RE = re.compile(r"^\s*<[0-9a-f]+>\s+(DW_AT_\w+)\s*:\s*(.*)$")
REF_RE = re.compile(r"<0x([0-9a-f]+)>")


@dataclass
class Die:
    offset: int
    tag: str
    attrs: dict[str, str] = field(default_factory=dict)
    children: list[int] = field(default_factory=list)

    def name(self) -> str | None:
        value = self.attrs.get("DW_AT_name")
        if value is None:
            return None
        if value.startswith("(indirect") or value.startswith("(strx"):
            return value.split("): ", 1)[1].strip()
        return value.strip()

    def ref(self, attr: str) -> int | None:
        value = self.attrs.get(attr)
        if value is None:
            return None
        match = REF_RE.search(value)
        return int(match.group(1), 16) if match else None

    def int_attr(self, attr: str) -> int | None:
        value = self.attrs.get(attr)
        if value is None:
            return None
        value = value.strip()
        match = re.search(r"DW_OP_plus_uconst: (\d+)", value)
        if match:
            return int(match.group(1))
        token = value.split()[0]
        try:
            return int(token, 0)
        except ValueError:
            return None


class DwarfInfo:
    def __init__(self, text: str) -> None:
        self.dies: dict[int, Die] = {}
        self.variables: dict[str, int] = {}  # name -> type DIE offset
        stack: list[Die] = []
        current: Die | None = None

        for line in text.splitlines():
            match = DIE_RE.match(line)
            if match:
                depth = int(match.group(1))
                offset = int(match.group(2), 16)
                tag = match.group(4)
                if tag is None:  # null entry closes a sibling chain
                    current = None
                    continue
                die = Die(offset, tag)
                self.dies[offset] = die
                del stack[depth:]
                if stack:
                    stack[-1].children.append(offset)
                stack.append(die)
                current = die
                continue
            match = ATTR_RE.match(line)
            if match and current is not None:
                current.attrs[match.group(1)] = match.group(2)

        for die in self.dies.values():
            if die.tag != "DW_TAG_variable":
                continue
            spec = die.ref("DW_AT_specification")
            source = self.dies[spec] if spec is not None else die
            name = source.name()
            type_ref = die.ref("DW_AT_type")
            if type_ref is None:
                type_ref = source.ref("DW_AT_type")
            if name is None or type_ref is None:
                continue
            # Prefer the defining DIE (one with a location).
            if "DW_AT_location" in die.attrs or name not in self.variables:
                self.variables[name] = type_ref

    def strip(self, offset: int) -> Die:
        die = self.dies[offset]
        while die.tag in ("DW_TAG_typedef", "DW_TAG_const_type", "DW_TAG_volatile_type", "DW_TAG_atomic_type"):
            die = self.dies[die.ref("DW_AT_type")]
        return die

    def array_dims(self, die: Die) -> list[int | None]:
        dims: list[int | None] = []
        for child in die.children:
            sub = self.dies[child]
            if sub.tag != "DW_TAG_subrange_type":
                continue
            count = sub.int_attr("DW_AT_count")
            if count is None:
                upper = sub.int_attr("DW_AT_upper_bound")
                count = upper + 1 if upper is not None else None
            dims.append(count)
        return dims

    def size(self, offset: int) -> int | None:
        die = self.strip(offset)
        size = die.int_attr("DW_AT_byte_size")
        if size is not None:
            return size
        if die.tag == "DW_TAG_array_type":
            elem = self.size(die.ref("DW_AT_type"))
            total = elem
            for dim in self.array_dims(die):
                if dim is None or total is None:
                    return None
                total *= dim
            return total
        return None


def dump_dwarf(objdump: str, path: Path) -> str:
    result = subprocess.run([objdump, "--dwarf=info", str(path)], capture_output=True, text=True, check=True)
    return result.stdout


# --------------------------------------------------------------------------- op generation


@dataclass
class Op:
    dst: int  # absolute D64 offset in the segment
    kind: int
    length: int
    src: int = 0  # absolute D32 offset for COPY
    value: int = 0  # PTR value


class SymbolWalker:
    """Walks one asset symbol's 32-bit and 64-bit type trees in parallel."""

    def __init__(self, d32: DwarfInfo, d64: DwarfInfo, ref64: bytes, base64: int, base32: int,
                 pointers: dict[int, int], ops: list[Op], where: str) -> None:
        self.d32 = d32
        self.d64 = d64
        self.ref64 = ref64  # the symbol's resolved 64-bit bytes
        self.base64 = base64
        self.base32 = base32
        self.pointers = pointers  # symbol-relative offset64 -> resolved value
        self.pointer_offsets = sorted(pointers)
        self.ops = ops
        self.where = where
        self.special_cache: dict[int, bool] = {}

    def fail(self, message: str) -> None:
        raise PipelineError(f"{self.where}: {message}")

    def has_pointer_in(self, start: int, end: int) -> bool:
        pos = bisect.bisect_left(self.pointer_offsets, start)
        return pos < len(self.pointer_offsets) and self.pointer_offsets[pos] < end

    def special(self, offset: int) -> bool:
        """True if a type contains pointers or 8-byte integers (pointer-sized on PC)."""
        cached = self.special_cache.get(offset)
        if cached is not None:
            return cached
        die = self.d64.strip(offset)
        result = False
        if die.tag == "DW_TAG_pointer_type":
            result = True
        elif die.tag in ("DW_TAG_base_type", "DW_TAG_enumeration_type"):
            encoding = die.attrs.get("DW_AT_encoding", "")
            result = die.int_attr("DW_AT_byte_size") == 8 and "float" not in encoding
        elif die.tag == "DW_TAG_array_type":
            result = self.special(die.ref("DW_AT_type"))
        elif die.tag in ("DW_TAG_structure_type", "DW_TAG_union_type"):
            result = any(
                self.special(self.d64.dies[c].ref("DW_AT_type"))
                for c in die.children
                if self.d64.dies[c].tag == "DW_TAG_member"
            )
        self.special_cache[offset] = result
        return result

    def emit_copy(self, off32: int, off64: int, length: int) -> None:
        self.ops.append(Op(self.base64 + off64, OP_COPY, length, src=self.base32 + off32))

    def walk(self, t32: int, t64: int, off32: int, off64: int, size32: int | None, size64: int | None) -> None:
        die32 = self.d32.strip(t32)
        die64 = self.d64.strip(t64)
        if size32 is None:
            size32 = self.d32.size(t32)
        if size64 is None:
            size64 = self.d64.size(t64)
        if size32 is None or size64 is None:
            self.fail(f"unsized type {die64.tag} at +0x{off64:X}")

        if size32 == size64 and not self.special(t64) and not self.has_pointer_in(off64, off64 + size64):
            self.emit_copy(off32, off64, size64)
            return

        tag = die64.tag
        if tag != die32.tag:
            self.fail(f"type mismatch {die32.tag} vs {tag} at +0x{off64:X}")

        if tag in ("DW_TAG_base_type", "DW_TAG_enumeration_type", "DW_TAG_pointer_type"):
            self.walk_leaf(die64, off32, off64, size32, size64)
        elif tag == "DW_TAG_array_type":
            self.walk_array(die32, die64, off32, off64, size32, size64)
        elif tag == "DW_TAG_structure_type":
            self.walk_struct(die32, die64, off32, off64)
        elif tag == "DW_TAG_union_type":
            # Initializers fill the first member (Gfx words, Vtx v, SCmdBase).
            m32 = next(self.d32.dies[c] for c in die32.children if self.d32.dies[c].tag == "DW_TAG_member")
            m64 = next(self.d64.dies[c] for c in die64.children if self.d64.dies[c].tag == "DW_TAG_member")
            self.walk(m32.ref("DW_AT_type"), m64.ref("DW_AT_type"), off32, off64, None, None)
        else:
            self.fail(f"unsupported type {tag} at +0x{off64:X}")

    def walk_leaf(self, die64: Die, off32: int, off64: int, size32: int, size64: int) -> None:
        if off64 in self.pointers:
            if size64 != 8:
                self.fail(f"relocation in a {size64}-byte field at +0x{off64:X}")
            self.ops.append(Op(self.base64 + off64, OP_PTR, 8, value=self.pointers[off64]))
            return
        if self.has_pointer_in(off64, off64 + size64):
            self.fail(f"misaligned relocation inside leaf at +0x{off64:X}")
        if size32 == size64:
            self.emit_copy(off32, off64, size64)
            return
        if size32 == 4 and size64 == 8:
            high = self.ref64[off64 + 4 : off64 + 8]
            self.emit_copy(off32, off64, 4)
            if high == b"\xff\xff\xff\xff":
                self.ops.append(Op(self.base64 + off64 + 4, OP_FILLFF, 4))
            elif high == b"\0\0\0\0":
                self.ops.append(Op(self.base64 + off64 + 4, OP_FILL0, 4))
            else:
                self.fail(f"widened field at +0x{off64:X} is neither zero- nor sign-extended")
            return
        self.fail(f"leaf size {size32}->{size64} at +0x{off64:X}")

    def walk_array(self, die32: Die, die64: Die, off32: int, off64: int, size32: int, size64: int) -> None:
        e32 = die32.ref("DW_AT_type")
        e64 = die64.ref("DW_AT_type")
        dims32 = self.d32.array_dims(die32)
        dims64 = self.d64.array_dims(die64)
        if len(dims32) > 1 or len(dims64) > 1:
            # Multi-dimensional: walk as a flat array of the innermost element.
            pass
        esz32 = self.d32.size(e32)
        esz64 = self.d64.size(e64)
        inner32 = 1
        inner64 = 1
        for dim in dims32[1:]:
            inner32 *= dim or 1
        for dim in dims64[1:]:
            inner64 *= dim or 1
        esz32 *= inner32
        esz64 *= inner64
        count32 = size32 // esz32
        count64 = size64 // esz64
        if count32 != count64 or count32 * esz32 != size32 or count64 * esz64 != size64:
            self.fail(f"array element count differs ({count32} vs {count64}) at +0x{off64:X}")
        if inner32 > 1 or inner64 > 1:
            sub32 = self.d32.size(e32)
            sub64 = self.d64.size(e64)
            for i in range(count32 * inner32):
                self.walk(e32, e64, off32 + i * sub32, off64 + i * sub64, sub32, sub64)
            return
        for i in range(count32):
            self.walk(e32, e64, off32 + i * esz32, off64 + i * esz64, esz32, esz64)

    def walk_struct(self, die32: Die, die64: Die, off32: int, off64: int) -> None:
        members32 = [self.d32.dies[c] for c in die32.children if self.d32.dies[c].tag == "DW_TAG_member"]
        members64 = [self.d64.dies[c] for c in die64.children if self.d64.dies[c].tag == "DW_TAG_member"]
        if len(members32) != len(members64):
            self.fail(f"struct {die64.name()} member count differs")
        for m32, m64 in zip(members32, members64):
            if "DW_AT_bit_size" in m64.attrs:
                self.fail(f"bitfield {m64.name()} in a widened struct {die64.name()}")
            loc32 = m32.int_attr("DW_AT_data_member_location") or 0
            loc64 = m64.int_attr("DW_AT_data_member_location") or 0
            self.walk(m32.ref("DW_AT_type"), m64.ref("DW_AT_type"), off32 + loc32, off64 + loc64, None, None)


# --------------------------------------------------------------------------- pipeline


@dataclass
class AssetSymbol:
    name: str
    rom_offset: int
    size32: int
    psp_object: Path
    pc_object: Path
    native_offset: int = 0
    size64: int = 0
    align64: int = 1


class Pipeline:
    def __init__(self, version: str) -> None:
        self.version = version
        self.psp_root = ROOT / "build" / "psp-port" / version
        self.pc_root = ROOT / "build" / "pc-port" / version
        self.entries = pas.build_entries(version)
        self.ctx = pas.NativeAssetContext(version, self.entries, self.psp_root)
        self.coff_cache: dict[Path, CoffObject] = {}
        self.dwarf_cache: dict[Path, DwarfInfo] = {}
        self.d32: dict[str, bytes] = {}  # D32 with texture ranges in N64 (ROM) byte order
        self.texture_ranges: dict[str, list[tuple[int, int]]] = {}
        self.layout: dict[str, list[AssetSymbol]] = {}
        self.aliases: dict[str, list[AssetSymbol]] = {}
        self.size64: dict[str, int] = {}
        self.globals64: dict[str, int] = {}
        self.pc_entries: list[dict[str, object]] = []

    def coff(self, path: Path) -> CoffObject:
        obj = self.coff_cache.get(path)
        if obj is None:
            obj = self.coff_cache[path] = CoffObject(path)
        return obj

    def pc_object_for(self, psp_object: Path) -> Path:
        return self.pc_root / psp_object.relative_to(self.psp_root)

    def load_dwarf(self) -> None:
        jobs: list[tuple[str, Path]] = []
        for paths in self.ctx.segment_object_paths.values():
            for path in paths:
                jobs.append((PSP_OBJDUMP, path))
                jobs.append((PC_OBJDUMP, self.pc_object_for(path)))
        with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as pool:
            texts = pool.map(lambda job: dump_dwarf(*job), jobs)
            for (_tool, path), text in zip(jobs, texts):
                self.dwarf_cache[path] = DwarfInfo(text)

    def native_size(self, psp_object: Path, coff: CoffObject, name: str, size32: int) -> int:
        """Exact 64-bit size: from DWARF, scaling unbounded arrays by the 32-bit element count."""
        dwarf32 = self.dwarf_cache[psp_object]
        dwarf64 = self.dwarf_cache[coff.path]
        t32 = dwarf32.variables.get(name)
        t64 = dwarf64.variables.get(name)
        if t32 is None or t64 is None:
            raise PipelineError(f"no DWARF type for {name} in {coff.path}")
        size = dwarf64.size(t64)
        if size is not None:
            return size
        die32 = dwarf32.strip(t32)
        die64 = dwarf64.strip(t64)
        if die64.tag != "DW_TAG_array_type" or die32.tag != "DW_TAG_array_type":
            raise PipelineError(f"cannot size {name} ({die64.tag})")
        esz32 = dwarf32.size(die32.ref("DW_AT_type"))
        esz64 = dwarf64.size(die64.ref("DW_AT_type"))
        if size32 % esz32:
            raise PipelineError(f"{name}: 32-bit size 0x{size32:X} is not a multiple of 0x{esz32:X}")
        size = (size32 // esz32) * esz64
        if size > coff.symbol_extent(coff.data_symbols[name]):
            raise PipelineError(f"{name}: derived size 0x{size:X} exceeds its COFF section")
        return size

    def native_segments(self) -> list[dict[str, object]]:
        result = []
        for entry in self.entries:
            data = self.ctx.build_native_segment(entry)
            if data is None:
                continue
            name = str(entry["name"])
            rom = Path(entry["source"]).read_bytes()
            ranges = [
                (start, min(end, len(data)))
                for start, end in pas.merge_ranges(self.ctx.texture_ranges_by_segment.get(name, []))
                if start < min(end, len(data))
            ]
            restored = bytearray(data)
            for start, end in ranges:
                restored[start:end] = rom[start:end]
            self.d32[name] = bytes(restored)
            self.texture_ranges[name] = ranges
            result.append(entry)
        return result

    def plan_segment(self, entry: dict[str, object]) -> None:
        name = str(entry["name"])
        size32 = int(entry["size"])
        symbols: list[AssetSymbol] = []
        seen: set[str] = set()

        for path in self.ctx.segment_object_paths[name]:
            elf = self.ctx._load_object(path)
            coff = self.coff(self.pc_object_for(path))
            for sym in elf.iter_symbols():
                if (not sym.name) or sym.size == 0 or sym.shndx == pas.SHN_UNDEF or sym.shndx >= len(elf.sections):
                    continue
                if (elf.sections[sym.shndx].flags & pas.SHF_ALLOC) == 0:
                    continue
                offset = self.ctx._symbol_offset(name, sym.name)
                if offset is None or sym.name in seen:
                    continue
                if sym.name not in coff.data_symbols:
                    raise PipelineError(f"{name}: {sym.name} missing from {coff.path}")
                seen.add(sym.name)
                pc_sym = coff.data_symbols[sym.name]
                symbols.append(
                    AssetSymbol(
                        sym.name,
                        offset,
                        sym.size,
                        path,
                        coff.path,
                        size64=self.native_size(path, coff, sym.name, sym.size),
                        align64=coff.sections[pc_sym.section].alignment,
                    )
                )

        symbols.sort(key=lambda s: (s.rom_offset, -s.size32))
        cursor32 = 0
        cursor64 = 0
        container: AssetSymbol | None = None
        placed: list[AssetSymbol] = []
        aliases: list[AssetSymbol] = []
        for sym in symbols:
            if sym.rom_offset < cursor32:
                # A symbol inside another one (e.g. a zero run inside a texture).
                # Only possible when the container keeps its size in 64-bit.
                inside = (
                    container is not None
                    and sym.rom_offset + sym.size32 <= container.rom_offset + container.size32
                    and container.size32 == container.size64
                    and sym.size32 == sym.size64
                )
                if not inside:
                    raise PipelineError(
                        f"{name}: {sym.name} at 0x{sym.rom_offset:X} overlaps the previous symbol (ends 0x{cursor32:X})"
                    )
                sym.native_offset = container.native_offset + (sym.rom_offset - container.rom_offset)
                aliases.append(sym)
                continue
            gap = sym.rom_offset - cursor32
            sym.native_offset = pas.align(cursor64 + gap, min(sym.align64, 16))
            cursor32 = sym.rom_offset + sym.size32
            cursor64 = sym.native_offset + sym.size64
            container = sym
            placed.append(sym)
        if cursor32 > size32:
            raise PipelineError(f"{name}: symbols end past the segment (0x{cursor32:X} > 0x{size32:X})")
        self.layout[name] = placed
        self.aliases[name] = aliases
        self.size64[name] = pas.align(cursor64 + (size32 - cursor32), 16)

    def assign_entries(self) -> None:
        cursor = EXTERNAL_VROM_BASE
        for entry in self.entries:
            name = str(entry["name"])
            size = self.size64.get(name, int(entry["size"]))
            start = pas.align(cursor, EXTERNAL_VROM_ALIGN)
            pc_entry = dict(entry)
            pc_entry.update(size=size, vrom_start=start, vrom_end=start + size,
                            flags=NATIVE_ASSET_FLAG if name in self.size64 else 0)
            self.pc_entries.append(pc_entry)
            cursor = start + size

    def assign_globals(self) -> None:
        self.globals64.update(pas.RUNTIME_SYMBOL_SENTINELS)
        for entry in self.pc_entries:
            name = str(entry["name"])
            self.globals64[f"_{name}SegmentRomStart"] = int(entry["vrom_start"])
            self.globals64[f"_{name}SegmentRomEnd"] = int(entry["vrom_end"])
            segment_id = self.ctx.segment_ids.get(name)
            if segment_id is not None:
                self.globals64[f"_{name}SegmentStart"] = segment_id << 24
                self.globals64[f"_{name}SegmentEnd"] = (segment_id << 24) | int(entry["size"])
        for name, symbols in self.layout.items():
            segment_id = self.ctx.segment_ids.get(name)
            if segment_id is None:
                continue
            for sym in symbols + self.aliases[name]:
                self.globals64.setdefault(sym.name, (segment_id << 24) | sym.native_offset)

    def symbol_value(self, segment: str, name: str) -> int:
        local = {s.name: s for s in self.layout[segment] + self.aliases[segment]}
        if name in local and self.ctx.segment_ids.get(segment) is not None:
            return (self.ctx.segment_ids[segment] << 24) | local[name].native_offset
        if name in self.globals64:
            return self.globals64[name]
        raise PipelineError(f"{segment}: unresolved symbol {name}")

    def resolve_symbol_bytes(self, segment: str, sym: AssetSymbol) -> tuple[bytes, dict[int, int]]:
        coff = self.coff(sym.pc_object)
        pc_sym = coff.data_symbols[sym.name]
        section = coff.sections[pc_sym.section]
        data = bytearray(section.data[pc_sym.value : pc_sym.value + sym.size64])
        pointers: dict[int, int] = {}
        for offset, sym_index, rtype in section.relocs:
            rel = offset - pc_sym.value
            if rel < 0 or rel >= sym.size64:
                continue
            if rtype != IMAGE_REL_AMD64_ADDR64:
                raise PipelineError(f"{sym.pc_object}: relocation type {rtype} in {sym.name}")
            addend = struct.unpack_from("<q", data, rel)[0]
            target = coff.symbols[sym_index]
            if target.section > 0 and (target.name == coff.sections[target.section].name or target.name.startswith(".")):
                # Section-relative: find the data symbol at that section offset.
                peers = coff.section_symbols.get(target.section, [])
                owner = None
                for peer in peers:
                    if peer.value <= target.value + addend:
                        owner = peer
                if owner is None:
                    raise PipelineError(f"{sym.pc_object}: unresolvable section reloc in {sym.name}")
                value = self.symbol_value(segment, owner.name) + (target.value + addend - owner.value)
            else:
                value = self.symbol_value(segment, target.name) + addend
            if not (0 <= value < (1 << 32)):
                raise PipelineError(f"{sym.name}: relocated value 0x{value:X} does not fit 32 bits")
            struct.pack_into("<Q", data, rel, value)
            pointers[rel] = value
        return bytes(data), pointers

    def build_segment(self, entry: dict[str, object]) -> tuple[bytes, list[Op]]:
        name = str(entry["name"])
        d32 = self.d32[name]
        out = bytearray(self.size64[name])
        ops: list[Op] = []
        cursor32 = 0
        cursor64 = 0

        for sym in self.layout[name]:
            gap = sym.rom_offset - cursor32
            if gap:
                ops.append(Op(cursor64, OP_COPY, gap, src=cursor32))
                out[cursor64 : cursor64 + gap] = d32[cursor32 : sym.rom_offset]
            ref64, pointers = self.resolve_symbol_bytes(name, sym)
            out[sym.native_offset : sym.native_offset + sym.size64] = ref64
            dwarf32 = self.dwarf_cache[sym.psp_object]
            dwarf64 = self.dwarf_cache[sym.pc_object]
            t32 = dwarf32.variables.get(sym.name)
            t64 = dwarf64.variables.get(sym.name)
            if t32 is None or t64 is None:
                raise PipelineError(f"{name}: no DWARF type for {sym.name}")
            walker = SymbolWalker(dwarf32, dwarf64, ref64, sym.native_offset, sym.rom_offset, pointers, ops,
                                  f"{name}:{sym.name}")
            walker.walk(t32, t64, 0, 0, sym.size32, sym.size64)
            cursor32 = sym.rom_offset + sym.size32
            cursor64 = sym.native_offset + sym.size64

        tail = len(d32) - cursor32
        if tail:
            ops.append(Op(cursor64, OP_COPY, tail, src=cursor32))
            out[cursor64 : cursor64 + tail] = d32[cursor32:]

        # Textures are in N64 (ROM) byte order in D64.
        for start, end in self.texture_ranges[name]:
            for rom_pos, length in self.split_by_symbol(name, start, end):
                native = self.rom_to_native(name, rom_pos, length)
                out[native : native + length] = d32[rom_pos : rom_pos + length]
        return bytes(out), ops

    def split_by_symbol(self, segment: str, start: int, end: int) -> list[tuple[int, int]]:
        bounds = {start, end}
        for sym in self.layout[segment]:
            for edge in (sym.rom_offset, sym.rom_offset + sym.size32):
                if start < edge < end:
                    bounds.add(edge)
        edges = sorted(bounds)
        return [(a, b - a) for a, b in zip(edges, edges[1:])]

    def rom_to_native(self, segment: str, rom_pos: int, length: int) -> int:
        """Native offset of a ROM byte run that lies in one size-preserving symbol or gap."""
        previous_end32 = 0
        previous_end64 = 0
        for sym in self.layout[segment]:
            if rom_pos < sym.rom_offset:
                return previous_end64 + (rom_pos - previous_end32)  # gap bytes keep their spacing
            if rom_pos < sym.rom_offset + sym.size32:
                if sym.size32 != sym.size64:
                    raise PipelineError(f"{segment}: texture range at 0x{rom_pos:X} inside widened {sym.name}")
                return sym.native_offset + (rom_pos - sym.rom_offset)
            previous_end32 = sym.rom_offset + sym.size32
            previous_end64 = sym.native_offset + sym.size64
        return previous_end64 + (rom_pos - previous_end32)


# --------------------------------------------------------------------------- OPW1 encoding


def varint(value: int) -> bytes:
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        if value:
            out.append(byte | 0x80)
        else:
            out.append(byte)
            return bytes(out)


def zigzag(value: int) -> int:
    return (value << 1) ^ (value >> 63)


def normalize_ops(ops: list[Op], size64: int) -> list[Op]:
    """Sort, fill gaps with zeros and merge adjacent compatible ops."""
    ops = sorted(ops, key=lambda op: op.dst)
    merged: list[Op] = []
    cursor = 0
    for op in ops:
        if op.dst < cursor:
            raise PipelineError(f"overlapping ops at 0x{op.dst:X}")
        if op.dst > cursor:
            merged.append(Op(cursor, OP_FILL0, op.dst - cursor))
        prev = merged[-1] if merged else None
        if prev is not None and prev.kind == op.kind and prev.dst + prev.length == op.dst:
            if op.kind in (OP_FILL0, OP_FILLFF) or (op.kind == OP_COPY and prev.src + prev.length == op.src):
                prev.length += op.length
                cursor = op.dst + op.length
                continue
        merged.append(Op(op.dst, op.kind, op.length, op.src, op.value))
        cursor = op.dst + op.length
    if cursor < size64:
        merged.append(Op(cursor, OP_FILL0, size64 - cursor))
    return merged


def encode_ops(ops: list[Op]) -> bytes:
    out = bytearray()
    src_cursor = 0
    for op in ops:
        out.append(op.kind)
        if op.kind in (OP_FILL0, OP_FILLFF):
            out += varint(op.length)
        elif op.kind == OP_COPY:
            out += varint(zigzag(op.src - src_cursor)) + varint(op.length)
            src_cursor = op.src + op.length
        elif op.kind == OP_PTR:
            out += struct.pack("<I", op.value)
        else:
            raise PipelineError(f"bad op {op.kind}")
    return bytes(out)


def apply_ops(stream: bytes, d32: bytes, size64: int) -> bytes:
    out = bytearray()
    pos = 0
    src_cursor = 0

    def read_varint() -> int:
        nonlocal pos
        value = shift = 0
        while True:
            byte = stream[pos]
            pos += 1
            value |= (byte & 0x7F) << shift
            shift += 7
            if not byte & 0x80:
                return value

    while pos < len(stream):
        kind = stream[pos]
        pos += 1
        if kind in (OP_FILL0, OP_FILLFF):
            out += (b"\0" if kind == OP_FILL0 else b"\xff") * read_varint()
        elif kind == OP_COPY:
            delta = read_varint()
            src = src_cursor + ((delta >> 1) ^ -(delta & 1))
            length = read_varint()
            out += d32[src : src + length]
            src_cursor = src + length
        elif kind == OP_PTR:
            out += struct.pack("<Q", struct.unpack_from("<I", stream, pos)[0])
            pos += 4
        else:
            raise PipelineError(f"bad op {kind}")
    if len(out) != size64:
        raise PipelineError(f"recipe produced 0x{len(out):X} bytes, expected 0x{size64:X}")
    return bytes(out)


# --------------------------------------------------------------------------- main


def encode_widen_payload(ranges: list[tuple[int, int]], stream: bytes) -> bytes:
    """Per-segment OPW1 payload: texture ranges to restore from the ROM, then ops."""
    out = bytearray(varint(len(ranges)))
    cursor = 0
    for start, end in ranges:
        out += varint(start - cursor) + varint(end - start)
        cursor = end
    return bytes(out) + stream


def apply_opz4(blob: bytes, rom_segments: dict[int, bytes]) -> dict[int, bytes]:
    """Stage 1, as in oot_psp_asset_builder.c: ROM segment -> 32-bit native segment."""
    if blob[:4] != b"OPZ4":
        raise PipelineError("stage 1 transform is not OPZ4")
    count, permutation_count = struct.unpack_from("<II", blob, 4)
    permutations = [blob[12 + i * 8 : 20 + i * 8] for i in range(permutation_count)]
    cursor = 12 + permutation_count * 8
    result: dict[int, bytes] = {}
    for _ in range(count):
        index, size, payload_len, compressed_len = struct.unpack_from("<IIII", blob, cursor)
        cursor += 16
        payload = zlib.decompress(blob[cursor : cursor + compressed_len])
        cursor += compressed_len
        if len(payload) != payload_len:
            raise PipelineError(f"stage 1 payload size mismatch for asset {index}")
        source = rom_segments[index]
        selector_count = (size + 7) // 8
        selectors = payload[:selector_count]
        maps = payload[selector_count:]
        mapped = bytes(
            (source[struct.unpack_from("<I", maps, i * 5)[0]] + maps[i * 5 + 4]) & 0xFF for i in range(len(maps) // 5)
        )
        out = bytearray(source)
        mapped_cursor = 0
        for block, selector in enumerate(selectors):
            offset = block * 8
            block_size = min(8, size - offset)
            if selector < permutation_count:
                out[offset : offset + 8] = bytes(source[offset + i] for i in permutations[selector])
            elif selector == permutation_count:
                out[offset : offset + block_size] = bytes(block_size)
            else:
                out[offset : offset + block_size] = mapped[mapped_cursor : mapped_cursor + block_size]
                mapped_cursor += block_size
        result[index] = bytes(out)
    return result


def regenerate_stage1(pipe: Pipeline, native: list[dict[str, object]], work: Path) -> bytes:
    """OPZ4 from the current PSP objects (the checked-in PSP one predates some sources)."""
    native_names = {str(e["name"]) for e in native}
    rows = []
    with (work / "packed.bin").open("wb") as packed:
        for entry in pipe.entries:
            name = str(entry["name"])
            flags = NATIVE_ASSET_FLAG if name in native_names else 0
            offset = pas.align(packed.tell(), EXTERNAL_VROM_ALIGN)
            if flags:
                packed.write(bytes(offset - packed.tell()))
                packed.write(pipe.ctx.build_native_segment(entry))
            rows.append(
                f'    {{ 0x{int(entry["vrom_start"]):08X}, 0x{int(entry["vrom_end"]):08X}, 0x0, 0x0, '
                f'0x{flags:08X}, 0x{offset:08X}, "{name}" }},'
            )
    (work / "oot_psp_asset_segments.c").write_text("\n".join(rows) + "\n")
    return pss.build_transform(work, ROOT / "extracted" / pipe.version / "baserom", work / "packed.bin")


def emit_sources(pipe: Pipeline, out_dir: Path) -> dict[str, str]:
    lines = ["/* Generated by tools/pc_port_assets.py. */",
             "/* PC asset handles: native asset data is loaded at runtime from data/segments. */", ""]
    for entry in pipe.pc_entries:
        name = entry["name"]
        for suffix, key in (("SegmentStart", "vrom_start"), ("SegmentEnd", "vrom_end"),
                            ("SegmentRomStart", "vrom_start"), ("SegmentRomEnd", "vrom_end")):
            lines += [f".globl _{name}{suffix}", f".set _{name}{suffix}, 0x{int(entry[key]):08X}"]
        lines.append("")
    lines += ["/* Native asset symbols as segmented addresses. */", ""]
    exported: dict[str, int] = {}
    for segment, symbols in pipe.layout.items():
        segment_id = pipe.ctx.segment_ids.get(segment)
        if segment_id is None:
            continue
        for sym in symbols + pipe.aliases[segment]:
            coff_sym = pipe.coff(sym.pc_object).data_symbols[sym.name]
            if coff_sym.storage_class != IMAGE_SYM_CLASS_EXTERNAL or sym.name.startswith("_"):
                continue
            if sym.name in pas.RUNTIME_SYMBOL_SENTINELS:
                continue
            exported.setdefault(sym.name, (segment_id << 24) | sym.native_offset)
    for name, value in sorted(exported.items()):
        lines += [f".globl {name}", f".set {name}, 0x{value:08X}", ""]
    asm = "\n".join(lines)

    table = ["/* Generated by tools/pc_port_assets.py. */", '#include "oot_pc_asset_loader.h"', "",
             "const OotPcExternalAsset gOotPcExternalAssets[] = {"]
    for entry in pipe.pc_entries:
        table.append(
            f"    {{ 0x{int(entry['vrom_start']):08X}, 0x{int(entry['vrom_end']):08X}, "
            f"0x{int(entry['original_vrom_start']):08X}, 0x{int(entry['original_vrom_end']):08X}, "
            f"0x{int(entry['flags']):08X}, 0x{int(entry['vrom_start']) - EXTERNAL_VROM_BASE:08X}, "
            f'"{pas.c_string(str(entry["name"]))}" }},'
        )
    table += ["};", "", "const size_t gOotPcExternalAssetCount =",
              "    sizeof(gOotPcExternalAssets) / sizeof(gOotPcExternalAssets[0]);", ""]
    # Game-facing tables use the shared port API (src/port/psp/oot_psp_asset_loader.h),
    # which the game code calls on both ports.
    messages = pas.build_message_entries(pipe.version, pipe.pc_entries)
    game = ["/* Generated by tools/pc_port_assets.py. */", '#include "oot_psp_asset_loader.h"', ""]
    for key, symbol in (("jpn", "Jpn"), ("nes", "Nes"), ("ger", "Ger"), ("fra", "Fra"), ("staff", "Staff")):
        pas.emit_message_entries(game, f"gOotPsp{symbol}MessageEntries", messages[key])
    with tempfile.TemporaryDirectory() as tmp:
        object_tables = Path(tmp) / "object_tables.c"
        audio_tables = Path(tmp) / "audio_tables.c"
        psp_asset_tables.emit(object_tables, pipe.version)
        psp_audio_tables.generate(pipe.version, audio_tables)
        game_tables = object_tables.read_text()
        audio = audio_tables.read_text()
    sources = {
        "oot_pc_asset_segments.S": asm,
        "oot_pc_asset_tables.c": "\n".join(table),
        "oot_pc_message_tables.c": "\n".join(game),
        "oot_pc_object_tables.c": game_tables.replace("tools/psp_port_asset_tables.py", "tools/pc_port_assets.py"),
        # PE/COFF has no "#pragma weak X = Y" aliases; use an assembler alias.
        "oot_pc_audio_tables.c": re.sub(r"#pragma weak (\w+) = (\w+)",
                                        r'__asm__(".globl \1; .set \1, \2");', audio),
    }
    out_dir.mkdir(parents=True, exist_ok=True)
    for name, text in sources.items():
        (out_dir / name).write_text(text)
    return sources


def build(version: str, out_dir: Path, meta_dir: Path) -> None:
    pipe = Pipeline(version)
    print("loading DWARF ...", flush=True)
    pipe.load_dwarf()
    native = pipe.native_segments()
    errors: list[str] = []
    for entry in native:
        try:
            pipe.plan_segment(entry)
        except PipelineError as exc:
            errors.append(str(exc))
    if errors:
        raise PipelineError("layout failed:\n  " + "\n  ".join(errors[:40]))
    pipe.assign_entries()
    pipe.assign_globals()

    print(f"building {len(native)} native segments ...", flush=True)
    index_of = {str(e["name"]): i for i, e in enumerate(pipe.entries)}
    widen = bytearray(b"OPW1" + struct.pack("<I", len(native)))
    references: dict[str, bytes] = {}
    for entry in native:
        name = str(entry["name"])
        try:
            ref, ops = pipe.build_segment(entry)
            ops = normalize_ops(ops, len(ref))
            stream = encode_ops(ops)
            produced = apply_ops(stream, pipe.d32[name], len(ref))
            if produced != ref:
                first = next(i for i in range(len(ref)) if produced[i] != ref[i])
                count = sum(a != b for a, b in zip(produced, ref))
                owner = max((s for s in pipe.layout[name] if s.native_offset <= first),
                            key=lambda s: s.native_offset, default=None)
                where = f"{owner.name}+0x{first - owner.native_offset:X}" if owner else f"0x{first:X}"
                raise PipelineError(
                    f"{name}: recipe differs from the reference in {count} bytes, first at {where}: "
                    f"got {produced[first & ~7:(first & ~7) + 16].hex()} want {ref[first & ~7:(first & ~7) + 16].hex()}"
                )
        except PipelineError as exc:
            errors.append(str(exc))
            continue
        references[name] = ref
        payload = encode_widen_payload(pipe.texture_ranges[name], stream)
        compressed = zlib.compress(payload, 9)
        widen += struct.pack("<IIIII", index_of[name], int(entry["size"]), len(ref), len(payload), len(compressed))
        widen += compressed
    if errors:
        raise PipelineError(f"{len(errors)} segment(s) failed:\n  " + "\n  ".join(errors[:60]))

    print("regenerating stage 1 and verifying ROM -> D64 ...", flush=True)
    with tempfile.TemporaryDirectory() as tmp:
        stage1 = regenerate_stage1(pipe, native, Path(tmp))
    rom_segments = {index_of[str(e["name"])]: Path(e["source"]).read_bytes() for e in native}
    verify_chain(stage1, bytes(widen), rom_segments, {index_of[n]: r for n, r in references.items()})

    meta_dir.mkdir(parents=True, exist_ok=True)
    (meta_dir / "asset_transform.z").write_bytes(stage1)
    (meta_dir / "asset_widen.z").write_bytes(bytes(widen))
    sources = emit_sources(pipe, out_dir)
    with zipfile.ZipFile(meta_dir / "generated.zip", "w", zipfile.ZIP_DEFLATED) as archive:
        for name, text in sorted(sources.items()):
            info = zipfile.ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))
            info.compress_type = zipfile.ZIP_DEFLATED
            archive.writestr(info, text)
    total = sum(len(r) for r in references.values())
    print(f"native D32 0x{sum(len(pipe.d32[n]) for n in references):X} -> D64 0x{total:X} bytes")
    print(f"wrote {meta_dir}/asset_transform.z ({len(stage1)} B), asset_widen.z ({len(widen)} B), generated.zip")


def apply_widen(blob: bytes, d32_segments: dict[int, bytes], rom_segments: dict[int, bytes]) -> dict[int, bytes]:
    """Texture restore + stage 2, as the first-launch builder does it."""
    if blob[:4] != b"OPW1":
        raise PipelineError("stage 2 transform is not OPW1")
    (count,) = struct.unpack_from("<I", blob, 4)
    cursor = 8
    result: dict[int, bytes] = {}
    for _ in range(count):
        index, size32, size64, payload_len, compressed_len = struct.unpack_from("<IIIII", blob, cursor)
        cursor += 20
        payload = zlib.decompress(blob[cursor : cursor + compressed_len])
        cursor += compressed_len
        if len(payload) != payload_len:
            raise PipelineError(f"stage 2 payload size mismatch for asset {index}")
        pos = 0

        def read() -> int:
            nonlocal pos
            value = shift = 0
            while True:
                byte = payload[pos]
                pos += 1
                value |= (byte & 0x7F) << shift
                shift += 7
                if not byte & 0x80:
                    return value

        d32 = bytearray(d32_segments[index])
        if len(d32) != size32:
            raise PipelineError(f"asset {index}: stage 1 size 0x{len(d32):X} != 0x{size32:X}")
        rom = rom_segments[index]
        range_cursor = 0
        for _ in range(read()):
            start = range_cursor + read()
            length = read()
            d32[start : start + length] = rom[start : start + length]
            range_cursor = start + length
        result[index] = apply_ops(payload[pos:], bytes(d32), size64)
    if cursor != len(blob):
        raise PipelineError("trailing data in stage 2 transform")
    return result


def verify_chain(stage1: bytes, widen: bytes, rom_segments: dict[int, bytes], references: dict[int, bytes]) -> None:
    d32 = apply_opz4(stage1, rom_segments)
    d64 = apply_widen(widen, d32, rom_segments)
    bad = [index for index, ref in references.items() if d64.get(index) != ref]
    if bad or set(d64) != set(references):
        raise PipelineError(f"ROM -> D64 chain differs from the reference for {len(bad)} segment(s): {bad[:10]}")
    print(f"verified {len(references)} segments: ROM -> OPZ4 -> textures -> OPW1 matches the reference")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    b = sub.add_parser("build", help="maintainer: derive PC asset metadata from reference objects")
    b.add_argument("version")
    b.add_argument("--out-dir", type=Path, default=None)
    b.add_argument("--meta-dir", type=Path, default=None)
    r = sub.add_parser("restore", help="extract the checked-in generated sources for a normal build")
    r.add_argument("snapshot", type=Path)
    r.add_argument("out_dir", type=Path)
    r.add_argument("--macho", action="store_true", help="prefix C symbols in assembly for macOS")
    args = parser.parse_args()
    if args.command == "restore":
        args.out_dir.mkdir(parents=True, exist_ok=True)
        with zipfile.ZipFile(args.snapshot) as archive:
            for name in archive.namelist():
                target = args.out_dir / name
                data = archive.read(name)
                if args.macho:
                    if name == "oot_pc_asset_segments.S":
                        data = re.sub(rb"(?m)^([.](?:globl|set) )", rb"\1_", data)
                    elif name == "oot_pc_audio_tables.c":
                        # The snapshot declares audio aliases in inline assembly.
                        # A semicolon starts a comment in Apple's ARM assembler.
                        data = re.sub(
                            rb"[.]globl (\w+); [.]set \1, (\w+)",
                            rb".globl _\1\\n.set _\1, _\2",
                            data,
                        )
                if not target.is_file() or target.read_bytes() != data:
                    target.write_bytes(data)
        return
    if args.command == "build":
        out_dir = args.out_dir or ROOT / "build" / "pc-port" / args.version
        meta_dir = args.meta_dir or ROOT / "assets" / "pc" / args.version
        try:
            build(args.version, out_dir, meta_dir)
        except PipelineError as exc:
            sys.exit(f"error: {exc}")


if __name__ == "__main__":
    main()
