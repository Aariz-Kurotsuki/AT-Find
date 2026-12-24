/*
 * atfind 0.8 — a compact, fast, safe filename index for the ATLAS constellation.
 *
 * Index format v4 (v3 layout + per-section checksums):
 *   header + root path + block directory (offsets + per-block checksums) +
 *   directory table + CSR name offsets + packed occurrences +
 *   front-coded sorted unique-name blocks.
 *
 *   - Unique names are deduplicated once, sorted, and front-coded in independent
 *     blocks of 512 names with restart offsets (binary search works without
 *     decoding the whole dictionary).
 *   - Occurrences are grouped by name id (CSR): each is a 4-byte packed
 *     (dir_id << 4 | type). No hash table is stored on disk; exact lookups
 *     binary-search the dictionary.
 *   - Root, block directory, dirs, name offsets, occurrences and every name
 *     block carry 64-bit checksums; sections are verified lazily before use.
 *   - Built with getdents64 only (one stat per directory), written atomically
 *     (tmp + fsync + rename). Missing/corrupt index falls back to a bounded
 *     direct getdents64 walk. Every decode is bounds-checked.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <regex.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#ifdef HAVE_ZSTD
#include <zstd.h>
#endif

#define AF_VERSION 4u
#define AF_MAGIC "ATLSFND4"
#define AF_F_ZSTD_DIRS  1u
#define AF_F_ZSTD_OFFS  2u
#define AF_F_ZSTD_OCC   4u
#define AF_F_ZSTD_NAMES 8u
#define AF_F_ZSTD_ALL   15u
#define AF_F_IGNORE     256u   /* index built with --ignore (reserved bit, v4 compatible) */
#define AF_F_FOLLOW     512u   /* index built with --follow */

static const char *profile_name(uint32_t flags) {
    flags &= AF_F_ZSTD_ALL;
    if (flags == 0) return "fast";
    if (flags == AF_F_ZSTD_ALL) return "compact";
    if (flags == (AF_F_ZSTD_DIRS | AF_F_ZSTD_OCC)) return "hybrid";
    return "custom";
}
#define AF_ZSTD_LEVEL   6
#define AF_RAW_BLOCK_MAX (AF_BLOCK_SIZE * (AF_MAX_NAME + 4u))
#define AF_BLOCK_SIZE 512u
#define AF_NONE UINT32_MAX
#define AF_MAX_DEPTH 1024
#define AF_MAX_PATH 65536
#define AF_MAX_NAME 4096

typedef struct __attribute__((packed)) {
    char magic[8];
    uint32_t version;
    uint32_t header_size;
    uint64_t generation;
    uint32_t root_off;
    uint32_t root_len;
    uint32_t root_id;
    uint32_t block_size;
    uint64_t entry_count;
    uint64_t dir_count;
    uint64_t name_count;
    uint64_t block_count;
    uint64_t block_index_off;
    uint64_t dirs_off;
    uint64_t name_offsets_off;
    uint64_t occ_off;
    uint64_t name_data_off;
    uint64_t name_data_size;
    uint64_t total_size;
    uint64_t reserved;
    uint64_t root_chk;
    uint64_t block_index_chk; /* block offsets + per-block checksums */
    uint64_t dirs_chk;
    uint64_t offsets_chk;
    uint64_t occ_chk;
} AfHeader;

typedef struct __attribute__((packed)) {
    uint32_t parent;   /* AF_NONE for root */
    uint32_t name_id;  /* name dictionary id; AF_NONE for root */
} AfDir2;

#define AF_META_MAGIC "ATLSFM02"
#define AF_META_VERSION 2u
#define AF_META_F_ZSTD 1u
#define AF_META_F_IGNORE 2u
#define AF_META_INVALID_SEC INT64_MIN
#define AF_META_IGNORED_SEC (INT64_MIN + 1)

/* Per-directory change markers saved beside the index for --refresh. */
typedef struct __attribute__((packed)) {
    uint64_t dev;
    int64_t mtime_sec;
    uint32_t mtime_nsec;
    int64_t ctime_sec;
    uint32_t ctime_nsec;
} AfDirMeta;

typedef struct __attribute__((packed)) {
    char magic[8];
    uint32_t version;
    uint32_t flags;
    uint64_t dir_count;
    uint64_t generation;
    uint64_t index_size;
    uint64_t entry_count;
    uint64_t name_count;
    int64_t index_mtime_sec;
    uint32_t index_mtime_nsec;
    uint32_t root_len;
    uint64_t root_hash;
    uint64_t payload_chk;
} AfMetaHeader;

typedef struct {
    int fd;
    size_t size;
    uint8_t *map;
    const AfHeader *h;
    uint32_t flags;
    const uint32_t *block_offsets;
    const uint8_t *block_checksums; /* block_count * 8 bytes, unaligned */
    uint8_t *verified_blocks;       /* lazy bitset of verified name blocks */
    const AfDir2 *dirs;
    const uint32_t *name_offsets;
    const uint32_t *occ;
    const uint8_t *name_data;
    const char *root;
    /* decompressed copies when the on-disk section is zstd-compressed */
    AfDir2 *dirs_heap;
    uint32_t *name_offsets_heap;
    uint32_t *occ_heap;
    int dirs_verified;
    int offsets_verified;
    int occ_verified;
    char **dir_paths;       /* lazily cached directory paths for path output */
    size_t dir_path_bytes;
    uint32_t *dir_depths;   /* lazily computed dir depths for --max-depth */
#ifdef HAVE_ZSTD
    ZSTD_DCtx *dctx;
#endif
} AfIndex;

#ifdef HAVE_ZSTD
static size_t zstd_frame_extent(const uint8_t *src, size_t slen) {
    size_t r = ZSTD_findFrameCompressedSize(src, slen);
    return ZSTD_isError(r) ? 0 : r;
}
#endif

static int zstd_decompress_checked(AfIndex *ix, const uint8_t *src, size_t slen, void *dst, size_t dlen) {
#ifdef HAVE_ZSTD
    if (!ix->dctx) ix->dctx = ZSTD_createDCtx();
    if (!ix->dctx) return 0;
    size_t extent = zstd_frame_extent(src, slen);
    if (extent == 0 || extent > slen) return 0;
    size_t r = ZSTD_decompressDCtx(ix->dctx, dst, dlen, src, extent);
    return !ZSTD_isError(r) && r == dlen;
#else
    (void)ix; (void)src; (void)slen; (void)dst; (void)dlen;
    return 0;
#endif
}

/* ---------- small utilities ---------- */

static int af_verbose = 1;
enum { PROFILE_FAST = 0, PROFILE_HYBRID = 1, PROFILE_COMPACT = 2 };
static int g_profile = PROFILE_HYBRID;
static int g_ignore_files = 0;   /* --ignore: respect .gitignore/.ignore/.fdignore + hide dotfiles */
static int g_include_hidden = 0; /* --hidden: with --ignore, include dotfiles */
static int g_follow_links = 0;   /* --follow: traverse symlinked directories */
static int g_ignore_explicit = 0; /* --ignore / --no-ignore given on CLI */
static int g_follow_explicit = 0; /* --follow given on CLI */

static void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n);
    if (!q) fprintf(stderr, "atfind: out of memory\n");
    return q;
}

static uint64_t mix64(uint64_t x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return x;
}

static inline uint64_t rotl64(uint64_t v, unsigned r) {
    return (v << r) | (v >> (64u - r));
}

/* Fast 64-bit integrity checksum for index sections (accidental corruption). */
static uint64_t af_checksum64(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    size_t n = len;
    uint64_t a = 0x243f6a8885a308d3ULL ^ (uint64_t)len;
    uint64_t b = 0x13198a2e03707344ULL ^ ((uint64_t)len * 0x9e3779b185ebca87ULL);
    while (n >= 16) {
        uint64_t w1, w2;
        memcpy(&w1, p, 8);
        memcpy(&w2, p + 8, 8);
        a = rotl64((a ^ w1) * 0x9e3779b185ebca87ULL, 27);
        b = rotl64((b ^ w2) * 0xc2b2ae3d27d4eb4fULL, 31);
        p += 16;
        n -= 16;
    }
    if (n >= 8) {
        uint64_t w;
        memcpy(&w, p, 8);
        a = rotl64((a ^ w) * 0x9e3779b185ebca87ULL, 29);
        p += 8;
        n -= 8;
    }
    if (n) {
        uint64_t w = 0;
        memcpy(&w, p, n);
        b = rotl64((b ^ w) * 0xc2b2ae3d27d4eb4fULL, 33);
    }
    return mix64(a ^ rotl64(b, 23) ^ ((uint64_t)len << 32));
}

/* ATLAS name hash: FNV-1a over bytes with a final avalanche. */
static uint64_t name_hash(const char *s, size_t n) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= (unsigned char)s[i];
        h *= 1099511628211ULL;
    }
    return mix64(h ^ (uint64_t)n);
}

static inline unsigned char lower_ascii(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + 32) : c;
}

static int eq_char(unsigned char a, unsigned char b, int icase) {
    if (a == b) return 1;
    return icase && lower_ascii(a) == lower_ascii(b);
}

/* Compare two byte strings as unsigned bytes; shorter prefix sorts first. */
static int name_compare(const char *a, size_t al, const char *b, size_t bl) {
    size_t m = al < bl ? al : bl;
    int r = m ? memcmp(a, b, m) : 0;
    if (r != 0) return r < 0 ? -1 : 1;
    if (al == bl) return 0;
    return al < bl ? -1 : 1;
}

/* ---------- glob + substring matching ---------- */

static int glob_match(const char *p, size_t pl, const char *s, size_t sl, int icase) {
    size_t pi = 0, si = 0, star_p = SIZE_MAX, star_s = 0;
    while (si < sl) {
        if (pi < pl && p[pi] == '*') {
            star_p = pi++;
            star_s = si;
            continue;
        }
        if (pi < pl && p[pi] == '?') {
            pi++; si++;
            continue;
        }
        if (pi < pl && p[pi] == '[') {
            size_t k = pi + 1;
            int neg = 0, matched = 0;
            if (k < pl && (p[k] == '!' || p[k] == '^')) { neg = 1; k++; }
            unsigned char sc = (unsigned char)s[si];
            int first = 1;
            while (k < pl && (p[k] != ']' || first)) {
                first = 0;
                unsigned char lo = (unsigned char)p[k];
                if (k + 2 < pl && p[k + 1] == '-' && p[k + 2] != ']') {
                    unsigned char hi = (unsigned char)p[k + 2];
                    if (icase) {
                        unsigned char slc = lower_ascii(sc), llo = lower_ascii(lo), lhi = lower_ascii(hi);
                        if (slc >= llo && slc <= lhi) matched = 1;
                        if (sc >= lo && sc <= hi) matched = 1;
                    } else if (sc >= lo && sc <= hi) matched = 1;
                    k += 3;
                } else {
                    if (eq_char(sc, lo, icase)) matched = 1;
                    k++;
                }
            }
            if (k >= pl) {
                if (eq_char((unsigned char)s[si], (unsigned char)'[', icase)) { pi++; si++; continue; }
            } else {
                if (matched != neg) { pi = k + 1; si++; continue; }
            }
        } else if (pi < pl && eq_char((unsigned char)p[pi], (unsigned char)s[si], icase)) {
            pi++; si++;
            continue;
        }
        if (star_p != SIZE_MAX) {
            pi = star_p + 1;
            si = ++star_s;
            continue;
        }
        return 0;
    }
    while (pi < pl && p[pi] == '*') pi++;
    return pi == pl;
}

static int has_wildcard(const char *p, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (p[i] == '*' || p[i] == '?' || p[i] == '[') return 1;
    return 0;
}

static int contains_bytes(const char *hay, size_t hn, const char *needle, size_t nn, int icase) {
    if (nn == 0) return 1;
    if (nn > hn) return 0;
    unsigned char first = (unsigned char)needle[0];
    size_t last = hn - nn;
    for (size_t i = 0; i <= last; i++) {
        if (!eq_char((unsigned char)hay[i], first, icase)) continue;
        size_t j = 1;
        while (j < nn && eq_char((unsigned char)hay[i + j], (unsigned char)needle[j], icase)) j++;
        if (j == nn) return 1;
    }
    return 0;
}

typedef struct {
    const char *pat;
    size_t len;
    int icase;
    int wildcard;
    int exact;
    int suffix_only;
    int prefix_only;
    int regex;
    regex_t re;
    int re_ok;
    int path;
    uint16_t type_mask;
    struct { const char *pat; size_t len; int path; int wildcard; } *excl;
    size_t nexcl, cap_excl;
    int has_path_excl;
    int has_maxdepth;
    uint32_t maxdepth;
    /* metadata filters (require a direct walk) */
    int has_size, size_op;      /* -1: <, 0: ==, 1: > */
    uint64_t size_val;
    int has_mtime, mtime_op;    /* 1: older than (age >), -1: newer than (age <) */
    int64_t mtime_age;
    int has_perm, perm_op;      /* 0: exact, 1: all bits (-), 2: any bit (/) */
    uint32_t perm_mode;
} Matcher;

static int matcher_init(Matcher *m, const char *pat, int icase, int exact, int regex, int path) {
    memset(m, 0, sizeof *m);
    m->pat = pat;
    m->len = strlen(pat);
    m->icase = icase;
    m->exact = exact;
    m->regex = regex;
    m->path = path;
    m->type_mask = 0xFFFFu;
    if (regex) {
        int cflags = REG_EXTENDED | REG_NOSUB;
        if (icase) cflags |= REG_ICASE;
        int rc = regcomp(&m->re, pat, cflags);
        if (rc != 0) {
            char err[256];
            regerror(rc, &m->re, err, sizeof err);
            fprintf(stderr, "atfind: invalid regex: %s\n", err);
            return 0;
        }
        m->re_ok = 1;
        return 1;
    }
    m->wildcard = has_wildcard(pat, m->len);
    if (m->wildcard) {
        size_t stars = 0, pos = 0;
        for (size_t i = 0; i < m->len; i++) {
            if (pat[i] == '*') { stars++; pos = i; }
        }
        if (stars == 1 && pat[0] == '*' && !has_wildcard(pat + 1, m->len - 1))
            m->suffix_only = 1;
        else if (stars == 1 && pos == m->len - 1 && !has_wildcard(pat, m->len - 1))
            m->prefix_only = 1;
    }
    return 1;
}

static void matcher_free(Matcher *m) {
    if (m->re_ok) {
        regfree(&m->re);
        m->re_ok = 0;
    }
    free(m->excl);
    m->excl = NULL;
    m->nexcl = m->cap_excl = 0;
}

static int matcher_add_exclude(Matcher *m, const char *pat) {
    if (!pat || !pat[0]) return 0;
    size_t len = strlen(pat);
    if (len > 4096) return 0;
    if (m->nexcl >= 64) return 0;
    if (m->nexcl == m->cap_excl) {
        size_t ncap = m->cap_excl ? m->cap_excl * 2 : 4;
        if (ncap > 64) ncap = 64;
        void *ne = realloc(m->excl, ncap * sizeof *m->excl);
        if (!ne) return 0;
        m->excl = ne;
        m->cap_excl = ncap;
    }
    m->excl[m->nexcl].pat = pat;
    m->excl[m->nexcl].len = len;
    m->excl[m->nexcl].path = memchr(pat, '/', len) != NULL;
    m->excl[m->nexcl].wildcard = has_wildcard(pat, len);
    if (m->excl[m->nexcl].path) m->has_path_excl = 1;
    m->nexcl++;
    return 1;
}

static int matcher_excluded_name(const Matcher *m, const char *name, size_t nlen) {
    for (size_t i = 0; i < m->nexcl; i++) {
        if (m->excl[i].path) continue;
        const char *p = m->excl[i].pat;
        size_t pl = m->excl[i].len;
        if (m->excl[i].wildcard) {
            if (glob_match(p, pl, name, nlen, m->icase)) return 1;
        } else if (nlen == pl) {
            if (!m->icase) {
                if (memcmp(name, p, pl) == 0) return 1;
            } else {
                size_t j = 0;
                while (j < pl && eq_char((unsigned char)name[j], (unsigned char)p[j], 1)) j++;
                if (j == pl) return 1;
            }
        }
    }
    return 0;
}

static int matcher_excluded_path(const Matcher *m, const char *path, size_t plen) {
    for (size_t i = 0; i < m->nexcl; i++) {
        if (!m->excl[i].path) continue;
        const char *p = m->excl[i].pat;
        size_t pl = m->excl[i].len;
        if (m->excl[i].wildcard) {
            if (glob_match(p, pl, path, plen, m->icase)) return 1;
        } else if (contains_bytes(path, plen, p, pl, m->icase)) {
            return 1;
        }
    }
    return 0;
}

static int matcher_type_ok(const Matcher *m, unsigned type) {
    if (type > 15u) return 0;
    return (int)((m->type_mask >> type) & 1u);
}

static int matcher_any_type(const Matcher *m) {
    return m->type_mask == 0xFFFFu;
}

static int ends_with(const char *name, size_t nlen, const char *suf, size_t slen, int icase) {
    if (nlen < slen) return 0;
    const char *a = name + nlen - slen;
    if (!icase) return memcmp(a, suf, slen) == 0;
    for (size_t i = 0; i < slen; i++)
        if (!eq_char((unsigned char)a[i], (unsigned char)suf[i], 1)) return 0;
    return 1;
}

static int matcher_matches(const Matcher *m, const char *name, size_t nlen) {
    if (m->regex) {
        (void)nlen; /* decoded names and paths are NUL-terminated */
        return regexec(&m->re, name, 0, NULL, 0) == 0;
    }
    if (m->wildcard) {
        if (m->suffix_only) return ends_with(name, nlen, m->pat + 1, m->len - 1, m->icase);
        if (m->prefix_only) {
            size_t pl = m->len - 1;
            if (nlen < pl) return 0;
            if (!m->icase) return memcmp(name, m->pat, pl) == 0;
            for (size_t i = 0; i < pl; i++)
                if (!eq_char((unsigned char)name[i], (unsigned char)m->pat[i], 1)) return 0;
            return 1;
        }
        return glob_match(m->pat, m->len, name, nlen, m->icase);
    }
    if (m->exact) {
        if (nlen != m->len) return 0;
        if (!m->icase) return memcmp(name, m->pat, nlen) == 0;
        for (size_t i = 0; i < nlen; i++)
            if (!eq_char((unsigned char)name[i], (unsigned char)m->pat[i], 1)) return 0;
        return 1;
    }
    return contains_bytes(name, nlen, m->pat, m->len, m->icase);
}

/* ---------- index open / validation ---------- */

static void index_close(AfIndex *ix) {
    if (!ix) return;
    if (ix->dir_paths) {
        uint64_t nd = ix->h ? ix->h->dir_count : 0;
        for (uint64_t i = 0; i < nd; i++) free(ix->dir_paths[i]);
        free(ix->dir_paths);
    }
    if (ix->map && ix->map != MAP_FAILED) munmap(ix->map, ix->size);
    if (ix->fd >= 0) close(ix->fd);
    free(ix->verified_blocks);
    free(ix->dir_depths);
    free(ix->dirs_heap);
    free(ix->name_offsets_heap);
    free(ix->occ_heap);
#ifdef HAVE_ZSTD
    if (ix->dctx) ZSTD_freeDCtx(ix->dctx);
#endif
    memset(ix, 0, sizeof *ix);
    ix->fd = -1;
}

static int in_bounds(uint64_t off, uint64_t len, uint64_t size) {
    return off <= size && len <= size - off;
}

static int section_bounds(uint64_t off, uint64_t count, uint64_t elem, uint64_t size) {
    if (elem && count > UINT64_MAX / elem) return 0;
    return in_bounds(off, count * elem, size);
}

static int zstd_frame_matches(const uint8_t *src, size_t slen, uint64_t expected) {
#ifdef HAVE_ZSTD
    size_t extent = zstd_frame_extent(src, slen);
    if (extent == 0 || extent > slen) return 0;
    unsigned long long fs = ZSTD_getFrameContentSize(src, extent);
    if (fs == ZSTD_CONTENTSIZE_ERROR || fs == ZSTD_CONTENTSIZE_UNKNOWN) return 0;
    return fs == expected;
#else
    (void)src; (void)slen; (void)expected;
    return 0;
#endif
}

/* Decompress a zstd frame exactly into a freshly allocated buffer. */
static void *zstd_load_section(AfIndex *ix, const uint8_t *src, size_t slen, uint64_t raw_size) {
    if (raw_size == 0 || raw_size > (uint64_t)SIZE_MAX) return NULL;
    if (!zstd_frame_matches(src, slen, raw_size)) return NULL;
    void *buf = malloc((size_t)raw_size);
    if (!buf) return NULL;
    if (!zstd_decompress_checked(ix, src, slen, buf, (size_t)raw_size)) {
        free(buf);
        return NULL;
    }
    return buf;
}

/* Verify a raw or compressed on-disk section against its header checksum. */
static int verify_raw_section(AfIndex *ix, uint64_t off, uint64_t len, uint64_t want) {
    if (len > SIZE_MAX || !in_bounds(off, len, ix->size)) return 0;
    return af_checksum64(ix->map + off, (size_t)len) == want;
}

static int verify_compressed_section(AfIndex *ix, uint64_t off, uint64_t maxlen, uint64_t want) {
#ifdef HAVE_ZSTD
    if (maxlen == 0 || maxlen > SIZE_MAX || !in_bounds(off, maxlen, ix->size)) return 0;
    size_t extent = zstd_frame_extent(ix->map + off, (size_t)maxlen);
    if (extent == 0 || extent > maxlen) return 0;
    return af_checksum64(ix->map + off, extent) == want;
#else
    (void)ix; (void)off; (void)maxlen; (void)want;
    return 0;
#endif
}

/* Occurrence table is verified and decompressed lazily: count-only queries never need it. */
static int index_ensure_occ(AfIndex *ix) {
    if (ix->occ && ix->occ_verified) return 1;
    const AfHeader *h = ix->h;
    if (!ix->occ_verified) {
        if (ix->flags & AF_F_ZSTD_OCC) {
            if (h->occ_off >= h->name_data_off ||
                !verify_compressed_section(ix, h->occ_off, h->name_data_off - h->occ_off, h->occ_chk))
                return 0;
        } else {
            if (h->entry_count > UINT64_MAX / 4 ||
                !verify_raw_section(ix, h->occ_off, h->entry_count * 4, h->occ_chk))
                return 0;
        }
        ix->occ_verified = 1;
    }
    if (ix->occ) return 1;
    if (!(ix->flags & AF_F_ZSTD_OCC)) return 0;
    if (h->occ_off >= h->name_data_off) return 0;
    uint64_t clen = h->name_data_off - h->occ_off;
    if (!in_bounds(h->occ_off, clen, ix->size)) return 0;
    if (h->entry_count > UINT64_MAX / 4) return 0;
    uint32_t *buf = zstd_load_section(ix, ix->map + h->occ_off, (size_t)clen,
                                      h->entry_count * 4);
    if (!buf) return 0;
    ix->occ = buf;
    ix->occ_heap = buf;
    return 1;
}

static int index_ensure_dirs(AfIndex *ix) {
    if (ix->dirs && ix->dirs_verified) return 1;
    const AfHeader *h = ix->h;
    if (!ix->dirs_verified) {
        if (ix->flags & AF_F_ZSTD_DIRS) {
            if (h->dirs_off >= h->name_offsets_off ||
                !verify_compressed_section(ix, h->dirs_off, h->name_offsets_off - h->dirs_off, h->dirs_chk))
                return 0;
        } else {
            if (h->dir_count > UINT64_MAX / sizeof(AfDir2) ||
                !verify_raw_section(ix, h->dirs_off, h->dir_count * sizeof(AfDir2), h->dirs_chk))
                return 0;
        }
        ix->dirs_verified = 1;
    }
    if (ix->dirs) {
        if (ix->dirs[h->root_id].parent != AF_NONE || ix->dirs[h->root_id].name_id != AF_NONE)
            return 0;
        return 1;
    }
    if (!(ix->flags & AF_F_ZSTD_DIRS)) return 0;
    if (h->dirs_off >= h->name_offsets_off) return 0;
    uint64_t clen = h->name_offsets_off - h->dirs_off;
    if (!in_bounds(h->dirs_off, clen, ix->size)) return 0;
    uint32_t *buf = zstd_load_section(ix, ix->map + h->dirs_off, (size_t)clen,
                                      h->dir_count * sizeof(AfDir2));
    if (!buf) return 0;
    ix->dirs_heap = (AfDir2 *)buf;
    ix->dirs = ix->dirs_heap;
    if (ix->dirs[h->root_id].parent != AF_NONE || ix->dirs[h->root_id].name_id != AF_NONE) {
        return 0;
    }
    return 1;
}

static int index_ensure_depths(AfIndex *ix) {
    if (ix->dir_depths) return 1;
    if (!index_ensure_dirs(ix)) return 0;
    uint64_t nd64 = ix->h->dir_count;
    if (nd64 == 0 || nd64 > UINT32_MAX) return 0;
    uint32_t nd = (uint32_t)nd64;
    if (ix->h->root_id >= nd) return 0;
    uint32_t *dep = malloc((size_t)nd * sizeof *dep);
    if (!dep) return 0;
    for (uint32_t i = 0; i < nd; i++) dep[i] = UINT32_MAX;
    dep[ix->h->root_id] = 0;
    uint32_t stack[AF_MAX_DEPTH];
    for (uint32_t start = 0; start < nd; start++) {
        if (dep[start] != UINT32_MAX) continue;
        int sp = 0;
        uint32_t d = start;
        while (dep[d] == UINT32_MAX) {
            if (sp >= AF_MAX_DEPTH) { free(dep); return 0; }
            uint32_t parent = ix->dirs[d].parent;
            if (parent >= nd) { free(dep); return 0; }
            stack[sp++] = d;
            d = parent;
        }
        uint32_t base = dep[d];
        while (sp > 0) {
            uint32_t cur = stack[--sp];
            if (base >= AF_MAX_DEPTH) { free(dep); return 0; }
            base++;
            dep[cur] = base;
        }
    }
    ix->dir_depths = dep;
    return 1;
}

