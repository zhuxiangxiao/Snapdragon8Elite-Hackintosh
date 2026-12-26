#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check PianoThermal's TSENS sensor map (package/PianoThermal/Tsens.h, printed by its host test with --map) against the piano DT.

    check-thermal-map.py PIANO.dtb MAP.txt

For every qcom,tsens-v2 node: its TM address and #qcom,sensors; for every thermal zone on one of them (thermal-sensors = <&tsens N>):
the zone's name (minus "-thermal"), its passive trip and hysteresis, its hot and critical trips, all against the map's row for that
controller and sensor. Exit 1 on any difference (the DT is decompiled with dtc; nothing is written).
"""
import re
import subprocess
import sys


def _cells(value):
    if not isinstance(value, str):
        return []
    out = []
    for grp in re.findall(r'<([^>]*)>', value):
        for tok in grp.split():
            if re.fullmatch(r'(?:0[xX][0-9a-fA-F]+|[0-9]+)', tok):
                out.append(int(tok, 0))
    return out


def _tree(dts):
    root = {'name': '/', 'props': {}, 'children': []}
    stack = [root]
    for raw in dts.split('\n'):
        s = raw.strip()
        if not s or s.startswith('/dts-v1/') or s.startswith('//') or s.startswith('/memreserve/'):
            continue
        if s.endswith('{'):
            name = s[:-1].strip()
            if ':' in name and not name.startswith('/'):
                name = name.split(':', 1)[1].strip()
            node = {'name': name, 'props': {}, 'children': []}
            stack[-1]['children'].append(node)
            stack.append(node)
        elif s.startswith('}'):
            if len(stack) > 1:
                stack.pop()
        elif s.endswith(';'):
            body = s[:-1]
            if '=' in body:
                key, value = body.split('=', 1)
                stack[-1]['props'][key.strip()] = value.strip()
            else:
                stack[-1]['props'][body.strip()] = True
    return root


def _walk(node):
    yield node
    for child in node['children']:
        yield from _walk(child)


def parse(dts):
    root = _tree(dts)
    tsens = {}   # int phandle -> (tm address, sensors)
    for node in _walk(root):
        props = node['props']
        compat = props.get('compatible', '')
        if not isinstance(compat, str) or '"qcom,tsens-v2"' not in compat:
            continue
        reg = _cells(props.get('reg', ''))
        count = _cells(props.get('#qcom,sensors', ''))
        ph = _cells(props.get('phandle', '')) or _cells(props.get('linux,phandle', ''))
        if reg and count and ph:
            tm = ((reg[0] << 32) | reg[1]) if len(reg) >= 2 else reg[0]
            tsens[ph[0]] = (tm, count[0])

    zones = {}   # (tm, sensor) -> dict
    for tz_node in (n for n in _walk(root) if n['name'] == 'thermal-zones'):
        for znode in tz_node['children']:
            ts = _cells(znode['props'].get('thermal-sensors', ''))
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
                    temp = _cells(tp.get('temperature', ''))
                    if temp:
                        trip['temperature'] = temp[0]
                    hyst = _cells(tp.get('hysteresis', ''))
                    if hyst:
                        trip['hysteresis'] = hyst[0]
                    tmatch = re.search(r'"(\w+)"', tp.get('type', '')) if isinstance(tp.get('type'), str) else None
                    if tmatch:
                        trip['type'] = tmatch.group(1)
                    if 'temperature' in trip:
                        trips.append(trip)
            zones[(tsens[ts[0]][0], ts[1])] = {'name': zname, 'trips': trips}
    return tsens, zones


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    dts = subprocess.run(['dtc', '-q', '-I', 'dtb', '-O', 'dts', sys.argv[1]], check=True, capture_output=True, text=True).stdout
    tsens, zones = parse(dts)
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
