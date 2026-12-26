#!/usr/bin/env python3
"""The persistent-boot install on piano, step by step (docs/persistent-boot.md; plan option A1 of the local
persistent-boot-plan.md, with the owner's 2026-11-11 06:42 rules).

  maint-session.py --list
  maint-session.py --dry-run STEP [STEP ...]          print every command; nothing is sent to the tablet, ABL or the NAS
  maint-session.py STEP [STEP ...]                    run the steps (no per-step question)
  maint-session.py [--dry-run] rollback STEP

An entry named HOLD in PIANO_PERSIST_OUT (default out/persistent) blocks real sessions containing install writes before
contacting the tablet. Read-only sessions, dry runs and rollbacks are allowed while the hold is active.

Rules every write step follows (it aborts on the first failure, before or after the write):
  1. before: every region it writes has a VERIFIED BACKUP on the NAS (step `backup`): exported from the tablet over one TCP
     connection into PIANO_BACKUP_DIR/persistent-boot-<time>/ (read from ~/.config/piano/env at run time, never printed or
     stored in a tracked file), byte count and SHA-256 equal to the tablet's own SHA-256 of the region, then read back from the
     NAS without the page cache (F_NOCACHE) and hashed again. Small regions are also kept in out/persistent/session/.
  2. the write (dd, conv=fsync), then the page cache is dropped and the region read back from the medium: its SHA-256 must be
     the image's. Any mismatch stops the session.
  3. a rollback from the verified backups: `maint-session.py rollback STEP`.
Order (sessions as in the plan; s = the maintenance RAM image, a = ABL fastboot):
  a  abl-check                                       getvar only
  s  maint-boot map backup gpt store esp check maint-exit
  a  ram-esp-test ram-v4-signed ram-precedence       fastboot boot only (RAM)
  s  maint-boot map backup boot-a [esp-final] [slot-success] check maint-exit
  a  abl-final reboot
  later, an ESP update on the installed tablet (docs/persistent-boot.md section 11):
  s  maint-boot map backup [store-backup] esp-final check maint-exit --esp E --esp-final E --new-backup
  later, the 27.3-only ESP, then linux_rootfs retired (docs/persistent-boot.md section 13; E = esp-k273-only.img):
  s  maint-boot map backup esp-final check maint-exit --esp E --esp-final E --new-backup
  s  maint-boot map rootfs-backup rootfs-clear check maint-exit --esp E
  later, a new boot_a FD with its ESP (docs/persistent-boot.md section 12; B = boot-piano-macos-persistent-vN-signed.img):
  a  ram-boot-a --boot-image B                       fastboot boot only: B boots the installed ESP (no reset: the USB console)
  s  maint-boot map backup [store-backup] boot-a esp-final check maint-exit --boot-image B --esp E --esp-final E --new-backup
The pair on the tablet stays bootable: an ESP whose ADT asks for a larger RAM window than boot_a's DarwinBoot takes never boots,
so esp-final refuses such an ESP until boot-a has written an FD that takes it, and boot-a / rollback boot-a refuse an older FD
while such an ESP is on the tablet (rollback esp-final first). Each is checked against the tablet's bytes, not the state file.
Never used: fastboot flash, erase, set_active, any oem to ABL; nothing is written to xbl, abl, tz, hyp, vbmeta, dtbo, persist or
any _b partition (boot_b is backed up only); vendor_boot_a and init_boot_a are only read and backed up. No password anywhere.
The tablet side is tooling/persist/tablet.sh (served over HTTP from the host's USB-link address, a fixed list of files, sha256
checked); commands go through tooling/native/maint-shell.py (PIANO_MAINT_HOST). State: out/persistent/session/state.json.
"""
import argparse
import errno
import fcntl
import hashlib
import http.server
import importlib.util
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import uuid
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import common  # noqa: E402
import localnet  # noqa: E402

D = common.DEVICE
# PIANO_PERSIST_OUT: the out/persistent this session's images, records, installed.json and (by default) session/ live in. Default
# this checkout's; set it to run this checkout's tooling on the install state of the checkout that installed the tablet
# (docs/persistent-boot.md section 11.5). tooling/persist/test-persist.py sets it, and PIANO_MAINT_SHELL, for its fake tablet.
OUT = Path(os.environ.get('PIANO_PERSIST_OUT', D / 'out/persistent'))
MAINT_SHELL = Path(os.environ.get('PIANO_MAINT_SHELL', D / 'tooling/native/maint-shell.py'))
JOB_POLL = float(os.environ.get('PIANO_JOB_POLL', '15'))   # s between a tablet job's status reads (a fake tablet's test: less)
TABLET_SH = D / 'tooling/persist/tablet.sh'
XNU_LOG = D / 'tooling/native/xnu-log.py'
V110 = Path(os.path.expanduser(os.environ.get('PIANO_V110', str(Path.home() / 'Downloads/XiaomiPad8Pro-Ubuntu/v1.1.0'))))   # the Ubuntu v1.1.0 release (or its few files)
MAINT_IMAGE = V110 / 'release/boot/boot-ram-maintenance.img'
MAINT_IMAGE_SHA256 = '54001a50a13fe80c3bd8e926161608b71d91e57e2d6be6b83cdc2bc62b5f6fbc'


def maint_image():
    """(path or None, the paths tried): the maintenance RAM image, the first candidate that hashes to MAINT_IMAGE_SHA256 (the pin
    makes every candidate safe): $PIANO_V110's, then each PIANO_V110 of ~/.config/piano/env (plain or `export` lines), then this
    checkout's private/v1.1.0, then the old default. 2026-11-23 18:40: a shell without PIANO_V110 looked only at the old default,
    where no file is any more, and maint-boot stopped."""
    roots = [V110]
    env = Path.home() / '.config/piano/env'
    if env.is_file():
        for line in env.read_text().splitlines():
            m = re.match(r'\s*(?:export\s+)?PIANO_V110=(.*)$', line)
            if m:
                roots.append(Path(os.path.expanduser(m.group(1).strip().strip('"').strip("'"))))
    roots += [D / 'private/v1.1.0', Path.home() / 'Downloads/XiaomiPad8Pro-Ubuntu/v1.1.0']
    tried = []
    for root in roots:
        path = root / 'release/boot/boot-ram-maintenance.img'
        if path in tried:
            continue
        tried.append(path)
        if path.is_file() and common.sha(path) == MAINT_IMAGE_SHA256:
            return path, tried
    return None, tried
PLATFORM_TOOLS = '/opt/homebrew/share/android-commandlinetools/platform-tools'
B = common.LBA
MiB = 1 << 20
LUN0_BYTES = common.LUN0_BLOCKS * B
TAIL_LBA = common.LUN0_BLOCKS - 5
UFS_LUN0_VENDOR = '860845C1-BE09-4355-8BC1-30D64FF8E63A'
RAM_PAYLOAD_VENDOR = 'A9C6827C-1BD8-410C-885A-C46500F7D836'
ABL_EXPECT = {'product': 'piano', 'is-userspace': 'no', 'unlocked': 'yes', 'current-slot': 'a',
              'slot-successful:a': 'yes', 'slot-unbootable:a': 'no',
              'battery-soc-ok': 'yes', 'partition-size:boot_a': '0x6000000'}
ABL_SHOW = ('slot-retry-count:a', 'battery-voltage')
SELECTOR_TAG = b'PIANO-SW-SEL-V1\0'
SMALL = 128 * MiB            # backups up to this size are also kept in out/persistent/session/
# A slow USB link (the big regions: rootfs-backup, rootfs-clear and its rollback): the slowest rate the time limits allow for, and how
# long a stream may stall before its piece counts as failed (then retried).
SLOW_LINK = 1 * MiB          # bytes per second over USB
SLOW_MEDIUM = 20 * MiB       # bytes per second for a hash, discard or zeroing on the tablet
STALL = 300
PIECE_TRIES = 3


def limit(nbytes, rate=SLOW_LINK, floor=1800):
    """The time limit (s) for moving NBYTES at no less than RATE, never under FLOOR."""
    return max(floor, int(nbytes / rate) + 600)


def store_window(s):
    """The 27.0.1 store's window (linux_rootfs): the --esp record's, else that store's own (12 GiB seed). A record whose store is
    elsewhere (esp_store) has none: the linux_rootfs places are then only read for information."""
    return ((s.esp or {}).get('store') or {}).get('window_blocks') or 3145825


def store_old(s):
    return common.store_first(common.ROOTFS_LAST, store_window(s))      # 68381599


def store_new(s):
    return common.store_first(common.ROOTFS_NEW_LAST, store_window(s))  # 68119455


def rel(lba):
    """An absolute LUN 0 LBA as a block of linux_rootfs (partition 35 starts at 56060928)."""
    return lba - common.ROOTFS_FIRST


class Stop(Exception):
    pass


def atomic_write_text(path, text):
    """Replace a file only after its sibling temporary file is fully written."""
    pending = None
    try:
        with tempfile.NamedTemporaryFile(mode='w', encoding='utf-8', dir=path.parent, prefix=f'.{path.name}.',
                                         suffix='.new', delete=False) as stream:
            pending = Path(stream.name)
            stream.write(text)
            stream.flush()
            os.fsync(stream.fileno())
        pending.replace(path)
    finally:
        if pending is not None:
            pending.unlink(missing_ok=True)


def esp_store(record):
    """The Data store an ESP resumes when it is not the 27.0.1 line's (unbound, at the end of linux_rootfs): the record's store
    with its partition and first LBA (tooling/k273/build-k273-esp.py: the 27.3 store, bound to that LBA). None: the legacy store,
    checked as before (store_new, the record's seed)."""
    store = (record or {}).get('store') or {}
    if store.get('partition') and store['partition'] != 'linux_rootfs' and store.get('first_lba') is not None:
        return store
    return None


def esp_root_part(record):
    """The partition an ESP's default entry mounts its root image from (native-ufs-root-part; NativeUfs's default linux_rootfs).
    The 27.3-only ESP of 2026-11-13 keeps it on linux_data with its store; the whole-disk layout (2026-11-14) on linux_rootfs, the store
    on all of linux_data (data-store-part)."""
    line = ((record or {}).get('cmdlines') or {}).get((record or {}).get('default'), '')
    return common.root_part_of(line.split())


# LUN 0 partitions by their GPT name -> the key map_nodes keeps them under (tablet.sh map reports these)
PART_KEYS = {'linux_rootfs': 'rootfs', 'linux_data': 'linux_data', 'esp': 'esp'}
ESP_BACKUP = 'linux_rootfs-tail-esp'


def _set_nocache(fd):
    """Bypass or drop OS page cache before read-back (F_NOCACHE on macOS, POSIX_FADV_DONTNEED on Linux)."""
    if (f_nocache := getattr(fcntl, 'F_NOCACHE', None)) is not None:
        fcntl.fcntl(fd, f_nocache, 1)
    elif hasattr(os, 'posix_fadvise') and hasattr(os, 'POSIX_FADV_DONTNEED'):
        try:
            os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
        except OSError:
            pass


def read_nocache(path, digest=None):
    """A file's bytes in 4 MiB chunks, read with the page cache off (F_NOCACHE): the backup as stored, not the bytes just written.
    DIGEST (a hashlib object) is fed them."""
    fd = os.open(path, os.O_RDONLY)
    try:
        _set_nocache(fd)
        while chunk := os.read(fd, 4 * MiB):
            if digest is not None:
                digest.update(chunk)
            yield chunk
    finally:
        os.close(fd)


def inflate(path, digest=None):
    """A gzip file's contents (every member), read as read_nocache reads it; DIGEST is fed the stored bytes."""
    z = zlib.decompressobj(31)
    for data in read_nocache(path, digest):
        while data:
            out = z.decompress(data, 16 * MiB)    # bounded: a chunk of zeros inflates a thousandfold
            if out:
                yield out
            if z.eof:                             # the next member starts in what is left
                data = z.unused_data
                z = zlib.decompressobj(31)
            else:
                data = z.unconsumed_tail
    out = z.flush()
    if out:
        yield out