static int index_ensure_offsets(AfIndex *ix) {
    if (ix->name_offsets && ix->offsets_verified) return 1;
    const AfHeader *h = ix->h;
    if (!ix->offsets_verified) {
        if (ix->flags & AF_F_ZSTD_OFFS) {
            if (h->name_offsets_off >= h->occ_off ||
                !verify_compressed_section(ix, h->name_offsets_off, h->occ_off - h->name_offsets_off, h->offsets_chk))
                return 0;
        } else {
            if (h->name_count > (UINT64_MAX / 4) - 1 ||
                !verify_raw_section(ix, h->name_offsets_off, (h->name_count + 1) * 4, h->offsets_chk))
                return 0;
        }
        ix->offsets_verified = 1;
    }
    if (ix->name_offsets) return 1;
    if (!(ix->flags & AF_F_ZSTD_OFFS)) return 0;
    if (h->name_offsets_off >= h->occ_off) return 0;
    uint64_t clen = h->occ_off - h->name_offsets_off;
    if (!in_bounds(h->name_offsets_off, clen, ix->size)) return 0;
    uint32_t *buf = zstd_load_section(ix, ix->map + h->name_offsets_off, (size_t)clen,
                                      (h->name_count + 1) * 4);
    if (!buf) return 0;
    ix->name_offsets_heap = buf;
    ix->name_offsets = buf;
    if (buf[0] != 0 || buf[h->name_count] != h->entry_count) return 0;
    return 1;
}

static int index_open(const char *path, AfIndex *ix) {
    memset(ix, 0, sizeof *ix);
    ix->fd = -1;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(AfHeader)) {
        close(fd);
        return 0;
    }
    size_t sz = (size_t)st.st_size;
    void *map = mmap(NULL, sz, PROT_READ, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        return 0;
    }
    const AfHeader *h = (const AfHeader *)map;
    int ok = 1;
    if (memcmp(h->magic, AF_MAGIC, 8) != 0) ok = 0;
    if (h->version != AF_VERSION) ok = 0;
    if (h->header_size != sizeof(AfHeader)) ok = 0;
    if (h->total_size != sz) ok = 0;
    if (h->block_size != AF_BLOCK_SIZE) ok = 0;
    if (h->entry_count == 0 || h->dir_count == 0 || h->name_count == 0 || h->block_count == 0) ok = 0;
    if (h->entry_count > UINT32_MAX || h->name_count > UINT32_MAX) ok = 0;
    if (h->dir_count > (1ULL << 28)) ok = 0;
    if (h->name_count > h->entry_count) ok = 0;
    if (h->block_count != (h->name_count + AF_BLOCK_SIZE - 1) / AF_BLOCK_SIZE) ok = 0;
    if (h->root_id >= h->dir_count) ok = 0;
    if (!in_bounds(h->root_off, h->root_len, sz)) ok = 0;
    if (h->root_len == 0 || h->root_len > AF_MAX_PATH) ok = 0;
    uint32_t flags = (uint32_t)h->reserved;
    if (flags & ~(AF_F_ZSTD_ALL | AF_F_IGNORE | AF_F_FOLLOW)) ok = 0;
#ifndef HAVE_ZSTD
    if (flags & AF_F_ZSTD_ALL) ok = 0;
#endif
    int zd = (flags & AF_F_ZSTD_DIRS) != 0;
    int zo = (flags & AF_F_ZSTD_OFFS) != 0;
    int zc = (flags & AF_F_ZSTD_OCC) != 0;
    uint64_t block_meta_len = 0;
    if (ok) {
        if (h->block_count > (UINT64_MAX - 4) / 12) ok = 0;
        else block_meta_len = (h->block_count + 1) * 4 + h->block_count * 8;
        if (ok && ((h->block_index_off & 3) != 0 ||
                   !in_bounds(h->block_index_off, block_meta_len, sz))) ok = 0;
    }
    if (!zd) {
        if (!section_bounds(h->dirs_off, h->dir_count, sizeof(AfDir2), sz)) ok = 0;
        if ((h->dirs_off & 3) != 0) ok = 0;
    } else if (!(h->dirs_off < h->name_offsets_off &&
                 in_bounds(h->dirs_off, h->name_offsets_off - h->dirs_off, sz))) {
        ok = 0;
    }
    if (!zo) {
        if (!section_bounds(h->name_offsets_off, h->name_count + 1, 4, sz)) ok = 0;
        if ((h->name_offsets_off & 3) != 0) ok = 0;
    } else if (!(h->name_offsets_off < h->occ_off &&
                 in_bounds(h->name_offsets_off, h->occ_off - h->name_offsets_off, sz))) {
        ok = 0;
    }
    if (!zc) {
        if (!section_bounds(h->occ_off, h->entry_count, 4, sz)) ok = 0;
        if ((h->occ_off & 3) != 0) ok = 0;
    } else if (!(h->occ_off < h->name_data_off &&
                 in_bounds(h->occ_off, h->name_data_off - h->occ_off, sz))) {
        ok = 0;
    }
    if (!in_bounds(h->name_data_off, h->name_data_size, sz)) ok = 0;
    if (h->name_data_size == 0 || h->name_data_size > UINT32_MAX) ok = 0;
    if (ok) {
        if (af_checksum64((const uint8_t *)map + h->root_off, (size_t)h->root_len) != h->root_chk)
            ok = 0;
        if (ok && af_checksum64((const uint8_t *)map + h->block_index_off,
                                (size_t)block_meta_len) != h->block_index_chk)
            ok = 0;
    }
    if (!ok) {
        munmap(map, sz);
        close(fd);
        return 0;
    }
    ix->fd = fd;
    ix->size = sz;
    ix->map = (uint8_t *)map;
    ix->h = h;
    ix->flags = flags;
    ix->block_offsets = (const uint32_t *)(ix->map + h->block_index_off);
    ix->block_checksums = ix->map + h->block_index_off + (h->block_count + 1) * 4;
    ix->name_data = ix->map + h->name_data_off;
    ix->root = (const char *)(ix->map + h->root_off);

    if (zd) {
        ix->dirs = NULL; /* loaded lazily by index_ensure_dirs */
    } else {
        ix->dirs = (const AfDir2 *)(ix->map + h->dirs_off);
        if (ix->dirs[h->root_id].parent != AF_NONE || ix->dirs[h->root_id].name_id != AF_NONE) {
            index_close(ix);
            return 0;
        }
    }
    if (zo) {
        ix->name_offsets = NULL; /* loaded lazily by index_ensure_offsets */
    } else {
        ix->name_offsets = (const uint32_t *)(ix->map + h->name_offsets_off);
        if (ix->name_offsets[0] != 0 || ix->name_offsets[h->name_count] != h->entry_count) {
            index_close(ix);
            return 0;
        }
    }
    if (zc) {
        ix->occ = NULL; /* loaded on demand by index_ensure_occ */
    } else {
        ix->occ = (const uint32_t *)(ix->map + h->occ_off);
    }
    ix->occ_verified = 0; /* raw/compressed section checksum verified on first use */

    /* cheap structural invariants */
    if (ix->block_offsets[0] != 0 ||
        ix->block_offsets[h->block_count] != h->name_data_size) {
        index_close(ix);
        return 0;
    }
    return 1;
}

/* Verify a name block against its per-block checksum, caching verified bits. */
static int index_verify_block(AfIndex *ix, uint64_t block, uint32_t start, uint32_t end) {
    if (block >= ix->h->block_count || start > end || end > ix->h->name_data_size)
        return 0;
    int cache = 1;
    if (!ix->verified_blocks) {
        uint64_t nbytes = (ix->h->block_count + 7) / 8;
        if (nbytes > 0 && nbytes <= SIZE_MAX)
            ix->verified_blocks = calloc((size_t)nbytes, 1);
        if (!ix->verified_blocks) cache = 0;
    }
    if (cache && ix->verified_blocks) {
        uint8_t mask = (uint8_t)(1u << (block & 7u));
        if (ix->verified_blocks[block >> 3] & mask) return 1;
    }
    uint64_t stored = 0;
    memcpy(&stored, ix->block_checksums + (size_t)block * 8, 8);
    uint64_t calc = af_checksum64(ix->name_data + start, (size_t)(end - start));
    if (calc != stored) return 0;
    if (cache && ix->verified_blocks)
        ix->verified_blocks[block >> 3] |= (uint8_t)(1u << (block & 7u));
    return 1;
}

/* Decode one front-coded name block. Bounded by block boundaries and caps. */
typedef struct {
    const uint8_t *p;
    const uint8_t *end;
    uint8_t *owned;
    char prev[AF_MAX_NAME + 1];
    size_t prev_len;
    uint32_t remaining;
} BlockDec;

static int dec_init(AfIndex *ix, uint64_t block, BlockDec *d) {
    if (block >= ix->h->block_count) return 0;
    uint32_t start = ix->block_offsets[block];
    uint32_t end = ix->block_offsets[block + 1];
    if (start > end || end > ix->h->name_data_size) return 0;
    if (!index_verify_block(ix, block, start, end)) return 0;
    d->owned = NULL;
    if (ix->flags & AF_F_ZSTD_NAMES) {
        if (end - start < 4) return 0;
        uint32_t raw_len = 0;
        memcpy(&raw_len, ix->name_data + start, 4);
        if (raw_len == 0 || raw_len > AF_RAW_BLOCK_MAX) return 0;
        const uint8_t *src = ix->name_data + start + 4;
        size_t clen = (size_t)(end - start - 4);
        if (!zstd_frame_matches(src, clen, raw_len)) return 0;
        uint8_t *buf = malloc(raw_len);
        if (!buf) return 0;
        if (!zstd_decompress_checked(ix, src, clen, buf, raw_len)) {
            free(buf);
            return 0;
        }
        d->owned = buf;
        d->p = buf;
        d->end = buf + raw_len;
    } else {
        d->p = ix->name_data + start;
        d->end = ix->name_data + end;
    }
    d->prev_len = 0;
    d->prev[0] = 0;
    uint64_t first = block * AF_BLOCK_SIZE;
    uint64_t count = ix->h->name_count - first;
    if (count > AF_BLOCK_SIZE) count = AF_BLOCK_SIZE;
    d->remaining = (uint32_t)count;
    return 1;
}

static void dec_free(BlockDec *d) {
    free(d->owned);
    d->owned = NULL;
}

/* returns 1 = decoded, 0 = end of block, -1 = corrupt */
static int dec_next(BlockDec *d, char *out, size_t *olen) {
    if (d->remaining == 0) return 0;
    if (d->p >= d->end) return -1;
    uint32_t prefix = 0;
    int shift = 0;
    for (;;) {
        if (d->p >= d->end || shift > 28) return -1;
        unsigned char b = *d->p++;
        prefix |= (uint32_t)(b & 127u) << shift;
        if (!(b & 128u)) break;
        shift += 7;
    }
    if (prefix > d->prev_len || prefix > AF_MAX_NAME) return -1;
    const uint8_t *nul = memchr(d->p, 0, (size_t)(d->end - d->p));
    if (!nul) return -1;
    size_t suffix = (size_t)(nul - d->p);
    if (prefix + suffix > AF_MAX_NAME) return -1;
    memcpy(out, d->prev, prefix);
    memcpy(out + prefix, d->p, suffix);
    out[prefix + suffix] = 0;
    d->prev_len = prefix + suffix;
    memcpy(d->prev, out, d->prev_len + 1);
    d->p = nul + 1;
    d->remaining--;
    if (olen) *olen = d->prev_len;
    return 1;
}

/* Random access to a unique name by id; out must hold AF_MAX_NAME+1 bytes. */
static int index_get_name(AfIndex *ix, uint32_t nid, char *out, size_t *olen) {
    if (nid >= ix->h->name_count) return 0;
    uint64_t block = nid / AF_BLOCK_SIZE;
    uint32_t target = nid % AF_BLOCK_SIZE;
    BlockDec d;
    if (!dec_init(ix, block, &d)) return 0;
    char tmp[AF_MAX_NAME + 1];
    size_t len = 0;
    int ok = 1;
    for (uint32_t i = 0; i <= target; i++) {
        int r = dec_next(&d, tmp, &len);
        if (r != 1) { ok = 0; break; }
    }
    if (ok) {
        memcpy(out, tmp, len + 1);
        if (olen) *olen = len;
    }
    dec_free(&d);
    return ok;
}

static int block_first_name(AfIndex *ix, uint64_t block, char *out, size_t *olen) {
    BlockDec d;
    if (!dec_init(ix, block, &d)) return -1;
    int r = dec_next(&d, out, olen);
    dec_free(&d);
    return r == 1 ? 0 : -1;
}

/* Bounded cache of resolved directory paths, used when emitting results. */
#define AF_PATH_CACHE_MAX (64u * 1024u * 1024u)
#define AF_PATH_CACHE_MAX_DIRS (1u << 22)

static int dir_path_cache_init(AfIndex *ix) {
    if (ix->dir_paths) return 1;
    if (ix->h->dir_count > AF_PATH_CACHE_MAX_DIRS) return 0;
    ix->dir_paths = calloc((size_t)ix->h->dir_count, sizeof(char *));
    ix->dir_path_bytes = 0;
    return ix->dir_paths != NULL;
}

/* Returns a cached path, or a caller-owned path when *is_cached is 0. */
static char *dir_path_get(AfIndex *ix, uint32_t dir_id, int *is_cached) {
    *is_cached = 0;
    if (!dir_path_cache_init(ix)) return NULL;
    char *hit = ix->dir_paths[dir_id];
    if (hit) { *is_cached = 1; return hit; }

    uint32_t chain[AF_MAX_DEPTH];
    int nchain = 0;
    uint32_t d = dir_id;
    for (;;) {
        if (d >= ix->h->dir_count) return NULL;
        if (d == ix->h->root_id) break;
        if (ix->dir_paths[d]) break;
        if (nchain >= AF_MAX_DEPTH) return NULL;
        const AfDir2 *dir = &ix->dirs[d];
        chain[nchain++] = dir->name_id;
        if (dir->parent >= ix->h->dir_count) return NULL;
        d = dir->parent;
    }
    const char *base = ix->root;
    size_t pos = ix->h->root_len;
    if (pos > AF_MAX_PATH) return NULL;
    if (d != ix->h->root_id) {
        hit = ix->dir_paths[d];
        if (!hit) return NULL;
        base = hit;
        pos = strlen(hit);
    }
    size_t cap = pos + 128;
    if (cap > (size_t)AF_MAX_PATH + 1) cap = AF_MAX_PATH + 1;
    char *out = malloc(cap);
    if (!out) return NULL;
    if (pos) memcpy(out, base, pos);

    char nbuf[AF_MAX_NAME + 1];
    for (int i = nchain - 1; i >= 0; i--) {
        size_t nl = 0;
        if (!index_get_name(ix, chain[i], nbuf, &nl)) { free(out); return NULL; }
        int need_slash = !(pos == 1 && out[0] == '/');
        size_t add = nl + (need_slash ? 1u : 0u);
        if (pos + add > AF_MAX_PATH) { free(out); return NULL; }
        if (pos + add + 1 > cap) {
            size_t ncap = cap;
            while (ncap < pos + add + 1) {
                if (ncap > ((size_t)AF_MAX_PATH + 1) / 2) {
                    ncap = (size_t)AF_MAX_PATH + 1;
                    break;
                }
                ncap *= 2;
            }
            if (ncap > (size_t)AF_MAX_PATH + 1) ncap = (size_t)AF_MAX_PATH + 1;
            char *tmp = realloc(out, ncap);
            if (!tmp) { free(out); return NULL; }
            out = tmp;
            cap = ncap;
        }
        if (need_slash) out[pos++] = '/';
        memcpy(out + pos, nbuf, nl);
        pos += nl;
    }
    out[pos] = 0;
    if (ix->dir_path_bytes + pos + 1 <= AF_PATH_CACHE_MAX) {
        ix->dir_paths[dir_id] = out;
        ix->dir_path_bytes += pos + 1;
        *is_cached = 1;
    }
    return out;
}

/* Ensure a growable path buffer has room for `need` bytes (including NUL). */
static int path_buf_reserve(char **buf, size_t *cap, size_t need) {
    if (need > (size_t)AF_MAX_PATH + 1) return 0;
    if (*cap >= need) return 1;
    size_t ncap = *cap ? *cap : 256;
    while (ncap < need) {
        if (ncap > ((size_t)AF_MAX_PATH + 1) / 2) {
            ncap = (size_t)AF_MAX_PATH + 1;
            break;
        }
        ncap *= 2;
    }
    char *nb = realloc(*buf, ncap);
    if (!nb) return 0;
    *buf = nb;
    *cap = ncap;
    return 1;
}

/* Format a full path from parent dir id + entry name into a reusable buffer.
 * Returns the path length, or -1 on failure. */
static int build_path_buf(AfIndex *ix, uint32_t dir_id, const char *ename, size_t elen,
                          char **buf, size_t *bufcap) {
    if (!buf || !bufcap || dir_id >= ix->h->dir_count) return -1;
    if (!index_ensure_dirs(ix)) return -1;
    int cached = 0;
    char *dpath = dir_path_get(ix, dir_id, &cached);
    if (dpath) {
        size_t dl = strlen(dpath);
        int root_slash = (dl == 1 && dpath[0] == '/');
        size_t need = dl + (root_slash ? 0u : 1u) + elen;
        if (need > (size_t)AF_MAX_PATH || !path_buf_reserve(buf, bufcap, need + 1)) {
            if (!cached) free(dpath);
            return -1;
        }
        char *out = *buf;
        memcpy(out, dpath, dl);
        size_t pos = dl;
        if (!root_slash) out[pos++] = '/';
        memcpy(out + pos, ename, elen);
        pos += elen;
        out[pos] = 0;
        if (!cached) free(dpath);
        return (int)pos;
    }
    uint32_t chain[AF_MAX_DEPTH];
    int nchain = 0;
    uint32_t d = dir_id;
    int guard = 0;
    while (d != ix->h->root_id) {
        if (d >= ix->h->dir_count || guard++ > AF_MAX_DEPTH) return -1;
        const AfDir2 *dir = &ix->dirs[d];
        if (nchain >= AF_MAX_DEPTH) return -1;
        chain[nchain++] = dir->name_id;
        d = dir->parent;
    }
    size_t root_len = ix->h->root_len;
    if (root_len > (size_t)AF_MAX_PATH || !path_buf_reserve(buf, bufcap, root_len + 1)) return -1;
    char *out = *buf;
    memcpy(out, ix->root, root_len);
    size_t pos = root_len;
    int root_slash = (root_len == 1 && ix->root[0] == '/');
    char nbuf[AF_MAX_NAME + 1];
    for (int i = nchain - 1; i >= 0; i--) {
        size_t nl = 0;
        if (!index_get_name(ix, chain[i], nbuf, &nl)) return -1;
        int need_slash = !(root_slash && pos == 1);
        size_t add = nl + (need_slash ? 1u : 0u);
        if (pos + add > (size_t)AF_MAX_PATH || !path_buf_reserve(buf, bufcap, pos + add + 1)) return -1;
        out = *buf;
        if (need_slash) out[pos++] = '/';
        memcpy(out + pos, nbuf, nl);
        pos += nl;
    }
    int need_slash = !(root_slash && pos == 1);
    size_t add = elen + (need_slash ? 1u : 0u);
    if (pos + add > (size_t)AF_MAX_PATH || !path_buf_reserve(buf, bufcap, pos + add + 1)) return -1;
    out = *buf;
    if (need_slash) out[pos++] = '/';
    memcpy(out + pos, ename, elen);
    pos += elen;
    out[pos] = 0;
    return (int)pos;
}

/* ---------- directory resolution / subtree scope (index-backed) ---------- */

typedef struct {
    uint32_t *off;    /* dir_count + 1: children range per directory */
    uint32_t *child;  /* child dir ids grouped by parent */
} DirAdj;

static void dir_adj_free(DirAdj *a) {
    if (!a) return;
    free(a->off);
    free(a->child);
    memset(a, 0, sizeof *a);
}

static int dir_adj_build(AfIndex *ix, DirAdj *a) {
    memset(a, 0, sizeof *a);
    if (!index_ensure_dirs(ix)) return 0;
    uint64_t nd64 = ix->h->dir_count;
    if (nd64 == 0 || nd64 > UINT32_MAX) return 0;
    uint32_t nd = (uint32_t)nd64;
    uint32_t root = ix->h->root_id;
    if (root >= nd) return 0;
    uint32_t *off = calloc((size_t)nd + 1, sizeof *off);
    if (!off) return 0;
    for (uint32_t i = 0; i < nd; i++) {
        if (i == root) continue;
        uint32_t par = ix->dirs[i].parent;
        if (par >= nd) { free(off); return 0; }
        off[par + 1]++;
    }
    for (uint32_t i = 0; i < nd; i++) {
        if (off[i + 1] > UINT32_MAX - off[i]) { free(off); return 0; }
        off[i + 1] += off[i];
    }
    if (off[nd] != nd - 1) { free(off); return 0; }
    size_t nchild = nd > 1 ? (size_t)(nd - 1) : 1;
    uint32_t *child = malloc(nchild * sizeof *child);
    uint32_t *cur = malloc((size_t)nd * sizeof *cur);
    if (!child || !cur) { free(off); free(child); free(cur); return 0; }
    memcpy(cur, off, (size_t)nd * sizeof *cur);
    for (uint32_t i = 0; i < nd; i++) {
        if (i == root) continue;
        uint32_t par = ix->dirs[i].parent;
        child[cur[par]++] = i;
    }
    free(cur);
    a->off = off;
    a->child = child;
    return 1;
}

static int index_dir_name_eq(AfIndex *ix, uint32_t dir_id, const char *name, size_t nlen,
                             int *corrupt) {
    if (dir_id >= ix->h->dir_count) { *corrupt = 1; return 0; }
    uint32_t nid = ix->dirs[dir_id].name_id;
    if (nid >= ix->h->name_count) { *corrupt = 1; return 0; }
    char nb[AF_MAX_NAME + 1];
    size_t nl = 0;
    if (!index_get_name(ix, nid, nb, &nl)) { *corrupt = 1; return 0; }
    return nl == nlen && memcmp(nb, name, nlen) == 0;
}

/* Normalize an absolute path lexically (collapse //, ., ..) without resolving
 * symlinks. Returns a malloc'd path or NULL on failure. */
static char *lexical_abs(const char *path) {
    if (!path || !*path) return NULL;
    size_t plen = strlen(path);
    char *full = NULL;
    if (path[0] == '/') {
        full = strdup(path);
        if (!full) return NULL;
    } else {
        char *cwd = getcwd(NULL, 0);
        if (!cwd) return NULL;
        size_t cl = strlen(cwd);
        if (cl > (size_t)AF_MAX_PATH * 2 || plen > (size_t)AF_MAX_PATH * 2) {
            free(cwd);
            return NULL;
        }
        full = malloc(cl + plen + 2);
        if (!full) { free(cwd); return NULL; }
        memcpy(full, cwd, cl);
        full[cl] = '/';
        memcpy(full + cl + 1, path, plen + 1);
        free(cwd);
    }
    size_t fl = strlen(full);
    if (fl > (size_t)AF_MAX_PATH * 2) { free(full); return NULL; }
    char *out = malloc(fl + 2);
    if (!out) { free(full); return NULL; }
    size_t ol = 0;
    out[ol++] = '/';
    const char *p = full;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *s0 = p;
        while (*p && *p != '/') p++;
        size_t l = (size_t)(p - s0);
        if (l == 1 && s0[0] == '.') continue;
        if (l == 2 && s0[0] == '.' && s0[1] == '.') {
            while (ol > 1 && out[ol - 1] != '/') ol--;
            if (ol > 1) ol--;
            continue;
        }
        if (ol > 1) out[ol++] = '/';
        memcpy(out + ol, s0, l);
        ol += l;
    }
    out[ol] = 0;
    free(full);
    return out;
}

/* Walk relative path components from the index root. */
static int index_resolve_rel(AfIndex *ix, const DirAdj *adj, const char *rel,
                             uint32_t *id_out) {
    uint32_t nd = (uint32_t)ix->h->dir_count;
    uint32_t cur = ix->h->root_id;
    const char *q = rel;
    while (*q) {
        while (*q == '/') q++;
        if (!*q) break;
        const char *start = q;
        while (*q && *q != '/') q++;
        size_t clen = (size_t)(q - start);
        if (clen == 0) continue;
        if (clen > AF_MAX_NAME) return 0;
        int found = 0, corrupt = 0;
        uint32_t begin = adj->off[cur], end = adj->off[cur + 1];
        if (begin > end || end > nd) return -1;
        for (uint32_t k = begin; k < end; k++) {
            uint32_t cid = adj->child[k];
            if (cid >= nd) return -1;
            int eq = index_dir_name_eq(ix, cid, start, clen, &corrupt);
            if (corrupt) return -1;
            if (eq) { cur = cid; found = 1; break; }
        }
        if (!found) return 0;
    }
    *id_out = cur;
    return 1;
}

/* Resolve a directory path to a directory id inside the index.
 * Tries lexical matching first (so followed symlink aliases inside the index
 * keep their indexed paths), then a canonical realpath fallback.
 * Returns 1 when found, 0 when outside/not present in the index, -1 if corrupt. */
static int index_resolve_dir(AfIndex *ix, const DirAdj *adj, const char *path,
                             uint32_t *id_out) {
    if (!path || !*path) return 0;
    if (!index_ensure_dirs(ix)) return -1;
    uint64_t nd64 = ix->h->dir_count;
    if (nd64 == 0 || nd64 > UINT32_MAX) return -1;
    uint32_t root = ix->h->root_id;
    if (root >= (uint32_t)nd64) return -1;
    char *rootraw = strndup(ix->root, ix->h->root_len);
    if (!rootraw) return -1;
    size_t rlen = strlen(rootraw);
    while (rlen > 1 && rootraw[rlen - 1] == '/') rootraw[--rlen] = 0;

    int result = 0;
    const char *rel = NULL;
    char *lex = lexical_abs(path);
    if (lex) {
        if (strcmp(lex, rootraw) == 0) {
            *id_out = root;
            result = 1;
        } else if (rlen == 1 && rootraw[0] == '/' && lex[0] == '/') {
            rel = lex + 1;
        } else if (strlen(lex) > rlen && !strncmp(lex, rootraw, rlen) &&
                   lex[rlen] == '/') {
            rel = lex + rlen + 1;
        }
        if (!result && rel) result = index_resolve_rel(ix, adj, rel, id_out);
        free(lex);
    }
    if (result == 0) {
        char *target = realpath(path, NULL);
        char *rootreal = realpath(rootraw, NULL);
        if (target && rootreal) {
            size_t rrlen = strlen(rootreal);
            while (rrlen > 1 && rootreal[rrlen - 1] == '/') rootreal[--rrlen] = 0;
            rel = NULL;
            if (strcmp(target, rootreal) == 0) {
                *id_out = root;
                result = 1;
            } else if (rrlen == 1 && rootreal[0] == '/' && target[0] == '/') {
                rel = target + 1;
            } else if (strlen(target) > rrlen && !strncmp(target, rootreal, rrlen) &&
                       target[rrlen] == '/') {
                rel = target + rrlen + 1;
            }
            if (!result && rel) result = index_resolve_rel(ix, adj, rel, id_out);
        }
        free(target);
        free(rootreal);
    }
    free(rootraw);
    return result;
}

