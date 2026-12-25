# Runbook: Recording engineering issues

How a new issue enters the knowledge base — from observation to indexed
record. Follow this whenever something breaks, a workaround is adopted,
or a decision is made that a future contributor would otherwise relitigate.

## When to record

- A failure that cost more than one debug cycle (the fix alone is not
  enough — the mechanism is the value).
- A decision **not** to change something, with measured rationale
  (e.g. a rejected alternative that was tested and refused).
- A contract that is enforced only by convention until now (boot args,
  file flags, installer parity) — write it down and point at its gate.

Do not record: one-off typos, anything already covered by a gate's error
message, or speculation without a measurement behind it.

## Procedure

1. **Pick the domain and next number.** Domains in use: boot, build,
   camera, display, gpu, kc, power, usb, bluetooth. Count existing files
   in the domain directory of the current snapshot to find the next
   `<NNN>` (zero-padded, three digits).

2. **Create the file** in the current version snapshot:

   ```
   docs/kb/<current-snapshot>/issues/<domain>/<DOMAIN>-<NNN>-<slug>.md
   ```

   Copy the structure from `docs/kb/templates/issue.md`. Keep 35–80
   lines; metadata table complete; every number a measurement.

3. **Write to the template's sections**: Symptom (observed, quoted),
   Root Cause (the mechanism, named code path), Fix / Decision (what
   changed or why not), Verification & Guardrails (commands with
   expected output, plus the invariant that must stay green).

4. **Register it** in `docs/kb/issues.json`: append an entry with
   `id`, `domain`, `title`, `status`, `snapshot`, and `path` (repo-root
   relative). The path must resolve — the index self-check verifies
   every entry.

5. **Self-check before committing**:

   ```sh
   python3 -m json.tool docs/kb/issues.json > /dev/null
   python3 - <<'EOF'
   import json, pathlib
   data = json.load(open('docs/kb/issues.json'))
   missing = [i['path'] for i in data['issues']
              if not pathlib.Path(i['path']).is_file()]
   assert not missing, missing
   print('all paths resolve')
   EOF
   python3 tools/check-kb-sync.py
   python3 scripts/ci/privacy-scan.py --diff <base>
   ```

6. **Commit** with clean open-source semantics, e.g.
   `docs(kb): record BT-003 <one-line summary>` — no internal campaign
   labels, no absolute personal paths.

## Snapshot rollover

When a new release tag is cut: create
`docs/kb/<new-tag>/` with its own `current-state.md` + `state.json`,
move the issue tree there (frozen), and update `issues.json` entries'
`snapshot`/`path` fields plus `versions.json`. The live file
`docs/kb/current-state.md` keeps tracking main; snapshots never change
after a cut.