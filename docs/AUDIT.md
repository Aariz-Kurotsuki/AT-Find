# Safety, resource and reliability audit

Date: 2026-12-24. Binary: `atfind 0.4.0` audit baseline; renamed to `atfind` and extended in 0.6.0 (v4 format unchanged, C, libc + optional libzstd). See the v0.5/v0.6 notes below.

## Checks run

| Check | Result |
| --- | --- |
| ASan + UBSan basic build/query/exact/direct/status/error paths | clean, no leaks |
| Corrupt/truncated index fuzzing (ASan/UBSan): 716 v1, 1,668 v2, 4,590 v3 profiles, 1,400 refresh sidecar/index, 900 after path-cache patch, 1,200 v4 checksum meta/index refresh + queries, 150 v0.5 regex/path/type/limit queries, 300 v0.6 exclude/maxdepth fallback queries | 0 crashes / UB reports (10,924 total: 2,384 v1/v2 + 8,540 v3/v4/v0.5/v0.6-era) |
| v4 checksum corruption tests (root, block directory, dirs, offsets, occurrences, name blocks, header checksum, meta payload/magic) | detected before use: invalid root/block/header falls back to walk; section/block damage returns clean error; refresh falls back to full rebuild |
| Concurrent queries during atomic rebuilds (hybrid) | 120/120 correct, 0 failures |
| Concurrent refresh + queries (25 refreshes, 28 queries) | 0 failures; final state identical to `find` |
| Failed rebuild/refresh replaces existing index or sidecar? | No — sha256 of both unchanged on write failure; recovers after rename |
| Refresh correctness (synthetic 1.3k–3.1k entries, fast/hybrid/compact) | no-change leaves index+meta untouched; add/delete/rm/rename/new nested/chmod unreadable→readable full sorted paths identical to `find`; profile preserved unless explicit mismatch |
| Temp files left after builds/failures | none |
| Unreadable directories | 546 skipped and counted on home build |
| Result correctness vs `find` | 123 home `*.desktop` (full sorted paths identical), 305 `-i atlas` (final; 302 earlier), 1 exact; multi-block synthetic tree identical on all 3 profiles |
| Symlink root | builds and walks canonical target |
| Bad arguments / unknown profile / missing index / missing status | clean error or fallback, no crash |
| Same-directory/wildcard/case behaviour | matches `find` (`-i`/exact/or wildcard) |
| `NO_ZSTD=1` build | writes/reads raw v4, refresh works raw; rejects compressed cleanly with walk fallback; corrupt raw section detected |
| `/usr` refresh parity (HDD) | 462,173 entries (`find -mindepth 1`), 503 `*.desktop` sorted paths identical, no-change median 64 ms |

## Footprint and resource use

| Measure | atfind (hybrid default) | find | fd | rg | plocate |
| --- | --- | --- | --- | --- | --- |
| Binary | 218 KiB (223,000 B), libc + libzstd (raw build: libc only) | 268 KB | 3.5 MB | 5.5 MB | 331 KB |
| Persistent index | 13.01 MB (12.41 MiB) home + 677 KB `.meta` (v3 fast ~18.19 / compact ~7.36; v4 adds 8.4 KB checksum metadata); `/usr` 3.76 MB + 159 KB `.meta` | 0 | 0 | 0 | 13 MB system |
| RSS, home wildcard query | ~13 MB (21 MB printing paths) | 22 MB | 90 MB | ~245 MB* | 15 MB |
| RSS, exact lookup | ~13 MB (15 MB compact path output) | — | — | — | ~15 MB |
| RSS, no-change refresh | 9.2 MB (`/usr` 28k dirs; 0 writes) | — | — | — | — |
| CPU per home query (`*.desktop` count) | ~33 ms wall | 3.97 s | 6.08 s | 8 s sys* | not indexed |
| CPU per `/usr` query (`*.desktop` count) | ~14 ms wall | 870 ms | 1.46 s | 1.49 s | 30 ms |
| Idle CPU / daemon | 0% — no daemon | 0% | 0% | 0% | updatedb service |
| Index bytes/entry | 7.5 B hybrid (11.1 fast, 4.5 compact) | — | — | — | 21.3 B |
| Cold home query (evict index pages) | 188 ms scan / 149 ms exact | 83.7 s cold | 48 s cold | — | — |

\*rg home full scan was an outlier: 28 s wall and ~273 J; `rg --files -g '*.desktop' /usr`
also returned 488 vs 502 for the other tools.

