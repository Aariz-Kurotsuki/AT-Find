# atfind 0.6.0 — handoff / context report

Written 2026-12-24 for a knowledgeable collaborator who is helping improve
`atfind`. Everything below is current as of commit `f13f94f` (tag `v0.6.0`,
pushed to `git@github.com:Aariz-Kurotsuki/AT-Find.git`).

## 1. What this project is

`atfind` is a user-owned filename index for Linux, written in C (one source
file, `src/atfind.c`, ~3,360 lines, libc + optional libzstd). It is a node in
the "ATLAS constellation" of personal tools under `~/Projects/`.

It exists to beat the usual search tools on this machine:

- `find` over the home directory costs ~8.7 s warm and 83.7 s cold on a 1.44M
  file btrfs-on-HDD home.
- `fd` is faster (~1.9 s warm) but burns about 2× CPU.
- `plocate` is instant but its system index contained **zero** `/home/artix`
  entries, and it is a daemon/system-database model.

`atfind` keeps a compact mmap-able index of the user's home under
`~/.cache-mango/atfind/` (constellation cache convention) and answers queries in
milliseconds with no daemon and no root:

- wildcard / substring basename queries: ~15–30 ms on home, ~13–22 ms on `/usr`;
- exact filename lookups: ~1–2 ms warm (binary search over the sorted dictionary);
- POSIX extended regex (`-r`), full-path matching (`-p`), type filters (`-t`),
  excludes (`-E`), max depth (`-d`), limit (`-l`), NUL output (`-0`), JSON,
  count-only;
- incremental `--refresh` using a validated per-directory metadata sidecar;
- optional systemd user timer that refreshes at idle I/O priority.

Project rules (from `~/Projects/AGENTS.md`): fastest, safest, lightest,
unique, from scratch, "tip of the iceberg" (simple surface, complex inside).
Keep it tiny; no heavy deps, no daemons, no telemetry, no network calls.

## 2. Repository layout

```
~/Projects/atfind/
  src/atfind.c                     single-file implementation, 0.6.0
  atfind.1                         man page (troff), version 0.6.0
  Makefile                         build / install / uninstall / install-timer
  README.md                        user-facing docs, timings, limitations
  LICENSE                          MIT
  docs/AUDIT.md                    safety/validation/fuzz history
  docs/BENCHMARKS.md               measurements vs find/fd/rg/plocate, v1→v0.6
  contrib/systemd/
    atfind-refresh.service         oneshot: %h/.local/bin/atfind --refresh --quiet
    atfind-refresh.timer           OnStartupSec=2min, OnUnitActiveSec=15min
  packaging/aur/PKGBUILD           0.6.0, builds from deterministic tarball
  packaging/aur/README.md          local makepkg validation + AUR instructions
  packaging/aur/atfind-0.6.0.tar.gz  gitignored local release tarball
```

Installed artifacts on this machine:

- `~/.local/bin/atfind` (0.6.0)
- `~/.local/share/man/man1/atfind.1`
- `~/.cache-mango/atfind/index.bin` (~13 MB hybrid home index),
  `index.bin.meta` (~642 KB sidecar), `status.json`
- `~/.config/systemd/user/atfind-refresh.{service,timer}` — enabled and active.

The project was renamed from `atlas-find` to `atfind` in 0.6.0. The old names
are gone except the legacy `$ATLAS_FIND_INDEX` env fallback and mentions in
history/docs. Remote: `git@github.com:Aariz-Kurotsuki/AT-Find.git`; the repo
uses Git SHA-256 object format (`git init --object-format=sha256`).

## 3. On-disk format (v4, magic `ATLSFND4`)

One flat file, little-endian, packed structs. Header (`AfHeader`) carries:

- magic, version=4, flags (which sections are zstd-compressed:
  `AF_F_ZSTD_DIRS/OFFS/OCC/NAMES`, combined into the three profiles),