/* Build an inclusion mask for the subtree rooted at start_id.
 * Caller owns *scope_out. Returns 0 on success, -1 on error. */
static int index_scope_mark(AfIndex *ix, const DirAdj *adj, uint32_t start_id,
                            uint8_t **scope_out) {
    *scope_out = NULL;
    uint64_t nd64 = ix->h->dir_count;
    if (nd64 == 0 || nd64 > (64u * 1024u * 1024u) || nd64 > SIZE_MAX) return -1;
    size_t nd = (size_t)nd64;
    if (start_id >= nd) return -1;
    uint8_t *mark = calloc(nd, 1);
    if (!mark) return -1;
    size_t cap = 64, sp = 0;
    uint32_t *stack = malloc(cap * sizeof *stack);
    if (!stack) { free(mark); return -1; }
    mark[start_id] = 1;
    stack[sp++] = start_id;
    while (sp > 0) {
        uint32_t cur = stack[--sp];
        if (cur >= nd) goto fail;
        uint32_t begin = adj->off[cur], end = adj->off[cur + 1];
        if (begin > end || end > nd) goto fail;
        for (uint32_t k = begin; k < end; k++) {
            uint32_t c = adj->child[k];
            if (c >= nd) goto fail;
            if (mark[c]) continue;
            mark[c] = 1;
            if (sp == cap) {
                if (cap > SIZE_MAX / 2 / sizeof *stack) goto fail;
                size_t ncap = cap * 2;
                uint32_t *ns = realloc(stack, ncap * sizeof *ns);
                if (!ns) goto fail;
                stack = ns;
                cap = ncap;
            }
            stack[sp++] = c;
        }
    }
    free(stack);
    *scope_out = mark;
    return 0;
fail:
    free(stack);
    free(mark);
    return -1;
}

/* ---------- query ---------- */

typedef struct {
    int count_only;
    int json;
    int first;
    int null_out;
    uint64_t count;
    uint64_t limit;
    int done;
    char *pathbuf;
    size_t pathcap;
    FILE *out;                /* output stream, NULL = stdout */
    const uint8_t *dir_scope; /* optional per-dir mask for indexed queries */
    uint32_t depth_base;      /* index depth of the scope root */
} Emit;

static FILE *emit_out(const Emit *e) {
    return (e && e->out) ? e->out : stdout;
}

static void print_json_string(FILE *out, const char *s);

static int emit_path(Emit *e, const char *path) {
    FILE *out = emit_out(e);
    if (e->json) {
        if (!e->first) fputc(',', out);
        e->first = 0;
        fputc('\n', out);
        print_json_string(out, path);
    } else if (e->null_out) {
        fputs(path, out);
        fputc('\0', out);
    } else {
        fputs(path, out);
        fputc('\n', out);
    }
    return 0;
}

/* Emit or count all occurrences of a matched unique name. */
static int emit_occurrences(AfIndex *ix, uint32_t nid, const char *name, size_t nlen,
                            const Matcher *m, Emit *e) {
    if (nid >= ix->h->name_count) return -1;
    if (!index_ensure_offsets(ix)) return -1;
    uint32_t start = ix->name_offsets[nid];
    uint32_t end = ix->name_offsets[nid + 1];
    if (start > end || end > ix->h->entry_count) return -1;
    int any_type = matcher_any_type(m);
    int need_path = m->path || m->has_path_excl || !e->count_only;

    /* Fast count path: no per-occurrence work when filters don't apply. */
    if (e->count_only && !m->path && !m->has_path_excl && !m->has_maxdepth &&
        !e->dir_scope) {
        if (any_type && e->limit == 0) {
            e->count += (uint64_t)(end - start);
            return 0;
        }
        if (!index_ensure_occ(ix)) return -1;
        for (uint32_t i = start; i < end; i++) {
            uint32_t packed = ix->occ[i];
            uint32_t dir_id = packed >> 4;
            if (dir_id >= ix->h->dir_count) return -1;
            if (e->dir_scope && !e->dir_scope[dir_id]) continue;
            if (any_type || matcher_type_ok(m, packed & 0x0Fu)) {
                e->count++;
                if (e->limit && e->count >= e->limit) { e->done = 1; break; }
            }
        }
        return 0;
    }

    if (m->has_maxdepth && !index_ensure_depths(ix)) return -1;
    if (!index_ensure_occ(ix)) return -1;
    for (uint32_t i = start; i < end; i++) {
        uint32_t packed = ix->occ[i];
        uint32_t dir_id = packed >> 4;
        if (dir_id >= ix->h->dir_count) return -1;
        if (e->dir_scope && !e->dir_scope[dir_id]) continue;
        if (!any_type && !matcher_type_ok(m, packed & 0x0Fu)) continue;
        if (m->has_maxdepth) {
            uint64_t ad = ix->dir_depths[dir_id];
            if (ad < e->depth_base) continue;
            if (ad - e->depth_base + 1 > m->maxdepth) continue;
        }
        if (need_path) {
            int plen = build_path_buf(ix, dir_id, name, nlen, &e->pathbuf, &e->pathcap);
            if (plen < 0) return -1;
            if (m->path && !matcher_matches(m, e->pathbuf, (size_t)plen)) continue;
            if (m->has_path_excl && matcher_excluded_path(m, e->pathbuf, (size_t)plen)) continue;
        }
        if (!e->count_only) emit_path(e, e->pathbuf);
        e->count++;
        if (e->limit && e->count >= e->limit) { e->done = 1; break; }
    }
    return 0;
}

/* Case-sensitive exact lookup using binary search over front-coded blocks. */
static int exact_find_name(AfIndex *ix, const char *pat, size_t plen, uint32_t *nid_out) {
    uint64_t blocks = ix->h->block_count;
    uint64_t low = 0, high = blocks;
    char first[AF_MAX_NAME + 1];
    size_t flen = 0;
    while (low < high) {
        uint64_t mid = low + (high - low) / 2;
        if (block_first_name(ix, mid, first, &flen) != 0) return -1;
        if (name_compare(first, flen, pat, plen) <= 0) low = mid + 1;
        else high = mid;
    }
    if (low == 0) return 0; /* query sorts before everything */
    uint64_t block = low - 1;
    BlockDec d;
    if (!dec_init(ix, block, &d)) return -1;
    char name[AF_MAX_NAME + 1];
    size_t nlen = 0;
    uint64_t base = block * AF_BLOCK_SIZE;
    uint32_t idx = 0;
    int result = 0;
    for (;;) {
        int r = dec_next(&d, name, &nlen);
        if (r == 0) break;
        if (r < 0) { result = -1; break; }
        int cmp = name_compare(name, nlen, pat, plen);
        if (cmp == 0) {
            *nid_out = (uint32_t)(base + idx);
            result = 1;
            break;
        }
        if (cmp > 0) break;
        idx++;
    }
    dec_free(&d);
    return result;
}

typedef struct {
    const char *root;
    const Matcher *m;
    Emit *e;
} WalkCtx;

static int query_open_index(AfIndex *ix, const Matcher *m, Emit *e) {
    FILE *out = emit_out(e);
    int rc = 0;

    if (e->json && !e->count_only) fputc('[', out);
    e->first = 1;
    e->count = 0;
    e->done = 0;

    if (m->exact && !m->icase && !m->wildcard && !m->path && !m->regex) {
        uint32_t nid = 0;
        int r = exact_find_name(ix, m->pat, m->len, &nid);
        if (r < 0) {
            fprintf(stderr, "atfind: corrupt index dictionary\n");
            rc = 1;
        } else if (r == 1) {
            char nb[AF_MAX_NAME + 1];
            size_t nl = 0;
            if (!index_get_name(ix, nid, nb, &nl) ||
                emit_occurrences(ix, nid, nb, nl, m, e) != 0) {
                fprintf(stderr, "atfind: corrupt index occurrence table\n");
                rc = 1;
            }
        }
    } else {
        char name[AF_MAX_NAME + 1];
        BlockDec d;
        for (uint64_t b = 0; b < ix->h->block_count && rc == 0 && !e->done; b++) {
            if (!dec_init(ix, b, &d)) { rc = 1; break; }
            uint64_t base = b * AF_BLOCK_SIZE;
            uint32_t idx = 0;
            for (;;) {
                size_t nlen = 0;
                int r = dec_next(&d, name, &nlen);
                if (r == 0) break;
                if (r < 0) { rc = 1; break; }
                if (!matcher_excluded_name(m, name, nlen) &&
                    (m->path || matcher_matches(m, name, nlen))) {
                    uint32_t nid = (uint32_t)(base + idx);
                    if (emit_occurrences(ix, nid, name, nlen, m, e) != 0) { rc = 1; break; }
                    if (e->done) break;
                }
                idx++;
            }
            dec_free(&d);
        }
        if (rc != 0) fprintf(stderr, "atfind: corrupt index data\n");
    }

    if (rc == 0) {
        if (e->count_only) fprintf(out, "%" PRIu64 "\n", e->count);
        if (e->json && !e->count_only) {
            if (!e->first) fputc('\n', out);
            fputs("]\n", out);
        }
    }
    return rc;
}

static int join_path(const char *a, const char *b, char **out);

/* ---------- metadata filters, ignore rules, symlink-loop guard ---------- */

static int parse_size_filter(const char *spec, int *op, uint64_t *val) {
    if (!spec || !*spec) return 0;
    const char *p = spec;
    int o = 0;
    if (*p == '+') { o = 1; p++; }
    else if (*p == '-') { o = -1; p++; }
    if (*p < '0' || *p > '9') return 0;
    errno = 0;
    char *end = NULL;
    unsigned long long n = strtoull(p, &end, 10);
    if (errno != 0 || end == p) return 0;
    uint64_t mult = 1;
    if (*end) {
        if (end[1]) return 0;
        switch (*end) {
            case 'c': case 'b': mult = 1; break;
            case 'k': case 'K': mult = 1024ULL; break;
            case 'm': case 'M': mult = 1024ULL * 1024ULL; break;
            case 'g': case 'G': mult = 1024ULL * 1024ULL * 1024ULL; break;
            case 't': case 'T': mult = 1024ULL * 1024ULL * 1024ULL * 1024ULL; break;
            default: return 0;
        }
    }
    if ((uint64_t)n > UINT64_MAX / mult) return 0;
    *op = o;
    *val = (uint64_t)n * mult;
    return 1;
}

static int parse_mtime_filter(const char *spec, int *op, int64_t *secs) {
    if (!spec || !*spec) return 0;
    const char *p = spec;
    int o = 1; /* bare N means older than N units */
    if (*p == '+') { o = 1; p++; }
    else if (*p == '-') { o = -1; p++; }
    if (*p < '0' || *p > '9') return 0;
    errno = 0;
    char *end = NULL;
    unsigned long long n = strtoull(p, &end, 10);
    if (errno != 0 || end == p) return 0;
    uint64_t mult = 86400ULL; /* bare number = days, find-like */
    if (*end) {
        if (end[1]) return 0;
        switch (*end) {
            case 's': mult = 1; break;
            case 'm': mult = 60; break;
            case 'h': mult = 3600; break;
            case 'd': mult = 86400; break;
            case 'w': mult = 604800; break;
            default: return 0;
        }
    }
    if (n > (unsigned long long)(INT64_MAX / (int64_t)mult)) return 0;
    *op = o;
    *secs = (int64_t)n * (int64_t)mult;
    return 1;
}

static int parse_perm_filter(const char *spec, int *op, uint32_t *mode) {
    if (!spec || !*spec) return 0;
    const char *p = spec;
    int o = 0;
    if (*p == '-') { o = 1; p++; }
    else if (*p == '/') { o = 2; p++; }
    if (!*p) return 0;
    uint32_t v = 0;
    for (; *p; p++) {
        if (*p < '0' || *p > '7') return 0;
        v = (v << 3) | (uint32_t)(*p - '0');
        if (v > 07777u) return 0;
    }
    *op = o;
    *mode = v;
    return 1;
}

static int matcher_has_meta(const Matcher *m) {
    return m->has_size || m->has_mtime || m->has_perm;
}

static int matcher_meta_ok(const Matcher *m, const struct stat *st, time_t now) {
    if (m->has_size) {
        int64_t sz = (int64_t)st->st_size;
        if (sz < 0) return 0;
        uint64_t usz = (uint64_t)sz;
        if (m->size_op > 0) { if (usz <= m->size_val) return 0; }
        else if (m->size_op < 0) { if (usz >= m->size_val) return 0; }
        else if (usz != m->size_val) return 0;
    }
    if (m->has_mtime) {
        int64_t age = (int64_t)now - (int64_t)st->st_mtime;
        if (m->mtime_op > 0) { if (!(age > m->mtime_age)) return 0; }
        else { if (!(age < m->mtime_age)) return 0; }
    }
    if (m->has_perm) {
        uint32_t p = (uint32_t)(st->st_mode & 07777);
        if (m->perm_op == 0) { if (p != m->perm_mode) return 0; }
        else if (m->perm_op == 1) { if ((p & m->perm_mode) != m->perm_mode) return 0; }
        else { if ((p & m->perm_mode) == 0) return 0; }
    }
    return 1;
}

static unsigned char dtype_from_mode(mode_t mode) {
    if (S_ISDIR(mode)) return DT_DIR;
    if (S_ISLNK(mode)) return DT_LNK;
    if (S_ISREG(mode)) return DT_REG;
    if (S_ISFIFO(mode)) return DT_FIFO;
    if (S_ISSOCK(mode)) return DT_SOCK;
    if (S_ISCHR(mode)) return DT_CHR;
    if (S_ISBLK(mode)) return DT_BLK;
    return DT_UNKNOWN;
}

/* Ignore rules (opt-in with --ignore): .gitignore/.ignore/.fdignore per dir. */
typedef struct {
    char *pat;
    uint32_t len;
    uint8_t negate, dir_only, anchored;
} IgnoreRule;

typedef struct IgnoreFrame {
    struct IgnoreFrame *parent;
    char *base;
    size_t baselen;
    IgnoreRule *rules;
    size_t nrules, cap_rules;
} IgnoreFrame;

typedef struct {
    IgnoreFrame **frames;
    size_t nframes, cap;
} IgnoreArena;

static void ignore_rule_free(IgnoreFrame *f) {
    if (!f) return;
    for (size_t i = 0; i < f->nrules; i++) free(f->rules[i].pat);
    free(f->rules);
    free(f->base);
    free(f);
}

static void ignore_arena_free(IgnoreArena *ia) {
    if (!ia) return;
    for (size_t i = 0; i < ia->nframes; i++) ignore_rule_free(ia->frames[i]);
    free(ia->frames);
    ia->frames = NULL;
    ia->nframes = ia->cap = 0;
}

static int ignore_arena_add(IgnoreArena *ia, IgnoreFrame *f) {
    if (ia->nframes == ia->cap) {
        size_t ncap = ia->cap ? ia->cap * 2 : 8;
        IgnoreFrame **nf = realloc(ia->frames, ncap * sizeof(*nf));
        if (!nf) return 0;
        ia->frames = nf;
        ia->cap = ncap;
    }
    ia->frames[ia->nframes++] = f;
    return 1;
}

static int ignore_rule_add(IgnoreFrame *f, const char *pat, size_t len,
                           int negate, int dir_only, int anchored) {
    if (len == 0 || len > 4096) return 1;
    if (f->nrules >= 4096) return 1; /* safety cap per directory */
    if (f->nrules == f->cap_rules) {
        size_t ncap = f->cap_rules ? f->cap_rules * 2 : 8;
        IgnoreRule *nr = realloc(f->rules, ncap * sizeof(*nr));
        if (!nr) return 0;
        f->rules = nr;
        f->cap_rules = ncap;
    }
    char *cp = malloc(len + 1);
    if (!cp) return 0;
    memcpy(cp, pat, len);
    cp[len] = 0;
    IgnoreRule *r = &f->rules[f->nrules++];
    r->pat = cp;
    r->len = (uint32_t)len;
    r->negate = (uint8_t)(negate != 0);
    r->dir_only = (uint8_t)(dir_only != 0);
    r->anchored = (uint8_t)(anchored != 0);
    return 1;
}

static int ignore_read_file(IgnoreFrame *f, const char *dir, const char *fname,
                            size_t *budget) {
    if (*budget == 0) return 1;
    char *path = NULL;
    if (!join_path(dir, fname, &path)) return 1;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    free(path);
    if (fd < 0) return 1;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) { close(fd); return 1; }
    size_t cap = *budget;
    if (st.st_size > 0 && (uint64_t)st.st_size < cap) cap = (size_t)st.st_size;
    char *data = malloc(cap + 1);
    if (!data) { close(fd); return 1; }
    size_t len = 0;
    while (len < cap) {
        ssize_t r = read(fd, data + len, cap - len);
        if (r < 0) { if (errno == EINTR) continue; break; }
        if (r == 0) break;
        len += (size_t)r;
    }
    close(fd);
    data[len] = 0;
    *budget -= len;
    size_t pos = 0;
    while (pos < len) {
        size_t end = pos;
        while (end < len && data[end] != '\n') end++;
        size_t ll = end - pos;
        char *line = data + pos;
        if (ll && line[ll - 1] == '\r') ll--;
        while (ll && (line[ll - 1] == ' ' || line[ll - 1] == '\t')) ll--;
        if (ll && line[0] != '#') {
            int neg = 0, dironly = 0, anchored = 0;
            if (line[0] == '!') { neg = 1; line++; ll--; }
            else if (ll >= 2 && line[0] == '\\' &&
                     (line[1] == '!' || line[1] == '#' || line[1] == ' ')) {
                line++; ll--;
            }
            while (ll && line[ll - 1] == ' ' && ll >= 2 && line[ll - 2] != '\\') ll--;
            if (ll && line[ll - 1] == '/') { dironly = 1; ll--; }
            if (ll && line[0] == '/') { anchored = 1; line++; ll--; }
            else if (memchr(line, '/', ll)) anchored = 1;
            if (ll > 0 && !ignore_rule_add(f, line, ll, neg, dironly, anchored)) {
                free(data);
                return 0;
            }
        }
        pos = end + 1;
    }
    free(data);
    return 1;
}

static IgnoreFrame *ignore_load_dir(IgnoreArena *ia, IgnoreFrame *parent,
                                    const char *dir) {
    if (!ia) return parent;
    char *base = strdup(dir);
    if (!base) return parent;
    IgnoreFrame *f = calloc(1, sizeof *f);
    if (!f) { free(base); return parent; }
    f->parent = parent;
    f->base = base;
    f->baselen = strlen(base);
    size_t budget = 64 * 1024;
    if (!ignore_read_file(f, dir, ".gitignore", &budget) ||
        !ignore_read_file(f, dir, ".ignore", &budget) ||
        !ignore_read_file(f, dir, ".fdignore", &budget)) {
        ignore_rule_free(f);
        return parent;
    }
    if (f->nrules == 0) {
        ignore_rule_free(f);
        return parent;
    }
    if (!ignore_arena_add(ia, f)) {
        ignore_rule_free(f);
        return parent;
    }
    return f;
}

typedef struct {
    const char *p;
    size_t l;
} IgnSeg;

static int git_path_match(const char *pat, size_t pl, const char *path, size_t sl) {
    IgnSeg ps[256];
    size_t pn = 0;
    size_t i = 0;
    while (i < pl) {
        while (i < pl && pat[i] == '/') i++;
        size_t st = i;
        while (i < pl && pat[i] != '/') i++;
        if (i > st) {
            if (pn >= 256) return 0;
            ps[pn].p = pat + st;
            ps[pn].l = i - st;
            pn++;
        }
    }
    const char *sp[512];
    size_t slens[512];
    size_t sn = 0;
    i = 0;
    while (i < sl) {
        while (i < sl && path[i] == '/') i++;
        size_t st = i;
        while (i < sl && path[i] != '/') i++;
        if (i > st) {
            if (sn >= 512) return 0;
            sp[sn] = path + st;
            slens[sn] = i - st;
            sn++;
        }
    }
    uint8_t prev[513], cur[513];
    for (size_t j = 0; j <= sn; j++) prev[j] = (uint8_t)(j == 0);
    for (size_t k = 0; k < pn; k++) {
        int globstar = (ps[k].l == 2 && ps[k].p[0] == '*' && ps[k].p[1] == '*');
        if (globstar) {
            cur[0] = prev[0];
            for (size_t j = 1; j <= sn; j++)
                cur[j] = (uint8_t)(prev[j] || cur[j - 1]);
        } else {
            cur[0] = 0;
            for (size_t j = 1; j <= sn; j++) {
                int m = prev[j - 1] &&
                        glob_match(ps[k].p, ps[k].l, sp[j - 1], slens[j - 1], 0);
                cur[j] = (uint8_t)(m != 0);
            }
        }
        memcpy(prev, cur, sn + 1);
    }
    return prev[sn] != 0;
}

static int ignore_is_ignored(IgnoreFrame *frame, const char *fullpath,
                             const char *name, size_t nlen, int is_dir) {
    if (!frame) return 0;
    size_t nf = 0;
    for (IgnoreFrame *f = frame; f; f = f->parent) nf++;
    if (nf == 0 || nf > 4096) return 0;
    IgnoreFrame **fs = malloc(nf * sizeof *fs);
    if (!fs) return 0;
    size_t k = 0;
    for (IgnoreFrame *f = frame; f && k < nf; f = f->parent) fs[k++] = f;
    int ignored = 0;
    size_t flen = strlen(fullpath);
    for (size_t idx = nf; idx > 0; idx--) {
        IgnoreFrame *f = fs[idx - 1];
        size_t bl = f->baselen;
        if (bl > flen) continue;
        if (memcmp(fullpath, f->base, bl) != 0) continue;
        if (bl != 1 || f->base[0] != '/') {
            if (bl < flen && fullpath[bl] != '/') continue;
            if (bl == flen) continue;
        }
        const char *rel = fullpath + bl;
        if (*rel == '/') rel++;
        size_t rlen = strlen(rel);
        for (size_t ri = 0; ri < f->nrules; ri++) {
            const IgnoreRule *r = &f->rules[ri];
            if (r->dir_only && !is_dir) continue;
            int m;
            if (r->anchored) m = git_path_match(r->pat, r->len, rel, rlen);
            else m = glob_match(r->pat, r->len, name, nlen, 0);
            if (m) ignored = !r->negate;
        }
    }
    free(fs);
    return ignored;
}

/* Ancestor chain (dev, ino) used with --follow to detect symlink loops. */
typedef struct DirChain {
    struct DirChain *parent;
    uint64_t dev, ino;
} DirChain;

typedef struct {
    DirChain **nodes;
    size_t n, cap;
} ChainArena;

static void chain_arena_free(ChainArena *ca) {
    if (!ca) return;
    for (size_t i = 0; i < ca->n; i++) free(ca->nodes[i]);
    free(ca->nodes);
    ca->nodes = NULL;
    ca->n = ca->cap = 0;
}

static DirChain *chain_push(ChainArena *ca, DirChain *parent,
                            uint64_t dev, uint64_t ino) {
    if (ca->n >= 1000000) return NULL; /* safety cap on followed directories */
    if (ca->n == ca->cap) {
        size_t ncap = ca->cap ? ca->cap * 2 : 64;
        DirChain **nn = realloc(ca->nodes, ncap * sizeof(*nn));
        if (!nn) return NULL;
        ca->nodes = nn;
        ca->cap = ncap;
    }
    DirChain *c = malloc(sizeof *c);
    if (!c) return NULL;
    c->parent = parent;
    c->dev = dev;
    c->ino = ino;
    ca->nodes[ca->n++] = c;
    return c;
}

static int chain_contains(const DirChain *c, uint64_t dev, uint64_t ino) {
    for (; c; c = c->parent)
        if (c->dev == dev && c->ino == ino) return 1;
    return 0;
}

struct af_dirent64 {
    uint64_t d_ino;
    int64_t d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[];
};

typedef struct {
    char *path;
    uint32_t depth;
    IgnoreFrame *ignore;
    DirChain *chain;
} WalkTask;

static int join_path(const char *a, const char *b, char **out) {
    size_t al = strlen(a), bl = strlen(b);
    int slash = !(al == 1 && a[0] == '/');
    if (al > SIZE_MAX - bl - 2) return 0;
    size_t need = al + (slash ? 1 : 0) + bl + 1;
    char *p = malloc(need);
    if (!p) return 0;
    memcpy(p, a, al);
    size_t pos = al;
    if (slash) p[pos++] = '/';
    memcpy(p + pos, b, bl + 1);
    *out = p;
    return 1;
}

static int join_path_len(const char *a, const char *b, size_t blen, char **out) {
    size_t al = strlen(a);
    int slash = !(al == 1 && a[0] == '/');
    size_t need = al + (slash ? 1 : 0) + blen + 1;
    if (need <= al || need > SIZE_MAX - 1) return 0;
    char *p = malloc(need);
    if (!p) return 0;
    memcpy(p, a, al);
    size_t pos = al;
    if (slash) p[pos++] = '/';
    memcpy(p + pos, b, blen);
    p[pos + blen] = 0;
    *out = p;
    return 1;
}

