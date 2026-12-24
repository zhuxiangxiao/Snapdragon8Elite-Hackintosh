#!/usr/bin/env python3
"""Compile a driver as a relocatable arm64e kext object against the xnu-12377 build (same flags as the kernel's IOPlatformExpert.cpo).

    build-native-kext.py NAME SOURCE.cpp [SOURCE.cpp ...] [-I DIR ...] [--obj-link ios-obj-e]

Objects go to out/native-kexts/NAME/ (--out). The k27 KC builder (tooling/kc/build-kc-k27.sh) --native links them into the kernel collection (the driver refers to
classes of kexts of the collection, so it cannot be linked into the kernel).
"""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys

# UniXNU-piano: provenance in tooling/k27/UPSTREAM. The k27 tree (PIANO_K27_TREE, tooling/k27/k27_tree.py) is only read (the kernel
# objects' compile recipes); the objects go to this repository's out/native-kexts/NAME (--out), never into that tree.
from k27_tree import k27_tree
ROOT = k27_tree()
X = ROOT / 'out/x12377'
PIANO = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('name')
parser.add_argument('sources', nargs='+')
parser.add_argument('-I', dest='includes', action='append', default=[])
parser.add_argument('-D', dest='defines', action='append', default=[], help='NAME[=VALUE], or U:NAME to undefine')
parser.add_argument('--out', type=Path, help='output directory (default: out/native-kexts/NAME of this repository)')
parser.add_argument('--obj', default='k27-native-obj', help='kernel object tree under out/x12377/build/xnu')
parser.add_argument('--c-recipe', default='bsd/DEVELOPMENT/bsd_init.o.json',
                    help="the kernel C file whose flags the C sources take (osfmk/DEVELOPMENT/startup.o.json for osfmk's private headers)")
args = parser.parse_args()
tree = X / 'build/xnu' / args.obj / 'DEVELOPMENT_ARM64_BCM2837'
recipe_files = {'.cpp': 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json', '.c': args.c_recipe}
needed_suffixes = {'.c' if Path(s).suffix == '.c' else '.cpp' for s in args.sources}
recipes = {suffix: json.JSONDecoder().raw_decode((tree / recipe_files[suffix]).read_text())[0]   # C sources build like the kernel's C files
           for suffix in sorted(needed_suffixes)}
out = args.out or PIANO / 'out/native-kexts' / args.name
out.mkdir(parents=True, exist_ok=True)
objects = []
for source in args.sources:
    source = Path(source).resolve()
    destination = out / (source.stem + '.o')
    record = recipes['.c' if source.suffix == '.c' else '.cpp']
    command, arguments, index = [], record['arguments'], 0
    while index < len(arguments):
        value = arguments[index]
        if value == record['file']:
            command.append(str(source))
        elif value == '-o':
            command += ['-o', str(destination)]
            index += 1
        elif value in ('-MF', '-MJ', '-MT', '-MQ'):
            index += 1
        elif value == '-Xclang' and arguments[index + 1].startswith('-W'):
            index += 1
        elif value not in ('-MD', '-MMD', '-MP', '-g') and not value.startswith('-W'):
            command.append(value)
        index += 1
    for include in args.includes:
        command += ['-I', include]
    # The headers several drivers share (PianoPowerContract.h: the power contract, docs/power.md §4), after the driver's own.
    command += ['-I', str(PIANO / 'drivers/include')]
    # The kext's name, for the shared protocols that tag their holder with it (PianoSpmi.h: the SPMI lock's owner word).
    command += [f'-DPIANO_KEXT_NAME="{args.name}"']
    for define in args.defines:
        command += ['-U', define[2:]] if define.startswith('U:') else ['-D', define]
    # The fakeroot's generated headers (storage ABI, xnu, IOKit hid/net/gfx) go behind the driver's own
    # -I: available to the driver's includes that reach for them, never shadowing them.
    if (X / 'fakeroot/usr/include').is_dir():
        command += ['-idirafter', str(X / 'fakeroot/usr/include')]
    command += ['-Wall', '-Wextra', '-Werror', '-Wno-unknown-warning-option', '-Wno-unused-parameter', '-Wno-c99-designator', '-Wno-reorder-init-list',
                '-Wno-deprecated-enum-enum-conversion', '-Wno-unnecessary-virtual-specifier', '-Wno-missing-designated-field-initializers',
                '-Wno-unused-but-set-global']
    # Append to, rather than replace, any CCC_OVERRIDE_OPTIONS the caller already set (host checklists and
    # wrapper scripts pass their own suppressions; clobbering them would re-enable -Werror on those).
    override = '+-Wno-error=missing-designated-field-initializers'
    existing = os.environ.get('CCC_OVERRIDE_OPTIONS')
    env = dict(os.environ, CCC_OVERRIDE_OPTIONS=' '.join([*existing.split(), override]) if existing else override)
    # The kernel's recipe names its compiler and target (arm64e-apple-ios) but no sysroot: an SDKROOT from the caller's
    # environment (a macOS SDK) would become the sysroot and fail -Wincompatible-sysroot (host checklist run of 2026-11-13).
    env.pop('SDKROOT', None)
    result = subprocess.run(command, cwd=record['directory'], capture_output=True, text=True, env=env)
    if result.returncode:
        sys.exit(result.stdout + result.stderr)
    objects.append(str(destination))
(out / 'objects.json').write_text(json.dumps(objects, indent=1) + '\n')
print(f'{args.name}: {len(objects)} object(s) in {out}')