- generation counter, root offset/length/id, block size (512),
- counts: `entry_count`, `dir_count`, `name_count`, `block_count`,
- section offsets: block directory, dirs, name offsets, occurrences, name data,
- 64-bit non-cryptographic checksums (`af_checksum64`): `root_chk`,
  `block_index_chk`, `dirs_chk`, `offsets_chk`, `occ_chk`.

Sections in order:

1. **Root path** (string).
2. **Block directory**: `block_count` offsets + `block_count` 64-bit checksums.
3. **Directory table** (`AfDir2`): `{ uint32 parent; uint32 name_id; }`.
   Root has `parent = name_id = AF_NONE`. Directory paths are not stored;
   they are reconstructed lazily by walking parents and caching results.
4. **CSR name offsets**: `name_count + 1` `uint32` offsets into occurrences.
5. **Occurrences**: `entry_count` packed `uint32` = `(dir_id << 4) | type`,
   grouped by `name_id`. `type` is the `d_type` nibble (DT_REG=8, DT_DIR=4,
   etc.) stored in the low 4 bits, so `-t` filtering is free.
6. **Name data**: unique basenames deduplicated, sorted (bytewise
   `name_compare`), front-coded in atomic blocks of 512 names. Each name is
   stored as `(shared prefix length varint, suffix length varint, suffix
   bytes)`. Block boundaries restart the prefix state, giving random access.

Design notes:

- Exact lookups binary-search the block directory using each block's first
  name, then decode one block linearly. No hash table on disk.
- Sections are verified lazily on first use (`index_ensure_occ`,
  `index_ensure_dirs`, `index_ensure_offsets`, `index_verify_block`), with
  verified blocks cached in a per-process bitset. Root and block directory are
  verified at open.
- Compressed sections are loaded on demand via a reused `ZSTD_DCtx`, after
  checking the checksum and the zstd frame's declared content size.
- All accesses go through `in_bounds()` / `section_bounds()`; corrupt or
  truncated input must fail cleanly (direct-walk fallback at open, or a
  `corrupt index data` error for damaged content).

Three build profiles (`--profile`, zstd level 6):

| profile | compressed sections | home size | `/usr` size | notes |
| --- | --- | --- | --- | --- |
| `fast` | none (`NO_ZSTD=1`) | ~18.2 MB | ~5.4 MB | fastest path output, ~3× slower cold reads |
| `hybrid` (default) | dirs + occurrences | 12.4 MiB (13.0 MB) | 3.76 MB | warm scans at fast speed; pays ~20–30 ms only when printing paths |
| `compact` | all four | ~7.4 MB | ~2.0 MB | ~4.5 B/entry, fastest cold reads, ~65 ms full scans |

Format v2/v3 indexes are rejected (fallback to direct walk) until rebuilt.

## 4. Build path (`build_index`)

- Uses `getdents64` only, never `stat` per file; one `stat` per directory for
  the root device and metadata.
- Directory stack (`TaskStack`) with explicit heap paths (`AF_MAX_DEPTH=1024`,
  `AF_MAX_PATH=65536`, `AF_MAX_NAME=4096`).
- Collects entries into a temporary in-memory `BuildState`: byte-pool for
  names + open-addressed hash map (`name_hash`, `find_or_add_name`), dir
  vector, occurrence vector (`add_occ`), then sorts names and dirs in memory
  (`name_ref_cmp`, `dir_name_ref_cmp`), assigns ids, and emits the file
  sections with checksums. Peak memory during a full home build is ~77–103 MB.
- Atomic write: write to a temp path in the same directory, `fsync`, `rename`
  over the old file. Old index stays valid if anything fails.
- Skips the index's own cache directory contents via a sentinel (the directory
  entry itself remains); disabled if the index lives inside the walk root.
- Unreadable directories are stored as empty with valid metadata so refresh
  stays stable until permissions change.
- Writes `status.json` next to the index (0644; counts only, no paths) and
  the sidecar `index.bin.meta`.

### Incremental refresh

