#!/usr/bin/env python3
"""Inspect recorded GPU packets without launching a game or compiling shaders.

This is a partial state inspector, not a GPU emulator. Draw ordinals include copy
and predicated draw packets and differ from trace_replay_draw_limit. Vertex bytes
are interpreted as float32 for inspection, not decoded using a shader declaration.
See docs/gpu-traces.md.
"""

import argparse
import bisect
import collections
import hashlib
import json
import math
import struct
import sys
from pathlib import Path

MAGIC = 0x52545852
VERSION = 1
MEMORY_SIZE = 0x20000000
PAGE_SIZE = 4096
REGISTER_COUNT = 0x10000
CONSTANT_BASES = {0: 0x4000, 1: 0x4800, 2: 0x4900, 3: 0x4908, 4: 0x2000}


class TraceError(ValueError):
    pass


class RecordedMemory:
    """Sparse physical memory plus exact coverage; absent bytes stay unknown."""

    def __init__(self):
        self.pages = {}
        self.coverage = []

    def write(self, address, data):
        if address >= MEMORY_SIZE or len(data) > MEMORY_SIZE - address:
            raise TraceError('memory write outside physical memory')
        end = address + len(data)
        cursor = address
        while cursor < end:
            page, offset = divmod(cursor, PAGE_SIZE)
            count = min(PAGE_SIZE - offset, end - cursor)
            self.pages.setdefault(page, bytearray(PAGE_SIZE))[offset:offset + count] = \
                data[cursor - address:cursor - address + count]
            cursor += count
        if end == address:
            return
        first = bisect.bisect_left(self.coverage, (address,))
        if first and self.coverage[first - 1][1] >= address:
            first -= 1
            address = self.coverage[first][0]
        last = first
        while last < len(self.coverage) and self.coverage[last][0] <= end:
            end = max(end, self.coverage[last][1])
            last += 1
        self.coverage[first:last] = [(address, end)]

    def read(self, address, size):
        if address >= MEMORY_SIZE or size > MEMORY_SIZE - address:
            raise TraceError('memory read outside physical memory')
        result = bytearray(size)
        cursor = address
        while cursor < address + size:
            page, offset = divmod(cursor, PAGE_SIZE)
            count = min(PAGE_SIZE - offset, address + size - cursor)
            if page in self.pages:
                result[cursor - address:cursor - address + count] = \
                    self.pages[page][offset:offset + count]
            cursor += count
        index = bisect.bisect_right(self.coverage, (address, MEMORY_SIZE)) - 1
        complete = not size or (index >= 0 and self.coverage[index][1] >= address + size)
        return bytes(result), complete


