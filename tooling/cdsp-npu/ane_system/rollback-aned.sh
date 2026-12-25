#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# One-click rollback from piano-aned back to stock Apple com.apple.aned / com.apple.aneuserd.
set -euo pipefail

PLIST_DST="/Library/LaunchDaemons/com.piano.aned.plist"
DISABLED_DB="/private/var/db/com.apple.xpc.launchd/disabled.plist"
DISABLED_BAK="/private/var/db/piano-ane-backup-disabled.plist"

if sysctl -n debug.piano_ane_chipid >/dev/null 2>&1; then
    sudo sysctl -w debug.piano_ane_chipid=0 >/dev/null
fi
sudo launchctl bootout system/com.piano.aned 2>/dev/null || true
sudo launchctl disable system/com.piano.aned 2>/dev/null || true
if sudo launchctl print system/com.piano.aned >/dev/null 2>&1; then
    echo 'piano-aned is still loaded. Stop it before restoring the Apple services.' >&2
    exit 1
fi
sudo rm -f "$PLIST_DST"
sudo launchctl enable system/com.apple.aned
sudo launchctl enable system/com.apple.aneuserd

if [ -f "$DISABLED_BAK" ]; then
    echo "Backup exists at $DISABLED_BAK (left intact; stock services re-enabled)."
fi
sudo launchctl bootstrap system /System/Library/LaunchDaemons/com.apple.aned.plist 2>/dev/null || true
sudo launchctl bootstrap system /System/Library/LaunchDaemons/com.apple.aneuserd.plist 2>/dev/null || true
