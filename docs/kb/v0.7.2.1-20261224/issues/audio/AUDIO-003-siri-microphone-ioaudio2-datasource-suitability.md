# AUDIO-003: Siri microphone — IOAudio2 DataSource controls missing, Suitability 1 < 100

| Field | Value |
|---|---|
| ID | AUDIO-003 |
| Subsystem | PianoAudio / CoreAudio capture path |
| Status | in_progress |
| Target | 26C5035r on SM8750, macOS 27.3 userland, Siri voice input |
| Affected Files | drivers/PianoAudio/AudioPcm.h, drivers/PianoAudio/AudioPcm.c |

## Symptom

Siri never engages the tablet microphone: invoking Siri dismisses with
`SiriUIDismissalReasonNoValidMicrophone`. Device forensics show the
hardware capture path is healthy — `PianoAudioDevice` and CoreAudio capture
work — but the published device is missing the IOAudio2 DataSource
controls Siri requires.

## Root Cause

`SOAudioDeviceManager` evaluates the input device's `siriInputDevice`
Suitability; the measured value is 1, below the required 100, so
`SiriUIDismissalReasonNoValidMicrophone` fires. The suitability is derived
from IOAudio2 DataSource controls that the published device does not
expose: the control domain shows `'dsrc'` where Siri expects `'imic'` /
`'ispk'`. On the repo side, `PianoAudioDevice.cpp` links its classes under
`IOAudio2Family`'s (`IOAudio2Device`, `IOAudio2DeviceUserClient`) and
publishes "Speaker" (bit 0) and "Mic" (bit 1) on the PCM transport
(`drivers/PianoAudio/AudioPcm.h`), but the DataSource control set was never
added to the published device.

## Fix / Decision

- Forensics complete and recorded here; the fix — adding the IOAudio2
  DataSource controls (`'imic'`/`'ispk'` domain) to the published capture
  device — is pending implementation and real-device verification.
- Decision not to fake the Suitability number: the control set is what
  produces a legitimate 100; a spoofed value would pass Siri's check and
  fail at stream start.

## Verification & Guardrails

- Once landed: `./drivers/PianoAudio/tests/run-audio-host.sh` (CI
  `linux-host-tests`) must stay green with the new controls.
- Real-device check: Siri engages the mic and `siriInputDevice`
  Suitability reads 100; the `check-audio-control-capture.py` probe
  reports the `'imic'`/`'ispk'` domains.
- Never rewrite the PCM transport identity while iterating (PianoTouch /
  transport contracts stay untouched).