static int direct_walk(const char *root, const Matcher *m, Emit *e) {
    struct stat rst;
    if (stat(root, &rst) != 0 || !S_ISDIR(rst.st_mode)) {
        fprintf(stderr, "atfind: cannot read directory '%s'\n", root);
        return 1;
    }
    dev_t root_dev = rst.st_dev;
    char *resolved = realpath(root, NULL);
    char *root_copy = resolved ? resolved : strdup(root);
    if (!root_copy) return 1;
    IgnoreArena ig_arena;
    memset(&ig_arena, 0, sizeof ig_arena);
    ChainArena chains;
    memset(&chains, 0, sizeof chains);
    DirChain *root_chain = NULL;
    if (g_follow_links) {
        root_chain = chain_push(&chains, NULL, (uint64_t)rst.st_dev, (uint64_t)rst.st_ino);
        if (!root_chain) { free(root_copy); chain_arena_free(&chains); return 1; }
    }
    WalkTask *stack = xrealloc(NULL, sizeof *stack);
    if (!stack) { free(root_copy); chain_arena_free(&chains); return 1; }
    size_t nstack = 1, cap = 1;
    stack[0].path = root_copy;
    stack[0].depth = 0;
    stack[0].ignore = NULL;
    stack[0].chain = root_chain;
    char *buf = malloc(65536);
    if (!buf) {
        free(root_copy); free(stack); chain_arena_free(&chains);
        return 1;
    }
    FILE *out = emit_out(e);
    int rc = 0;
    e->first = 1;
    e->count = 0;
    e->done = 0;
    if (e->json && !e->count_only) fputc('[', out);
    time_t now = time(NULL);

    while (nstack > 0 && rc == 0 && !e->done) {
        WalkTask task = stack[--nstack];
        IgnoreFrame *frame = task.ignore;
        if (g_ignore_files)
            frame = ignore_load_dir(&ig_arena, task.ignore, task.path);
        int fd = open(task.path, O_RDONLY | O_DIRECTORY |
                      (g_follow_links ? 0 : O_NOFOLLOW) | O_CLOEXEC);
        if (fd < 0) { free(task.path); continue; }
        struct stat dst;
        if (fstat(fd, &dst) != 0 || dst.st_dev != root_dev) {
            close(fd); free(task.path); continue;
        }
        for (;;) {
            long n = syscall(SYS_getdents64, fd, buf, 65536);
            if (n < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (n == 0) break;
            long pos = 0;
            while (pos < n) {
                if ((size_t)(n - pos) < offsetof(struct af_dirent64, d_name)) break;
                struct af_dirent64 *de = (struct af_dirent64 *)(buf + pos);
                if (de->d_reclen < offsetof(struct af_dirent64, d_name) + 1 ||
                    de->d_reclen > (unsigned long)(n - pos)) break;
                size_t maxn = de->d_reclen - offsetof(struct af_dirent64, d_name);
                size_t nlen = strnlen(de->d_name, maxn);
                if (nlen < maxn && nlen > 0 && !(nlen == 1 && de->d_name[0] == '.') &&
                    !(nlen == 2 && de->d_name[0] == '.' && de->d_name[1] == '.')) {
                    unsigned char type = de->d_type;
                    struct stat est;
                    int have_stat = 0;
                    int need_stat = matcher_has_meta(m) || type == DT_UNKNOWN ||
                                    (g_follow_links &&
                                     (type == DT_DIR || type == DT_LNK));
                    if (need_stat) {
                        int stflags = g_follow_links ? 0 : AT_SYMLINK_NOFOLLOW;
                        if (fstatat(fd, de->d_name, &est, stflags) == 0) {
                            have_stat = 1;
                            if (type == DT_UNKNOWN || g_follow_links)
                                type = dtype_from_mode(est.st_mode);
                        } else if (g_follow_links &&
                                   fstatat(fd, de->d_name, &est, AT_SYMLINK_NOFOLLOW) == 0) {
                            have_stat = 1;
                            type = dtype_from_mode(est.st_mode);
                        }
                        if (type == DT_UNKNOWN) type = DT_REG;
                    }
                    uint32_t entry_depth = task.depth + 1;
                    int depth_ok = !m->has_maxdepth || entry_depth <= m->maxdepth;
                    int need_full = m->path || m->has_path_excl ||
                                    !e->count_only || g_ignore_files;
                    char *full = NULL;
                    if (need_full) {
                        if (!join_path(task.path, de->d_name, &full)) {
                            rc = 1;
                            pos = n;
                            break;
                        }
                    }
                    int hidden_skip = g_ignore_files && !g_include_hidden &&
                                      de->d_name[0] == '.';
                    int ig_skip = 0;
                    if (!hidden_skip && frame && full &&
                        ignore_is_ignored(frame, full, de->d_name, nlen,
                                          type == DT_DIR))
                        ig_skip = 1;
                    if (!hidden_skip && !ig_skip && depth_ok &&
                        matcher_type_ok(m, type)) {
                        int meta_ok = 1;
                        if (matcher_has_meta(m)) {
                            meta_ok = have_stat && matcher_meta_ok(m, &est, now);
                        }
                        if (meta_ok && !matcher_excluded_name(m, de->d_name, nlen)) {
                            const char *subject = de->d_name;
                            size_t slen = nlen;
                            if (m->path && full) {
                                subject = full;
                                slen = strlen(full);
                            }
                            if (matcher_matches(m, subject, slen)) {
                                int ok = 1;
                                if (m->has_path_excl && full &&
                                    matcher_excluded_path(m, full, strlen(full)))
                                    ok = 0;
                                if (ok) {
                                    e->count++;
                                    if (!e->count_only) emit_path(e, full);
                                    if (e->limit && e->count >= e->limit) e->done = 1;
                                }
                            }
                        }
                    }
                    if (!e->done && !hidden_skip && !ig_skip && type == DT_DIR &&
                        entry_depth < AF_MAX_DEPTH &&
                        !(m->has_maxdepth && entry_depth >= m->maxdepth)) {
                        int do_push = 1;
                        DirChain *child_chain = task.chain;
                        if (g_follow_links) {
                            if (!have_stat &&
                                fstatat(fd, de->d_name, &est, 0) == 0)
                                have_stat = 1;
                            if (!have_stat) {
                                do_push = 0;
                            } else if (chain_contains(task.chain, (uint64_t)est.st_dev,
                                                      (uint64_t)est.st_ino)) {
                                do_push = 0;
                            } else {
                                child_chain = chain_push(&chains, task.chain,
                                                         (uint64_t)est.st_dev,
                                                         (uint64_t)est.st_ino);
                                if (!child_chain) rc = 1;
                            }
                        }
                        if (rc == 0 && do_push) {
                            char *child = full;
                            full = NULL;
                            if (!child) {
                                if (!join_path(task.path, de->d_name, &child))
                                    rc = 1;
                            }
                            if (child && strlen(child) > AF_MAX_PATH) {
                                free(child);
                                child = NULL;
                            }
                            if (rc == 0 && child) {
                                if (nstack == cap) {
                                    size_t ncap = cap ? cap * 2 : 16;
                                    WalkTask *ns = xrealloc(stack, ncap * sizeof *stack);
                                    if (!ns) { free(child); rc = 1; }
                                    else { stack = ns; cap = ncap; }
                                }
                                if (rc == 0) {
                                    stack[nstack].path = child;
                                    stack[nstack].depth = entry_depth;
                                    stack[nstack].ignore = frame;
                                    stack[nstack].chain = child_chain;
                                    nstack++;
                                }
                            } else if (child) {
                                free(child);
                            }
                        }
                    }
                    free(full);
                    if (rc || e->done) break;
                }
                pos += de->d_reclen;
            }
            if (rc || e->done) break;
        }
        close(fd);
        free(task.path);
    }
    while (nstack > 0) free(stack[--nstack].path);
    free(stack);
    free(buf);
    ignore_arena_free(&ig_arena);
    chain_arena_free(&chains);
    if (rc == 0) {
        if (e->json && !e->count_only) {
            if (!e->first) fputc('\n', out);
            fputs("]\n", out);
        }
        if (e->count_only) fprintf(out, "%" PRIu64 "\n", e->count);
    }
    return rc;
}

/* ---------- index build ---------- */

typedef struct {
    uint8_t *data;
    size_t len, cap;
} ByteBuf;

static int bb_append(ByteBuf *b, const void *src, size_t n, uint32_t *off_out) {
    if (off_out) {
        if (b->len > UINT32_MAX) return 0;
        *off_out = (uint32_t)b->len;
    }
    if (n > SIZE_MAX - b->len) return 0;
    size_t need = b->len + n;
    if (need > UINT32_MAX) return 0;
    if (need > b->cap) {
        size_t ncap = b->cap ? b->cap : 4096;
        while (ncap < need) {
            if (ncap > SIZE_MAX / 2) { ncap = need; break; }
            ncap *= 2;
        }
        uint8_t *nd = xrealloc(b->data, ncap);
        if (!nd) return 0;
        b->data = nd; b->cap = ncap;
    }
    memcpy(b->data + b->len, src, n);
    b->len += n;
    return 1;
}

static int bb_append_name(ByteBuf *b, const char *s, size_t n, uint32_t *off_out) {
    if (!bb_append(b, s, n, off_out)) return 0;
    char nul = 0;
    return bb_append(b, &nul, 1, NULL);
}

static int bb_append_byte(ByteBuf *b, uint8_t v) {
    return bb_append(b, &v, 1, NULL);
}

static int bb_append_varint(ByteBuf *b, uint32_t v) {
    while (v >= 128) {
        if (!bb_append_byte(b, (uint8_t)((v & 127u) | 128u))) return 0;
        v >>= 7;
    }
    return bb_append_byte(b, (uint8_t)v);
}

static int zstd_compress_to(const void *src, size_t slen, ByteBuf *out) {
#ifdef HAVE_ZSTD
    size_t bound = ZSTD_compressBound(slen);
    uint8_t *tmp = malloc(bound ? bound : 1);
    if (!tmp) return 0;
    size_t c = ZSTD_compress(tmp, bound, src, slen, AF_ZSTD_LEVEL);
    int ok = !ZSTD_isError(c) && bb_append(out, tmp, c, NULL);
    free(tmp);
    return ok;
#else
    (void)src; (void)slen; (void)out;
    return 0;
#endif
}

static int write_all(int fd, const void *buf, size_t n);
static int open_tmp_file(const char *base, char **out_path);
static void fsync_parent_dir(const char *path);

static char *meta_path_for(const char *index_path) {
    size_t n = strlen(index_path);
    char *p = malloc(n + 6);
    if (!p) return NULL;
    memcpy(p, index_path, n);
    memcpy(p + n, ".meta", 6);
    return p;
}

static void meta_from_stat(AfDirMeta *m, const struct stat *st) {
    m->dev = (uint64_t)st->st_dev;
    m->mtime_sec = (int64_t)st->st_mtim.tv_sec;
    m->mtime_nsec = (uint32_t)st->st_mtim.tv_nsec;
    m->ctime_sec = (int64_t)st->st_ctim.tv_sec;
    m->ctime_nsec = (uint32_t)st->st_ctim.tv_nsec;
}

static int meta_is_valid(const AfDirMeta *m) {
    return m->mtime_sec != AF_META_INVALID_SEC &&
           m->mtime_sec != AF_META_IGNORED_SEC;
}

static int meta_is_ignored(const AfDirMeta *m) {
    return m->mtime_sec == AF_META_IGNORED_SEC;
}

static int meta_matches_stat(const AfDirMeta *m, const struct stat *st) {
    if (!meta_is_valid(m)) return 0;
    return m->dev == (uint64_t)st->st_dev &&
           m->mtime_sec == (int64_t)st->st_mtim.tv_sec &&
           m->mtime_nsec == (uint32_t)st->st_mtim.tv_nsec &&
           m->ctime_sec == (int64_t)st->st_ctim.tv_sec &&
           m->ctime_nsec == (uint32_t)st->st_ctim.tv_nsec;
}

/* Load and validate the refresh sidecar against the open index. */
static AfDirMeta *meta_load(const char *index_path, AfIndex *ix) {
    if (!index_path || !ix) return NULL;
    char *mp = meta_path_for(index_path);
    if (!mp) return NULL;
    int fd = open(mp, O_RDONLY | O_CLOEXEC);
    free(mp);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size < (off_t)sizeof(AfMetaHeader)) {
        close(fd);
        return NULL;
    }
    AfMetaHeader mh;
    ssize_t got = pread(fd, &mh, sizeof mh, 0);
    if (got != (ssize_t)sizeof mh || memcmp(mh.magic, AF_META_MAGIC, 8) != 0 ||
        mh.version != AF_META_VERSION ||
        (mh.flags & ~(AF_META_F_ZSTD | AF_META_F_IGNORE)) != 0) {
        close(fd);
        return NULL;
    }
    struct stat ist;
    if (fstat(ix->fd, &ist) != 0) { close(fd); return NULL; }
    uint64_t root_hash = name_hash(ix->root, ix->h->root_len);
    if (mh.dir_count != ix->h->dir_count ||
        mh.generation != ix->h->generation ||
        mh.index_size != ix->size ||
        mh.entry_count != ix->h->entry_count ||
        mh.name_count != ix->h->name_count ||
        mh.index_mtime_sec != (int64_t)ist.st_mtim.tv_sec ||
        mh.index_mtime_nsec != (uint32_t)ist.st_mtim.tv_nsec ||
        mh.root_len != ix->h->root_len || mh.root_hash != root_hash) {
        close(fd);
        return NULL;
    }
    if (mh.dir_count == 0 || mh.dir_count > SIZE_MAX / sizeof(AfDirMeta)) {
        close(fd);
        return NULL;
    }
    size_t rawlen = (size_t)mh.dir_count * sizeof(AfDirMeta);
    uint64_t fsz = (uint64_t)st.st_size;
    if (fsz < sizeof(AfMetaHeader)) { close(fd); return NULL; }
    uint64_t plen64 = fsz - sizeof(AfMetaHeader);
    if (plen64 > SIZE_MAX) { close(fd); return NULL; }
    size_t plen = (size_t)plen64;
    uint8_t *payload = NULL;
    if (!(mh.flags & AF_META_F_ZSTD)) {
        if (plen != rawlen) { close(fd); return NULL; }
        payload = malloc(rawlen);
        if (!payload) { close(fd); return NULL; }
    } else {
#ifdef HAVE_ZSTD
        if (plen == 0 || plen > rawlen + (1u << 20)) { close(fd); return NULL; }
        uint8_t *cbuf = malloc(plen);
        if (!cbuf) { close(fd); return NULL; }
        size_t off = 0;
        while (off < plen) {
            ssize_t r = pread(fd, cbuf + off, plen - off, (off_t)(sizeof(AfMetaHeader) + off));
            if (r <= 0) { if (r < 0 && errno == EINTR) continue; free(cbuf); close(fd); return NULL; }
            off += (size_t)r;
        }
        if (af_checksum64(cbuf, plen) != mh.payload_chk) {
            free(cbuf); close(fd); return NULL;
        }
        size_t ext = ZSTD_findFrameCompressedSize(cbuf, plen);
        unsigned long long cs = ZSTD_getFrameContentSize(cbuf, plen);
        if (ZSTD_isError(ext) || ext != plen || cs != rawlen) {
            free(cbuf); close(fd); return NULL;
        }
        payload = malloc(rawlen);
        if (!payload) { free(cbuf); close(fd); return NULL; }
        size_t dr = ZSTD_decompress(payload, rawlen, cbuf, plen);
        free(cbuf);
        if (ZSTD_isError(dr) || dr != rawlen) { free(payload); close(fd); return NULL; }
#else
        close(fd);
        return NULL;
#endif
    }
    if (!(mh.flags & AF_META_F_ZSTD)) {
        size_t off = 0;
        while (off < rawlen) {
            ssize_t r = pread(fd, payload + off, rawlen - off, (off_t)(sizeof(AfMetaHeader) + off));
            if (r <= 0) { if (r < 0 && errno == EINTR) continue; free(payload); close(fd); return NULL; }
            off += (size_t)r;
        }
        if (af_checksum64(payload, rawlen) != mh.payload_chk) {
            free(payload); close(fd); return NULL;
        }
    }
    close(fd);
    return (AfDirMeta *)payload;
}

/* Write the refresh sidecar for a newly installed index. */
static int meta_write(const char *index_path, const AfHeader *ih,
                      const char *root, size_t rl,
                      const AfDirMeta *metas, uint64_t ndirs) {
    if (!index_path || !ih || !root || !metas || ndirs == 0 ||
        ndirs > SIZE_MAX / sizeof(AfDirMeta)) return 0;
    struct stat ist;
    if (stat(index_path, &ist) != 0) return 0;
    char *mp = meta_path_for(index_path);
    if (!mp) return 0;
    char *tmp = NULL;
    size_t rawlen = (size_t)ndirs * sizeof(AfDirMeta);
    AfMetaHeader mh;
    memset(&mh, 0, sizeof mh);
    memcpy(mh.magic, AF_META_MAGIC, 8);
    mh.version = AF_META_VERSION;
    mh.dir_count = ndirs;
    mh.generation = ih->generation;
    mh.index_size = ih->total_size;
    mh.entry_count = ih->entry_count;
    mh.name_count = ih->name_count;
    mh.index_mtime_sec = (int64_t)ist.st_mtim.tv_sec;
    mh.index_mtime_nsec = (uint32_t)ist.st_mtim.tv_nsec;
    mh.root_len = (uint32_t)rl;
    mh.root_hash = name_hash(root, rl);
    uint8_t *payload = NULL;
    size_t plen = rawlen;
    if ((uint32_t)ih->reserved & AF_F_IGNORE) mh.flags |= AF_META_F_IGNORE;
#ifdef HAVE_ZSTD
    ByteBuf cb;
    memset(&cb, 0, sizeof cb);
    if (zstd_compress_to(metas, rawlen, &cb) && cb.data && cb.len > 0 && cb.len < rawlen) {
        payload = cb.data;
        plen = cb.len;
        mh.flags |= AF_META_F_ZSTD;
    } else {
        free(cb.data);
    }
#endif
    if (!payload) { payload = (uint8_t *)metas; plen = rawlen; mh.flags &= ~AF_META_F_ZSTD; }
    mh.payload_chk = af_checksum64(payload, plen);
    int fd = open_tmp_file(mp, &tmp);
    int ok = 0;
    if (fd >= 0) {
        ok = write_all(fd, &mh, sizeof mh) && write_all(fd, payload, plen);
        if (ok && fsync(fd) != 0) ok = 0;
        if (close(fd) != 0) ok = 0;
        if (ok && rename(tmp, mp) != 0) ok = 0;
        if (!ok) unlink(tmp);
        if (ok) fsync_parent_dir(mp);
    }
    if (mh.flags & AF_META_F_ZSTD) free(payload);
    free(tmp);
    free(mp);
    return ok;
}

typedef struct {
    uint32_t off;
    uint32_t len;
} NameRef;

typedef struct {
    uint32_t packed;   /* (dir_id << 4) | type; dir_id < 2^28 */
    uint32_t name_id;
} BOcc;

typedef struct {
    ByteBuf name_pool;
    NameRef *names;
    size_t nnames, cap_names;
    uint32_t *map;        /* open-addressing: id + 1, 0 = empty */
    size_t map_cap;
    BOcc *occs;
    size_t noccs, cap_occs;
    AfDir2 *dirs;
    AfDirMeta *dirmeta;
    size_t ndirs, cap_dirs;
} BuildState;

static void build_state_reset(BuildState *bs) {
    free(bs->name_pool.data);
    free(bs->names);
    free(bs->map);
    free(bs->occs);
    free(bs->dirs);
    free(bs->dirmeta);
    memset(bs, 0, sizeof *bs);
}

static int map_grow(BuildState *bs) {
    size_t ncap = bs->map_cap ? bs->map_cap * 2 : 1024;
    if (ncap < bs->map_cap || ncap > (size_t)1 << 31) return 0;
    uint32_t *nm = calloc(ncap, sizeof(uint32_t));
    if (!nm) return 0;
    size_t mask = ncap - 1;
    for (size_t i = 0; i < bs->map_cap; i++) {
        uint32_t v = bs->map[i];
        if (!v) continue;
        uint32_t id = v - 1;
        const NameRef *nr = &bs->names[id];
        uint64_t h = name_hash((const char *)bs->name_pool.data + nr->off, nr->len);
        size_t slot = h & mask;
        while (nm[slot]) slot = (slot + 1) & mask;
        nm[slot] = v;
    }
    free(bs->map);
    bs->map = nm;
    bs->map_cap = ncap;
    return 1;
}

static int find_or_add_name(BuildState *bs, const char *s, size_t len, uint32_t *id_out) {
    if (len == 0 || len > AF_MAX_NAME) return 0;
    if (!bs->map_cap) {
        if (!map_grow(bs)) return 0;
    }
    if (bs->nnames >= UINT32_MAX) return 0;
    if ((bs->nnames + 1) * 10 >= bs->map_cap * 7) {
        if (!map_grow(bs)) return 0;
    }
    uint64_t h = name_hash(s, len);
    size_t mask = bs->map_cap - 1;
    size_t slot = h & mask;
    for (;;) {
        uint32_t v = bs->map[slot];
        if (!v) break;
        uint32_t id = v - 1;
        if (id < bs->nnames) {
            const NameRef *nr = &bs->names[id];
            if (nr->len == len &&
                memcmp(bs->name_pool.data + nr->off, s, len) == 0) {
                *id_out = id;
                return 1;
            }
        }
        slot = (slot + 1) & mask;
    }
    uint32_t off = 0;
    if (!bb_append_name(&bs->name_pool, s, len, &off)) return 0;
    if (bs->nnames == bs->cap_names) {
        size_t ncap = bs->cap_names ? bs->cap_names * 2 : 1024;
        if (ncap > SIZE_MAX / sizeof(NameRef)) return 0;
        NameRef *nn = xrealloc(bs->names, ncap * sizeof(*nn));
        if (!nn) return 0;
        bs->names = nn; bs->cap_names = ncap;
    }
    uint32_t id = (uint32_t)bs->nnames++;
    bs->names[id].off = off;
    bs->names[id].len = (uint32_t)len;
    bs->map[slot] = id + 1;
    *id_out = id;
    return 1;
}

static uint32_t add_dir(BuildState *bs, uint32_t parent, uint32_t name_id) {
    if (bs->ndirs >= UINT32_MAX || bs->ndirs >= (1u << 28)) return AF_NONE;
    if (bs->ndirs == bs->cap_dirs) {
        size_t ncap = bs->cap_dirs ? bs->cap_dirs * 2 : 64;
        if (ncap > SIZE_MAX / sizeof(AfDirMeta) || ncap > SIZE_MAX / sizeof(AfDir2))
            return AF_NONE;
        AfDir2 *nd = malloc(ncap * sizeof(*nd));
        AfDirMeta *nm = malloc(ncap * sizeof(*nm));
        if (!nd || !nm) { free(nd); free(nm); return AF_NONE; }
        if (bs->ndirs) {
            memcpy(nd, bs->dirs, bs->ndirs * sizeof(*nd));
            memcpy(nm, bs->dirmeta, bs->ndirs * sizeof(*nm));
        }
        free(bs->dirs);
        free(bs->dirmeta);
        bs->dirs = nd;
        bs->dirmeta = nm;
        bs->cap_dirs = ncap;
    }
    uint32_t id = (uint32_t)bs->ndirs++;
    bs->dirs[id].parent = parent;
    bs->dirs[id].name_id = name_id;
    memset(&bs->dirmeta[id], 0, sizeof bs->dirmeta[id]);
    bs->dirmeta[id].mtime_sec = AF_META_INVALID_SEC;
    return id;
}

static int add_occ(BuildState *bs, uint32_t dir_id, uint32_t name_id, uint8_t type) {
    if (bs->noccs >= UINT32_MAX || dir_id >= (1u << 28)) return 0;
    if (bs->noccs == bs->cap_occs) {
        size_t ncap = bs->cap_occs ? bs->cap_occs * 2 : 1024;
        if (ncap > SIZE_MAX / sizeof(BOcc)) return 0;
        BOcc *no = xrealloc(bs->occs, ncap * sizeof(*no));
        if (!no) return 0;
        bs->occs = no; bs->cap_occs = ncap;
    }
    BOcc *o = &bs->occs[bs->noccs++];
    o->packed = (dir_id << 4) | (uint32_t)(type & 0x0Fu);
    o->name_id = name_id;
    return 1;
}

typedef struct {
    uint32_t dir_id;
    char *path;
    uint32_t depth;
    IgnoreFrame *ignore;
    DirChain *chain;
} BuildTask;

typedef struct {
    BuildTask *v;
    size_t n, cap;
} TaskStack;

static int task_push(TaskStack *st, uint32_t dir_id, char *path,
                     uint32_t depth, IgnoreFrame *ignore, DirChain *chain) {
    if (st->n == st->cap) {
        size_t ncap = st->cap ? st->cap * 2 : 32;
        BuildTask *nv = xrealloc(st->v, ncap * sizeof(*nv));
        if (!nv) return 0;
        st->v = nv; st->cap = ncap;
    }
    st->v[st->n].dir_id = dir_id;
    st->v[st->n].path = path;
    st->v[st->n].depth = depth;
    st->v[st->n].ignore = ignore;
    st->v[st->n].chain = chain;
    st->n++;
    return 1;
}

static int mkdir_parents(const char *path) {
    char *copy = strdup(path);
    if (!copy) return 0;
    char *slash = strrchr(copy, '/');
    if (!slash) { free(copy); return 1; }
    *slash = 0;
    if (!*copy) { free(copy); return 1; }
    for (char *p = copy + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            if (mkdir(copy, 0700) != 0 && errno != EEXIST) { free(copy); return 0; }
            *p = '/';
        }
    }
    if (mkdir(copy, 0700) != 0 && errno != EEXIST) { free(copy); return 0; }
    free(copy);
    return 1;
}

static int write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            return 0;
        }
        if (w == 0) return 0;
        p += (size_t)w; n -= (size_t)w;
    }
    return 1;
}

static int write_zeros(int fd, size_t n) {
    static const uint8_t zeros[64] = {0};
    while (n > 0) {
        size_t chunk = n < sizeof zeros ? n : sizeof zeros;
        if (!write_all(fd, zeros, chunk)) return 0;
        n -= chunk;
    }
    return 1;
}

/* Best-effort durability: fsync the directory containing `path` after a rename. */
static void fsync_parent_dir(const char *path) {
    char *copy = strdup(path);
    if (!copy) return;
    char *slash = strrchr(copy, '/');
    const char *dir;
    if (!slash) dir = ".";
    else if (slash == copy) { slash[1] = 0; dir = copy; }
    else { *slash = 0; dir = copy; }
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) { fsync(dfd); close(dfd); }
    free(copy);
}

/* Create a new, uniquely named temp file next to `base` without following
 * symlinks or clobbering an existing file. Returns fd and sets *out_path. */
static int open_tmp_file(const char *base, char **out_path) {
    size_t tlen = strlen(base) + 96;
    char *path = malloc(tlen);
    if (!path) return -1;
    for (unsigned attempt = 0; attempt < 16; attempt++) {
        struct timespec ts;
        if (clock_gettime(CLOCK_REALTIME, &ts) != 0) { ts.tv_sec = 0; ts.tv_nsec = 0; }
        unsigned long long nonce = ((unsigned long long)ts.tv_sec * 1000000000ULL) ^
                                   (unsigned long long)ts.tv_nsec;
        snprintf(path, tlen, "%s.tmp.%ld.%llu.%u", base, (long)getpid(), nonce, attempt);
        int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) {
            *out_path = path;
            return fd;
        }
        if (errno != EEXIST) break;
    }
    free(path);
    return -1;
}