Sidecar format `ATLSFM02` v2: header with magic/version/flags, dir_count,
generation, index size, entry/name counts, index mtime, root hash, payload
checksum; payload is one `AfDirMeta` (32 B) per directory: `dev`, `mtime`
sec/nsec, `ctime` sec/nsec. Optionally zstd-compressed (`AF_META_F_ZSTD`).

Two special metadata values: `AF_META_INVALID_SEC` (directory could not be
stat'd) and `AF_META_IGNORED_SEC` (the index cache directory).

`--refresh`:

1. Opens/validates the old index and sidecar (identity fields, payload
   checksum, root hash, dir count, generation).
2. Walks the root again with `getdents64`; for each directory compares its
   `dev`/`mtime`/`ctime` with the stored `AfDirMeta`.
3. Unchanged dirs reuse their old entries; changed dirs are rescanned and
   their old occurrences dropped. Works through `OldInfo` / `RefStack`
   (`old_load_dir_names`, `old_build_children`, `old_child_lookup`).
4. If nothing changed: prints `index up to date`, rewrites **nothing** (64 ms
   on `/usr`).
5. If something changed: rebuilds the full file atomically but preserves the
   current profile unless `--profile` explicitly names a different one.
6. Missing/corrupt/mismatched sidecar falls back to a full build.

On the live home directory, refresh typically reuses ~128,029 of 128,214 dirs
and still rewrites the full index in ~1.8 s because browser/session/cache
directories change constantly. `up to date` is rare on home; common on `/usr`.

## 5. Query path

CLI parsing in `main` (all flags in `--help`/man page). `Matcher` holds:

- pattern, length, `icase`, `exact`, `regex`, `path`, `wildcard`,
- compiled `regex_t` (POSIX ERE via libc `<regex.h>`, `REG_EXTENDED |
  REG_NOSUB`; smart-case: unless `-i`/`-s` given, case-insensitive unless the
  pattern contains an unescaped uppercase letter — escaped chars skipped),
- `type_mask` (16-bit),
- up to 64 excludes: each with pattern/length, `path` flag (pattern contains
  `/`), `wildcard` flag; basename exact/glob or full-path glob/substring,
- `has_maxdepth`/`maxdepth`.

`emit_occurrences()` per matched unique name:

- **Fast count path**: when `--count` and no path-match/path-exclude/maxdepth,
  adds `end - start` or scans occurrence type nibbles; no path formatting.
- Otherwise, for each occurrence: check type, compute depth via
  `index_ensure_depths()` (lazy per-dir depth memo, validated parent chain),
  format full path into a reusable lazy-growable buffer
  (`path_buf_reserve` starts at 256 B, capped at `AF_MAX_PATH+1`) using a
  lazy directory-path cache (`dir_path_get`, 64 MB / 4M-dir cap), apply
  `--path` and path-exclude matching, emit, count, honor `--limit`.

`query_index()`:

- `--exact` without `-i`/wildcard/path/regex uses `exact_find_name()`
  (binary search over block first names + one block decode).
- Otherwise streams all blocks via `BlockDec`, filters excluded names, runs
  `matcher_matches()`, and emits occurrences. Names are deduplicated in the
  index; each matching unique name emits all its occurrences.

`direct_walk()` (used by `--no-index`, missing/corrupt index, and
`--root` fallback):

- iterative directory stack, `open(O_DIRECTORY|O_NOFOLLOW)`, `fstat` checks the
  same `st_dev` as root (does not cross filesystems), `getdents64`, handles
  `DT_UNKNOWN` with `fstatat`, honors type/exclude/maxdepth/limit/path/regex,
  reconstructs paths only when needed. It does **not** follow symlinked dirs
  and does not cross devices.

Output modes: plain newline paths, `-0` NUL, `--json` array (pretty-printed,
one path per line), `--count`. `--json` + `-0` is rejected; `--exact` cannot
combine with `--regex` or `--path`.

`--status [--json]` opens the index read-only and reports format, profile,
compressed flag, presence, path, counts, bytes, generation, root.

Default index resolution (`default_index_path`):

1. `$ATFIND_INDEX` (or legacy `$ATLAS_FIND_INDEX` if the new one is unset)
2. `$XDG_CACHE_HOME/atfind/index.bin`
3. `$HOME/.cache-mango/atfind/index.bin` if `~/.cache-mango` exists
4. `$HOME/.cache/atfind/index.bin`

## 6. Timer / freshness setup

`contrib/systemd/atfind-refresh.service` (source install):

```
Type=oneshot
ExecStart=%h/.local/bin/atfind --refresh --quiet
Nice=10
IOSchedulingClass=idle
```

Timer: `OnStartupSec=2min`, `OnUnitActiveSec=15min`, `RandomizedDelaySec=60`,
`AccuracySec=30s`, `Persistent=false`, `WantedBy=timers.target`.

Installed with `make install-timer` (copies units to
`~/.config/systemd/user/`, runs `systemctl --user daemon-reload` and
`enable --now`). Verified active, next trigger ~15 min out, one manual
`systemctl --user start atfind-refresh.service` succeeded (status 0). A
changed-home refresh peaked ~103 MB RSS / 1.4 s CPU over 2.3 s and exits.
Idle cost between runs is zero (the timer is a kernel timer, no polling
process). `uninstall-timer` disables and removes units.

The packaged PKGBUILD installs units to `/usr/lib/systemd/user/` with
`ExecStart=/usr/bin/atfind --refresh --quiet`; users enable them manually.

Note: the user systemd manager on this machine has `HOME=/home/artix` and
**no** `XDG_CACHE_HOME`, so the timer resolves to
`~/.cache-mango/atfind/index.bin` via the `~/.cache-mango` preference. The
interactive shell is `MANGO_ISOLATED=1` with XDG redirected under
`~/.freecode/native/...`; for live tests run e.g.
`env -u MANGO_ISOLATED -u XDG_CONFIG_HOME -u XDG_DATA_HOME -u XDG_STATE_HOME -u XDG_CACHE_HOME -u ATFIND_INDEX -u ATLAS_FIND_INDEX HOME=/home/artix atfind ...`.

## 7. Measured results (quick reference)

From `docs/BENCHMARKS.md` and `docs/AUDIT.md` (all numbers on this machine,
warm page cache unless noted):

- Home hybrid index: 1,727,332 entries, 128,217 dirs, 539,805 unique names,
  1,055 blocks, 13,061,315 bytes, sidecar ~642 KB.
- `/usr` hybrid: 462,173 entries, 3,758,669 B, sidecar ~159 KB.
- `/usr` query timings (warm): `*.desktop` count 13.3 ms / paths 21.6 ms;
  `-t f '*.desktop'` 18.0/21.3 ms; `-r -i atlas` 52.8/59.3 ms;
  `-p '*/bin/*.desktop'` ~600 ms; all count 14.4 ms; all paths 444.7 ms.
- Home: `*` count ~35 ms; all 1.7M paths ~2.9 s; `*.desktop` count ~31 ms.
- Peak RSS (median, same v4 indexes): `/usr` wildcard count 5.1–5.4 MB,
  `/usr` paths ~7.7 MB, exact count ~3.3 MB, home `*` count ~12.8 MB,
  home `*.desktop` paths ~22.5 MB. Essentially unchanged from 0.4.0.
- Refresh: no-change `/usr` 64 ms; changed live home ~1.7–1.8 s; full home
  build ~1.8–4.2 s warm, transient peak ~77–103 MB.
- Safety testing: 10,924 cumulative corrupt-index fuzz cases (v1/v2/v3/v4,
  sidecar, v0.5 query options, 300 v0.6 exclude/maxdepth fallback cases) under
  ASan/UBSan — 0 crashes/UB. Parity against `find` for wildcard/exact/type/
  regex/path/exclude/maxdepth/limit/JSON/NUL/exit codes, both indexed and
  direct-walk.
- Packaging: `atfind-0.6.0.tar.gz` SHA-256
  `c5373ca98b518efb2c50e5843bdea2488591688cf954e60ab9c2bf355f2842ac`;
  `makepkg -f` passes from `/tmp` copy; package contains `/usr/bin/atfind`,
  man page gz, LICENSE, and the two user timer units (`atfind 0.6.0`).

## 8. Known problems / limitations (honest list)

1. **Refresh granularity is coarse.** Any changed directory triggers a full
   atomic index rewrite (all sections are re-emitted). On the live home, a
   handful of changed dirs means a ~1.8 s rewrite + ~0.65 MB sidecar rewrite.
   It is atomic and safe, but not "only patch what changed".
2. **Freshness is a snapshot.** The optional timer closes most of the gap,
   but between runs new files are invisible to indexed queries (the direct
   walk sees them, but is slow on HDD). No inotify/fanotify watcher (deliberate:
   avoids a daemon). Timer interval is 15 min.
3. **Query is single-threaded.** One core; no parallel block scanning or
   zstd decompression. Probably fine at current speeds, but could help on
   HDD cold reads and home all-paths scans.
4. **`--path` and `--regex` are expensive.** `--path` expands a full path for
   every occurrence even for `--count` (~600 ms on `/usr`), because the
   full path is matched per occurrence; regex scans every unique name
   (~53 ms on `/usr`).
5. **No metadata/content filters.** No size, mtime, permission, owner, or
   content search; no symlink-directory traversal (`open(O_NOFOLLOW)` in
   direct walk; build walk uses `getdents64` and does not descend symlinks);
   no xdev flag config (direct walk always refuses other devices). No
   ignore-file support (`.gitignore`, `.fdignore`); only `-E` patterns.
6. **Memory during build/refresh.** Full build/refresh of a drifting home
   peaks ~77–103 MB in memory (`BuildState` stores names, hash map, dirs,
   occurrences, sort refs before writing). Queries are small (~3–13 MB), but
   the timer's transient 100 MB spike may be undesirable on constrained
   systems; a streaming/external-sort build or a chunked merge could lower it.
7. **Path cache bound.** `dir_path_get` caps total cached dir-path bytes at
   64 MB and dirs at 4M; beyond that it recomputes ancestor chains every
   time. Fine for current 128k dirs, worth knowing.
8. **Checksums are integrity-only, lazy.** 64-bit non-cryptographic
   (`af_checksum64`); damaged unused sections may not be noticed until
   accessed. `status.json` is 0644 while `index.bin` is 0600 (counts only, no
   paths).
9. **AUR upload blocked.** Maintainer's AUR account issue. PKGBUILD is local
   tarball based; once GitHub repo is public the source can switch to the tag
   archive URL (`https://github.com/Aariz-Kurotsuki/AT-Find/archive/refs/tags/v$pkgver.tar.gz`)
   and `updpkgsums`. GitHub repo now exists and pushes work.
10. **Naming legacy.** Some docs/comments still say `atlas-find` / "v0.4
    audit baseline"; `ATLAS_FIND_INDEX` is kept for compatibility. Repo
    directory was renamed to `~/Projects/atfind`.
11. **Potential edge cases worth auditing further:**
    - `--regex` is POSIX ERE; pattern length capped at 4096; no RE2-style
      linear-time guarantee (libc regex can backtrack on pathological
      patterns).
    - `emit_occurrences` depends on `index_ensure_offsets` / `index_ensure_occ`
      / `dir_depths` returning valid bounds; validated in fuzzing, but the
      depth array is `uint32` per dir (4 bytes * 128k = ~0.5 MB).
    - `--json` writes paths one per line inside brackets; not compact single
      line (valid JSON, larger output).
    - Direct walk uses 65,536-byte buffers and a heap stack; path building
      failures free cleanly. The full build uses a heap task stack limited by
      `AF_MAX_PATH` (65536) rather than an explicit depth cap; `AF_MAX_DEPTH`
      (1024) applies to indexed path/depth reconstruction and depth validation,
      so trees deeper than 1024 levels can be indexed but path reconstruction
      fails for them.
    - `read`/write loops use `write_all` but no short-write handling for
      `fsync` errors on all platforms; atomic rename is the safety net.
    - `index.bin.meta` sidecar is per-dir only, and `index_mtime` identity
      check makes a manually copied/replaced index force a full rebuild.

## 9. Ideas / next steps (if useful)

- **Streaming or chunked build** to cut the ~100 MB build peak (e.g. write
  sections incrementally, external sort, or reuse old names).
- **Faster `--path` count**: precompute or cache directory path prefix per
  dir while scanning? Currently full path constructed per occurrence. Could
  evaluate directory prefix once per dir and match the entry name inline, or
  build a per-dir path and append name.
- **Optional parallel block scan** for the full dictionary scan / regex /
  path queries (thread pool bounded by CPU, no daemon).
- **mtime/size index fields** would change format (probably v5) and increase
  size; decide whether worth it. Could store optional metadata only for
  files, or use a sidecar.
- **Ignore rules** (`--ignore-file`, default `.gitignore`/`.fdignore`) and
  `--hidden`/skip-hidden flag; currently hidden entries are indexed and
  matched by `*` (build and direct walk skip only `.`/`..`; `-E '.git'` can
  exclude specific names, but there is no default hidden skip).
- **Freshness**: optional shorter interval, `atfind --refresh` after shell
  install hooks, or `systemd.path` unit watching key dirs; avoid inotify
  daemon unless needed.
- **Packaging**: switch PKGBUILD source to GitHub tag archive once public;
  add `install` hook to enable timer (or docs only); AUR upload after account
  fix.
- **Tests**: formalize the parity/ASan tests into a `tests/` script (currently
  run ad hoc via Python in shell), add `make test`/`make fuzz-check`.
- **Docs**: clean remaining `atlas-find` mentions, update `docs/AUDIT.md`
  baseline line count / old totals if needed, and document
  `make install-timer` in the man page as well as README.

## 10. Environment / operational notes for testing

- Machine: Artix Linux, systemd user manager running; `/` and `/home` are
  btrfs on a rotational HDD (`/dev/sda1`); `/tmp` is tmpfs. **Never run
  full-home scans casually**; they can take ~80 s cold and saturate I/O.
- Shell environment injects `MANGO_ISOLATED=1` and XDG paths under
  `~/.freecode/native/...`. For live index testing, strip those:
  `env -u MANGO_ISOLATED -u XDG_CONFIG_HOME -u XDG_DATA_HOME -u XDG_STATE_HOME -u XDG_CACHE_HOME -u ATFIND_INDEX -u ATLAS_FIND_INDEX HOME=/home/artix ...`
  or use `--index` explicitly.
- Corrupt-index fuzz/fallback tests **must** pass `--root /tmp/<bounded>` and
  set `HOME` to a temp dir; otherwise fallback direct walk scans `/home/artix`
  and can hang/saturate the HDD (this happened once during development).
- ASan/UBSan build recipe:
  `cc -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Wall -Wextra -Wno-unused-parameter -DHAVE_ZSTD -o /tmp/af-asan src/atfind.c -lzstd`
  with `ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1`.
- `make NO_ZSTD=1` builds dependency-free raw v4; zstd build reads both.
- Git: SHA-256 repo, remote `origin` set to
  `git@github.com:Aariz-Kurotsuki/AT-Find.git`, `main` tracks `origin/main`.
  Tags `v0.4.0`, `v0.5.0`, `v0.6.0` pushed. `~/Projects/REPOS.md` lists all
  project repos.
- Do not modify the Bloom-X workspace from this project.

## 11. Specific questions for you

1. **Refresh design**: Is a full atomic rewrite acceptable, or would you
   redesign the format for true incremental in-place section patching / a
   delta log? Constraint: must stay one mmap-able file, crash-safe, and
   simple enough for one C file.
2. **Build memory**: What is the cleanest way to cut the ~100 MB build/refresh
   peak without adding dependencies? Options: external merge sort, writing
   occurrence blocks directly, or an arena/compact representation.
3. **Query parallelism**: Worth adding a small pthread pool for block scans
   and path/regex queries, or does the current 13–60 ms warm latency make it
   unnecessary complexity? Note rules: "fastest, lightest, no heavy deps".
4. **Filters**: Do you see a compact way to support mtime/size filters
   without bloating the index (e.g. optional sidecar columnar arrays in v5)
   or is that scope creep for a filename index?
5. **Freshness**: Is the 15-minute idle-I/O timer the right trade-off, or
   would you prefer an event-driven refresh (e.g. systemd.path/inotify on
   selected dirs, or refresh-on-prompt hook) given the no-daemon rule?
6. **Correctness review**: Anything concerning in `emit_occurrences` /
   `query_index` / `try_incremental_refresh` around bounds, integer overflow,
   or lifecycle (free/close paths) that you would audit first?
7. **Packaging/AUR**: Best practice for shipping the user timer units in the
   Arch package (enable automatically via install scriptlet vs docs-only),
   and best PKGBUILD source strategy once the GitHub repo is public.
8. **Naming/migration**: Is keeping `$ATLAS_FIND_INDEX` as legacy fallback
   and `~/.cache-mango/atfind` the right migration path, or should there be
   an explicit `--migrate`/one-time copy step for old `~/.cache-mango/atlas-find`?

---

## Addendum: 0.6.1 hardening pass (post-review)

Actions taken in response to the technical review, without expanding the
architecture:

- **P1 correctness/safety**: audited packed-occurrence invariants, lazy section
  verification, `emit_occurrences()`/`query_index()`, path joining and format
  offset bounds. Temp files for index/sidecar/status are now unique and
  `O_EXCL|O_NOFOLLOW` with 0600, zero-write guarded, `fsync`ed, renamed and
  parent-directory synced (best effort). Size-overflow guards added on growth
  paths; directory table growth is atomic across both arrays.
- **Tests**: `tests/test_atfind.py` + `make check` cover `find` parity, corrupt
  index headers, malformed sidecars, concurrent churn during refresh, read-only
  cache atomic-failure preservation, and low-memory clean failure. Passes under
  normal and ASan+UBSan builds.
- **P2 release quality**: version bumped to 0.6.1; timer installation and
  opt-in behavior documented in the man page and README (packaged units stay
  disabled); `PKGBUILD` now builds from the published `v0.6.1` GitHub tag
  archive with pinned SHA-256
  (`6061da969b9292b76102645f1414c6f5999ce9c1eee4d76f42a70b90d7f47073`), validated
  with `makepkg -f`. Local tarball instructions removed.
- **P3 build memory**: occurrence scratch packed 12 B → 8 B/entry; traversal,
  sort, occurrence, name-block and block-table intermediates are freed at last
  use. Full `/usr` build peak RSS dropped from ~30.7–32.3 MB to ~16.7–17.0 MB
  with byte-identical 3,758,669 B index output.
- **Still deferred by design**: in-place section patching/delta log, query
  thread pool, indexed metadata filters, recursive watchers, `--migrate`.
  AUR upload remains blocked on the maintainer's account issue; `PKGBUILD` and
  local package validation are ready.

---

## Addendum: 0.7.0 feature-completeness pass

Added the remaining commonly expected search surface while keeping format v4
and the default index layout unchanged:

- **Metadata filters:** `--size [+|-]N[c|k|M|G|T]`, `--mtime [+|-]N[s|m|h|d|w]`
  (bare N = older than N days), `--perm MODE`, `-MODE` (all bits), `/MODE`
  (any bit). These require filesystem metadata, so they force the bounded
  direct walk; `--verbose` explains why. They are not stored in the index.
- **Ignore rules:** `--ignore` enables per-directory `.gitignore`, `.ignore`
  and `.fdignore` parsing (negation, anchoring, `*`, `?`, bracket classes,
  `**`, trailing-slash directory patterns, nested override, inherited parent
  rules) and skips dotfiles unless `--hidden`; `--no-ignore` overrides.
  Ignored directories are not descended. Budgets: 64 KiB read per directory,
  4096 rules/directory, 4096 bytes/pattern.
- **Symlink following:** `-L/--follow` traverses symlinked directories with
  ancestor `(dev, ino)` cycle detection, max depth 1024, max path 65536, and a
  1,000,000 followed-directory arena cap. Loop-closing/unresolvable links are
  recorded as links. Non-nested aliases to the same directory can each appear.
- **Index integration:** build flags `AF_F_IGNORE=256` and `AF_F_FOLLOW=512`
  occupy reserved bits in the v4 header (`reserved`), with sidecar flag bit
  `AF_META_F_IGNORE`. Header rejection and sidecar validation accept them.
  Queries/direct-walk fallbacks adopt an index's ignore/follow filters unless
  overridden; metadata filters on ignored/follow indexes honor them.
- **Refresh:** `try_incremental_refresh` refuses indexes carrying ignore/follow
  flags; plain `--refresh` (including the timer) reads the old header and
  preserves those flags, doing a full rebuild with the filters intact.
- **Tests/docs:** `tests/test_atfind.py::test_filters_ignore_follow` covers the
  new CLI and build paths; man page, README, AUDIT and BENCHMARKS updated;
  version strings now 0.7.1. `packaging/aur/PKGBUILD` now builds from the
  pushed `v0.7.0` tag archive with SHA-256
  `c6a58ee4322b001b45f83bea72f4e868b49ed8d0b723f0061c768935a55a288d` and was
  validated with `makepkg -f` (package `atfind-0.7.0-1-x86_64.pkg.tar.zst`).
  Follow-up 0.7.1 optimizes `--follow` (stats only dirs/symlinks/unknown) and
  updates the package to the pushed `v0.7.1` tag archive.

Still deferred: content search, indexed size/mtime/permission metadata (would
grow the index/format), query thread pool, watchers, `.git/info/exclude` /
global excludes, AUR upload (account issue).

---

## Addendum: 0.8.0 file-browser interface

Prepared the atfind side of the future ATLAS file browser while keeping the
v4 index format byte-compatible:

- **`--in DIR`**: directory-scoped queries for terminal/scripts and the
  browser's per-folder search. Index queries filter occurrences to the subtree
  via a per-directory inclusion mask; resolution tries lexical paths first
  (preserving followed symlink alias names) then canonical `realpath`, and
  falls back to a direct walk rooted at `DIR` when not covered. `--maxdepth`
  is relative to the scoped directory. Works with index build-time
  ignore/follow flags and metadata filters (which still walk directly).
- **`--session`**: persistent JSON-lines protocol over stdin/stdout, no daemon
  or socket. Operations: `ping`, `info`, `reload`, `list`, `search`, `quit`.
  - `list` serves immediate folder children from a lazily built per-directory
    entry adjacency (sorted bytewise, with type and full path; cap 100000 per
    response + `truncated`) and falls back to a bounded filesystem listing when
    the index is missing/too large/uncovered.
  - `search` accepts the CLI matcher/filter fields (`pattern`, `in`, `type`,
    `exclude`, `limit`, `maxdepth`, `exact`, `regex`, `path`, `ignore_case`,
    `hidden`, `ignore`, `no_ignore`, `follow`, `size`, `mtime`, `perm`) and
    reuses the same index/direct-walk engines; results are full paths.
  - `reload` remaps the index after `--refresh`/timer updates without
    restarting the browser.
- **Docs/tests:** `docs/BROWSER-INTEGRATION.md` documents the protocol for the
  future browser project; README and `atfind.1` updated; `docs/AUDIT.md` records
  the new bounds/caps; `tests/test_atfind.py::test_browser_interface` covers the
  whole surface. Normal and ASan+UBSan suites pass.
- Version strings now 0.8.0. `packaging/aur/PKGBUILD` builds from the pushed
  `v0.8.0` tag archive and was validated with `makepkg -f`
  (`atfind-0.8.0-1-x86_64.pkg.tar.zst`).

Still deferred: content search, indexed metadata, query thread pool, watchers,
global/`.git/info` excludes, AUR upload (account issue). The future file
browser itself is still a separate project.
