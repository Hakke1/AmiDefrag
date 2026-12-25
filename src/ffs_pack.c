/*
 * ffs_pack.c - whole-disk rearrangement for floppies (see ffs_pack.h).
 */
#include <exec/types.h>
#include <exec/memory.h>
#include <dos/dos.h>
#include <proto/exec.h>
#include "clib.h"
#include "be.h"
#include "fsmap.h"
#include "ffs_core.h"
#include "ffs_pack.h"

#define MAX_LOCKS 256
#define TRIES     3                  /* writes of a cylinder before giving up */
#define NOWHERE   0xFFFF

/* what a block is */
enum { K_FREE, K_FIX, K_ROOT, K_BM, K_DIR, K_CACHE, K_FILE, K_LINK, K_SOFT, K_EXT, K_DATA };

struct PFile {
    UWORD first, len;                /* its blocks: seq[first .. first + len) in the order wanted */
    UBYTE pinned, frag, left;        /* must stay; in pieces before; not placed yet */
};

struct Pack {
    struct FfsVol v;
    BOOL   opened;
    ULONG  n;                        /* blocks on the disk */
    ULONG  cylblk, ncyl;             /* blocks per cylinder */
    UBYTE **cyl;                     /* the disk as read, a buffer per cylinder */
    UBYTE *buf, *buf2;               /* one cylinder each */
    UBYTE *kind, *pin, *occ;         /* per block; occ: taken in the new layout */
    UWORD *owner;                    /* header a block belongs to */
    UWORD *to, *from;                /* block -> new place, place -> block */
    UWORD *seq;   ULONG nseq;        /* blocks of all files */
    UWORD *meta;  ULONG nmeta;       /* directories, headers, ... in listing order */
    struct PFile *file; ULONG nfile;
    UWORD *stack, *sum;              /* directories to do; subset sums */
    UBYTE *fragto;                   /* new place belongs to a file in pieces */
    ULONG  keys[MAX_LOCKS], nkeys;
    FfsDefragLog  log;
    FfsDefragMove move;
    void  *ud;
    struct FfsDefragStats *st;
    char  *err;
    ULONG  errlen;
};

static void putl(UBYTE *b, ULONG li, ULONG v)
{
    b[li * 4] = (UBYTE)(v >> 24); b[li * 4 + 1] = (UBYTE)(v >> 16);
    b[li * 4 + 2] = (UBYTE)(v >> 8); b[li * 4 + 3] = (UBYTE)v;
}

static void say(struct Pack *p, const char *fmt, ...)
{
    char line[160];
    va_list ap;
    if (!p->log) return;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    p->log(p->ud, line);
}

static BOOL fail(struct Pack *p, const char *fmt, ...)
{
    va_list ap;
    if (p->err && p->errlen && !p->err[0]) {
        va_start(ap, fmt);
        vsnprintf(p->err, p->errlen, fmt, ap);
        va_end(ap);
    }
    return FALSE;
}

static BOOL go_on(struct Pack *p)
{
    return !p->move || p->move(p->ud, 0, 0, 0xFF);
}

BOOL FfsPack_Usable(const struct VolumeInfo *vi)
{
    return vi->fskind == FS_FFS && (vi->dostype & 0xFF) <= 5 && !vi->is_boot &&
           vi->sector_size && vi->num_blocks >= 100 && vi->num_blocks <= FFSPACK_MAX_BYTES / vi->sector_size;
}

/* A block of the disk as it was. */
static const UBYTE *old(const struct Pack *p, ULONG blk)
{
    return p->cyl[blk / p->cylblk] + (blk % p->cylblk) * p->v.bsz;
}

static ULONG cyl_len(const struct Pack *p, ULONG c)
{
    ULONG first = c * p->cylblk;
    return p->n - first < p->cylblk ? p->n - first : p->cylblk;
}

/* ------------------------------------------------------------------ */
/* reading: every block gets a kind, reached exactly once              */
/* ------------------------------------------------------------------ */