static void publish_status(const char *index_path, const AfHeader *h, uint64_t built_ms) {
    char *copy = strdup(index_path);
    if (!copy) return;
    char *slash = strrchr(copy, '/');
    if (!slash) {
        free(copy);
        copy = strdup(".");
    } else if (slash == copy) {
        slash[1] = 0;
    } else {
        *slash = 0;
    }
    if (!copy) return;
    size_t need = strlen(copy) + strlen("/status.json") + 1;
    char *status_path = malloc(need);
    if (!status_path) { free(copy); return; }
    snprintf(status_path, need, "%s/status.json", copy);
    free(copy);
    char json[512];
    int jn = snprintf(json, sizeof json,
                      "{\"node\":\"atfind\",\"format\":%u,\"profile\":\"%s\",\"compressed\":%s,\"entries\":%" PRIu64
                      ",\"dirs\":%" PRIu64 ",\"names\":%" PRIu64 ",\"blocks\":%" PRIu64
                      ",\"index_bytes\":%" PRIu64 ",\"build_ms\":%" PRIu64 ",\"generation\":%" PRIu64 "}\n",
                      AF_VERSION, profile_name((uint32_t)h->reserved), (h->reserved & AF_F_ZSTD_ALL) ? "true" : "false",
                      h->entry_count, h->dir_count, h->name_count, h->block_count,
                      h->total_size, built_ms, h->generation);
    if (jn > 0 && (size_t)jn < sizeof json) {
        char *tmp = NULL;
        int fd = open_tmp_file(status_path, &tmp);
        if (fd >= 0) {
            int ok = write_all(fd, json, (size_t)jn) && fsync(fd) == 0;
            if (close(fd) != 0) ok = 0;
            if (ok) {
                if (rename(tmp, status_path) != 0) { unlink(tmp); ok = 0; }
                else fsync_parent_dir(status_path);
            } else {
                unlink(tmp);
            }
            free(tmp);
        }
    }
    free(status_path);
}

/* ---------- incremental refresh ---------- */

typedef struct {
    uint32_t nid;
    uint32_t did;
} DirNameRef;

static const DirNameRef *g_dn_refs;
static int dir_name_ref_cmp(const void *pa, const void *pb) {
    const DirNameRef *a = pa, *b = pb;
    if (a->nid < b->nid) return -1;
    if (a->nid > b->nid) return 1;
    return 0;
}

typedef struct {
    AfIndex *ix;
    const AfDir2 *dirs;
    uint32_t ndirs;
    uint32_t *name_off;
    uint32_t *name_len;
    ByteBuf name_pool;
    uint32_t *child_off;
    uint32_t *child_ids;
    uint32_t *hash;
    size_t hash_cap;
    uint32_t *old_to_new;
    AfDirMeta *meta;
} OldInfo;

static void old_info_free(OldInfo *oi) {
    free(oi->name_off);
    free(oi->name_len);
    free(oi->name_pool.data);
    free(oi->child_off);
    free(oi->child_ids);
    free(oi->hash);
    free(oi->old_to_new);
    free(oi->meta);
    memset(oi, 0, sizeof *oi);
}

static int old_load_dir_names(AfIndex *ix, OldInfo *oi) {
    if (!index_ensure_dirs(ix)) return 0;
    uint64_t nd = ix->h->dir_count;
    if (nd == 0 || nd > UINT32_MAX) return 0;
    oi->dirs = ix->dirs;
    oi->ndirs = (uint32_t)nd;
    oi->name_off = calloc((size_t)nd, sizeof(uint32_t));
    oi->name_len = calloc((size_t)nd, sizeof(uint32_t));
    if (!oi->name_off || !oi->name_len) return 0;
    if (nd == 1) return 1;
    DirNameRef *refs = malloc(((size_t)nd - 1) * sizeof(*refs));
    if (!refs) return 0;
    size_t nr = 0;
    for (uint32_t did = 1; did < oi->ndirs; did++) {
        uint32_t nid = oi->dirs[did].name_id;
        if (nid == AF_NONE || nid >= ix->h->name_count) { free(refs); return 0; }
        refs[nr].nid = nid;
        refs[nr].did = did;
        nr++;
    }
    g_dn_refs = refs;
    qsort(refs, nr, sizeof(*refs), dir_name_ref_cmp);
    g_dn_refs = NULL;
    BlockDec d;
    memset(&d, 0, sizeof d);
    int have_block = 0;
    char nb[AF_MAX_NAME + 1];
    size_t ri = 0;
    int ok = 0;
    for (uint64_t nid = 0; nid < ix->h->name_count; nid++) {
        if (!have_block || nid % AF_BLOCK_SIZE == 0) {
            if (have_block) dec_free(&d);
            if (!dec_init(ix, nid / AF_BLOCK_SIZE, &d)) goto names_out;
            have_block = 1;
        }
        size_t nl = 0;
        if (dec_next(&d, nb, &nl) != 1 || nl == 0 || nl > AF_MAX_NAME) goto names_out;
        if (ri < nr && refs[ri].nid == nid) {
            uint32_t poff = 0;
            if (!bb_append(&oi->name_pool, nb, nl, &poff)) goto names_out;
            while (ri < nr && refs[ri].nid == nid) {
                uint32_t did = refs[ri].did;
                oi->name_off[did] = poff;
                oi->name_len[did] = (uint32_t)nl;
                ri++;
            }
        }
    }
    ok = (ri == nr);
names_out:
    if (have_block) dec_free(&d);
    free(refs);
    if (!ok) return 0;
    oi->name_off[0] = 0;
    oi->name_len[0] = 0;
    return 1;
}

static int old_build_children(OldInfo *oi) {
    uint32_t nd = oi->ndirs;
    oi->child_off = calloc((size_t)nd + 1, sizeof(uint32_t));
    if (!oi->child_off) return 0;
    for (uint32_t did = 1; did < nd; did++) {
        uint32_t p = oi->dirs[did].parent;
        if (p >= nd) return 0;
        oi->child_off[p + 1]++;
    }
    for (uint32_t i = 0; i < nd; i++) {
        if (oi->child_off[i + 1] > UINT32_MAX - oi->child_off[i]) return 0;
        oi->child_off[i + 1] += oi->child_off[i];
    }
    if (oi->child_off[nd] != nd - 1) return 0;
    if (nd > 1) {
        oi->child_ids = malloc(((size_t)nd - 1) * sizeof(uint32_t));
        if (!oi->child_ids) return 0;
        uint32_t *cur = malloc((size_t)nd * sizeof(uint32_t));
        if (!cur) return 0;
        memcpy(cur, oi->child_off, (size_t)nd * sizeof(uint32_t));
        for (uint32_t did = 1; did < nd; did++) {
            uint32_t p = oi->dirs[did].parent;
            if (cur[p] >= oi->child_off[p + 1]) { free(cur); return 0; }
            oi->child_ids[cur[p]++] = did;
        }
        free(cur);
    }
    return 1;
}

static uint64_t dir_key_hash(uint32_t parent, const char *s, size_t n) {
    uint64_t h = name_hash(s, n);
    h ^= mix64((uint64_t)parent + 0x9e3779b97f4a7c15ULL);
    return mix64(h);
}

static int old_hash_ensure(OldInfo *oi) {
    if (oi->hash) return 1;
    size_t cap = 64;
    while (cap < (size_t)oi->ndirs * 2) {
        if (cap > SIZE_MAX / 2) return 0;
        cap *= 2;
    }
    oi->hash = calloc(cap, sizeof(uint32_t));
    if (!oi->hash) return 0;
    oi->hash_cap = cap;
    size_t mask = cap - 1;
    for (uint32_t did = 1; did < oi->ndirs; did++) {
        const char *nm = (const char *)oi->name_pool.data + oi->name_off[did];
        size_t len = oi->name_len[did];
        size_t slot = (size_t)dir_key_hash(oi->dirs[did].parent, nm, len) & mask;
        while (oi->hash[slot]) slot = (slot + 1) & mask;
        oi->hash[slot] = did + 1;
    }
    return 1;
}

static uint32_t old_child_lookup(OldInfo *oi, uint32_t parent, const char *name, size_t len) {
    if (!old_hash_ensure(oi)) return AF_NONE;
    size_t mask = oi->hash_cap - 1;
    size_t slot = (size_t)dir_key_hash(parent, name, len) & mask;
    while (oi->hash[slot]) {
        uint32_t did = oi->hash[slot] - 1;
        if (did < oi->ndirs && oi->dirs[did].parent == parent &&
            oi->name_len[did] == len &&
            memcmp(oi->name_pool.data + oi->name_off[did], name, len) == 0)
            return did;
        slot = (slot + 1) & mask;
    }
    return AF_NONE;
}

typedef struct {
    uint32_t old_id;
    uint32_t parent_new;
    uint32_t name_id;
    char *path;
} RefTask;

typedef struct {
    RefTask *v;
    size_t n, cap;
} RefStack;

static int ref_push(RefStack *st, uint32_t old_id, uint32_t parent_new,
                    uint32_t name_id, char *path) {
    if (st->n == st->cap) {
        size_t ncap = st->cap ? st->cap * 2 : 64;
        RefTask *nv = xrealloc(st->v, ncap * sizeof(*nv));
        if (!nv) return 0;
        st->v = nv;
        st->cap = ncap;
    }
    st->v[st->n].old_id = old_id;
    st->v[st->n].parent_new = parent_new;
    st->v[st->n].name_id = name_id;
    st->v[st->n].path = path;
    st->n++;
    return 1;
}

