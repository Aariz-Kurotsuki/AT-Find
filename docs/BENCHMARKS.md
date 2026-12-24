# Benchmarks (v2, v3 and v4 profile formats)

Laptop: Intel i3-2370M (4 threads), HDD/btrfs, 1.72M entries under
`/home/artix` (1.44M files), warm page cache unless noted. Times are medians
through a shell for comparators; `atfind` direct-exec medians. RAPL package
energy is indicative only (idle baseline drifted 6–16 W from background apps).
Library: libzstd 1.6.0, level 6. `index.bin` lives on the btrfs HDD (`/home`),
not tmpfs; cold tests evict index pages only.

## Search `*.desktop` under `/home/artix` (v2: 121–123 matches)

| Tool | Wall | CPU | Peak RSS | Result |
| --- | --- | --- | --- | --- |
| atfind v2 (index scan) | 28.2 ms | 27.7 ms | 13.9 MB | 122 |
| atfind v2 (`--exact` basename) | 1.1 ms | 0.8 ms | 13.9 MB | 1 |
| find | 4563 ms | 3.97 s | 22 MB | ~121 |
| fd | 2050 ms | 6.08 s | 90 MB | ~121 |
| plocate | not indexed (0 home paths in system DB) | — | — | — |

## Search `*.desktop` under `/usr` (462k entries, 502 matches)

| Tool | Wall | CPU | Peak RSS | Result |
| --- | --- | --- | --- | --- |
| atfind v2 (index scan) | 13.0 ms | 12.5 ms | 14.0 MB | 502 |
| plocate (whole DB, all roots) | 25.8 ms | 25.5 ms | 14.1 MB | 711 |
| fd | 506 ms | 1.46 s | 57 MB | 502 |
| rg | 635 ms | 1.49 s | 37 MB | 488 |
| find | 881 ms | 0.87 s | 22 MB | 502 |

plocate's 13 MB DB covers 639,771 entries but contains **0** paths under
`/home/artix` on this machine.

## v3 profiles: fast vs hybrid (default) vs compact

Home index, 1,725,144 entries / 537,611 unique names / 128,212 dirs / 1,050 blocks:

| Profile | Sections compressed | Home bytes | B/entry | `/usr` bytes | Build wall |
| --- | --- | --- | --- | --- | --- |
| fast (raw) | none | 19,060,872 (18.18 MiB) | 11.05 | 5,413,029 | 2.51 s, 37.4 J |
| **hybrid** (default) | dirs, occurrences | **12,964,108 (12.36 MiB)** | **7.51** | **3,755,221** | 2.80 s, 44.7 J |
| compact | names, offsets, dirs, occurrences | 7,705,431 (7.35 MiB) | 4.47 | 2,010,271 | 2.92 s, 41.2 J |

Section sizes (home): fast = dirs 1,025,696 + offsets 2,150,428 + occurrences
6,900,556 + names 8,979,836; hybrid = dirs 350,212 + offsets 2,150,448 +
occurrences 1,479,532 + names 8,979,560; compact = dirs 350,212 + offsets
1,410,362 + occurrences 1,479,530 + names 4,460,971. Hybrid captures dirs +
occurrences (~6.1 MB saved) without inflating names on every scan; compact saves
another ~4.5 MB on names + ~0.7 MB on offsets but decompresses names per query.

Warm queries (medians):

| Query | fast | hybrid (default) | compact |
| --- | --- | --- | --- |
| home `*.desktop --count` | 29.4 ms | 29.2 ms | 65.4 ms |
| home `*.desktop` paths (123) | 36.8 ms | 55.0 ms | 106.5 ms |
| home `-i atlas --count` | 79.0 ms | 77.9 ms | 111.5 ms |
| home exact `--count` | 1.02 ms | 1.03 ms | 6.92 ms |
| home exact with path | 1.25 ms | 19.7 ms | 26.4 ms |
| status `--json` | 1.00 ms | 1.01 ms | 0.96 ms |
| `/usr` `*.desktop --count` | 12.9 ms | 12.7 ms | 23.9 ms |
| `/usr` exact `--count` (`xterm.desktop`) | 1.01 ms | 1.01 ms | 3.92 ms |
| Peak RSS (paths query) | 13.9 MB | 21.0 MB | 19.0 MB |