v4 re-measurement (2026-12-24, final checksum build): home hybrid build
1,726,921 entries, 539,367 names, 128,214 dirs, 1,054 blocks, 13,013,764 B index
(12.41 MiB), 677,106 B sidecar, 3.50 s wall (3,496 ms built-in; 546 unreadable
dirs); warm home `*.desktop` count 33–35 ms (123 results), paths 54–64 ms, exact
count 1.8–2.1 ms, `-i atlas` count 76–88 ms. `/usr` hybrid: 462,173 entries,
426 blocks, 3,758,669 B index, 158,697 B sidecar, 503 `*.desktop`; warm count
13.8 ms, paths 34.2 ms, exact count 1.7 ms, no-change refresh median 64.3 ms
(61–64 ms built-in) with index+meta untouched. Checkpoint overhead is +40 B in
the header and +8 B per block (+8,472 B home, +3,448 B `/usr`).

## Fixes made during the audit

- Root paths are canonicalised with `realpath`/`stat`, so symlinked directories work.
- String-pool offsets and reconstructed paths are bounded against 32-bit/size overflow;
  max path length capped at 64 KB.
- Hash bucket offset alignment validated before mmap probing.
- Extra positional arguments rejected instead of silently ignored.
- JSON status escaping fixed for missing-index output.

## v2 changes (storage fix)

- New on-disk format v2: deduplicated, sorted, front-coded unique names in 64-name
  restart blocks; CSR occurrence table with 4-byte packed `(dir_id << 4 | type)`;
  compact 8-byte dir records; hash buckets removed (binary search for exact lookups).
- Home index 69.37 MB → **19.15 MB** (11.1 B/entry; plocate 21.3 B/entry); `/usr`
  16.56 MB → **5.20 MB**.
- Query RSS 56 MB → **13.9 MB**; home `*.desktop` 42 ms → **28 ms**; `-i atlas`
  174 ms → **76 ms**; exact 1.1 ms; cold scan 2.5 s → 0.65 s.
- One build_path buffer-sizing overflow was found by ASan while validating v2 and
  fixed (allocate the 64 KB cap, keep all append checks); v2 fuzz (1,668 cases) and
  150/150 concurrent rebuild/query checks pass afterwards.

## v3 changes (profiles + optional zstd)

- v3 format: 512-name front-coded blocks (better compression, fewer frames);
  per-section zstd frames selected by profile flags in `reserved` (dirs, name
  offsets, occurrences, name blocks), lazy-loaded on first use with a reused
  `ZSTD_DCtx`. Raw v3 indexes (flags 0) were readable in v3; v4 is a breaking
  format change.
- Profiles (`--profile`): `fast` raw (19.06 MB home, 5.41 MB `/usr`), `hybrid`
  default zstd dirs+occurrences (12.96 MB home, 3.76 MB `/usr`), `compact` zstd
  all sections (7.71 MB home, 2.01 MB `/usr`). `NO_ZSTD=1` always builds raw.
- Hybrid keeps warm scans/exact counts at fast speed (29 ms scan, 1.0 ms exact
  count, 78 ms `-i atlas`) and captures ~54% of compact's storage savings; paths
  cost ~15–19 ms to inflate occurrences (55 ms) vs compact 106 ms. Compact saves
  another ~5.3 MB by compressing names/offsets but pays ~65 ms warm scans.
- Cold HDD index reads (evict index pages only): fast 599/346 ms scan/exact,
  hybrid **188/149 ms**, compact 158/104 ms (v2: 648/503 ms).
- Build: 2.5–2.9 s warm (v2: 4.77 s), 76.8 MB RSS peak.
- Validation details: zstd frame extent from `ZSTD_findFrameCompressedSize` is
  checked and the frame's content size must match the expected raw size before
  allocation; trailing padding after compressed sections is ignored safely.
  Uncompressed sections stay 4-byte aligned; compressed sections need none.
- `NO_ZSTD=1` refuses compressed indexes cleanly and falls back to a direct walk;
  the zstd build reads both raw and compressed v3 indexes.
- `--status --json` and `status.json` now publish `profile` and `compressed`;
  build line shows `, hybrid` (hybrid), `, zstd` (compact), or nothing (raw).
- v3 checks: ASan/UBSan basic + 3,150 corrupt/truncated/flag-mutated profile
  profile cases (0 crashes; 4,590 v3 total with the earlier compact run), 120/120
  concurrent rebuild/query checks, failed rebuild preserved old index, NO_ZSTD
  cross-read/fallback, multi-block synthetic tree full output diffed identical
  to `find` on fast/hybrid/compact.