/* Returns 2 = up to date, 1 = incremental rebuild ready in bs, 0 = fallback. */
static int try_incremental_refresh(const char *index_path, const char *root, size_t rl,
                                   dev_t root_dev, dev_t skip_dev, ino_t skip_ino,
                                   int skip_self, BuildState *bs,
                                   uint64_t *skipped_out, uint64_t *reused_out,
                                   uint64_t *old_dirs_out, uint32_t *flags_out) {
    AfIndex oldix;
    if (!index_open(index_path, &oldix)) return 0;
    if (oldix.flags & (AF_F_IGNORE | AF_F_FOLLOW)) {
        index_close(&oldix);
        return 0;
    }
    AfDirMeta *meta = meta_load(index_path, &oldix);
    if (!meta) { index_close(&oldix); return 0; }
    if (oldix.h->root_len != rl || memcmp(oldix.root, root, rl) != 0) {
        free(meta);
        index_close(&oldix);
        return 0;
    }
    OldInfo oi;
    memset(&oi, 0, sizeof oi);
    oi.ix = &oldix;
    oi.meta = meta;
    RefStack rs;
    memset(&rs, 0, sizeof rs);
    char *dbuf = NULL;
    uint64_t skipped = 0, reused = 0, mapped = 0;
    int any_change = 0;
    int result = 0;

    if (oldix.h->dir_count == 0 || oldix.h->dir_count > UINT32_MAX) goto out;
    if (!old_load_dir_names(&oldix, &oi)) goto out;
    if (!old_build_children(&oi)) goto out;
    oi.old_to_new = malloc((size_t)oi.ndirs * sizeof(uint32_t));
    if (!oi.old_to_new) goto out;
    for (uint32_t i = 0; i < oi.ndirs; i++) oi.old_to_new[i] = AF_NONE;

    uint32_t root_new = add_dir(bs, AF_NONE, AF_NONE);
    if (root_new == AF_NONE || root_new != 0) goto out;
    char *root_copy = strdup(root);
    if (!root_copy) goto out;
    if (!ref_push(&rs, 0, AF_NONE, AF_NONE, root_copy)) { free(root_copy); goto out; }
    dbuf = malloc(65536);
    if (!dbuf) goto out;

    while (rs.n > 0) {
        RefTask task = rs.v[--rs.n];
        uint32_t old_id = task.old_id;
        int has_old = (old_id != AF_NONE && old_id < oi.ndirs);
        uint32_t new_id;
        if (task.parent_new == AF_NONE) {
            new_id = 0;
        } else {
            new_id = add_dir(bs, task.parent_new, task.name_id);
            if (new_id == AF_NONE) { free(task.path); goto out; }
        }

        struct stat st;
        if (lstat(task.path, &st) != 0) {
            skipped++;
            if (has_old && !meta_is_valid(&oi.meta[old_id])) {
                /* Old index stored this directory as empty; still unavailable. */
                oi.old_to_new[old_id] = new_id;
                mapped++;
                reused++;
            } else {
                any_change = 1;
            }
            free(task.path);
            continue;
        }
        if (!S_ISDIR(st.st_mode)) {
            any_change = 1;
            free(task.path);
            continue;
        }
        if (skip_self && st.st_dev == skip_dev && st.st_ino == skip_ino) {
            /* Index's own directory: contents change on every build. */
            int was_ignored = has_old && meta_is_ignored(&oi.meta[old_id]);
            bs->dirmeta[new_id].mtime_sec = AF_META_IGNORED_SEC;
            bs->dirmeta[new_id].dev = (uint64_t)st.st_dev;
            if (was_ignored) {
                oi.old_to_new[old_id] = new_id;
                mapped++;
                reused++;
            } else {
                any_change = 1;
            }
            free(task.path);
            continue;
        }
        if (has_old && meta_matches_stat(&oi.meta[old_id], &st)) {
            /* Unchanged directory: reuse cached children and old occurrences. */
            meta_from_stat(&bs->dirmeta[new_id], &st);
            oi.old_to_new[old_id] = new_id;
            mapped++;
            reused++;
            int ok = 1;
            uint32_t c0 = oi.child_off[old_id];
            uint32_t c1 = oi.child_off[old_id + 1];
            for (uint32_t ci = c0; ci < c1; ci++) {
                uint32_t cid = oi.child_ids[ci];
                const char *nm = (const char *)oi.name_pool.data + oi.name_off[cid];
                size_t nlen = oi.name_len[cid];
                uint32_t nid = 0;
                if (!find_or_add_name(bs, nm, nlen, &nid)) { ok = 0; break; }
                char *cp = NULL;
                if (!join_path_len(task.path, nm, nlen, &cp)) { ok = 0; break; }
                if (!ref_push(&rs, cid, new_id, nid, cp)) { free(cp); ok = 0; break; }
            }
            free(task.path);
            if (!ok) goto out;
            continue;
        }

        int old_empty = has_old && !meta_is_valid(&oi.meta[old_id]);
        if (old_empty && st.st_dev != root_dev) {
            /* Foreign filesystem / mount point: indexed as empty in old build. */
            meta_from_stat(&bs->dirmeta[new_id], &st);
            oi.old_to_new[old_id] = new_id;
            mapped++;
            reused++;
            free(task.path);
            continue;
        }

        int fd = -1;
        if (st.st_dev == root_dev)
            fd = open(task.path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (old_empty && fd < 0) {
            /* Still unreadable/unavailable; old index already held it empty. */
            skipped++;
            meta_from_stat(&bs->dirmeta[new_id], &st);
            oi.old_to_new[old_id] = new_id;
            mapped++;
            reused++;
            free(task.path);
            continue;
        }

        any_change = 1;
        if (st.st_dev != root_dev) {
            meta_from_stat(&bs->dirmeta[new_id], &st);
            free(task.path);
            continue;
        }
        if (fd < 0) {
            skipped++;
            free(task.path);
            continue;
        }
        struct stat fdst;
        if (fstat(fd, &fdst) != 0 || !S_ISDIR(fdst.st_mode) || fdst.st_dev != root_dev) {
            close(fd);
            free(task.path);
            continue;
        }
        meta_from_stat(&bs->dirmeta[new_id], &fdst);
        int ok = 1;
        for (;;) {
            long n = syscall(SYS_getdents64, fd, dbuf, 65536);
            if (n < 0) {
                if (errno == EINTR) continue;
                ok = 0;
                break;
            }
            if (n == 0) break;
            long pos = 0;
            while (pos < n) {
                if ((size_t)(n - pos) < offsetof(struct af_dirent64, d_name)) { ok = 0; break; }
                struct af_dirent64 *de = (struct af_dirent64 *)(dbuf + pos);
                if (de->d_reclen < offsetof(struct af_dirent64, d_name) + 1 ||
                    de->d_reclen > (unsigned long)(n - pos)) { ok = 0; break; }
                size_t maxn = de->d_reclen - offsetof(struct af_dirent64, d_name);
                size_t nlen = strnlen(de->d_name, maxn);
                if (nlen == maxn || nlen == 0 || nlen > AF_MAX_NAME) {
                    pos += de->d_reclen;
                    continue;
                }
                if ((nlen == 1 && de->d_name[0] == '.') ||
                    (nlen == 2 && de->d_name[0] == '.' && de->d_name[1] == '.')) {
                    pos += de->d_reclen;
                    continue;
                }
                unsigned char type = de->d_type;
                if (type == DT_UNKNOWN) {
                    struct stat est;
                    if (fstatat(fd, de->d_name, &est, AT_SYMLINK_NOFOLLOW) == 0)
                        type = S_ISDIR(est.st_mode) ? DT_DIR : S_ISLNK(est.st_mode) ? DT_LNK : DT_REG;
                    else
                        type = DT_REG;
                }
                uint32_t nid = 0;
                if (!find_or_add_name(bs, de->d_name, nlen, &nid)) { ok = 0; break; }
                if (!add_occ(bs, new_id, nid, type)) { ok = 0; break; }
                if (type == DT_DIR) {
                    uint32_t child_old = AF_NONE;
                    if (has_old)
                        child_old = old_child_lookup(&oi, old_id, de->d_name, nlen);
                    char *child = NULL;
                    if (!join_path_len(task.path, de->d_name, nlen, &child)) { ok = 0; break; }
                    if (!ref_push(&rs, child_old, new_id, nid, child)) {
                        free(child);
                        ok = 0;
                        break;
                    }
                }
                pos += de->d_reclen;
            }
            if (!ok) break;
        }
        close(fd);
        free(task.path);
        if (!ok) goto out;
    }

    if (mapped == oi.ndirs && !any_change && bs->ndirs == oi.ndirs) {
        result = 2;
        goto out;
    }

    if (!index_ensure_offsets(&oldix) || !index_ensure_occ(&oldix)) goto out;
    const uint32_t *noff = oldix.name_offsets;
    const uint32_t *oocc = oldix.occ;
    BlockDec d;
    memset(&d, 0, sizeof d);
    int have_block = 0;
    char nb[AF_MAX_NAME + 1];
    for (uint64_t nid = 0; nid < oldix.h->name_count; nid++) {
        if (!have_block || nid % AF_BLOCK_SIZE == 0) {
            if (have_block) dec_free(&d);
            if (!dec_init(&oldix, nid / AF_BLOCK_SIZE, &d)) goto occ_fail;
            have_block = 1;
        }
        size_t nl = 0;
        if (dec_next(&d, nb, &nl) != 1) goto occ_fail;
        uint32_t start = noff[nid], end = noff[nid + 1];
        if (start > end || end > oldix.h->entry_count) goto occ_fail;
        uint32_t new_nid = 0;
        int have_new = 0;
        for (uint32_t i = start; i < end; i++) {
            uint32_t packed = oocc[i];
            uint32_t odir = packed >> 4;
            uint8_t type = (uint8_t)(packed & 0x0Fu);
            if (odir < oi.ndirs && oi.old_to_new[odir] != AF_NONE) {
                if (!have_new) {
                    if (!find_or_add_name(bs, nb, nl, &new_nid)) goto occ_fail;
                    have_new = 1;
                }
                if (!add_occ(bs, oi.old_to_new[odir], new_nid, type)) goto occ_fail;
            }
        }
    }
    if (have_block) dec_free(&d);
    result = 1;
    goto out;

occ_fail:
    if (have_block) dec_free(&d);
    result = 0;

out:
    if (result == 1 || result == 2) {
        if (skipped_out) *skipped_out = skipped;
        if (reused_out) *reused_out = reused;
        if (old_dirs_out) *old_dirs_out = oi.ndirs;
        if (flags_out) *flags_out = oldix.flags;
    }
    while (rs.n > 0) free(rs.v[--rs.n].path);
    free(rs.v);
    free(dbuf);
    old_info_free(&oi);
    index_close(&oldix);
    return result;
}

/* static sort context (build is single-threaded) */
static const BuildState *g_sort_bs;
static int name_ref_cmp(const void *pa, const void *pb) {
    uint32_t ia = *(const uint32_t *)pa;
    uint32_t ib = *(const uint32_t *)pb;
    const NameRef *a = &g_sort_bs->names[ia];
    const NameRef *b = &g_sort_bs->names[ib];
    const char *sa = (const char *)g_sort_bs->name_pool.data + a->off;
    const char *sb = (const char *)g_sort_bs->name_pool.data + b->off;
    return name_compare(sa, a->len, sb, b->len);
}

static uint64_t align4(uint64_t v) { return (v + 3) & ~(uint64_t)3; }

static int build_index(const char *root_in, const char *index_path, int quiet,
                       int refresh_mode, int profile_explicit) {
    uint64_t t0 = (uint64_t)time(NULL);
    struct timespec ts0, ts1;
    clock_gettime(CLOCK_MONOTONIC, &ts0);

    struct stat rst;
    if (stat(root_in, &rst) != 0 || !S_ISDIR(rst.st_mode)) {
        fprintf(stderr, "atfind: root is not a readable directory: %s\n", root_in);
        return 1;
    }
    dev_t root_dev = rst.st_dev;
    char *resolved = realpath(root_in, NULL);
    char *root = resolved ? resolved : strdup(root_in);
    if (!root) return 1;
    size_t rl = strlen(root);
    while (rl > 1 && root[rl - 1] == '/') root[--rl] = 0;
    if (rl == 0 || rl > AF_MAX_PATH) { free(root); fprintf(stderr, "atfind: invalid root path\n"); return 1; }

    dev_t skip_dev = 0;
    ino_t skip_ino = 0;
    int skip_self = 0;
    {
        char *idir = strdup(index_path ? index_path : "");
        if (idir) {
            char *slash = strrchr(idir, '/');
            if (!slash) {
                free(idir);
                idir = strdup(".");
            } else if (slash == idir) {
                slash[1] = 0;
            } else {
                *slash = 0;
            }
            struct stat idst;
            if (idir && stat(idir, &idst) == 0 && S_ISDIR(idst.st_mode) &&
                !(idst.st_dev == rst.st_dev && idst.st_ino == rst.st_ino)) {
                skip_self = 1;
                skip_dev = idst.st_dev;
                skip_ino = idst.st_ino;
            }
            free(idir);
        }
    }

    BuildState bs;
    memset(&bs, 0, sizeof bs);
    TaskStack stack;
    memset(&stack, 0, sizeof stack);
    IgnoreArena ig_arena;
    memset(&ig_arena, 0, sizeof ig_arena);
    ChainArena chains;
    memset(&chains, 0, sizeof chains);
    int rc = 1;
    char *buf = NULL;
    uint32_t *order = NULL, *remap = NULL, *name_offsets = NULL, *cursor = NULL, *occ_arr = NULL;
    uint32_t *block_offsets = NULL;
    uint64_t *block_chks = NULL;
    uint8_t *block_meta = NULL;
    ByteBuf name_data, dirs_b, offs_b, occ_b, blk_raw;
    memset(&name_data, 0, sizeof name_data);
    memset(&dirs_b, 0, sizeof dirs_b);
    memset(&offs_b, 0, sizeof offs_b);
    memset(&occ_b, 0, sizeof occ_b);
    memset(&blk_raw, 0, sizeof blk_raw);
    uint64_t skipped_unreadable = 0;
    uint64_t reused_dirs = 0, old_dirs = 0;
    int incremental = 0;
    uint32_t forced_flags = 0;
    int have_forced_flags = 0;

    /* Preserve build-time ignore/follow filters across plain --refresh (e.g. timer). */
    if (refresh_mode) {
        AfIndex oldix;
        if (index_open(index_path, &oldix)) {
            if ((oldix.flags & AF_F_IGNORE) && !g_ignore_explicit) g_ignore_files = 1;
            if ((oldix.flags & AF_F_FOLLOW) && !g_follow_explicit) g_follow_links = 1;
            index_close(&oldix);
        }
    }

    if (refresh_mode && !g_ignore_files && !g_follow_links) {
        int rr = try_incremental_refresh(index_path, root, rl, root_dev,
                                         skip_dev, skip_ino, skip_self, &bs,
                                         &skipped_unreadable, &reused_dirs, &old_dirs,
                                         &forced_flags);
        if (rr != 0 && profile_explicit) {
            uint32_t want = 0;
#ifdef HAVE_ZSTD
            if (g_profile == PROFILE_HYBRID) want = AF_F_ZSTD_DIRS | AF_F_ZSTD_OCC;
            else if (g_profile == PROFILE_COMPACT) want = AF_F_ZSTD_ALL;
#endif
            if (want != forced_flags) rr = 0;
        }
        if (rr == 0) {
            build_state_reset(&bs);
            skipped_unreadable = 0;
            reused_dirs = 0;
            old_dirs = 0;
        } else if (rr == 2) {
            clock_gettime(CLOCK_MONOTONIC, &ts1);
            uint64_t ms = (uint64_t)((ts1.tv_sec - ts0.tv_sec) * 1000 +
                                     (ts1.tv_nsec - ts0.tv_nsec) / 1000000);
            if (!quiet)
                fprintf(stderr,
                        "atfind: index up to date (%" PRIu64 " dirs, %" PRIu64 " ms)\n",
                        old_dirs, ms);
            rc = 0;
            goto done;
        } else {
            incremental = 1;
            have_forced_flags = 1;
        }
    }

    if (!incremental) {
        uint32_t root_id = add_dir(&bs, AF_NONE, AF_NONE);
        if (root_id == AF_NONE) goto done;
        char *root_copy = strdup(root);
        DirChain *root_chain = NULL;
        if (g_follow_links) {
            root_chain = chain_push(&chains, NULL, (uint64_t)rst.st_dev, (uint64_t)rst.st_ino);
            if (!root_chain) { free(root_copy); goto done; }
        }
        if (!root_copy || !task_push(&stack, root_id, root_copy, 0, NULL, root_chain)) {
            free(root_copy);
            goto done;
        }
        buf = malloc(65536);
        if (!buf) goto done;
    }

    if (!incremental) while (stack.n > 0) {
        BuildTask task = stack.v[--stack.n];
        uint32_t dir_id = task.dir_id;
        IgnoreFrame *frame = task.ignore;
        if (g_ignore_files)
            frame = ignore_load_dir(&ig_arena, task.ignore, task.path);
        int fd = open(task.path, O_RDONLY | O_DIRECTORY |
                      (g_follow_links ? 0 : O_NOFOLLOW) | O_CLOEXEC);
        if (fd < 0) {
            skipped_unreadable++;
            struct stat est;
            if (lstat(task.path, &est) == 0 && S_ISDIR(est.st_mode))
                meta_from_stat(&bs.dirmeta[dir_id], &est);
            free(task.path);
            continue;
        }
        struct stat dst;
        if (fstat(fd, &dst) != 0 || !S_ISDIR(dst.st_mode)) {
            close(fd); free(task.path); continue;
        }
        if (skip_self && dst.st_dev == skip_dev && dst.st_ino == skip_ino) {
            bs.dirmeta[dir_id].mtime_sec = AF_META_IGNORED_SEC;
            bs.dirmeta[dir_id].dev = (uint64_t)dst.st_dev;
            close(fd); free(task.path); continue;
        }
        meta_from_stat(&bs.dirmeta[dir_id], &dst);
        if (dst.st_dev != root_dev) {
            close(fd); free(task.path); continue;
        }
        int ok = 1;
        for (;;) {
            long n = syscall(SYS_getdents64, fd, buf, 65536);
            if (n < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (n == 0) break;
            long pos = 0;
            while (pos < n) {
                if ((size_t)(n - pos) < offsetof(struct af_dirent64, d_name)) { ok = 0; break; }
                struct af_dirent64 *de = (struct af_dirent64 *)(buf + pos);
                if (de->d_reclen < offsetof(struct af_dirent64, d_name) + 1 ||
                    de->d_reclen > (unsigned long)(n - pos)) { ok = 0; break; }
                size_t maxn = de->d_reclen - offsetof(struct af_dirent64, d_name);
                size_t nlen = strnlen(de->d_name, maxn);
                if (nlen == maxn || nlen == 0 || nlen > AF_MAX_NAME) {
                    pos += de->d_reclen; continue;
                }
                if ((nlen == 1 && de->d_name[0] == '.') ||
                    (nlen == 2 && de->d_name[0] == '.' && de->d_name[1] == '.')) {
                    pos += de->d_reclen; continue;
                }
                if (g_ignore_files && !g_include_hidden && de->d_name[0] == '.') {
                    pos += de->d_reclen; continue;
                }
                unsigned char type = de->d_type;
                struct stat est;
                int have_stat = 0;
                int need_stat = type == DT_UNKNOWN ||
                                (g_follow_links &&
                                 (type == DT_DIR || type == DT_LNK));
                if (need_stat) {
                    int stflags = g_follow_links ? 0 : AT_SYMLINK_NOFOLLOW;
                    if (fstatat(fd, de->d_name, &est, stflags) == 0) {
                        have_stat = 1;
                        if (type == DT_UNKNOWN || g_follow_links)
                            type = dtype_from_mode(est.st_mode);
                    } else if (g_follow_links &&
                               fstatat(fd, de->d_name, &est, AT_SYMLINK_NOFOLLOW) == 0) {
                        have_stat = 1;
                        type = dtype_from_mode(est.st_mode);
                    }
                    if (type == DT_UNKNOWN) type = DT_REG;
                }
                char *entry_path = NULL;
                if (g_ignore_files || type == DT_DIR) {
                    if (!join_path(task.path, de->d_name, &entry_path)) { ok = 0; break; }
                    if (strlen(entry_path) > AF_MAX_PATH) {
                        free(entry_path);
                        pos += de->d_reclen;
                        continue;
                    }
                }
                if (g_ignore_files &&
                    ignore_is_ignored(frame, entry_path, de->d_name, nlen,
                                      type == DT_DIR)) {
                    free(entry_path);
                    pos += de->d_reclen;
                    continue;
                }
                DirChain *child_chain = NULL;
                if (type == DT_DIR && g_follow_links) {
                    if (!have_stat && fstatat(fd, de->d_name, &est, 0) == 0)
                        have_stat = 1;
                    if (!have_stat ||
                        chain_contains(task.chain, (uint64_t)est.st_dev,
                                       (uint64_t)est.st_ino)) {
                        type = DT_LNK; /* loop or unavailable target: record only */
                    } else {
                        child_chain = chain_push(&chains, task.chain,
                                                 (uint64_t)est.st_dev,
                                                 (uint64_t)est.st_ino);
                        if (!child_chain) { free(entry_path); ok = 0; break; }
                    }
                }
                uint32_t name_id = 0;
                if (!find_or_add_name(&bs, de->d_name, nlen, &name_id)) {
                    free(entry_path); ok = 0; break;
                }
                if (!add_occ(&bs, dir_id, name_id, type)) {
                    free(entry_path); ok = 0; break;
                }
                if (type == DT_DIR) {
                    uint32_t cid = add_dir(&bs, dir_id, name_id);
                    if (cid == AF_NONE) { free(entry_path); ok = 0; break; }
                    if (!entry_path && !join_path(task.path, de->d_name, &entry_path)) {
                        ok = 0; break;
                    }
                    if (task.depth + 1 >= AF_MAX_DEPTH) {
                        free(entry_path);
                        entry_path = NULL;
                    } else if (!task_push(&stack, cid, entry_path, task.depth + 1,
                                          frame, child_chain)) {
                        free(entry_path); ok = 0; break;
                    }
                } else {
                    free(entry_path);
                }
                pos += de->d_reclen;
            }
            if (!ok) break;
        }
        close(fd);
        free(task.path);
        if (!ok) goto done;
    }

    free(bs.map);
    bs.map = NULL;

    if (bs.ndirs == 0 || bs.noccs == 0 || bs.nnames == 0) {
        fprintf(stderr, "atfind: nothing indexed under %s\n", root);
        goto done;
    }

    /* Sort unique names lexicographically and remap ids. */
    order = malloc(bs.nnames * sizeof(uint32_t));
    remap = malloc(bs.nnames * sizeof(uint32_t));
    NameRef *sorted = malloc(bs.nnames * sizeof(NameRef));
    if (!order || !remap || !sorted) { free(sorted); goto done; }
    for (size_t i = 0; i < bs.nnames; i++) order[i] = (uint32_t)i;
    g_sort_bs = &bs;
    qsort(order, bs.nnames, sizeof(uint32_t), name_ref_cmp);
    for (size_t ni = 0; ni < bs.nnames; ni++) {
        uint32_t old = order[ni];
        sorted[ni] = bs.names[old];
        remap[old] = (uint32_t)ni;
    }
    g_sort_bs = NULL;
    free(order);
    order = NULL;
    free(bs.names);
    bs.names = sorted;
    bs.cap_names = bs.nnames;
    for (size_t i = 0; i < bs.ndirs; i++) {
        if (bs.dirs[i].name_id != AF_NONE) {
            if (bs.dirs[i].name_id >= bs.nnames) goto done;
            bs.dirs[i].name_id = remap[bs.dirs[i].name_id];
        }
    }
    for (size_t i = 0; i < bs.noccs; i++) {
        if (bs.occs[i].name_id >= bs.nnames) goto done;
        bs.occs[i].name_id = remap[bs.occs[i].name_id];
        if ((bs.occs[i].packed >> 4) >= bs.ndirs) goto done;
    }
    free(remap);
    remap = NULL;

    /* CSR offsets + packed occurrences. */
    name_offsets = calloc(bs.nnames + 1, sizeof(uint32_t));
    cursor = malloc(bs.nnames * sizeof(uint32_t));
    occ_arr = malloc(bs.noccs * sizeof(uint32_t));
    if (!name_offsets || !cursor || !occ_arr) goto done;
    for (size_t i = 0; i < bs.noccs; i++) name_offsets[bs.occs[i].name_id + 1]++;
    for (size_t i = 0; i < bs.nnames; i++) {
        if (name_offsets[i + 1] > UINT32_MAX - name_offsets[i]) goto done;
        name_offsets[i + 1] += name_offsets[i];
    }
    if (name_offsets[bs.nnames] != bs.noccs) goto done;
    memcpy(cursor, name_offsets, bs.nnames * sizeof(uint32_t));
    for (size_t i = 0; i < bs.noccs; i++) {
        uint32_t nid = bs.occs[i].name_id;
        uint32_t pos = cursor[nid]++;
        if (nid >= bs.nnames || pos >= bs.noccs) goto done;
        occ_arr[pos] = bs.occs[i].packed;
    }
    free(cursor);
    cursor = NULL;
    free(bs.occs);
    bs.occs = NULL;
    bs.cap_occs = 0;

    /* Front-coded name blocks (optionally zstd-compressed per 64-name block). */
    size_t blocks = (bs.nnames + AF_BLOCK_SIZE - 1) / AF_BLOCK_SIZE;
    block_offsets = malloc((blocks + 1) * sizeof(uint32_t));
    if (!block_offsets) goto done;
    block_offsets[0] = 0;
    uint32_t flags = 0;
#ifdef HAVE_ZSTD
    if (incremental && have_forced_flags) {
        flags = forced_flags;
    } else if (g_profile == PROFILE_COMPACT) {
        flags = AF_F_ZSTD_ALL;
    } else if (g_profile == PROFILE_HYBRID) {
        flags = AF_F_ZSTD_DIRS | AF_F_ZSTD_OCC;
    }
#else
    (void)incremental;
    (void)have_forced_flags;
    (void)forced_flags;
#endif
    int z_dirs  = (flags & AF_F_ZSTD_DIRS) != 0;
    int z_offs  = (flags & AF_F_ZSTD_OFFS) != 0;
    int z_occ   = (flags & AF_F_ZSTD_OCC) != 0;
    int z_names = (flags & AF_F_ZSTD_NAMES) != 0;
    for (size_t b = 0; b < blocks; b++) {
        size_t start = b * AF_BLOCK_SIZE;
        size_t end = start + AF_BLOCK_SIZE;
        if (end > bs.nnames) end = bs.nnames;
        uint32_t prev_id = AF_NONE;
        ByteBuf *dst = z_names ? &blk_raw : &name_data;
        blk_raw.len = 0;
        for (size_t i = start; i < end; i++) {
            const NameRef *cur = &bs.names[i];
            const uint8_t *cs = bs.name_pool.data + cur->off;
            uint32_t prefix = 0;
            if (prev_id != AF_NONE) {
                const NameRef *pr = &bs.names[prev_id];
                const uint8_t *ps = bs.name_pool.data + pr->off;
                size_t lim = pr->len < cur->len ? pr->len : cur->len;
                while (prefix < lim && ps[prefix] == cs[prefix]) prefix++;
            }
            if (!bb_append_varint(dst, prefix)) goto done;
            if (!bb_append(dst, cs + prefix, cur->len - prefix, NULL)) goto done;
            if (!bb_append_byte(dst, 0)) goto done;
            if (dst->len > UINT32_MAX) goto done;
            prev_id = (uint32_t)i;
        }
        if (z_names) {
            uint32_t raw_len = (uint32_t)blk_raw.len;
            if (!bb_append(&name_data, &raw_len, 4, NULL)) goto done;
            if (!zstd_compress_to(blk_raw.data, blk_raw.len, &name_data)) goto done;
        }
        if (name_data.len > UINT32_MAX) goto done;
        block_offsets[b + 1] = (uint32_t)name_data.len;
    }
    free(blk_raw.data);
    blk_raw.data = NULL; blk_raw.len = blk_raw.cap = 0;
    free(bs.names);
    bs.names = NULL;
    bs.cap_names = 0;
    free(bs.name_pool.data);
    bs.name_pool.data = NULL;
    bs.name_pool.len = bs.name_pool.cap = 0;

    /* Section buffers: compress the big flat sections too when zstd is on. */
    if (z_dirs) { if (!zstd_compress_to(bs.dirs, bs.ndirs * sizeof(AfDir2), &dirs_b)) goto done; }
    else { if (!bb_append(&dirs_b, bs.dirs, bs.ndirs * sizeof(AfDir2), NULL)) goto done; }
    if (z_offs) { if (!zstd_compress_to(name_offsets, (bs.nnames + 1) * 4, &offs_b)) goto done; }
    else { if (!bb_append(&offs_b, name_offsets, (bs.nnames + 1) * 4, NULL)) goto done; }
    if (z_occ) { if (!zstd_compress_to(occ_arr, bs.noccs * 4, &occ_b)) goto done; }
    else { if (!bb_append(&occ_b, occ_arr, bs.noccs * 4, NULL)) goto done; }

    /* Per-block name checksums, stored right after the block offset array. */
    block_chks = malloc(blocks * sizeof(uint64_t));
    if (!block_chks) goto done;
    for (size_t b = 0; b < blocks; b++) {
        uint32_t bs0 = block_offsets[b], bs1 = block_offsets[b + 1];
        if (bs0 > bs1 || (size_t)bs1 > name_data.len) goto done;
        block_chks[b] = af_checksum64(name_data.data + bs0, (size_t)(bs1 - bs0));
    }
    uint64_t block_meta_len = (uint64_t)(blocks + 1) * 4 + (uint64_t)blocks * 8;
    if (block_meta_len > SIZE_MAX) goto done;
    block_meta = malloc((size_t)block_meta_len);
    if (!block_meta) goto done;
    memcpy(block_meta, block_offsets, (blocks + 1) * 4);
    memcpy(block_meta + (blocks + 1) * 4, block_chks, blocks * 8);
    free(block_offsets);
    block_offsets = NULL;
    free(block_chks);
    block_chks = NULL;

    /* Layout */
    uint64_t off = sizeof(AfHeader);
    uint64_t root_off = off;
    off += rl;
    off = align4(off);
    uint64_t block_index_off = off;
    off += block_meta_len;
    if (!z_dirs) off = align4(off);
    uint64_t dirs_off = off;
    off += dirs_b.len;
    if (!z_offs) off = align4(off);
    uint64_t name_offsets_off = off;
    off += offs_b.len;
    if (!z_occ) off = align4(off);
    uint64_t occ_off = off;
    off += occ_b.len;
    off = align4(off);
    uint64_t name_data_off = off;
    off += name_data.len;
    uint64_t total = off;
    if (total > UINT32_MAX || total > SIZE_MAX) goto done;

    AfHeader h;
    memset(&h, 0, sizeof h);
    memcpy(h.magic, AF_MAGIC, 8);
    h.version = AF_VERSION;
    h.header_size = sizeof(AfHeader);
    h.generation = t0 ? t0 : 1;
    h.root_off = (uint32_t)root_off;
    h.root_len = (uint32_t)rl;
    h.root_id = 0;
    h.block_size = AF_BLOCK_SIZE;
    h.entry_count = bs.noccs;
    h.dir_count = bs.ndirs;
    h.name_count = bs.nnames;
    h.block_count = blocks;
    h.block_index_off = block_index_off;
    h.dirs_off = dirs_off;
    h.name_offsets_off = name_offsets_off;
    h.occ_off = occ_off;
    h.name_data_off = name_data_off;
    h.name_data_size = name_data.len;
    h.total_size = total;
    h.reserved = (uint64_t)flags |
                 (g_ignore_files ? (uint64_t)AF_F_IGNORE : 0) |
                 (g_follow_links ? (uint64_t)AF_F_FOLLOW : 0);
    h.root_chk = af_checksum64(root, rl);
    h.block_index_chk = af_checksum64(block_meta, (size_t)block_meta_len);
    h.dirs_chk = af_checksum64(dirs_b.data, dirs_b.len);
    h.offsets_chk = af_checksum64(offs_b.data, offs_b.len);
    h.occ_chk = af_checksum64(occ_b.data, occ_b.len);
    if (total > SIZE_MAX) goto done;

    if (!mkdir_parents(index_path)) {
        fprintf(stderr, "atfind: cannot create cache directory for %s\n", index_path);
        goto done;
    }
    char *tmp_path = NULL;
    int fd = open_tmp_file(index_path, &tmp_path);
    if (fd < 0) {
        fprintf(stderr, "atfind: cannot write index near %s: %s\n", index_path, strerror(errno));
        free(tmp_path);
        goto done;
    }
    int wok = write_all(fd, &h, sizeof h) &&
              write_all(fd, root, rl);
    uint64_t after_root = sizeof(AfHeader) + rl;
    if (wok && after_root < block_index_off)
        wok = write_zeros(fd, (size_t)(block_index_off - after_root));
    if (wok) wok = write_all(fd, block_meta, (size_t)block_meta_len);
    if (wok) wok = write_all(fd, dirs_b.data, dirs_b.len);
    if (wok && dirs_off + dirs_b.len < name_offsets_off)
        wok = write_zeros(fd, (size_t)(name_offsets_off - (dirs_off + dirs_b.len)));
    if (wok) wok = write_all(fd, offs_b.data, offs_b.len);
    if (wok && name_offsets_off + offs_b.len < occ_off)
        wok = write_zeros(fd, (size_t)(occ_off - (name_offsets_off + offs_b.len)));
    if (wok) wok = write_all(fd, occ_b.data, occ_b.len);
    if (wok && occ_off + occ_b.len < name_data_off)
        wok = write_zeros(fd, (size_t)(name_data_off - (occ_off + occ_b.len)));
    if (wok) wok = write_all(fd, name_data.data, name_data.len);
    if (wok && fsync(fd) != 0) wok = 0;
    if (close(fd) != 0) wok = 0;
    if (!wok) {
        fprintf(stderr, "atfind: failed writing index: %s\n", strerror(errno));
        unlink(tmp_path);
        free(tmp_path);
        goto done;
    }
    if (rename(tmp_path, index_path) != 0) {
        fprintf(stderr, "atfind: failed to install index: %s\n", strerror(errno));
        unlink(tmp_path);
        free(tmp_path);
        goto done;
    }
    fsync_parent_dir(index_path);
    free(tmp_path);

    if (!meta_write(index_path, &h, root, rl, bs.dirmeta, bs.ndirs) && !quiet)
        fprintf(stderr, "atfind: warning: could not write refresh metadata\n");

    clock_gettime(CLOCK_MONOTONIC, &ts1);
    uint64_t built_ms = (uint64_t)((ts1.tv_sec - ts0.tv_sec) * 1000 +
                                   (ts1.tv_nsec - ts0.tv_nsec) / 1000000);
    publish_status(index_path, &h, built_ms);
    if (!quiet) {
        const char *prof = flags ? (flags == AF_F_ZSTD_ALL ? ", zstd" : ", hybrid") : "";
        if (incremental) {
            fprintf(stderr,
                    "atfind: refreshed %" PRIu64 " entries, %" PRIu64 " unique names in %" PRIu64 " dirs "
                    "(%.2f MB%s, %" PRIu64 " ms, reused %" PRIu64 "/%" PRIu64 " dirs, skipped %" PRIu64 " unreadable dirs)\n",
                    h.entry_count, h.name_count, h.dir_count,
                    (double)total / (1024.0 * 1024.0), prof, built_ms,
                    reused_dirs, old_dirs, skipped_unreadable);
        } else {
            fprintf(stderr,
                    "atfind: indexed %" PRIu64 " entries, %" PRIu64 " unique names in %" PRIu64 " dirs "
                    "(%.2f MB%s, %" PRIu64 " ms, skipped %" PRIu64 " unreadable dirs)\n",
                    h.entry_count, h.name_count, h.dir_count,
                    (double)total / (1024.0 * 1024.0), prof, built_ms, skipped_unreadable);
        }
    }
    rc = 0;

done:
    if (rc != 0) fprintf(stderr, "atfind: index build failed\n");
    free(buf);
    free(order);
    free(remap);
    free(name_offsets);
    free(cursor);
    free(occ_arr);
    free(block_offsets);
    free(block_chks);
    free(block_meta);
    free(name_data.data);
    free(dirs_b.data);
    free(offs_b.data);
    free(occ_b.data);
    free(blk_raw.data);
    free(bs.name_pool.data);
    free(bs.names);
    free(bs.map);
    free(bs.occs);
    free(bs.dirs);
    free(bs.dirmeta);
    while (stack.n > 0) free(stack.v[--stack.n].path);
    free(stack.v);
    ignore_arena_free(&ig_arena);
    chain_arena_free(&chains);
    free(root);
    return rc;
}

/* ---------- CLI ---------- */

static const char *default_index_path(void) {
    const char *env = getenv("ATFIND_INDEX");
    if (!env || !*env) env = getenv("ATLAS_FIND_INDEX"); /* legacy name */
    if (env && *env) return env;
    const char *home = getenv("HOME");
    if (!home || !*home) home = "/tmp";
    const char *cache = getenv("XDG_CACHE_HOME");
    static char path[PATH_MAX];
    if (cache && *cache) {
        snprintf(path, sizeof path, "%s/atfind/index.bin", cache);
    } else {
        /* ATLAS constellation convention: prefer ~/.cache-mango when present. */
        struct stat st;
        snprintf(path, sizeof path, "%s/.cache-mango", home);
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
            snprintf(path, sizeof path, "%s/.cache-mango/atfind/index.bin", home);
        else
            snprintf(path, sizeof path, "%s/.cache/atfind/index.bin", home);
    }
    return path;
}

static int parse_type_arg(const char *v, uint16_t *mask) {
    uint16_t out = 0;
    const char *p = v;
    if (!p || !*p) return 0;
    while (*p) {
        const char *start = p;
        while (*p && *p != ',') p++;
        size_t len = (size_t)(p - start);
        if (len == 0) return 0;
        if (len == 1) {
            switch (start[0]) {
                case 'f': out |= (uint16_t)(1u << DT_REG); break;
                case 'd': out |= (uint16_t)(1u << DT_DIR); break;
                case 'l': out |= (uint16_t)(1u << DT_LNK); break;
                case 'p': out |= (uint16_t)(1u << DT_FIFO); break;
                case 's': out |= (uint16_t)(1u << DT_SOCK); break;
                case 'c': out |= (uint16_t)(1u << DT_CHR); break;
                case 'b': out |= (uint16_t)(1u << DT_BLK); break;
                case 'a': out = 0xFFFFu; break;
                default: return 0;
            }
        } else if (len == 4 && !strncmp(start, "file", 4)) {
            out |= (uint16_t)(1u << DT_REG);
        } else if ((len == 3 && !strncmp(start, "dir", 3)) ||
                   (len == 9 && !strncmp(start, "directory", 9))) {
            out |= (uint16_t)(1u << DT_DIR);
        } else if ((len == 4 && !strncmp(start, "link", 4)) ||
                   (len == 7 && !strncmp(start, "symlink", 7))) {
            out |= (uint16_t)(1u << DT_LNK);
        } else if (len == 4 && !strncmp(start, "fifo", 4)) {
            out |= (uint16_t)(1u << DT_FIFO);
        } else if ((len == 4 && !strncmp(start, "sock", 4)) ||
                   (len == 6 && !strncmp(start, "socket", 6))) {
            out |= (uint16_t)(1u << DT_SOCK);
        } else if (len == 4 && !strncmp(start, "char", 4)) {
            out |= (uint16_t)(1u << DT_CHR);
        } else if (len == 5 && !strncmp(start, "block", 5)) {
            out |= (uint16_t)(1u << DT_BLK);
        } else if ((len == 3 && !strncmp(start, "any", 3)) ||
                   (len == 3 && !strncmp(start, "all", 3))) {
            out = 0xFFFFu;
        } else {
            return 0;
        }
        if (*p == ',') {
            p++;
            if (!*p) return 0;
        }
    }
    *mask = out ? out : 0xFFFFu;
    return 1;
}

static void usage(FILE *out) {
    fprintf(out,
        "atfind 0.8.0 — ATLAS constellation file index\n"
        "\n"
        "Usage:\n"
        "  atfind [OPTIONS] PATTERN\n"
        "  atfind --build [DIRECTORY]\n"
        "  atfind --refresh [DIRECTORY]\n"
        "  atfind --status [--json]\n"
        "  atfind --session [--index FILE]\n"
        "\n"
        "Query options:\n"
        "  -i, --ignore-case     Case-insensitive match\n"
        "  -s, --case-sensitive  Case-sensitive match\n"
        "  -e, --exact           Match the full file name (binary-searched dictionary)\n"
        "  -r, --regex           POSIX extended regex (basename, or full path with --path)\n"
        "  -p, --path            Match against the full path instead of the basename\n"
        "  -t, --type TYPES      Filter by type: f file, d dir, l link, p fifo, s socket,\n"
        "                        c char, b block, a any (comma-separated or repeated)\n"
        "      --count           Print only the number of matches\n"
        "      --json            Print results as a JSON array\n"
        "  -0, --null            Terminate paths with NUL (for xargs -0)\n"
        "  -l, --limit N         Stop after N matches (0 = unlimited)\n"
        "  -E, --exclude GLOB    Exclude matches (basename glob; '/' matches full path)\n"
        "  -d, --maxdepth N      Stop below depth N (root children are depth 1)\n"
        "      --size SPEC       Filter by size: [+|-]N[c|k|M|G|T] (direct walk)\n"
        "      --mtime SPEC      Filter by age: +N older / -N newer, suffix s|m|h|d|w\n"
        "                        (bare N = days); direct walk\n"
        "      --perm SPEC       Filter by permission bits: MODE exact, -MODE all,\n"
        "                        /MODE any (octal; direct walk)\n"
        "      --ignore          Respect .gitignore/.ignore/.fdignore and skip dotfiles\n"
        "      --no-ignore       Disable ignore rules (override an --ignore index)\n"
        "      --hidden          Include dotfiles when --ignore is active\n"
        "  -L, --follow          Follow symlinked directories (loop-safe; direct walk\n"
        "                        unless the index was built with --follow)\n"
        "      --in DIR          Scope the query to DIR and its subtree (falls back\n"
        "                        to a direct walk when DIR is not indexed)\n"
        "      --no-index        Walk the directory tree directly\n"
        "      --index FILE      Use FILE instead of the default index\n"
        "      --root DIR        Root for direct walks / fallback\n"
        "      --session         Persistent JSON-lines stdin/stdout session for the\n"
        "                        future ATLAS file browser (same index, no daemon)\n"
        "      --profile NAME    Build profile: fast (raw), hybrid (zstd dirs+occ),\n"
        "                        compact (zstd all); default hybrid\n"
        "  -q, --quiet           Less output while building\n"
        "  -h, --help            Show this help\n"
        "  -v, --version         Print version\n"
        "\n"
        "Index maintenance:\n"
        "  --build, --rebuild    Full rebuild of the index\n"
        "  --refresh             Rebuild incrementally from per-directory mtimes;\n"
        "                        falls back to a full build when no sidecar exists\n"
        "                        (ignore/follow indexes rebuild fully, keeping filters)\n"
        "\n"
        "Index:\n"
        "  Default index: $ATFIND_INDEX (legacy ATLAS_FIND_INDEX) or\n"
        "                 $XDG_CACHE_HOME/atfind/index.bin or\n"
        "                 ~/.cache-mango/atfind/index.bin (if ~/.cache-mango exists) or\n"
        "                 ~/.cache/atfind/index.bin\n"
        "\n"
        "Patterns match the basename by default (use --path for full paths).\n"
        "Wildcards:  *  ?  [abc]  [a-z]  [!abc]\n"
        "Without wildcards or --regex, the pattern is a substring (smart-case:\n"
        "case-insensitive unless the pattern contains uppercase).\n");
}

static void print_json_string(FILE *out, const char *s) {
    fputc('"', out);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
            case '"': fputs("\\\"", out); break;
            case '\\': fputs("\\\\", out); break;
            case '\n': fputs("\\n", out); break;
            case '\r': fputs("\\r", out); break;
            case '\t': fputs("\\t", out); break;
            default:
                if (*p < 0x20) fprintf(out, "\\u%04x", *p);
                else fputc(*p, out);
        }
    }
    fputc('"', out);
}

