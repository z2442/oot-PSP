#!/usr/bin/env python3
"""Check ME cache ownership in the linked PSP image, including section tails."""
import argparse
import os
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[2]
CACHE_LINE = 64


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('elf', nargs='?', type=Path,
                        default=ROOT / 'build/psp-port/ntsc-1.0/oot-psp-port.base.elf')
    args = parser.parse_args()
    output = subprocess.check_output(
        [os.environ.get('PSP_NM', 'psp-nm'), '-C', '-n', '-S', str(args.elf)], text=True)
    objects = []
    for line in output.splitlines():
        match = re.match(r'^([0-9a-fA-F]+) ([0-9a-fA-F]+) [bBdDgGsS] (.+)$', line)
        if match:
            address, size = (int(match.group(i), 16) for i in (1, 2))
            if size:
                objects.append((match.group(3), address, size))
    by_name = {name: (address, size) for name, address, size in objects}
    # The first two objects (and the texture job ring) are accessed through
    # uncached aliases. The others
    # can publish entire dirty ME cache lines, including their trailing bytes.
    owners = ('gOotPspAudioMeSharedStorage', 'sWakeGeneration', 'sMeScalarStorage',
              'sMixerExecutionState', 'sMixerMeState', 'sMixerCounters',
              'sOotPspAudioMeLocalFlags', 'sOotPspAudioReverbDownsampleCmds',
              'sOotPspAudioMeAssetInvalidations',
              # Media Engine texture jobs (gfx_psp_me_tex.c): uncached ring
              # and the ME-private conversion buffer.
              'gGfxPspMeTexSharedStorage', 'gGfxPspMeTexScratch',
              # Media Engine rendering (oot_psp_me_render.c): mailbox, the
              # ME-written frame state, and the renderer-only asset cache.
              'gOotPspMeRenderMailbox', 'gOotPspMeRenderMeState',
              'sOotPspAssetRangeSerialCache', 'sOotPspAssetRangeSerialCacheNext')
    errors = []
    for owner in owners:
        if owner not in by_name:
            errors.append(f'Missing cache owner: {owner}')
            continue
        address, size = by_name[owner]
        begin = address & -CACHE_LINE
        end = (address + size + CACHE_LINE - 1) & -CACHE_LINE
        if address != begin:
            errors.append(f'{owner} is not cache-line aligned')
        for other, other_address, other_size in objects:
            if other != owner and other_address < end and other_address + other_size > begin:
                errors.append(f'{owner} shares a cache line with {other} '
                              f'at 0x{other_address:08X}')
    if errors:
        raise SystemExit('\n'.join(errors))
    print(f'ME cache layout: {len(owners)} owners isolated from neighboring globals')

    entry = subprocess.check_output(
        [os.environ.get('PSP_OBJDUMP', 'psp-objdump'), '-d', '--disassemble=meLibOnProcess',
         str(args.elf)], text=True)
    operations = {int(value, 16) for value in re.findall(r'\bcache\s+0x([0-9a-f]+),', entry)}
    if operations != {0x11, 0x13}:
        raise SystemExit(f'ME entry must discard both cache tags without writeback: {operations}')
    if re.search(r'\b(?:sp|jal|jalr|bal)\b', entry):
        raise SystemExit('ME cache reset must precede all C stack accesses and function calls')
    if '4080e000' not in entry.lower() or '4080e800' not in entry.lower():
        raise SystemExit('ME entry must zero both cache tag registers before invalidation')
    print('ME entry: both tag ways invalidated; no dirty writeback, stack access or C calls')
    check_render_regions(args.elf, objects)


RENDERER_MEMBERS = ('gfx_fast3d.o', 'gfx_scegu.o', 'gfx_cc.o', 'gfx_psp_submit.o', 'gfx_psp_me_tex.o',
                    'psp_texture_manager.o')


def member_data_symbols(archive, members=None):
    output = subprocess.check_output([os.environ.get('PSP_NM', 'psp-nm'), '-A', '-S', '--defined-only',
                                      str(archive)], text=True)
    names = {}
    for line in output.splitlines():
        match = re.match(r'^[^:]*:([^:]+):[0-9a-fA-F]+ ([0-9a-fA-F]+) ([bBdDsSgGcCvV]) (.+)$', line)
        if match and int(match.group(2), 16) and (members is None or match.group(1) in members):
            names[match.group(4)] = names.get(match.group(4), 0) + 1
    return names


def check_render_regions(elf, objects):
    by_name = {name: address for name, address, _ in objects}
    output = subprocess.check_output([os.environ.get('PSP_NM', 'psp-nm'), '-n', str(elf)], text=True)
    symbols = dict(reversed(line.split()[::2]) for line in output.splitlines() if len(line.split()) == 3)
    if '__oot_me_render_bss_start' not in symbols:
        print('ME render regions: not an ME-render build')
        return
    code = int(symbols['__oot_render_code'], 16)
    end = int(symbols['__oot_render_end'], 16)
    if code % CACHE_LINE or end % 4 or not code <= int(symbols['gfx_run_body'], 16) < end:
        raise SystemExit('ME code image must be aligned and contain gfx_run_body')
    if end - code > 192 * 1024:
        raise SystemExit('ME code image exceeds the local storage in oot_psp_me_render.h')
    print(f'ME renderer code fits in local memory ({end - code} bytes)')
    regions = []
    for kind in ('data', 'bss'):
        begin = int(symbols[f'__oot_me_render_{kind}_start'], 16)
        end = int(symbols[f'__oot_me_render_{kind}_end'], 16)
        if begin % CACHE_LINE or end % CACHE_LINE:
            raise SystemExit(f'ME render {kind} region is not cache-line aligned')
        regions.append((begin, end))

    def inside(address, size):
        return any(begin <= address and address + size <= end for begin, end in regions)

    library = Path(elf).parent / 'liboot_psp_platform.a'
    sdk = subprocess.check_output([os.environ.get('PSP_CONFIG', 'psp-config'), '-p'], text=True).strip()
    expected = member_data_symbols(library, RENDERER_MEMBERS)
    for name, count in member_data_symbols(Path(sdk) / 'lib' / 'libpspgu.a').items():
        expected[name] = expected.get(name, 0) + count
    found = {}
    errors = []
    for name, address, size in objects:
        overlaps = any(begin < address + size and address < end for begin, end in regions)
        if not overlaps:
            continue
        if name not in expected:
            errors.append(f'{name} is not renderer data but lies in an ME render region')
        elif not inside(address, size):
            errors.append(f'{name} straddles an ME render region boundary')
        found[name] = found.get(name, 0) + 1
    # Mailboxes in .uncached are only ever accessed uncached; they stay out.
    uncached = {'gGfxPspMeTexSharedStorage', 'gOotPspMeRenderMailbox'}
    for name in expected:
        # Archive members dropped by --gc-sections never reach the image, and
        # statics can share a name; require at least one linked copy inside.
        if name in by_name and name not in uncached and found.get(name, 0) == 0:
            errors.append(f'renderer data {name} lies outside the ME render regions')
    if errors:
        raise SystemExit('\n'.join(errors))
    total = sum(end - begin for begin, end in regions)
    print(f'ME render regions: {sum(found.values())} renderer/libgu objects in {total // 1024} KiB of '
          'cache-line-isolated memory')


if __name__ == '__main__':
    main()
