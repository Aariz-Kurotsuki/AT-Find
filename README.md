# atfind

A small, fast, safe filename index for Linux — part of the ATLAS constellation.
Written in C (single file; libc, optional libzstd).

## Why

`find` on a 1.44M-file home directory costs seconds warm and over a minute cold;
`fd` cuts wall time but burns ~2× CPU; `plocate` is instant but its system index
contained **zero** `/home/artix` entries. `atfind` keeps a user-owned,
mmap-able index of your home: wildcard/name searches take ~29 ms, exact lookups
~1 ms, the index is ~12 MB, and there is no daemon. Queries also cover POSIX
extended regex, full-path matching, type/size/mtime/permission filters, ignore
rules, symlink-directory following, limits, JSON, and NUL-delimited output —
still with no extra runtime dependencies.

## Build & install

```sh
make                          # uses libzstd (pkg-config) when present
make NO_ZSTD=1                # dependency-free build (uncompressed index)
make install                  # ~/.local/bin/atfind + man page under ~/.local/share/man/man1
make install-timer            # optional: enable 15-minute systemd user timer (idle I/O)
make uninstall-timer          # disable/remove the timer
man atfind                    # manual page (source: atfind.1)
```

Arch packaging files live in `packaging/aur/`; the PKGBUILD builds from the
pinned GitHub tag archive with a verified SHA-256 (no local tarball needed).

## Use

```sh
atfind --build ~           # full build of index (default: $HOME)
atfind --refresh ~         # incremental refresh; rewrites only if something changed
atfind --build ~ --profile compact   # fast | hybrid (default) | compact
atfind '*.desktop'         # wildcard on basename
atfind -i atlas            # case-insensitive substring
atfind --exact atfind.c  # binary-searched exact filename lookup
atfind -r '\.(c|h)$'      # POSIX extended regex
atfind --path '*/src/*.c'  # match the full path (wildcards may span '/')
atfind -t f -t d '*.log'   # filter by type: f d l p s c b a (or f,d)
atfind -E '*.cache*' '*.c' # exclude by basename glob (repeatable)
atfind -E '*/node_modules/*' '*.js'  # a '/' makes the exclude match the full path
atfind -d 2 '*.desktop'    # max depth 2 (root children are depth 1)
atfind -t f --size +10M '*.log'      # size filter (walk; +N larger, -N smaller, N exact)
atfind -t f --mtime -1d '*.c'        # newer than a day (+N = older, bare N = days)
atfind -t f --perm -111 '*.sh'       # executable (MODE exact, -MODE all, /MODE any)
atfind --ignore '*.c'      # respect .gitignore/.ignore/.fdignore + skip dotfiles
atfind --ignore --hidden '*.c'       # include dotfiles while honoring ignore rules
atfind -L '*.c'            # follow symlinked directories (loop-safe)
atfind --no-ignore '*.c'   # override ignore rules (or an --ignore index)
atfind -l 1 '*.desktop'    # stop after N matches (0 = unlimited)
atfind --count '*.c'       # number of matches
atfind --json '*.desktop'  # JSON array of paths
atfind -0 '*.c'            # NUL-delimited paths (for xargs -0)
atfind --in ~/Projects '*.c'         # scope an indexed query to a subtree
atfind --no-index '*.c'    # direct getdents64 walk (no index)
atfind --status --json     # index info for statusline/other nodes
atfind --session           # JSON-lines session for the future file browser
```

Default index: `$ATFIND_INDEX` (legacy `$ATLAS_FIND_INDEX` still works), else
`$XDG_CACHE_HOME/atfind/index.bin`, else `~/.cache-mango/atfind/index.bin` when
`~/.cache-mango` exists (ATLAS constellation cache convention), else
`~/.cache/atfind/index.bin`.

