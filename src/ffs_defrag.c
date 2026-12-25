/*
 * ffs_defrag.c - FFS move engine (see ffs_defrag.h for the contract).
 */
#include <exec/types.h>
#include <exec/memory.h>
#include <dos/dos.h>
#include <proto/exec.h>
#include "clib.h"
#include "be.h"
#include "fsmap.h"
#include "fsmap_int.h"
#include "ffs_core.h"
#include "ffs_defrag.h"
#include "carr.h"

#define CHUNK        32                 /* data blocks per copy I/O */
#define MAX_OPEN     4096               /* locks on the volume we are willing to skip around */
#define ROUNDS       6                  /* tries for files that need room made */
#define WINDOWS      32                 /* cheapest stretches looked at closer, per file */
#define TOP_RUNS     256                /* largest free runs a clearing is planned with */
#define MAX_EVICT    256                /* most whole files moved out of one stretch */
#define JOURNAL_MAGIC 0x41444A31UL      /* 'ADJ1' */
#define J_MAGIC 0
#define J_STATE 1
#define J_HDR   2
#define J_IMGLEN 3
#define J_SEQ   4

/* A stretch of blocks holding data and extension blocks of one file.  The
 * table has every stretch that may be moved; a block that is in use but in
 * no stretch stays where it is (file headers, directories, root, bitmap,
 * the journal, open files, files with a broken chain). */
struct Stretch {
    ULONG blk;                       /* table key */
    ULONG len;                       /* | ST_FRAG: the file's data is in several runs */
    ULONG key;                       /* the file's header block */
};
#define ST_FRAG   0x80000000UL
#define ST_LEN(l) ((l) & ~ST_FRAG)

/* A file's blocks, in file order. */
struct FileMap {
    ULONG  key;
    ULONG *blk, nblk;                /* data blocks */
    ULONG *ext, next;                /* extension blocks */
    ULONG  runs;
};

struct Run { ULONG blk, len; };

struct Eng {
    struct FfsVol v;
    const struct VolumeInfo *vi;
    const struct FfsDefragOpts *o;
    const struct FfsDefragPlatform *pf;
    BOOL   jext;                     /* journal in pf->journal_io, not in the volume */
    FfsDefragLog  log;
    FfsDefragMove move;
    void *ud;
    struct FfsDefragStats *st;
    char *err; ULONG errlen;
    /* journal */
    ULONG jkey;                  /* header key of the journal file, 0 = none */
    ULONG jblk[FFS_JOURNAL_BLOCKS];
    ULONG jcount;
    ULONG payload;               /* usable bytes per journal data block */
    ULONG jseq;
    /* candidates */
    struct UStack cands;
    struct UStack later;             /* key, need pairs: no free run large enough so far */
    /* making room */
    struct Carr   tab;               /* struct Stretch, sorted by block */
    BOOL          tab_ok;            /* the table is complete */
    BOOL          crossed;           /* a block belongs to two files */
    struct UStack str;               /* stretches of one file: blk, len pairs */
    struct UStack items;             /* cheapest_windows(): blk, len pairs */
    struct Run    top[TOP_RUNS];     /* largest free runs, longest first */
    struct Run    plan[TOP_RUNS + 1];
    ULONG         ntop;
    ULONG *open;                     /* sorted keys of locked objects, after inhibit */
    ULONG  nopen;
    /* buffers */
    UBYTE *hdr, *img, *jbuf, *chunk, *chunk2, *extb;
    BOOL writes_begun;
    BOOL bm_bad;                     /* a header block is marked free in the bitmap */
};

static void putl(UBYTE *b, ULONG li, ULONG v)
{
    b[li * 4] = (UBYTE)(v >> 24); b[li * 4 + 1] = (UBYTE)(v >> 16);
    b[li * 4 + 2] = (UBYTE)(v >> 8); b[li * 4 + 3] = (UBYTE)v;
}

static void elog(struct Eng *e, const char *fmt, ...)
{
    char line[200];
    va_list ap;
    if (!e->log) return;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    e->log(e->ud, line);
}

static void seterr(struct Eng *e, const char *msg)
{
    if (e->err && e->errlen) strncpy(e->err, msg, e->errlen - 1);
}

static void name_of(const struct Eng *e, const UBYTE *hdr, char *out, ULONG outlen)
{
    const UBYTE *nm = hdr + (e->v.nlongs - FFS_E_NAME) * 4;
    ULONG n = nm[0];
    if (n > 30) n = 30;
    if (n >= outlen) n = outlen - 1;
    memcpy(out, nm + 1, n);
    out[n] = '\0';
}

/* ------------------------------------------------------------------ */
/* journal                                                             */
/* ------------------------------------------------------------------ */

static BOOL journal_find(struct Eng *e)
{
    ULONG nblk = 0, runs = 0, next = 0;
    if (e->jext) {                       /* sidecar: one FS block per index */
        e->jkey = 0;
        e->jcount = FFS_JOURNAL_BLOCKS;
        e->payload = e->v.bsz;
        return TRUE;
    }
    e->jkey = ffs_root_lookup(&e->v, FFS_JOURNAL_NAME);
    if (!e->jkey) return FALSE;
    if (!ffs_read(&e->v, e->jkey, 1, e->hdr) || !ffs_is_header(e->hdr, e->v.nlongs, FFS_T_SHORT, FFS_ST_FILE))
        return FALSE;
    if (!ffs_file_layout(&e->v, e->hdr, e->jblk, FFS_JOURNAL_BLOCKS, NULL, 0, &nblk, &runs, &next))
        return FALSE;
    e->jcount  = nblk > FFS_JOURNAL_BLOCKS ? FFS_JOURNAL_BLOCKS : nblk;
    e->payload = e->v.ofs ? e->v.bsz - FFS_OFS_HDR : e->v.bsz;
    /* record block + enough blocks for one header image */
    return e->jcount >= 1 + (e->v.bsz + e->payload - 1) / e->payload;
}

/* Write len bytes of data into the payload of journal data block idx. */
static BOOL journal_put(struct Eng *e, ULONG idx, const UBYTE *data, ULONG len)
{
    UBYTE *b = e->jbuf;
    ULONG off = e->v.ofs ? FFS_OFS_HDR : 0;
    if (e->jext) return e->pf->journal_io(e->pf->ud, TRUE, idx * e->v.bsz, (void *)data, len);
    if (!ffs_read(&e->v, e->jblk[idx], 1, b)) return FALSE;
    memset(b + off, 0, e->payload);
    memcpy(b + off, data, len);
    if (e->v.ofs) ffs_set_checksum(b, e->v.nlongs, FFS_OFSL_CHK);
    return ffs_write(&e->v, e->jblk[idx], 1, b);
}

static BOOL journal_get(struct Eng *e, ULONG idx, UBYTE *data, ULONG len)
{
    UBYTE *b = e->jbuf;
    ULONG off = e->v.ofs ? FFS_OFS_HDR : 0;
    if (e->jext) return e->pf->journal_io(e->pf->ud, FALSE, idx * e->v.bsz, data, len);
    if (!ffs_read(&e->v, e->jblk[idx], 1, b)) return FALSE;
    memcpy(data, b + off, len);
    return TRUE;
}

/* state 1: image (bsz bytes) of header hdrkey is about to be committed.
 * Image blocks go first, the record last, so a half-written entry is
 * never believed. */
