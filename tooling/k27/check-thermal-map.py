#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check PianoThermal's TSENS sensor map (package/PianoThermal/Tsens.h, printed by its host test with --map) against the piano DT.

    check-thermal-map.py PIANO.dtb MAP.txt

For every qcom,tsens-v2 node: its TM address and #qcom,sensors; for every thermal zone on one of them (thermal-sensors = <&tsens N>):
the zone's name (minus "-thermal"), its passive trip and hysteresis, its hot and critical trips, all against the map's row for that
controller and sensor. Exit 1 on any difference (reads the binary FDT directly; nothing is written).
"""
from pathlib import Path
import struct
import sys


def _u32s(raw):
    if not raw:
        return []
    n = len(raw) // 4
    return list(struct.unpack(f'>{n}I', raw[:n * 4]))


def _strings(raw):
    return [s.decode('utf-8', 'replace') for s in raw.rstrip(b'\x00').split(b'\x00')] if raw else []


def _read_fdt(data):
    magic, total, structure, strings = struct.unpack_from('>4I', data)
    if magic != 0xd00dfeed or total > len(data):
        raise ValueError('not a flattened device tree')
    at, stack, root = structure, [], None
    while at < len(data):
        token = struct.unpack_from('>I', data, at)[0]
        at += 4
        if token == 1:
            end = data.index(b'\x00', at)
            name = data[at:end].decode('utf-8', 'replace')
            at = (end + 4) & ~3
            node = {'name': name or '/', 'props': {}, 'children': []}
            if stack:
                stack[-1]['children'].append(node)
            else:
                root = node
            stack.append(node)
        elif token == 2:
            stack.pop()
        elif token == 3:
            size, offset = struct.unpack_from('>II', data, at)
            at += 8
            k_end = data.index(b'\x00', strings + offset)
            key = data[strings + offset:k_end].decode('utf-8', 'replace')
            stack[-1]['props'][key] = data[at:at + size]
            at = (at + size + 3) & ~3
        elif token == 4:
            continue
        elif token == 9:
            return root
        else:
            raise ValueError(f'bad FDT token {token}')
    return root


def _walk(node):
    yield node
    for child in node['children']:
        yield from _walk(child)


def parse(data):
    root = _read_fdt(data)
    tsens = {}   # int phandle -> (tm address, sensors)
    for node in _walk(root):
        props = node['props']
        if 'qcom,tsens-v2' not in _strings(props.get('compatible', b'')):
            continue
        reg = _u32s(props.get('reg', b''))
        count = _u32s(props.get('#qcom,sensors', b''))
        ph = _u32s(props.get('phandle', b'')) or _u32s(props.get('linux,phandle', b''))
        if reg and count and ph:
            tm = ((reg[0] << 32) | reg[1]) if len(reg) >= 2 else reg[0]
            tsens[ph[0]] = (tm, count[0])

    zones = {}   # (tm, sensor) -> dict
    for tz_node in (n for n in _walk(root) if n['name'] == 'thermal-zones'):
        for znode in tz_node['children']:
            ts = _u32s(znode['props'].get('thermal-sensors', b''))
            if len(ts) < 2 or ts[0] not in tsens:
                continue
            zname = znode['name']
            if zname.endswith('-thermal'):
                zname = zname[:-len('-thermal')]
            trips = []
            for sub in znode['children']:
                if sub['name'] != 'trips':
                    continue
                for tnode in sub['children']:
                    tp = tnode['props']
                    trip = {}
                    temp = _u32s(tp.get('temperature', b''))
                    if temp:
                        trip['temperature'] = temp[0]
                    hyst = _u32s(tp.get('hysteresis', b''))
                    if hyst:
                        trip['hysteresis'] = hyst[0]
                    ttype = _strings(tp.get('type', b''))
                    if ttype and ttype[0]:
                        trip['type'] = ttype[0]
                    if 'temperature' in trip:
                        trips.append(trip)
            zones[(tsens[ts[0]][0], ts[1])] = {'name': zname, 'trips': trips}
    return tsens, zones


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    tsens, zones = parse(Path(sys.argv[1]).read_bytes())
    rows = {}
    for line in open(sys.argv[2]):
        tm, count, sensor, name, passive, hyst, hot, critical = line.split()
        rows[(int(tm, 16), int(sensor))] = (int(count), name, int(passive), int(hyst), int(hot), int(critical))
    errors = []
    counts = {tm: n for tm, n in tsens.values()}
    for (tm, sensor), (count, name, passive, hyst, hot, critical) in sorted(rows.items()):
        if counts.get(tm) != count:
            errors.append(f'{tm:#x}: {count} sensors in the map, {counts.get(tm)} in the DT')
        z = zones.get((tm, sensor))
        if not z:
            errors.append(f'{tm:#x} s{sensor} {name}: no thermal zone in the DT')
            continue
        trips = {t.get('type'): t for t in z['trips']}
        want = (z['name'], trips.get('passive', {}).get('temperature', 0) // 100, trips.get('passive', {}).get('hysteresis', 0) // 100,
                trips.get('hot', {}).get('temperature', 0) // 100, trips.get('critical', {}).get('temperature', 0) // 100)
        if want != (name, passive, hyst, hot, critical):
            errors.append(f'{tm:#x} s{sensor}: map {(name, passive, hyst, hot, critical)}, DT {want}')
    for key, z in zones.items():
        if key not in rows:
            errors.append(f'{key[0]:#x} s{key[1]} {z["name"]}: in the DT, not in the map')
    if len(counts) != 4:
        errors.append(f'{len(counts)} qcom,tsens-v2 nodes in the DT, the map has 4')
    if errors:
        print('check-thermal-map: ' + '\n  '.join(errors))
        sys.exit(1)
    print(f'check-thermal-map: {len(rows)} sensors on {len(counts)} controllers match the DT\'s thermal zones')


if __name__ == '__main__':
    main()