static int status_cmd(const char *index_path, int json) {
    AfIndex ix;
    if (!index_open(index_path, &ix)) {
        if (json) {
            printf("{\"node\":\"atfind\",\"index\":");
            print_json_string(stdout, index_path);
            printf(",\"present\":false}\n");
        } else {
            printf("atfind: no valid index at %s\n", index_path);
        }
        return 1;
    }
    if (json) {
        printf("{\"node\":\"atfind\",\"format\":%u,\"profile\":\"%s\",\"compressed\":%s,\"present\":true,\"index\":", AF_VERSION, profile_name(ix.flags), (ix.flags & AF_F_ZSTD_ALL) ? "true" : "false");
        print_json_string(stdout, index_path);
        printf(",\"entries\":%" PRIu64 ",\"dirs\":%" PRIu64 ",\"names\":%" PRIu64
               ",\"blocks\":%" PRIu64 ",\"bytes\":%zu,\"generation\":%" PRIu64 ",\"root\":",
               ix.h->entry_count, ix.h->dir_count, ix.h->name_count, ix.h->block_count,
               ix.size, ix.h->generation);
        char *root = strndup(ix.root, ix.h->root_len);
        if (root) { print_json_string(stdout, root); free(root); }
        else print_json_string(stdout, "");
        printf("}\n");
    } else {
        char *root = strndup(ix.root, ix.h->root_len);
        printf("index:   %s\nroot:    %s\nprofile: %s\nentries: %" PRIu64 "\ndirs:    %" PRIu64
               "\nnames:   %" PRIu64 "\nblocks:  %" PRIu64 "\nsize:    %.2f MB\ngenerated: %" PRIu64 "\n",
               index_path, root ? root : "?", profile_name(ix.flags), ix.h->entry_count, ix.h->dir_count,
               ix.h->name_count, ix.h->block_count,
               (double)ix.size / (1024.0 * 1024.0), ix.h->generation);
        free(root);
    }
    index_close(&ix);
    return 0;
}

/* ---------- future file-browser interface: --session (JSON lines) ---------- */

#define AF_SESSION_LIST_MAX 100000u
#define AF_SESSION_ADJ_MAX_ENTRIES (4u * 1024u * 1024u)
#define AF_SESSION_ADJ_MAX_DIRS (1u * 1024u * 1024u)
#define AF_SESSION_LINE_MAX 65536u

static char dtype_letter(unsigned char dt) {
    switch (dt) {
        case DT_REG: return 'f';
        case DT_DIR: return 'd';
        case DT_LNK: return 'l';
        case DT_FIFO: return 'p';
        case DT_SOCK: return 's';
        case DT_CHR: return 'c';
        case DT_BLK: return 'b';
        default: return '?';
    }
}

typedef struct {
    uint32_t *off;    /* dir_count + 1 */
    uint32_t *nid;    /* entry_count: name ids grouped by parent dir */
    uint8_t *type;    /* entry_count: d_type values */
    int state;        /* 0 unbuilt, 1 ready, 2 unavailable */
} EntryAdj;

static void entry_adj_free(EntryAdj *a) {
    if (!a) return;
    free(a->off);
    free(a->nid);
    free(a->type);
    memset(a, 0, sizeof *a);
}

/* Build a per-directory adjacency of all entries from the occurrence table.
 * Entries in each directory stay in ascending name-id (bytewise sorted) order. */
static int entry_adj_build(AfIndex *ix, EntryAdj *a) {
    if (a->state == 1) return 1;
    if (a->state == 2) return 0;
    memset(a, 0, sizeof *a);
    a->state = 2;
    const AfHeader *h = ix->h;
    if (h->entry_count > AF_SESSION_ADJ_MAX_ENTRIES ||
        h->dir_count > AF_SESSION_ADJ_MAX_DIRS) return 0;
    uint32_t nd = (uint32_t)h->dir_count;
    uint32_t ne = (uint32_t)h->entry_count;
    if (!nd || !ne) return 0;
    if (!index_ensure_offsets(ix) || !index_ensure_occ(ix)) return 0;
    uint32_t *off = calloc((size_t)nd + 1, sizeof *off);
    if (!off) return 0;
    for (uint32_t nid = 0; nid < h->name_count; nid++) {
        uint32_t s0 = ix->name_offsets[nid];
        uint32_t e0 = ix->name_offsets[nid + 1];
        if (s0 > e0 || e0 > ne) { free(off); return 0; }
        for (uint32_t k = s0; k < e0; k++) {
            uint32_t did = ix->occ[k] >> 4;
            if (did >= nd) { free(off); return 0; }
            off[did + 1]++;
        }
    }
    for (uint32_t i = 0; i < nd; i++) {
        if (off[i + 1] > UINT32_MAX - off[i]) { free(off); return 0; }
        off[i + 1] += off[i];
    }
    if (off[nd] != ne) { free(off); return 0; }
    uint32_t *nids = malloc((size_t)ne * sizeof *nids);
    uint8_t *types = malloc((size_t)ne);
    uint32_t *cur = malloc((size_t)nd * sizeof *cur);
    if (!nids || !types || !cur) { free(off); free(nids); free(types); free(cur); return 0; }
    memcpy(cur, off, (size_t)nd * sizeof *cur);
    for (uint32_t nid = 0; nid < h->name_count; nid++) {
        uint32_t s0 = ix->name_offsets[nid];
        uint32_t e0 = ix->name_offsets[nid + 1];
        for (uint32_t k = s0; k < e0; k++) {
            uint32_t packed = ix->occ[k];
            uint32_t did = packed >> 4;
            uint32_t pos = cur[did]++;
            nids[pos] = nid;
            types[pos] = (uint8_t)(packed & 0x0Fu);
        }
    }
    free(cur);
    a->off = off;
    a->nid = nids;
    a->type = types;
    a->state = 1;
    return 1;
}

typedef struct {
    char *index_path;
    const char *root_opt;
    int no_index;
    AfIndex ix;
    int have_index;
    char *ix_root;
    DirAdj dir_adj;
    int dir_adj_ready;
    EntryAdj entries;
} Session;

typedef struct {
    char *key;
    int type;      /* 's' string, 'i' integer, 'b' bool, 'a' string array */
    char *s;
    int64_t i;
    int b;
    char **arr;
    size_t narr;
} JField;

typedef struct {
    JField *f;
    size_t n, cap;
} JObj;

static void jobj_free(JObj *o) {
    if (!o) return;
    for (size_t i = 0; i < o->n; i++) {
        free(o->f[i].key);
        free(o->f[i].s);
        for (size_t j = 0; j < o->f[i].narr; j++) free(o->f[i].arr[j]);
        free(o->f[i].arr);
    }
    free(o->f);
    memset(o, 0, sizeof *o);
}

static void jp_ws(const char **pp) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    *pp = p;
}

static int jp_hex4(const char **pp, uint32_t *out) {
    const char *p = *pp;
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        unsigned char c = (unsigned char)p[i];
        uint32_t d;
        if (c >= '0' && c <= '9') d = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (uint32_t)(c - 'A' + 10);
        else return 0;
        v = (v << 4) | d;
    }
    *pp = p + 4;
    *out = v;
    return 1;
}