static BOOL journal_set(struct Eng *e, ULONG state, ULONG hdrkey, const UBYTE *image)
{
    UBYTE rec[32];
    if (state == 1) {
        ULONG done = 0, idx = 1;
        while (done < e->v.bsz) {
            ULONG n = e->v.bsz - done;
            if (n > e->payload) n = e->payload;
            if (!journal_put(e, idx++, image + done, n)) return FALSE;
            done += n;
        }
    }
    memset(rec, 0, sizeof(rec));
    putl(rec, J_MAGIC, JOURNAL_MAGIC);
    putl(rec, J_STATE, state);
    putl(rec, J_HDR, hdrkey);
    putl(rec, J_IMGLEN, state ? e->v.bsz : 0);
    putl(rec, J_SEQ, ++e->jseq);
    return journal_put(e, 0, rec, sizeof(rec));
}

/* On start: finish a commit that a crash may have torn. */
static BOOL journal_recover(struct Eng *e)
{
    UBYTE rec[32];
    ULONG hdrkey, imglen;
    if (!journal_get(e, 0, rec, sizeof(rec))) return FALSE;
    if (be32(rec, 0) != JOURNAL_MAGIC) return TRUE;             /* fresh file */
    e->jseq = be32(rec, J_SEQ * 4);
    if (be32(rec, J_STATE * 4) != 1) return TRUE;
    hdrkey = be32(rec, J_HDR * 4);
    imglen = be32(rec, J_IMGLEN * 4);
    if (imglen != e->v.bsz || hdrkey < e->v.reserved || hdrkey >= e->v.nblocks) return TRUE;
    {
        ULONG done = 0, idx = 1;
        while (done < imglen) {
            ULONG n = imglen - done;
            if (n > e->payload) n = e->payload;
            if (!journal_get(e, idx++, e->img + done, n)) return FALSE;
            done += n;
        }
    }
    if (!ffs_checksum_ok(e->img, e->v.nlongs) || bel(e->img, FFS_L_OWNKEY) != hdrkey) return TRUE;
    if (!ffs_read(&e->v, hdrkey, 1, e->hdr)) return FALSE;
    if (ffs_checksum_ok(e->hdr, e->v.nlongs) && bel(e->hdr, FFS_L_OWNKEY) == hdrkey) {
        /* old or new header is intact either way: nothing to repair */
    } else {
        elog(e, "Journal: repairing torn header block %lu", (unsigned long)hdrkey);
        BlockDev_ArmWrites(e->v.bd);
        if (!ffs_write(&e->v, hdrkey, 1, e->img)) return FALSE;
        e->st->repaired++;
    }
    BlockDev_ArmWrites(e->v.bd);
    return journal_set(e, 0, 0, NULL);
}

/* The root block is rewritten twice per run (flag off, flag on).  A torn
 * root write would make the whole volume unmountable, so its new image is
 * journaled first like any header; see recover_root() for the other half. */
static BOOL root_flag_journaled(struct Eng *e, BOOL valid)
{
    struct FfsVol *v = &e->v;
    memcpy(e->img, v->rootbuf, v->bsz);
    putl(e->img, v->nlongs - FFS_E_BMFLAG, valid ? 0xFFFFFFFFUL : 0);
    ffs_set_checksum(e->img, v->nlongs, FFS_L_CHECKSUM);
    if (!journal_set(e, 1, v->root, e->img)) return FALSE;
    if (!ffs_write_root_flag(v, valid)) return FALSE;
    return journal_set(e, 0, 0, NULL);
}

/* Disaster path: the root block does not verify.  Scan the partition for
 * the journal file's header (its name is unique enough), and if the
 * journal holds a committed image for the root key, write it back.
 * Reads the whole partition in the worst case; only runs when the volume
 * is already unmountable, so the cost is acceptable. */
static BOOL recover_root(struct Eng *e, struct BlockDev *bd, const struct VolumeInfo *vi)
{
    struct FfsVol t;
    UBYTE *buf, *rec;
    ULONG blk, jkey = 0, root, i, n;
    BOOL ok = FALSE;

    memset(&t, 0, sizeof(t));
    t.bd = bd; t.part_start = vi->start_block; t.spb = vi->spb ? vi->spb : 1;
    t.bsz = vi->sector_size * t.spb; t.nlongs = t.bsz / 4; t.nblocks = vi->num_blocks / t.spb;
    t.reserved = vi->reserved ? vi->reserved : 2; t.tsize = t.nlongs - 56;
    t.ofs = (vi->dostype & 1) == 0; t.intl = (vi->dostype & 7) >= 2;
    if (t.nlongs < 128 || t.nlongs > 8192 || t.nblocks < 8) return FALSE;
    root = (t.nblocks - 1 + t.reserved) / 2;

    buf = (UBYTE *)AllocVec(t.bsz * (CHUNK + 2), MEMF_PUBLIC);
    if (!buf) return FALSE;
    rec = buf + t.bsz * CHUNK;
    elog(e, "Root block damaged - searching for the journal file");
    if (e->jext) jkey = 1;                       /* sidecar: nothing to find on disk */
    for (blk = t.reserved; blk < t.nblocks && !jkey; blk += n) {
        n = t.nblocks - blk; if (n > CHUNK) n = CHUNK;
        if (!ffs_read(&t, blk, n, buf)) continue;
        for (i = 0; i < n; i++) {
            const UBYTE *b = buf + i * t.bsz;
            const UBYTE *nm = b + (t.nlongs - FFS_E_NAME) * 4;
            if (bel(b, 0) != FFS_T_SHORT || (LONG)bel(b, t.nlongs - FFS_E_SECTYPE) != FFS_ST_FILE) continue;
            if (nm[0] != strlen(FFS_JOURNAL_NAME) || memcmp(nm + 1, FFS_JOURNAL_NAME, nm[0]) != 0) continue;
            if (!ffs_checksum_ok(b, t.nlongs) || bel(b, FFS_L_OWNKEY) != blk + i) continue;
            jkey = blk + i;
            memcpy(e->hdr, b, t.bsz);
            break;
        }
    }
    if (!jkey) { elog(e, "Journal file not found"); goto out; }
    {
        ULONG nblk = 0, runs = 0, next = 0;
        struct FfsVol *save = &e->v;
        struct FfsVol keep = *save;
        *save = t;                                   /* journal helpers work on e->v */
        e->jkey = jkey;
        if (e->jext || ffs_file_layout(save, e->hdr, e->jblk, FFS_JOURNAL_BLOCKS, NULL, 0, &nblk, &runs, &next)) {
            e->jcount  = e->jext ? FFS_JOURNAL_BLOCKS : (nblk > FFS_JOURNAL_BLOCKS ? FFS_JOURNAL_BLOCKS : nblk);
            e->payload = e->jext ? t.bsz : (t.ofs ? t.bsz - FFS_OFS_HDR : t.bsz);
            /* the root is at the computed place or where the boot block
             * points (ffs_open accepts both); the record names which */
            ULONG alt = 0, rkey = e->jcount >= 1 && journal_get(e, 0, rec, 32) ? be32(rec, J_HDR * 4) : 0;
            if (ffs_read(save, 0, 1, e->chunk)) alt = bel(e->chunk, 2);
            if (rkey && (rkey == root || (alt && rkey == alt))) root = rkey;
            if (e->jcount >= 1 && journal_get(e, 0, rec, 32) && be32(rec, 0) == JOURNAL_MAGIC &&
                be32(rec, J_STATE * 4) == 1 && be32(rec, J_HDR * 4) == root && be32(rec, J_IMGLEN * 4) == t.bsz) {
                ULONG done = 0, idx = 1;
                BOOL got = TRUE;
                while (done < t.bsz && got) {
                    ULONG m = t.bsz - done; if (m > e->payload) m = e->payload;
                    got = journal_get(e, idx++, e->img + done, m);
                    done += m;
                }
                if (got && ffs_is_header(e->img, t.nlongs, FFS_T_SHORT, FFS_ST_ROOT)) {
                    BlockDev_ArmWrites(bd);
                    if (ffs_write(save, root, 1, e->img)) {
                        elog(e, "Journal: root block %lu restored", (unsigned long)root);
                        e->st->repaired++;
                        ok = TRUE;
                    }
                }
            }
        }
        *save = keep;
        e->jkey = 0; e->jcount = 0;
    }
out:
    FreeVec(buf);
    return ok;
}

