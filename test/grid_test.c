/*
 * grid_test.c - host-only check of the map grid (FsMap_GridFit and friends):
 * for many volume and window sizes every block is in exactly one cell, no
 * cell is empty, the two directions agree, the grid stays inside the area
 * and uses nearly all of it.  Build and run with  make -C host check-grid.
 */
#include <stdio.h>
#include <stdlib.h>
#include "../src/fsmap_int.h"

static int fails, worst = 100;

static void check(ULONG n, ULONG w, ULONG h)
{
    struct MapGrid g;
    ULONG i, prev = 0, used;
    FsMap_GridFit(&g, n, w, h, 6);
#define BAD(what) do { printf("FAIL %s: %lu blocks in %lux%lu\n", what, (unsigned long)n, (unsigned long)w, (unsigned long)h); fails++; return; } while (0)
    if (g.cells == 0 || g.cells > n || g.cells > (ULONG)g.cols * g.rows) BAD("cell count");
    if ((ULONG)g.cols * g.pitch_x > w || (ULONG)g.rows * g.pitch_y > h) BAD("outside the area");
    if (g.pitch_x < 6 || g.pitch_y < 6) BAD("cells too small");
    if (FsMap_GridBlock(&g, 0) != 0 || FsMap_GridBlock(&g, g.cells) != n) BAD("ends");
    for (i = 0; i < g.cells; i++) {
        ULONG next = FsMap_GridBlock(&g, i + 1);
        if (next <= prev) BAD("empty cell");
        if (FsMap_GridCell(&g, prev) != i || FsMap_GridCell(&g, next - 1) != i) BAD("block -> cell");
        prev = next;
    }
    used = (ULONG)((UQUAD)100 * g.cells * g.pitch_x * g.pitch_y / ((UQUAD)w * h));
    if (n >= 880 && (int)used < worst) worst = (int)used;
    if (n >= 880 && used < 80) BAD("area left empty");
}

int main(void)
{
    static const ULONG vol[] = { 880, 1760, 3520, 20160, 1048576, 8388608, 0xFFFFFFFFUL };
    ULONG i, j;
    srand(1);
    for (i = 0; i < sizeof(vol) / sizeof(vol[0]); i++)
        for (j = 0; j < 40; j++) check(vol[i], 300 + rand() % 1700, 60 + rand() % 1000);
    for (i = 0; i < 3000; i++) check(1 + rand() % 30000, 300 + rand() % 1700, 60 + rand() % 1000);
    if (!fails) printf("ok, at least %d%% of the area used\n", worst);
    return fails != 0;
}