static BOOL alloc_all(struct Pack *p, const struct VolumeInfo *vi)
{
    ULONG i, n = p->n;
    p->cylblk = vi->heads * vi->bpt / p->v.spb;
    if (p->cylblk < 11 || p->cylblk > 72) p->cylblk = 22;    /* a hard disk image */
    p->ncyl = (n + p->cylblk - 1) / p->cylblk;
#define GET(f, bytes) if (!(p->f = AllocVec((bytes), MEMF_PUBLIC | MEMF_CLEAR))) return fail(p, "not enough memory to hold the disk")
    GET(kind, n); GET(pin, n); GET(occ, n); GET(fragto, n);
    GET(owner, n * 2); GET(to, n * 2); GET(from, n * 2);
    GET(seq, n * 2); GET(meta, n * 2); GET(stack, n * 2); GET(sum, (n + 1) * 2);
    GET(file, n * sizeof(struct PFile));
    GET(buf, p->cylblk * p->v.bsz); GET(buf2, p->cylblk * p->v.bsz);
    GET(cyl, p->ncyl * sizeof(UBYTE *));
    for (i = 0; i < p->ncyl; i++) GET(cyl[i], cyl_len(p, i) * p->v.bsz);
#undef GET
    return TRUE;
}

static void free_all(struct Pack *p)
{
    APTR all[15];
    ULONG i, n = 0;
    if (p->cyl) for (i = 0; i < p->ncyl; i++) if (p->cyl[i]) FreeVec(p->cyl[i]);
    all[n++] = p->cyl;  all[n++] = p->buf;   all[n++] = p->buf2; all[n++] = p->kind; all[n++] = p->pin;
    all[n++] = p->occ;  all[n++] = p->owner; all[n++] = p->to;   all[n++] = p->from; all[n++] = p->seq;
    all[n++] = p->meta; all[n++] = p->file;  all[n++] = p->stack; all[n++] = p->sum; all[n++] = p->fragto;
    for (i = 0; i < n; i++) if (all[i]) FreeVec(all[i]);
    if (p->opened) ffs_close(&p->v);
}

static BOOL read_disk(struct Pack *p)
{
    ULONG c;
    for (c = 0; c < p->ncyl; c++) {
        if (c % 8 == 0) say(p, "Reading the disk: %lu%%", (unsigned long)(c * 100 / p->ncyl));
        if (!ffs_read(&p->v, c * p->cylblk, cyl_len(p, c), p->cyl[c]))
            return fail(p, "read error at block %lu: the disk has errors, nothing changed", (unsigned long)(c * p->cylblk));
        if (!go_on(p)) { p->st->aborted = TRUE; return FALSE; }
    }
    return TRUE;
}

static BOOL claim(struct Pack *p, ULONG blk, UBYTE kind, ULONG owner)
{
    if (blk < p->v.reserved || blk >= p->n) return fail(p, "block number %lu out of range: the disk is damaged", (unsigned long)blk);
    if (p->kind[blk] != K_FREE) return fail(p, "block %lu is in use twice: the disk is damaged", (unsigned long)blk);
    if (ffs_bm_isfree(&p->v, blk)) return fail(p, "block %lu is in use but marked free: let the filesystem validate the disk", (unsigned long)blk);
    p->kind[blk]  = kind;
    p->owner[blk] = (UWORD)owner;
    return TRUE;
}

static BOOL claim_file(struct Pack *p, ULONG key)
{
    ULONG nl = p->v.nlongs, runs = 0, prev = 0, own = 0, b = key, exts = 0;
    struct PFile *f = &p->file[p->nfile];
    f->first = (UWORD)p->nseq;
    for (;;) {
        const UBYTE *t = old(p, b);
        ULONG cnt = bel(t, FFS_L_HIGHSEQ), k, e;
        if (cnt > p->v.tsize) return fail(p, "broken file header at block %lu", (unsigned long)b);
        for (k = 0; k < cnt; k++) {
            ULONG d = bel(t, nl - 51 - k);
            if (!claim(p, d, K_DATA, key)) return FALSE;
            if (p->v.ofs && (bel(old(p, d), 0) != FFS_T_DATA || bel(old(p, d), FFS_OFSL_HDRKEY) != key ||
                             bel(old(p, d), FFS_OFSL_SEQ) != p->nseq - f->first - exts + 1 ||
                             !ffs_checksum_ok(old(p, d), nl)))
                return fail(p, "bad data block %lu: the disk is damaged", (unsigned long)d);
            if (!prev || (d != prev + 1 && !(d == prev + 2 && prev + 1 == own))) runs++;
            prev = d;
            p->seq[p->nseq++] = (UWORD)d;
        }
        e = bel(t, nl - FFS_E_EXTENSION);
        if (!e) break;
        if (!claim(p, e, K_EXT, key)) return FALSE;
        t = old(p, e);
        if (bel(t, 0) != FFS_T_LIST || bel(t, FFS_L_OWNKEY) != e ||
            bel(t, nl - FFS_E_PARENT) != key || !ffs_checksum_ok(t, nl))
            return fail(p, "broken extension block %lu", (unsigned long)e);
        p->seq[p->nseq++] = (UWORD)e;
        own = b = e;
        exts++;
    }
    f->len = (UWORD)(p->nseq - f->first);
    if (!f->len) return TRUE;                        /* empty: only a header */
    f->frag = runs > 1;
    if (f->frag) { p->st->candidates++; p->st->cand_blocks += f->len; }
    p->nfile++;
    return TRUE;
}