static int jp_string(const char **pp, char **out) {
    const char *p = *pp;
    if (*p != '"') return 0;
    p++;
    size_t cap = strlen(p) + 1;
    if (cap < 32) cap = 32;
    char *buf = malloc(cap);
    if (!buf) return 0;
    size_t len = 0;
    int ok = 0;
    for (;;) {
        unsigned char c = (unsigned char)*p;
        if (c == 0) goto fail;
        if (c == '"') { p++; break; }
        if (c < 0x20) goto fail;
        if (len + 5 >= cap) {
            if (cap > SIZE_MAX / 2) goto fail;
            size_t ncap = cap * 2;
            char *nb = realloc(buf, ncap);
            if (!nb) goto fail;
            buf = nb;
            cap = ncap;
        }
        if (c != '\\') { buf[len++] = (char)c; p++; continue; }
        p++;
        c = (unsigned char)*p;
        if (c == 0) goto fail;
        switch (c) {
            case '"': buf[len++] = '"'; p++; break;
            case '\\': buf[len++] = '\\'; p++; break;
            case '/': buf[len++] = '/'; p++; break;
            case 'b': buf[len++] = '\b'; p++; break;
            case 'f': buf[len++] = '\f'; p++; break;
            case 'n': buf[len++] = '\n'; p++; break;
            case 'r': buf[len++] = '\r'; p++; break;
            case 't': buf[len++] = '\t'; p++; break;
            case 'u': {
                p++;
                uint32_t cp = 0;
                if (!jp_hex4(&p, &cp)) goto fail;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (p[0] != '\\' || p[1] != 'u') goto fail;
                    p += 2;
                    uint32_t lo = 0;
                    if (!jp_hex4(&p, &lo) || lo < 0xDC00 || lo > 0xDFFF) goto fail;
                    cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    goto fail;
                }
                if (cp < 0x80) {
                    buf[len++] = (char)cp;
                } else if (cp < 0x800) {
                    buf[len++] = (char)(0xC0 | (cp >> 6));
                    buf[len++] = (char)(0x80 | (cp & 0x3F));
                } else if (cp < 0x10000) {
                    buf[len++] = (char)(0xE0 | (cp >> 12));
                    buf[len++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    buf[len++] = (char)(0x80 | (cp & 0x3F));
                } else {
                    buf[len++] = (char)(0xF0 | (cp >> 18));
                    buf[len++] = (char)(0x80 | ((cp >> 12) & 0x3F));
                    buf[len++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    buf[len++] = (char)(0x80 | (cp & 0x3F));
                }
                break;
            }
            default: goto fail;
        }
    }
    buf[len] = 0;
    *out = buf;
    *pp = p;
    ok = 1;
    return ok;
fail:
    free(buf);
    return 0;
}

static int jp_value(const char **pp, JField *f) {
    jp_ws(pp);
    const char *p = *pp;
    if (*p == '"') {
        f->type = 's';
        if (!jp_string(pp, &f->s)) return 0;
        return 1;
    }
    if (*p == '[') {
        f->type = 'a';
        p++;
        for (;;) {
            jp_ws(&p);
            if (*p == ']') { p++; break; }
            if (!*p) return 0;
            char *item = NULL;
            if (!jp_string(&p, &item)) return 0;
            if (f->narr >= 128) { free(item); return 0; }
            char **na = realloc(f->arr, (f->narr + 1) * sizeof *na);
            if (!na) { free(item); return 0; }
            f->arr = na;
            f->arr[f->narr++] = item;
            jp_ws(&p);
            if (*p == ',') { p++; continue; }
            if (*p == ']') { p++; break; }
            return 0;
        }
        *pp = p;
        return 1;
    }
    if (*p == 't' && !strncmp(p, "true", 4)) {
        f->type = 'b'; f->b = 1; *pp = p + 4; return 1;
    }
    if (*p == 'f' && !strncmp(p, "false", 5)) {
        f->type = 'b'; f->b = 0; *pp = p + 5; return 1;
    }
    if (*p == 'n' && !strncmp(p, "null", 4)) {
        f->type = 'n'; *pp = p + 4; return 1;
    }
    if (*p == '-' || (*p >= '0' && *p <= '9')) {
        errno = 0;
        char *end = NULL;
        long long v = strtoll(p, &end, 10);
        if (errno != 0 || end == p) return 0;
        if (*end == '.' || *end == 'e' || *end == 'E') return 0;
        f->type = 'i';
        f->i = (int64_t)v;
        *pp = end;
        return 1;
    }
    return 0;
}

static void jfield_free(JField *f) {
    free(f->key);
    free(f->s);
    for (size_t j = 0; j < f->narr; j++) free(f->arr[j]);
    free(f->arr);
    memset(f, 0, sizeof *f);
}

static int jobj_parse(const char *line, JObj *o) {
    memset(o, 0, sizeof *o);
    const char *p = line;
    jp_ws(&p);
    if (*p != '{') return 0;
    p++;
    jp_ws(&p);
    if (*p == '}') {
        p++;
        jp_ws(&p);
        return *p == 0;
    }
    for (;;) {
        JField f;
        memset(&f, 0, sizeof f);
        jp_ws(&p);
        if (*p != '"' || !jp_string(&p, &f.key)) { jfield_free(&f); goto fail; }
        jp_ws(&p);
        if (*p != ':') { jfield_free(&f); goto fail; }
        p++;
        jp_ws(&p);
        if (!jp_value(&p, &f)) { jfield_free(&f); goto fail; }
        if (o->n == o->cap) {
            size_t ncap = o->cap ? o->cap * 2 : 8;
            if (ncap > 256) { jfield_free(&f); goto fail; }
            JField *nf = realloc(o->f, ncap * sizeof *nf);
            if (!nf) { jfield_free(&f); goto fail; }
            o->f = nf;
            o->cap = ncap;
        }
        o->f[o->n++] = f;
        jp_ws(&p);
        if (*p == ',') { p++; continue; }
        if (*p == '}') { p++; break; }
        goto fail;
    }
    jp_ws(&p);
    if (*p != 0) goto fail;
    return 1;
fail:
    jobj_free(o);
    return 0;
}

static JField *jget(JObj *o, const char *key) {
    for (size_t i = 0; i < o->n; i++)
        if (!strcmp(o->f[i].key, key)) return &o->f[i];
    return NULL;
}

/* 1 = present and valid, 0 = absent, -1 = wrong type */
static int jf_str(JObj *o, const char *key, const char **out) {
    JField *f = jget(o, key);
    if (!f) return 0;
    if (f->type != 's') return -1;
    *out = f->s;
    return 1;
}

static int jf_int(JObj *o, const char *key, int64_t *out) {
    JField *f = jget(o, key);
    if (!f) return 0;
    if (f->type != 'i') return -1;
    *out = f->i;
    return 1;
}

static int jf_bool(JObj *o, const char *key, int *out) {
    JField *f = jget(o, key);
    if (!f) return 0;
    if (f->type != 'b') return -1;
    *out = f->b;
    return 1;
}

static void session_reply_error(const char *msg) {
    fputs("{\"ok\":false,\"error\":", stdout);
    print_json_string(stdout, msg);
    fputs("}\n", stdout);
    fflush(stdout);
}

static void session_unload(Session *s) {
    if (s->have_index) index_close(&s->ix);
    s->have_index = 0;
    dir_adj_free(&s->dir_adj);
    s->dir_adj_ready = 0;
    entry_adj_free(&s->entries);
    free(s->ix_root);
    s->ix_root = NULL;
}

static void session_load(Session *s) {
    session_unload(s);
    if (s->no_index) return;
    if (index_open(s->index_path, &s->ix)) {
        s->ix_root = strndup(s->ix.root, s->ix.h->root_len);
        if (!s->ix_root) { index_close(&s->ix); return; }
        s->have_index = 1;
    }
}

static int session_ensure_dir_adj(Session *s) {
    if (!s->have_index) return 0;
    if (s->dir_adj_ready) return 1;
    if (!dir_adj_build(&s->ix, &s->dir_adj)) return 0;
    s->dir_adj_ready = 1;
    return 1;
}

typedef struct {
    char *name;
    char *path;
    char type;
} ListEnt;

static void list_ents_free(ListEnt *ents, size_t n) {
    if (!ents) return;
    for (size_t i = 0; i < n; i++) { free(ents[i].name); free(ents[i].path); }
    free(ents);
}

static const char *session_walk_root(Session *s) {
    if (s->root_opt) return s->root_opt;
    if (s->have_index && s->ix_root) return s->ix_root;
    const char *home = getenv("HOME");
    return home ? home : ".";
}

static int list_ent_cmp(const void *a, const void *b) {
    const ListEnt *ea = a, *eb = b;
    return strcmp(ea->name, eb->name);
}

static int fs_list_dir(const char *dir, uint64_t limit, char **canon_out,
                       ListEnt **ents_out, size_t *n_out, int *trunc_out) {
    *canon_out = NULL; *ents_out = NULL; *n_out = 0; *trunc_out = 0;
    char *canon = realpath(dir, NULL);
    if (!canon) return 0;
    if (strlen(canon) > AF_MAX_PATH) { free(canon); return 0; }
    int fd = open(canon, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) { free(canon); return 0; }
    size_t cap = 64, n = 0;
    ListEnt *ents = malloc(cap * sizeof *ents);
    if (!ents) { close(fd); free(canon); return 0; }
    uint64_t hard = AF_SESSION_LIST_MAX;
    uint64_t keep = limit > 0 && limit < hard ? limit : hard;
    char *buf = malloc(65536);
    if (!buf) { close(fd); free(canon); free(ents); return 0; }
    int more = 0;
    for (;;) {
        long r = syscall(SYS_getdents64, fd, buf, 65536);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r == 0) break;
        long pos = 0;
        while (pos < r) {
            if ((size_t)(r - pos) < offsetof(struct af_dirent64, d_name)) break;
            struct af_dirent64 *de = (struct af_dirent64 *)(buf + pos);
            if (de->d_reclen < offsetof(struct af_dirent64, d_name) + 1 ||
                de->d_reclen > (unsigned long)(r - pos)) break;
            size_t maxn = de->d_reclen - offsetof(struct af_dirent64, d_name);
            size_t nlen = strnlen(de->d_name, maxn);
            if (nlen < maxn && nlen > 0 && !(nlen == 1 && de->d_name[0] == '.') &&
                !(nlen == 2 && de->d_name[0] == '.' && de->d_name[1] == '.')) {
                if (n >= keep) { more = 1; break; }
                unsigned char dt = de->d_type;
                if (dt == DT_UNKNOWN) {
                    struct stat st;
                    if (fstatat(fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0)
                        dt = dtype_from_mode(st.st_mode);
                }
                char *path = NULL;
                if (join_path(canon, de->d_name, &path) && strlen(path) <= AF_MAX_PATH) {
                    char *nm = malloc(nlen + 1);
                    if (!nm) { free(path); break; }
                    memcpy(nm, de->d_name, nlen);
                    nm[nlen] = 0;
                    if (n == cap) {
                        size_t ncap = cap * 2;
                        ListEnt *ne = realloc(ents, ncap * sizeof *ne);
                        if (!ne) { free(nm); free(path); break; }
                        ents = ne; cap = ncap;
                    }
                    ents[n].name = nm;
                    ents[n].path = path;
                    ents[n].type = dtype_letter(dt);
                    n++;
                }
            }
            pos += de->d_reclen;
        }
        if (more) break;
    }
    free(buf);
    close(fd);
    /* Sort bytewise by name. */
    qsort(ents, n, sizeof *ents, list_ent_cmp);
    int truncated = more;
    if (limit > 0 && n > limit) {
        for (size_t i = (size_t)limit; i < n; i++) {
            free(ents[i].name); free(ents[i].path);
        }
        n = (size_t)limit;
        truncated = 1;
    } else if (n > AF_SESSION_LIST_MAX) {
        for (size_t i = AF_SESSION_LIST_MAX; i < n; i++) {
            free(ents[i].name); free(ents[i].path);
        }
        n = AF_SESSION_LIST_MAX;
        truncated = 1;
    }
    *canon_out = canon;
    *ents_out = ents;
    *n_out = n;
    *trunc_out = truncated;
    return 1;
}

static int session_cmd_list(Session *s, JObj *o) {
    const char *dir = NULL;
    int64_t limit = 0;
    int r = jf_str(o, "dir", &dir);
    if (r < 0) { session_reply_error("field 'dir' must be a string"); return 1; }
    r = jf_int(o, "limit", &limit);
    if (r < 0 || limit < 0) { session_reply_error("field 'limit' must be a non-negative integer"); return 1; }
    const char *want = dir ? dir : session_walk_root(s);

    char *canon = NULL;
    ListEnt *ents = NULL;
    size_t n = 0;
    int truncated = 0;
    const char *source = "filesystem";
    int listed = 0;

    if (s->have_index && session_ensure_dir_adj(s) && entry_adj_build(&s->ix, &s->entries)) {
        uint32_t did = 0;
        int rr = index_resolve_dir(&s->ix, &s->dir_adj, want, &did);
        if (rr == 1) {
            uint32_t nd = (uint32_t)s->ix.h->dir_count;
            uint32_t ne = (uint32_t)s->ix.h->entry_count;
            if (did < nd && s->entries.off[did] <= s->entries.off[did + 1] &&
                s->entries.off[did + 1] <= ne) {
                uint32_t begin = s->entries.off[did], end = s->entries.off[did + 1];
                uint64_t count = (uint64_t)(end - begin);
                uint64_t keep = (limit > 0 && (uint64_t)limit < AF_SESSION_LIST_MAX)
                                ? (uint64_t)limit : AF_SESSION_LIST_MAX;
                if (keep > count) keep = count;
                ents = malloc((keep ? keep : 1) * sizeof *ents);
                if (!ents) { session_reply_error("out of memory"); return 1; }
                char *pbuf = NULL;
                size_t pcap = 0;
                int ok = 1;
                for (uint64_t i = 0; i < keep; i++) {
                    uint32_t k = begin + (uint32_t)i;
                    uint32_t nid = s->entries.nid[k];
                    if (nid >= s->ix.h->name_count) { ok = 0; break; }
                    char nb[AF_MAX_NAME + 1];
                    size_t nl = 0;
                    if (!index_get_name(&s->ix, nid, nb, &nl)) { ok = 0; break; }
                    int plen = build_path_buf(&s->ix, did, nb, nl, &pbuf, &pcap);
                    if (plen < 0) { ok = 0; break; }
                    char *nm = malloc(nl + 1);
                    char *pp = strdup(pbuf);
                    if (!nm || !pp) { free(nm); free(pp); ok = 0; break; }
                    memcpy(nm, nb, nl + 1);
                    ents[i].name = nm;
                    ents[i].path = pp;
                    ents[i].type = dtype_letter(s->entries.type[k]);
                    n++;
                }
                free(pbuf);
                if (!ok) {
                    list_ents_free(ents, n);
                    ents = NULL;
                    session_reply_error("corrupt index entry data");
                    return 1;
                }
                {
                    int cached = 0;
                    char *ipath = dir_path_get(&s->ix, did, &cached);
                    if (ipath) {
                        canon = strdup(ipath);
                        if (!cached) free(ipath);
                    }
                }
                if (!canon) canon = realpath(want, NULL);
                if (!canon) canon = strdup(want);
                if (!canon) { list_ents_free(ents, n); session_reply_error("out of memory"); return 1; }
                truncated = count > keep;
                source = "index";
                listed = 1;
            }
        }
    }
    if (!listed) {
        if (!fs_list_dir(want, limit > 0 ? (uint64_t)limit : 0, &canon, &ents, &n, &truncated)) {
            session_reply_error("cannot list directory");
            return 1;
        }
        source = "filesystem";
    }

    fputs("{\"ok\":true,\"dir\":", stdout);
    print_json_string(stdout, canon ? canon : want);
    fputs(",\"source\":\"", stdout);
    fputs(source, stdout);
    fprintf(stdout, "\",\"count\":%zu,\"truncated\":%s,\"entries\":[",
            n, truncated ? "true" : "false");
    for (size_t i = 0; i < n; i++) {
        if (i) fputc(',', stdout);
        fputs("{\"name\":", stdout);
        print_json_string(stdout, ents[i].name);
        fputs(",\"path\":", stdout);
        print_json_string(stdout, ents[i].path);
        fputs(",\"type\":\"", stdout);
        fputc(ents[i].type, stdout);
        fputs("\"}", stdout);
    }
    fputs("]}\n", stdout);
    fflush(stdout);
    free(canon);
    list_ents_free(ents, n);
    return 1;
}

static int session_cmd_search(Session *s, JObj *o) {
    const char *pattern = NULL, *in_dir = NULL, *type_str = NULL;
    const char *size_str = NULL, *mtime_str = NULL, *perm_str = NULL;
    int64_t limit = 0, maxdepth = 0;
    int exact = 0, regex = 0, path = 0, icase = -1;
    int hidden = 0, ignore = 0, no_ignore = 0, follow = 0;
    int r;
    if ((r = jf_str(o, "pattern", &pattern)) <= 0) {
        session_reply_error(r == 0 ? "missing 'pattern'" : "field 'pattern' must be a string");
        return 1;
    }
    if (!pattern[0]) { session_reply_error("empty 'pattern'"); return 1; }
    if (strlen(pattern) > 4096) { session_reply_error("'pattern' too long"); return 1; }
    if ((r = jf_str(o, "in", &in_dir)) < 0) { session_reply_error("field 'in' must be a string"); return 1; }
    if ((r = jf_str(o, "type", &type_str)) < 0) { session_reply_error("field 'type' must be a string"); return 1; }
    if ((r = jf_str(o, "size", &size_str)) < 0) { session_reply_error("field 'size' must be a string"); return 1; }
    if ((r = jf_str(o, "mtime", &mtime_str)) < 0) { session_reply_error("field 'mtime' must be a string"); return 1; }
    if ((r = jf_str(o, "perm", &perm_str)) < 0) { session_reply_error("field 'perm' must be a string"); return 1; }
    if ((r = jf_int(o, "limit", &limit)) < 0 || limit < 0) {
        session_reply_error("field 'limit' must be a non-negative integer"); return 1;
    }
    if ((r = jf_int(o, "maxdepth", &maxdepth)) < 0 || maxdepth < 0 || maxdepth > UINT32_MAX) {
        session_reply_error("field 'maxdepth' must be a non-negative 32-bit integer"); return 1;
    }
    int has_maxdepth_req = (r == 1);
    if ((r = jf_bool(o, "exact", &exact)) < 0) { session_reply_error("field 'exact' must be a boolean"); return 1; }
    if ((r = jf_bool(o, "regex", &regex)) < 0) { session_reply_error("field 'regex' must be a boolean"); return 1; }
    if ((r = jf_bool(o, "path", &path)) < 0) { session_reply_error("field 'path' must be a boolean"); return 1; }
    if ((r = jf_bool(o, "ignore_case", &icase)) < 0) { session_reply_error("field 'ignore_case' must be a boolean"); return 1; }
    if ((r = jf_bool(o, "hidden", &hidden)) < 0) { session_reply_error("field 'hidden' must be a boolean"); return 1; }
    if ((r = jf_bool(o, "ignore", &ignore)) < 0) { session_reply_error("field 'ignore' must be a boolean"); return 1; }
    if ((r = jf_bool(o, "no_ignore", &no_ignore)) < 0) { session_reply_error("field 'no_ignore' must be a boolean"); return 1; }
    if ((r = jf_bool(o, "follow", &follow)) < 0) { session_reply_error("field 'follow' must be a boolean"); return 1; }
    if (regex && exact) { session_reply_error("'exact' and 'regex' are incompatible"); return 1; }
    if (path && exact) { session_reply_error("'exact' and 'path' are incompatible"); return 1; }
    if (in_dir) {
        struct stat st;
        if (!in_dir[0] || stat(in_dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
            session_reply_error("'in' is not a directory");
            return 1;
        }
    }

    uint16_t type_mask = 0xFFFFu;
    if (type_str && !parse_type_arg(type_str, &type_mask)) {
        session_reply_error("invalid 'type'");
        return 1;
    }
    int has_size = 0, size_op = 0, has_mtime = 0, mtime_op = 0, has_perm = 0, perm_op = 0;
    uint64_t size_val = 0;
    int64_t mtime_age = 0;
    uint32_t perm_mode = 0;
    if (size_str && !parse_size_filter(size_str, &size_op, &size_val)) {
        session_reply_error("invalid 'size'"); return 1;
    }
    if (size_str) has_size = 1;
    if (mtime_str && !parse_mtime_filter(mtime_str, &mtime_op, &mtime_age)) {
        session_reply_error("invalid 'mtime'"); return 1;
    }
    if (mtime_str) has_mtime = 1;
    if (perm_str && !parse_perm_filter(perm_str, &perm_op, &perm_mode)) {
        session_reply_error("invalid 'perm'"); return 1;
    }
    if (perm_str) has_perm = 1;
    JField *excl = jget(o, "exclude");
    if (excl && excl->type != 'a') { session_reply_error("field 'exclude' must be an array of strings"); return 1; }
    if (excl && excl->narr > 64) { session_reply_error("too many 'exclude' patterns (max 64)"); return 1; }
    for (size_t i = 0; excl && i < excl->narr; i++) {
        if (!excl->arr[i][0]) { session_reply_error("empty exclude pattern"); return 1; }
    }

    if (icase < 0) {
        if (exact) icase = 0;
        else {
            icase = 1;
            for (const unsigned char *q = (const unsigned char *)pattern; *q; q++) {
                if (regex && *q == '\\' && q[1]) { q++; continue; }
                if (*q >= 'A' && *q <= 'Z') { icase = 0; break; }
            }
        }
    }
    Matcher m;
    if (!matcher_init(&m, pattern, icase, exact, regex, path)) {
        session_reply_error("invalid regex");
        return 1;
    }
    for (size_t i = 0; excl && i < excl->narr; i++) {
        if (!matcher_add_exclude(&m, excl->arr[i])) {
            matcher_free(&m);
            session_reply_error("invalid exclude pattern");
            return 1;
        }
    }
    m.type_mask = type_mask;
    if (has_maxdepth_req) { m.has_maxdepth = 1; m.maxdepth = (uint32_t)maxdepth; }
    m.has_size = has_size; m.size_op = size_op; m.size_val = size_val;
    m.has_mtime = has_mtime; m.mtime_op = mtime_op; m.mtime_age = mtime_age;
    m.has_perm = has_perm; m.perm_op = perm_op; m.perm_mode = perm_mode;

    /* Fresh traversal globals per request (one request at a time). */
    g_ignore_files = ignore ? 1 : 0;
    g_include_hidden = hidden ? 1 : 0;
    g_follow_links = follow ? 1 : 0;
    g_ignore_explicit = (ignore || no_ignore) ? 1 : 0;
    if (no_ignore) g_ignore_files = 0;
    g_follow_explicit = 0;

    int meta_filters = matcher_has_meta(&m);
    uint32_t idx_flags = s->have_index ? s->ix.flags : 0;
    int idx_ignore = s->have_index && (idx_flags & AF_F_IGNORE);
    int idx_follow = s->have_index && (idx_flags & AF_F_FOLLOW);
    int force_walk = meta_filters || g_ignore_files ||
                     (g_include_hidden && idx_ignore) ||
                     (g_ignore_explicit && !g_ignore_files && idx_ignore) ||
                     (g_follow_links && !idx_follow) ||
                     !s->have_index || s->no_index;

    char *scope = NULL; /* uint8_t mask, held in char* for cleanup simplicity */
    uint32_t depth_base = 0;
    if (!force_walk && in_dir) {
        if (!session_ensure_dir_adj(s)) {
            matcher_free(&m);
            session_reply_error("corrupt index directory table");
            return 1;
        }
        uint32_t did = 0;
        int rr = index_resolve_dir(&s->ix, &s->dir_adj, in_dir, &did);
        if (rr == 0) {
            force_walk = 1;
        } else if (rr < 0) {
            matcher_free(&m);
            session_reply_error("corrupt index directory table");
            return 1;
        } else if (did != s->ix.h->root_id) {
            uint8_t *mark = NULL;
            if (index_scope_mark(&s->ix, &s->dir_adj, did, &mark) != 0) {
                matcher_free(&m);
                session_reply_error("cannot scope index query");
                return 1;
            }
            scope = (char *)mark;
            if (m.has_maxdepth) {
                if (!index_ensure_depths(&s->ix) || did >= s->ix.h->dir_count) {
                    free(scope);
                    matcher_free(&m);
                    session_reply_error("corrupt index directory table");
                    return 1;
                }
                depth_base = s->ix.dir_depths[did];
            }
        }
    }

    char *captured = NULL;
    size_t captured_len = 0;
    FILE *mem = open_memstream(&captured, &captured_len);
    if (!mem) {
        free(scope);
        matcher_free(&m);
        session_reply_error("out of memory");
        return 1;
    }
    Emit e;
    memset(&e, 0, sizeof e);
    e.json = 1;
    e.limit = (uint64_t)limit;
    e.out = mem;
    const char *source = "walk";
    int rc = 0;
    e.depth_base = depth_base;
    if (!force_walk) {
        e.dir_scope = (const uint8_t *)scope;
        source = "index";
        rc = query_open_index(&s->ix, &m, &e);
    } else {
        const char *root = in_dir ? in_dir : session_walk_root(s);
        if (force_walk && s->have_index) {
            if (idx_ignore && !g_ignore_explicit) g_ignore_files = 1;
            if (idx_follow && !g_follow_explicit) g_follow_links = 1;
        }
        rc = direct_walk(root, &m, &e);
        source = "walk";
    }
    uint64_t count = e.count;
    fclose(mem);
    free(scope);
    matcher_free(&m);
    if (rc != 0) {
        free(captured);
        session_reply_error(source[0] == 'i' ? "index query failed" : "directory walk failed");
        return 1;
    }
    fputs("{\"ok\":true,\"count\":", stdout);
    fprintf(stdout, "%" PRIu64, count);
    fputs(",\"source\":\"", stdout);
    fputs(source, stdout);
    fputs("\",\"results\":", stdout);
    if (captured) {
        for (size_t i = 0; i < captured_len; i++) {
            char c = captured[i];
            fputc(c == '\n' ? ' ' : c, stdout);
        }
    } else {
        fputs("[]", stdout);
    }
    fputs("}\n", stdout);
    fflush(stdout);
    free(captured);
    return 1;
}

static int session_cmd_info(Session *s) {
    fputs("{\"ok\":true,\"version\":\"0.8.0\",\"index\":", stdout);
    print_json_string(stdout, s->index_path);
    fprintf(stdout, ",\"present\":%s", s->have_index ? "true" : "false");
    if (s->have_index) {
        const AfHeader *h = s->ix.h;
        fprintf(stdout, ",\"format\":%u,\"profile\":\"%s\",\"entries\":%" PRIu64
                ",\"dirs\":%" PRIu64 ",\"names\":%" PRIu64 ",\"blocks\":%" PRIu64
                ",\"bytes\":%zu,\"ignore\":%s,\"follow\":%s,\"root\":",
                AF_VERSION, profile_name(s->ix.flags), h->entry_count, h->dir_count,
                h->name_count, h->block_count, s->ix.size,
                (s->ix.flags & AF_F_IGNORE) ? "true" : "false",
                (s->ix.flags & AF_F_FOLLOW) ? "true" : "false");
        print_json_string(stdout, s->ix_root ? s->ix_root : "");
    }
    fputs("}\n", stdout);
    fflush(stdout);
    return 1;
}

/* Returns 1 to continue, 0 to stop the session. */
static int session_handle_line(Session *s, const char *line) {
    JObj o;
    if (!jobj_parse(line, &o)) {
        session_reply_error("invalid request");
        return 1;
    }
    const char *op = NULL;
    JField *opf = jget(&o, "op");
    if (!opf || opf->type != 's') {
        jobj_free(&o);
        session_reply_error("missing 'op'");
        return 1;
    }
    op = opf->s;
    if (!strcmp(op, "ping")) {
        fputs("{\"ok\":true,\"pong\":true,\"version\":\"0.8.0\"}\n", stdout);
        fflush(stdout);
    } else if (!strcmp(op, "info")) {
        session_cmd_info(s);
    } else if (!strcmp(op, "reload")) {
        session_load(s);
        fputs("{\"ok\":true,\"present\":", stdout);
        fputs(s->have_index ? "true" : "false", stdout);
        fputs("}\n", stdout);
        fflush(stdout);
    } else if (!strcmp(op, "list")) {
        session_cmd_list(s, &o);
    } else if (!strcmp(op, "search")) {
        session_cmd_search(s, &o);
    } else if (!strcmp(op, "quit") || !strcmp(op, "exit")) {
        fputs("{\"ok\":true,\"bye\":true}\n", stdout);
        fflush(stdout);
        jobj_free(&o);
        return 0;
    } else {
        session_reply_error("unknown op");
    }
    jobj_free(&o);
    return 1;
}

static int session_main(const char *index_path, const char *root_opt, int no_index) {
    Session s;
    memset(&s, 0, sizeof s);
    s.index_path = strdup(index_path);
    if (!s.index_path) { fprintf(stderr, "atfind: out of memory\n"); return 1; }
    s.root_opt = root_opt;
    s.no_index = no_index;
    session_load(&s);

    char buf[AF_SESSION_LINE_MAX + 1];
    int rc = 0;
    for (;;) {
        if (!fgets(buf, sizeof buf, stdin)) break;
        size_t len = strlen(buf);
        if (len == sizeof buf - 1 && buf[len - 1] != '\n') {
            int c;
            while ((c = getchar()) != EOF && c != '\n') {}
            session_reply_error("request too long");
            if (c == EOF) break;
            continue;
        }
        while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) buf[--len] = 0;
        size_t start = 0;
        while (buf[start] == ' ' || buf[start] == '\t') start++;
        if (buf[start] == 0) continue;
        if (!session_handle_line(&s, buf + start)) break;
    }
    session_unload(&s);
    free(s.index_path);
    return rc;
}

int main(int argc, char **argv) {
    int mode_build = 0, mode_refresh = 0, mode_status = 0, mode_session = 0;
    int profile_explicit = 0;
    int icase = -1, exact = 0, count_only = 0, json = 0, no_index = 0, quiet = 0;
    int regex_mode = 0, path_mode = 0, null_out = 0;
    uint64_t limit = 0;
    uint16_t type_mask = 0xFFFFu;
    int type_seen = 0;
    const char *excl_args[64];
    int nexcl_args = 0;
    int has_maxdepth = 0;
    uint32_t maxdepth = 0;
    int has_size = 0, size_op = 0;
    uint64_t size_val = 0;
    int has_mtime = 0, mtime_op = 0;
    int64_t mtime_age = 0;
    int has_perm = 0, perm_op = 0;
    uint32_t perm_mode = 0;
    const char *index_path = NULL;
    const char *root_opt = NULL;
    const char *in_dir = NULL;
    const char *pattern = NULL;
    const char *build_arg = NULL;
    const char *pos_args[2] = {NULL, NULL};
    int npos = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--build") || !strcmp(a, "--rebuild")) {
            mode_build = 1;
            mode_refresh = 0;
            if (i + 1 < argc && argv[i + 1][0] != '-') build_arg = argv[++i];
        } else if (!strcmp(a, "--refresh")) {
            mode_build = 1;
            mode_refresh = 1;
            if (i + 1 < argc && argv[i + 1][0] != '-') build_arg = argv[++i];
        } else if (!strcmp(a, "--status")) {
            mode_status = 1;
        } else if (!strcmp(a, "--session")) {
            mode_session = 1;
        } else if (!strcmp(a, "--in") && i + 1 < argc) {
            in_dir = argv[++i];
        } else if (!strcmp(a, "--in")) {
            fprintf(stderr, "atfind: --in needs a directory\n");
            return 2;
        } else if (!strcmp(a, "--json")) {
            json = 1;
        } else if (!strcmp(a, "--count")) {
            count_only = 1;
        } else if (!strcmp(a, "--exact") || !strcmp(a, "-e")) {
            exact = 1;
        } else if (!strcmp(a, "--regex") || !strcmp(a, "-r")) {
            regex_mode = 1;
        } else if (!strcmp(a, "--path") || !strcmp(a, "-p")) {
            path_mode = 1;
        } else if (!strcmp(a, "--null") || !strcmp(a, "-0")) {
            null_out = 1;
        } else if (!strcmp(a, "--limit") || !strcmp(a, "-l")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "atfind: --limit needs a number\n");
                return 2;
            }
            const char *v = argv[++i];
            char *endp = NULL;
            errno = 0;
            unsigned long long n = strtoull(v, &endp, 10);
            if (errno != 0 || !endp || endp == v || *endp || v[0] == '-') {
                fprintf(stderr, "atfind: invalid limit '%s'\n", v);
                return 2;
            }
            limit = (uint64_t)n;
        } else if (!strcmp(a, "--type") || !strcmp(a, "-t")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "atfind: --type needs a value\n");
                return 2;
            }
            const char *v = argv[++i];
            uint16_t tm = 0;
            if (!parse_type_arg(v, &tm)) {
                fprintf(stderr, "atfind: unknown type '%s' (f|d|l|p|s|c|b|a)\n", v);
                return 2;
            }
            if (!type_seen) { type_mask = 0; type_seen = 1; }
            type_mask |= tm;
        } else if (!strcmp(a, "--exclude") || !strcmp(a, "-E")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "atfind: --exclude needs a pattern\n");
                return 2;
            }
            if (nexcl_args >= 64) {
                fprintf(stderr, "atfind: too many --exclude patterns (max 64)\n");
                return 2;
            }
            excl_args[nexcl_args++] = argv[++i];
        } else if (!strcmp(a, "--maxdepth") || !strcmp(a, "--max-depth") || !strcmp(a, "-d")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "atfind: --maxdepth needs a number\n");
                return 2;
            }
            const char *v = argv[++i];
            char *endp = NULL;
            errno = 0;
            unsigned long long n = strtoull(v, &endp, 10);
            if (errno != 0 || !endp || endp == v || *endp || v[0] == '-' || n > UINT32_MAX) {
                fprintf(stderr, "atfind: invalid maxdepth '%s'\n", v);
                return 2;
            }
            has_maxdepth = 1;
            maxdepth = (uint32_t)n;
        } else if (!strcmp(a, "--size")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "atfind: --size needs a value like +10k or -1M\n");
                return 2;
            }
            const char *v = argv[++i];
            if (!parse_size_filter(v, &size_op, &size_val)) {
                fprintf(stderr, "atfind: invalid --size '%s' (use [+|-]N[c|k|M|G|T])\n", v);
                return 2;
            }
            has_size = 1;
        } else if (!strcmp(a, "--mtime")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "atfind: --mtime needs a value like +7d or -24h\n");
                return 2;
            }
            const char *v = argv[++i];
            if (!parse_mtime_filter(v, &mtime_op, &mtime_age)) {
                fprintf(stderr, "atfind: invalid --mtime '%s' (use +N/-N with s|m|h|d|w)\n", v);
                return 2;
            }
            has_mtime = 1;
        } else if (!strcmp(a, "--perm")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "atfind: --perm needs an octal mode\n");
                return 2;
            }
            const char *v = argv[++i];
            if (!parse_perm_filter(v, &perm_op, &perm_mode)) {
                fprintf(stderr, "atfind: invalid --perm '%s' (octal MODE, -MODE, or /MODE)\n", v);
                return 2;
            }
            has_perm = 1;
        } else if (!strcmp(a, "--ignore")) {
            g_ignore_files = 1;
            g_ignore_explicit = 1;
        } else if (!strcmp(a, "--no-ignore")) {
            g_ignore_files = 0;
            g_ignore_explicit = 1;
        } else if (!strcmp(a, "--hidden")) {
            g_include_hidden = 1;
        } else if (!strcmp(a, "--follow") || !strcmp(a, "-L")) {
            g_follow_links = 1;
            g_follow_explicit = 1;
        } else if (!strcmp(a, "--ignore-case") || !strcmp(a, "-i")) {
            icase = 1;
        } else if (!strcmp(a, "--case-sensitive") || !strcmp(a, "-s")) {
            icase = 0;
        } else if (!strcmp(a, "--no-index")) {
            no_index = 1;
        } else if (!strcmp(a, "--quiet") || !strcmp(a, "-q")) {
            quiet = 1;
        } else if (!strcmp(a, "--profile") && i + 1 < argc) {
            const char *v = argv[++i];
            profile_explicit = 1;
            if (!strcmp(v, "fast")) g_profile = PROFILE_FAST;
            else if (!strcmp(v, "hybrid")) g_profile = PROFILE_HYBRID;
            else if (!strcmp(v, "compact")) g_profile = PROFILE_COMPACT;
            else { fprintf(stderr, "atfind: unknown profile '%s' (fast|hybrid|compact)\n", v); return 2; }
        } else if (!strcmp(a, "--index") && i + 1 < argc) {
            index_path = argv[++i];
        } else if (!strcmp(a, "--root") && i + 1 < argc) {
            root_opt = argv[++i];
        } else if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
            usage(stdout);
            return 0;
        } else if (!strcmp(a, "--version") || !strcmp(a, "-v")) {
            puts("atfind 0.8.0");
            return 0;
        } else if (!strcmp(a, "--")) {
            for (int j = i + 1; j < argc && npos < 2; j++) pos_args[npos++] = argv[j];
            break;
        } else if (a[0] == '-' && a[1] != 0) {
            fprintf(stderr, "atfind: unknown option '%s' (try --help)\n", a);
            return 2;
        } else {
            if (npos < 2) pos_args[npos++] = a;
        }
    }
    if (!index_path) index_path = default_index_path();
    if (quiet) af_verbose = 0;

    if (mode_session) {
        if (mode_build || mode_status) {
            fprintf(stderr, "atfind: --session cannot be combined with --build/--refresh/--status\n");
            return 2;
        }
        if (npos > 0) {
            fprintf(stderr, "atfind: --session reads requests from stdin (unexpected '%s')\n", pos_args[0]);
            return 2;
        }
        if (count_only || null_out) {
            fprintf(stderr, "atfind: --session cannot be combined with --count/--null\n");
            return 2;
        }
        return session_main(index_path, root_opt, no_index);
    }
    if (in_dir) {
        struct stat ist;
        if (!in_dir[0] || stat(in_dir, &ist) != 0 || !S_ISDIR(ist.st_mode)) {
            fprintf(stderr, "atfind: --in '%s' is not a directory\n", in_dir);
            return 1;
        }
    }

    if (mode_build) {
        const char *root = build_arg ? build_arg : (root_opt ? root_opt :
                           (pos_args[0] ? pos_args[0] :
                           (getenv("HOME") ? getenv("HOME") : ".")));
        return build_index(root, index_path, quiet, mode_refresh, profile_explicit);
    }
    if (mode_status) return status_cmd(index_path, json);

    if (npos == 0) {
        usage(stderr);
        return 2;
    }
    if (npos > 1) {
        fprintf(stderr, "atfind: unexpected argument '%s' (use --root for a walk root)\n", pos_args[1]);
        return 2;
    }
    pattern = pos_args[0];
    if (!pattern[0]) {
        fprintf(stderr, "atfind: empty pattern\n");
        return 2;
    }
    if (strlen(pattern) > 4096) {
        fprintf(stderr, "atfind: pattern too long\n");
        return 2;
    }
    if (json && null_out) {
        fprintf(stderr, "atfind: --json and --null are incompatible\n");
        return 2;
    }
    if (regex_mode && exact) {
        fprintf(stderr, "atfind: --exact and --regex are incompatible\n");
        return 2;
    }
    if (path_mode && exact) {
        fprintf(stderr, "atfind: --exact cannot be combined with --path\n");
        return 2;
    }
    if (icase < 0) {
        if (exact) {
            icase = 0;
        } else {
            icase = 1;
            for (const unsigned char *p = (const unsigned char *)pattern; *p; p++) {
                if (regex_mode && *p == '\\' && p[1]) { p++; continue; }
                if (*p >= 'A' && *p <= 'Z') { icase = 0; break; }
            }
        }
    }
    Matcher m;
    if (!matcher_init(&m, pattern, icase, exact, regex_mode, path_mode)) return 2;
    for (int k = 0; k < nexcl_args; k++) {
        if (!matcher_add_exclude(&m, excl_args[k])) {
            matcher_free(&m);
            fprintf(stderr, "atfind: invalid exclude pattern\n");
            return 2;
        }
    }
    m.type_mask = type_mask;
    m.has_maxdepth = has_maxdepth;
    m.maxdepth = maxdepth;
    m.has_size = has_size;
    m.size_op = size_op;
    m.size_val = size_val;
    m.has_mtime = has_mtime;
    m.mtime_op = mtime_op;
    m.mtime_age = mtime_age;
    m.has_perm = has_perm;
    m.perm_op = perm_op;
    m.perm_mode = perm_mode;
    Emit e;
    memset(&e, 0, sizeof e);
    e.count_only = count_only;
    e.json = json;
    e.null_out = null_out;
    e.limit = limit;

    int meta_filters = matcher_has_meta(&m);
    AfIndex qix;
    int have_ix = 0;
    uint32_t idx_flags = 0;
    if (!no_index && index_open(index_path, &qix)) {
        have_ix = 1;
        idx_flags = qix.flags;
    }
    int idx_ignore = have_ix && (idx_flags & AF_F_IGNORE);
    int idx_follow = have_ix && (idx_flags & AF_F_FOLLOW);
    int force_walk = meta_filters || g_ignore_files ||
                     (g_include_hidden && idx_ignore) ||
                     (g_ignore_explicit && !g_ignore_files && idx_ignore) ||
                     (g_follow_links && !idx_follow);
    int in_not_indexed = 0;

    if (have_ix && !force_walk) {
        uint8_t *scope = NULL;
        if (in_dir) {
            DirAdj adj;
            if (!dir_adj_build(&qix, &adj)) {
                fprintf(stderr, "atfind: corrupt index directory table\n");
                index_close(&qix);
                free(e.pathbuf);
                matcher_free(&m);
                return 1;
            }
            uint32_t did = 0;
            int rr = index_resolve_dir(&qix, &adj, in_dir, &did);
            if (rr == 1) {
                if (did != qix.h->root_id) {
                    if (index_scope_mark(&qix, &adj, did, &scope) != 0) {
                        dir_adj_free(&adj);
                        fprintf(stderr, "atfind: cannot scope index query (out of memory)\n");
                        index_close(&qix);
                        free(e.pathbuf);
                        matcher_free(&m);
                        return 1;
                    }
                    if (m.has_maxdepth) {
                        if (!index_ensure_depths(&qix) ||
                            did >= qix.h->dir_count) {
                            free(scope);
                            dir_adj_free(&adj);
                            fprintf(stderr, "atfind: corrupt index directory table\n");
                            index_close(&qix);
                            free(e.pathbuf);
                            matcher_free(&m);
                            return 1;
                        }
                        e.depth_base = qix.dir_depths[did];
                    }
                }
            } else if (rr == 0) {
                force_walk = 1;
                in_not_indexed = 1;
            } else {
                dir_adj_free(&adj);
                fprintf(stderr, "atfind: corrupt index directory table\n");
                index_close(&qix);
                free(e.pathbuf);
                matcher_free(&m);
                return 1;
            }
            dir_adj_free(&adj);
        }
        if (!force_walk) {
            e.dir_scope = scope;
            int r = query_open_index(&qix, &m, &e);
            free(scope);
            index_close(&qix);
            free(e.pathbuf);
            matcher_free(&m);
            return r;
        }
        free(scope);
    }

    const char *root = in_dir ? in_dir : root_opt;
    if (!root && have_ix) {
        static char rootbuf[AF_MAX_PATH + 1];
        size_t rl = qix.h->root_len;
        if (rl <= AF_MAX_PATH) {
            memcpy(rootbuf, qix.root, rl);
            rootbuf[rl] = 0;
            root = rootbuf;
        }
    }
    if (have_ix) index_close(&qix);
    if (!root) root = getenv("HOME");
    if (!root) root = ".";
    /* When walking, carry over index build-time filters unless overridden on CLI. */
    if (force_walk && have_ix) {
        if (idx_ignore && !g_ignore_explicit) g_ignore_files = 1;
        if (idx_follow && !g_follow_explicit) g_follow_links = 1;
    }
    if (!no_index && af_verbose) {
        if (in_not_indexed) {
            fprintf(stderr, "atfind: '%s' is not covered by the index, walking it directly\n", root);
        } else if (force_walk) {
            fprintf(stderr, "atfind: %s, walking %s directly\n",
                    meta_filters ? "metadata filters require filesystem metadata" :
                    (g_ignore_files || (g_ignore_explicit && idx_ignore)) ?
                        "--ignore applies to filesystem traversal" :
                    "--follow requested on a non-follow index", root);
        } else {
            fprintf(stderr, "atfind: no valid index, walking %s directly\n", root);
        }
    }
    int wrc = direct_walk(root, &m, &e);
    free(e.pathbuf);
    matcher_free(&m);
    return wrc;
}