/* ------------------------------------------------------------------ */
/* candidates                                                          */
/* ------------------------------------------------------------------ */

static void free_file(struct FileMap *f)
{
    if (f->blk) FreeVec(f->blk);
    if (f->ext) FreeVec(f->ext);
    memset(f, 0, sizeof(*f));
}

/* Block lists of the file whose header is in hdr.  0 = ok, 1 = broken
 * chain, 2 = out of memory; free_file() after 0 only. */
static int map_file(struct Eng *e, ULONG key, const UBYTE *hdr, struct FileMap *f)
{
    memset(f, 0, sizeof(*f));
    f->key = key;
    if (!ffs_file_layout(&e->v, hdr, NULL, 0, NULL, 0, &f->nblk, &f->runs, &f->next)) return 1;
    f->blk = (ULONG *)AllocVec((f->nblk + 1) * 4, MEMF_PUBLIC);
    f->ext = (ULONG *)AllocVec((f->next + 1) * 4, MEMF_PUBLIC);
    if (!f->blk || !f->ext) { free_file(f); return 2; }
    if (!ffs_file_layout(&e->v, hdr, f->blk, f->nblk, f->ext, f->next, &f->nblk, &f->runs, &f->next)) {
        free_file(f);
        return 1;
    }
    return 0;
}

static BOOL add_runs(struct UStack *s, const ULONG *b, ULONG n)
{
    ULONG i, start = 0;
    for (i = 1; i <= n; i++)
        if (i == n || b[i] != b[i - 1] + 1) {
            if (!ustack_push(s, b[start]) || !ustack_push(s, i - start)) return FALSE;
            start = i;
        }
    return TRUE;
}

/* e->str = the file's stretches: data and extension blocks as sorted,
 * merged block ranges. */
static BOOL file_stretches(struct Eng *e, const struct FileMap *f)
{
    ULONG *v, n, gap, i, j, w = 0;
    e->str.n = 0;
    if (f->nblk && !add_runs(&e->str, f->blk, f->nblk)) return FALSE;
    if (f->next && !add_runs(&e->str, f->ext, f->next)) return FALSE;
    v = e->str.v; n = e->str.n / 2;
    for (gap = n / 2; gap > 0; gap /= 2)
        for (i = gap; i < n; i++) {
            ULONG b = v[2 * i], l = v[2 * i + 1];
            for (j = i; j >= gap && v[2 * (j - gap)] > b; j -= gap) {
                v[2 * j] = v[2 * (j - gap)]; v[2 * j + 1] = v[2 * (j - gap) + 1];
            }
            v[2 * j] = b; v[2 * j + 1] = l;
        }
    for (i = 0; i < n; i++) {
        if (w && v[2 * (w - 1)] + v[2 * (w - 1) + 1] == v[2 * i]) v[2 * (w - 1) + 1] += v[2 * i + 1];
        else { v[2 * w] = v[2 * i]; v[2 * w + 1] = v[2 * i + 1]; w++; }
    }
    e->str.n = 2 * w;
    return TRUE;
}

/* Out of memory only costs the room making, not the run. */
static void tab_lost(struct Eng *e)
{
    e->tab_ok = FALSE;
    carr_free(&e->tab);
}

static void tab_add(struct Eng *e, const struct FileMap *f)
{
    ULONG i;
    if (!e->tab_ok) return;
    if (!file_stretches(e, f)) { tab_lost(e); return; }
    for (i = 0; i < e->str.n; i += 2) {
        struct Stretch s;
        struct CarrPos p;
        const struct Stretch *o;
        s.blk = e->str.v[i];
        s.len = e->str.v[i + 1] | (f->runs > 1 ? ST_FRAG : 0);
        s.key = f->key;
        if (carr_find(&e->tab, s.blk, &p)) {
            o = (const struct Stretch *)carr_at(&e->tab, &p);
            if (o->blk + ST_LEN(o->len) > s.blk) e->crossed = TRUE;
            carr_next(&e->tab, &p);
        }
        o = (const struct Stretch *)carr_at(&e->tab, &p);
        if (o && s.blk + ST_LEN(s.len) > o->blk) e->crossed = TRUE;
        if (!carr_insert(&e->tab, &p, &s)) { tab_lost(e); return; }
    }
}

static void tab_remove(struct Eng *e, const struct FileMap *f)
{
    ULONG i;
    if (!e->tab_ok) return;
    if (!file_stretches(e, f)) { tab_lost(e); return; }
    for (i = 0; i < e->str.n; i += 2) {
        struct CarrPos p;
        const struct Stretch *o;
        if (!carr_find(&e->tab, e->str.v[i], &p)) { tab_lost(e); return; }
        o = (const struct Stretch *)carr_at(&e->tab, &p);
        if (o->blk != e->str.v[i] || o->key != f->key) { tab_lost(e); return; }   /* cannot happen */
        carr_remove(&e->tab, &p);
    }
}

