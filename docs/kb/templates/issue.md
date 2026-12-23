# Issue Template

Copy this file to `<version-snapshot>/issues/<domain>/<DOMAIN>-<NNN>-<slug>.md`
when recording a new engineering issue. Keep the section order, keep the
metadata table complete, and stay at 35–80 lines of dense engineering fact:
no prose padding, no restating the template.

```markdown
# <DOMAIN>-<NNN>: <one-line title>

| Field | Value |
|---|---|
| ID | <DOMAIN>-<NNN> |
| Subsystem | <subsystem name, e.g. PianoCamera> |
| Status | <resolved / mitigated / known-limitation> |
| Target | <macOS build + hardware, e.g. 26C5035r on SM8750> |
| Affected Files | <repo-relative paths, comma-separated> |

## Symptom

<What was observed. Measured numbers, log lines, or behavior deltas — quote
them, do not paraphrase into vagueness.>

## Root Cause

<The mechanism. Name the exact code path, register, key, or contract that
produced the symptom. One paragraph; split only if two independent causes.>

## Fix / Decision

<What changed (commit-level description, file-level detail), or the decision
not to change and why. Include the rejection rationale for any tempting
alternative that was measured and refused.>

## Verification & Guardrails

- <Command or test that proves the fix, with expected output.>
- <Gate, invariant, or host test that must stay green; where it lives.>
```

## Rules

- ID and filename slug must match: `BT-001-sync-runtime-missing-launchdaemon-plist.md`
  carries `| ID | BT-001 |`.
- `path` entries in `issues.json` point at the file relative to the repo root.
- Numbers are measurements, not estimates. If something was not measured,
  say so in the entry.
- Public-repo safe: no absolute home/volume paths, no device identity codes,
  no LAN addresses, no personal handles. Repository-relative paths only.