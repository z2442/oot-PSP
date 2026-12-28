#!/usr/bin/env python3
"""Derive the PSP_ME_RENDER linker script from PSPSDK's linkfile.prx.

With the Media Engine renderer, two processors with separate, non-coherent
data caches write renderer state. Any cache line shared between renderer data
and other data would let one processor's write-back overwrite the other's
newer bytes. Collect every writable section of the renderer objects (and of
libpspgu, whose globals hold the GU list cursor) into two regions that begin
and end on 64-byte boundaries:

  .merender.data  initialized data, placed before .data
  .merender.bss   zeroed data, placed after .sbss (so gp-relative .sbss
                  accesses of other libraries stay within range of _gp)

libpspgu reaches its .sbss through absolute addresses only, so excluding it
from .sbss is safe; test_psp_me_cache_layout.py checks the linked result.
"""
import argparse
import re
from pathlib import Path

RENDERER_OBJECTS = (
    'gfx_fast3d.o',
    'gfx_scegu.o',
    'gfx_cc.o',
    'gfx_psp_submit.o',
    'gfx_psp_me_tex.o',
    'psp_texture_manager.o',
)
PLATFORM_LIBRARY = '*liboot_psp_platform.a'
GU_LIBRARY = '*libpspgu.a'


def inputs(sections):
    lines = [f'    {PLATFORM_LIBRARY}:{name}({sections})' for name in RENDERER_OBJECTS]
    lines.append(f'    {GU_LIBRARY}:*({sections})')
    return '\n'.join(lines)


def region(name, sections):
    return (f'  . = ALIGN(64);\n'
            f'  .merender.{name} :\n'
            f'  {{\n'
            f'    __oot_me_render_{name}_start = .;\n'
            f'{inputs(sections)}\n'
            f'    . = ALIGN(64);\n'
            f'    __oot_me_render_{name}_end = .;\n'
            f'  }}\n')


def transform(text):
    marker = '    *(.text .stub .text.* .gnu.linkonce.t.*)'
    # Collect only instructions, leaving jump tables and other data in RAM.
    if text.count(marker) != 1:
        raise SystemExit('linkfile.prx layout changed: .text inputs')
    text = text.replace(marker, '    . = ALIGN(64);\n    __oot_render_code = .;\n' +
                        inputs('.text .text.*') +
                        '\n    *(.text.OotPsp_GetExternalAssetRangeSerial .text.OotPsp_IsLoadedNativeExternalAssetRange'
                        ' .text.OotPspFrameInterpolation_Resolve .text.OotTexture_GetVertexAlpha'
                        ' .text.OotPsp_MemcpyVfpu .text.OotPspMeRender_UpdateStall'
                        ' .text.OotPspMeRender_DcacheWritebackRange)' +
                        '\n    __oot_render_end = .;\n' + marker)
    data = region('data', '.data .data.* .gnu.linkonce.d.* .sdata .sdata.* .gnu.linkonce.s.*')
    bss = region('bss', '.sbss .sbss.* .gnu.linkonce.sb.* .bss .bss.* .gnu.linkonce.b.* COMMON')

    data_match = re.search(r'^  \.data\s*:\s*$', text, re.M)
    if not data_match:
        raise SystemExit('linkfile.prx layout changed: no .data output section')
    text = text[:data_match.start()] + data + text[data_match.start():]

    sbss_input = '*(.sbss .sbss.* .gnu.linkonce.sb.*)'
    if text.count(sbss_input) != 1:
        raise SystemExit('linkfile.prx layout changed: .sbss inputs')
    text = text.replace(sbss_input, f'*(EXCLUDE_FILE({GU_LIBRARY}:*) .sbss .sbss.* .gnu.linkonce.sb.*)')

    sbss_match = re.search(r'^  \.sbss\s*:\s*\n  \{.*?\n  \}\n', text, re.M | re.S)
    if not sbss_match:
        raise SystemExit('linkfile.prx layout changed: no .sbss output section')
    return text[:sbss_match.end()] + bss + text[sbss_match.end():]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('source', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    args.output.write_text(transform(args.source.read_text()))


if __name__ == '__main__':
    main()