Cold index (evict index pages with `posix_fadvise(DONTNEED)`, median of 3):

| Query (cold) | fast | hybrid | compact |
| --- | --- | --- | --- |
| home `*.desktop --count` | 598.5 ms | **187.6 ms** | 157.6 ms |
| home exact `--count` | 346.2 ms | 148.5 ms | 103.8 ms |
| home `-i atlas --count` | 596.7 ms | 202.0 ms | 196.3 ms |

Hybrid is the merge point: warm scan/exact-count parity with fast, ~32% smaller
index than fast, cold reads ~3.2× faster than fast (and only ~1.2–1.4× slower
than compact), at the cost of ~15–19 ms occurrence inflation when printing paths.
For comparison, earlier v2 (19.15 MB, 64-name blocks) was 28 ms scan / 30 ms
paths / 76 ms `-i atlas`, cold 648 ms scan / 503 ms exact.

## v4 checksums (current format)

v4 adds 40 bytes to the header (five 64-bit section checksums) and 8 bytes per
name block in the block directory: **+8,472 B for home** (1,054 blocks) and
**+3,448 B for `/usr`** (426 blocks). The sidecar gains an 8-byte payload
checksum in its version-2 header. Measurements below are from the final 0.4.0
build with checksum verification active.

| Measure (v4, hybrid, warm) | Home `/home/artix` | `/usr` |
| --- | --- | --- |
| Entries / names / dirs / blocks | 1,726,921 / 539,367 / 128,214 / 1,054 | 462,173 / 217,737 / 27,919 / 426 |
| Index bytes / sidecar bytes | 13,013,764 (12.41 MiB) / 677,106 | 3,758,669 / 158,697 |
| Bytes per entry | 7.53 | 8.13 |
| Full build wall / built-in | 3.50 s / 3,496 ms | 1.02 s wall / 0.70 s CPU |
| `*.desktop --count` | 33.0–34.5 ms (123) | 13.8 ms (503) |
| `*.desktop` paths | 53.8–64.3 ms (123) | 34.2 ms (503) |
| exact basename `--count` | 1.8–2.1 ms | 1.7 ms |
| exact basename with path | 22.7–31.7 ms | — |
| `-i atlas --count` | 75.5–88.2 ms (302–305) | 32.8 ms (36) |
| `--status --json` | 1.3–2.5 ms | 1.2 ms |
| `* --count` | 48.2 ms (1,726,887) | — |
| print all paths | 2.93 s CPU (1,726,887 lines) | — |
| `--refresh` no-change (median) | live home drifts; writes index | **64.3 ms** (built-in 61–64 ms; 3 runs; index+meta untouched) |

Home counts shifted by a few entries during the live build (`-i atlas` 302→305,
123 `*.desktop` paths still match `find` exactly). Checksum validation costs
roughly 1–5 ms on warm scans (dominated by hashing the verified name blocks once
per process); the verified-block bitset is ~132 bytes for home. Index sizes
match the v3 layout plus the exact checksum metadata above.

## Incremental `--refresh` (final refresh build, hybrid)

Same laptop/HDD (`/dev/sda1` btrfs, rotational=1). Index stored on the HDD
(`/var/tmp/af-bench`), `/usr` is also on `/dev/sda1`; warm page cache. RSS from
`wait4` rusage; built-in timings in parentheses.