## v4 changes (per-section checksums)

- On-disk format v4: `AfHeader` grows to 176 bytes with checksums for root path,
  block directory, dirs, name offsets and occurrences; block directory stores
  `(block_count + 1) × 4` offsets plus `block_count × 8` per-name-block checksums.
  The fast 64-bit non-cryptographic mixer (`af_checksum64`) is used purely for
  accidental-corruption detection, not authentication.
- Verification is lazy: root path and block directory are checked during
  `index_open`; raw/compressed dirs, offsets and occurrences are verified on first
  use (`index_ensure_*`) and cached; each name block is verified in `dec_init`
  before decoding, with a per-process bitset of verified blocks. Compressed
  sections are checksummed over their on-disk compressed frame extent; raw
  sections are checksummed over their exact byte length.
- Sidecar format version 2, magic `ATLSFM02`, adds a 64-bit payload checksum
  covering the stored payload (raw or zstd-compressed) and is validated before
  decompression/use. Version mismatch/magic mismatch is rejected and triggers a
  full rebuild, as with other invalid sidecars.
- Targeted corruption tests (hybrid): flipped root or block-directory bytes or
  header checksums are rejected at open (clean direct-walk fallback); flipped dirs
  fail path queries with clean error while count-only queries stay valid; flipped
  offsets/name blocks fail both; flipped occurrences fail path queries while
  count-only queries still succeed (lazy verification); corrupted meta payload or
  magic triggers full rebuild on refresh. 1,200 fresh ASan/UBSan corrupt
  meta/index fuzz cases (refresh + queries) produced 0 crashes/UB; these 1,200
  v4 cases bring the v3/v4-era cumulative total to 8,090; 150 bounded v0.5
  corrupt-index query cases (regex/path/type/limit/JSON/NUL) add 150 more
  (10,924 including the earlier cases).
- Format compatibility: v4 indexes are rejected cleanly by older or `NO_ZSTD=1`
  builds where compressed; v2/v3 indexes are rejected and fall back to direct walk
  until rebuilt. `make NO_ZSTD=1` writes raw v4 indexes and rejects compressed v4
  indexes cleanly.

## Incremental refresh (v4 + `.meta` sidecar)

- Sidecar `index.bin.meta`: magic `ATLSFM02`, version 2, flags (`AF_META_F_ZSTD`),
  identity (root hash/len, index size+mtime, dir/entry/name counts, generation),
  payload checksum and 32-byte per-dir records holding `dev`, `mtime_sec/nsec`,
  `ctime_sec/nsec`. Optional single zstd frame (level 6). Written atomically
  (`tmp` → `fsync` → `rename` → dir `fsync`), only after the index swap succeeds;
  failures leave both old files untouched.
- Validation: header magic/version/flag/content-size, payload checksum, exact
  record count, index identity and size/mtime must match; missing, truncated,
  corrupt or mismatched sidecar triggers a full build (and a fresh sidecar). The
  zstd sidecar requires zstd support; `NO_ZSTD=1` builds and reads raw sidecars.
- Reuse rule: a directory is reused only when `dev`, `mtime` and `ctime` all match;
  changed dirs are rescanned and old occurrences dropped. Unreadable and foreign
  (`st_dev != root_dev`) directories are indexed empty with `lstat` metadata so
  they stay unchanged until permissions/mount change. Old empty dirs map as
  unchanged. Implicit refresh preserves the existing index profile via header
  flags; an explicit `--profile` that differs forces a full rebuild (matching
  profile stays incremental). `--build`/`--rebuild` always rebuild fully.
- Self-skip sentinel: the index's own directory entry is indexed, but its contents
  are skipped via `AF_META_IGNORED_SEC` so writing `index.bin`/`.meta`/`status.json`
  does not dirty the root forever. Disabled when the index directory is the root.
- Path output cache: lazily caches resolved directory paths in `AfIndex`
  (`dir_paths`, max 4M dirs, 64 MB of path bytes) and falls back to the original
  chain walk if cache allocation/budget is unavailable. Count-only/exact-count
  never builds it. This removes the `O(occurrences × depth × block decode)`
  pathology on broad wildcards; count still stays at 0.19 s for home `*`.
- Final validation: 1,400 refresh sidecar/index corruption cases, 900 fresh
  ASan/UBSan cases after the path-cache patch, and 1,200 v4 checksum meta/index
  cases with refresh + queries (0 crashes/UB); ASan refresh flow and full sorted
  path parity on fast/hybrid/compact; concurrent refresh/query and write-failure
  preservation; `/usr` no-change median 64 ms with untouched index+meta; home
  `*.desktop` 123 paths and `/usr` `*.desktop` 503 paths identical to `find`.


