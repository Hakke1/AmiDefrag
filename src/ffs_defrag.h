/*
 * ffs_defrag.h - the FFS move engine.
 *
 * Makes every fragmented file on an OFS/FFS volume contiguous, one file at
 * a time, with the volume inhibited.  Per file:
 *
 *   1. find the smallest free run that holds the data plus the extension
 *      blocks the file needs (best fit); no fit -> the file waits for the
 *      second pass, see below
 *   2. copy the data blocks into the run (OFS: next-pointers and
 *      checksums patched), read every block back and compare
 *   3. write the new extension blocks into the run
 *   4. save the complete new header image in the journal file, then
 *   5. rewrite the file header in place - the one commit write -
 *   6. mark old blocks free / new blocks used in the bitmap pages, flush
 *      the driver (CMD_UPDATE), clear the journal entry
 *
 * The root block carries bitmap-flag = invalid from the first write until
 * the last bitmap page is on disk, exactly as FFS does for its own writes.
 * A crash anywhere leaves either the old or the new copy referenced by the
 * header, never both, so the FFS validator can only ever find leaked
 * blocks, which it frees.  A torn header write is repaired from the
 * journal on the next run.
 *
 * The second pass makes room for the files that found none: it picks the
 * stretch of the volume that can be cleared with the least copying, moves
 * what is in it elsewhere, then moves the file in.  A contiguous file goes
 * aside as a whole, by the steps above, and stays contiguous.  The pieces of
 * a file that is fragmented anyway go wherever blocks are free (not on OFS,
 * where each data block names the next one); there the commit is the rewrite
 * of the header or extension block that lists them, journaled the same way.
 * Files that cannot be made contiguous at all are at last written into the
 * largest free runs if that leaves clearly fewer pieces.
 *
 * File headers, directories and the volume identity never move or change,
 * so locks held on the volume survive the inhibit / uninhibit cycle.
 *
 * Open files are a different matter: FFS keeps the current extension
 * block of every open file in its read/write state (rwd_Header in
 * readwrite.i) and PFS3 keeps the anode chain of every file entry, and
 * both survive an inhibit.  Moving such a file would leave that state
 * pointing at freed blocks.  On inhibit both handlers park their lock
 * list in the DosList volume node, so the engines ask the platform for
 * the keys of every lock right after inhibiting and leave those files
 * alone (stats->skipped_open).  That is what makes a run on the boot
 * volume (opts->live_boot) possible: everything the system has open
 * stays where it is.
 */
#ifndef FFS_DEFRAG_H
#define FFS_DEFRAG_H

#include <exec/types.h>
#include "blockdev.h"
#include "volume.h"

#define FFS_JOURNAL_NAME   "AmiDefrag.journal"
#define FFS_JOURNAL_BLOCKS 4            /* file size in FS blocks */
#define FFS_JOURNAL_MAGIC  0x41444A31UL /* 'ADJ1', first longword; the second is 1 while an entry is in use */

struct FfsDefragOpts {
    BOOL dry_run;        /* plan and report only, nothing written */
    BOOL live_boot;      /* allow the boot volume: open files are skipped */
};

struct FfsDefragStats {
    ULONG candidates;        /* fragmented files found */
    ULONG cand_blocks;       /* their data blocks */
    ULONG moved;             /* files made contiguous */
    ULONG moved_blocks;
    ULONG skipped_space;     /* no room for them, or none could be made */
    ULONG needs_room;        /* dry run: files that need room made first */
    ULONG moved_aside;       /* runs (FFS: files) moved out of the way to make room */
    ULONG moved_aside_blocks;
    ULONG skipped_error;     /* unreadable / inconsistent file */
    ULONG skipped_open;      /* fragmented but open (locked) in the handler */
    ULONG repaired;          /* headers and extension blocks restored from the journal */
    BOOL  needs_validation;  /* bitmap flag left invalid on purpose */
    BOOL  aborted;           /* stopped by the caller between files */
};

typedef void (*FfsDefragLog)(void *ud, const char *line);
/* Block range changed class (BLK_* from fsmap.h); return FALSE to stop
 * after the current file. */
typedef BOOL (*FfsDefragMove)(void *ud, ULONG blk, ULONG n, UBYTE cls);

/* OS services the engine needs; the Amiga and host builds provide them. */
struct FfsDefragPlatform {
    BOOL (*inhibit)(void *ud, const struct VolumeInfo *v, BOOL on, char *err, ULONG errlen);
    BOOL (*create_journal)(void *ud, const struct VolumeInfo *v, ULONG bytes, char *err, ULONG errlen);
    BOOL (*delete_journal)(void *ud, const struct VolumeInfo *v);
    void *ud;
    /* Optional, NULL on the Amiga: journal storage outside the volume.
     * The host builds have no handler to create the in-volume journal
     * file, so they keep the journal in a sidecar file instead: read or
     * write len bytes at byte offset off of it. create_journal opens or
     * creates it, delete_journal removes it. */
    BOOL (*journal_io)(void *ud, BOOL write, ULONG off, void *buf, ULONG len);
    /* Optional, NULL on the host: keys (FFS header block / PFS3 anode
     * number) of every lock the handler holds on the volume.  Called
     * after the inhibit, when the handler has parked its lock list in
     * the DosList volume node.  Returns the number found, which may
     * exceed max (then only max were stored). */
    ULONG (*open_keys)(void *ud, const struct VolumeInfo *v, ULONG *keys, ULONG max);
    /* For ffs_pack.h.  find_backup: a name for an image file of that many
     * bytes, one that does not exist yet, on another volume that has the
     * space and survives a reboot; FALSE = nowhere.  save_backup: write
     * total bytes from chunk[0], chunk[1], ... (each chunk_bytes long, the
     * last one what is left) to it, read it back and get it onto the disk. */
    BOOL (*find_backup)(void *ud, const struct VolumeInfo *v, ULONG bytes, char *path, ULONG pathlen);
    BOOL (*save_backup)(void *ud, const char *path, UBYTE *const *chunk, ULONG chunk_bytes, ULONG total,
                        char *err, ULONG errlen);
    BOOL (*delete_backup)(void *ud, const char *path);
};
const struct FfsDefragPlatform *FfsDefrag_DefaultPlatform(void);

/* Return: RETURN_OK done, RETURN_WARN done with skipped files or nothing
 * to do, RETURN_ERROR refused before any write (err says why),
 * RETURN_FAIL error after writes began (stats->needs_validation). */
LONG FfsDefrag_Run(struct BlockDev *bd, const struct VolumeInfo *vi,
                   const struct FfsDefragOpts *opts, const struct FfsDefragPlatform *pf,
                   FfsDefragLog log, FfsDefragMove move, void *ud,
                   struct FfsDefragStats *stats, char *err, ULONG errlen);

#endif /* FFS_DEFRAG_H */