static BOOL collect_cb(void *ud, ULONG key, const UBYTE *hdr, LONG sectype)
{
    struct Eng *e = (struct Eng *)ud;
    struct FileMap f;
    ULONG i;
    int r;
    if (ffs_bm_isfree(&e->v, key)) e->bm_bad = TRUE;
    if (sectype != FFS_ST_FILE || key == e->jkey) return TRUE;
    r = map_file(e, key, hdr, &f);
    if (r == 2) { seterr(e, "out of memory"); return FALSE; }
    if (r) {
        char nm[32];
        name_of(e, hdr, nm, sizeof(nm));
        elog(e, "Skipping %s: broken block chain", nm);
        e->st->skipped_error++;
        return TRUE;
    }
    for (i = 0; i < f.nblk && !e->bm_bad; i++) if (ffs_bm_isfree(&e->v, f.blk[i])) e->bm_bad = TRUE;
    for (i = 0; i < f.next && !e->bm_bad; i++) if (ffs_bm_isfree(&e->v, f.ext[i])) e->bm_bad = TRUE;
    if (!(e->nopen && keyset_has(e->open, e->nopen, key))) tab_add(e, &f);
    if (f.runs > 1) {
        e->st->candidates++;
        e->st->cand_blocks += f.nblk;
        if (!ustack_push(&e->cands, key)) { free_file(&f); seterr(e, "out of memory"); return FALSE; }
    }
    free_file(&f);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* one file                                                            */
/* ------------------------------------------------------------------ */

/* Read the file's header into e->hdr and map its blocks.  Files the walk
 * found intact and nobody else can touch, so anything but 0 is a skip. */
static int load_file(struct Eng *e, ULONG key, struct FileMap *f)
{
    if (!ffs_read(&e->v, key, 1, e->hdr) || !ffs_is_header(e->hdr, e->v.nlongs, FFS_T_SHORT, FFS_ST_FILE)) {
        memset(f, 0, sizeof(*f));
        return 1;
    }
    return map_file(e, key, e->hdr, f);
}

/* Copy the n data blocks src[] to the free run at dest, chunked, grouping
 * consecutive source blocks per read, and read everything back.  OFS: each
 * block points at the next one, the last one at after. */
static BOOL copy_data(struct Eng *e, const ULONG *src, ULONG n, ULONG dest, ULONG after)
{
    struct FfsVol *v = &e->v;
    ULONG i, c, k;
    for (i = 0; i < n; i += c) {
        c = n - i < CHUNK ? n - i : CHUNK;
        for (k = 0; k < c; ) {
            ULONG run = 1;
            while (k + run < c && src[i + k + run] == src[i + k] + run) run++;
            if (!ffs_read(v, src[i + k], run, e->chunk + k * v->bsz)) { seterr(e, "read error in file data"); return FALSE; }
            k += run;
        }
        if (v->ofs) {
            for (k = 0; k < c; k++) {
                UBYTE *b = e->chunk + k * v->bsz;
                putl(b, FFS_OFSL_NEXT, i + k + 1 < n ? dest + i + k + 1 : after);
                ffs_set_checksum(b, v->nlongs, FFS_OFSL_CHK);
            }
        }
        if (!ffs_write(v, dest + i, c, e->chunk)) { seterr(e, "write error copying file data"); return FALSE; }
        if (!ffs_read(v, dest + i, c, e->chunk2) || memcmp(e->chunk, e->chunk2, c * v->bsz) != 0) {
            seterr(e, "verify failed: copied data reads back differently"); return FALSE;
        }
    }
    return TRUE;
}

/* A block nothing points at yet: written and read back. */
static BOOL write_new(struct Eng *e, ULONG blk, const UBYTE *b)
{
    if (!ffs_write(&e->v, blk, 1, b)) { seterr(e, "write error on extension block"); return FALSE; }
    if (!ffs_read(&e->v, blk, 1, e->chunk2) || memcmp(b, e->chunk2, e->v.bsz) != 0) {
        seterr(e, "verify failed on extension block"); return FALSE;
    }
    return TRUE;
}

/* The commit: rewrite block key (a file header or an extension block) in
 * place with the image in e->img, journaled first. */
static BOOL commit_block(struct Eng *e, ULONG key)
{
    ffs_set_checksum(e->img, e->v.nlongs, FFS_L_CHECKSUM);
    if (!journal_set(e, 1, key, e->img)) { seterr(e, "journal write failed"); return FALSE; }
    if (!ffs_write(&e->v, key, 1, e->img)) {
        seterr(e, "header write failed - run again to let the journal repair it");
        e->st->needs_validation = TRUE;
        return FALSE;
    }
    return TRUE;
}

/* After a commit, with the RAM bitmap up to date. */
static BOOL commit_done(struct Eng *e)
{
    if (!ffs_bm_flush(&e->v)) { seterr(e, e->v.err); e->st->needs_validation = TRUE; return FALSE; }
    BlockDev_Update(e->v.bd);
    if (!journal_set(e, 0, 0, NULL)) { seterr(e, "journal clear failed"); e->st->needs_validation = TRUE; return FALSE; }
    return TRUE;
}

static void report(struct Eng *e, const ULONG *b, ULONG n, UBYTE cls)
{
    ULONG i, start = 0;
    if (!e->move) return;
    for (i = 1; i <= n; i++)
        if (i == n || b[i] != b[i - 1] + 1) { e->move(e->ud, b[start], i - start, cls); start = i; }
}

/* Blocks the file takes when it is contiguous. */
static ULONG file_size(const struct Eng *e, const struct FileMap *f)
{
    return f->nblk + (f->nblk ? (f->nblk - 1) / e->v.tsize : 0);
}

/* Write the whole file anew into the nto free runs at to[] (file_size()
 * blocks, the last run may be longer): extension blocks first, then the
 * data, committed by one write of the header.  With one run the file is
 * contiguous afterwards.  e->hdr is the file's header.  FALSE = fatal error
 * (err set). */
static BOOL move_file(struct Eng *e, const struct FileMap *f, const struct Run *to, ULONG nto)
{
    struct FfsVol *v = &e->v;
    ULONG need = file_size(e, f), kext = need - f->nblk, i, k, r;
    ULONG *at = (ULONG *)AllocVec((need + 1) * 4, MEMF_PUBLIC), *data = at + kext;    /* the new places */
    struct FileMap g;
    BOOL ok = FALSE;

    if (!at) { seterr(e, "out of memory"); return FALSE; }
    for (i = 0, r = 0; r < nto; r++) for (k = 0; k < to[r].len && i < need; k++) at[i++] = to[r].blk + k;
    at[need] = 0;
    if (i < need) { seterr(e, "no free block left"); goto done; }

    if (!e->o->dry_run) {
        for (i = 0; i < f->nblk; i += k) {
            for (k = 1; i + k < f->nblk && data[i + k] == data[i] + k; k++) ;
            if (!copy_data(e, f->blk + i, k, data[i], data[i + k])) goto done;       /* 0 after the last */
        }
        for (i = 0; i < kext; i++) {
            UBYTE *b = e->extb;
            ULONG first = v->tsize * (i + 1), cnt = f->nblk - first;
            if (cnt > v->tsize) cnt = v->tsize;
            memset(b, 0, v->bsz);
            putl(b, FFS_L_TYPE, FFS_T_LIST);
            putl(b, FFS_L_OWNKEY, at[i]);
            putl(b, FFS_L_HIGHSEQ, cnt);
            putl(b, FFS_L_FIRSTDATA, data[first]);
            for (k = 0; k < cnt; k++) putl(b, v->nlongs - 51 - k, data[first + k]);
            putl(b, v->nlongs - FFS_E_PARENT, f->key);
            putl(b, v->nlongs - FFS_E_EXTENSION, i + 1 < kext ? at[i + 1] : 0);
            putl(b, v->nlongs - FFS_E_SECTYPE, (ULONG)FFS_ST_FILE);
            ffs_set_checksum(b, v->nlongs, FFS_L_CHECKSUM);
            if (!write_new(e, at[i], b)) goto done;
        }
        memcpy(e->img, e->hdr, v->bsz);
        for (k = 0; k < v->tsize; k++) putl(e->img, v->nlongs - 51 - k, k < f->nblk ? data[k] : 0);
        putl(e->img, FFS_L_HIGHSEQ, f->nblk < v->tsize ? f->nblk : v->tsize);
        putl(e->img, FFS_L_FIRSTDATA, data[0]);
        putl(e->img, v->nlongs - FFS_E_EXTENSION, kext ? at[0] : 0);
        if (!commit_block(e, f->key)) goto done;
    }

    for (i = 0; i < f->nblk; i++) ffs_bm_set(v, f->blk[i], TRUE);
    for (i = 0; i < f->next; i++) ffs_bm_set(v, f->ext[i], TRUE);
    for (i = 0; i < need; i++)    ffs_bm_set(v, at[i], FALSE);
    if (e->o->dry_run) { ok = TRUE; goto done; }
    if (!commit_done(e)) goto done;

    g = *f;
    g.blk = data; g.ext = at; g.next = kext; g.runs = nto;
    tab_remove(e, f);
    tab_add(e, &g);
    report(e, f->blk, f->nblk, BLK_FREE);
    report(e, f->ext, f->next, BLK_FREE);
    report(e, at, kext, BLK_META);
    report(e, data, f->nblk, nto > 1 ? BLK_FRAG : BLK_DATA);
    ok = TRUE;
done:
    FreeVec(at);
    return ok;
}

/* The same into one run. */
static BOOL move_file_to(struct Eng *e, const struct FileMap *f, ULONG dest)
{
    struct Run to;
    to.blk = dest; to.len = file_size(e, f);
    return move_file(e, f, &to, 1);
}

/* A free run outside [lo, hi) for up to n blocks: one that holds them all
 * if there is one, else the largest.  *n = how many fit; 0 = none free. */
static ULONG some_run(struct Eng *e, ULONG lo, ULONG hi, ULONG *n)
{
    ULONG at = ffs_bm_find_run_ex(&e->v, *n, lo, hi), len, best = 0, best_len = 0, part;
    if (at) return at;
    while (ffs_bm_next_run(&e->v, &at, &len)) {
        ULONG end = at + len;
        if (end <= lo || at >= hi) { if (len > best_len) { best = at; best_len = len; } }
        else {
            part = lo > at ? lo - at : 0;  if (part > best_len) { best = at; best_len = part; }
            part = end > hi ? end - hi : 0; if (part > best_len) { best = hi; best_len = part; }
        }
        at = end;
    }
    *n = best_len;
    return best;
}

/* FFS only: part of a file's data has been copied, and e->img is the block
 * listing it (key: the header or an extension block; cnt data blocks from
 * index first on) with the new places filled in, which are marked used.
 * Commit that by rewriting the block in place, then free the old places. */
static BOOL commit_list(struct Eng *e, struct FileMap *f, ULONG key, ULONG first, ULONG cnt)
{
    struct FfsVol *v = &e->v;
    ULONG i;
    if (bel(e->img, FFS_L_FIRSTDATA) == f->blk[first])
        putl(e->img, FFS_L_FIRSTDATA, bel(e->img, v->nlongs - 51));
    if (!commit_block(e, key)) return FALSE;
    for (i = 0; i < cnt; ) {
        ULONG n = 0, *b = f->blk + first + i;
        while (i + n < cnt && bel(e->img, v->nlongs - 51 - (i + n)) != b[n]) n++;
        if (!n) { i++; continue; }
        report(e, b, n, BLK_FREE);
        for (; n > 0; n--, b++, i++) { ffs_bm_set(v, *b, TRUE); *b = bel(e->img, v->nlongs - 51 - i); }
    }
    report(e, f->blk + first, cnt, BLK_FRAG);
    return commit_done(e);
}

/* FFS only: move what a fragmented file has in [lo, hi) to free blocks
 * outside, in as many pieces as it takes.  Each step is committed by
 * rewriting one block in place: the header or the extension block that
 * lists the moved data, or, for an extension block that moves itself, the
 * one before it in the chain.  FALSE = fatal error. */
static BOOL scatter(struct Eng *e, struct FileMap *f, ULONG lo, ULONG hi)
{
    struct FfsVol *v = &e->v;
    ULONG t, first = 0, i;
#define INSIDE(b) ((b) >= lo && (b) < hi)

    tab_remove(e, f);
    for (t = 0; t <= f->next; t++) {
        ULONG key = t ? f->ext[t - 1] : f->key, cnt, moved = 0;
        if (!ffs_read(v, key, 1, e->img)) { seterr(e, "read error in a file header"); return FALSE; }
        cnt = bel(e->img, FFS_L_HIGHSEQ);
        if (first + cnt > f->nblk) { seterr(e, "file changed under the run"); return FALSE; }
        for (i = 0; i < cnt; ) {
            ULONG n = 0, k, dest;
            if (!INSIDE(f->blk[first + i])) { i++; continue; }
            while (i + n < cnt && INSIDE(f->blk[first + i + n])) n++;
            dest = some_run(e, lo, hi, &n);
            if (!dest) { seterr(e, "no free block left"); return FALSE; }     /* can_clear() counted them */
            if (!copy_data(e, f->blk + first + i, n, dest, 0)) return FALSE;
            for (k = 0; k < n; k++) {
                ffs_bm_set(v, dest + k, FALSE);
                putl(e->img, v->nlongs - 51 - (i + k), dest + k);
            }
            i += n; moved += n;
        }
        if (moved) {
            if (!commit_list(e, f, key, first, cnt)) return FALSE;
            e->st->moved_aside_blocks += moved;
        }
        first += cnt;
    }
    for (t = 0; t < f->next; t++) {
        ULONG was = f->ext[t], prev = t ? f->ext[t - 1] : f->key, n = 1, dest;
        if (!INSIDE(was)) continue;
        dest = some_run(e, lo, hi, &n);
        if (!dest) { seterr(e, "no free block left"); return FALSE; }
        if (!ffs_read(v, was, 1, e->extb) || !ffs_read(v, prev, 1, e->img)) { seterr(e, "read error in a file header"); return FALSE; }
        putl(e->extb, FFS_L_OWNKEY, dest);
        ffs_set_checksum(e->extb, v->nlongs, FFS_L_CHECKSUM);
        if (!write_new(e, dest, e->extb)) return FALSE;
        putl(e->img, v->nlongs - FFS_E_EXTENSION, dest);
        if (!commit_block(e, prev)) return FALSE;
        ffs_bm_set(v, dest, FALSE);
        ffs_bm_set(v, was, TRUE);
        f->ext[t] = dest;
        if (!commit_done(e)) return FALSE;
        if (e->move) { e->move(e->ud, was, 1, BLK_FREE); e->move(e->ud, dest, 1, BLK_META); }
        e->st->moved_aside_blocks++;
    }
#undef INSIDE
    tab_add(e, f);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* making room                                                         */
/* ------------------------------------------------------------------ */

/* Can this stretch be moved out of the way, given the largest free run?
 * A file in one run stays in one: it goes as a whole.  The pieces of a
 * fragmented file go wherever there is room, on FFS: on OFS a block's place
 * is also in the block before it, so there they stay. */
static BOOL movable(const struct Eng *e, const struct Stretch *s, ULONG largest)
{
    return s->len & ST_FRAG ? !e->v.ofs : s->len <= largest;
}

/* e->top = the largest free runs, longest first. */
static void top_runs(struct Eng *e)
{
    ULONG at = 0, len, i;
    e->ntop = 0;
    while (ffs_bm_next_run(&e->v, &at, &len)) {
        if (e->ntop < TOP_RUNS || len > e->top[e->ntop - 1].len) {
            if (e->ntop < TOP_RUNS) e->ntop++;
            for (i = e->ntop - 1; i > 0 && e->top[i - 1].len < len; i--) e->top[i] = e->top[i - 1];
            e->top[i].blk = at; e->top[i].len = len;
        }
        at += len;
    }
}

struct Window { ULONG lo, cost; };

/* One more item at the right end: every window of need blocks that starts
 * at an item's start and now fits.  Items are free runs and stretches that
 * may be moved, with nothing in between; *head is the first one that still
 * starts a window, *used and *count what its window would have to move. */
struct Scan { struct Window *w; ULONG nw, need, head, used, count; };

static BOOL scan_item(struct Eng *e, struct Scan *s, ULONG blk, ULONG len, BOOL used, BOOL loose)
{
    if (!ustack_push(&e->items, blk) || !ustack_push(&e->items, len | (used ? ST_FRAG : 0))) return FALSE;
    if (used) { s->used += len; s->count++; }
    while (s->head < e->items.n && blk + len - e->items.v[s->head] >= s->need) {
        ULONG lo = e->items.v[s->head], l = e->items.v[s->head + 1], cost = s->used + 8 * s->count, i;
        if (loose) cost -= blk + len - (lo + s->need);        /* only the part inside has to go */
        if (s->nw < WINDOWS || cost < s->w[s->nw - 1].cost) {
            if (s->nw < WINDOWS) s->nw++;
            for (i = s->nw - 1; i > 0 && s->w[i - 1].cost > cost; i--) s->w[i] = s->w[i - 1];
            s->w[i].lo = lo; s->w[i].cost = cost;
        }
        if (l & ST_FRAG) { s->used -= ST_LEN(l); s->count--; }
        s->head += 2;
    }
    return TRUE;
}

static void scan_reset(struct Eng *e, struct Scan *s)
{
    e->items.n = 0; s->head = 0; s->used = 0; s->count = 0;
}

/* The WINDOWS places of need blocks with the least to move out of them,
 * cheapest first.  Returns how many. */
static ULONG cheapest_windows(struct Eng *e, ULONG need, ULONG largest, struct Window *w)
{
    struct Scan s;
    struct CarrPos p;
    ULONG pos = e->v.reserved;
    p.ci = 0; p.pos = 0;
    s.w = w; s.nw = 0; s.need = need;
    scan_reset(e, &s);
    for (;;) {
        const struct Stretch *t = (const struct Stretch *)carr_at(&e->tab, &p);
        ULONG end = t ? t->blk : e->v.nblocks;
        while (pos < end) {                          /* the gap: free runs and blocks that stay */
            ULONG at = pos, len;
            if (!ffs_bm_next_run(&e->v, &at, &len) || at >= end) { scan_reset(e, &s); break; }
            if (at > pos) scan_reset(e, &s);
            if (len > end - at) len = end - at;
            if (!scan_item(e, &s, at, len, FALSE, FALSE)) return 0;
            pos = at + len;
        }
        if (!t) return s.nw;
        if (movable(e, t, largest)) { if (!scan_item(e, &s, t->blk, ST_LEN(t->len), TRUE, (t->len & ST_FRAG) != 0)) return 0; }
        else scan_reset(e, &s);
        pos = t->blk + ST_LEN(t->len);
        carr_next(&e->tab, &p);
    }
}

/* The first stretch that reaches into [lo, hi), and the ones after it. */
static const struct Stretch *first_in(struct Eng *e, ULONG lo, ULONG hi, struct CarrPos *p)
{
    const struct Stretch *t;
    if (carr_find(&e->tab, lo, p)) {
        t = (const struct Stretch *)carr_at(&e->tab, p);
        if (t->blk + ST_LEN(t->len) <= lo) carr_next(&e->tab, p);
    }
    t = (const struct Stretch *)carr_at(&e->tab, p);
    return t && t->blk < hi ? t : NULL;
}

static const struct Stretch *next_in(struct Eng *e, ULONG hi, struct CarrPos *p)
{
    const struct Stretch *t;
    if (!carr_next(&e->tab, p)) return NULL;
    t = (const struct Stretch *)carr_at(&e->tab, p);
    return t && t->blk < hi ? t : NULL;
}

/* Would everything in [lo, hi) find a place outside it?  Tried on paper
 * with the largest free runs: the whole files largest first, best fit;
 * pieces of fragmented files only need enough free blocks in total. */
static BOOL can_clear(struct Eng *e, ULONG lo, ULONG hi)
{
    ULONG len[MAX_EVICT], n = 0, i, j, np = e->ntop, loose = 0, whole = 0, avail = e->v.free_blocks, at, l;
    struct Run *pl = e->plan;
    struct CarrPos p;
    const struct Stretch *t;

    for (at = lo; ffs_bm_next_run(&e->v, &at, &l) && at < hi; at += l) avail -= (at + l > hi ? hi - at : l);
    for (i = 0; i < e->ntop; i++) {                  /* nothing may land inside */
        ULONG a = e->top[i].blk, b = a + e->top[i].len;
        pl[i] = e->top[i];
        if (b <= lo || a >= hi) continue;
        pl[i].len = a < lo ? lo - a : 0;
        if (b > hi) {
            if (!pl[i].len) { pl[i].blk = hi; pl[i].len = b - hi; }
            else { pl[e->ntop].blk = hi; pl[e->ntop].len = b - hi; np = e->ntop + 1; }
        }
    }
    for (t = first_in(e, lo, hi, &p); t; t = next_in(e, hi, &p)) {
        if (t->len & ST_FRAG) {
            ULONG a = t->blk > lo ? t->blk : lo, b = t->blk + ST_LEN(t->len);
            loose += (b < hi ? b : hi) - a;
            continue;
        }
        if (n == MAX_EVICT) return FALSE;
        for (i = n++; i > 0 && len[i - 1] < t->len; i--) len[i] = len[i - 1];
        len[i] = t->len;
        whole += t->len;
    }
    if (loose + whole > avail) return FALSE;
    for (i = 0; i < n; i++) {
        struct Run *best = NULL;
        for (j = 0; j < np; j++)
            if (pl[j].len >= len[i] && (!best || pl[j].len < best->len)) best = &pl[j];
        if (!best) return FALSE;
        best->blk += len[i]; best->len -= len[i];
    }
    return TRUE;
}

/* Get the file of a stretch out of [lo, hi).  1 = done, 0 = cannot,
 * -1 = fatal. */
static int evict(struct Eng *e, const struct Stretch *t, ULONG lo, ULONG hi)
{
    struct FileMap f;
    int r = 0;
    if (load_file(e, t->key, &f)) return 0;
    if (t->len & ST_FRAG) r = scatter(e, &f, lo, hi) ? 1 : -1;
    else {
        ULONG need = file_size(e, &f), dest = ffs_bm_find_run_ex(&e->v, need, lo, hi);
        if (dest) {
            r = move_file_to(e, &f, dest) ? 1 : -1;
            if (r > 0) e->st->moved_aside_blocks += f.nblk;
        }
    }
    if (r > 0) e->st->moved_aside++;
    free_file(&f);
    return r;
}

/* Clear need blocks in a row by moving what is there elsewhere.  Returns
 * where, 0 when that is not possible or the user stopped the run, ~0 on a
 * fatal error. */
static ULONG make_room(struct Eng *e, ULONG need)
{
    struct Window w[WINDOWS];
    ULONG n, i;

    if (need > e->v.free_blocks) return 0;
    top_runs(e);
    if (!e->ntop) return 0;
    n = cheapest_windows(e, need, e->top[0].len, w);
    for (i = 0; i < n && !can_clear(e, w[i].lo, w[i].lo + need); i++) ;
    if (i == n) return 0;
    {
        ULONG lo = w[i].lo, hi = lo + need, at = lo, len;
        for (;;) {                                   /* whole files first, largest first: they need the large runs */
            struct CarrPos p;
            struct Stretch best;
            const struct Stretch *t;
            int r;
            memset(&best, 0, sizeof(best));
            for (t = first_in(e, lo, hi, &p); t; t = next_in(e, hi, &p))
                if (!best.len || (t->len & ST_FRAG) < (best.len & ST_FRAG) ||
                    ((t->len & ST_FRAG) == (best.len & ST_FRAG) && t->len > best.len)) best = *t;
            if (!best.len) break;
            r = evict(e, &best, lo, hi);
            if (r < 0) return 0xFFFFFFFFUL;
            if (!r || !e->tab_ok) return 0;
            if (e->move && !e->move(e->ud, 0, 0, 0xFF)) { e->st->aborted = TRUE; return 0; }
        }
        return ffs_bm_next_run(&e->v, &at, &len) && at == lo && len >= need ? lo : 0;
    }
}

/* ------------------------------------------------------------------ */
/* one file, made contiguous                                           */
/* ------------------------------------------------------------------ */

#define PF_DONE    1            /* moved, or skipped for good */
#define PF_NOSPACE 0
#define PF_FATAL  -1

static int process_file(struct Eng *e, ULONG key, BOOL room, ULONG *need_out)
{
    struct FileMap f;
    ULONG need, dest, runs, aside0 = e->st->moved_aside;
    char nm[32];
    int r;

    r = load_file(e, key, &f);
    if (r) {
        if (r == 2) { seterr(e, "out of memory"); return PF_FATAL; }
        elog(e, "Skipping block %lu: header changed", (unsigned long)key);
        e->st->skipped_error++;
        return PF_DONE;
    }
    name_of(e, e->hdr, nm, sizeof(nm));
    if (f.runs <= 1) { free_file(&f); return PF_DONE; }

    runs = f.runs;
    need = file_size(e, &f);
    if (need_out) *need_out = need;
    dest = ffs_bm_find_run(&e->v, need);
    if (!dest && room && e->tab_ok) {
        free_file(&f);
        dest = make_room(e, need);
        if (dest == 0xFFFFFFFFUL) return PF_FATAL;
        if (dest) elog(e, "Made room for %s: %lu piece(s) moved aside", nm, (unsigned long)(e->st->moved_aside - aside0));
        /* its own pieces may have been in the way: read it again */
        if (dest && load_file(e, key, &f)) { seterr(e, "file changed under the run"); return PF_FATAL; }
    }
    if (!dest) {
        if (room && !e->st->aborted)
            elog(e, "No room for %s: %lu blocks, %lu pieces", nm, (unsigned long)need, (unsigned long)runs);
        free_file(&f);
        return PF_NOSPACE;
    }
    if (e->o->dry_run)
        elog(e, "Would move %s: %lu blocks in %lu pieces -> %lu..%lu", nm, (unsigned long)f.nblk,
             (unsigned long)runs, (unsigned long)dest, (unsigned long)(dest + need - 1));
    if (!move_file_to(e, &f, dest)) { free_file(&f); return PF_FATAL; }
    e->st->moved++;
    e->st->moved_blocks += f.nblk;
    if (!e->o->dry_run)
        elog(e, "Moved %s: %lu blocks, %lu pieces -> 1", nm, (unsigned long)f.nblk, (unsigned long)runs);
    free_file(&f);
    return PF_DONE;
}

/* A file that cannot be contiguous: fewer pieces are still worth having,
 * and its own may have been split to make room for others.  Write it into
 * the largest free runs when that takes at least a quarter off the number
 * of pieces.  PF_DONE when it is in one piece after all. */
static int join_pieces(struct Eng *e, ULONG key)
{
    struct FileMap f;
    ULONG need, have = 0, n, now;
    int   r = PF_NOSPACE;
    char  nm[32];
    if (load_file(e, key, &f)) return PF_NOSPACE;
    name_of(e, e->hdr, nm, sizeof(nm));
    now = f.runs;
    need = file_size(e, &f);
    top_runs(e);
    for (n = 0; n < e->ntop && have < need; n++) have += e->top[n].len;
    if (have >= need && 4 * n <= 3 * f.runs) {
        if (!move_file(e, &f, e->top, n)) r = PF_FATAL;
        else now = n;
    }
    if (r != PF_FATAL && now < f.runs) elog(e, "Joined %s: %lu pieces -> %lu", nm, (unsigned long)f.runs, (unsigned long)now);
    if (r != PF_FATAL && now == 1) {
        e->st->moved++;
        e->st->moved_blocks += f.nblk;
        r = PF_DONE;
    }
    free_file(&f);
    return r;
}

/* smallest files first, so the holes they leave merge for the larger ones */
static void sort_later(struct UStack *l)
{
    ULONG i, j, n = l->n / 2;
    for (i = 1; i < n; i++) {
        ULONG k = l->v[2 * i], nb = l->v[2 * i + 1];
        for (j = i; j > 0 && l->v[2 * j - 1] > nb; j--) { l->v[2 * j] = l->v[2 * j - 2]; l->v[2 * j + 1] = l->v[2 * j - 1]; }
        l->v[2 * j] = k; l->v[2 * j + 1] = nb;
    }
}

/* ------------------------------------------------------------------ */
/* run                                                                 */
/* ------------------------------------------------------------------ */

LONG FfsDefrag_Run(struct BlockDev *bd, const struct VolumeInfo *vi,
                   const struct FfsDefragOpts *opts, const struct FfsDefragPlatform *pf,
                   FfsDefragLog log, FfsDefragMove move, void *ud,
                   struct FfsDefragStats *stats, char *err, ULONG errlen)
{
    struct Eng *e;
    LONG rc = RETURN_ERROR;
    BOOL inhibited = FALSE, opened = FALSE, journal_made = FALSE, journal_checked = FALSE;
    ULONG i;

    memset(stats, 0, sizeof(*stats));
    if (err && errlen) err[0] = '\0';
    if (vi->fskind != FS_FFS) { if (err) strncpy(err, "not an OFS/FFS volume", errlen - 1); return RETURN_ERROR; }
    if (vi->is_boot && !opts->dry_run && !opts->live_boot) {
        if (err) strncpy(err, "the boot volume is only defragmented in live mode (LIVE), or boot from another disk", errlen - 1);
        return RETURN_ERROR;
    }

    e = (struct Eng *)AllocVec(sizeof(*e), MEMF_PUBLIC | MEMF_CLEAR);
    if (!e) { if (err) strncpy(err, "out of memory", errlen - 1); return RETURN_ERROR; }
    e->vi = vi; e->o = opts; e->log = log; e->move = move; e->ud = ud; e->st = stats;
    e->pf = pf; e->jext = pf->journal_io != NULL;
    e->err = err; e->errlen = errlen;
    carr_init(&e->tab, sizeof(struct Stretch), 256, NULL);
    e->tab_ok = carr_build(&e->tab, NULL, 0);

    if (!opts->dry_run) {
        if (!pf->create_journal(pf->ud, vi, FFS_JOURNAL_BLOCKS * vi->sector_size * (vi->spb ? vi->spb : 1), err, errlen))
            goto done;
        journal_made = TRUE;
        if (!pf->inhibit(pf->ud, vi, TRUE, err, errlen)) goto done;
        inhibited = TRUE;
        if (pf->open_keys) {
            ULONG n;
            e->open = (ULONG *)AllocVec(MAX_OPEN * 4, MEMF_PUBLIC);
            if (!e->open) { seterr(e, "out of memory"); goto done; }
            n = pf->open_keys(pf->ud, vi, e->open, MAX_OPEN);
            if (n > MAX_OPEN) { seterr(e, "too many locks held on the volume"); goto done; }
            e->nopen = n;
            keyset_sort(e->open, n);
            if (n) elog(e, "%lu lock(s) held on the volume: open files are left alone", (unsigned long)n);
        }
    }

    {
        ULONG bsz = vi->sector_size * (vi->spb ? vi->spb : 1);
        e->hdr = (UBYTE *)AllocVec(bsz * 4 + bsz * CHUNK * 2, MEMF_PUBLIC);
        if (!e->hdr) { seterr(e, "out of memory for buffers"); goto done; }
        e->img    = e->hdr + bsz;
        e->jbuf   = e->img + bsz;
        e->extb   = e->jbuf + bsz;
        e->chunk  = e->extb + bsz;
        e->chunk2 = e->chunk + bsz * CHUNK;
    }
    if (!ffs_open(&e->v, bd, vi)) {
        char first[96];
        strncpy(first, e->v.err, sizeof(first) - 1); first[sizeof(first) - 1] = '\0';
        if (opts->dry_run || !recover_root(e, bd, vi) || !ffs_open(&e->v, bd, vi)) {
            seterr(e, first);
            goto done;
        }
    }
    opened = TRUE;

    if (!opts->dry_run) {
        if (!journal_find(e)) { seterr(e, "journal file " FFS_JOURNAL_NAME " not found in the root directory"); goto done; }
        if (!journal_recover(e)) { seterr(e, "journal check failed"); goto done; }
        journal_checked = TRUE;
    }
    if (!e->v.bm_flag_valid) {
        seterr(e, "bitmap flag is invalid: mount the volume and let the filesystem validate it first");
        rc = RETURN_WARN;
        goto done;
    }
    /* a bitmap that frees its own pages or the root is corrupt even with
     * the flag valid; writing by it would overwrite them */
    {
        BOOL bad = ffs_bm_isfree(&e->v, e->v.root);
        for (i = 0; i < e->v.pages && !bad; i++) bad = ffs_bm_isfree(&e->v, e->v.page_key[i]);
        for (i = 0; i < e->v.ext_count && !bad; i++) bad = ffs_bm_isfree(&e->v, e->v.ext_key[i]);
        if (bad) { seterr(e, "bitmap marks the root or a bitmap block free: let the filesystem validate the volume first"); goto done; }
    }

    if (!ffs_walk(&e->v, collect_cb, e)) { if (!err || !err[0]) seterr(e, "directory walk failed"); goto done; }
    if (e->bm_bad) { seterr(e, "bitmap marks a file or directory block free: let the filesystem validate the volume first"); goto done; }
    if (e->crossed) { seterr(e, "two files share a block: the volume is damaged, nothing written"); goto done; }
    elog(e, "%lu fragmented file(s), %lu blocks, %lu blocks free",
         (unsigned long)stats->candidates, (unsigned long)stats->cand_blocks, (unsigned long)e->v.free_blocks);
    if (stats->candidates == 0) { rc = RETURN_WARN; goto done; }

    if (!opts->dry_run) {
        BlockDev_ArmWrites(bd);
        if (!root_flag_journaled(e, FALSE)) { seterr(e, e->v.err[0] ? e->v.err : "journal write failed"); goto done; }
        e->writes_begun = TRUE;
    }

    /* pass 1: every file with a free run large enough */
    for (i = 0; i < e->cands.n; i++) {
        ULONG need;
        int   r;
        if (e->nopen && keyset_has(e->open, e->nopen, e->cands.v[i])) {
            elog(e, "Skipping block %lu: file is open", (unsigned long)e->cands.v[i]);
            stats->skipped_open++;
            continue;
        }
        r = process_file(e, e->cands.v[i], FALSE, &need);
        if (r == PF_NOSPACE && (!ustack_push(&e->later, e->cands.v[i]) || !ustack_push(&e->later, need))) {
            seterr(e, "out of memory"); r = PF_FATAL;
        }
        if (r == PF_FATAL) { rc = e->writes_begun ? RETURN_FAIL : RETURN_ERROR; goto done; }
        if (e->move && !e->move(e->ud, 0, 0, 0xFF)) { stats->aborted = TRUE; break; }   /* poll for abort */
    }
    /* pass 2: make room for the others.  Not simulated in a dry run: the
     * files moved aside would have to be read back from where they are not. */
    if (opts->dry_run) stats->needs_room = e->later.n / 2;
    else if (e->later.n && !stats->aborted) {
        ULONG round, left = e->later.n / 2, before;
        if (!e->tab_ok) elog(e, "Not enough memory to make room for the other files");
        else {
            elog(e, "%lu file(s) need room made", (unsigned long)left);
            sort_later(&e->later);
        }
        /* a file without room may get it once others have moved: go on
         * while a round still gets some done */
        for (round = 0, before = left + 1; e->tab_ok && left && left < before && round < ROUNDS && !stats->aborted; round++) {
            before = left;
            left = 0;
            for (i = 0; i < before; i++) {
                ULONG k = e->later.v[2 * i], nb = e->later.v[2 * i + 1];
                int   r = stats->aborted ? PF_NOSPACE : process_file(e, k, TRUE, NULL);
                if (r == PF_FATAL) { rc = RETURN_FAIL; goto done; }
                if (r == PF_NOSPACE) { e->later.v[2 * left] = k; e->later.v[2 * left + 1] = nb; left++; }
                if (!stats->aborted && e->move && !e->move(e->ud, 0, 0, 0xFF)) stats->aborted = TRUE;
            }
        }
        /* pass 3: the files left over.  Each frees its old blocks, which can
         * help another one. */
        for (round = 0; round < 2 && !stats->aborted; round++) {
            for (i = left; i-- > 0 && !stats->aborted; ) {
                int r = join_pieces(e, e->later.v[2 * i]);
                if (r == PF_FATAL) { rc = RETURN_FAIL; goto done; }
                if (r == PF_DONE) { left--; e->later.v[2 * i] = e->later.v[2 * left]; }
                if (e->move && !e->move(e->ud, 0, 0, 0xFF)) stats->aborted = TRUE;
            }
        }
        if (!stats->aborted) stats->skipped_space = left;
    }

    if (!opts->dry_run) {
        if (!ffs_bm_flush(&e->v)) { seterr(e, e->v.err); stats->needs_validation = TRUE; rc = RETURN_FAIL; goto done; }
        if (!root_flag_journaled(e, TRUE)) { seterr(e, e->v.err[0] ? e->v.err : "journal write failed"); stats->needs_validation = TRUE; rc = RETURN_FAIL; goto done; }
        BlockDev_Update(bd);
    }
    rc = (stats->skipped_space || stats->skipped_error || stats->skipped_open || stats->aborted) ? RETURN_WARN : RETURN_OK;

done:
    if (e->writes_begun && stats->needs_validation)
        elog(e, "Bitmap left marked invalid; the filesystem will validate the volume on the next mount.");
    if (opened) ffs_close(&e->v);
    if (e->hdr) FreeVec(e->hdr);
    ustack_free(&e->cands);
    ustack_free(&e->later);
    ustack_free(&e->str);
    ustack_free(&e->items);
    carr_free(&e->tab);
    if (e->open) FreeVec(e->open);
    if (inhibited) pf->inhibit(pf->ud, vi, FALSE, NULL, 0);
    /* a journal that was never checked may hold the record of an earlier
     * interrupted run: keep it for the next attempt */
    if (journal_made && journal_checked && !stats->needs_validation) pf->delete_journal(pf->ud, vi);
    FreeVec(e);
    return rc;
}