| Operation | Wall | CPU (user+sys) | RSS | Result / sidecar |
| --- | --- | --- | --- | --- |
| `/usr` full build (462,173 entries, 27,919 dirs) | 3,736 ms (v3; v4 warm 1,024 ms) | 0.97 s (v4 0.70 s) | 31.6 MB | v4: 3,758,669 B index, 158,697 B `.meta` |
| `/usr` `--refresh` no-change (median of 3) | **64 ms** | 63 ms | **9.2 MB** | `index up to date` (built-in 61–64 ms); index+meta inode/mtime/size unchanged |
| HDD small tree build (1,081 entries, 81 dirs) | 250 ms | 6 ms | 9.2 MB | 247 ms built-in; fsync/flush dominates |
| Small tree no-change refresh | 3 ms | 2 ms | 9.2 MB | `up to date`; no write |
| Small tree refresh, 2 files changed | 261 ms | 5 ms | 9.2 MB | reused 79/81 dirs; ~250 ms HDD flush + atomic write |
| Small tree refresh, new nested dirs | 253 ms | 6 ms | 9.2 MB | reused 80/81 dirs |
| Live `/home/artix` incremental refresh (v3 run: 1,726,697 entries, 128,212 dirs) | 1,732 ms | 1.32 s | — | reused 128,170/128,211 dirs (41 active-session dirs changed); 13,037,172 B index, 635,573 B `.meta` |
| Live home full build (v4 final: 1,726,921 entries, 128,214 dirs) | 3.50 s | — | — | 13,013,764 B index, 677,106 B `.meta`, 3,496 ms built-in, 546 unreadable dirs |

No-change refresh therefore costs ~57× less wall time than a full `/usr` build and
leaves both index and sidecar untouched. On live home the active desktop session
keeps rewriting a few dozen directories, so incremental runs still rewrite the
whole atomic index; the earlier 1.46–1.89 s range matches the final 1.73 s run.
Synthetic tmpfs tests (3.1k entries, 92 dirs) refresh mutations in 1–2 ms.

Path-cache effect (home, hybrid, warm): v4 `*` `--count` 48 ms (earlier 0.19 s
cold); printing all 1,726,887 paths 2.93 s CPU (previously >2 minutes of linear
block re-decoding per ancestor). Full sorted path output was diffed identical to
`find` on every profile and after refresh; `/usr` `*.desktop` 503 paths identical;
home v4 `*.desktop` 123 paths identical after the final build. `/usr` count is
462,173 entries (`find /usr -mindepth 1`); `find /usr` reports 462,174 because it
prints the root.

## v4 checks and other observations

- Targeted section corruption on hybrid: flipped root, block-directory, or
  header-checksum bytes are rejected at open (direct-walk fallback); flipped
  dirs/offsets/name blocks return clean errors (`corrupt index data`) with no
  crash; flipped occurrences fail path queries but count-only still succeeds
  (lazy verification); corrupt meta payload or magic forces a full rebuild on
  refresh. ASan/UBSan profile parity + 1,200 corrupt meta/index cases with
  refresh and queries: 0 crashes/UB.
- v4 `NO_ZSTD=1` writes/reads raw v4, refreshes raw, detects raw-section damage,
  and rejects compressed v4 cleanly; zstd build reads raw and compressed v4.
- `--status --json` reports `"format":4`; v2/v3 indexes report `present:false`
  until rebuilt.

## v3 checks and other observations

- Home index rebuilt default hybrid: 1,725,062 entries, 537,533 names, 128,214
  dirs, 1,050 blocks, 12,964,648 bytes, build 4.23 s warm.
- Counts matched `find` after final rebuild: `*.desktop` 123 home (full sorted
  path output identical), `-i atlas` 302, exact `atfind.c` 1. `/usr` v3
  `*.desktop` count 503 matches `find /usr -name '*.desktop'` (includes 4
  directory entries, 489 regular files; plocate returns 711 across all indexed
  roots). Earlier v2/fd/find benchmark rows above counted 502 at that time.
- Uncompressed v3 on `/usr`: 5.41 MB, count 12.25 ms, exact 0.91 ms — proves the
  zstd overhead is decompression, not the larger 512-name blocks.
- `make NO_ZSTD=1` writes a raw v3 index and rejects compressed indexes cleanly
  (direct-walk fallback); zstd builds read both raw and compressed v3 indexes.
- Cold `find /home/artix -xdev -type f`: **83.7 s** (1.44M files).
- Warm `find /home/artix -xdev`: 8.7 s (1.72M entries); warm `fd`: 1.94 s.
- v1 (old format): 69.37 MB index, 42 ms home scan, 56 MB RSS, 7.3 s build.
- v2 `--build /home/artix`: 4.77 s wall, 80.4 MB RSS, 19.15 MB index
  (1,725,153 entries, 537,380 unique names, 128,213 dirs, 8,397 blocks).