static BOOL walk(struct Pack *p)
{
    struct FfsVol *v = &p->v;
    ULONG nl = v->nlongs, i, sp = 0;

    for (i = 0; i < v->reserved; i++) p->kind[i] = K_FIX;
    if (!claim(p, v->root, K_ROOT, v->root)) return FALSE;
    if (!ffs_is_header(old(p, v->root), nl, FFS_T_SHORT, FFS_ST_ROOT)) return fail(p, "no valid root block");
    if (v->ext_count) return fail(p, "unexpected bitmap layout");
    for (i = 0; i < v->pages; i++) {
        if (!claim(p, v->page_key[i], K_BM, 0)) return FALSE;
        p->meta[p->nmeta++] = (UWORD)v->page_key[i];
    }
    p->stack[sp++] = (UWORD)v->root;
    while (sp) {
        ULONG dir = p->stack[--sp], slot, c;
        const UBYTE *d = old(p, dir);
        if (v->dircache)
            for (c = bel(d, nl - FFS_E_EXTENSION); c; c = bel(old(p, c), 4)) {
                if (!claim(p, c, K_CACHE, dir)) return FALSE;
                if (bel(old(p, c), 0) != FFS_T_DIRCACHE || !ffs_checksum_ok(old(p, c), nl))
                    return fail(p, "broken directory cache block %lu", (unsigned long)c);
                p->meta[p->nmeta++] = (UWORD)c;
            }
        for (slot = 0; slot < v->tsize; slot++) {
            ULONG key = bel(d, FFS_L_TABLE + slot);
            while (key) {
                const UBYTE *h;
                UBYTE k;
                if (!claim(p, key, K_FILE, key)) return FALSE;
                h = old(p, key);
                if (bel(h, 0) != FFS_T_SHORT || bel(h, FFS_L_OWNKEY) != key ||
                    bel(h, nl - FFS_E_PARENT) != dir || !ffs_checksum_ok(h, nl))
                    return fail(p, "broken header block %lu", (unsigned long)key);
                switch ((LONG)bel(h, nl - FFS_E_SECTYPE)) {
                case FFS_ST_FILE:     k = K_FILE; break;
                case FFS_ST_USERDIR:  k = K_DIR;  p->stack[sp++] = (UWORD)key; break;
                case FFS_ST_LINKFILE:
                case FFS_ST_LINKDIR:  k = K_LINK; break;
                case FFS_ST_SOFTLINK: k = K_SOFT; break;
                default: return fail(p, "unknown kind of header at block %lu", (unsigned long)key);
                }
                p->kind[key] = k;
                p->meta[p->nmeta++] = (UWORD)key;
                if (k == K_FILE && !claim_file(p, key)) return FALSE;
                key = bel(h, nl - FFS_E_HASHCHAIN);
            }
        }
    }
    for (i = v->reserved; i < p->n; i++)             /* in use, reason unknown: hands off */
        if (p->kind[i] == K_FREE && !ffs_bm_isfree(v, i)) p->kind[i] = K_FIX;
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* the new layout                                                      */
/* ------------------------------------------------------------------ */

static void put(struct Pack *p, ULONG blk, ULONG place)
{
    p->to[blk]     = (UWORD)place;
    p->from[place] = (UWORD)blk;
    p->occ[place]  = 1;
}

static void put_file(struct Pack *p, struct PFile *f, ULONG place)
{
    ULONG i;
    for (i = 0; i < f->len; i++) put(p, p->seq[f->first + i], place + i);
    f->left = FALSE;
}

/* Fill the gap [lo, hi) with whole files, as full as it gets: sum[s] = the
 * file (+ 1) that first made a total of s possible.  Taking that file off
 * leaves a total that was possible without it, and so on down to 0. */
static void fill_gap(struct Pack *p, ULONG lo, ULONG hi)
{
    ULONG cap = hi - lo, i, s, total = 0, at;

    for (i = 0; i < p->nfile; i++) if (p->file[i].left) total += p->file[i].len;
    memset(p->sum, 0, (cap + 1) * 2);
    if (total <= cap) {
        s = total;
        for (i = 0; i < p->nfile; i++) if (p->file[i].left) p->file[i].left = 2;
    } else {
        for (i = 0; i < p->nfile; i++) {
            ULONG len = p->file[i].len;
            if (!p->file[i].left || len > cap) continue;
            for (s = cap; s >= len; s--)
                if (!p->sum[s] && (s == len || p->sum[s - len])) p->sum[s] = (UWORD)(i + 1);
        }
        for (s = cap; s && !p->sum[s]; s--) ;
        for (at = s; at; at -= p->file[i].len) { i = p->sum[at] - 1; p->file[i].left = 2; }
    }
    at = lo > p->v.root ? hi - s : lo;               /* the rest of the gap on the root's side */
    for (i = 0; i < p->nfile; i++)
        if (p->file[i].left == 2) { ULONG len = p->file[i].len; put_file(p, &p->file[i], at); at += len; }
}

/* The largest stretch still empty. */
static ULONG largest_gap(const struct Pack *p, ULONG *len)
{
    ULONG i, run = 0, best = 0;
    *len = 0;
    for (i = 0; i <= p->n; i++) {
        if (i < p->n && !p->occ[i]) { run++; continue; }
        if (run > *len) { *len = run; best = i - run; }
        run = 0;
    }
    return best;
}

static BOOL plan(struct Pack *p)
{
    ULONG i, j, k, lo, before = 0, after = 0;

    /* what stays: fixed blocks, and all of an object somebody has a lock on */
    for (i = 0; i < p->nkeys; i++)
        for (j = 0; j < p->n; j++)
            if (p->keys[i] != p->v.root && p->kind[j] > K_BM && p->owner[j] == p->keys[i]) p->pin[j] = 1;
    for (i = 0; i < p->n; i++) {
        p->to[i] = p->from[i] = NOWHERE;
        if (p->kind[i] == K_FIX || p->kind[i] == K_ROOT) p->pin[i] = 1;
    }
    for (i = 0; i < p->n; i++) if (p->pin[i]) put(p, i, i);
    for (i = 0; i < p->nfile; i++) {
        struct PFile *f = &p->file[i];
        f->pinned = p->pin[p->seq[f->first]];
        f->left   = !f->pinned;
        if (f->pinned && f->frag) {
            p->st->skipped_open++;
            after++;
            for (j = 0; j < f->len; j++) if (p->kind[p->seq[f->first + j]] == K_DATA) p->fragto[p->seq[f->first + j]] = 1;
        }
        before += f->frag;
    }

    /* whole files into the gaps between what stays, smallest gap first */
    for (j = 0; ; j = k) {                           /* j: gaps up to this size are done */
        for (k = p->n + 1, i = 0, lo = 0; i <= p->n; i++)
            if (i == p->n || p->pin[i]) { if (i - lo > j && i - lo < k) k = i - lo; lo = i + 1; }
        if (k > p->n) break;
        for (i = 0, lo = 0; i <= p->n; i++)
            if (i == p->n || p->pin[i]) { if (i - lo == k) fill_gap(p, lo, i); lo = i + 1; }
    }
    /* files that fit nowhere go into what is left, largest gap first */
    for (i = 0; i < p->nfile; i++) {
        struct PFile *f = &p->file[i];
        if (!f->left) continue;
        for (k = 0; k < f->len; ) {
            ULONG len, at = largest_gap(p, &len);
            if (!len) return fail(p, "no layout found");
            for (; len && k < f->len; len--, at++, k++) {
                put(p, p->seq[f->first + k], at);
                p->fragto[at] = p->kind[p->seq[f->first + k]] == K_DATA;
            }
        }
        f->left = FALSE;
        after++;
        p->st->skipped_space++;
    }
    /* directories and headers: from the root upwards, then below it */
    for (i = 0, k = p->v.root; i < p->nmeta; i++) {
        if (p->pin[p->meta[i]]) continue;
        if (k >= p->v.root) {
            while (k < p->n && p->occ[k]) k++;
            if (k == p->n) k = p->v.root - 1;
        }
        if (k < p->v.root) while (k && p->occ[k]) k--;
        if (!k) return fail(p, "no layout found");
        put(p, p->meta[i], k);
    }
    p->st->moved = before > after ? before - after : 0;
    for (i = 0; i < p->nseq; i++) if (p->to[p->seq[i]] != p->seq[i]) p->st->moved_blocks++;
    if (before && !p->st->moved) return fail(p, "no better layout found, nothing changed");
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* the new contents                                                    */
/* ------------------------------------------------------------------ */

/* The longword at b is a block number: change it to the new place.  It must
 * be 0 or a block that has one, of a kind from lo to hi. */
static BOOL point_at(struct Pack *p, UBYTE *b, UBYTE lo, UBYTE hi)
{
    ULONG blk = be32(b, 0);
    if (!blk) return TRUE;
    if (blk >= p->n || p->kind[blk] < lo || p->kind[blk] > hi || p->to[blk] == NOWHERE)
        return fail(p, "unexpected block number %lu in a header, nothing changed", (unsigned long)blk);
    putl(b, 0, p->to[blk]);
    return TRUE;
}

static BOOL point(struct Pack *p, UBYTE *b, ULONG li, UBYTE lo, UBYTE hi)
{
    return point_at(p, b + li * 4, lo, hi);
}

/* The bitmap page `page` of the new layout. */
static void make_bitmap(struct Pack *p, ULONG page, UBYTE *b)
{
    ULONG i, blk = p->v.reserved + page * p->v.bpb;
    for (i = 0; i < p->v.bpb && blk < p->n; i++, blk++) {
        ULONG li = 1 + (i >> 5), w = bel(b, li), bit = 1UL << (i & 31);
        putl(b, li, p->occ[blk] ? w & ~bit : w | bit);
    }
    ffs_set_checksum(b, p->v.nlongs, 0);
}

/* Old block blk as it goes to its new place, into b. */
static BOOL make_block(struct Pack *p, ULONG blk, UBYTE *b)
{
    ULONG nl = p->v.nlongs, i, cnt, o;
    BOOL ok = TRUE;

    memcpy(b, old(p, blk), p->v.bsz);
    switch (p->kind[blk]) {
    case K_FIX:
        return TRUE;
    case K_BM:
        for (i = 0; i < p->v.pages; i++) if (p->v.page_key[i] == blk) make_bitmap(p, i, b);
        return TRUE;
    case K_DATA:
        if (!p->v.ofs) return TRUE;
        ok = point(p, b, FFS_OFSL_HDRKEY, K_FILE, K_FILE) && point(p, b, FFS_OFSL_NEXT, K_DATA, K_DATA);
        break;
    case K_CACHE:
        ok = point(p, b, 1, K_CACHE, K_CACHE) && point(p, b, 2, K_ROOT, K_DIR) && point(p, b, 4, K_CACHE, K_CACHE);
        for (i = 0, o = 24, cnt = bel(b, 3); ok && i < cnt; i++) {
            if (o + 26 > p->v.bsz) return fail(p, "broken directory cache block %lu", (unsigned long)blk);
            ok = point_at(p, b + o, K_DIR, K_SOFT);
            o += 24 + b[o + 23];                             /* the name, then the comment */
            if (o >= p->v.bsz) return fail(p, "broken directory cache block %lu", (unsigned long)blk);
            o += 1 + b[o];
            o += o & 1;
        }
        break;
    case K_ROOT:
        for (i = 0; ok && i < p->v.pages; i++) ok = point(p, b, nl - FFS_E_BMPAGES + i, K_BM, K_BM);
        /* fall through */
    case K_DIR:
        for (i = 0; ok && i < p->v.tsize; i++) ok = point(p, b, FFS_L_TABLE + i, K_DIR, K_SOFT);
        if (ok && p->v.dircache) ok = point(p, b, nl - FFS_E_EXTENSION, K_CACHE, K_CACHE);
        break;
    case K_FILE:
    case K_EXT:
        cnt = bel(b, FFS_L_HIGHSEQ);
        for (i = 0; ok && i < cnt; i++) ok = point(p, b, nl - 51 - i, K_DATA, K_DATA);
        ok = ok && point(p, b, FFS_L_FIRSTDATA, K_DATA, K_DATA) && point(p, b, nl - FFS_E_EXTENSION, K_EXT, K_EXT);
        break;
    case K_LINK:
        ok = point(p, b, nl - 11, K_ROOT, K_FILE);           /* the real object */
        break;
    }
    if (ok && (p->kind[blk] == K_DIR || p->kind[blk] == K_FILE || p->kind[blk] == K_LINK || p->kind[blk] == K_SOFT))
        ok = point(p, b, FFS_L_OWNKEY, K_DIR, K_SOFT) &&
             point(p, b, nl - FFS_E_HASHCHAIN, K_DIR, K_SOFT) && point(p, b, nl - FFS_E_PARENT, K_ROOT, K_DIR) &&
             (p->kind[blk] == K_SOFT || point(p, b, nl - 10, K_LINK, K_LINK));    /* chain of its links */
    if (ok && p->kind[blk] == K_EXT)
        ok = point(p, b, FFS_L_OWNKEY, K_EXT, K_EXT) && point(p, b, nl - FFS_E_PARENT, K_FILE, K_FILE);
    if (ok) ffs_set_checksum(b, nl, FFS_L_CHECKSUM);
    return ok;
}

/* Cylinder c of the new disk, into b; *same = it is what is there already. */
static BOOL make_cyl(struct Pack *p, ULONG c, UBYTE *b, BOOL *same)
{
    ULONG i, first = c * p->cylblk, cnt = cyl_len(p, c);
    memcpy(b, p->cyl[c], cnt * p->v.bsz);            /* places that become free keep their contents */
    for (i = 0; i < cnt; i++)
        if (p->from[first + i] != NOWHERE && !make_block(p, p->from[first + i], b + i * p->v.bsz)) return FALSE;
    *same = memcmp(b, p->cyl[c], cnt * p->v.bsz) == 0;
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* writing                                                             */
/* ------------------------------------------------------------------ */

static UBYTE class_of(const struct Pack *p, ULONG place)
{
    if (!p->occ[place]) return BLK_FREE;
    if (p->fragto[place]) return BLK_FRAG;
    return p->kind[p->from[place]] == K_DATA ? BLK_DATA : BLK_META;
}

static void show_cyl(struct Pack *p, ULONG c)
{
    ULONG first = c * p->cylblk, cnt = cyl_len(p, c), i, start = 0;
    if (!p->move) return;
    for (i = 1; i <= cnt; i++)
        if (i == cnt || class_of(p, first + i) != class_of(p, first + start)) {
            if (p->from[first + start] == NOWHERE || p->kind[p->from[first + start]] != K_FIX)
                p->move(p->ud, first + start, i - start, class_of(p, first + start));
            start = i;
        }
}

/* Write the new disk, then read all of it back.  A drive keeps the track
 * it wrote last in memory, so the check comes after all the writing. */
static BOOL write_disk(struct Pack *p, ULONG *upto)
{
    ULONG c, pass, bytes;
    BOOL same;
    for (pass = 0; pass < 2; pass++) {
        for (c = 0; c < p->ncyl; c++) {
            ULONG tries = 0;
            if (c % 4 == 0)
                say(p, pass ? "Checking: %lu%% - leave the disk in the drive" : "Writing: %lu%% - leave the disk in the drive",
                    (unsigned long)(c * 100 / p->ncyl));
            if (!make_cyl(p, c, p->buf, &same)) return FALSE;
            if (same) { if (!pass) show_cyl(p, c); continue; }
            bytes = cyl_len(p, c) * p->v.bsz;
            if (!pass) {
                *upto = c + 1;
                while (!ffs_write(&p->v, c * p->cylblk, cyl_len(p, c), p->buf))
                    if (++tries == TRIES) return fail(p, "write error at block %lu (write-protected?)", (unsigned long)(c * p->cylblk));
                show_cyl(p, c);
            } else {
                while (!ffs_read(&p->v, c * p->cylblk, cyl_len(p, c), p->buf2) || memcmp(p->buf, p->buf2, bytes) != 0) {
                    ULONG other = c ? 0 : p->ncyl - 1;
                    if (++tries == TRIES) return fail(p, "the disk does not keep what is written at block %lu", (unsigned long)(c * p->cylblk));
                    ffs_write(&p->v, c * p->cylblk, cyl_len(p, c), p->buf);
                    BlockDev_Update(p->v.bd);
                    ffs_read(&p->v, other * p->cylblk, 1, p->buf2);          /* off that track */
                }
            }
            if (p->move) p->move(p->ud, 0, 0, 0xFF);         /* keeps the window alive; no stopping here */
        }
        BlockDev_Update(p->v.bd);
    }
    return TRUE;
}

/* Put cylinders [0, upto) back as they were. */
static BOOL put_back(struct Pack *p, ULONG upto)
{
    ULONG c, pass;
    BOOL ok = TRUE;
    for (pass = 0; pass < 2; pass++) {
        for (c = 0; c < upto; c++) {
            ULONG tries, len = cyl_len(p, c), at = c * p->cylblk;
            if (c % 4 == 0) say(p, "Putting the old contents back: %lu%%", (unsigned long)((pass * upto + c) * 50 / upto));
            /* a write-protected disk still has them */
            for (tries = 0; tries < TRIES; tries++) {
                if (ffs_read(&p->v, at, len, p->buf2) && memcmp(p->buf2, p->cyl[c], len * p->v.bsz) == 0) break;
                ffs_write(&p->v, at, len, p->cyl[c]);
                BlockDev_Update(p->v.bd);
                if (!pass) break;                            /* checked in the second pass */
                ffs_read(&p->v, (c ? 0 : p->ncyl - 1) * p->cylblk, 1, p->buf);
            }
            if (tries == TRIES) ok = FALSE;
        }
    }
    return ok;
}

/* An interrupted run of the move engine left something to repair.  Its
 * journal names a block number that would mean another block afterwards. */
static BOOL journal_pending(struct Pack *p, const struct VolumeInfo *vi, const struct FfsDefragPlatform *pf)
{
    UBYTE rec[8];
    ULONG key;
    memset(rec, 0, sizeof(rec));
    if (pf->journal_io) {
        char e[8];
        if (!pf->create_journal(pf->ud, vi, FFS_JOURNAL_BLOCKS * p->v.bsz, e, sizeof(e))) return FALSE;
        pf->journal_io(pf->ud, FALSE, 0, rec, sizeof(rec));
    } else if ((key = ffs_root_lookup(&p->v, FFS_JOURNAL_NAME)) != 0 && key < p->n) {
        ULONG d = bel(old(p, key), p->v.nlongs - 51);
        if (d && d < p->n) memcpy(rec, old(p, d) + (p->v.ofs ? FFS_OFS_HDR : 0), sizeof(rec));
    }
    if (be32(rec, 0) == FFS_JOURNAL_MAGIC && be32(rec, 4) == 1) return TRUE;
    if (pf->journal_io) pf->delete_journal(pf->ud, vi);
    return FALSE;
}

LONG FfsPack_Run(struct BlockDev *bd, const struct VolumeInfo *vi,
                 const struct FfsDefragOpts *opts, const char *backup,
                 const struct FfsDefragPlatform *pf,
                 FfsDefragLog log, FfsDefragMove move, void *ud,
                 struct FfsDefragStats *stats, char *err, ULONG errlen)
{
    struct Pack *p;
    LONG  rc = RETURN_ERROR;
    BOOL  inhibited = FALSE, saved = FALSE, same;
    ULONG c, upto = 0;

    memset(stats, 0, sizeof(*stats));
    if (err && errlen) memset(err, 0, errlen);
    p = (struct Pack *)AllocVec(sizeof(*p), MEMF_PUBLIC | MEMF_CLEAR);
    if (!p) { if (err) strncpy(err, "out of memory", errlen - 1); return RETURN_ERROR; }
    p->log = log; p->move = move; p->ud = ud; p->st = stats; p->err = err; p->errlen = errlen;

    if (!FfsPack_Usable(vi)) { fail(p, "only floppy disks with an OFS or FFS filesystem can be rearranged"); goto done; }
    if (!opts->dry_run) {
        if (!pf->inhibit(pf->ud, vi, TRUE, err, errlen)) goto done;
        inhibited = TRUE;
        if (pf->open_keys) p->nkeys = pf->open_keys(pf->ud, vi, p->keys, MAX_LOCKS);
        if (p->nkeys > MAX_LOCKS) { fail(p, "too many locks held on the disk"); goto done; }
    }
    if (!ffs_open(&p->v, bd, vi)) { fail(p, "%s", p->v.err); goto done; }
    p->opened = TRUE;
    p->n = p->v.nblocks;
    if (!p->v.bm_flag_valid) { fail(p, "bitmap flag is invalid: let the filesystem validate the disk first"); goto done; }
    if (!alloc_all(p, vi) || !read_disk(p) || !walk(p)) goto done;
    if (!stats->candidates) { rc = RETURN_WARN; goto done; }
    if (!opts->dry_run && journal_pending(p, vi, pf)) {
        fail(p, "an interrupted run has to be finished first: defragment file by file");
        goto done;
    }
    if (!plan(p)) goto done;
    for (c = 0; c < p->ncyl; c++) if (!make_cyl(p, c, p->buf, &same)) goto done;     /* checks every pointer */
    rc = stats->skipped_space || stats->skipped_open ? RETURN_WARN : RETURN_OK;
    if (opts->dry_run) goto done;

    rc = RETURN_ERROR;
    say(p, "Saving the disk as %s", backup);
    if (!pf->save_backup(pf->ud, backup, p->cyl, p->cylblk * p->v.bsz, p->n * p->v.bsz, err, errlen)) goto done;
    saved = TRUE;
    if (!go_on(p)) { stats->aborted = TRUE; goto done; }
    /* still the same disk in the drive? */
    if (!ffs_read(&p->v, p->v.root, 1, p->buf) || memcmp(p->buf, old(p, p->v.root), p->v.bsz) != 0) {
        fail(p, "the disk was changed, nothing written");
        goto done;
    }
    BlockDev_ArmWrites(bd);
    if (write_disk(p, &upto)) {
        rc = stats->skipped_space || stats->skipped_open ? RETURN_WARN : RETURN_OK;
        say(p, "Rearranged: %lu file(s) made contiguous", (unsigned long)stats->moved);
    } else if (put_back(p, upto)) {
        ULONG n = err ? strlen(err) : 0;
        if (n) snprintf(err + n, errlen - n, "; the disk is as it was");
        memset(stats, 0, sizeof(*stats));
    } else rc = RETURN_FAIL;

done:
    if (rc == RETURN_ERROR || stats->aborted) { stats->moved = 0; stats->moved_blocks = 0; }
    if (stats->aborted && rc == RETURN_ERROR) rc = RETURN_WARN;
    if (inhibited) pf->inhibit(pf->ud, vi, FALSE, NULL, 0);
    if (saved && rc != RETURN_FAIL) pf->delete_backup(pf->ud, backup);
    free_all(p);
    FreeVec(p);
    return rc;
}

/* ------------------------------------------------------------------ */
/* restore                                                             */
/* ------------------------------------------------------------------ */

LONG FfsPack_Restore(struct BlockDev *bd, const struct VolumeInfo *vi, const char *path,
                     const struct FfsDefragPlatform *pf, FfsDefragLog log, void *ud,
                     char *err, ULONG errlen)
{
    ULONG chunk = 22, n = vi->num_blocks, ss = vi->sector_size, at, pass;
    struct BlockDev *img = NULL;
    UBYTE *b = NULL;
    BOOL  inhibited = FALSE;
    LONG  rc = RETURN_ERROR;
    char  line[80];

    memset(err, 0, errlen);
#define STOP(msg) do { strncpy(err, msg, errlen - 1); goto done; } while (0)
    if (!n || n > FFSPACK_MAX_BYTES / ss) STOP("only floppy disks can be restored");
    if (!(img = BlockDev_OpenFile(path))) STOP("cannot open the image file");
    if (img->total_bytes != (UQUAD)n * ss || img->block_size != ss) STOP("the image file does not have the size of this disk");
    if (!(b = (UBYTE *)AllocVec(2 * chunk * ss, MEMF_PUBLIC))) STOP("out of memory");
    if (!BlockDev_ReadBlocks(img, 0, 1, b) || b[0] != 'D' || b[1] != 'O' || b[2] != 'S') STOP("the file is not an AmigaDOS disk image");
    if (!pf->inhibit(pf->ud, vi, TRUE, err, errlen)) goto done;
    inhibited = TRUE;
    BlockDev_ArmWrites(bd);
    for (pass = 0; pass < 2; pass++) {
        for (at = 0; at < n; at += chunk) {
            ULONG cnt = n - at < chunk ? n - at : chunk;
            if (log && at / chunk % 4 == 0) {
                AD_SNPRINTF(line, "%s: %lu%%", pass ? "Checking" : "Writing", (unsigned long)(at * 100 / n));
                log(ud, line);
            }
            if (!BlockDev_ReadBlocks(img, at, cnt, b)) STOP("cannot read the image file");
            rc = RETURN_FAIL;
            if (!pass) { if (!BlockDev_WriteBlocks(bd, vi->start_block + at, cnt, b)) STOP("write error: the disk is not restored"); }
            else if (!BlockDev_ReadBlocks(bd, vi->start_block + at, cnt, b + chunk * ss) || memcmp(b, b + chunk * ss, cnt * ss) != 0)
                STOP("the disk does not read back as written: use another disk");
        }
        BlockDev_Update(bd);
    }
    rc = RETURN_OK;
done:
#undef STOP
    if (inhibited) pf->inhibit(pf->ud, vi, FALSE, NULL, 0);
    if (b) FreeVec(b);
    if (img) BlockDev_Close(img);
    return rc;
}
