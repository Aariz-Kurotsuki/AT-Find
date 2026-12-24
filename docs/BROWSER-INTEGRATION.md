# ATLAS file browser integration

The future ATLAS file browser should talk to `atfind` through one persistent
child process using the `--session` JSON-lines protocol. This is intentionally
different from generic file managers: there is **no daemon and no socket**, and
one mapped filename index powers both instant folder listing and scoped search.
If the index is missing or a folder is not indexed, atfind falls back to
bounded filesystem reads/walks so the browser still works.

## Spawn

```sh
atfind --index ~/.cache-mango/atfind/index.bin --session
```

- Write one JSON object per line to stdin; read one JSON object per line from
  stdout. Responses are flushed immediately.
- Blank lines are ignored. Requests longer than 64 KiB are rejected (the
  session stays alive). EOF or `quit` exits with status 0.
- Every response has `ok` (`true`/`false`); failures add `error`.
- Unknown request fields are ignored; fields with wrong types/values, malformed
  JSON and unknown ops return an error without killing the session.

The session works even if the index is missing or invalid: `list` uses a
filesystem fallback and `search` uses a direct walk.

## Operations

### Handshake / info

```json
{"op":"ping"}
{"ok":true,"pong":true,"version":"0.8.0"}
```

```json
{"op":"info"}
{"ok":true,"version":"0.8.0","index":"/home/u/.cache-mango/atfind/index.bin","present":true,"format":4,"profile":"hybrid","entries":12345,"dirs":900,"names":8000,"blocks":16,"bytes":123456,"ignore":false,"follow":false,"root":"/home/u"}
```

### Reload after refresh

The refresh timer or a manual `atfind --refresh` can replace the index file.
Send `reload` to remap it without restarting the browser:

```json
{"op":"reload"}
{"ok":true,"present":true}
```

### List a folder (navigation / filter-as-you-type)

```json
{"op":"list","dir":"/home/u/Projects","limit":500}
{"ok":true,"dir":"/home/u/Projects","source":"index","count":2,"truncated":false,"entries":[{"name":"atfind","path":"/home/u/Projects/atfind","type":"d"},{"name":"notes.txt","path":"/home/u/Projects/notes.txt","type":"f"}]}
```

- With a valid index covering the folder, `source` is `"index"` and entries
  come from the index (no directory read).
- Otherwise `source` is `"filesystem"` (bounded `getdents64` fallback).
- Entries are sorted bytewise by name; `type` is one of `f d l p s c b ?`.
- At most 100000 entries are returned per response; `truncated` is true when
  more exist. An indexed `list` reflects index contents (an `--ignore` index
  omits ignored/hidden entries).
- Optional `limit` caps the returned entries (still sorted from the start).

### Search (current folder or whole index)

```json
{"op":"search","pattern":"*.c","in":"/home/u/Projects/atfind","limit":200}
{"ok":true,"count":1,"source":"index","results":["/home/u/Projects/atfind/src/atfind.c"]}
```

Fields mirror the CLI:

| Field | Type | Meaning |
|---|---|---|
| `pattern` | string (required) | Wildcard/substring, or regex with `regex: true` |
| `in` | string | Scope to a directory subtree (same as `--in`) |
| `type` | string | `f`, `d`, `l`, `p`, `s`, `c`, `b`, `a` (comma-separated) |
| `exclude` | string array | Exclude globs (basename, or full path if contains `/`); max 64 |
| `limit` | integer ≥ 0 | Stop after N matches (0 = unlimited) |
| `maxdepth` | integer ≥ 0 | Depth relative to the walk/scoped root |
| `exact`, `regex`, `path` | boolean | Same semantics/incompatibilities as CLI |
| `ignore_case` | boolean | Force case-insensitive (default smart-case) |
| `hidden`, `ignore`, `no_ignore`, `follow` | boolean | Same as CLI/traversal flags |
| `size`, `mtime`, `perm` | string | Same filter specs as CLI (force a direct walk) |

- `source` is `"index"` when the query was answered from the index, otherwise
  `"walk"`.
- Results are full paths in `results`. Indexed results preserve indexed paths,
  including followed symlink aliases when the index was built with `--follow`.
- Search uses the index build-time ignore/follow flags unless overridden; a
  request that the index cannot represent (metadata filters, ignore/hidden/
  follow mismatch, or an uncovered `in` directory) falls back to a bounded
  direct walk automatically.

### Quit

```json
{"op":"quit"}
{"ok":true,"bye":true}
```

## Terminal/script use without a session

`atfind --in DIR [OPTIONS] PATTERN` offers the same directory-scoped query on
the command line (full indexed paths, `--maxdepth` relative to `DIR`, direct
walk fallback when uncovered).
