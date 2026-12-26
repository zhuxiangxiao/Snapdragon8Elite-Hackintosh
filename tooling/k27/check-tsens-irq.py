#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check PianoThermal's uplow interrupt table (package/PianoThermal/TsensIrq.h, printed by tests/uplow_host --map) against the piano DT.

    check-tsens-irq.py PIANO.dtb MAP.txt

For every qcom,tsens-v2 node: its TM address, interrupt-names "uplow" then "critical", interrupts <0 SPI 4> each (GIC SPI, level
high), and the interrupt parent it inherits (its own interrupt-parent or its nearest ancestor's) being the arm,gic-v3 node; the map's
row for that TM address must name the same two SPIs. Also prints, for information, which PDC pin each uplow SPI is the output of
(qcom,pdc-ranges): the line passes through the PDC, which nothing here programs. Exit 1 on any difference (reads the binary FDT
directly; nothing is written).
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
    nodes = []
    stack = []
    at = structure
    while at < len(data):
        token = struct.unpack_from('>I', data, at)[0]
        at += 4
        if token == 1:
            end = data.index(b'\x00', at)
            name = data[at:end].decode('utf-8', 'replace')
            at = (end + 4) & ~3
            parent = stack[-1] if stack else None
            path = '/' if parent is None else (nodes[parent][0].rstrip('/') + '/' + name)
            nodes.append((path, {}, parent))
            stack.append(len(nodes) - 1)
        elif token == 2:
            if stack:
                stack.pop()
        elif token == 3:
            size, offset = struct.unpack_from('>II', data, at)
            at += 8
            k_end = data.index(b'\x00', strings + offset)
            key = data[strings + offset:k_end].decode('utf-8', 'replace')
            nodes[stack[-1]][1][key] = data[at:at + size]
            at = (at + size + 3) & ~3
        elif token == 4:
            continue
        elif token == 9:
            break
        else:
            raise ValueError(f'bad FDT token {token}')
    return nodes


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    nodes = _read_fdt(Path(sys.argv[1]).read_bytes())
    gic = []
    pdc = []
    for _, p, _ in nodes:
        if 'arm,gic-v3' in _strings(p.get('compatible', b'')):
            ph = _u32s(p.get('phandle', b'')) or _u32s(p.get('linux,phandle', b''))
            if ph:
                gic.append(ph[0])
        if 'qcom,pdc-ranges' in p:
            pdc.append(_u32s(p['qcom,pdc-ranges']))
    rows = {}
    for line in open(sys.argv[2]):
        tm, uplow, critical = line.split()
        rows[int(tm, 16)] = (int(uplow), int(critical))
    errors, seen, infos = [], set(), []
    if len(gic) != 1:
        errors.append(f'{len(gic)} arm,gic-v3 nodes with a phandle')
    for i, (path, props, parent) in enumerate(nodes):
        if 'qcom,tsens-v2' not in _strings(props.get('compatible', b'')):
            continue
        regs = _u32s(props.get('reg', b''))
        tm = regs[1] if len(regs) > 1 else None
        names = _strings(props.get('interrupt-names', b''))
        irqs = _u32s(props.get('interrupts', b''))
        j, ip = i, None
        while j is not None and ip is None:
            if 'interrupt-parent' in nodes[j][1]:
                vals = _u32s(nodes[j][1]['interrupt-parent'])
                if vals:
                    ip = vals[0]
            j = nodes[j][2]
        where = f'{path} (TM {tm:#x})' if tm is not None else path
        if tm not in rows:
            errors.append(f'{where}: no row in the map')
            continue
        seen.add(tm)
        if names != ['uplow', 'critical']:
            errors.append(f'{where}: interrupt-names {names}, expected uplow, critical')
        if len(irqs) != 6 or irqs[0] != 0 or irqs[3] != 0 or irqs[2] != 4 or irqs[5] != 4:
            errors.append(f'{where}: interrupts {irqs}: not two level-high GIC SPIs')
        elif (irqs[1], irqs[4]) != rows[tm]:
            errors.append(f'{where}: DT uplow/critical SPI {irqs[1]}/{irqs[4]}, map {rows[tm][0]}/{rows[tm][1]}')
        if gic and ip != gic[0]:
            errors.append(f'{where}: interrupt parent {ip}, not the GIC ({gic[0] if gic else "?"})')
        if pdc and len(irqs) == 6:
            r = pdc[0]
            for k in range(0, len(r) - 2, 3):
                pin, spi, count = r[k], r[k + 1], r[k + 2]
                if spi <= irqs[1] < spi + count:
                    infos.append(f'SPI {irqs[1]} = PDC pin {pin + irqs[1] - spi}')
    for tm in sorted(set(rows) - seen):
        errors.append(f'map row {tm:#x}: no qcom,tsens-v2 node at that TM address')
    for e in errors:
        print(f'check-tsens-irq: {e}', file=sys.stderr)
    if errors:
        sys.exit(1)
    print(f'check-tsens-irq: {len(seen)} controllers: uplow/critical SPIs, level high, GIC parent match the DT'
          + (f' ({", ".join(infos)}: the PDC passes them, not programmed here)' if infos else ''))


if __name__ == '__main__':
    main()
