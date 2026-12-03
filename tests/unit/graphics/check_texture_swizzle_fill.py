#!/usr/bin/env python3
"""Checks how every backend fills the components a texture format lacks.

A 2-component format reads as RGRG and a 3-component one as RGBR (has207/xenia-edge
1ef5f8ee7, ef879fea9, from xenios-jp's results), in the host format tables of the D3D12,
D3D11, Vulkan and native texture caches, including Vulkan's fallbacks for unaligned
textures. The tables are private to the backends, so they are checked in the source.
A format whose host swizzle reorders components (6_5_5, whose load shader swaps green and
blue) keeps its order: only the filled components are checked.

Usage: check_texture_swizzle_fill.py [repository root]   exit 1 on a violation
(CTest: unit.texture_swizzle_fill)
"""

import os
import re
import sys

TWO_COMPONENT = [
    'k_8_8', 'k_16_16', 'k_16_16_EXPAND', 'k_16_16_FLOAT', 'k_32_32', 'k_32_32_FLOAT',
    'k_32_AS_8_8', 'k_32_AS_8_8_INTERLACED', 'k_16_16_MPEG', 'k_16_16_MPEG_INTERLACED',
    'k_DXN', 'k_CTX1',
]
THREE_COMPONENT = [
    'k_5_6_5', 'k_6_5_5', 'k_10_11_11', 'k_11_11_10', 'k_10_11_11_AS_16_16_16_16',
    'k_11_11_10_AS_16_16_16_16', 'k_Cr_Y1_Cb_Y0_REP', 'k_Y1_Cr_Y0_Cb_REP',
]
# Vulkan's and the native renderer's fallbacks for unaligned textures.
FALLBACKS = {
    'kHostFormatGBGRUnaligned': 3,
    'kHostFormatBGRGUnaligned': 3,
    'kHostFormatDXNUnaligned': 2,
}
FILES = [
    'src/graphics/d3d12/texture_cache.cpp',
    'src/graphics/d3d11/texture_cache.cpp',
    'src/graphics/vulkan/texture_cache.cpp',
    'src/graphics/native/texture_cache.cpp',
]
SWIZZLE = re.compile(
    r'XE_GPU_TEXTURE_SWIZZLE_([RGBA01]{4})\b|XE_GPU_MAKE_TEXTURE_SWIZZLE\(\s*([RGBA01])\s*,'
    r'\s*([RGBA01])\s*,\s*([RGBA01])\s*,\s*([RGBA01])\s*\)')


def components(match):
    if match.group(1):
        return match.group(1)
    return ''.join(match.group(i) for i in range(2, 6))


def check(swizzle, component_count):
    """The filled components follow the format's own: B, A = R, G for 2; A = R for 3."""
    if component_count == 2:
        return swizzle[2] == swizzle[0] and swizzle[3] == swizzle[1]
    return swizzle[3] == swizzle[0]


def main():
    root = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), '..',
                                                              '..', '..')
    errors = []
    for path in FILES:
        text = open(os.path.join(root, path), encoding='utf-8').read()
        parts = re.split(r'//\s*(k_[0-9A-Za-z_]+)\b', text)
        seen = {}
        for i in range(1, len(parts) - 1, 2):
            name = parts[i]
            if name not in TWO_COMPONENT and name not in THREE_COMPONENT:
                continue
            found = list(SWIZZLE.finditer(parts[i + 1].split('};')[0]))
            if not found:
                continue  # A comment naming the format, not its entry.
            swizzle = components(found[0])
            seen[name] = swizzle
            count = 2 if name in TWO_COMPONENT else 3
            if not check(swizzle, count):
                errors.append(f'{path}: {name} reads as {swizzle}')
        for name in TWO_COMPONENT + THREE_COMPONENT:
            if name not in seen:
                errors.append(f'{path}: no host format entry found for {name}')
        for name, count in FALLBACKS.items():
            match = re.search(r'::%s = \{(.*?)\};' % name, text, re.S)
            if not match:
                continue  # Only Vulkan and the native renderer have them.
            found = SWIZZLE.search(match.group(1))
            if not found or not check(components(found), count):
                errors.append(f'{path}: {name} reads as {components(found) if found else "?"}')
    for error in errors:
        print(error)
    if errors:
        return 1
    print('Lacking texture components are filled with the format\'s own in every backend')
    return 0


if __name__ == '__main__':
    sys.exit(main())