## Remaining limitations (honest)

- Incremental refresh is directory-metadata based (`dev` + `mtime` + `ctime`) and
  never reads file content; any changed directory still rewrites the whole index
  (~1.7 s warm on active home), while no-change `/usr` takes 64 ms and writes
  nothing. Live home rarely reaches a no-change state due to session/browser I/O.
- Sidecar adds 677 KB compressed for home (159 KB `/usr`, v4); its integrity is
  checked by magic/version, identity fields and a payload checksum, so corruption
  triggers a full rebuild.
- Index-directory contents are excluded by design while the directory entry stays
  visible; if that directory is the walk root, exclusion is disabled.
- Default hybrid pays ~15–19 ms zstd decode only when printing paths; compact
  pays ~2.2× warm scan CPU; fast stores 18.2 MB home.
- Cold hybrid exact lookup still pays ~0.15 s of HDD page faults.
- Query scan is single-threaded; zstd decompression is not parallelized.
- Pattern matching is against basenames only; no content search. Pathological glob
  patterns can backtrack (pattern length capped at 4096).
- Checksums are 64-bit non-cryptographic integrity checks for accidental
  corruption, not tamper protection; verification is lazy (sections on first use,
  name blocks as decoded), so damage in an unused section may go unnoticed until a
  later query/refresh. Corrupt data still returns clean errors/fallback; 10,924
  cumulative fuzz cases (including 1,200 v4 checksum cases and 150 v0.5
  query-option cases) confirm no
  out-of-bounds reads on the tested builds.
- Format v4 is not backward-compatible with v2/v3 indexes; rebuild with `--build`
  after upgrading.
- `status.json` is 0644 while `index.bin` is 0600; it contains counts only, no paths.


## v0.6 rename and filter checks

- Renamed binary, source file, man page, cache path, package and docs from
  `atlas-find` to `atfind`; legacy `$ATLAS_FIND_INDEX` fallback retained.
- `--exclude` (max 64 patterns; basename globs or full-path when the pattern
  contains `/`) and `--maxdepth` (bounded depth walk, `index_ensure_depths()`
  validates parent chains and overflow) added without changing on-disk format.
- Parity with `find` confirmed for indexed and direct-walk queries: exclude
  exact/glob/path/substring, maxdepth 0–3, combined type+exclude+maxdepth,
  JSON/limit, NUL and error exit codes.
- Path formatting buffer is now lazy/growable (256 B initial, bounded by
  `AF_MAX_PATH`); peak RSS unchanged from 0.4.0 in repeated measurements.
- Optional systemd user timer (`contrib/systemd/atfind-refresh.{service,timer}`)
  runs `atfind --refresh --quiet` at idle I/O priority; no daemon or polling.

## v0.6.1 correctness/safety hardening

- Packed occurrence scratch in the builder is now 8 bytes per entry
  `((dir_id << 4) | type, name_id)` instead of 12, with a hard invariant
  `dir_id < 2^28` enforced before packing; the decoder already validates
  `dir_id < dir_count` and the type nibble in both scan and count paths.
- Atomic replacement hardening: all temp files (index, sidecar, `status.json`)
  are created uniquely with `O_CREAT | O_EXCL | O_NOFOLLOW` and mode 0600,
  fully written with a zero-write guard, `fsync`ed, renamed, and their parent
  directory `fsync`ed (best effort) so a crash cannot leave a half-written
  index or stale directory entry.
- Bounds/size guards: `name_data_size` and the final layout are rejected if
  they exceed the 32-bit format offset space; `join_path` checks size overflow;
  name/occurrence/directory growth paths check `SIZE_MAX` before `xrealloc`
  and copy both directory arrays atomically on grow.
- `tests/test_atfind.py` (`make check`) adds focused regression coverage:
  `find` parity for a 0.6.0-style matrix, corrupt index headers, malformed
  sidecars, concurrent file churn during repeated refresh, read-only cache
  atomic-failure preservation, and low-memory clean failure (skipped for
  sanitizer builds, whose runtime needs a large address space).
- Full suite passes under normal, ASan+UBSan (`-fsanitize=address,undefined`)
  builds; a 4 MB `RLIMIT_AS` probe fails cleanly with no partial index.


## v0.7.0 filter/ignore/follow pass

