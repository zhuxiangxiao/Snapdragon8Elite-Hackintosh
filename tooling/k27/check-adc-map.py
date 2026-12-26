#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check PianoThermal's board thermistor map (package/PianoThermal/AdcChannels.h, printed by its host test with --map) against the
piano DT (B6, docs/drivers/thermal.md section 12).

    check-adc-map.py PIANO.dtb MAP.txt

From the DT: the SPMI arbiter's qcom,ee; the "qcom,spmi-adc5-gen3" node's SDAMs (reg); each of its channels' reg, label,
qcom,ratiometric, qcom,pre-scaling, qcom,decimation, qcom,hw-settle-time and qcom,adc5-gen4; the thermal zone of each channel's
generic-adc-thermal consumer; the pins of the ADC node's pinctrl states (bias-high-impedance) with their PMIC's SID. All against the
map, both ways. Exit 1 on any difference (reads the binary FDT directly; nothing is written).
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
            parent = stack[-1] if stack else None
            node = {'name': name or '/', 'props': {}, 'children': [], 'parent': parent}
            if parent is not None:
                parent['children'].append(node)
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


def from_dt(path):
    root = _read_fdt(Path(path).read_bytes())
    nodes = list(_walk(root))
    by_phandle = {}
    for n in nodes:
        for pk in ('phandle', 'linux,phandle'):
            ph = _u32s(n['props'].get(pk, b''))
            if ph:
                by_phandle[ph[0]] = n
    lines = set()
    adcs = [n for n in nodes if 'qcom,spmi-adc5-gen3' in _strings(n['props'].get('compatible', b''))]
    if len(adcs) != 1:
        sys.exit(f'check-adc-map: {len(adcs)} qcom,spmi-adc5-gen3 nodes in the DT, expected 1')
    adc = adcs[0]
    arb = adc['parent']['parent']
    ee = _u32s(arb['props'].get('qcom,ee', b''))
    lines.add(f"ee {ee[0] if ee else '?'}")
    lines.add('sdam ' + ' '.join(hex(x) for x in _u32s(adc['props'].get('reg', b''))))
    adc_phandle = (_u32s(adc['props'].get('phandle', b'')) or _u32s(adc['props'].get('linux,phandle', b'')))[0]
    zone_of = {}   # channel reg -> zone name
    for n in nodes:
        if 'generic-adc-thermal' not in _strings(n['props'].get('compatible', b'')):
            continue
        io = _u32s(n['props'].get('io-channels', b''))
        ph = _u32s(n['props'].get('phandle', b'')) or _u32s(n['props'].get('linux,phandle', b''))
        if len(io) == 2 and io[0] == adc_phandle and ph:
            sensor = ph[0]
            for z in nodes:
                if _u32s(z['props'].get('thermal-sensors', b'')) == [sensor] and z['name'].endswith('-thermal'):
                    zone_of[io[1]] = z['name'][:-len('-thermal')]
    for ch in adc['children']:
        p = ch['props']
        reg = _u32s(p.get('reg', b''))[0]
        pre = _u32s(p.get('qcom,pre-scaling', b''))
        lbls = _strings(p.get('label', b''))
        lbl = lbls[0] if lbls else None
        dec = _u32s(p.get('qcom,decimation', b''))[0]
        settle = _u32s(p.get('qcom,hw-settle-time', b''))[0]
        lines.add(f"channel {hex(reg)} label {lbl} zone {zone_of.get(reg, '?')} "
                  f"gen {4 if 'qcom,adc5-gen4' in p else 3} decimation {dec} "
                  f"settle {settle} ratiometric {1 if 'qcom,ratiometric' in p else 0} "
                  f"prescale {pre[0]}/{pre[1]}" if len(pre) == 2 else f"channel {hex(reg)} prescale ?")
    for ph in _u32s(adc['props'].get('pinctrl-0', b'')):
        state = by_phandle.get(ph)
        if not state or 'bias-high-impedance' not in state['props']:
            lines.add(f'pin state {hex(ph)} not bias-high-impedance')
            continue
        pmic = state['parent']['parent']   # state -> gpio controller -> pmic@N
        sid = _u32s(pmic['props'].get('reg', b''))[0]
        for pin in _strings(state['props'].get('pins', b'')):
            lines.add(f'pin sid {sid} gpio {int(pin[4:])}')
    return lines


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    dt = from_dt(sys.argv[1])
    ours = {l.strip() for l in open(sys.argv[2]) if l.strip()}
    missing, extra = sorted(dt - ours), sorted(ours - dt)
    for l in missing:
        print(f'check-adc-map: in the DT, not in AdcChannels.h: {l}')
    for l in extra:
        print(f'check-adc-map: in AdcChannels.h, not in the DT: {l}')
    if missing or extra:
        sys.exit(1)
    print(f"check-adc-map: {sum(l.startswith('channel ') for l in ours)} channels, {sum(l.startswith('pin ') for l in ours)} "
          'thermistor pins, the arbiter EE and the SDAMs match the DT')


main()