- v3 hybrid `--build /home/artix`: 76.8 MB RSS peak observed, 12.36 MiB index;
  `/usr`: 462,173 entries, 426 blocks.

## v0.5 query extensions (fresh `/usr`, warm, 0.5.0)

Type filters reuse the stored occurrence type nibble; regex and `--path`
evaluate every unique name or full path respectively.

- `*.desktop` count 13.3 ms, paths 21.6 ms; exact count 1.5 ms, exact paths 8.0 ms.
- `-t f '*.desktop'` count 18.0 ms, paths 21.3 ms (489 regular files, matches
  `find`; all types 503 = 489 files + 4 dirs + 10 links).
- `-r -i atlas` count 52.8 ms, paths 59.3 ms (36 entries, 29 regular files).
- `-p '*/bin/*.desktop'` count 605.7 ms, paths 597.3 ms (expands a full path per
  occurrence even for count-only; only worth it for path patterns).
- all count 14.4 ms; all paths 444.7 ms (reusable path buffer, down from 512 ms
  in the v4 measurement).
- Index and sidecar sizes are unchanged (format 4): 3,758,669 B + 158,697 B.


## v0.6 query extensions and memory (0.6.0)

- Peak RSS (median of 3 runs on the same v4 `/usr` and home indexes) is
  unchanged vs 0.4.0: `/usr` wildcard count ~5.1–5.4 MB, `/usr` paths ~7.7 MB,
  exact count ~3.3 MB, home `*` count ~12.8–12.9 MB, home `*.desktop` paths
  ~22.5 MB. Differences between 0.4.0 and 0.5.0 were allocator/page noise.
- The 0.5.0 path buffer allocation is now lazy and growable (starts at 256 B
  instead of always reserving 64 KB), so path output no longer carries an
  unconditional buffer. Binary size grew ~19 KB from 0.4.0 to 0.5.0; the 0.6.0
  local `-O2 -g` binary is 256,608 bytes (was 242,456 at 0.5.0).
- `--exclude` and `--maxdepth` were validated for parity with `find` on both
  indexed and direct-walk paths: basename glob/exact excludes, path glob and
  substring excludes, maxdepth 0–3, combined maxdepth+type+exclude, JSON/limit
  and error exit codes all matched.
- Optional systemd user timer: `OnStartupSec=2min`, `OnUnitActiveSec=15min`,
  `RandomizedDelaySec=60`, service `Nice=10` and `IOSchedulingClass=idle`.
  The service is a transient oneshot; refreshing a drifting home peaked at
  ~103 MB and ~1.4 s CPU over 2.3 s (index build memory) and then exits. Idle
  cost between refreshes is zero; no daemon or polling process remains.
- Renamed project/command to `atfind`; legacy `$ATLAS_FIND_INDEX` is still read
  if `$ATFIND_INDEX` is unset. Default cache prefers
  `~/.cache-mango/atfind/index.bin` when `~/.cache-mango` exists.

## v0.6.1 build-memory pass

- Instrumented a 100,100-entry shared-name synthetic tree: occurrence scratch
  capacity was 1,048,576 B at 8 B/entry (was 12 B/entry), the CSR occurrence
  array was 400,400 B, sorted names 8,800 B, name map 8,192 B, name pool
  23,800 B. Occurrence scratch is ~33% smaller and is now freed immediately
  after CSR fill instead of at function exit.
- Early release: the name map (after traversal), `order`/`remap` (after
  remapping), occurrence scratch and cursor (after CSR fill), sorted names,
  name pool and block scratch (after front-coded blocks are built), and block
  offset/checksum arrays (after `block_meta` is assembled) are freed at their
  last use, lowering the overlap during compression and file write.
- Full `/usr` build (same v4 hybrid index, 3,758,669 B): peak RSS fell from
  30,704-32,264 kB (0.6.0) to 16,744-17,000 kB (0.6.1) across repeated runs,
  with byte-identical index output. The smaller occurrence scratch plus
  releasing traversal/sort/block intermediates at last use nearly halve the
  write-phase peak on this tree.
- On the small shared-name synthetic tree, peak RSS stays ~14.9-15.0 MB
  (allocator/page noise dominates at that size). On-disk index bytes are
  byte-identical to 0.6.0 for the same input (format v4 unchanged).