- New metadata filters (`--size`, `--mtime`, `--perm`) use the bounded direct
  walk only; parsing rejects bad syntax and overflow, permission masks are
  capped to octal `07777`, and time arithmetic is checked. The index format
  stays v4; metadata filters never claim to be answered from indexed data.
- New opt-in ignore engine (`--ignore`, `--no-ignore`, `--hidden`):
  per-directory `.gitignore`/`.ignore`/`.fdignore` files are opened with
  `O_NOFOLLOW`, only regular files are read, reads are capped at 64 KiB per
  directory, rules are capped at 4096 per directory and 4096 bytes per pattern,
  and glob path matching has fixed segment limits. Ignored directories are not
  descended; nested rules inherit and negate in order.
- New opt-in symlink-directory following (`-L/--follow`):
  - Cycle protection uses an ancestor `(dev, ino)` chain (not global inode
    dedup, so distinct non-nested aliases remain listable); loops or
    unresolvable targets are recorded as symlinks.
  - The chain arena is capped at 1,000,000 followed directories, depth is
    bounded by `AF_MAX_DEPTH` (1024), and paths by `AF_MAX_PATH` (65536).
  - Metadata filters stat each entry; `--follow` only needs `fstatat` for
    directories, symlinks and unknown `d_type` (regular files keep the `d_type`
    fast path), and normal walk/ignore traversal keeps the same fast path.
- Build-time `--ignore` / `--follow` are recorded in two reserved format-v4
  header bits (`AF_F_IGNORE=256`, `AF_F_FOLLOW=512`) and the sidecar flag bit;
  unset flags leave v4 indexes byte-compatible. Queries adopt index build flags
  when a direct walk is required, and `--refresh` preserves those flags while
  rebuilding fully (incremental sidecar does not model ignore/follow contexts).
- Sidecar metadata load/write validates the new flag bit alongside zstd and
  still checks payload checksum, index size, generation, root and mtime.
- `tests/test_atfind.py` adds coverage for size/mtime/perm filters (including
  invalid specs), ignore rules/negation/hidden toggle, `--no-ignore`, ignore
  index build/query/refresh, follow loop cutting and alias output, follow index
  build/filter/refresh, and combined follow+ignore behavior. Full suite passes
  under normal and ASan+UBSan builds (low-memory RLIMIT_AS skipped for sanitizer
  builds as before).

## v0.8.0 file-browser interface pass

- `--in DIR` resolves the directory against the index lexically first, then by
  canonical `realpath`; components are matched against the directory table with
  bounds checks. The subtree mask is one byte per directory and is capped at
  64M directories; `--maxdepth` on scoped index queries is offset by the scoped
  directory's depth (no absolute-depth leakage). Uncovered/outside directories
  fall back to the bounded direct walk rooted at `DIR`.
- `--session` is a local stdin/stdout JSON-lines server with no daemon/socket:
  - Requests are read with a fixed 64 KiB line buffer (oversized lines are
    drained and rejected without allocating unbounded memory); at most 256
    object fields and 128 array items are accepted; recursion is not supported.
  - The JSON parser validates escapes/UTF-8 surrogates, rejects control bytes,
    non-integer numbers, wrong field types and malformed syntax, and frees all
    partially parsed state on error. A malformed request replies with an error
    and leaves the session alive.
  - `list` uses a per-directory entry adjacency built from the validated
    name-offset/occurrence tables (`index_ensure_offsets` + `index_ensure_occ`),
    capped at 4M entries and 1M directories; larger or corrupt tables fall back
    to a bounded `getdents64` filesystem listing. Responses are capped at
    100000 entries with a `truncated` flag. Indexed listing validates path,
    name-id and entry bounds on every entry.
  - `search` builds the same `Matcher` and metadata/ignore/follow globals as
    the CLI, reuses `query_open_index`/`direct_walk`, captures JSON output in a
    bounded-per-request `open_memstream`, and supports `reload` to remap the
    index after refresh. Invalid regex/flags/types produce error responses.
  - The directory adjacency, scope mask, entry adjacency, and per-request
    buffers are freed on reload/exit/error; sanitizer runs (ASan+UBSan) are
    clean.
- New regression coverage (`tests/test_atfind.py::test_browser_interface`)
  covers `--in` parity/maxdepth/fallback/direct-walk, alias paths on follow
  indexes, session ping/info/list/search/reload/EOF/quit, filesystem and walk
  fallbacks (missing index, outside directory, metadata filters), ignore/hidden
  toggles, malformed/oversized/invalid requests, and no-index sessions.