def words(data, endian):
    if len(data) % 4:
        raise TraceError('unaligned dword payload')
    return struct.unpack(endian + 'I' * (len(data) // 4), data)


def float_words(values):
    return struct.unpack('<' + 'f' * len(values), struct.pack('<' + 'I' * len(values), *values))


def json_float(value):
    if math.isfinite(value):
        return value
    return 'NaN' if math.isnan(value) else 'Infinity' if value > 0 else '-Infinity'


def shader_id(data):
    # Intentionally named in the report: this is NOT the SDK's ucode hash.
    return hashlib.sha256(data).hexdigest()[:16]


def analyze(path, vertex_slots, vertex_words, selected_draws=None):
    blob = path.read_bytes()
    if len(blob) < 16:
        raise TraceError('truncated trace header')
    magic, version, title_id, _ = struct.unpack_from('<4I', blob)
    if magic != MAGIC:
        raise TraceError('not an RXTR trace')
    if version != VERSION:
        raise TraceError(f'unsupported trace version {version}, expected {VERSION}')
    memory = RecordedMemory()
    registers = [0] * REGISTER_COUNT
    shaders = [None, None]
    warnings = collections.Counter()
    opcodes = collections.Counter()
    commands = collections.Counter()
    memory_ranges = []
    draws = []
    draw_count = 0
    packet = None
    swapped = False
    position = 16

    def write(index, values):
        if index >= REGISTER_COUNT or len(values) > REGISTER_COUNT - index:
            raise TraceError('register write outside register file')
        registers[index:index + len(values)] = values

    def read(address, size):
        data, complete = memory.read(address, size)
        if not complete:
            warnings['requested memory not fully recorded; missing bytes shown as zero'] += 1
        return data, complete

    def execute(data):
        nonlocal draw_count
        header, *payload = words(data, '>')
        kind = header >> 30
        expected = 2 if kind == 1 else 0 if kind == 2 else ((header >> 16) & 0x3fff) + 1
        if len(payload) != expected:
            raise TraceError('packet payload count does not match header')
        if kind == 0:
            write(header & 0x7fff, [payload[-1]] if header & 0x8000 else payload)
            return
        if kind == 1:
            write(header & 0x7ff, payload[:1])
            write((header >> 11) & 0x7ff, payload[1:2])
            return
        if kind == 2:
            return
        opcode = (header >> 8) & 127
        opcodes[opcode] += 1
        if header & 1:
            warnings['draw/bin predicates are not evaluated'] += 1
        if opcode in (0x55, 0x56):
            write(payload[0] & 0xffff, payload[1:])
        elif opcode in (0x2d, 0x2f):
            if len(payload) < (1 if opcode == 0x2d else 3):
                raise TraceError('truncated constant-load packet')
            offset = payload[0] if opcode == 0x2d else payload[1]
            base = CONSTANT_BASES.get((offset >> 16) & 255)
            if base is None:
                warnings['unsupported constant bank'] += 1
            else:
                values = payload[1:]
                if opcode == 0x2f:
                    raw, _ = read(payload[0] & 0x1fffffff, (payload[2] & 0xfff) * 4)
                    values = words(raw, '>')
                write(base + (offset & 0x7ff), values)
        elif opcode in (0x27, 0x2b):
            if len(payload) < 2:
                raise TraceError('truncated shader-load packet')
            shader_type = payload[0] & 3
            start, count = payload[1] >> 16, payload[1] & 0xffff
            if start:
                warnings['nonzero shader start offset is not emulated'] += 1
            if shader_type < 2:
                if opcode == 0x27:
                    code, complete = read(payload[0] & 0x1ffffffc, count * 4)
                else:
                    if len(payload) < count + 2:
                        raise TraceError('truncated immediate shader')
                    code = struct.pack('>' + 'I' * count, *payload[2:2 + count])
                    complete = True
                shaders[shader_type] = shader_id(code) if complete and not start else None
        elif opcode in (0x22, 0x36):
            ordinal = draw_count
            draw_count += 1
            if selected_draws is not None and ordinal not in selected_draws:
                return
            constants = float_words(registers[0x4400:0x4800])
            vertex = []
            for slot in vertex_slots:
                a, b = registers[0x4800 + slot * 2:0x4802 + slot * 2]
                if a & 3 != 3:
                    continue
                address = a & 0x1ffffffc
                count = min((b >> 2) & 0xffffff, vertex_words)
                raw, complete = read(address, count * 4)
                # xenos::Endian: none, 8-in-16, 8-in-32, 16-in-32.
                if b & 3 == 1:
                    raw = b''.join(raw[i:i + 2][::-1] for i in range(0, len(raw), 2))
                elif b & 3 == 2:
                    raw = b''.join(raw[i:i + 4][::-1] for i in range(0, len(raw), 4))
                elif b & 3 == 3:
                    raw = b''.join(raw[i + 2:i + 4] + raw[i:i + 2] for i in range(0, len(raw), 4))
                values = struct.unpack('<' + 'f' * count, raw)
                vertex.append({'slot': slot, 'address': hex(address), 'size_words': (b >> 2) & 0xffffff,
                               'recorded': complete, 'values': [json_float(v) for v in values]})
            draws.append({'draw': ordinal, 'vs': shaders[0], 'ps': shaders[1], 'vertex': vertex,
                          'texture_fetch': registers[0x4800:0x48c0], 'mode': registers[0x2208] & 7,
                          'scissor': [hex(registers[i]) for i in (0x2081, 0x2082)],
                          'ps_c0_15': [[json_float(v) for v in constants[i:i + 4]] for i in range(0, 64, 4)],
                          'nonfinite_ps': [i for i, v in enumerate(constants) if not math.isfinite(v)],
                          'blend': hex(registers[0x2201]), 'colorcontrol': hex(registers[0x2202])})
        else:
            warnings[f'PM4 opcode 0x{opcode:02x} not emulated'] += 1

    while position < len(blob):
        if len(blob) - position < 16:
            raise TraceError('truncated command header')
        kind, address, param, size = struct.unpack_from('<4I', blob, position)
        position += 16
        padded_size = (size + 3) & ~3
        if padded_size > len(blob) - position:
            raise TraceError('truncated command payload')
        data = blob[position:position + size]
        position += padded_size
        commands[kind] += 1
        if kind == 0:
            if packet is not None or not size:
                raise TraceError('nested or empty packet start')
            packet = data
        elif kind == 1:
            if packet is None:
                raise TraceError('packet end without start')
            execute(packet)
            packet = None
        elif kind == 2:
            memory.write(address, data)
            memory_ranges.append((address, address + size))
        elif kind == 4:
            write(address, words(data, '<'))
        elif kind == 6:
            if param < 2:
                shaders[param] = shader_id(data)
        elif kind == 7:
            swapped = True
            if position < len(blob):
                warnings['trailing commands after swap ignored, as in replay'] += 1
            break
        elif kind not in (3, 5):
            raise TraceError(f'unknown trace command {kind}')
    if packet is not None or not swapped:
        raise TraceError('trace ends before its packet end or swap')
    return {'trace': str(path), 'format_version': version, 'title_id': f'{title_id:08X}',
            'shader_id_scheme': 'SHA-256 of big-endian ucode, first 16 hex digits; not the SDK ucode hash',
            'draw_numbering': 'zero-based raw draw packets, including copies and predicates',
            'limitations': ['partial PM4 state inspection; no GPU execution or predicate evaluation',
                            'vertex float32 values may actually represent packed integers or other formats',
                            'nonfinite numbers use JSON strings; unread memory is marked recorded=false'],
            'draw_count': draw_count, 'draws': draws, 'opcodes': dict(opcodes),
            'commands': dict(commands), 'memory_ranges': memory_ranges, 'warnings': dict(warnings)}


def slots_argument(text):
    if text == 'all':
        return list(range(96))
    slots = set()
    try:
        for part in text.split(','):
            ends = [int(x) for x in part.split('-')]
            if any(x < 0 or x > 95 for x in ends):
                raise ValueError()
            if len(ends) == 1:
                slots.add(ends[0])
            elif len(ends) == 2 and ends[0] <= ends[1]:
                slots.update(range(ends[0], ends[1] + 1))
            else:
                raise ValueError()
        if not slots or min(slots) < 0 or max(slots) > 95:
            raise ValueError()
    except ValueError as error:
        raise argparse.ArgumentTypeError('use slots 0-95, e.g. 0,93-95 or all') from error
    return sorted(slots)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('trace', type=Path, help='recorded .xtr file')
    parser.add_argument('--output', type=Path, help='JSON report, default <trace>.commands.json')
    parser.add_argument('--vertex-slots', type=slots_argument, default=slots_argument('0,93-95'))
    parser.add_argument('--vertex-words', type=int, default=96, help='maximum float32 words per vertex slot')
    parser.add_argument('--draw', type=int, action='append', help='only export this raw draw ordinal; repeatable')
    args = parser.parse_args()
    if not 0 <= args.vertex_words <= 4096 or any(x < 0 for x in args.draw or []):
        parser.error('vertex-words must be 0-4096 and draw ordinals nonnegative')
    output = args.output or args.trace.with_suffix('.commands.json')
    if output.resolve() == args.trace.resolve():
        parser.error('output must not overwrite the input trace')
    try:
        result = analyze(args.trace, args.vertex_slots, args.vertex_words,
                         set(args.draw) if args.draw is not None else None)
        output.write_text(json.dumps(result, indent=2, allow_nan=False), encoding='utf-8')
    except (OSError, TraceError, struct.error) as error:
        print(f'{args.trace}: {error}', file=sys.stderr)
        return 2
    print(f'{args.trace.name}: {result["draw_count"]} raw draw packets, '
          f'{len(result["draws"])} exported; {output}')
    if result['warnings']:
        print('Partial inspection: see warnings and limitations in the JSON report.')
    return 0


if __name__ == '__main__':
    sys.exit(main())
