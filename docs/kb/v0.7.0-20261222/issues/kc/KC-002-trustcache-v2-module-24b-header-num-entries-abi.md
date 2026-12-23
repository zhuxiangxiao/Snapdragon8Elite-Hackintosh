# KC-002: TrustCache v2 module — 24-byte header ABI and num_entries updates

| Field | Value |
|---|---|
| ID | KC-002 |
| Subsystem | Boot trust (Apple TrustCache v2 module) |
| Status | resolved (fail-closed + regression suite) |
| Target | 26C5035r boot chain (DarwinBoot trust module) |
| Affected Files | tooling/native/dynamic-island/trustcache_append.py, tools/tests (trust module unit tests) |

## Symptom

A real-machine incident: after appending a new CDHash to the trust module
with a script that rewrote the entry list but left the header untouched,
`DarwinBoot` refused to load the module at boot and dropped to the
recovery menu — the tablet would not boot the modified kext set at all
until the module was restored from backup.

## Root Cause

The Apple TrustCache v2 module body has a strict ABI: a 24-byte header
packed as `<I16sI` — `u32 version` (1 or 2), 16-byte `uuid`, `u32
num_entries` — followed by exactly `num_entries` 24-byte records (20-byte
CDHash + type byte + 3-byte pad), sorted ascending by CDHash. The strict
invariant is `len(body) == 24 + num_entries * 24`. The old append path
rewrote entries but never updated `num_entries`, so the header's count no
longer matched the body length; `DarwinBoot` parses strictly and rejects
the whole module on mismatch — not just the bad entry, the module.

## Fix / Decision

`tooling/native/dynamic-island/trustcache_append.py` is now fail-closed
(commit `3013d61`):

- Parses the header with `struct.unpack_from("<I16sI", body, 0)` and
  validates `version in (1, 2)` and `len(body) == 24 + num_entries * 24`
  before touching anything; any mismatch aborts with a diagnostic instead
  of writing.
- Deduplicates only the entry region (`body[24:]`) by 20-byte CDHash,
  ascending — the header bytes are never treated as entry data.
- After appending, rewrites `num_entries` to the deduplicated count and
  re-validates the full-length invariant before emitting.
- Decision: fail-closed over best-effort — a tool that might half-write a
  trust module bricks the boot, so every exit path re-checks the
  invariant.

## Verification & Guardrails

- 21 unit tests in the tools test suite cover the header ABI: version
  acceptance, length invariant, dedup ordering, header preservation
  (`python3 -m unittest discover -s tools/tests -q` green).
- Real-machine: after any trust append, the module loads and the signed
  bundle it references boots (the incident's regression path).
- Guardrail: no other script may write the trust module; `trustcache_append.py`
  is the only writer, and every future consumer goes through it.