class Session:
    def __init__(self, a):
        self.a, self.execute = a, not a.dry_run
        self.dir = a.session
        self.dir.mkdir(parents=True, exist_ok=True)
        self.state_path = self.dir / 'state.json'
        self.state = json.loads(self.state_path.read_text()) if self.state_path.is_file() else {}
        self.env = self.piano_env()
        self.serial = self.env.get('PIANO_SERIAL', '<PIANO_SERIAL>')
        self.http, self.files, self.dry_failures, self.slices = None, {}, [], {}
        if a.new_backup and self.execute:
            self.state.pop('backup_name', None)
            self.state.pop('backups', None)
        os.environ['PATH'] = PLATFORM_TOOLS + os.pathsep + os.environ['PATH']
        self.gpt = json.loads((OUT / 'gpt.json').read_text()) if (OUT / 'gpt.json').is_file() else None
        self.boot = self.boot_records()
        # What a dry run's earlier steps would have written (boot_a, ESP sha256), for the later steps' pair checks.
        self.sim, self.windows = {}, {}
        self.esp = self.esp_record(a.esp)
        self.nodes = self.state.get('nodes', {'lun0': 'sda', 'rootfs': 'sda35', 'esp': 'sda37', 'boot_a': '<boot_a>',
                                              'boot_b': '<boot_b>', 'vendor_boot_a': '<vendor_boot_a>', 'init_boot_a': '<init_boot_a>'})
        self.sizes = self.state.get('sizes', {'boot_a': common.BOOT_PARTITION_BYTES, 'boot_b': common.BOOT_PARTITION_BYTES,
                                              'vendor_boot_a': common.BOOT_PARTITION_BYTES, 'init_boot_a': 8 * MiB})
        # LUN 0 partitions' first LBAs (4096-byte blocks) as the map found them; the GPT's of today until a map ran
        self.starts = self.state.get('starts', {'rootfs': common.ROOTFS_FIRST, 'linux_data': common.DATA_FIRST, 'esp': common.ESP_FIRST})

    # -- bookkeeping ---------------------------------------------------------------------------------------------------
    @staticmethod
    def piano_env():
        env = {}
        path = Path.home() / '.config/piano/env'
        if path.is_file():
            for line in path.read_text().splitlines():
                if '=' in line and not line.lstrip().startswith('#'):
                    k, v = line.split('=', 1)
                    env[k.strip()] = v.strip().strip('"')
        env.update({k: v for k, v in os.environ.items() if k.startswith('PIANO_')})
        return env

    @staticmethod
    def boot_records():
        """The signed boot_a images of boot.json (series 4) and every boot-v*.json (build-boot.py --series N), each with its record's
        name and its FD's DarwinBoot window bound (common.boot_fd_bound)."""
        signed, unsigned = {}, {}
        for path in [OUT / 'boot.json', *sorted(OUT.glob('boot-v*.json'))]:
            if path.is_file():
                record = json.loads(path.read_text())
                bound = common.boot_fd_bound(record)
                for name, entry in (record.get('signed') or {}).items():
                    signed[name] = {**entry, 'record': path.name, 'fd_bound': bound}
                for name in record.get('images') or {}:
                    unsigned[name] = {'record': path.name, 'fd_bound': bound}
        return {'signed': signed, 'unsigned': unsigned}

    def boot_identity(self, sha):
        """(name, DarwinBoot window bound) of the boot_a contents with this sha256; the bound is None for Ubuntu's boot_a (no UEFI: no
        ESP is booted) and for unknown contents. 'planned:NAME' is a dry run's boot-a of an image not signed yet."""
        if sha == common.BOOT_A_SHA256:
            return 'Ubuntu\'s boot_a (13-boot_a)', None
        if sha == common.ANDROID_BOOT_A_SHA256:
            return 'stock Android\'s boot (android-set)', None
        if sha and sha.startswith('planned:'):
            name = sha.removeprefix('planned:')
            entry = self.boot['unsigned'].get(name.replace('-signed.img', '.img')) or {}
            return f'{name} (not signed yet)', entry.get('fd_bound')
        for name, entry in self.boot['signed'].items():
            if entry.get('sha256') == sha:
                return name, entry['fd_bound']
        return 'unknown contents', None

    def esp_by_sha(self, sha):
        """The build record (out/persistent/*.json) of the ESP image with this sha256, else None (installed.json is no record)."""
        for path in sorted(OUT.glob('*.json')):
            if path.name == 'installed.json':
                continue
            try:
                record = json.loads(path.read_text())
            except ValueError:
                continue
            if isinstance(record, dict) and record.get('sha256') == sha and record.get('image'):
                return record
        return None

    def esp_window(self, record):
        """XNU's RAM window the ESP's ADT asks for (bytes; None: no ADT, DarwinBoot's 256 MiB): the record's ram_window, else its ADT
        input while that file has the recorded sha256, else the ADT read out of the image itself."""
        if not record:
            return None
        if record.get('ram_window'):
            return int(record['ram_window'])
        key = record.get('sha256')
        if key not in self.windows:
            window = None
            adt = (record.get('inputs') or {}).get('adt') or {}
            if adt.get('path') and Path(adt['path']).is_file() and common.sha(adt['path']) == adt.get('sha256'):
                window = common.adt_ram_window(adt['path'])
            elif (OUT / record['image']).is_file():
                try:
                    files = common.fat32_read(OUT / record['image'])['files']
                    config = common.toml_loads(files['EFI/UniXNU/unixnu.toml'].decode())
                    default = config['boot']['default']
                    for entry in config.get('entry', []):
                        if entry.get('id') == default and entry.get('type') == 'xnu':
                            data = files.get(f'EFI/UniXNU/{entry["path"]}.adt')
                            window = common.adt_ram_window(data) if data else None
                            break
                except (ValueError, IndexError, KeyError, struct.error):
                    window = None   # not a FAT image (the tests' stand-ins): no payload, no window
            self.windows[key] = window
        return self.windows[key]

    def tablet_boot_a(self):
        """boot_a's sha256 on the tablet: read from the medium (a real run), what this dry run's steps would have written, else the
        state's."""
        if self.execute:
            return self.region_sha(self.nodes['boot_a'], 0, self.sizes['boot_a'] // MiB, MiB, name='sha-boot_a')
        return self.sim.get('boot_a') or self.state.get('boot_a_written') or self.state.get('boot_a_sha256')

    def tablet_esp(self):
        """The ESP region's sha256 on the tablet (as tablet_boot_a)."""
        if self.execute:
            return self.region_sha(self.nodes['lun0'], common.ESP_FIRST * B // MiB, 1024, MiB, name='esp-region-now')
        return self.sim.get('esp') or self.esp_state()[1] or self.ledger_esp()[1]

    def pair(self, boot_sha, esp_record, what):
        """The rule: an ESP whose ADT asks for more than boot_a's DarwinBoot takes never boots (DarwinBoot refuses the ADT)."""
        window = self.esp_window(esp_record)
        name, bound = self.boot_identity(boot_sha)
        if not window or window <= common.OLD_DARWINBOOT_WINDOW_MAX or boot_sha == common.BOOT_A_SHA256:
            self.log(f'  info  {what}: boot_a {name}, ESP {esp_record["image"] if esp_record else "-"} '
                     f'(RAM window {window >> 20 if window else "-"} MiB): every DarwinBoot takes it')
            return
        self.need(bound is not None and bound >= window,
                  f'{what}: boot_a {name} ({boot_sha and boot_sha[:16]}) takes the RAM window of ESP {esp_record["image"]} '
                  f'({window >> 20} MiB): its DarwinBoot\'s bound is {bound >> 20 if bound else "unknown"} MiB' +
                  ('' if bound and bound >= window else ' -> that pair never boots: boot_a first (boot-a with an FD that takes it) '
                   'before esp-final, and rollback esp-final before rollback boot-a'))

    def esp_record(self, name):
        path = OUT / (name.removesuffix('.img') + '.json')
        return json.loads(path.read_text()) if path.is_file() else None

    @staticmethod
    def ledger_esp():
        """(image, sha256) of OUT/installed.json, the ESP the last install wrote; else (None, None)."""
        try:
            record = json.loads((OUT / 'installed.json').read_text())
            return record.get('image'), record.get('sha256')
        except (OSError, ValueError, AttributeError):
            return None, None

    def esp_state(self):
        """(image, sha256) of the ESP this install's session state wrote, while it is current: written under this backup set
        (esp_set = backup_name), or an untagged entry of an older tool that installed.json names too. Else (None, None): a value an
        older session left is never used (2026-11-23 18:56: an old v9 esp_written failed check over the installed v13.1y8 ESP)."""
        st = self.state
        name, sha = st.get('esp_written'), st.get('esp_sha256')
        if not (name or sha):
            return None, None
        if st.get('esp_set'):
            return (name, sha) if st['esp_set'] == st.get('backup_name') else (None, None)
        return (name, sha) if sha and sha == self.ledger_esp()[1] else (None, None)

    def save_esp(self, name, sha):
        """Record the ESP this step put on the tablet (None: the region as it was before this install), tagged with the backup set."""
        self.save(esp_written=name, esp_sha256=sha, esp_set=self.state.get('backup_name'))

    def esp_expected(self):
        """What check expects the ESP region to hold: (sha256, what, ledger) with ledger = installed.json's (image, sha256) when it
        must name the same ESP (nothing written in this backup set), else None. The ESP this install wrote (esp_state); else the
        region as this backup set read it before any write (linux_rootfs-tail-esp); else installed.json's; else (None, None, None)."""
        name, sha = self.esp_state()
        if sha:
            return sha, name or 'the image written', None
        ledger = self.ledger_esp()
        entry = (self.state.get('backups') or {}).get('linux_rootfs-tail-esp') or {}
        if entry.get('verified') and entry.get('sha256'):
            record = self.esp_by_sha(entry['sha256'])
            return entry['sha256'], f'{record["image"] if record else "the region"} as this backup set read it', ledger if ledger[1] else None
        if ledger[1]:
            return ledger[1], f'{ledger[0]} (installed.json)', None
        return None, None, None

    def save(self, **values):
        state = dict(self.state, **values)
        atomic_write_text(self.state_path, json.dumps(state, indent=2) + '\n')
        self.state.update(values)

    def log(self, text):
        print(text, flush=True)
        with open(self.dir / 'session.log', 'a') as f:
            f.write(time.strftime('%H:%M:%S ') + text + '\n')

    def need(self, condition, what):
        """A check: logged; in a real run a failure stops the session. None = only shown (dry run); a host-side check that
        fails in a dry run is counted and reported at the end instead of stopping."""
        if condition is None:
            self.log(f'  check {what}')
            return
        self.log(('  ok    ' if condition else '  FAIL  ') + what)
        if not condition:
            if self.execute:
                raise Stop(what)
            self.dry_failures.append(what)

    def write(self, what):
        self.log(f'  WRITE {what}')
        return self.execute

    # -- the NAS --------------------------------------------------------------------------------------------------------
    def nas(self):
        """The backup directory of this install on the NAS: PIANO_BACKUP_DIR (runtime only) / persistent-boot-<time>."""
        prefix = f'persistent-boot-{time.strftime("%Y%m%d-%H%M%S")}'
        base = self.backup_root()
        if base is None:
            return None, self.state.get('backup_name', prefix)
        name = self.state.get('backup_name')
        if name is None:
            folder = Path(tempfile.mkdtemp(prefix=prefix + '-', dir=base))
            self.save(backup_name=folder.name, backups={})
            return folder, folder.name
        if not isinstance(name, str) or name in ('', '.', '..') or Path(name).name != name:
            raise Stop('invalid NAS backup set name')
        self.need((base / name).is_dir(), 'the recorded NAS backup set still exists')
        return base / name, name

    def written_by_install(self, key):
        """Whether this install has written region KEY since its backup (then a different SHA-256 now is expected)."""
        st = self.state
        return {'lun0-gpt-primary': st.get('gpt_state') == 'new', 'lun0-gpt-backup': st.get('gpt_state') == 'new',
                'linux_rootfs-tail-esp': bool(self.esp_state()[0]), 'boot_a': bool(st.get('boot_a_written')),
                # the store region changes with the move and whenever macOS runs from the ESP (data-persist=2)
                'linux_rootfs-store': st.get('gpt_state') == 'new', 'linux_rootfs-store-header': st.get('gpt_state') == 'new',
                'lun4-gpt-primary': bool(st.get('slot_success_written')),
                'lun4-gpt-backup': bool(st.get('slot_success_written'))}.get(key, False)

    def require_backup(self, key, sha=None):
        entry = self.state.get('backups', {}).get(key)
        if not self.execute:
            self.log(f'  check verified NAS backup of {key} exists (step backup)')
            return entry
        if not entry or entry.get('verified') is not True or (sha is not None and entry.get('sha256') != sha):
            raise Stop(f'no verified NAS backup of {key}{" with sha256 " + sha[:16] if sha else ""}: run step backup first')
        name, file, digest = self.state.get('backup_name'), entry.get('file'), entry.get('sha256')
        if not all(isinstance(n, str) and n not in ('', '.', '..') and Path(n).name == n for n in (name, file)):
            raise Stop(f'invalid NAS backup location for {key}')
        if not isinstance(digest, str) or not re.fullmatch(r'[0-9a-f]{64}', digest):
            raise Stop(f'invalid NAS backup hash for {key}')
        path = self.backup_root() / name / file
        if key in (ESP_BACKUP, 'boot_a'):
            size = common.BOOT_PARTITION_BYTES if key == 'boot_a' else common.ESP_BLOCKS * B
            self.need(entry.get('bytes') == size, f'{key} backup covers the entire region')
            if key == 'boot_a':
                skip, count, bs = (entry.get(field) for field in ('skip', 'count', 'bs'))
                self.need(type(skip) is int and skip == 0 and type(count) is int and type(bs) is int and
                          count > 0 and bs > 0 and count * bs == size, 'boot_a backup covers the partition from offset zero')
            try:
                manifest = json.loads(path.with_name('manifest.json').read_text())
                checksums = path.with_name('SHA256SUMS').read_text()
                matches = [line for line in checksums.splitlines() if line[66:] == file]
                complete = checksums.endswith('\n') and manifest['backups'][key] == entry and matches == [f'{digest}  {file}']
            except (OSError, ValueError, KeyError, TypeError):
                complete = False
            label = 'ESP' if key == ESP_BACKUP else key
            self.need(complete, f'{label} backup manifest.json and SHA256SUMS match the verified receipt')
        try:
            valid = path.is_file() and path.stat().st_size == entry.get('bytes') and self.sha_nocache(path) == digest
        except OSError as exc:
            raise Stop(f'cannot read the verified NAS backup of {key}') from exc
        self.need(valid, f'NAS backup of {key}: {file} still matches the verified size and SHA-256 {digest[:16]}')
        return entry

    # -- tablet --------------------------------------------------------------------------------------------------------
    def shell(self, command, timeout=120):
        """One line in the maintenance image's root shell (maint-shell.py); returns its output."""
        self.log(f'  tablet# {command}')
        if not self.execute:
            return None
        r = subprocess.run(['python3', str(MAINT_SHELL), command, str(timeout)], capture_output=True, text=True, timeout=timeout + 30)
        out = r.stdout.replace('\r', '')
        for line in out.strip().splitlines()[-40:]:
            self.log('        | ' + line)
        if r.returncode:
            raise Stop(f'tablet command failed ({r.returncode}): {command}')
        return out

    def t(self, *argv, timeout=120):
        """tablet.sh SUBCOMMAND ARGS; returns its key=value lines as a dict (None in a dry run)."""
        out = self.shell('sh /run/pp/tablet.sh ' + ' '.join(str(x) for x in argv), timeout)
        if out is None:
            return None
        values = dict(line.split('=', 1) for line in out.splitlines() if re.match(r'^[a-z0-9_]+=', line))
        if 'error' in values:
            raise Stop(f'tablet: {values["error"]}')
        return values

    def job(self, name, *argv, timeout=3600, every=None):
        """A long tablet.sh subcommand, detached on the tablet (survives the telnet line), polled until it ends."""
        self.t('job', name, *argv)
        if not self.execute:
            return None
        every = every or JOB_POLL
        t0 = time.time()
        while time.time() - t0 < timeout:
            time.sleep(every)
            r = self.t('job-status', name)
            if 'rc' in r:
                if r['rc'] != '0':
                    raise Stop(f'tablet job {name} ended with {r["rc"]}')
                self.log(f'        {name}: {int(time.time() - t0)} s')
                return r
            if int(time.time() - t0) % 300 < every:
                self.shell('piano-maint keepalive')
        raise Stop(f'tablet job {name} still running after {timeout} s')

    def region_sha(self, dev, skip, count, bs=B, name='hash'):
        """SHA-256 of a region read from the medium (tablet.sh hash drops the page cache first)."""
        big = count * bs > 256 * MiB
        r = self.job(name, 'hash', dev, skip, count, bs, timeout=7200) if big else self.t('hash', dev, skip, count, bs)
        return r and r['sha256']

    # -- host services -------------------------------------------------------------------------------------------------
    def host_ip(self):
        tablet = self.env.get('PIANO_MAINT_HOST')
        if not tablet:
            raise Stop('PIANO_MAINT_HOST is not set (environment or ~/.config/piano/env)')
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            s.connect((tablet, 9))
            ip = s.getsockname()[0]
        except OSError:
            if self.execute:
                raise Stop('no route to PIANO_MAINT_HOST (is the USB NCM link up?)')
            ip = '<host-ip>'        # dry run without the link
        finally:
            s.close()
        return ip

    def serve(self, files):
        """HTTP for the tablet's wget: only the named files, on the host's USB-link address. A value ('gzip', PATH, BYTES) serves
        PATH inflated (BYTES long): a piece of rootfs-backup."""
        self.files.update({name: (path if isinstance(path, tuple) else Path(path)) for name, path in files.items()})
        for name, path in files.items():
            self.log(f'  host  serves {name} ({Path(path[1]).name + ", inflated" if isinstance(path, tuple) else Path(path).name})')
        if not self.execute or self.http:
            return
        session = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                name = self.path.lstrip('/')
                base, _, k = name.rpartition('@')
                if base in session.slices and k.isdigit():   # NAME@K: the K-th byte range of a file (restore-list)
                    src, ranges = session.slices[base]
                    if int(k) >= len(ranges):
                        self.send_error(404)
                        return
                    at, left = ranges[int(k)]
                    self.send_response(200)
                    self.send_header('Content-Length', str(left))
                    self.end_headers()
                    with open(src, 'rb') as f:
                        f.seek(at)
                        while left:
                            chunk = f.read(min(MiB, left))
                            self.wfile.write(chunk)
                            left -= len(chunk)
                    return
                path = session.files.get(name)
                gz = isinstance(path, tuple)
                if not path or not (path[1] if gz else path).is_file():
                    self.send_error(404)
                    return
                self.send_response(200)
                self.send_header('Content-Length', str(path[2] if gz else path.stat().st_size))
                self.end_headers()
                if gz:
                    for chunk in inflate(path[1]):
                        self.wfile.write(chunk)
                    return
                with open(path, 'rb') as f:
                    while chunk := f.read(MiB):
                        self.wfile.write(chunk)

            def log_message(self, *args):
                pass

        self.http = http.server.ThreadingHTTPServer((self.host_ip(), self.a.http_port), Handler)
        threading.Thread(target=self.http.serve_forever, daemon=True).start()

    def serve_slices(self, name, path, ranges):
        """HTTP NAME@K: bytes RANGES[K] = (offset, length) of PATH (tablet.sh restore-list)."""
        self.slices[name] = (Path(path), list(ranges))
        self.log(f'  host  serves {name}@0..{len(ranges) - 1} ({Path(path).name}, {len(ranges)} ranges)')
        self.serve({})

    def fetch(self, name, path, digest):
        """The tablet downloads a host file to /run/pp/NAME and checks its SHA-256."""
        self.serve({name: path})
        return self.t('fetch', name, digest, self.a.http_port, timeout=900)

    def receive(self, dev, skip, count, bs, dests, send=None):
        """The tablet streams a region to the host over one TCP connection; written to every path in DESTS. Returns
        (bytes, sha256) of what arrived. SEND: another tablet.sh command that streams COUNT * BS bytes to the port (send-list)."""
        total = count * bs
        server = socket.create_server((self.host_ip(), self.a.nc_port))
        server.settimeout(120)
        got = {}

        def run():
            conn, files = None, []
            try:
                conn, _ = server.accept()
                h, n = hashlib.sha256(), 0
                files = [open(p, 'wb') for p in dests]
                while n < total:
                    chunk = conn.recv(min(MiB, total - n))
                    if not chunk:
                        break
                    for f in files:
                        f.write(chunk)
                    h.update(chunk)
                    n += len(chunk)
                for f in files:
                    f.flush()
                    os.fsync(f.fileno())
                got.update(bytes=n, sha256=h.hexdigest())
            except OSError as e:          # the NAS or the link failed: close, so the tablet's nc ends too
                got.update(error=str(e).replace(str(Path(dests[0]).parent.parent), '$PIANO_BACKUP_DIR'))
            finally:
                for f in files:
                    f.close()
                if conn:
                    conn.close()

        thread = threading.Thread(target=run, daemon=True)
        thread.start()
        argv = send or ('send', dev, skip, count, bs, self.a.nc_port)
        if total > 256 * MiB:
            self.job(f'send-{skip}', *argv, timeout=4 * 3600)
        else:
            self.t(*argv, timeout=600)
        thread.join(4 * 3600)
        server.close()
        if 'error' in got:
            raise Stop(f'export of /dev/{dev} failed on the host: {got["error"]}')
        return got.get('bytes'), got.get('sha256')

    @staticmethod
    def sha_nocache(path):
        """SHA-256 of a file read with the page cache off (F_NOCACHE): the NAS copy as stored, not the bytes just sent."""
        h = hashlib.sha256()
        fd = os.open(path, os.O_RDONLY)
        try:
            _set_nocache(fd)
            while chunk := os.read(fd, 4 * MiB):
                h.update(chunk)
        finally:
            os.close(fd)
        return h.hexdigest()

    def receive_piece(self, dev, skip, count, bs, dest, compress, name):
        """One piece of a big region, streamed by the tablet over one TCP connection (a detached job: survives the telnet line) into
        DEST, gzip-compressed on the host when COMPRESS. The sha256 is of the raw bytes as they arrive, before compression; a stall of
        STALL s ends the piece. Returns (raw bytes, raw sha256, stored sha256, stored bytes); (None, ...) in a dry run."""
        total = count * bs
        if not self.execute:
            self.t('job', name, 'send', dev, skip, count, bs, self.a.nc_port)
            return None, None, None, None
        server = socket.create_server((self.host_ip(), self.a.nc_port))
        server.settimeout(120)
        got, held = {}, {}

        def run():
            conn, f = None, None
            try:
                conn, _ = server.accept()
                held['conn'] = conn
                conn.settimeout(STALL)
                raw, stored, n, kept = hashlib.sha256(), hashlib.sha256(), 0, 0
                z = zlib.compressobj(1, zlib.DEFLATED, 31) if compress == 'gzip' else None
                f = open(dest, 'wb')
                while n < total:
                    chunk = conn.recv(min(MiB, total - n))
                    if not chunk:
                        break
                    raw.update(chunk)
                    n += len(chunk)
                    out = z.compress(chunk) if z else chunk
                    if out:
                        f.write(out)
                        stored.update(out)
                        kept += len(out)
                if z:
                    out = z.flush()
                    f.write(out)
                    stored.update(out)
                    kept += len(out)
                f.flush()
                os.fsync(f.fileno())
                got.update(bytes=n, sha256=raw.hexdigest(), stored_sha256=stored.hexdigest(), stored_bytes=kept)
            except OSError as e:          # the backup disk or the link failed: close, so the tablet's nc ends too
                got.update(error=str(e).replace(str(Path(dest).parents[2]), '$PIANO_BACKUP_DIR'))   # DIR/<set>/linux_rootfs/piece
            finally:
                if f:
                    f.close()
                if conn:
                    conn.close()

        thread = threading.Thread(target=run, daemon=True)
        thread.start()
        try:
            if total > 256 * MiB:
                self.job(name, 'send', dev, skip, count, bs, self.a.nc_port, timeout=limit(total))
            else:
                self.t('send', dev, skip, count, bs, self.a.nc_port, timeout=limit(total, floor=600))
            thread.join(STALL + 60)
        finally:
            if thread.is_alive() and held.get('conn'):
                held['conn'].shutdown(socket.SHUT_RDWR)   # the tablet's side ended or failed: do not wait out the stall
                thread.join(30)
            server.close()
        if 'error' in got or 'bytes' not in got:
            raise Stop(f'piece {name} of /dev/{dev} did not arrive: {got.get("error", "the stream ended early")}')
        return got['bytes'], got['sha256'], got['stored_sha256'], got['stored_bytes']

    @staticmethod
    def read_back(path, compress, whole=None):
        """A stored piece read without the page cache (F_NOCACHE): (raw sha256, raw bytes, stored sha256). Inflated when gzip; WHOLE
        (a hashlib object) is fed the raw bytes too."""
        raw, stored, n = hashlib.sha256(), hashlib.sha256(), 0
        for chunk in inflate(path, stored) if compress == 'gzip' else read_nocache(path, stored):
            raw.update(chunk)
            n += len(chunk)
            if whole is not None:
                whole.update(chunk)
        return raw.hexdigest(), n, stored.hexdigest()

    def backup_root(self):
        """PIANO_BACKUP_DIR (the external SSD), a writable directory; None in a dry run."""
        raw = self.env.get('PIANO_BACKUP_DIR')
        if not self.execute:
            return None
        if not raw:
            raise Stop('PIANO_BACKUP_DIR is not set (~/.config/piano/env); the backup comes before any write')
        base = Path(os.path.expanduser(os.path.expandvars(raw)))
        if not base.is_dir() or not os.access(base, os.W_OK):
            raise Stop('PIANO_BACKUP_DIR is not a writable directory (is the backup disk mounted?)')
        return base

    def write_manifest(self, nas, backups):
        """SHA256SUMS (sha256sum -c: each stored file; a piecewise backup's pieces as stored) and manifest.json of a backup set."""
        lines = []
        for e in backups.values():
            if e.get('pieces'):
                lines += [f'{q["stored_sha256"]}  {q["file"]}\n' for q in e['pieces']]
            else:
                lines.append(f'{e["sha256"]}  {e["file"]}\n')
        manifest = {'device': 'piano (Xiaomi Pad 8 Pro), UFS', 'backups': backups}
        atomic_write_text(nas / 'SHA256SUMS', ''.join(lines))
        atomic_write_text(nas / 'manifest.json', json.dumps(manifest, indent=2) + '\n')

    def backup(self, key, dev, skip, count, bs, what):
        """A verified NAS backup of one region (see the module doc, rule 1). Skipped when an identical verified one exists."""
        total = count * bs
        nas, name = self.nas()
        self.log(f'  backup {key}: {what}, /dev/{dev} blocks {skip}+{count} of {bs} bytes ({total} bytes) -> NAS {name}/{key}.img')
        want = self.region_sha(dev, skip, count, bs, name=f'sha-{key}')
        if not self.execute:
            self.t('send', dev, skip, count, bs, self.a.nc_port)
            self.log(f'  check received bytes and sha256 = the tablet\'s; NAS copy re-read without cache = the same')
            return None
        entry = self.state.get('backups', {}).get(key)
        if entry and entry.get('verified'):
            if entry['sha256'] == want:
                self.require_backup(key, want)
                return want
            if self.written_by_install(key):
                self.require_backup(key)
                self.log(f'  info  {key} was written by this install since its backup; the verified backup of before '
                         f'({entry["sha256"][:16]}) stays the rollback source')
                return entry['sha256']
            raise Stop(f'{key} changed since its verified backup ({entry["sha256"][:16]} -> {want[:16]}) and this install did not '
                       f'write it: find out why; --new-backup starts a new backup set')
        dests = [nas / f'{key}.img'] + ([self.dir / f'{key}.img'] if total <= SMALL else [])
        n, sha = self.receive(dev, skip, count, bs, dests)
        self.need(n == total and sha == want, f'{key}: received {n} bytes, sha256 {sha} = the tablet\'s {want}')
        again = self.sha_nocache(nas / f'{key}.img')
        self.need(again == want, f'{key}: NAS copy read back without cache: {again}')
        if total <= SMALL:
            self.need(self.sha_nocache(self.dir / f'{key}.img') == want, f'{key}: local copy session/{key}.img')
        entry = {'file': f'{key}.img', 'sha256': want, 'bytes': total, 'dev': dev, 'skip': skip, 'count': count, 'bs': bs,
                 'what': what, 'verified': True, 'time': time.strftime('%Y-%m-%d %H:%M:%S'), 'local': total <= SMALL}
        backups = dict(self.state.get('backups', {}), **{key: entry})
        self.write_manifest(nas, backups)
        self.save(backups=backups)
        return want

    def restore(self, key, dev, seek, bs):
        """Write a verified backup back (streamed from the NAS, or the local copy), then read it back."""
        entry = self.require_backup(key)
        nas, _ = self.nas()
        source = (self.dir / entry['file']) if self.execute and entry.get('local') else (nas / entry['file'] if nas else None)
        if self.execute:
            skip, count, saved_bs = (entry.get(field) for field in ('skip', 'count', 'bs'))
            self.need(all(type(x) is int for x in (skip, count, saved_bs, seek, bs)) and
                      skip >= 0 and count > 0 and saved_bs > 0 and seek >= 0 and bs > 0 and
                      skip * saved_bs == seek * bs and entry['bytes'] == count * saved_bs and entry['bytes'] % bs == 0,
                      f'{key}: restore region matches the verified backup geometry')
            if entry.get('local'):
                self.need(self.sha_nocache(source) == entry['sha256'], f'{key}: the local copy still hashes to {entry["sha256"][:16]}')
        self.serve({f'{key}.img': source or Path(f'{key}.img')})
        if self.write(f'backup {key} -> /dev/{dev} at block {seek} of {bs} bytes'):
            self.job(f'restore-{key}', 'restore', f'{key}.img', dev, seek, bs, self.a.http_port, timeout=4 * 3600)
        count = (entry or {}).get('bytes', 0) // bs if entry else 0
        got = self.region_sha(dev, seek, count, bs, name=f'check-{key}')
        self.need(got == entry['sha256'] if self.execute else None, f'{key} restored: read back {got}')

    # -- fastboot (ABL: getvar, boot and reboot only; oem only to our own UEFI) -----------------------------------------
    def fastboot(self, *argv, serial=None, timeout=120, check=True):
        if argv[0] not in ('getvar', 'boot', 'reboot', 'oem', 'get_staged'):
            raise Stop(f'fastboot {argv[0]} is not used by this script')
        if argv[0] in ('oem', 'get_staged') and serial != 'piano-uefi':
            raise Stop('oem goes only to our own UEFI (piano-uefi), never to ABL')
        command = ['fastboot', '-s', serial or self.serial, *argv]
        self.log('  host$ ' + ' '.join(command))
        if not self.execute:
            return ''
        r = subprocess.run(command, capture_output=True, text=True, timeout=timeout, cwd=self.dir)
        out = (r.stdout + r.stderr).strip()
        if check and r.returncode:
            raise Stop(f'{" ".join(command)}: {out}')
        return out

    def devices(self):
        r = subprocess.run(['fastboot', 'devices'], capture_output=True, text=True, timeout=20)
        return {line.split()[0] for line in r.stdout.splitlines() if line.strip()}

    def wait(self, what, present, seconds):
        self.log(f'  host  wait up to {seconds} s for {what} {"to appear" if present else "to go"} (fastboot devices)')
        if not self.execute:
            return True
        t0 = time.time()
        while time.time() - t0 < seconds:
            if (what in self.devices()) == present:
                return True
            time.sleep(0.5)
        return False

    def wait_shell(self, seconds=180):
        host = self.env.get('PIANO_MAINT_HOST', '<PIANO_MAINT_HOST>')
        self.log(f'  host  wait up to {seconds} s for the maintenance shell (PIANO_MAINT_HOST port 2323)')
        if not self.execute:
            return
        t0, checked = time.time(), False
        while time.time() - t0 < seconds:
            try:
                socket.create_connection((host, 2323), timeout=3).close()
                return
            except OSError as e:
                # LT-D6: errno 65 from python while nc reaches the port is macOS Local Network privacy, not the link: stop now
                if not checked and e.errno == errno.EHOSTUNREACH:
                    checked = True
                    why = localnet.classify_connect_error(host, 2323, e)
                    if why:
                        raise Stop(why)
                time.sleep(2)
        raise Stop('no maintenance shell (USB NCM link up? if nc reaches PIANO_MAINT_HOST port 2323, this shell lacks the macOS '
                   'Local Network grant: run it via open -a Terminal)')

    def esp_reset_after(self):
        """The reset time of the default entry of the ESP on the tablet (the one written, else --esp). An ESP whose default does not
        reset (default macos) never comes back to ABL fastboot by itself, so the RAM tests refuse it."""
        name = self.esp_state()[0] or self.a.esp
        rec = self.esp_record(name) or {}
        m = re.search(r'piano-reset-after=(\d+)', rec.get('cmdlines', {}).get(rec.get('default', ''), ''))
        if not m:
            raise Stop(f'the ESP on the tablet ({name}, default {rec.get("default")}) does not reset into ABL fastboot, so this RAM test '
                       f'would not come back: write the -diag ESP for session 2 (step esp --esp esp-<profile>-diag.img), the -macos one '
                       f'in session 3 (esp-final)')
        return int(m.group(1))


# ------------------------------------------------------------------------------------------------------------------------
# Steps

STEPS, ROLLBACKS = {}, {}


def step(name, kind, writes=None):
    def wrap(f):
        STEPS[name] = {'run': f, 'kind': kind, 'writes': writes, 'doc': (f.__doc__ or '').strip()}
        return f
    return wrap


def rollback(name):
    def wrap(f):
        ROLLBACKS[name] = {'run': f, 'doc': (f.__doc__ or '').strip()}
        return f
    return wrap


def map_nodes(s):
    r = s.t('map')
    if not r:
        return None
    nodes, sizes, starts = {'lun0': r['lun0']}, {}, {}
    for key, name in (('rootfs', 'linux_rootfs'), ('linux_data', 'linux_data'), ('esp', 'esp'), ('boot_a', 'boot_a'), ('boot_b', 'boot_b'),
                      ('vendor_boot_a', 'vendor_boot_a'), ('init_boot_a', 'init_boot_a')):
        fields = r.get(name, 'none').split()
        nodes[key] = fields[0] if fields != ['none'] else None
        if len(fields) == 3:
            sizes[key] = int(fields[2]) * 512
            if name in PART_KEYS:          # LUN 0's: the first LBA in 4096-byte blocks
                starts[key] = int(fields[1]) * 512 // B
    s.nodes, s.sizes, s.starts = nodes, sizes, starts
    s.save(nodes=nodes, sizes=sizes, starts=starts, map=r)
    return r


def part_geometry(s, name):
    """(node, first LBA, blocks) of LUN 0 partition NAME (4096-byte blocks) as the last map found it."""
    key = PART_KEYS.get(name)
    if not key:
        raise Stop(f'partition {name}: not one that tablet.sh map reports ({", ".join(PART_KEYS)})')
    return s.nodes.get(key), s.starts.get(key), (s.sizes.get(key) or 0) // B


def esp_write_target(s, *, allow_missing=False):
    """Check the live LUN and ESP targets before an ESP update or restore."""
    mapped = map_nodes(s)
    if not s.execute:
        return s.nodes['lun0'], s.nodes.get('esp') or 'sda37'
    lun = (mapped or {}).get('lun0', '')
    s.need(re.fullmatch(r'sd[a-z]+', lun) and mapped.get('lun0_block_size') == str(B)
           and mapped.get('lun0_bytes') == str(LUN0_BYTES) and mapped.get('mounted') == '0',
           'ESP write target requires the expected unmounted LUN 0')
    esp = f'{lun}{common.ESP_INDEX + 1}'
    geometry = f'{esp} {common.ESP_FIRST * (B // 512)} {common.ESP_BLOCKS * (B // 512)}'
    s.need(mapped.get('esp') == geometry or (allow_missing and mapped.get('esp') == 'none'),
           'ESP write target is not the expected ESP partition on LUN 0')
    return lun, esp


def bound_store(s, record):
    """The store an ESP of a bound-store record (esp_store) resumes, read from the tablet: the window inside its partition as mapped
    and at NativeUfs's place there for its size (the end of the partition below the reserve: native_ufs_store_open), the header
    valid, of the record's seed, bound to that LBA (PersistOverlay.h kBound). Returns (True/False, the line; None in a dry run).
    The line of a store that passes reads "... the store at LBA N on PART ... IS the one this ESP resumes ..."."""
    store, seed = esp_store(record), record['seed']
    first, blocks, part = store['first_lba'], store.get('blocks') or seed['store_blocks'], store['partition']
    node, start, size = part_geometry(s, part)
    if not s.execute:
        return None, (f'the store at LBA {first} on {part} (a {blocks}-block window at NativeUfs\'s place in {part} as mapped) is valid, '
                      f'of seed {seed["identity_sha256"][:16]}, bound to LBA {first} (then this ESP resumes it)')
    problems, header = [], {}
    if not node or not size:
        problems.append(f'the map has no partition {part}')
    else:
        last = start + size - 1
        if not start <= first <= first + blocks - 1 <= last:
            problems.append(f'its window LBA {first}-{first + blocks - 1} is not inside {part} (LBA {start}-{last})')
        elif common.store_first(last, blocks) != first:
            problems.append(f'NativeUfs puts a {blocks}-block window on {part} as mapped (LBA {start}-{last}) at LBA '
                            f'{common.store_first(last, blocks)}, not {first}: the binding would refuse it')
    if not problems:
        header = common.store_header(bytes.fromhex(s.t('peek', node, first - start, 0, 128)['hex']))
        if header['state'] != 'valid':
            problems.append(f'its header is {header["state"]} (no store of this seed there)')
        else:
            if header.get('bound_lba') != first:
                problems.append(f'it is bound to {header.get("bound_lba", "no LBA (unbound)")}, not LBA {first}')
            if not common.store_usable(header, seed):
                problems.append(f'it is of seed {header["identity"][:16]} ({header["pages"]} pages), not {seed["identity_sha256"][:16]} '
                                f'({seed["pages"]} pages)')
    s.save(esp_store={'partition': part, 'first_lba': first, 'node': node, 'header': header, 'problems': problems})
    if problems:
        return False, (f'the store at LBA {first} on {part} is NOT the one this ESP resumes (seed {seed["identity_sha256"][:16]}): '
                       + '; '.join(problems) + ': its boots would keep it and run Data VOLATILE, or not find it')
    return True, (f'the store at LBA {first} on {part} (seed {header["identity"][:16]}, generation {header["generation"]}, bound to LBA '
                  f'{header["bound_lba"]}) IS the one this ESP resumes (seed {seed["identity_sha256"][:16]})')


def root_manifest(s, part):
    """Block 0 of partition PART: (sha256, the SHNGROOT manifest's image bytes or None, the first 8 bytes); a dry run (None, None, None)."""
    node, _, _ = part_geometry(s, part)
    digest = s.region_sha(node, 0, 1, name=f'sha-{part}-0')
    h = s.t('peek', node, 0, 0, 24)
    if not h:
        return None, None, None
    raw = bytes.fromhex(h['hex'])
    image = int.from_bytes(raw[16:24], 'little') if raw[:8] == b'SHNGROOT' else None
    return digest, image, raw[:8]


def entries_using_rootfs(s, record):
    """{entry id: why} of the ESP's entries that use linux_rootfs (common.entry_uses_rootfs), read from the image file itself when it
    is in OUT and hashes to its record (the bytes the tablet holds), else from the record's unixnu.toml."""
    text = record.get('unixnu_toml', '')
    image = OUT / record['image']
    if image.is_file():
        if common.sha(image) != record['sha256']:
            raise Stop(f'{image.name} does not hash to its record\'s {record["sha256"][:16]}')
        try:
            text = common.fat32_read(image)['files']['EFI/UniXNU/unixnu.toml'].decode()
        except (ValueError, IndexError, KeyError, struct.error):
            raise Stop(f'{image.name}: no unixnu.toml readable in the image')
        if record.get('unixnu_toml') and text != record['unixnu_toml']:
            raise Stop(f'{image.name}: its unixnu.toml is not its record\'s')
    elif s.execute:
        raise Stop(f'{record["image"]} is not in {OUT}: its menu cannot be read from the bytes on the tablet')
    entries = common.toml_loads(text).get('entry', []) if text else []
    return {e['id']: why for e in entries if (why := common.entry_uses_rootfs(e))}


@step('linux-data-root', 'maintenance, WRITE linux_data from its first block (a second root image)',
      writes='LUN 0 partition linux_data, from its first block, the root image\'s size')
def linux_data_root(s):
    """--root-image IMG (a root image: manifest and windows, docs/drivers/ufs.md; the macOS 27.3 line's) streamed onto
    linux_data from its first block, then read back from the medium. The owner (2026-11-12) gave Linux's space to macOS and does
    not need linux_data's old contents, so there is no backup of them; the image is checked against --root-sha256 on the host
    first (without the page cache) and again on the medium after the write. Nothing else is written: no GPT change, linux_rootfs
    (the installed system's windows and the owner's Data store) untouched."""
    map_nodes(s)
    part = getattr(s.a, 'root_part', None) or 'linux_data'
    if part not in ('linux_data', 'linux_rootfs'):
        raise Stop('--root-part: linux_data or linux_rootfs (the partitions macOS owns)')
    key = PART_KEYS[part]
    dev, size = s.nodes.get(key), s.sizes.get(key)
    s.need(bool(dev) and bool(size) if s.execute else None, f'{part} found: /dev/{dev}, {size} bytes')
    if part == 'linux_rootfs':
        # The whole-disk layout (2026-11-14): the 27.3 root on linux_rootfs, all of linux_data for Data. linux_rootfs held the
        # retired 27.0.1 system: write only after rootfs-clear (its backup verified) in this session or an earlier one.
        cleared = s.state.get('rootfs_cleared') or s.state.get('rootfs_clear') or {}
        s.need(bool(cleared) if s.execute else None, 'linux_rootfs was cleared (rootfs-clear) after its verified backup')
    if not s.a.root_image or not s.a.root_sha256:
        raise Stop('linux-data-root needs --root-image IMG and --root-sha256 HEX')
    img = Path(s.a.root_image).expanduser()
    n = img.stat().st_size if img.is_file() else 0
    s.need(n > 0 and n % B == 0 and (not size or n <= size), f'{img.name}: {n} bytes, a whole number of {B}-byte blocks inside {part}')
    if s.execute:
        s.need(s.sha_nocache(img) == s.a.root_sha256.lower(), f'{img.name} hashes to {s.a.root_sha256[:16]} on the host')
    s.serve({'root.img': img})
    if s.write(f'{img.name} -> /dev/{dev} from block 0 ({n // B} blocks of {B} bytes)'):
        s.job('root-write', 'restore', 'root.img', dev, 0, B, s.a.http_port, timeout=4 * 3600)
    got = s.region_sha(dev, 0, n // B, B, name='root-check')
    s.need(got == s.a.root_sha256.lower() if s.execute else None, f'{part} read back over {n} bytes: {got} = {s.a.root_sha256[:16]}')
    if s.execute:
        # step check compares the root partitions' block 0 with what map read: it is this image's now
        with open(img, 'rb') as f:
            head = f.read(B)
        block0 = hashlib.sha256(head).hexdigest()
        image_bytes = int.from_bytes(head[16:24], 'little') if head[:8] == b'SHNGROOT' else None
        if part == 'linux_rootfs':
            s.save(manifest_sha256=block0)
        if (s.state.get('root_manifest') or {}).get('partition') == part:
            s.save(root_manifest={'partition': part, 'sha256': block0, 'image_bytes': image_bytes})
        s.save(root_written={'partition': part, 'sha256': got, 'bytes': n, 'block0_sha256': block0})


@step('k273-store', 'maintenance, read only')
def k273_store(s):
    """The 27.3 entry's Data store on linux_data (tooling/k273/build-dual-esp.py, docs/k273-line.md §6), from --esp's record
    ("k273.store"): the window lies inside linux_data, after the root image and below the reserve, clear of linux_rootfs; its header
    block is blank (no SHNGDATA: before the entry's first data-persist=2 boot) or a valid store of the record's seed bound to that
    LBA (PersistOverlay.h kBound). The installed store's header in linux_rootfs is read too: unbound, the installed seed's."""
    record = s.esp_record(s.a.esp)
    k = (record or {}).get('k273') or ({'store': esp_store(record), 'seed': record['seed']} if esp_store(record) else None)
    if not k:
        raise Stop(f'{s.a.esp}: its record has no k273 entry (tooling/k273/build-dual-esp.py) and no store elsewhere (build-k273-esp.py)')
    store = k['store']
    first, blocks = store['first_lba'], store['blocks']
    root_end = (store.get('root_last_lba') or 0) + 1 or None
    s.need(common.DATA_FIRST <= first and first + blocks <= common.DATA_LAST + 1 - common.RESERVE_BLOCKS,
           f'store window LBA {first}-{first + blocks - 1} inside linux_data ({common.DATA_FIRST}-{common.DATA_LAST}) below the reserve')
    if root_end:
        s.need(first >= root_end, f'store window after the root image (which ends before LBA {root_end})')
    s.need(first > common.ROOTFS_LAST, 'store window clear of linux_rootfs')
    map_nodes(s)
    dev = s.nodes.get('linux_data')
    h = s.t('peek', dev, first - common.DATA_FIRST, 0, 128) if dev else None
    if h:
        header = common.store_header(bytes.fromhex(h['hex']))
        s.log(f'  info  27.3 store header at LBA {first}: {header}')
        ok = header['state'] == 'blank' or (header['state'] == 'valid' and header.get('bound_lba') == first and
                                             header['identity'][:16] == k['seed']['identity_sha256'][:16])
        s.need(ok, f'27.3 store: blank, or bound to LBA {first} with seed {k["seed"]["identity_sha256"][:16]}')
    h = s.t('peek', s.nodes['rootfs'], rel(store_new(s)), 0, 128)
    if h:
        header = common.store_header(bytes.fromhex(h['hex']))
        s.log(f'  info  installed store header at LBA {store_new(s)}: {header}')
        s.need(header['state'] != 'valid' or 'bound_lba' not in header, 'installed store unbound (only the 27.3 kernel binds)')


def installed_k273_store(s):
    """The store the installed ESP resumes on linux_data (OUT/installed.json's record), or Stop."""
    try:
        name = json.loads((OUT / 'installed.json').read_text())['image']
    except (OSError, ValueError, KeyError):
        raise Stop('no OUT/installed.json: which ESP is installed is not known here')
    store = esp_store(s.esp_record(name))
    if not store:
        raise Stop(f'{name}: its record names no store on linux_data (not a 27.3 ESP)')
    return name, store


@step('k273-store-backup', 'maintenance, read only on the tablet; writes the backup of the installed 27.3 Data store')
def k273_store_backup(s):
    """The installed 27.3 Data store (the window on linux_data that the installed ESP's record names), backed up before a new ESP
    starts another store (e.g. a larger window over this one). Read only on the tablet. Only what differs from the seed we flashed
    is copied (owner, 2026-11-14): a clear bit reads the seed's page, which the ESP image of that seed holds. So: the header and the
    presence bitmap (backup's three checks), then the present pages' runs (joined across gaps of up to 32 pages) read on the tablet
    in order as one stream: the tablet's SHA-256 of the runs = the bytes received = the stored copy re-read without cache; the runs
    list beside it (in SHA256SUMS and manifest.json). No present page: the header and bitmap only. rollback k273-store-backup
    writes the pages, then the header and bitmap, back to the same window (then the old ESP resumes it)."""
    name, store = installed_k273_store(s)
    map_nodes(s)
    first, blocks = store['first_lba'], store['blocks']
    seed = s.esp_record(name)['seed']
    pages = seed['pages']
    bo = common.bitmap_blocks(pages)
    s.need(common.DATA_FIRST <= first and first + blocks <= common.DATA_LAST + 1,
           f'the installed store\'s window LBA {first}-{first + blocks - 1} lies inside linux_data')
    s.need(blocks == 1 + bo + pages, f'its window: header, {bo} bitmap blocks, {pages} pages')
    lun0 = s.nodes['lun0']
    h = s.t('peek', lun0, first, 0, 128)
    if h:
        header = common.store_header(bytes.fromhex(h['hex']))
        s.need(header['state'] == 'valid' and common.store_usable(header, seed) and header.get('bound_lba') == first,
               f'the store at LBA {first}: valid, of seed {seed["identity_sha256"][:16]}, bound to LBA {first} ({header})')
    s.backup('linux_data-k273-store-head', lun0, first, 1 + bo, B,
             f'LUN 0 LBA {first}-{first + bo}: the installed 27.3 Data store\'s header and presence bitmap ({name})')
    runs_name, pages_name = 'linux_data-k273-store-runs.txt', 'linux_data-k273-store-pages.img'
    if not s.execute:
        s.t('fetch', 'k273-store-runs.txt', '<sha256>', s.a.http_port)
        s.t('job', 'sha-k273-pages', 'hash-list', 'k273-store-runs.txt', lun0, 1)
        s.t('send-list', 'k273-store-runs.txt', lun0, s.a.nc_port)
        s.log(f'  check the present pages\' runs: received = the tablet\'s sha256; {pages_name} re-read without cache = the same')
        return
    nas, _ = s.nas()
    head_entry = s.state['backups']['linux_data-k273-store-head']
    head_path = (s.dir if head_entry.get('local') else nas) / head_entry['file']
    head = head_path.read_bytes()
    s.need(hashlib.sha256(head).hexdigest() == head_entry['sha256'], f'the stored header and bitmap read back ({head_path.name})')
    bitmap = head[B:]
    exact = common.bit_runs(bitmap, pages)
    present = sum(c for _, c in exact)
    runs = common.merge_runs(exact)
    copied = sum(c for _, c in runs)
    s.log(f'  info  the store holds {present} pages beyond its seed in {len(exact)} runs; {copied} pages in {len(runs)} joined runs '
          f'({copied * B >> 20} MiB) instead of the {blocks * B >> 30} GiB window')
    (nas / runs_name).write_text(''.join(f'{first + 1 + bo + i} {first + 1 + bo + i} {c}\n' for i, c in runs))
    runs_sha = s.sha_nocache(nas / runs_name)
    backups = dict(s.state.get('backups', {}))
    backups['linux_data-k273-store-runs'] = {'file': runs_name, 'sha256': runs_sha, 'bytes': (nas / runs_name).stat().st_size,
                                             'what': f'the runs of present pages (first block, first block, blocks) of the store at LBA '
                                                     f'{first}', 'verified': True, 'time': time.strftime('%Y-%m-%d %H:%M:%S')}
    sparse = {'head': 'linux_data-k273-store-head', 'runs': 'linux_data-k273-store-runs', 'first': first, 'pages': pages,
              'present': present, 'runs_count': len(runs), 'copied_pages': copied, 'seed': seed['identity_sha256']}
    if not runs:
        s.log('  info  no page differs from the seed: the header and bitmap are the whole backup')
        backups['linux_data-k273-store'] = dict(head_entry, sparse=sparse)
    else:
        s.fetch('k273-store-runs.txt', nas / runs_name, runs_sha)
        want = s.job('sha-k273-pages', 'hash-list', 'k273-store-runs.txt', lun0, 1, timeout=7200)['sha256']
        old = backups.get('linux_data-k273-store') or {}
        if old.get('verified') and old.get('sha256') == want and (old.get('sparse') or {}).get('first') == first and \
                (nas / pages_name).is_file() and s.sha_nocache(nas / pages_name) == want:
            s.log(f'  ok    the present pages are backed up and verified already (sha256 {want[:16]})')
        else:
            n, got = s.receive(lun0, 0, copied, B, [nas / pages_name], send=('send-list', 'k273-store-runs.txt', lun0, s.a.nc_port))
            s.need(n == copied * B and got == want, f'the present pages received: {n} bytes, sha256 {got} = the tablet\'s {want}')
            again = s.sha_nocache(nas / pages_name)
            s.need(again == want, f'{pages_name} read back without cache: {again}')
        backups['linux_data-k273-store'] = {'file': pages_name, 'sha256': want, 'bytes': copied * B, 'dev': lun0, 'bs': B,
                                            'what': f'the present pages of the store at LBA {first} ({name}), runs in {runs_name}',
                                            'verified': True, 'time': time.strftime('%Y-%m-%d %H:%M:%S'), 'local': False,
                                            'sparse': sparse}
    s.save(backups=backups)
    s.write_manifest(nas, backups)
    s.save(k273_store_backup={'first': first, 'blocks': blocks, 'esp': name, 'sparse': True})   # where it goes back


@rollback('k273-store-backup')
def k273_store_backup_back(s):
    """The 27.3 Data store as step k273-store-backup saved it, written back to its window and read back: the present pages run by
    run (restore-list), then the header and bitmap; the Data of that moment, only with the ESP of that store (its record's LBA and
    seed) on the tablet afterwards."""
    saved = s.state.get('k273_store_backup') or {}
    if 'first' not in saved:
        raise Stop('this session has no k273-store-backup (its window is recorded with the backup): nothing to put back')
    first = saved['first']
    s.log(f'  info  the store of {saved.get("esp")} goes back to LBA {first} ({saved.get("blocks")} blocks); install that ESP again after it')
    map_nodes(s)
    lun0 = s.nodes['lun0']
    entry = s.require_backup('linux_data-k273-store')
    sparse = (entry or {}).get('sparse')
    if entry and not sparse:   # a whole-window backup of before
        s.restore('linux_data-k273-store', lun0, first, B)
        return
    nas, _ = s.nas()
    if s.execute and sparse.get('runs_count'):
        runs_entry = s.require_backup(sparse['runs'])
        runs_path, pages_path = nas / runs_entry['file'], nas / entry['file']
        s.need(s.sha_nocache(runs_path) == runs_entry['sha256'] and s.sha_nocache(pages_path) == entry['sha256'],
               'the runs list and the pages still hash to their records')
        ranges, at = [], 0
        for line in runs_path.read_text().splitlines():
            count = int(line.split()[2])
            ranges.append((at, count * B))
            at += count * B
        s.fetch('k273-store-runs.txt', runs_path, runs_entry['sha256'])
        s.serve_slices('k273-store-pages', pages_path, ranges)
        if s.write(f'{len(ranges)} runs of present pages -> their places in the window at LBA {first}'):
            s.job('restore-k273-pages', 'restore-list', 'k273-store-runs.txt', lun0, s.a.http_port, 'k273-store-pages', timeout=4 * 3600)
        got = s.job('check-k273-pages', 'hash-list', 'k273-store-runs.txt', lun0, 2, timeout=7200)['sha256']
        s.need(got == entry['sha256'], f'the pages read back: {got[:16]} = {entry["sha256"][:16]}')
    elif not s.execute:
        s.log('  dry run: the real run fetches k273-store-runs.txt, serves the pages (serve_slices k273-store-pages), runs '
              'restore-list k273-store-runs.txt (every run, one piece each) and hash-list column 2 = the pages\' sha256, then '
              'restores linux_data-k273-store-head last; the dry run prints none of those commands')
    s.restore('linux_data-k273-store-head', lun0, first, B)   # the header and bitmap last


def esp_seed_regions(record):
    """(logical bytes, sorted extents) of the 27.3 seed inside an ESP image of OUT (its packed DBRDISK1 file), read from the image."""
    image = OUT / record['image']
    if not image.is_file() or common.sha(image) != record['sha256']:
        raise Stop(f'{record["image"]}: not in {OUT} or not its record\'s image (its seed is read from it)')
    files = common.fat32_read(image)['files']
    seed = next((files[k] for k in ('EFI/UniXNU/Payloads/k273/scratch-data.img', 'EFI/UniXNU/Payloads/scratch-data.img') if k in files), None)
    if seed is None or seed[:8] != b'DBRDISK1':
        raise Stop(f'{record["image"]}: no packed seed in the image')
    logical, count = struct.unpack_from('<QQ', seed, 16)
    extents, cursor = [], 32 + count * 16
    for i in range(count):
        at, length = struct.unpack_from('<QQ', seed, 32 + i * 16)
        extents.append((at, hashlib.sha256(seed[cursor:cursor + length]).hexdigest(), length))
        cursor += length
    return logical, sorted(extents)


@step('k273-store-grow', 'maintenance, WRITE linux_data: the installed 27.3 store carried into --esp\'s larger window',
      writes='LUN 0: the new store window\'s pages that the old store holds, its bitmap and header (linux_data)')
def k273_store_grow(s):
    """The installed 27.3 Data store (installed.json's record, backed up by k273-store-backup) carried into the store window of --esp
    (build-k273-esp.py --seed: a larger disk), so the new ESP resumes the owner's Data instead of starting a fresh store. Only for a
    new seed that is the old one with zeros appended (same extents, a larger logical
    size): the old store's disk read over the new seed is then the old disk followed by zeros, and the container is grown on the
    running system (diskutil apfs resizeContainer). Page i keeps its index; its block moves from the old window to the new one.

    The old window is only read. Written, in this order: every run of present pages (copied on the tablet, one dd per run), the new
    bitmap (the old bitmap, then zeros), the new header last (the old one's generation and flags, the new seed's identity and page
    count, bound to the new window's LBA). Before the header lands the new window's block 0 holds no store (blank), so a cut leaves
    the old ESP's store whole. Refused when the windows meet. rollback k273-store-grow writes the old layout's root back to
    linux_data (the old store was never written)."""
    name, old = installed_k273_store(s)
    old_rec, record = s.esp_record(name), s.esp
    new = esp_store(record)
    if not new or not record:
        raise Stop(f'--esp {s.a.esp}: no 27.3 store elsewhere in its record (build-k273-esp.py)')
    po, pn = old_rec['seed']['pages'], record['seed']['pages']
    of, nf = old['first_lba'], new['first_lba']
    bo, bn = common.bitmap_blocks(po), common.bitmap_blocks(pn)
    s.log(f'  info  from {name}: LBA {of}, {po} pages (seed {old_rec["seed"]["identity_sha256"][:16]}) -> {record["image"]}: LBA {nf}, '
          f'{pn} pages (seed {record["seed"]["identity_sha256"][:16]})')
    s.need(old['blocks'] == 1 + bo + po and new['blocks'] == 1 + bn + pn, 'both windows: header + bitmap + one block per page')
    s.need(old['partition'] == new['partition'] == 'linux_data', 'both stores on linux_data')
    s.need(pn > po, f'the new disk is larger ({pn} > {po} pages)')
    lo, eo = esp_seed_regions(old_rec)
    ln, en = esp_seed_regions(record)
    s.need(lo == po * B and ln == pn * B and eo == en,
           f'the new seed is the old one with zeros appended: the same {len(eo)} extents, {lo} -> {ln} bytes')
    # what is written: [nf, nf + 1 + bn + po) (pages above po are never present); the old window [of, of + 1 + bo + po) only read
    s.need(nf + 1 + bn + po <= of or of + 1 + bo + po <= nf, f'the written part LBA {nf}-{nf + bn + po} and the old window LBA {of}-'
                                                             f'{of + bo + po} do not meet')
    s.need(common.DATA_FIRST <= nf and nf + new['blocks'] <= common.DATA_LAST + 1 - common.RESERVE_BLOCKS,
           f'the new window LBA {nf}-{nf + new["blocks"] - 1} inside linux_data below the reserve')
    s.require_backup('linux_data-k273-store')
    map_nodes(s)
    lun0 = s.nodes['lun0']
    h = s.t('peek', lun0, of, 0, 128)
    header = common.store_header(bytes.fromhex(h['hex'])) if h else {}
    if s.execute:
        s.need(header.get('state') == 'valid' and header.get('pages') == po and
               header.get('identity') == old_rec['seed']['identity_sha256'] and header.get('bound_lba') == of,
               f'the old store at LBA {of}: valid, {po} pages, of seed {old_rec["seed"]["identity_sha256"][:16]}, bound to LBA {of} '
               f'({header})')
    # the old bitmap, to the host (it names the runs to copy)
    work = s.dir / 'store-grow'
    work.mkdir(exist_ok=True)
    want = s.region_sha(lun0, of + 1, bo, name='sha-old-bitmap')
    bitmap = b''
    if s.execute:
        got_n, got = s.receive(lun0, of + 1, bo, B, [work / 'old-bitmap.bin'])
        s.need(got_n == bo * B and got == want, f'the old bitmap received: {got_n} bytes, sha256 {got[:16]} = the tablet\'s {want[:16]}')
        bitmap = (work / 'old-bitmap.bin').read_bytes()
    else:
        s.t('send', lun0, of + 1, bo, B, s.a.nc_port)
    runs = common.bit_runs(bitmap, po) if s.execute else []
    present = sum(c for _, c in runs)
    if s.execute:
        s.log(f'  info  the old store holds {present} pages in {len(runs)} runs')
    else:
        s.log('  info  dry run: the old bitmap is not fetched, so the present pages, their runs and the copy below are unknown '
              '(not none); the bitmap and header written to session/store-grow/ are placeholders of the real ones')
    if s.execute:
        s.need(present == bin(int.from_bytes(bitmap, 'little')).count('1'), f'the runs cover every set bit ({present})')
    (work / 'runs.txt').write_text(''.join(f'{of + 1 + bo + i} {nf + 1 + bn + i} {c}\n' for i, c in runs))
    new_bitmap = bitmap + bytes(bn * B - len(bitmap)) if s.execute else bytes(bn * B)
    (work / 'new-bitmap.bin').write_bytes(new_bitmap)
    head = common.store_header_block(pn, record['seed']['identity_sha256'], header.get('generation', 1),
                                     flags=header.get('flags', 0) & common.SELF_CONTAINED, flattened=header.get('flattened', 0),
                                     bound_lba=nf)
    (work / 'new-header.bin').write_bytes(head)
    check = common.store_header(head)
    s.need(check['state'] == 'valid' and check['pages'] == pn and check['bound_lba'] == nf and
           check['identity'] == record['seed']['identity_sha256'], f'the new header: valid, {pn} pages, bound to LBA {nf}')
    # 1. the present pages, run by run (the new window's block 0 is not a store until step 3)
    s.fetch('store-grow-runs.txt', work / 'runs.txt', common.sha(work / 'runs.txt'))
    src = s.job('grow-src-sha', 'hash-list', 'store-grow-runs.txt', lun0, 1, timeout=7200) if runs else None
    if s.write(f'{present} present pages in {len(runs)} runs: old window LBA {of + 1 + bo}+ -> new window LBA {nf + 1 + bn}+'):
        if runs:
            s.job('grow-copy', 'copy-list', 'store-grow-runs.txt', lun0, timeout=4 * 3600)
    if runs or not s.execute:
        dst = s.job('grow-dst-sha', 'hash-list', 'store-grow-runs.txt', lun0, 2, timeout=7200)
        s.need(src['sha256'] == dst['sha256'] if s.execute else None,
               f'the copied pages read back: {(dst or {}).get("sha256", "")[:16]} = the old window\'s {(src or {}).get("sha256", "")[:16]}')
    again = s.region_sha(lun0, of + 1, bo, name='sha-old-bitmap-again')
    s.need(again == want if s.execute else None, 'the old bitmap unchanged since it was read')
    # 2. the bitmap
    s.fetch('store-grow-bitmap.bin', work / 'new-bitmap.bin', common.sha(work / 'new-bitmap.bin'))
    if s.write(f'the new bitmap ({bn} blocks: the old {bo}, then zeros) -> LBA {nf + 1}'):
        s.t('write', 'store-grow-bitmap.bin', lun0, nf + 1, B, timeout=600)
    got = s.region_sha(lun0, nf + 1, bn, name='sha-new-bitmap')
    s.need(got == common.sha(work / 'new-bitmap.bin') if s.execute else None, f'the new bitmap read back: {got}')
    # 3. the header, last
    s.fetch('store-grow-header.bin', work / 'new-header.bin', common.sha(work / 'new-header.bin'))
    if s.write(f'the new header -> LBA {nf} (bound to it, seed {record["seed"]["identity_sha256"][:16]}, generation '
               f'{header.get("generation")})'):
        s.t('write', 'store-grow-header.bin', lun0, nf, B)
    got = s.region_sha(lun0, nf, 1, name='sha-new-header')
    s.need(got == common.sha(work / 'new-header.bin') if s.execute else None, f'the new header read back: {got}')
    ok, text = bound_store(s, record)
    s.need(ok, text)
    if s.execute:
        s.save(k273_store_grown={'from': name, 'from_first': of, 'esp': record['image'], 'first': nf, 'present': present,
                                 'runs': len(runs)})


@rollback('k273-store-grow')
def k273_store_grow_back(s):
    """The old layout's root image (--root-image, --root-sha256) written back to linux_data from block 0, read back: the copy and the
    new window's bitmap and header lay over it. The old store's window was only read. Afterwards the old ESP (rollback esp-final)
    boots the old root with the old store."""
    s.a.root_part = 'linux_data'
    linux_data_root(s)
    s.save(k273_store_grown=None)


@step('abl-check', 'ABL fastboot, read only')
def abl_check(s):
    """fastboot getvar from ABL (read only): identity, unlock, slot A state, battery, boot_a size."""
    if s.execute:
        s.save(abl=None)
    values = {}
    for var in list(ABL_EXPECT) + list(ABL_SHOW):
        out = s.fastboot('getvar', var, check=False)
        m = re.search(rf'{re.escape(var)}:\s*(\S+)', out or '')
        values[var] = m.group(1) if m else None
        if var == 'slot-successful:a':
            s.need(values[var] in ('yes', 'no') if s.execute else None, f'valid {var} (got {values[var]})')
        elif var in ABL_EXPECT:
            s.need(values[var] == ABL_EXPECT[var] if s.execute else None, f'{var} = {ABL_EXPECT[var]} (got {values[var]})')
        else:
            s.log(f'  info  {var}: {values[var]}')
    if s.execute:
        s.save(abl=values)
        if values.get('slot-successful:a') != 'yes':
            s.log('  NOTE  slot A is not marked successful: use slot-success-crc in maintenance')


@step('maint-boot', 'ABL fastboot -> maintenance RAM image (fastboot boot)')
def maint_boot(s):
    """fastboot boot the Ubuntu release's maintenance RAM image, wait for its shell, set the idle limit to 3600 s, install
    tablet.sh (sha256 checked)."""
    image, tried = maint_image()
    s.need(image is not None, f'{MAINT_IMAGE.name} sha256 {MAINT_IMAGE_SHA256[:16]}: ' +
           (str(image) if image else 'none of ' + ', '.join(str(t) for t in tried) + ' (set PIANO_V110)'))
    if not s.wait(s.serial, True, 120):
        raise Stop('ABL fastboot not found (power + volume-down 15-20 s)')
    abl_check(s)
    s.fastboot('boot', str(image or MAINT_IMAGE), timeout=180)
    s.wait_shell()
    s.shell('piano-maint idle 3600')
    out = s.shell('. /etc/piano-network; echo "host_ip=$PIANO_HOST_IP"')
    if out is not None:
        m = re.search(r'host_ip=(\S+)', out)
        s.need(m and m.group(1) == s.host_ip(), f'the tablet fetches from {m and m.group(1)}: this host\'s USB-link address')
    # tablet.sh is not on the tablet yet: its own 'fetch' cannot bring it. Bootstrap it with busybox wget + sha256sum.
    digest = common.sha(TABLET_SH)
    s.serve({'tablet.sh': TABLET_SH})
    out = s.shell(f'mkdir -p /run/pp && rm -f /run/pp/tablet.sh && wget -q -O /run/pp/tablet.sh http://{s.host_ip()}:{s.a.http_port}/tablet.sh '
                  f'&& sha256sum /run/pp/tablet.sh', 300)
    if out is not None:
        s.need(digest in out, f'tablet.sh fetched, sha256 {digest[:16]}')
    s.shell('piano-maint status')


@step('map', 'maintenance, read only')
def map_step(s):
    """Map and check before any write: LUN 0 geometry, both GPT copies (old or new tables, nothing else), the boot partitions,
    the root manifest and image size, both Data store places with their seed identity (against the ESP's), the ESP region.
    With an ESP whose store is elsewhere (--esp of build-k273-esp.py: the 27.3 store on linux_data, bound): its root's manifest
    and its store (bound_store) instead; linux_rootfs (the 27.0.1 root and store, or nothing once cleared) is then only reported."""
    r = map_nodes(s)
    # the ESP these checks are for: --esp's record, else the one this install last wrote (after rootfs-clear a map without --esp
    # must not judge linux_rootfs by the 27.0.1 rules)
    target = s.esp or s.esp_by_sha(s.esp_state()[1] or s.ledger_esp()[1])
    elsewhere = esp_store(target)
    if r:
        s.need(r['lun0_block_size'] == '4096' and r['lun0_bytes'] == str(LUN0_BYTES), f'LUN 0 {r["lun0"]}: 4096-byte blocks, {LUN0_BYTES} bytes')
        s.need(r['mounted'] == '0', 'nothing from UFS is mounted')
        start, size = (int(x) for x in r['linux_rootfs'].split()[1:]) if r['linux_rootfs'] != 'none' else (None, None)
        geometry = start == common.ROOTFS_FIRST * 8 and size in ((common.ROOTFS_LAST - common.ROOTFS_FIRST + 1) * 8,
                                                                 (common.ROOTFS_NEW_LAST - common.ROOTFS_FIRST + 1) * 8)
        if elsewhere:
            s.log(f'  info  linux_rootfs {r["linux_rootfs"]} (512-byte units): no entry of {target["image"]} uses it')
        else:
            s.need(geometry, f'linux_rootfs {r["linux_rootfs"]} (512-byte units)')
        s.need(r['boot_a'].split()[1:] == [str(common.BOOT_A_START_512), str(common.BOOT_A_SIZE_512)], f'boot_a {r["boot_a"]}')
        s.need(r['boot_b'] != 'none', f'boot_b {r["boot_b"]} (backed up only)')
    lun0, rootfs = s.nodes['lun0'], s.nodes['rootfs']
    head, tail = s.region_sha(lun0, 0, 6), s.region_sha(lun0, TAIL_LBA, 5)
    new = (s.gpt or {}).get('gpt-head.bin', {}).get('sha256'), (s.gpt or {}).get('gpt-tail.bin', {}).get('sha256')
    if s.execute:
        state = 'old' if (head, tail) == (common.GPT_PRIMARY_SHA256, common.GPT_BACKUP_SHA256) else 'new' if (head, tail) == new else 'unknown'
        s.need(state != 'unknown', f'GPT copies are the known old (CRITICAL-BACKUP) or the new (gpt.json) tables: {state}')
        s.save(gpt_state=state, gpt_head=head, gpt_tail=tail)
    else:
        s.log(f'  check GPT head/tail = {common.GPT_PRIMARY_SHA256[:16]}/{common.GPT_BACKUP_SHA256[:16]} (old) or gpt.json\'s (new)')
    signed = ((s.boot or {}).get('signed') or {}).get(s.a.boot_image, {}).get('sha256')
    pair = {}
    for key, digest in (('boot_a', common.BOOT_A_SHA256), ('vendor_boot_a', common.VENDOR_BOOT_A_SHA256),
                        ('init_boot_a', common.INIT_BOOT_A_SHA256), ('boot_b', None)):
        got = s.region_sha(s.nodes[key], 0, s.sizes[key] // MiB, MiB, name=f'sha-{key}')
        if key in ('vendor_boot_a', 'init_boot_a'):
            pair[key] = got
            if key == 'init_boot_a':
                need_known_pair(s, pair['vendor_boot_a'], got, 'map')
        elif key == 'boot_a' and s.execute and got == common.ANDROID_BOOT_A_SHA256:
            s.need(False, f'boot_a holds stock Android ({got[:16]}): switch to macOS first (piano-switch, macos-set-v5 or '
                          '--only boot with macos-set-v5a), then run this session')
        elif not s.execute:
            s.log(f'  info  {key} sha256 is recorded ({"Ubuntu 13-boot_a " + digest[:16] + " or the macOS image" if digest else "never written"})')
        elif key == 'boot_a':
            name, bound = s.boot_identity(got)
            s.log(f'  info  boot_a sha256 {got} ({name}' + (f', DarwinBoot window up to {bound >> 20} MiB' if bound else '') +
                  (', the image this session writes' if got == signed else '') + ')')
        else:
            s.log(f'  info  boot_b sha256 {got} (never written)')
        if s.execute:
            s.save(**{f'{key}_sha256': got})
    s.save(manifest_sha256=s.region_sha(rootfs, 0, 1)) if s.execute else s.region_sha(rootfs, 0, 1)
    h = s.t('peek', rootfs, 0, 0, 24)
    if h:
        raw = bytes.fromhex(h['hex'])
        image_bytes = int.from_bytes(raw[16:24], 'little')
        if elsewhere:
            s.log(f'  info  linux_rootfs block 0: ' + ('the SHNGROOT manifest of a root image of ' + str(image_bytes) + ' bytes (the 27.0.1 '
                  'root)' if raw[:8] == b'SHNGROOT' else 'zero (cleared)' if not any(raw) else f'no manifest ({raw[:8].hex()})'))
        else:
            s.need(raw[:8] == b'SHNGROOT', 'linux_rootfs block 0 is the SHNGROOT manifest')
            room = (store_new(s) - common.ROOTFS_FIRST) * B
            s.need(image_bytes + 1024 * B <= room, f'root image ({image_bytes} bytes) + 1024 blocks below the new store place (NativeUfs rule)')
            s.save(image_bytes=image_bytes)
    if elsewhere:
        # this ESP's root: the manifest at block 0 of its root partition; on the store's partition the image + 1024 blocks below the
        # store window (NativeUfs rule); on a partition of its own (the whole-disk layout) inside it, or written by this session
        part = esp_root_part(target)
        digest, image_bytes, magic = root_manifest(s, part)
        if magic is not None:
            _, start, blocks = part_geometry(s, part)
            planned = 'linux-data-root' in s.a.steps and (getattr(s.a, 'root_part', None) or 'linux_data') == part
            if part == elsewhere['partition']:
                s.need(image_bytes is not None, f'{part} block 0 is the SHNGROOT manifest (the root of {target["image"]})')
                s.need(image_bytes is not None and image_bytes + 1024 * B <= (elsewhere['first_lba'] - start) * B,
                       f'root image ({image_bytes} bytes) + 1024 blocks below the store window at LBA {elsewhere["first_lba"]} (NativeUfs rule)')
            elif image_bytes is None:
                s.need(planned, f'{part} block 0 holds no root manifest yet: linux-data-root --root-part {part} in this session writes '
                                f'the root of {target["image"]} there')
            else:
                s.need(image_bytes <= blocks * B, f'{part} block 0 is the SHNGROOT manifest (the root of {target["image"]}): '
                                                  f'{image_bytes} bytes inside the partition' + (' (linux-data-root writes it again)' if planned else ''))
            s.save(root_manifest={'partition': part, 'sha256': digest, 'image_bytes': image_bytes})
    rootfs_first, rootfs_blocks = s.starts.get('rootfs', common.ROOTFS_FIRST), (s.sizes.get('rootfs') or 0) // B
    for where, first in (('old', store_old(s)), ('new', store_new(s))):
        if s.execute and not rootfs_first <= first < rootfs_first + rootfs_blocks:
            s.log(f'  info  the {where} store place LBA {first} is outside linux_rootfs as mapped: not read')
            continue
        h = s.t('peek', rootfs, first - rootfs_first, 0, 128)   # the version 1 header and its extension (docs/data-store.md)
        if h:
            raw = bytes.fromhex(h['hex'])
            info = {'first_lba': first, 'magic': raw[:8].decode(errors='replace'), 'pages': int.from_bytes(raw[16:24], 'little'),
                    'identity': raw[24:56].hex(), 'generation': int.from_bytes(raw[56:60], 'little')}
            header = common.store_header(raw)
            info.update(state=header['state'], self_contained=header.get('self_contained', False), flags=header.get('flags', 0))
            s.log(f'  info  store header at the {where} place (LBA {first}): {info}')
            s.save(**{f'store_{where}': info})
    old = s.state.get('store_old') or {}
    if elsewhere:
        s.save(store_matches_esp=False)
        ok, text = bound_store(s, target)
        s.log(('  check ' if ok is None else '  ok    ' if ok else '  WARN  ') + text +
              ('' if ok is not False else '; write_esp refuses this ESP'))
        current = s.state.get('store_new') or {}
        if current.get('state') == 'valid':
            s.log(f'  info  the 27.0.1 store at LBA {store_new(s)} on linux_rootfs (seed {current["identity"][:16]}, generation '
                  f'{current["generation"]}): no entry of this ESP opens it')
        return
    if s.esp and old:
        # A store the ESP's NativeRamBlock resumes: made for its seed, or self-contained (flattened: any seed of its size).
        same = old.get('magic') == 'SHNGDATA' and old.get('pages') == s.esp['seed']['pages'] and \
            (old.get('identity') == s.esp['seed']['identity_sha256'] or old.get('self_contained', False))
        s.log(f'  info  Data store {"IS" if same else "is NOT"} usable with the ESP\'s seed (identity {s.esp["seed"]["identity_sha256"][:16]}'
              f'{", the store is self-contained" if old.get("self_contained") else ""}): --store auto will '
              f'{"move it" if same else "let it start fresh"}')
        s.save(store_matches_esp=same)
    current = s.state.get('store_new') or {}
    if s.esp and s.state.get('gpt_state') == 'new' and current.get('state') == 'valid':
        # Installed: the store lives at the new place, and it is the one this ESP's first boot opens. Its seed must be this ESP's (the
        # store's base, docs/data-store.md section 9), else that boot keeps the store untouched and runs Data volatile.
        usable = common.store_usable(current, s.esp['seed'])
        s.log(f'  {"ok   " if usable else "WARN "} the store at LBA {store_new(s)} (seed {current["identity"][:16]}, generation '
              f'{current["generation"]}) {"IS" if usable else "is NOT"} the one this ESP resumes (seed {s.esp["seed"]["identity_sha256"][:16]}'
              f'{", the store is self-contained" if current.get("self_contained") else ""})' +
              ('' if usable else ': its boots would keep it and run Data VOLATILE; write_esp refuses such an ESP unless its build '
               'record has --replace-data'))


def store_plan(s):
    mode = s.a.store
    if mode == 'auto':
        mode = 'move' if s.state.get('store_matches_esp') else 'fresh'
    return mode


@step('backup', 'maintenance, read only on the tablet; writes the NAS backups')
def backup_step(s):
    """Verified NAS backups (rule 1) of every region a later step writes, and of the boot partitions: LUN 0 primary GPT
    (LBA 0-5) and backup GPT (last 5 LBAs), boot_a, boot_b, vendor_boot_a, init_boot_a, the linux_rootfs tail that becomes the
    ESP (LBA 71527424-71789567, 1 GiB), and, when the store moves, the store region [68119455, 71527424) (old and new place,
    13.96 GB). Idempotent: a verified backup with the same SHA-256 is not exported again."""
    if s.execute and 'gpt_state' not in s.state:
        raise Stop('run step map first')
    map_nodes(s)   # node names can change from boot to boot
    lun0 = s.nodes['lun0']
    s.backup('lun0-gpt-primary', lun0, 0, 6, B, 'LUN 0 LBA 0-5: protective MBR, primary GPT header and entries')
    s.backup('lun0-gpt-backup', lun0, TAIL_LBA, 5, B, f'LUN 0 LBA {TAIL_LBA}-{common.LUN0_BLOCKS - 1}: backup GPT entries and header')
    if s.execute and s.state.get('gpt_state') == 'old':
        s.need(s.state['backups']['lun0-gpt-primary']['sha256'] == common.GPT_PRIMARY_SHA256 and
               s.state['backups']['lun0-gpt-backup']['sha256'] == common.GPT_BACKUP_SHA256, 'the GPT backups equal CRITICAL-BACKUP new-primary/new-backup.bin')
    for key in ('boot_a', 'boot_b', 'vendor_boot_a', 'init_boot_a'):
        s.backup(key, s.nodes[key], 0, s.sizes[key] // MiB, MiB, f'partition {key} (whole)')
    s.backup('linux_rootfs-tail-esp', lun0, common.ESP_FIRST, common.ESP_BLOCKS, B,
             f'LUN 0 LBA {common.ESP_FIRST}-{common.ESP_FIRST + common.ESP_BLOCKS - 1}: the end of linux_rootfs that becomes partition 37')
    plan = store_plan(s)
    s.log(f'  info  Data store: {plan} (--store {s.a.store})')
    if plan == 'move':
        s.backup('linux_rootfs-store', lun0, store_new(s), store_old(s) + store_window(s) - store_new(s), B,
                 f'LUN 0 LBA {store_new(s)}-{store_old(s) + store_window(s) - 1}: the Data store (old place) and its new place')
    else:
        s.backup('linux_rootfs-store-header', lun0, store_old(s), 1, B, f'LUN 0 LBA {store_old(s)}: the old store header (fresh store)')
    if s.execute:
        s.save(store_plan=plan)


@step('gpt', 'maintenance, WRITE LUN 0 GPT (backup copy first, then the primary)', writes='LUN 0 LBA 0-5 and 124552187-124552191')
def gpt_step(s):
    """The new tables (out/persistent/gpt-head.bin, gpt-tail.bin; gpt-diff.txt): linux_rootfs ends at 71527423, partition 37 esp
    at 71527424-71789567. Each copy read back; then the kernel rereads the table, sgdisk verifies it, sysfs shows both."""
    mapped = map_nodes(s)
    lun0 = s.nodes['lun0']
    head, tail = s.gpt['gpt-head.bin']['sha256'], s.gpt['gpt-tail.bin']['sha256']
    already_written = False
    if s.execute:
        s.need(bool(mapped) and mapped.get('lun0_block_size') == str(B) and mapped.get('lun0_bytes') == str(LUN0_BYTES) and
               mapped.get('mounted') == '0', 'LUN 0 is unmounted and has the expected geometry')
        now_head = s.region_sha(lun0, 0, 6)
        now_tail = s.region_sha(lun0, TAIL_LBA, 5)
        already_written = (now_head, now_tail) == (head, tail)
        s.need(already_written or (now_head == common.GPT_PRIMARY_SHA256 and now_tail in (common.GPT_BACKUP_SHA256, tail)),
               'live GPT is the known original, the complete update, or the original primary with the new backup copy')
        if not already_written or s.state.get('gpt_state') != 'new':
            validate_gpt_update(s, head, tail)
        if already_written:
            s.log('  info  both GPT copies already match the update; verifying the partition map')
    else:
        s.require_backup('lun0-gpt-primary')
        s.require_backup('lun0-gpt-backup')
    if not already_written:
        s.fetch('gpt-tail.bin', OUT / 'gpt-tail.bin', tail)
        s.fetch('gpt-head.bin', OUT / 'gpt-head.bin', head)
        if s.write(f'gpt-tail.bin -> /dev/{lun0} LBA {TAIL_LBA} (backup GPT)'):
            s.t('write', 'gpt-tail.bin', lun0, TAIL_LBA, B)
        got = s.region_sha(lun0, TAIL_LBA, 5)
        s.need(got == tail if s.execute else None, f'backup GPT read back {got} = {tail[:16]}')
        if s.write(f'gpt-head.bin -> /dev/{lun0} LBA 0 (protective MBR + primary GPT)'):
            s.t('write', 'gpt-head.bin', lun0, 0, B)
        got = s.region_sha(lun0, 0, 6)
        s.need(got == head if s.execute else None, f'primary GPT read back {got} = {head[:16]}')
    s.t('rereadpt', lun0)
    v = s.shell(f'sgdisk -v /dev/{lun0}')
    s.need('No problems found' in v if v is not None else None, 'sgdisk -v: No problems found')
    s.shell(f'sgdisk -p /dev/{lun0} | tail -4')
    r = map_nodes(s)
    s.need(bool(r) if s.execute else None, 'the kernel reports the remapped partitions')
    if r:
        s.need(r['linux_rootfs'].split()[1:] == [str(common.ROOTFS_FIRST * 8), str((common.ROOTFS_NEW_LAST - common.ROOTFS_FIRST + 1) * 8)],
               f'linux_rootfs now {r["linux_rootfs"]}')
        s.need(r['esp'] != 'none' and r['esp'].split()[1:] == [str(common.ESP_FIRST * 8), str(common.ESP_BLOCKS * 8)], f'esp {r["esp"]}')
    if s.execute:
        s.save(gpt_state='new', gpt_head=head, gpt_tail=tail)


def validate_gpt_update(s, head, tail):
    primary = s.require_backup('lun0-gpt-primary', common.GPT_PRIMARY_SHA256)
    backup = s.require_backup('lun0-gpt-backup', common.GPT_BACKUP_SHA256)
    nas = s.backup_root() / s.state['backup_name']
    spec = importlib.util.spec_from_file_location('build_gpt', Path(__file__).with_name('build-gpt.py'))
    builder = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(builder)
    try:
        guid = uuid.UUID(s.gpt['esp_guid'])
        expected_head, expected_tail, *_ = builder.build_tables((nas / primary['file']).read_bytes(),
                                                                (nas / backup['file']).read_bytes(), guid)
    except (KeyError, ValueError, OSError, SystemExit) as exc:
        raise Stop(f'cannot derive the safe GPT update from the verified backups: {exc}') from exc
    for name, data, digest in (('gpt-head.bin', expected_head, head), ('gpt-tail.bin', expected_tail, tail)):
        path = OUT / name
        s.need(hashlib.sha256(data).hexdigest() == digest and path.is_file() and path.stat().st_size == len(data) and
               path.read_bytes() == data, f'{name} matches the permitted offline GPT update')


@rollback('gpt')
def gpt_back(s):
    """The tables of before (the verified backups lun0-gpt-backup, then lun0-gpt-primary = CRITICAL-BACKUP new-backup.bin /
    new-primary.bin), each read back; the kernel rereads them. Undo `store` first if it moved the store (or accept fresh Data)."""
    map_nodes(s)
    lun0 = s.nodes['lun0']
    s.restore('lun0-gpt-backup', lun0, TAIL_LBA, B)
    s.restore('lun0-gpt-primary', lun0, 0, B)
    s.t('rereadpt', lun0)
    s.shell(f'sgdisk -v /dev/{lun0}; sgdisk -p /dev/{lun0} | tail -3')
    if s.execute:
        s.save(gpt_state='old')


@step('store', 'maintenance, WRITE linux_rootfs (the Data store 1 GiB down) or nothing (fresh)', writes='LUN 0 LBA 68119455-71265279')
def store_step(s):
    """--store move: the store window copied 262144 blocks down inside linux_rootfs (dd, forward: the destination is below the
    source, so every block is read before it is overwritten), then read back against the store's SHA-256 taken just before.
    --store fresh: nothing is written; NativeRamBlock starts a new store at the new place on the first boot (state 3).
    Restart or undo: the verified backup linux_rootfs-store (rollback store)."""
    plan = s.state.get('store_plan') or store_plan(s)
    if plan != 'move':
        s.log('  info  fresh Data store: nothing to write')
        return
    if s.execute and s.state.get('gpt_state') != 'new':
        raise Stop('run step gpt first (the new place is computed from the new partition end)')
    if s.execute and s.state.get('store_moved'):
        s.log('  info  already moved')
        return
    map_nodes(s)
    rootfs, window = s.nodes['rootfs'], store_window(s)
    union = s.region_sha(s.nodes['lun0'], store_new(s), store_old(s) + window - store_new(s), name='store-region-sha')
    s.require_backup('linux_rootfs-store', union if s.execute else None)
    src = s.region_sha(rootfs, rel(store_old(s)), window, name='store-sha')
    s.log(f'  info  store window sha256 before the move: {src}')
    if s.write(f'dd /dev/{rootfs} block {rel(store_old(s))} -> {rel(store_new(s))}, {window} blocks (LUN 0 LBA {store_old(s)} -> {store_new(s)})'):
        s.job('store-move', 'copy', rootfs, rel(store_old(s)), rel(store_new(s)), window, timeout=7200)
    got = s.region_sha(rootfs, rel(store_new(s)), window, name='store-check')
    s.need(got == src if s.execute else None, f'store at LBA {store_new(s)}: read back {got} = before the move')
    h = s.t('peek', rootfs, rel(store_new(s)), 0, 8)
    s.need(bytes.fromhex(h['hex']) == b'SHNGDATA' if h else None, 'SHNGDATA header at the new place')
    if s.execute:
        s.save(store_moved=True, store_sha256=src)


@rollback('store')
def store_back(s):
    """The store region [68119455, 71527424) as backed up (linux_rootfs-store, from the NAS), read back."""
    map_nodes(s)
    s.restore('linux_rootfs-store', s.nodes['lun0'], store_new(s), B)
    if s.execute:
        s.save(store_moved=False)


@step('store-backup', 'maintenance, read only on the tablet; writes the NAS backup of the installed Data store')
def store_backup(s):
    """Optional, on an installed tablet (the new GPT, the store at its place): a verified NAS backup of the Data store as it is now,
    the window at LBA 68119455 (3145825 blocks, 12.9 GB: the owner's Data at this moment), e.g. before the first boot of a new ESP.
    Read only on the tablet; about 7 minutes to the NAS and as long to read it back. Its own backup (linux_rootfs-store-now), not
    the move's (linux_rootfs-store); in a backup set that has one already, a store that changed since stops it (--new-backup).
    rollback store-backup puts the owner's Data back to this moment."""
    if s.execute and s.state.get('gpt_state') != 'new':
        raise Stop('the store lives at its installed place only with the new GPT (an installed tablet): run step map first')
    current = s.state.get('store_new') or {}
    if s.execute and current.get('state') != 'valid':
        raise Stop(f'no valid store header at LBA {store_new(s)} (step map read {current.get("magic", "nothing")}): nothing to back up')
    map_nodes(s)
    s.backup('linux_rootfs-store-now', s.nodes['lun0'], store_new(s), store_window(s), B,
             f'LUN 0 LBA {store_new(s)}-{store_new(s) + store_window(s) - 1}: the installed Data store (seed '
             f'{current.get("identity", "?")[:16]}, generation {current.get("generation", "?")})')


@rollback('store-backup')
def store_backup_back(s):
    """The installed Data store as step store-backup saved it (linux_rootfs-store-now, from the NAS), read back: the owner's Data
    as it was then; whatever changed since is gone. Only with the ESP of that store's seed on the tablet afterwards."""
    map_nodes(s)
    s.restore('linux_rootfs-store-now', s.nodes['lun0'], store_new(s), B)


def refuse_placeholder_esp(record):
    if record.get('status') == 'TEST_PLACEHOLDER_NOT_FOR_INSTALL' or (record.get('pool') or {}).get('placeholder'):
        raise Stop(f'{record["image"]}: a placeholder pool ESP cannot be installed')


def publish_esp_ledger(path, record):
    """Publish a read-back-verified ESP pointer through a sibling file."""
    try:
        atomic_write_text(path, json.dumps(record, indent=2) + '\n')
    except OSError as exc:
        raise Stop('could not publish the verified ESP ledger') from exc


def write_esp(s, image_name):
    record = s.esp_record(image_name)
    if not record:
        raise Stop(f'{image_name}: no build record in out/persistent (tooling/persist/build-esp.py)')
    refuse_placeholder_esp(record)
    lun0, esp = esp_write_target(s)
    if s.esp_state()[0]:
        s.require_backup('linux_rootfs-tail-esp')   # the region holds an ESP image of this install; the backup is of before
    else:
        now = s.region_sha(lun0, common.ESP_FIRST, common.ESP_BLOCKS, name='esp-region-sha')
        s.require_backup('linux_rootfs-tail-esp', now if s.execute else None)
    current = s.state.get('store_new') or {}
    if esp_store(record):
        # the 27.3-only ESP (build-k273-esp.py): the store it resumes is on its own partition, bound to its LBA; read it now
        ok, text = bound_store(s, record)
        s.need(ok, text)
    elif s.state.get('gpt_state') == 'new' and current.get('state') == 'valid' and not common.store_usable(current, record['seed']) \
            and not (record.get('data_store') or {}).get('replace'):
        raise Stop(f'{record["image"]}: its seed {record["seed"]["identity_sha256"][:16]} is not the seed of the store at LBA {store_new(s)} '
                   f'({current["identity"][:16]}, as step map read it): every boot of it would keep that store untouched and run the '
                   'owner\'s Data volatile. Build it with the store\'s base (build-esp.py --seed base, the daily profile\'s default; '
                   'docs/data-store.md section 9), or with --replace-data if the owner decided to start Data over')
    window = s.esp_window(record)
    if window and window > common.OLD_DARWINBOOT_WINDOW_MAX:   # the pair rule: boot_a's DarwinBoot (read from the tablet) takes it
        s.pair(s.tablet_boot_a(), record, f'{record["image"]} asks for {window >> 20} MiB')
    else:
        s.log(f'  info  {record["image"]}: RAM window {window >> 20 if window else "-"} MiB, which every DarwinBoot takes')
    image = OUT / record['image']
    if s.execute:
        s.need(image.is_file() and image.stat().st_size == common.ESP_BLOCKS * B, 'ESP image fits the exact write region')
    s.fetch(record['image'], image, record['sha256'])
    if s.write(f'{record["image"]} (default {record["default"]}, profile {record.get("profile")}) -> /dev/{esp} (LUN 0 LBA {common.ESP_FIRST}, 1 GiB)'):
        s.job('esp-write', 'write', record['image'], esp, 0, MiB, timeout=1800)
    blocks = common.ESP_BLOCKS * B // MiB
    got = s.region_sha(esp, 0, blocks, MiB, name='esp-check')
    got2 = s.region_sha(lun0, common.ESP_FIRST * B // MiB, blocks, MiB, name='esp-check-lun0')
    s.need(got == record['sha256'] and got2 == record['sha256'] if s.execute else None,
           f'ESP read back through /dev/{esp} and /dev/{lun0}: {got} / {got2} = {record["sha256"][:16]}')
    s.sim['esp'] = record['sha256']
    if s.execute:
        s.save_esp(record['image'], record['sha256'])
        # The installed ESP's seed, which build-ram-images.py and build-esp.py compare theirs with (common.installed_seed).
        publish_esp_ledger(OUT / 'installed.json', {
            'image': record['image'], 'sha256': record['sha256'], 'seed': record['seed'], 'inputs': record.get('inputs'),
            'written': time.strftime('%Y-%m-%d %H:%M:%S'),
        })


@step('esp-delta', 'maintenance, WRITE partition 37: only the MiB in which --esp differs from the installed ESP',
      writes='LUN 0 LBA 71527424-71789567, the changed MiB only')
def esp_delta(s):
    """--esp written over the installed ESP piece by piece (owner, 2026-11-14): when only files changed in place (a new kernel
    collection, ADT or menu at the same clusters), the two images differ in a few MiB, not 1 GiB. The installed ESP is
    OUT/installed.json's record; its image must be here and hash to it, and the tablet's ESP region must hash to it too (else Stop:
    use esp-final). That image is the backup of what is overwritten: stored in the backup set (re-read without cache = its
    sha256) as linux_rootfs-tail-esp, so rollback esp-final writes it back. The same gates as esp-final (the bound store, the pair
    rule). Then each run of differing MiB is fetched and written, and the whole region read back = --esp's sha256."""
    record = s.esp
    if not record:
        raise Stop('esp-delta needs --esp NEW (a build record in out/persistent)')
    refuse_placeholder_esp(record)
    old_name, old_sha = s.ledger_esp()
    if not isinstance(old_name, str) or not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_.-]*\.img', old_name):
        raise Stop('no OUT/installed.json: which ESP is installed is not known here (use esp-final)')
    old = s.esp_record(old_name)
    old_img, new_img = OUT / old_name, OUT / record['image']
    size = common.ESP_BLOCKS * B
    s.need(old is not None and old.get('sha256') == old_sha and old_img.is_file() and
           old_img.stat().st_size == size and s.sha_nocache(old_img) == old_sha,
           f'the installed ESP {old_name}: its image is here and hashes to its record ({(old or {}).get("sha256", "")[:16]})')
    s.need(new_img.is_file() and new_img.stat().st_size == size and s.sha_nocache(new_img) == record['sha256'],
           f'{record["image"]} hashes to its record ({record["sha256"][:16]})')
    lun, esp = esp_write_target(s)
    blocks = size // MiB
    now = s.region_sha(esp, 0, blocks, MiB, name='esp-now')
    s.need(now == old['sha256'] if s.execute else None, f'the tablet\'s ESP = the installed {old_name}: {now}')
    if esp_store(record):
        ok, text = bound_store(s, record)
        s.need(ok, text)
    window = s.esp_window(record)
    if window and window > common.OLD_DARWINBOOT_WINDOW_MAX:
        s.pair(s.tablet_boot_a(), record, f'{record["image"]} asks for {window >> 20} MiB')
    # the backup: the installed image itself (what every changed MiB held), in the set with its checks
    if s.execute:
        nas, _ = s.nas()
        backups = dict(s.state.get('backups', {}))
        entry = backups.get(ESP_BACKUP) or {}
        if not (entry.get('verified') and entry.get('sha256') == old['sha256']):
            if entry.get('verified'):   # never write over a verified backup of something else (review 2026-11-14)
                raise Stop('this backup set holds an ESP-region backup of another image: start a new set (--new-backup)')
            dest = nas / f'{ESP_BACKUP}.img'
            try:
                with old_img.open('rb') as source, dest.open('xb') as backup_file:
                    shutil.copyfileobj(source, backup_file, 4 * MiB)
            except FileExistsError as exc:
                raise Stop('the ESP backup file already exists without a verified receipt: start a new backup set') from exc
            except OSError as exc:
                raise Stop('could not copy the ESP backup') from exc
            again = s.sha_nocache(dest)
            s.need(again == old['sha256'], f'linux_rootfs-tail-esp: {old_name} stored in the backup set, re-read without cache: {again}')
            backups[ESP_BACKUP] = {
                'file': dest.name, 'image': old_name, 'sha256': old['sha256'], 'bytes': dest.stat().st_size, 'dev': lun,
                'skip': common.ESP_FIRST, 'count': common.ESP_BLOCKS, 'bs': B, 'verified': True, 'local': False,
                'what': f'the installed ESP ({old_name}) = the tablet\'s region, from its image',
                'time': time.strftime('%Y-%m-%d %H:%M:%S'),
            }
            s.write_manifest(nas, backups)
            s.save(backups=backups)
        else:
            s.require_backup(ESP_BACKUP, old['sha256'])
    else:
        s.log(f'  check {old_name} stored in the backup set as linux_rootfs-tail-esp (re-read without cache = its sha256)')
    runs = []
    with open(old_img, 'rb') as fa, open(new_img, 'rb') as fb:
        for i in range(blocks):
            if fa.read(MiB) != fb.read(MiB):
                if runs and runs[-1][0] + runs[-1][1] == i:
                    runs[-1][1] += 1
                else:
                    runs.append([i, 1])
    s.log(f'  info  {record["image"]} differs from {old_name} in {sum(c for _, c in runs)} MiB in {len(runs)} runs')
    work = s.dir / 'esp-delta'
    work.mkdir(exist_ok=True)
    for first, count in runs:
        piece = work / f'esp-delta-{first}.bin'
        with open(new_img, 'rb') as f:
            f.seek(first * MiB)
            piece.write_bytes(f.read(count * MiB))
        s.fetch(piece.name, piece, common.sha(piece))
        if s.write(f'{piece.name} ({count} MiB) -> /dev/{esp} at MiB {first}'):
            s.t('write', piece.name, esp, first, MiB, timeout=600)
    got = s.region_sha(esp, 0, blocks, MiB, name='esp-check')
    got2 = s.region_sha(lun, common.ESP_FIRST * B // MiB, blocks, MiB, name='esp-check-lun0')
    s.need(got == record['sha256'] and got2 == record['sha256'] if s.execute else None,
           f'ESP read back through /dev/{esp} and /dev/{lun}: {got} / {got2} = {record["sha256"][:16]}')
    s.sim['esp'] = record['sha256']
    if s.execute:
        s.save_esp(record['image'], record['sha256'])
        publish_esp_ledger(OUT / 'installed.json', {
            'image': record['image'], 'sha256': record['sha256'], 'seed': record['seed'], 'inputs': record.get('inputs'),
            'written': time.strftime('%Y-%m-%d %H:%M:%S'), 'by': f'esp-delta over {old_name}',
        })


@step('esp', 'maintenance, WRITE partition 37 (test-phase ESP)', writes='LUN 0 LBA 71527424-71789567')
def esp_step(s):
    """The ESP image (--esp, default esp-base-diag.img: default entry macos-diag) onto partition 37; read back through the
    partition and through LUN 0."""
    write_esp(s, s.a.esp)


@rollback('esp')
def esp_back(s):
    """The linux_rootfs tail as backed up (linux_rootfs-tail-esp, 1 GiB from the NAS), read back. Refused while boot_a's DarwinBoot
    would not take the backed-up ESP's RAM window (the pair rule)."""
    lun, _ = esp_write_target(s, allow_missing=True)
    entry = s.state.get('backups', {}).get(ESP_BACKUP) or {}
    image = entry.get('image')
    if image:
        try:
            record = s.esp_record(image) if re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_.-]*\.img', image) else None
        except (OSError, ValueError, TypeError):
            record = None
        s.need(isinstance(record, dict) and (record.get('image'), record.get('sha256')) == (image, entry.get('sha256')),
               'the saved rollback ESP build record is present and matches the backup')
    else:
        record = s.esp_by_sha(entry.get('sha256'))
    window = s.esp_window(record)
    if window and window > common.OLD_DARWINBOOT_WINDOW_MAX:
        s.pair(s.tablet_boot_a(), record, f'the backed-up ESP {record["image"]} asks for {window >> 20} MiB')
    if record:
        # an ESP whose default entry boots from linux_rootfs needs its root there: after rootfs-clear, rollback rootfs-clear first
        why = common.entry_uses_rootfs({'type': 'xnu', 'args': (record.get('cmdlines') or {}).get(record.get('default'), '')})
        if why:
            _, image, magic = root_manifest(s, 'linux_rootfs')
            cleared = image is None if magic is not None else bool(s.state.get('rootfs_cleared'))
            s.need(not cleared, f'the backed-up ESP {record["image"]}\'s default entry {record.get("default")} {why}, which ' +
                   ('holds no root image now: rollback rootfs-clear first' if cleared else 'still holds its root image'))
    s.restore(ESP_BACKUP, lun, common.ESP_FIRST, B)
    s.sim['esp'] = entry.get('sha256')
    if s.execute:
        if record:   # an ESP of a build record (an earlier install's): the installed seed is its seed again
            s.save_esp(record['image'], record['sha256'])
            publish_esp_ledger(OUT / 'installed.json', {
                'image': record['image'], 'sha256': record['sha256'], 'seed': record['seed'], 'inputs': record.get('inputs'),
                'written': time.strftime('%Y-%m-%d %H:%M:%S'), 'by': 'rollback esp',
            })
        else:
            s.save_esp(None, None)
            (OUT / 'installed.json').unlink(missing_ok=True)   # the region holds what it held before this install


# esp-final writes the same region as esp, so its rollback is the same (the step's own hint names it)
ROLLBACKS['esp-final'] = ROLLBACKS['esp']


@step('check', 'maintenance, read only')
def check_step(s):
    """Before leaving: root manifest block unchanged, vendor_boot_a/init_boot_a/boot_b unchanged, boot_a the old or the new
    image, the GPT the new tables and sgdisk clean, the ESP the image written, the store header in place."""
    lun0, rootfs = s.nodes['lun0'], s.nodes['rootfs']
    m = s.region_sha(rootfs, 0, 1)
    s.need(m == s.state.get('manifest_sha256') if s.execute else None, 'root manifest block unchanged')
    for key in ('vendor_boot_a', 'init_boot_a', 'boot_b'):
        got = s.region_sha(s.nodes[key], 0, s.sizes[key] // MiB, MiB, name=f'sha-{key}')
        s.need(got == s.state.get(f'{key}_sha256') if s.execute else None, f'{key} unchanged')
    got = s.region_sha(s.nodes['boot_a'], 0, s.sizes['boot_a'] // MiB, MiB, name='sha-boot_a')
    if s.execute and got == common.ANDROID_BOOT_A_SHA256:
        s.need(False, f'boot_a holds stock Android ({got[:16]}): this session is for macOS; switch to macOS first')
    s.need(got in (s.state.get('boot_a_sha256'), s.state.get('boot_a_written')) if s.execute else None, f'boot_a as expected ({got})')
    boot_now = got if s.execute else s.tablet_boot_a()
    head, tail = s.region_sha(lun0, 0, 6), s.region_sha(lun0, TAIL_LBA, 5)
    s.need((head, tail) == (s.gpt['gpt-head.bin']['sha256'], s.gpt['gpt-tail.bin']['sha256']) if s.execute else None, 'GPT = the new tables')
    v = s.shell(f'sgdisk -v /dev/{lun0}')
    s.need('No problems found' in v if v is not None else None, 'sgdisk -v clean')
    esp_now = s.tablet_esp() if not s.execute else None
    want, what, ledger = s.esp_expected()
    old_name, old_sha = s.state.get('esp_written'), s.state.get('esp_sha256')
    if (old_name or old_sha) and not s.esp_state()[1]:
        s.log(f'  info  the session state names the ESP {old_name or old_sha[:16]} of an older session: not used')
    if ledger:
        s.need(ledger[1] == want, f'installed.json ({ledger[0]}, {ledger[1][:16]}) = the ESP this backup set read ({want[:16]})')
    if want or not s.execute:
        got = s.region_sha(lun0, common.ESP_FIRST * B // MiB, 1024, MiB, name='esp-check-lun0')
        s.need(got == want if s.execute else None, f'ESP = {what}')
        esp_now = got if s.execute else esp_now
    record_now = s.esp_by_sha(esp_now) if esp_now else None
    s.pair(boot_now, record_now, 'the pair on the tablet')
    rec = record_now or (s.esp if not s.execute else None)
    if esp_store(rec):
        # the ESP's own root and store (the 27.3 line on linux_data): the manifest as map read it, the store bound and of its seed
        saved, part = s.state.get('root_manifest') or {}, esp_root_part(rec)
        digest, image, _ = root_manifest(s, part)
        if saved.get('partition') == part or not s.execute:
            s.need(digest == saved.get('sha256') if s.execute else None,
                   f'{part} block 0 (the root manifest of {rec["image"]}) as map read it or linux-data-root wrote it')
        else:
            s.log(f'  info  {part} block 0: {"SHNGROOT, " + str(image) + " bytes" if image else "no manifest"} '
                  f'(map ran without --esp {rec["image"]}: nothing to compare with)')
        if s.execute:
            s.need(image is not None, f'{part} block 0 is a root manifest (the root {rec["image"]} mounts)')
        ok, text = bound_store(s, rec)
        s.need(ok, text)
        return
    h = s.t('peek', rootfs, rel(store_new(s)), 0, 8)
    if h:
        s.log(f'  info  store header at LBA {store_new(s)}: {bytes.fromhex(h["hex"])!r}'
              f'{"" if s.state.get("store_moved") else " (not moved: the first boot starts a fresh store here)"}')


@step('maint-exit', 'maintenance -> ABL fastboot')
def maint_exit(s):
    """piano-maint fastboot: the maintenance image reboots into ABL fastboot."""
    s.log('  tablet# sync; piano-maint fastboot')
    if s.execute:
        subprocess.run(['python3', str(MAINT_SHELL), 'sync; piano-maint fastboot', '20'], capture_output=True, text=True, timeout=60)
    if not s.wait(s.serial, True, 120):
        raise Stop('not back in ABL fastboot')


def ram_test(s, image, expect_uefi, reset_after):
    """fastboot boot IMAGE -> while its UEFI runs, its DEBUG log (oem dump to our own UEFI only) -> XNU runs until its reset ->
    the loop's dump image -> the XNU log (cvp mailbox) -> back in ABL fastboot. RAM boots only, nothing is written."""
    dump = Path(s.a.dump_image)
    s.need(image.is_file(), f'{image.name} exists')
    s.need(dump.is_file(), f'dump image {dump.name} exists (build it with the patched FD: a dump image without '
                           f'firmware/patches/unixnu/0001 would boot the ESP instead of its own payload)')
    name = image.stem
    if not s.wait(s.serial, True, 240):
        raise Stop('no ABL fastboot')
    t0 = time.time()
    s.fastboot('boot', str(image), timeout=180)
    if not s.wait('piano-uefi', True, 40):
        raise Stop('our UEFI did not appear: ABL refused the image? (fastboot reboot bootloader; docs/persistent-boot.md, v2 fallback)')
    uefi_log(s, name, expect_uefi)
    s.wait('piano-uefi', False, 90)
    if not s.wait(s.serial, True, reset_after + 150):
        raise Stop(f'not back in ABL fastboot {reset_after + 150} s later (parked? power + volume-down 15-20 s)')
    if s.execute:
        took = int(time.time() - t0)
        s.log(f'  {"ok   " if reset_after <= took <= reset_after + 150 else "WARN "} back in ABL fastboot after {took} s '
              f'(the configuration it ran resets after {reset_after} s)')
    s.fastboot('boot', str(dump), timeout=180)
    if not s.wait('piano-uefi', True, 40):
        raise Stop('dump image: our UEFI did not appear')
    s.fastboot('oem', 'dump', '9cb00000', '700000', serial='piano-uefi', check=False)
    s.fastboot('get_staged', f'{name}-xnu.bin', serial='piano-uefi', check=False)
    s.log(f'  host$ python3 tooling/native/xnu-log.py decode {name}-xnu.bin > {name}-xnu.txt')
    s.log(f'  check the Data store opens at LBA {store_new(s)} (the new partition end): "NativeRamBlock: Data store state ... first LBA"')
    if s.execute:
        r = subprocess.run(['python3', str(XNU_LOG), 'decode', str(s.dir / f'{name}-xnu.bin')], capture_output=True, text=True)
        (s.dir / f'{name}-xnu.txt').write_text(r.stdout)
        for line in r.stdout.splitlines():
            if re.search(r'NativeRamBlock: Data store|NativeUfs:.*(root|window|store)|panic\(|launchd\[1\]', line):
                s.log('        | ' + line[:200])
        # state 0 = data-persist=0 (no store: the precedence image); 4 = refused, first LBA 0 (a failure worth stopping on);
        # 7 = another seed's store, kept (the store guard, docs/data-store.md): opened at its place, not used
        lbas = re.findall(r'Data store state [1-47] .*?first LBA (\d+)', r.stdout)
        if lbas:
            s.need(all(int(x) == store_new(s) for x in lbas), f'the Data store opened at LBA {lbas[-1]} = {store_new(s)}')
        else:
            s.log('  WARN  no "Data store state" line in the XNU log (store off, or the log ring lost it)')
    s.wait(s.serial, True, 120)


def uefi_log(s, name, expect_uefi):
    """While our UEFI's fastboot is there: its DEBUG log (oem dump to our own UEFI only) into session/NAME-uefi.bin, checked for
    EXPECT_UEFI once UniXNU has logged its configuration volume."""
    # The DEBUG log is dumped repeatedly: right after the UEFI's fastboot appears, UniXNU has not read its configuration yet (seen
    # 2026-11-11: only the UNIXNURAMDISK lines). Until the expected line shows, or the UEFI is gone (DarwinBoot has taken over).
    lines = []
    for attempt in range(25 if s.execute else 1):
        try:   # short: the UEFI may leave (DarwinBoot takes over) while a command runs, and fastboot then hangs
            s.fastboot('oem', 'dump', 'D7F00000', '100000', serial='piano-uefi', check=False, timeout=15)
            s.fastboot('get_staged', f'{name}-uefi.bin', serial='piano-uefi', check=False, timeout=15)
        except subprocess.TimeoutExpired:
            s.log('        (the UEFI left during the dump)')
            break
        if not s.execute:
            break
        path = s.dir / f'{name}-uefi.bin'
        raw = path.read_bytes() if path.is_file() else b''
        got = [m.decode(errors='replace') for m in re.findall(rb'UNIXNU[A-Z]*: [ -~]{0,200}', raw)]
        if len(got) >= len(lines):
            lines = got
        if any('config: volume' in line for line in lines) or not s.wait('piano-uefi', True, 1):
            break
        time.sleep(0.5)
    if s.execute:
        for line in lines[:60]:
            s.log('        | ' + line)
        if any('config: volume' in line for line in lines):
            s.need(any(expect_uefi in line for line in lines), f'UEFI log has "{expect_uefi}"')
        elif lines:
            s.log('  WARN  the UEFI left before UniXNU logged its configuration volume: judged by the run below')
        else:
            s.log('  WARN  the UEFI DEBUG log could not be read (the UEFI was gone before the dump): judged by the run below')
    else:
        s.log(f'  check {name}-uefi.bin has "{expect_uefi}"')
    return lines


@step('ram-esp-test', 'ABL fastboot, RAM boot (no writes)')
def ram_esp_test(s):
    """The flashed boot path from RAM: boot-piano-esp-test-v2.img (kernel field, no payload) must load the ESP's configuration
    from UFS (UEFI log: config: volume VenHw(<LUN 0>)/HD(37,GPT,<esp guid>,...)) and boot it until its 240 s reset."""
    guid = s.gpt['esp_guid'] if s.gpt else '<esp guid>'
    ram_test(s, OUT / 'boot-piano-esp-test-v2.img', f'config: volume VenHw({UFS_LUN0_VENDOR})/HD(37,GPT,{guid}', s.esp_reset_after())


@step('ram-v4-signed', 'ABL fastboot, RAM boot (no writes)')
def ram_v4_signed(s):
    """The exact boot_a bytes from RAM (ABL takes vendor_boot_a and init_boot_a from the partitions). If ABL refuses a v4 image
    for fastboot boot: fastboot reboot bootloader; boot-a with --boot-image boot-piano-esp-test-v2-signed.img (docs)."""
    guid = s.gpt['esp_guid'] if s.gpt else '<esp guid>'
    ram_test(s, OUT / s.a.boot_image, f'config: volume VenHw({UFS_LUN0_VENDOR})/HD(37,GPT,{guid}', s.esp_reset_after())


@step('ram-precedence', 'ABL fastboot, RAM boot (no writes)')
def ram_precedence(s):
    """A dev RAM image built with the patched FD must still boot its own payload with the ESP present (UEFI log: config: volume
    VenHw(A9C6827C-...), UniXNURamDiskDxe's RAM disk). This is the RAM-boot rollback path."""
    image = Path(s.a.dev_image)
    reset = 45
    if image.is_file():
        m = re.search(rb'piano-reset-after=(\d+)', image.read_bytes())
        reset = int(m.group(1)) if m else 45
    ram_test(s, image, f'config: volume VenHw({RAM_PAYLOAD_VENDOR})', reset)


@step('ram-boot-a', 'ABL fastboot, RAM boot of --boot-image (no writes); the installed ESP boots and stays up')
def ram_boot_a(s):
    """The exact bytes of a new boot_a image (--boot-image) from RAM, before boot-a writes them: ABL takes the image, our UEFI
    loads the configuration of the ESP on the tablet from partition 37 (UEFI log: config: volume VenHw(<LUN 0>)/HD(37,GPT,...)),
    DarwinBoot boots its default entry with this FD. The installed daily ESP does not reset: the run is the installed system's
    normal boot (the owner's Data, data-persist=2), judged on the USB console (usb-console.py --capture), and left with the
    console's 'reset fastboot'. Host-side: the image is a signed one of boot.json/boot-v*.json, and its DarwinBoot takes the RAM
    window of the ESP on the tablet (the state's)."""
    image, entry, selector = signed_boot_image(s)
    esp_sha = s.esp_state()[1] or s.ledger_esp()[1]
    esp = s.esp_by_sha(esp_sha) if esp_sha else None
    if selector:
        s.need(bool(esp and s.esp_window(esp) is not None), 'the installed ESP has a build record and known window for selector R1')
    else:
        esp = esp or s.esp_record(s.esp_state()[0] or s.a.esp)
    window = s.esp_window(esp)
    s.need(bool(entry) and (window or 0) <= entry['fd_bound'],
           f'the ESP on the tablet ({esp["image"] if esp else "unknown"}, RAM window {window >> 20 if window else "-"} MiB) boots with this FD')
    guid = s.gpt['esp_guid'] if s.gpt else '<esp guid>'
    if not s.wait(s.serial, True, 240):
        raise Stop('no ABL fastboot (from the installed system: usb-console.py --send "reset fastboot" --capture 5)')
    abl_check(s)
    if selector:
        s.log(f'  R1 inputs: boot SHA-256 {entry["sha256"]}, installed ESP SHA-256 {esp_sha}')
        s.log('  R1: stop the UEFI countdown before launching XNU, or hold volume-down for the return-to-ABL case')
    s.fastboot('boot', str(image), timeout=180)
    if selector:
        return   # the operator observes the menu or return to ABL and records the R1 result
    if not s.wait('piano-uefi', True, 40):
        raise Stop('our UEFI did not appear: ABL refused the image? (fastboot reboot bootloader)')
    lines = uefi_log(s, image.stem, f'config: volume VenHw({UFS_LUN0_VENDOR})/HD(37,GPT,{guid}')
    if s.execute and not any('config: volume' in line for line in lines):
        s.log('  WARN  no configuration volume in the UEFI log: judge the run by the USB console alone')
    s.log(f'  check the USB console (usb-console.py --capture 400, started before this step): "NativeRamBlock: RAM window ... '
          f'({window >> 20 if window else 256} MiB)", "Data store state 2 ... first LBA {store_new(s)}", '
          '"piano-boot-guard: healthy after 180 s, restart reason normal"; then usb-console.py --send "reset fastboot" --capture 5')


def need_known_pair(s, vendor_boot, init_boot, what):
    """vendor_boot_a + init_boot_a must be one known slot-A pair (common.slot_a_pairs: the Ubuntu-era pair of macos-set-v5, or
    Android's with the stock or the Magisk init_boot of the T-16 switcher's resting state)."""
    name = common.slot_a_pair_name(vendor_boot, init_boot) if s.execute else None
    known = ', '.join(f'{v[:8]}+{i[:8]} {n}' for (v, i), n in common.slot_a_pairs().items())
    s.need(name is not None if s.execute else None,
           f'{what}: vendor_boot_a/init_boot_a {(vendor_boot or "?")[:16]}/{(init_boot or "?")[:16]} = a known slot-A pair '
           f'({name or "UNKNOWN"}; known: {known})')
    return name


def signed_boot_image(s):
    image = OUT / s.a.boot_image
    entry = s.boot['signed'].get(s.a.boot_image) or {}
    digest = entry.get('sha256')
    data = image.read_bytes() if image.is_file() and image.stat().st_size == common.BOOT_PARTITION_BYTES else b''
    s.need(bool(data and digest and hashlib.sha256(data).hexdigest() == digest),
           f'{image.name} is a partition-sized signed image matching its boot.json/boot-v*.json SHA-256')
    return image, entry, SELECTOR_TAG in data


def require_abl_check(s):
    values = s.state.get('abl') or {}
    s.need(all(values.get(k) == v for k, v in ABL_EXPECT.items() if k != 'slot-successful:a') and
           values.get('slot-successful:a') in ('yes', 'no') if s.execute else None,
           'run abl-check before maintenance to verify unlocked ABL, slot A, battery and boot_a size')
    return values.get('slot-successful:a')


def map_boot_a(s):
    mapped = map_nodes(s)
    if s.execute:
        node = (mapped or {}).get('boot_a', '').split()
        s.need(len(node) == 3 and re.fullmatch(r'sd[a-z]+[1-9][0-9]*', node[0]) and
               node[1:] == [str(common.BOOT_A_START_512), str(common.BOOT_A_SIZE_512)] and mapped.get('mounted') == '0',
               'boot_a has the expected partition geometry and UFS is unmounted')
    return s.nodes['boot_a']


def check_boot_image_pair(s, sha, what, *, require_esp=False):
    """Before boot_a gets the contents SHA: the ESP on the tablet (read from it) must boot with their DarwinBoot (the pair rule).
    An FD whose DarwinBoot takes every window needs no read; Ubuntu's boot_a boots no ESP."""
    name, bound = s.boot_identity(sha)
    if not require_esp and (sha == common.BOOT_A_SHA256 or (bound and bound >= common.DARWIN_WINDOW_MAX)):
        s.log(f'  info  {what}: {name} (DarwinBoot window up to {bound >> 20 if bound else "-"} MiB): every ESP\'s window boots')
        return
    esp_sha = s.tablet_esp()
    record = s.esp_by_sha(esp_sha) if esp_sha else None
    if record is None:
        if require_esp:
            s.need(False, f'{what}: the live ESP has no matching build record')
        s.log(f'  info  {what}: the ESP region ({esp_sha and esp_sha[:16]}) is no ESP of a build record here: nothing to compare')
        return
    if require_esp:
        s.need(s.esp_window(record) is not None, f'{what}: the ESP RAM window is known')
    s.pair(sha, record, what)
    return record


@step('boot-a', 'maintenance, WRITE boot_a by dd (slot bits untouched)', writes='boot_a (LUN 4)')
def boot_a_step(s):
    """boot_a = the signed image (--boot-image: a signed image of boot.json or boot-v*.json; the signed v2 test image is the
    fallback), written by dd from the maintenance image so slot A's successful bit and retry count stay as they are. Read back
    whole. Refused when the ESP on the tablet asks for a RAM window this image's DarwinBoot does not take (the pair rule)."""
    image, entry, selector = signed_boot_image(s)
    signed = entry.get('sha256')
    if selector:
        require_abl_check(s)
    boot_a = map_boot_a(s)
    esp = check_boot_image_pair(s, signed or f'planned:{s.a.boot_image}', f'{image.name} with the ESP on the tablet',
                                require_esp=selector)
    if selector:
        s.need(s.a.selector_r1 == [signed, esp['sha256']] if esp else False,
               'operator R1 pass names the exact signed selector and live ESP SHA-256 values (--selector-r1)')
    now = s.region_sha(boot_a, 0, s.sizes['boot_a'] // MiB, MiB, name='sha-boot_a')
    if s.execute and now == common.ANDROID_BOOT_A_SHA256:
        s.need(False, f'boot_a holds stock Android ({now[:16]}): switch to macOS first (piano-switch), then run boot-a')
    got_pair = [s.region_sha(s.nodes[key], 0, s.sizes[key] // MiB, MiB, name=f'sha-{key}') for key in ('vendor_boot_a', 'init_boot_a')]
    need_known_pair(s, got_pair[0], got_pair[1], 'boot-a (ABL pairs it with boot_a)')
    if selector and s.execute:
        s.need(got_pair[0] == common.ANDROID_VENDOR_BOOT_SHA256,
               'selector boot-a requires the existing Android vendor_boot_a and a known Android init_boot_a')
        for key, digest in zip(('vendor_boot_a', 'init_boot_a'), got_pair):
            saved = s.state.get('backups', {}).get(key, {})
            s.need(saved.get('verified') is True and saved.get('sha256') == digest,
                   f'{key} matches the verified companion SHA-256 recorded with the boot_a backup')
        s.need(any(e.get('sha256') == now for e in s.boot['signed'].values()), 'selector replaces a known signed macOS boot_a')
        s.pair(now, esp, 'the boot_a being replaced remains compatible for rollback')
    s.require_backup('boot_a', now if s.execute else None)
    s.require_backup('boot_b')
    s.fetch('boot.img', image, signed or '<signed sha256>')
    if selector and s.execute:
        # Keep the selector recovery gate even if the partition write or read-back is interrupted.
        s.save(selector_write_sha256=signed)
    if s.write(f'{image.name} -> /dev/{boot_a} ({common.BOOT_PARTITION_BYTES} bytes)'):
        s.t('write', 'boot.img', boot_a, 0, MiB, timeout=600)
    got = s.region_sha(boot_a, 0, s.sizes['boot_a'] // MiB, MiB, name='boot_a-check')
    s.need(got == signed if s.execute else None, f'boot_a read back {got} = {signed and signed[:16]}')
    h = s.t('peek', boot_a, 0, 0, 8)
    s.need(bytes.fromhex(h['hex']) == b'ANDROID!' if h else None, 'boot_a starts with ANDROID!')
    s.sim['boot_a'] = signed or f'planned:{s.a.boot_image}'
    if s.execute:
        s.save(boot_a_written=signed)


@rollback('boot-a')
def boot_a_back(s):
    """boot_a as backed up (the verified backup boot_a of this backup set: Ubuntu's 389d4271 when the install started, the
    image of before in a later set), read back. Refused while the ESP on the tablet asks for a RAM window the backup's DarwinBoot
    does not take: rollback esp-final first (the pair rule)."""
    selector = bool(s.state.get('selector_write_sha256'))
    if selector:
        require_abl_check(s)
    boot_a = map_boot_a(s)
    entry = s.state.get('backups', {}).get('boot_a') or {}
    if entry.get('sha256'):
        check_boot_image_pair(s, entry['sha256'], f'the boot_a backup ({s.boot_identity(entry["sha256"])[0]}) with the ESP on the tablet',
                              require_esp=selector)
    if selector and s.execute:
        for key in ('vendor_boot_a', 'init_boot_a'):
            got = s.region_sha(s.nodes[key], 0, s.sizes[key] // MiB, MiB, name=f'sha-{key}')
            saved = s.state['backups'].get(key, {}).get('sha256')
            s.need(got == saved and saved is not None, f'{key} still matches the companion image backed up with boot_a')
    s.restore('boot_a', boot_a, 0, MiB)
    s.sim['boot_a'] = entry.get('sha256')
    if s.execute:
        s.save(boot_a_written=None, boot_a_sha256=entry['sha256'], selector_write_sha256=None)


@step('esp-final', 'maintenance, WRITE partition 37 (daily-use ESP)', writes='LUN 0 LBA 71527424-71789567')
def esp_final(s):
    """Optional: the ESP image whose default entry is macos (--esp-final, default esp-base-macos.img), as step esp."""
    write_esp(s, s.a.esp_final)


def gpt_set_attr_bit(blob, blob_lba, header_lba, number, bit, bs=B):
    """Return a copy of blob (bs-byte blocks starting at LBA blob_lba) with attribute bit `bit` set in partition entry `number`
    (1-based) of the GPT whose header is at LBA header_lba, and that header's entry-array CRC and header CRC recomputed. Nothing else
    changes: no protective MBR, no other header field, no other entry (sgdisk -A rewrites the protective MBR on save, 2026-11-20)."""
    import zlib
    out = bytearray(blob)
    h = (header_lba - blob_lba) * bs
    if out[h:h + 8] != b'EFI PART':
        raise Stop(f'no GPT header at LBA {header_lba}')
    hsize, = struct.unpack_from('<I', out, h + 12)
    entries_lba, count, esize = struct.unpack_from('<QII', out, h + 72)
    e = (entries_lba - blob_lba) * bs
    if not (0 < number <= count) or e < 0 or e + count * esize > len(out):
        raise Stop(f'entry {number} or the entry array (LBA {entries_lba}, {count} x {esize}) is outside the copy')
    a = e + (number - 1) * esize + 48
    attrs, = struct.unpack_from('<Q', out, a)
    struct.pack_into('<Q', out, a, attrs | (1 << bit))
    struct.pack_into('<I', out, h + 88, zlib.crc32(bytes(out[e:e + count * esize])) & 0xffffffff)
    struct.pack_into('<I', out, h + 16, 0)
    struct.pack_into('<I', out, h + 16, zlib.crc32(bytes(out[h:h + hsize])) & 0xffffffff)
    return bytes(out)


def gpt_backup_header_with(header_block, entries):
    """The backup GPT header block with its entry-array CRC set from `entries` and its header CRC recomputed (nothing else)."""
    import zlib
    out = bytearray(header_block)
    if out[:8] != b'EFI PART':
        raise Stop('no backup GPT header')
    hsize, = struct.unpack_from('<I', out, 12)
    struct.pack_into('<I', out, 88, zlib.crc32(bytes(entries)) & 0xffffffff)
    struct.pack_into('<I', out, 16, 0)
    struct.pack_into('<I', out, 16, zlib.crc32(bytes(out[:hsize])) & 0xffffffff)
    return bytes(out)


def lun4_layout(s, number):
    """boot_a's LUN: disk node, size in blocks, and the backup copy's layout read from the verified backups (the backup header is the
    last LBA; its entry array can start BEFORE the 5 backed-up LBAs: on piano LUN 4 it is at total-7, 3 blocks)."""
    old_p = (s.dir / 'lun4-gpt-primary.img').read_bytes()
    old_b = (s.dir / 'lun4-gpt-backup.img').read_bytes()
    bh = old_b[4 * B:5 * B]
    ph = old_p[B:2 * B]
    pe, pc, ps = struct.unpack_from('<QII', ph, 72)
    my, alt = struct.unpack_from('<QQ', bh, 24)
    be, bc, bs_ = struct.unpack_from('<QII', bh, 72)
    return old_p, old_b, bh, (pe, pc, ps), (my, alt), (be, bc, bs_)


def slot_crc_layout(primary, backup, total, number):
    """Validate both GPT headers and locate the exact boot_a attribute and backup entry array."""
    if len(primary) != 6 * B or len(backup) != 5 * B:
        raise Stop('LUN 4 GPT backups have the wrong size')
    ph, bh = primary[B:2 * B], backup[-B:]
    for header, at, other in ((ph, 1, total - 1), (bh, total - 1, 1)):
        sig, rev, size, crc, reserved, current, alternate = struct.unpack_from('<8sIIIIQQ', header)
        if ((sig, rev, size, reserved, current, alternate) != (b'EFI PART', 0x10000, 92, 0, at, other) or
                zlib.crc32(header[:16] + bytes(4) + header[20:92]) != crc):
            raise Stop('LUN 4 GPT header geometry or CRC is invalid')
    pe, count, size, crc = struct.unpack_from('<QIII', ph, 72)
    be, backup_count, backup_size, backup_crc = struct.unpack_from('<QIII', bh, 72)
    first, last = struct.unpack_from('<QQ', ph, 40)
    nblk = (count * size + B - 1) // B
    if (ph[40:72] != bh[40:72] or (pe, size) != (2, 128) or (count, size, crc) != (backup_count, backup_size, backup_crc) or
            not (0 < number <= count and 1 <= nblk <= 4 and pe + nblk <= first <= last < be <= total - 1 - nblk)):
        raise Stop('LUN 4 GPT copies disagree or the entry arrays are outside their reserved regions')
    entries = primary[2 * B:2 * B + count * size]
    if zlib.crc32(entries) != crc:
        raise Stop('LUN 4 primary entry array CRC is invalid')
    entry = entries[(number - 1) * size:number * size]
    start, end = struct.unpack_from('<QQ', entry, 32)
    name = 'boot_a'.encode('utf-16-le').ljust(72, b'\0')
    if (not any(entry[:16]) or entry[56:] != name or
            start * (B // 512) != common.BOOT_A_START_512 or (end - start + 1) * (B // 512) != common.BOOT_A_SIZE_512 or
            not first <= start <= end <= last):
        raise Stop('LUN 4 GPT entry does not describe the exact boot_a partition')
    return bh, entries, be, nblk


@step('slot-success-crc', 'maintenance, WRITE LUN 4 GPT (boot_a attribute bit 54 and the two CRCs only, both copies)',
      writes='LUN 4 GPT: backup entry array + backup header, then primary header + entries (bit 54 of boot_a and CRCs only)')
def slot_success_crc(s):
    """Like slot-success, without sgdisk (sgdisk -A rewrites the protective MBR and its rollback misses the backup entry array, which
    on LUN 4 starts 2 blocks before the 5 backed-up LBAs; 2026-11-20). From the verified backups: bit 54 of boot_a's entry set in the
    primary entry array, its CRC and the primary header CRC recomputed; the backup entry array = the new primary entries, the backup
    header's two CRCs recomputed. Written backup entries, backup header, then primary (LBA 1-5), each read back against the computed
    bytes; the protective MBR (LBA 0) is never written. Never set_active."""
    if require_abl_check(s) == 'yes' and s.execute:
        s.log('  info  slot A is already marked successful: nothing to do')
        return
    boot_a = map_boot_a(s)
    if s.execute:
        now = s.tablet_boot_a()
        written = s.state.get('boot_a_written')
        original = s.state.get('boot_a_sha256')
        s.need(bool(original) and now is not None and now in (original, written),
               'slot-success-crc: boot_a still matches the mapped or verified written image')
        s.require_backup('boot_a', None if now == written else now)
    disk = re.sub(r'\d+$', '', boot_a)
    part = s.shell(f'cat /sys/class/block/{boot_a}/partition')
    number = int(part.strip().splitlines()[-1]) if part else 0
    s.shell(f'sgdisk -i {number or "<n>"} /dev/{disk}')
    head_sha = s.backup('lun4-gpt-primary', disk, 0, 6, B, f'{disk} LBA 0-5 (boot_a\'s LUN, primary GPT)')
    blocks = s.shell(f'blockdev --getsize64 /dev/{disk}')
    total = int(blocks.strip().splitlines()[-1]) // B if blocks else 0
    tail_sha = s.backup('lun4-gpt-backup', disk, total - 5 if total else '<last-5>', 5, B, f'{disk} last 5 LBAs (backup GPT)')
    if not s.execute:
        s.log(f'  WRITE computed: backup entries (from its header), backup header (last LBA), primary LBA 1-5; bit 54 of entry <n> + CRCs')
        return
    old_p, old_b = ((s.dir / f'lun4-gpt-{name}.img').read_bytes() for name in ('primary', 'backup'))
    for name, data, digest in (('primary', old_p, head_sha), ('backup', old_b, tail_sha)):
        s.need(hashlib.sha256(data).hexdigest() == digest, f'local LUN 4 {name} GPT copy matches the verified backup')
    bh, entries, be, nblk = slot_crc_layout(old_p, old_b, total, number)
    entries_sha = s.backup('lun4-gpt-backup-entries', disk, be, nblk, B, f'{disk} LBA {be}+{nblk} (backup entry array, as found)')
    old_entries = (s.dir / 'lun4-gpt-backup-entries.img').read_bytes()
    s.need(hashlib.sha256(old_entries).hexdigest() == entries_sha and old_entries[:len(entries)] == entries,
           'LUN 4 primary and backup GPT entry arrays match their verified backups')
    new_p = gpt_set_attr_bit(old_p, 0, 1, number, 54)
    if new_p == old_p:
        s.log('  info  boot_a GPT bit 54 is already set in both copies')
        return
    new_entries = new_p[2 * B:2 * B + len(entries)]
    index = number - 1
    allowed_p = set(range(B + 16, B + 20)) | set(range(B + 88, B + 92)) | set(range(2 * B + index * 128 + 48, 2 * B + index * 128 + 56))
    diff_p = {i for i in range(len(old_p)) if old_p[i] != new_p[i]}
    s.need(diff_p and diff_p <= allowed_p, f'computed primary: {len(diff_p)} bytes differ, all in entry {number}\'s attributes and the '
           f'two CRCs (protective MBR untouched)')
    new_bh = gpt_backup_header_with(bh, new_entries)
    new_be = new_entries + old_entries[len(entries):]  # keep the backup array's own sector padding
    pieces = (('lun4-gpt-backup-entries-bit54', new_be, be), ('lun4-gpt-backup-header-bit54', new_bh, total - 1),
              ('lun4-gpt-primary-bit54', new_p[B:], 1))
    for key, data, seek in pieces:
        path = s.dir / f'{key}.img'
        path.write_bytes(data)
        digest = hashlib.sha256(data).hexdigest()
        s.serve({f'{key}.img': path})
        if s.write(f'{key} -> /dev/{disk} at block {seek} of {B} bytes ({len(data) // B} blocks)'):
            s.job(f'restore-{key}', 'restore', f'{key}.img', disk, seek, B, s.a.http_port, timeout=3600)
        got = s.region_sha(disk, seek, len(data) // B, B, name=f'check-{key}')
        s.need(got == digest, f'{key} written: read back {got[:16]} = computed {digest[:16]}')
    v = s.shell(f'partx -u /dev/{disk}; sgdisk -A {number}:show /dev/{disk}; sgdisk -v /dev/{disk}')
    s.need('No problems found' in (v or '') and 'ERROR' not in (v or '') and "don't match" not in (v or ''),
           'sgdisk -v: both headers and both partition tables OK')
    attrs = int.from_bytes(new_p[2 * B + index * 128 + 48:2 * B + index * 128 + 56], 'little')
    s.need(attrs >> 54 & 1 == 1, f'boot_a attributes {attrs:#x}: bit 54 set')
    s.save(slot_success_written=True)


@step('lun4-backup-entries-repair', 'maintenance, WRITE LUN 4 backup GPT entry array (= the verified primary entries)',
      writes='LUN 4 backup entry array (3 blocks before the backed-up 5)')
def lun4_backup_entries_repair(s):
    """Repair after the 2026-11-20 13:5x slot-success rollback: sgdisk had written the backup entry array at LBA total-7..total-5, the
    rollback restored only total-5..total-1, so the backup table no longer matches its header CRC. The original backup entries equal
    the primary entries (the backed-up backup header's entry CRC = crc32(primary entries)): write the primary entry array from the
    verified primary backup over the backup entry array (after a backup of what is there now), read back, sgdisk -v clean."""
    boot_a = s.nodes['boot_a']
    disk = re.sub(r'\d+$', '', boot_a)
    blocks = s.shell(f'blockdev --getsize64 /dev/{disk}')
    total = int(blocks.strip().splitlines()[-1]) // B if blocks else 0
    s.require_backup('lun4-gpt-primary')
    s.require_backup('lun4-gpt-backup')
    if not s.execute:
        s.log('  WRITE primary entries -> backup entry array LBA (from the backup header)')
        return
    import zlib
    old_p, old_b, bh, (pe, pc, ps), (my, alt), (be, bc, bs_) = lun4_layout(s, 0)
    nblk = (pc * ps + B - 1) // B
    entries = old_p[pe * B:pe * B + pc * ps]
    bcrc, = struct.unpack_from('<I', bh, 88)
    s.need(pe == 2 and (pc, ps) == (bc, bs_) and my == total - 1 and alt == 1 and be + nblk <= total - 1,
           f'LUN 4 GPT layout: backup header LBA {my} of {total}, backup entries LBA {be} ({nblk} blocks)')
    s.need(bcrc == zlib.crc32(entries) & 0xffffffff, f'backup header entry CRC {bcrc:#x} = crc32(primary entries): the original backup '
           f'entries are the primary entries')
    s.backup('lun4-gpt-backup-entries-before-repair', disk, be, nblk, B, f'{disk} LBA {be}+{nblk} (backup entry array before repair)')
    data = old_p[pe * B:(pe + nblk) * B]
    key = 'lun4-gpt-backup-entries-repair'
    path = s.dir / f'{key}.img'
    path.write_bytes(data)
    digest = hashlib.sha256(data).hexdigest()
    s.serve({f'{key}.img': path})
    if s.write(f'{key} -> /dev/{disk} at block {be} of {B} bytes ({nblk} blocks)'):
        s.job(f'restore-{key}', 'restore', f'{key}.img', disk, be, B, s.a.http_port, timeout=3600)
    got = s.region_sha(disk, be, nblk, B, name=f'check-{key}')
    s.need(got == digest, f'{key} written: read back {got[:16]} = primary entries {digest[:16]}')
    v = s.shell(f'partx -u /dev/{disk}; sgdisk -v /dev/{disk}')
    s.need('No problems found' in (v or '') and 'ERROR' not in (v or '') and "don't match" not in (v or ''),
           'sgdisk -v: both headers and both partition tables OK')


@step('slot-success', 'maintenance, WRITE LUN 4 GPT (boot_a attribute bit 54 only)', writes='LUN 4 GPT entry of boot_a')
def slot_success(s):
    """Only when abl-check found slot-successful:a = no: set bit 54 of boot_a's GPT entry (piano-slot-success's single-bit
    write), after verified NAS backups of both GPT copies of boot_a's LUN. Read back: the new primary copy may differ from its
    backup only in that entry's attribute field and the two CRCs. Never set_active."""
    raise Stop('slot-success (sgdisk -A) is retired: sgdisk rewrites LUN 4\'s protective MBR and its rollback misses the backup entry '
               'array (2026-11-20); use slot-success-crc')
    if s.execute and (s.state.get('abl') or {}).get('slot-successful:a') == 'yes':
        s.log('  info  slot A is already marked successful: nothing to do')
        return
    boot_a = s.nodes['boot_a']
    disk = re.sub(r'\d+$', '', boot_a)
    part = s.shell(f'cat /sys/class/block/{boot_a}/partition')
    number = int(part.strip().splitlines()[-1]) if part else 0
    s.shell(f'sgdisk -i {number or "<n>"} /dev/{disk}')
    s.backup('lun4-gpt-primary', disk, 0, 6, B, f'{disk} LBA 0-5 (boot_a\'s LUN, primary GPT)')
    blocks = s.shell(f'blockdev --getsize64 /dev/{disk}')
    total = int(blocks.strip().splitlines()[-1]) // B if blocks else 0
    s.backup('lun4-gpt-backup', disk, total - 5 if total else '<last-5>', 5, B, f'{disk} last 5 LBAs (backup GPT)')
    if s.write(f'sgdisk -A {number or "<n>"}:set:54 /dev/{disk} (boot_a successful)'):
        s.shell(f'sgdisk -A {number}:set:54 /dev/{disk}')
        s.save(slot_success_written=True)
    s.shell(f'sgdisk -A {number or "<n>"}:show /dev/{disk}; sgdisk -v /dev/{disk}')
    if s.execute:
        s.t('drop-caches')
        n, _ = s.receive(disk, 0, 6, B, [s.dir / 'lun4-gpt-primary-after.bin'])
        old, new = (s.dir / 'lun4-gpt-primary.img').read_bytes(), (s.dir / 'lun4-gpt-primary-after.bin').read_bytes()
        index = number - 1
        allowed = set(range(B + 16, B + 20)) | set(range(B + 88, B + 92)) | set(range(2 * B + index * 128 + 48, 2 * B + index * 128 + 56))
        diff = [i for i in range(len(old)) if old[i] != new[i]]
        s.need(n == 6 * B and diff and set(diff) <= allowed, f'LUN 4 primary GPT: {len(diff)} bytes changed, all in entry {number}\'s '
               f'attributes and the CRCs')
        attrs = int.from_bytes(new[2 * B + index * 128 + 48:2 * B + index * 128 + 56], 'little')
        s.need(attrs >> 54 & 1 == 1, f'boot_a attributes {attrs:#x}: bit 54 set')


@rollback('slot-success')
def slot_back(s):
    """LUN 4's GPT copies as backed up (lun4-gpt-backup, then lun4-gpt-primary), read back."""
    map_nodes(s)
    disk = re.sub(r'\d+$', '', s.nodes['boot_a'])
    e = s.require_backup('lun4-gpt-backup')
    s.restore('lun4-gpt-backup', disk, (e or {}).get('skip', '<last-5>'), B)
    s.restore('lun4-gpt-primary', disk, 0, B)
    s.shell(f'partx -u /dev/{disk}; sgdisk -v /dev/{disk}')


@rollback('slot-success-crc')
def slot_crc_back(s):
    """LUN 4's GPT as backed up by slot-success-crc: the backup entry array (lun4-gpt-backup-entries, before the 5 LBAs), the backup
    copy's 5 LBAs (lun4-gpt-backup), then the primary (lun4-gpt-primary); each read back."""
    map_nodes(s)
    disk = re.sub(r'\d+$', '', s.nodes['boot_a'])
    for key in ('lun4-gpt-backup-entries', 'lun4-gpt-backup'):
        e = s.require_backup(key)
        s.restore(key, disk, (e or {}).get('skip', '<lba>'), B)
    s.restore('lun4-gpt-primary', disk, 0, B)
    s.shell(f'partx -u /dev/{disk}; sgdisk -v /dev/{disk}')


@step('abl-final', 'ABL fastboot, read only')
def abl_final(s):
    """Before the first boot from boot_a: slot A current, successful and bootable."""
    for var, want in (('is-userspace', 'no'), ('unlocked', 'yes'), ('current-slot', 'a'),
                      ('slot-successful:a', 'yes'), ('slot-unbootable:a', 'no')):
        out = s.fastboot('getvar', var, check=False)
        m = re.search(rf'{re.escape(var)}:\s*(\S+)', out or '')
        s.need((m and m.group(1)) == want if s.execute else None, f'{var} = {want}')
    s.fastboot('getvar', 'slot-retry-count:a', check=False)


@step('reboot', 'ABL fastboot -> slot A (macOS)')
def reboot(s):
    """fastboot reboot: ABL boots slot A, now BootShim + FD; UniXNU loads the ESP's default entry after 3 s."""
    s.fastboot('reboot')


# ------------------------------------------------------------------------------------------------------------------------
# linux_rootfs once 27.0.1 is retired (docs/persistent-boot.md section 13): a verified backup of the whole partition, then a discard.
# The partition is taken from the map (node, first LBA, size), never from the GPT of today, so a later layout keeps working.

ROOTFS_KEY = 'linux_rootfs'


def rootfs_target(s):
    """linux_rootfs as mapped: (node, first LBA, blocks, bs, count). bs is 1 MiB when the partition is a whole number of MiB (else
    4096); the node must be a partition of LUN 0 that overlaps neither linux_data nor the ESP."""
    node, start, blocks = part_geometry(s, ROOTFS_KEY)
    lun0 = s.nodes.get('lun0')
    if s.execute:
        s.need(bool(node) and blocks > 0, f'linux_rootfs found: /dev/{node}, LBA {start}, {blocks} blocks')
        s.need(node != lun0 and re.fullmatch(re.escape(lun0 or '?') + r'\d+', node or '') is not None,
               f'/dev/{node} is a partition of LUN 0 /dev/{lun0}, not the disk')
        for other in ('linux_data', 'esp'):
            onode, ostart, oblocks = part_geometry(s, other)
            s.need(onode != node and (not oblocks or ostart + oblocks <= start or start + blocks <= ostart),
                   f'/dev/{node} is not {other} (/dev/{onode}, LBA {ostart}+{oblocks}) and does not overlap it')
    else:
        blocks = blocks or (common.ROOTFS_NEW_LAST - common.ROOTFS_FIRST + 1)
    total = blocks * B
    bs = MiB if total % MiB == 0 else B
    return node, start, blocks, bs, total // bs


def rootfs_pieces(s, count, bs):
    per = max(1, s.a.rootfs_piece_mib * MiB // bs)
    return [(i, skip, min(per, count - skip)) for i, skip in enumerate(range(0, count, per))]


@step('rootfs-backup', 'maintenance, read only on the tablet; writes the backup of the whole linux_rootfs (PIANO_BACKUP_DIR)')
def rootfs_backup(s):
    """A verified backup of the whole linux_rootfs (the 27.0.1 root image and its Data store; about 59 GiB), before rootfs-clear.
    The partition as mapped, in pieces of --rootfs-piece-mib (default 4096 MiB) into PIANO_BACKUP_DIR/<set>/linux_rootfs/, each
    gzip-compressed on the host (--rootfs-compress none: raw). The checks stay exact, on the raw bytes: (1) the tablet's own
    sha256 of the piece read from the medium (page cache dropped); (2) the sha256 of the bytes as they arrive, before they are
    compressed; (3) the stored file read back without the page cache (F_NOCACHE) and inflated: its sha256 is (1). The compressed
    file's own sha256 is recorded too (SHA256SUMS), so rootfs-clear and the rollback can recheck the copy without inflating it.
    At the end every piece is read back once more and the whole partition's sha256 is taken over the inflated pieces in order.
    A slow or flaky USB link: each piece is a detached tablet job polled with keepalives, its time limit scaled to its size (at
    least 1 MiB/s), a stream that stalls 300 s fails the piece, a failed piece is tried 3 times, and a step stopped anywhere
    resumes at the first piece not yet verified (the progress is in the state). Nothing is written on the tablet."""
    map_nodes(s)
    node, start, blocks, bs, count = rootfs_target(s)
    total, compress = count * bs, s.a.rootfs_compress
    pieces = rootfs_pieces(s, count, bs)
    nas, name = s.nas()
    s.log(f'  backup {ROOTFS_KEY}: /dev/{node} (LUN 0 LBA {start}-{start + blocks - 1}), {total} bytes in {len(pieces)} pieces of up to '
          f'{s.a.rootfs_piece_mib} MiB, {compress} -> {name}/{ROOTFS_KEY}/')
    entry = (s.state.get('backups') or {}).get(ROOTFS_KEY)
    if entry and entry.get('verified'):
        s.need((entry['first_lba'], entry['blocks']) == (start, blocks), f'the verified backup in {name} is of this partition '
               f'(LBA {entry["first_lba"]}+{entry["blocks"]})')
        now = s.region_sha(node, 0, count, bs, name='sha-rootfs-now')
        s.need(now == entry['sha256'], f'linux_rootfs now = its verified backup ({entry["sha256"][:16]}); --new-backup for another set')
        s.log('  ok    already backed up and verified')
        return
    want_plan = {'set': name, 'first_lba': start, 'blocks': blocks, 'bs': bs, 'piece_mib': s.a.rootfs_piece_mib, 'compress': compress}
    progress = s.state.get('rootfs_backup_progress') or {}
    if {k: progress.get(k) for k in want_plan} != want_plan:
        progress = dict(want_plan, pieces={})
    folder = nas / ROOTFS_KEY if nas else None
    if folder:
        folder.mkdir(exist_ok=True)
        # room on the backup disk: the raw size when stored raw; compressed, at least a quarter of it (zeros and free space
        # shrink a thousandfold, a full APFS container hardly), and a note below the raw size
        free = shutil.disk_usage(folder).free
        done_bytes = sum(q['stored_bytes'] for q in progress['pieces'].values())
        need = (total if compress == 'none' else total // 4) + (1 << 30) - done_bytes
        s.need(free >= need, f'{free >> 30} GiB free on the backup disk for a {total >> 30} GiB partition ({compress}; at least '
               f'{need >> 30} GiB)')
        if compress == 'gzip' and free < total + (1 << 30) - done_bytes:
            s.log(f'  WARN  {free >> 30} GiB free is less than the raw {total >> 30} GiB: enough only if linux_rootfs compresses')
    suffix = '.img.gz' if compress == 'gzip' else '.img'
    for i, skip, n in pieces:
        file = f'{ROOTFS_KEY}/piece-{i:03d}{suffix}'
        want = s.region_sha(node, skip, n, bs, name=f'sha-rootfs-{i:03d}')
        if not s.execute:
            s.receive_piece(node, skip, n, bs, None, compress, f'send-rootfs-{i:03d}')
            continue
        done = progress['pieces'].get(str(i))
        if done and done['sha256'] == want and (nas / file).is_file() and (nas / file).stat().st_size == done['stored_bytes']:
            s.log(f'  ok    piece {i}: verified in an earlier run (sha256 {want[:16]})')
            continue
        for attempt in range(1, PIECE_TRIES + 1):
            try:
                got, raw, stored, kept = s.receive_piece(node, skip, n, bs, nas / file, compress, f'send-rootfs-{i:03d}')
                back, back_n, back_stored = s.read_back(nas / file, compress)
                if (got, raw) == (n * bs, want) and (back_n, back, back_stored) == (n * bs, want, stored):
                    break
                s.log(f'  WARN  piece {i}, try {attempt}: received {got} bytes {raw}, read back {back_n} bytes {back}; the tablet\'s {want}')
            except Stop as e:
                s.log(f'  WARN  piece {i}, try {attempt}: {e}')
        else:
            raise Stop(f'piece {i} of linux_rootfs failed {PIECE_TRIES} times: run rootfs-backup again (it resumes here)')
        s.log(f'  ok    piece {i}/{len(pieces) - 1}: {n * bs} bytes, sha256 {want[:16]} = received = read back without cache '
              f'({kept} bytes stored)')
        progress['pieces'][str(i)] = {'file': file, 'skip': skip, 'count': n, 'sha256': want, 'stored_sha256': stored, 'stored_bytes': kept}
        s.save(rootfs_backup_progress=progress)
    if not s.execute:
        s.log('  check every piece: received bytes and sha256 = the tablet\'s; the stored file read back without cache (inflated) = the '
              'same; then the whole partition\'s sha256 over all pieces read back again')
        return
    whole, problems = hashlib.sha256(), []
    for i, skip, n in pieces:
        q = progress['pieces'][str(i)]
        back, back_n, back_stored = s.read_back(nas / q['file'], compress, whole)
        if (back, back_n, back_stored) != (q['sha256'], n * bs, q['stored_sha256']):
            problems.append(f'piece {i}')
    s.need(not problems, f'every piece read back again without cache = its sha256 ({", ".join(problems) or "all"})')
    entry = {'file': f'{ROOTFS_KEY}/', 'sha256': whole.hexdigest(), 'bytes': total, 'dev': node, 'skip': 0, 'count': count, 'bs': bs,
             'partition': ROOTFS_KEY, 'first_lba': start, 'blocks': blocks, 'compression': compress,
             'what': f'partition linux_rootfs (whole, LUN 0 LBA {start}-{start + blocks - 1}), {len(pieces)} pieces',
             'verified': True, 'time': time.strftime('%Y-%m-%d %H:%M:%S'), 'local': False,
             'pieces': [progress['pieces'][str(i)] for i, _, _ in pieces]}
    s.log(f'  ok    linux_rootfs backed up: {total} bytes, sha256 {entry["sha256"]} ({sum(q["stored_bytes"] for q in entry["pieces"])} '
          f'bytes stored)')
    backups = dict(s.state.get('backups', {}), **{ROOTFS_KEY: entry})
    s.state.pop('rootfs_backup_progress', None)
    s.save(backups=backups)
    s.write_manifest(nas, backups)
    (nas / ROOTFS_KEY / 'RAW-SHA256SUMS').write_text(
        ''.join(f'{q["sha256"]}  {q["file"]} (inflated)\n' for q in entry['pieces']) + f'{entry["sha256"]}  linux_rootfs (whole)\n')


def rootfs_backup_entry(s):
    """The verified linux_rootfs backup rootfs-clear and its rollback use: this state's (step rootfs-backup), or the one in
    PIANO_BACKUP_DIR/<--rootfs-backup-set>/manifest.json (an earlier session's set). Every stored piece is there, with its recorded
    size, and hashes to its recorded sha256 read without the page cache. Returns (entry, the set's directory); a dry run (entry, None)."""
    if s.a.rootfs_backup_set:
        if not s.execute:
            s.log(f'  check the verified backup of linux_rootfs in PIANO_BACKUP_DIR/{s.a.rootfs_backup_set} (its manifest.json)')
            return None, None
        where = s.backup_root() / s.a.rootfs_backup_set
        manifest = where / 'manifest.json'
        if not manifest.is_file():
            raise Stop(f'--rootfs-backup-set {s.a.rootfs_backup_set}: no manifest.json in that set')
        entry = json.loads(manifest.read_text())['backups'].get(ROOTFS_KEY)
        source = f'set {s.a.rootfs_backup_set}'
    else:
        entry = (s.state.get('backups') or {}).get(ROOTFS_KEY)
        source = f'this session\'s set {s.state.get("backup_name")}'
        if not s.execute:
            s.log('  check a verified backup of linux_rootfs in this session\'s state (step rootfs-backup), or --rootfs-backup-set NAME')
            return entry, None
        if not entry:
            raise Stop('no verified backup of linux_rootfs in this session\'s state: run step rootfs-backup first, or name an '
                       'earlier set with --rootfs-backup-set NAME')
        where = s.backup_root() / s.state['backup_name']
    s.need(bool(entry) and entry.get('verified') and entry.get('pieces'), f'a verified backup of linux_rootfs in {source}')
    covered = 0
    for q in entry['pieces']:
        s.need(q['skip'] == covered, f'piece {q["file"]} follows the one before (block {covered})')
        covered += q['count']
    s.need(covered == entry['count'], f'the pieces cover the partition ({covered} of {entry["count"]} blocks of {entry["bs"]} bytes)')
    bad = [q['file'] for q in entry['pieces'] if not (where / q['file']).is_file() or (where / q['file']).stat().st_size != q['stored_bytes']
           or s.sha_nocache(where / q['file']) != q['stored_sha256']]
    s.need(not bad, f'every stored piece is there and hashes to its recorded sha256 (read without cache){": " + str(bad) if bad else ""}')
    return entry, where


def rootfs_zero_regions(s, start, blocks):
    """(first LBA, blocks) that must read zero after the clear: the first and last 64 MiB of the partition, and 64 MiB from each
    27.0.1 Data store header place inside it (the map's, and the places of today's layout: LBA 68119455, 68381599)."""
    span = min(blocks, 64 * MiB // B)
    lbas = {start, start + blocks - span}
    for first in [(s.state.get(k) or {}).get('first_lba') for k in ('store_new', 'store_old')] + [store_new(s), store_old(s)]:
        if first is not None and start <= first < start + blocks:
            lbas.add(first)
    return sorted((lba, min(span, start + blocks - lba)) for lba in lbas)


def zero_sha(nbytes, cache={}):
    if nbytes not in cache:
        h, left = hashlib.sha256(), nbytes
        while left:
            h.update(bytes(min(left, 16 * MiB)))
            left -= min(left, 16 * MiB)
        cache[nbytes] = h.hexdigest()
    return cache[nbytes]


def rootfs_zero(s, node, start, blocks):
    """Do the check regions read zero (from the medium)? (all zero, [the regions that do not])."""
    wrong = []
    for lba, n in rootfs_zero_regions(s, start, blocks):
        got = s.region_sha(node, lba - start, n, name=f'zero-check-{lba}')
        if s.execute and got != zero_sha(n * B):
            wrong.append(lba)
    return not wrong, wrong


def keep_hashes(s, record):
    """What rootfs-clear must leave as it is, read from the medium: both GPT copies, the ESP, block 0 of linux_data (the 27.3 root's
    manifest) and the header block of the ESP's store."""
    lun0 = s.nodes['lun0']
    out = {'GPT head': s.region_sha(lun0, 0, 6), 'GPT tail': s.region_sha(lun0, TAIL_LBA, 5), 'ESP': s.tablet_esp()}
    store = esp_store(record)
    if store:
        node, start, _ = part_geometry(s, store['partition'])
        out[f'{store["partition"]} block 0'] = s.region_sha(node, 0, 1)
        out[f'store header LBA {store["first_lba"]}'] = s.region_sha(node, store['first_lba'] - start, 1)
    return out


@step('rootfs-clear', 'maintenance, WRITE (discard) all of linux_rootfs', writes='LUN 0 partition linux_rootfs, all of it (no GPT change)')
def rootfs_clear(s):
    """Retire the 27.0.1 system: discard the whole linux_rootfs partition (its root image and its Data store). Refused unless
    (1) the target is linux_rootfs as mapped: a partition of LUN 0 (never the disk), not linux_data, not the ESP, overlapping
    neither; (2) the ESP on the tablet, read and hashed, is the image of a 27.3-only record here (build-k273-esp.py: its store
    elsewhere, bound) whose menu, read out of that image, has no entry that uses linux_rootfs; (3) a verified backup of exactly this
    partition (rootfs-backup, this session's or --rootfs-backup-set NAME's) is on the backup disk, every stored piece there and
    hashing to its record, and the partition read now on the tablet hashes to the backup. Then `blkdiscard` of the partition node
    (BusyBox's in the maintenance image; tablet.sh checks the node's name, start and size again first), or zeros by dd when the
    disk takes no discards (--rootfs-zero: always zeros). Read back from the medium: the first and last 64 MiB and 64 MiB from each
    old store header place must be zero (a device that does not read zeros after a discard is zeroed, then read again). The GPT,
    the ESP, linux_data's manifest block and the 27.3 store's header are hashed before and after: unchanged. Undo: rollback
    rootfs-clear (the backup, piece by piece)."""
    map_nodes(s)
    node, start, blocks, bs, count = rootfs_target(s)
    esp_sha = s.tablet_esp()
    record = s.esp_by_sha(esp_sha) if esp_sha else (s.esp if not s.execute else None)
    s.need(record is not None if s.execute else None, f'the ESP on the tablet ({esp_sha and esp_sha[:16]}) is the image of a build record '
           f'in {OUT.name}')
    if record:
        s.need(bool(esp_store(record)), f'{record["image"]} is a 27.3-only ESP (its store: '
               f'{(esp_store(record) or {}).get("partition", "linux_rootfs, the 27.0.1 store")})')
        users = entries_using_rootfs(s, record)
        s.need(not users, f'no entry of {record["image"]} uses linux_rootfs (its unixnu.toml read out of the image)' +
               (f': {users}' if users else ''))
    entry, _ = rootfs_backup_entry(s)
    if s.execute:
        s.need((entry['first_lba'], entry['blocks'], entry['bs'], entry['count']) == (start, blocks, bs, count),
               f'the backup is of linux_rootfs as mapped (LBA {entry["first_lba"]}+{entry["blocks"]})')
    now = s.region_sha(node, 0, count, bs, name='sha-rootfs-now')
    s.need(now == entry['sha256'] if s.execute else None, f'linux_rootfs read now = its backup ({entry["sha256"][:16] if entry else "-"})')
    before = keep_hashes(s, record)
    info = s.t('discard-info', node) or {}
    method = 'zero' if s.a.rootfs_zero or (s.execute and info.get('discard') != '1') else 'discard'
    s.log(f'  info  discard: {info or "(dry run)"} -> {method}')
    guard = (node, ROOTFS_KEY, start * B // 512, blocks * B // 512)
    if s.write(f'{method} /dev/{node}: all of linux_rootfs, LUN 0 LBA {start}-{start + blocks - 1} ({blocks * B} bytes)'):
        s.job(f'rootfs-{method}', method, *guard, timeout=limit(blocks * B, SLOW_MEDIUM))
    zero, wrong = rootfs_zero(s, node, start, blocks)
    if s.execute and not zero and method == 'discard':
        s.log(f'  WARN  after the discard, LBA {wrong} do not read zero (the device keeps old data on unmap): zeros instead')
        method = 'discard+zero'
        if s.write(f'zero /dev/{node}: all of linux_rootfs'):
            s.job('rootfs-zero', 'zero', *guard, timeout=limit(blocks * B, SLOW_MEDIUM))
        zero, wrong = rootfs_zero(s, node, start, blocks)
    regions = ', '.join(f'LBA {lba}+{n}' for lba, n in rootfs_zero_regions(s, start, blocks))
    s.need(zero if s.execute else None, f'linux_rootfs reads zero from the medium: {regions}' + (f' (not: {wrong})' if wrong else ''))
    after = keep_hashes(s, record)
    for key in before:
        s.need(after[key] == before[key] if s.execute else None, f'{key} unchanged ({(after[key] or "-")[:16]})')
    if s.execute:
        s.save(rootfs_cleared={'time': time.strftime('%Y-%m-%d %H:%M:%S'), 'method': method, 'first_lba': start, 'blocks': blocks,
                               'sha256_before': now, 'backup_set': s.a.rootfs_backup_set or s.state.get('backup_name')},
               manifest_sha256=s.region_sha(node, 0, 1))


@rollback('rootfs-clear')
def rootfs_clear_back(s):
    """linux_rootfs as rootfs-backup saved it (this session's set, or --rootfs-backup-set NAME), piece by piece from the backup disk:
    each served inflated, written by dd from the maintenance image, read back from the medium = its sha256; a piece that already
    reads as backed up is skipped (a stopped rollback resumes). Then the whole partition = the backup's sha256. The partition as
    mapped must be the backup's (first LBA and size); the GPT is not touched. Only then may an ESP with 27.0.1 entries go back."""
    map_nodes(s)
    node, start, blocks, bs, count = rootfs_target(s)
    entry, where = rootfs_backup_entry(s)
    if not s.execute:
        s.log(f'  check per piece: the tablet\'s sha256 of its blocks; if not the backup\'s: served inflated, restored by dd, read back')
        s.write(f'the pieces of the backup -> /dev/{node} from block 0 ({count} blocks of {bs} bytes)')
        s.region_sha(node, 0, count, bs, name='rootfs-check')
        return
    s.need((entry['first_lba'], entry['blocks'], entry['bs'], entry['count']) == (start, blocks, bs, count),
           f'linux_rootfs as mapped is the backup\'s partition (LBA {entry["first_lba"]}+{entry["blocks"]})')
    for q in entry['pieces']:
        now = s.region_sha(node, q['skip'], q['count'], bs, name=f'sha-rootfs-{q["skip"]}')
        if now == q['sha256']:
            s.log(f'  ok    {q["file"]}: already as backed up')
            continue
        served = ('gzip', where / q['file'], q['count'] * bs) if entry.get('compression') == 'gzip' else where / q['file']
        piece = Path(q['file']).name
        s.serve({piece: served})
        if s.write(f'{q["file"]} -> /dev/{node} at block {q["skip"]} of {bs} bytes'):
            s.job(f'restore-rootfs-{q["skip"]}', 'restore', piece, node, q['skip'], bs, s.a.http_port, timeout=limit(q['count'] * bs))
        got = s.region_sha(node, q['skip'], q['count'], bs, name=f'check-rootfs-{q["skip"]}')
        s.need(got == q['sha256'], f'{q["file"]} restored: read back {got[:16]} = {q["sha256"][:16]}')
    got = s.region_sha(node, 0, count, bs, name='rootfs-check')
    s.need(got == entry['sha256'], f'linux_rootfs restored: {got} = the backup\'s {entry["sha256"][:16]}')
    s.save(rootfs_cleared=None, manifest_sha256=s.region_sha(node, 0, 1))


# ------------------------------------------------------------------------------------------------------------------------
def localnet_preflight(s):
    """LT-D6: refuse at once when this process may not open sockets to the local network (macOS Local Network privacy: python under
    tmux or a tool shell gets errno 65 for the tablet; Terminal.app works) instead of waiting 180 s for a shell it can never reach.
    A dry run only reports it. PIANO_LOCALNET_PREFLIGHT=off skips the probe (logged)."""
    if os.environ.get('PIANO_LOCALNET_PREFLIGHT', '') == 'off':
        s.log('  host  Local Network preflight skipped (PIANO_LOCALNET_PREFLIGHT=off)')
        return
    state, detail = localnet.preflight(s.env.get('PIANO_MAINT_HOST'))
    s.log(f'  host  Local Network preflight: {state}: {detail}')
    if state == 'denied':
        if s.execute:
            s.log(f'\nSTOPPED: {detail}')
            sys.exit(3)
        s.log('        (dry run: a real run from this shell would stop here)')


# -- T-20 v2: the quiesced capture of the root image's two windows ----------------------------------------------------------
CAPTURE_WINDOWS = (('os', 'OS'), ('systemos', 'SystemOS'))   # (file stem, the window's name in the SHNGROOT manifest)


def root_manifest_windows(raw):
    """The windows of a SHNGROOT manifest block (tooling/native/make-root-manifest.py): [{name, offset, size, sha256}] or None."""
    if len(raw) < 24 or raw[:8] != b'SHNGROOT':
        return None
    version, count, _ = struct.unpack_from('<IIQ', raw, 8)
    if version not in (1, 2) or not 0 < count <= 4 or len(raw) < 24 + 128 * count:
        return None
    out = []
    for i in range(count):
        name, offset, size, _, _, digest = struct.unpack_from('<32sQQII32s', raw, 24 + 128 * i)
        out.append({'name': name.rstrip(b'\0').decode(errors='replace'), 'offset': offset, 'size': size, 'sha256': digest.hex()})
    return out


def range_sha_nocache(path, at, length):
    """SHA-256 of LENGTH bytes of PATH from byte AT, read with the page cache off (F_NOCACHE)."""
    h, left = hashlib.sha256(), length
    fd = os.open(path, os.O_RDONLY)
    try:
        _set_nocache(fd)
        os.lseek(fd, at, os.SEEK_SET)
        while left:
            chunk = os.read(fd, min(4 * MiB, left))
            if not chunk:
                break
            h.update(chunk)
            left -= len(chunk)
    finally:
        os.close(fd)
    return h.hexdigest() if not left else None


def receive_into(s, dev, skip, count, bs, dest, at, name):
    """One piece streamed by the tablet (tablet.sh send, a detached job for a big piece) into DEST at byte AT (the file exists, of its
    whole size). Returns (bytes, sha256 of the bytes as they arrived). A stall of STALL s ends the piece."""
    total = count * bs
    server = socket.create_server((s.host_ip(), s.a.nc_port))
    server.settimeout(120)
    got, held = {}, {}

    def run():
        conn, f = None, None
        try:
            conn, _ = server.accept()
            held['conn'] = conn
            conn.settimeout(STALL)
            h, n = hashlib.sha256(), 0
            f = open(dest, 'r+b')
            f.seek(at)
            while n < total:
                chunk = conn.recv(min(MiB, total - n))
                if not chunk:
                    break
                f.write(chunk)
                h.update(chunk)
                n += len(chunk)
            f.flush()
            os.fsync(f.fileno())
            got.update(bytes=n, sha256=h.hexdigest())
        except OSError as e:
            got.update(error=str(e).replace(str(Path(dest).parents[2]), '$PIANO_BACKUP_DIR'))
        finally:
            if f:
                f.close()
            if conn:
                conn.close()

    thread = threading.Thread(target=run, daemon=True)
    thread.start()
    try:
        if total > 256 * MiB:
            s.job(name, 'send', dev, skip, count, bs, s.a.nc_port, timeout=limit(total))
        else:
            s.t('send', dev, skip, count, bs, s.a.nc_port, timeout=limit(total, floor=600))
        thread.join(STALL + 60)
    finally:
        if thread.is_alive() and held.get('conn'):
            held['conn'].shutdown(socket.SHUT_RDWR)
            thread.join(30)
        server.close()
    if 'error' in got or 'bytes' not in got:
        raise Stop(f'piece {name} of /dev/{dev} did not arrive: {got.get("error", "the stream ended early")}')
    return got['bytes'], got['sha256']


@step('window-capture', 'maintenance, read only on the tablet; writes the two window captures (PIANO_BACKUP_DIR)')
def window_capture(s):
    """T-20 v2 (PLAN-v2.md): the root image's OS and SystemOS windows read raw while nothing mounts them (this maintenance boot), the
    source the System and SystemOS copies are made from. The root partition is the --esp record's default entry's
    (native-ufs-root-part, linux_rootfs by default); its block 0 must be the SHNGROOT manifest whose sha256 and windows are --root-json's
    (out/inputs/k273/root/root.json: manifest_sha256, windows OS and SystemOS); the first block of each window must start an APFS
    container (NXSB). Each window in pieces of --rootfs-piece-mib into PIANO_BACKUP_DIR/<set>/windows/<os|systemos>.img, raw, with the
    rootfs-backup checks on every piece: (1) the tablet's sha256 of the piece from the medium (page cache dropped), (2) the sha256 of
    the bytes as they arrive, (3) the stored range read back without the page cache; (1) = (2) also shows the region did not change
    between two reads minutes apart (nothing writes it). A piece is tried 3 times; a stopped step resumes at the first piece not yet
    verified. At the end every window file is read back whole without the cache; windows/CAPTURE.json and SHA256SUMS record the
    result. Nothing is written on the tablet."""
    mapped = map_nodes(s)
    part = esp_root_part(s.esp) if s.esp else ROOTFS_KEY
    s.need(part in (ROOTFS_KEY, 'linux_data'), f'{part}: a supported root partition for window capture')
    node, start, blocks = part_geometry(s, part)
    if s.execute:
        s.need(mapped and mapped.get('mounted') == '0', 'nothing from UFS is mounted')
        lun0 = s.nodes.get('lun0')
        s.need(bool(node) and start is not None and blocks > 0 and
               re.fullmatch(re.escape(lun0 or '?') + r'\d+', node) is not None,
               f'{part} is a mapped partition of LUN 0 (/dev/{node}, LBA {start}, {blocks} blocks)')
    rj = Path(s.a.root_json) if s.a.root_json else None
    s.need(rj is not None and rj.is_file() if s.execute else None, f'--root-json {rj}: the root image record')
    want = json.loads(rj.read_text()) if rj and rj.is_file() else {'windows': []}
    digest = s.region_sha(node, 0, 1, name='sha-root-manifest')
    h = s.t('peek', node, 0, 0, 24 + 128 * 4)
    found = root_manifest_windows(bytes.fromhex(h['hex'])) if h else None
    if s.execute:
        s.need(digest == want.get('manifest_sha256'), f'{part} block 0 sha256 {digest} = the root manifest of {rj.name} '
               f'({str(want.get("manifest_sha256"))[:16]})')
        s.need(found is not None, f'{part} block 0 is a SHNGROOT manifest')
    windows = []
    for stem, wname in CAPTURE_WINDOWS:
        w = next((x for x in (found or []) if x['name'] == wname), None)
        r = next((x for x in want['windows'] if x['name'] == wname), None)
        if s.execute:
            s.need(w is not None and r is not None and (w['offset'], w['size']) == (r['offset'], r['size']),
                   f'window {wname}: the manifest\'s {w and (w["offset"], w["size"])} = {rj.name}\'s {r and (r["offset"], r["size"])}')
            s.need(w['offset'] >= MiB and w['size'] > 0 and w['offset'] % MiB == 0 and w['size'] % MiB == 0 and
                   w['offset'] + w['size'] <= blocks * B,
                   f'window {wname}: whole MiB, inside {part} ({blocks * B} bytes)')
            nx = bytes.fromhex(s.t('peek', node, w['offset'] // B, 0, 128)['hex'])
            s.need(nx[32:36] == b'NXSB', f'window {wname}: block 0 starts an APFS container (NXSB; {nx[32:36]!r})')
            windows.append(dict(stem=stem, name=wname, offset=w['offset'], size=w['size'], nx_uuid=nx[72:88].hex(),
                                manifest_sha256_field=w['sha256']))
        else:
            windows.append(dict(stem=stem, name=wname, offset=(r or {}).get('offset', MiB), size=(r or {}).get('size', MiB), nx_uuid=None))
    nas, name = s.nas()
    folder = nas / 'windows' if nas else None
    total = sum(w['size'] for w in windows)
    s.log(f'  capture: {", ".join(w["name"] + " " + str(w["offset"]) + "+" + str(w["size"]) for w in windows)} of /dev/{node} ({part}) '
          f'-> {name}/windows/ ({total} bytes, raw)')
    progress = s.state.get('window_capture_progress') or {}
    plan = {'set': name, 'node': node, 'part': part, 'piece_mib': s.a.rootfs_piece_mib, 'manifest': digest,
            'windows': [[w['stem'], w['offset'], w['size']] for w in windows]}
    if {k: progress.get(k) for k in plan} != plan:
        progress = dict(plan, pieces={})
    if folder:
        folder.mkdir(exist_ok=True)
        done = sum(q['bytes'] for q in progress['pieces'].values())
        free = shutil.disk_usage(folder).free
        s.need(free >= total - done + (1 << 30), f'{free >> 30} GiB free on the backup disk for {total >> 30} GiB of windows')
    per = max(1, s.a.rootfs_piece_mib)
    for w in windows:
        dest = folder / f'{w["stem"]}.img' if folder else None
        if dest is not None and (not dest.is_file() or dest.stat().st_size != w['size']):
            with open(dest, 'wb') as f:
                f.truncate(w['size'])
            for k in [k for k in progress['pieces'] if k.startswith(w['stem'] + ':')]:
                del progress['pieces'][k]
        mib = w['size'] // MiB
        for i, at in enumerate(range(0, mib, per)):
            n = min(per, mib - at)
            skip = w['offset'] // MiB + at
            key = f'{w["stem"]}:{i}'
            want_sha = s.region_sha(node, skip, n, MiB, name=f'sha-{w["stem"]}-{i:03d}')
            if not s.execute:
                s.t('job', f'send-{w["stem"]}-{i:03d}', 'send', node, skip, n, MiB, s.a.nc_port)
                continue
            q = progress['pieces'].get(key)
            if q and q['sha256'] == want_sha and range_sha_nocache(dest, at * MiB, n * MiB) == want_sha:
                s.log(f'  ok    {w["name"]} piece {i}: verified in an earlier run (sha256 {want_sha[:16]})')
                continue
            for attempt in range(1, PIECE_TRIES + 1):
                try:
                    got, raw = receive_into(s, node, skip, n, MiB, dest, at * MiB, f'send-{w["stem"]}-{i:03d}')
                    back = range_sha_nocache(dest, at * MiB, n * MiB)
                    if got == n * MiB and raw == want_sha and back == want_sha:
                        break
                    s.log(f'  WARN  {w["name"]} piece {i}, try {attempt}: received {got} bytes {raw}, read back {back}; the tablet\'s {want_sha}')
                    if raw != want_sha:   # the stream is not what the tablet hashed: hash again (a source that moves fails every try)
                        want_sha = s.region_sha(node, skip, n, MiB, name=f'sha-{w["stem"]}-{i:03d}-again')
                except Stop as e:
                    s.log(f'  WARN  {w["name"]} piece {i}, try {attempt}: {e}')
            else:
                raise Stop(f'{w["name"]} piece {i} failed {PIECE_TRIES} times (a moving source or a bad link): run window-capture again '
                           f'(it resumes here)')
            s.log(f'  ok    {w["name"]} piece {i}: {n * MiB} bytes, sha256 {want_sha[:16]} = received = read back without cache')
            progress['pieces'][key] = {'window': w['stem'], 'skip': skip, 'at': at * MiB, 'bytes': n * MiB, 'sha256': want_sha}
            s.save(window_capture_progress=progress)
    if not s.execute:
        s.log('  check every piece: the tablet\'s sha256 = received = read back without cache; then each window file read back whole')
        return
    record = {'what': 'T-20 v2 quiesced capture of the root image windows (maintenance boot, nothing mounted)',
              'time': time.strftime('%Y-%m-%d %H:%M:%S'), 'set': name, 'partition': part, 'node': node,
              'partition_first_lba': start, 'root_manifest_sha256': digest, 'root_json': str(rj),
              'esp': (s.esp or {}).get('image'), 'esp_sha256': (s.esp or {}).get('sha256'), 'windows': {}}
    for w in windows:
        dest = folder / f'{w["stem"]}.img'
        whole = range_sha_nocache(dest, 0, w['size'])
        pieces = sorted((q for q in progress['pieces'].values() if q['window'] == w['stem']), key=lambda q: q['at'])
        covered = sum(q['bytes'] for q in pieces)
        s.need(whole is not None and covered == w['size'] and
               all(range_sha_nocache(dest, q['at'], q['bytes']) == q['sha256'] for q in pieces),
               f'{w["name"]}: every piece read back again without cache = its sha256 ({covered} of {w["size"]} bytes)')
        record['windows'][w['stem']] = {'name': w['name'], 'file': f'windows/{w["stem"]}.img', 'offset': w['offset'], 'size': w['size'],
                                        'sha256': whole, 'nx_uuid': w['nx_uuid'], 'manifest_sha256_field': w['manifest_sha256_field'],
                                        'pieces': pieces}
        s.log(f'  ok    {w["name"]} captured: {w["size"]} bytes, sha256 {whole}')
    (folder / 'CAPTURE.json').write_text(json.dumps(record, indent=1) + '\n')
    (folder / 'SHA256SUMS').write_text(''.join(f'{v["sha256"]}  {k}.img\n' for k, v in record['windows'].items()))
    s.state.pop('window_capture_progress', None)
    s.save(window_capture=record)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('steps', nargs='*')
    p.add_argument('--list', action='store_true')
    p.add_argument('--dry-run', action='store_true', help='print every command; send nothing (tablet, ABL, NAS)')
    p.add_argument('--store', choices=('auto', 'move', 'fresh'), default='auto',
                   help='Data store: move it 1 GiB down (keeps Data; needs its 14 GB backup) or let it start fresh; auto: move '
                        'when its seed identity is the ESP\'s')
    p.add_argument('--esp', default='esp-base-diag.img', help='the ESP image of step esp (out/persistent)')
    p.add_argument('--root-image', help='step linux-data-root: the root image written onto linux_data')
    p.add_argument('--root-sha256', help='step linux-data-root: its sha256')
    p.add_argument('--root-part', default='linux_data', help='step linux-data-root: the partition (linux_data, or linux_rootfs for the '
                   'whole-disk layout after rootfs-clear)')
    p.add_argument('--esp-final', default='esp-base-macos.img', help='the ESP image of step esp-final')
    p.add_argument('--boot-image', default='boot-piano-macos-persistent-v4-signed.img', help='the boot_a image (out/persistent)')
    p.add_argument('--selector-r1', nargs=2, metavar=('BOOT_SHA256', 'ESP_SHA256'),
                   help='attest an observed write-free selector R1 pass for the signed boot image and live ESP')
    p.add_argument('--dump-image', default=str(D / 'out/ram-dump/boot-piano-macos-ram-A-bundled.img'))
    # ram-precedence's image: patched FD, data-persist=0 (another seed must not reset the installed system's store), reset 45 s
    p.add_argument('--dev-image', default=str(D / 'out/ram-precedence/boot-piano-macos-ram-A-bundled.img'))
    p.add_argument('--session', type=Path, default=OUT / 'session')
    p.add_argument('--new-backup', action='store_true', help='start a new NAS backup set (the old one stays on the NAS)')
    p.add_argument('--rootfs-piece-mib', type=int, default=4096, metavar='MIB',
                   help='rootfs-backup: the size of a piece (each its own stream, checked, retried, resumed)')
    p.add_argument('--rootfs-compress', choices=('gzip', 'none'), default='gzip',
                   help='rootfs-backup: gzip each piece on the host (the checks are on the raw bytes), or store it raw')
    p.add_argument('--rootfs-backup-set', metavar='NAME', help='rootfs-clear and its rollback: the verified linux_rootfs backup of '
                   'this earlier set in PIANO_BACKUP_DIR (default: this session\'s)')
    p.add_argument('--rootfs-zero', action='store_true', help='rootfs-clear: zeros by dd instead of a discard')
    p.add_argument('--root-json', help='window-capture: the root image record (out/inputs/k273/root/root.json)')
    p.add_argument('--http-port', type=int, default=8000)
    p.add_argument('--nc-port', type=int, default=9000)
    a = p.parse_args()
    if a.list or not a.steps:
        for name, st in STEPS.items():
            print(f'{name:15} {st["kind"]}\n{"":15} {st["doc"]}\n')
        print('rollback STEP:')
        for name, rb in ROLLBACKS.items():
            print(f'  {name:13} {rb["doc"]}')
        return
    s = Session(a)
    s.log(f'== {time.strftime("%Y-%m-%d %H:%M:%S")} {"RUN" if s.execute else "DRY RUN"}: {" ".join(a.steps)}')
    todo = [('rollback', n) for n in a.steps[1:]] if a.steps[0] == 'rollback' else [('step', n) for n in a.steps]
    try:
        hold = OUT / 'HOLD'
        if s.execute and any(kind == 'step' and STEPS.get(name, {}).get('writes') for kind, name in todo) and os.path.lexists(hold):
            raise Stop(f'install writes are on HOLD ({hold})')
        localnet_preflight(s)
        for kind, name in todo:
            table = ROLLBACKS if kind == 'rollback' else STEPS
            if name not in table:
                raise Stop(f'unknown {kind} {name} (--list)')
            s.log(f'\n-- {kind} {name}: {table[name]["doc"]}')
            if kind == 'step' and table[name]['writes']:
                rb = ROLLBACKS.get(name)
                s.log(f'   writes {table[name]["writes"]}; rollback: maint-session.py rollback {name}'
                      f'{"  (" + rb["doc"] + ")" if rb else ""}')
            table[name]['run'](s)
    except Stop as e:
        s.log(f'\nSTOPPED: {e}')
        sys.exit(3)
    finally:
        if s.http:
            s.http.shutdown()
    if s.dry_failures:
        s.log(f'\ndry run: {len(s.dry_failures)} host-side check(s) would stop a real run:\n  ' + '\n  '.join(s.dry_failures))
    s.log('\ndone' + ('' if s.execute else ' (dry run: nothing was sent)'))


if __name__ == '__main__':
    main()