Patterns match the basename by default: `* ? [abc] [a-z] [!abc]`, or substring
when no wildcard (smart-case: case-insensitive unless the pattern has uppercase).
`--path` matches the full path instead, `--regex` switches to POSIX extended
regular expressions (smart-case ignores escaped characters when deciding case),
and `-t` filters by the type already stored in the index (`f` file, `d` dir,
`l` link, `p` fifo, `s` socket, `c` char, `b` block, `a` any). `--exact` cannot
be combined with `--regex` or `--path`. `--exclude GLOB` drops matches (basename
glob, or full-path when the pattern contains `/`, repeatable up to 64) and
`--maxdepth N` stops descending below depth N (root children are depth 1).
`--size`, `--mtime` and `--perm` filter by filesystem metadata and therefore
walk the tree directly (they can't be answered from the index). `--ignore`
reads `.gitignore`/`.ignore`/`.fdignore` files per directory (supporting
negation, anchored patterns, `**`, and directory-only patterns) and skips
dotfiles unless `--hidden` is given; ignored directories are not descended.
`-L/--follow` traverses symlinked directories using an ancestor dev/ino chain
to cut loops and record them as links. Building an index with `--ignore` or
`--follow` records the flag in the index header so later queries, walks and
`--refresh` preserve it; metadata-filter queries adopt an index's ignore/follow
filters when walking. Missing or corrupt index falls back to a bounded direct
walk; header bounds and every string/name access are checked.
`--in DIR` scopes a query (and `--maxdepth`, relative to `DIR`) to a directory
subtree; it resolves the directory in the index lexically first (so followed
symlink aliases keep their indexed names) and falls back to a direct walk when
`DIR` is outside or absent from the index. `--session` exposes a persistent
JSON-lines stdin/stdout interface for the future ATLAS file browser: it keeps
the index mapped, answers `list` from indexed occurrences (filesystem fallback
when uncovered), runs scoped/indexed or direct-walk `search`, and `reload`s
after refresh — no daemon, no socket.

## Safety & performance

- `getdents64` only; default traversal uses directory metadata and `d_type`, and
  only stats a directory when needed. Per-entry `fstatat` is done only when a
  metadata filter, `--follow`, or an unknown `d_type` requires it.
- Atomic swap (`tmp` → `fsync` → `rename`); old index stays valid on failure.
- Bounded reads on mmap; truncated/corrupt index is rejected and ignored.
- v4 integrity checksums: the header stores 64-bit checksums for the root path,
  block directory, directory table, name offsets and occurrences; every front-coded
  name block has its own checksum. Root and block directory are verified at open;
  other sections and name blocks are verified lazily on first access (verified
  blocks are cached per process). Compressed sections are checksummed over their
  on-disk compressed frame. The refresh sidecar (version 2, magic `ATLSFM02`)
  checksums its payload and is verified before use.
- Unreadable directories are skipped and counted (stored as empty with metadata so
  refresh is stable until their permissions change).
- **Incremental `--refresh`:** a validated `index.bin.meta` sidecar stores per-dir
  `dev`/`mtime`/`ctime` (32 B, optionally zstd-compressed) plus index identity.
  Unchanged dirs are reused, changed dirs rescanned and their old occurrences
  dropped. No changes = `index up to date` with **no rewrite** (65 ms on `/usr`,
  index+meta untouched); a partial change rebuilds atomically and preserves the
  current profile unless `--profile` names a different one (then full build).
  Missing/corrupt/mismatched sidecar falls back to a full build.
- The index's own cache directory contents are skipped via a sentinel (the dir entry
  itself stays indexed) so refresh writes don't make it dirty forever; ignored
  entirely when the index lives in the root itself.
- `--build`/`--rebuild` always do a full build; `--refresh` is the incremental path.
- Path output uses a lazily built, bounded directory-path cache (64 MB cap) and
  a lazy, growable reusable formatting buffer (starts at 256 B, no per-result
  allocation, no unconditional 64 KB allocation), so broad wildcards stay linear: home `*` count ~35 ms, all 1.7M paths ~2.9 s; `/usr` all paths
  ~0.44 s. Type filters reuse the stored occurrence type nibble at no extra
  index cost.
- v4 format: basenames deduplicated, sorted and front-coded in 512-name restart
  blocks; occurrences stored CSR-packed (4 bytes each); exact lookups binary-search
  the dictionary (no hash table on disk). Checksum metadata costs only 40 bytes in
  the header plus 8 bytes per name block (~8.4 KB on home, ~3.4 KB on `/usr`).
- Three profiles (`--profile`, zstd level 6):
  - **hybrid** (default): raw names + name offsets, zstd dirs + occurrences.
    **12.41 MiB (13.01 MB)** for `/home/artix` (1,726,921 entries, 539,367 unique
    names, 128,214 dirs, **~7.5 B/entry**; sidecar 677 KB); **3.76 MB** for `/usr`
    (462,173 entries, sidecar 159 KB); RSS ~13 MB (9 MB for no-change refresh).
    Warm scans and exact counts run at fast-profile speed; only printing paths pays
    to inflate the occurrence table (~20–30 ms).
  - **fast** (raw / `NO_ZSTD=1`): same layout, **~18.19 MB** home, **5.42 MB**
    `/usr` (v3 sizes + checksum metadata); fastest path printing, ~3× slower cold
    reads than hybrid.
  - **compact**: zstd names, offsets, dirs and occurrences; **~7.36 MB** home
    (4.5 B/entry), **~2.01 MB** `/usr`; smallest and fastest cold reads, but full
    scans cost ~65 ms (names inflate on every query).