## v0.7.0/0.7.1 feature benchmarks

Measured 2026-12-24 on a controlled synthetic tree under `/tmp` (tmpfs, warm
cache, AMD/Artix host; tools: GNU findutils 4.11.0, fd 10.5.2, ripgrep 15.0.0,
atfind 0.7.1 built `-O2 -g`). Tree: 120 directories x 250 files = 30,000 files
plus ignore/symlink fixtures; sparse file sizes include 2 MiB, 512 KiB and
1 KiB files, 10% have an mtime 10 days old, and 10% are mode 0755. Timings are
median of 7 runs after one warm-up, stdout redirected to `/dev/null`, with
matching result counts verified for every row (e.g. size 3000, mtime 27064,
perm 3014, follow 30570, ignore 30014, ignore+hidden 30048).

| Case | Tool | Matches | Median ms |
|---|---|---:|---:|
| size >1MiB (`--size +1M`) | atfind | 3000 | **33.0** |
| | find `-size +1M` | 3000 | 52.5 |
| | fd `--size +1m` | 3000 | 61.3 |
| mtime newer 1d (`--mtime -1d`) | atfind | 27064 | **35.5** |
| | find `-mtime -1` | 27064 | 42.8 |
| | fd `--changed-within 1d` | 27064 | 54.2 |
| perm `-111` | atfind | 3014 | **32.0** |
| | find `-perm -111` | 3014 | 38.0 |
| | fd `--type executable` (nearest) | 3014 | 38.4 |
| follow symlink dirs (`-L`) | atfind | 30570 | **12.8** |
| | find `-L` | 30570 | 17.4 |
| | fd `-L` | 30570 | 28.3 |
| | rg `--follow` | 30570 | 22.6 |
| ignore rules (`--ignore`) | atfind | 30014 | **15.6** |
| | fd default | 30014 | 33.5 |
| | rg `--files` | 30014 | 34.9 |
| ignore + hidden (`--ignore --hidden`) | atfind | 30048 | **15.8** |
| | fd `-H` | 30048 | 39.9 |
| | rg `--hidden` | 30048 | 42.2 |
| ignore (indexed) | atfind `--index` | 30014 | **3.5** |
| follow (indexed) | atfind `--index` | 30570 | **5.9** |

Notes and caveats:

- **tmpfs, not the HDD.** This tree is warm in RAM, so absolute millisecond
  numbers are much lower than real `/home` or `/usr` direct walks; use the table
  for relative direct-walk overhead, not as home-disk timings. The existing
  `/home` and `/usr` benchmark sections above remain the real-disk references.
- **Scope by tool.** `find` has no `.gitignore` support (so it is absent from
  ignore rows); `rg` has no size/mtime/perm filters; `fd` has no permission
  filter (`--type executable` is the nearest equivalent, owner-exec semantics,
  not exact `-perm`); `plocate` only searches a static name database and has no
  metadata/ignore/follow filtering, so it is not applicable here. Counts matched
  in every comparable row, including gitignore negation and hidden handling.
- **Semantic notes.** atfind size units are binary (`1M` = 1 MiB) and `+N` is
  strictly greater, while fd treats `1m` as 1,000,000 and `+` as inclusive;
  file sizes were chosen away from boundaries so counts matched. Ignore support
  is per-directory `.gitignore`/`.ignore`/`.fdignore` (not global excludes or
  `.git/info/exclude`), validated against fd/rg on these rules. `--size`,
  `--mtime` and `--perm` are direct-walk only; `--ignore`/`--follow` can be
  indexed at build time.
- **Indexed ignore/follow.** Building an ignore index took 16.8 ms and a follow
  index 10.6 ms on this tree (5-run median, highly repetitive synthetic names,
  so index bytes are not representative). Querying those indexes took 3.5 ms and
  5.9 ms, respectively, versus 15.6 ms and 12.8 ms for the same atfind direct
  walks and 22-40 ms for the other walkers. Follow traversal was optimized in
  0.7.1 to `fstatat` only directories, symlinks, and unknown `d_type` entries
  (down from 37.6 ms when every entry was stat'ed).
