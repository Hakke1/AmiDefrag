/*
 * ffs_pack.h - rearranges a whole OFS/FFS floppy in memory.
 *
 * The move engine (ffs_defrag.h) needs room for a second copy of every
 * file it moves.  A floppy is often too full for that, and on OFS a file
 * cannot be moved in parts.  This one works the way ReOrg does: read the
 * whole disk into memory, give every block a new place, change every
 * pointer accordingly and write back the cylinders that differ.  The disk
 * is NOT valid while that is going on, so:
 *
 *   - all of the disk must be readable, the bitmap flag valid, every block
 *     reached exactly once and marked used in the bitmap;
 *   - the new disk is complete and every pointer checked in memory first;
 *   - the old disk is saved as a plain image file (ADF) on another volume,
 *     and read back, before the first write;
 *   - everything written is read back afterwards, and any error puts the
 *     old contents back from memory;
 *   - after a crash or a power cut, FfsPack_Restore() writes the image
 *     file back.  The image is deleted only after a good run.
 *
 * New layout: directories and file headers right behind the root block, in
 * the order a directory listing reads them; files at the two ends, in
 * directory order where that fits, each with its extension blocks in line;
 * the free space in one piece in between.  Blocks that must not move stay:
 * boot blocks, root, blocks in use that nothing refers to, and everything
 * belonging to an object somebody holds a lock on.
 */
#ifndef FFS_PACK_H
#define FFS_PACK_H

#include "ffs_defrag.h"

#define FFSPACK_MAX_BYTES (2UL * 1024 * 1024)

/* Floppy-sized, DOS\0 - DOS\5 (long-name disks keep comments in blocks of
 * their own), not the boot volume. */
BOOL FfsPack_Usable(const struct VolumeInfo *vi);

/* opts->dry_run: read, plan and check only.  Otherwise backup is the image
 * file to create (from pf->find_backup).  The stats are used as by
 * FfsDefrag_Run: moved = files made contiguous, moved_blocks = file blocks
 * with a new place, skipped_space = files still in pieces.
 * RETURN_OK / RETURN_WARN done; RETURN_ERROR nothing changed (or all put
 * back); RETURN_FAIL the disk is damaged and the image is needed. */
LONG FfsPack_Run(struct BlockDev *bd, const struct VolumeInfo *vi,
                 const struct FfsDefragOpts *opts, const char *backup,
                 const struct FfsDefragPlatform *pf,
                 FfsDefragLog log, FfsDefragMove move, void *ud,
                 struct FfsDefragStats *stats, char *err, ULONG errlen);

/* Write an image file back to a disk of the same size. */
LONG FfsPack_Restore(struct BlockDev *bd, const struct VolumeInfo *vi, const char *path,
                     const struct FfsDefragPlatform *pf, FfsDefragLog log, void *ud,
                     char *err, ULONG errlen);

#endif /* FFS_PACK_H */