- Compressed sections are validated (checksum + zstd frame size + content size)
  before allocation and loaded lazily on first use with a reused `ZSTD_DCtx`.
- `NO_ZSTD=1` builds the raw `fast` layout (v4) and rejects compressed indexes
  cleanly (direct-walk fallback); the zstd build reads both raw and compressed v4
  indexes. Older v2/v3 indexes are rejected and fall back to a direct walk until
  rebuilt with `--build`.

See [docs/BENCHMARKS.md](docs/BENCHMARKS.md) for measured comparisons against
`find`, `fd`, `rg`, and `plocate`.

## Integration (ATLAS constellation)

- **Publishes:** `status.json` next to the index (`profile`, `compressed`,
  `entries`, `dirs`, `names`, `blocks`, `index_bytes`, `build_ms`, `generation`)
  and `atfind --status --json`.
- **Consumes:** root path and optional future frecency hints from shell/zoxide.
- **Hook for other nodes:** call `atfind --json PATTERN`, use
  `atfind --in DIR` for subtree-scoped queries, or read `status.json`; all work
  without `atfind` running and with no daemon.
- **Future ATLAS file browser:** spawn `atfind --session` once and exchange
  JSON lines for instant folder listing and scoped search from the same index;
  see [docs/BROWSER-INTEGRATION.md](docs/BROWSER-INTEGRATION.md).
- If the index is missing, all nodes still work; queries fall back to a walk
  (and the session falls back to filesystem listing / direct-walk search).

## Limitations / next

- Refresh is directory-metadata based (`dev` + `mtime` + `ctime`); it never reads
  file contents. Any changed directory triggers a full index rewrite (still atomic):
  ~1.7 s warm on live home, 64 ms when nothing changed on stable `/usr`. Live home
  drifts constantly (browser/session/cache files), so `up to date` is rare there.
- Files placed inside the index's own directory are intentionally excluded from the
  index (cache dir); set `ATFIND_INDEX` elsewhere if you need them searchable.
- Query is single-threaded; the default hybrid layout pays occurrence inflation
  only when paths are printed, and compact pays name inflation on every scan.
- `--regex` and `--path` are inherently heavier than basename wildcards because
  every unique name (and for `--path`, every full path) is evaluated; on `/usr`
  warm they take ~50–60 ms and ~600 ms respectively versus ~13–22 ms for plain
  basename queries. Type filters are essentially free.
- Metadata filters (`--size`, `--mtime`, `--perm`) are direct-walk only, so they
  cost a filesystem scan rather than an index lookup. There is still no file
  content search. Ignore rules cover per-directory `.gitignore`/`.ignore`/
  `.fdignore` only (not global excludes or `.git/info/exclude`), and
  `--follow` uses ancestor-chain loop detection so the same target reachable by
  multiple non-nested symlinks can be listed under each alias.
- Indexes built with `--ignore` or `--follow` are rebuilt fully on `--refresh`
  (preserving those filters) instead of using the incremental sidecar.
- The `--session` protocol is local-only (stdin/stdout pipes) and trusts the
  spawning client; `list` reports at most 100000 entries per response (with a
  `truncated` flag), and indexed `list` reflects index contents (an `--ignore`
  index omits ignored/hidden entries). Metadata filters force the session's
  `search` to a direct walk. Protocol details are in
  [docs/BROWSER-INTEGRATION.md](docs/BROWSER-INTEGRATION.md).
- Index is a snapshot. Run `--refresh` manually, from a shell hook, or enable
  the optional systemd user timer with `make install-timer`: it runs
  `atfind --refresh --quiet` at idle I/O priority after 2 minutes and every
  15 minutes (no daemon, no polling loop, and no-change refreshes rewrite
  nothing). Disable with `make uninstall-timer`. Packaged installs ship the
  units but leave the timer disabled by default; enable it explicitly with
  `systemctl --user enable --now atfind-refresh.timer` if you want it.
- Checksums are 64-bit non-cryptographic integrity checks for accidental
  corruption, not tamper protection. Verification is lazy: sections are verified
  before use and name blocks as decoded, so damage in a section you never touch
  may not be noticed until a later query or refresh.
- Format v4 is not backward-compatible with v2/v3 indexes; run `--build` once after
  upgrading. Sidecar corruption is caught by its payload checksum and identity
  checks and falls back to a full rebuild.
