/*
 * gui.c - GadTools main window (see gui.h).
 *
 * Layout, top to bottom:
 *   listview   one line per partition (name, volume, filesystem, size)
 *   buttons    Analyze | Rescan | Defragment | Stop | About, each with the
 *              keyboard shortcut underlined in its label - the close
 *              gadget quits
 *   map        the block grid: cell = FsMap_Cell() over a run of blocks,
 *              drawn as small filled squares, Windows-defrag style; a
 *              small volume gets larger squares (FsMap_GridFit)
 *   legend     one swatch per class
 *   status     progress while scanning, the summary afterwards (two lines)
 *
 * The window can be resized at any time; layout() rebuilds the gadgets for
 * the new size and the map takes all the space the rest does not need.
 *
 * Scans and defragmentations run synchronously; their callbacks drain the
 * window's message port (drain_msgs), so Stop, the close gadget, the volume
 * list and resizing keep working meanwhile.
 */
#include <exec/types.h>
#include <exec/memory.h>
#include <intuition/intuition.h>
#include <intuition/screens.h>
#include <graphics/gfxbase.h>
#include <graphics/rastport.h>
#include <graphics/text.h>
#include <graphics/gfxmacros.h>
#include <libraries/gadtools.h>
#include <dos/dos.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/intuition.h>
#include <proto/graphics.h>
#include <proto/gadtools.h>
#include "gt_compat.h"

#include "clib.h"
#include "blockdev.h"
#include "volume.h"
#include "fsmap.h"
#include "ffs_defrag.h"
#include "ffs_pack.h"
#include "pfs_defrag.h"
#include "sfs_defrag.h"
#include "gui.h"
#include "version.h"
#include "locale_support.h"

extern struct GfxBase *GfxBase;

enum { GID_LIST = 1, GID_ANALYZE, GID_RESCAN, GID_DEFRAG, GID_STOP, GID_ABOUT };

#define PITCH  6          /* map square + gap in pixels, at least */
#define PAD    6          /* space around the gadgets */
#define LIST_ROWS     4   /* volume list: rows it always has */
#define MIN_MAP_ROWS  6   /* map rows left at the smallest window size */

struct Gui {
    struct Screen  *scr;
    APTR            vi;
    struct Window  *win;
    struct Gadget  *glist, *lv_gad, *analyze_gad, *defrag_gad, *stop_gad;
    BOOL            analyze_on, defrag_on, stop_on;    /* button states, kept over a relayout */
    struct List     labels;
    struct Node     nodes[MAX_VOLUMES];
    char            texts[MAX_VOLUMES][96];
    struct VolumeList *vols;
    WORD            selected;
    /* geometry */
    UWORD fh, baseline, bor_l, bor_t;
    UWORD map_x, map_y, map_w, map_h;
    UWORD grid_x, grid_y;        /* top left cell */
    struct MapGrid grid;
    UWORD legend_y, status_y;
    UWORD win_w, win_h;          /* window size the layout was made for */
    /* pens: a square in pen[], with a centre in mark[] where that differs */
    LONG  pen[BLK_CLASSES], mark[BLK_CLASSES];
    BOOL  pen_obtained[BLK_CLASSES];
    /* state */
    struct FsMap map;
    BOOL  have_map;
    WORD  map_vol;               /* volume index the map belongs to */
    BOOL  quit;
    BOOL  scanning;
    BOOL  stop;                  /* Stop button pressed during a scan or run */
    char  status[300];
    BOOL  status_wrap;           /* it may take a second line */
    UWORD status_lines;          /* lines the layout has for it: 1 or 2 */
    ULONG last_pct;
};

/* ------------------------------------------------------------------ */
/* pens                                                                */
/* ------------------------------------------------------------------ */

static void release_pens(struct Gui *g)
{
    UWORD i;
    for (i = 0; i < BLK_CLASSES; i++) {
        if (g->pen_obtained[i]) ReleasePen(g->scr->ViewPort.ColorMap, g->pen[i]);
        g->pen_obtained[i] = FALSE;
    }
}

static void obtain_pens(struct Gui *g)
{
    /* 0x00rrggbb-ish wishes, scaled to 32-bit per ObtainBestPen */
    static const ULONG wish[BLK_CLASSES][3] = {
        { 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF },   /* free: white      */
        { 0x00000000, 0x55555555, 0xFFFFFFFF },   /* data: blue       */
        { 0xFFFFFFFF, 0x22222222, 0x22222222 },   /* fragmented: red  */
        { 0x00000000, 0xAAAAAAAA, 0x33333333 },   /* system: green    */
        { 0x00000000, 0xBBBBBBBB, 0xBBBBBBBB },   /* reserved: cyan (grey = window bg) */
        { 0xFFFFFFFF, 0xDDDDDDDD, 0x00000000 },   /* unknown: yellow  */
    };
    LONG shine = 2, shadow = 1, fill = 3, back = 0;     /* standard Workbench pens */
    struct DrawInfo *dri = GetScreenDrawInfo(g->scr);
    UWORD i, j;
    BOOL distinct = (GfxBase->LibNode.lib_Version >= 39) &&
                    (g->scr->RastPort.BitMap->Depth >= 3) && g->scr->ViewPort.ColorMap;

    if (dri) {
        if (dri->dri_NumPens > BACKGROUNDPEN) {
            shine  = dri->dri_Pens[SHINEPEN];
            shadow = dri->dri_Pens[SHADOWPEN];
            fill   = dri->dri_Pens[FILLPEN];
            back   = dri->dri_Pens[BACKGROUNDPEN];
        }
        FreeScreenDrawInfo(g->scr, dri);
    }

    if (distinct) {
        for (i = 0; i < BLK_CLASSES; i++) {
            struct TagItem tags[] = { { OBP_Precision, PRECISION_GUI }, { TAG_DONE, 0 } };
            LONG p = ObtainBestPenA(g->scr->ViewPort.ColorMap, wish[i][0], wish[i][1], wish[i][2], tags);
            if (p < 0) { distinct = FALSE; break; }
            g->pen[i] = g->mark[i] = p;
            g->pen_obtained[i] = TRUE;
        }
        /* a palette without free pens hands out the same pen twice, or the
         * window background: then two classes look the same or one is gone */
        for (i = 0; distinct && i < BLK_CLASSES; i++) {
            if (g->pen[i] == back) distinct = FALSE;
            for (j = 0; j < i; j++) if (g->pen[i] == g->pen[j]) distinct = FALSE;
        }
        if (distinct) return;
        release_pens(g);
    }

    /* Few colours: three pens stand out from the background, so the six
     * classes are three solid squares and three with a centre in another
     * pen.  Free, data and fragmented are the solid ones. */
    g->pen[BLK_FREE] = shine;   g->mark[BLK_FREE] = shine;
    g->pen[BLK_DATA] = fill;    g->mark[BLK_DATA] = fill;
    g->pen[BLK_FRAG] = shadow;  g->mark[BLK_FRAG] = shadow;
    g->pen[BLK_META] = fill;    g->mark[BLK_META] = shine;
    g->pen[BLK_RESV] = shine;   g->mark[BLK_RESV] = fill;
    g->pen[BLK_UNKN] = shadow;  g->mark[BLK_UNKN] = shine;
}

/* ------------------------------------------------------------------ */
/* drawing                                                             */
/* ------------------------------------------------------------------ */

/* How many of the first len characters of s fit in width pixels. */
static UWORD fit_chars(struct RastPort *rp, const char *s, UWORD len, WORD width)
{
    while (len > 0 && TextLength(rp, (CONST_STRPTR)s, len) > width) len--;
    return len;
}

/* First and last pixel column for text lines. */
static WORD text_left(const struct Gui *g)  { return (WORD)(g->bor_l + 4); }
static WORD text_right(const struct Gui *g) { return (WORD)(g->win_w - g->win->BorderRight - 5); }

/* The status text on the line or two it has, broken at a space; what does
 * not fit ends in "...". */
static void draw_status(struct Gui *g)
{
    static const char dots[] = "...";
    struct RastPort *rp = g->win->RPort;
    const char *s = g->status;
    WORD  x = text_left(g), width = (WORD)(text_right(g) - x + 1);
    UWORD len = strlen(s), line;

    SetDrMd(rp, JAM1);
    SetAPen(rp, 0);
    RectFill(rp, x, g->status_y, text_right(g), g->status_y + g->status_lines * g->fh - 1);
    SetAPen(rp, 1);
    for (line = 0; line < g->status_lines && len > 0; line++) {
        UWORD n = fit_chars(rp, s, len, width);
        BOOL  cut = FALSE;
        if (n < len) {
            if (line + 1 < g->status_lines) {
                UWORD b = n;
                while (b > 0 && s[b] != ' ') b--;
                if (b > 0) n = b;
            } else {
                n = fit_chars(rp, s, len, (WORD)(width - TextLength(rp, (CONST_STRPTR)dots, 3)));
                cut = TRUE;
            }
        }
        Move(rp, x, g->status_y + line * g->fh + g->baseline);
        Text(rp, (CONST_STRPTR)s, n);
        if (cut) Text(rp, (CONST_STRPTR)dots, 3);
        s += n; len -= n;
        while (len > 0 && *s == ' ') { s++; len--; }
    }
}

/* One square of class c: a map cell or a legend swatch. */
static void draw_square(struct Gui *g, WORD x, WORD y, WORD w, WORD h, UBYTE c)
{
    struct RastPort *rp = g->win->RPort;
    SetAPen(rp, g->pen[c]);
    RectFill(rp, x, y, x + w - 1, y + h - 1);
    if (g->mark[c] != g->pen[c]) {
        WORD mx = (WORD)((w + 2) / 5), my = (WORD)((h + 2) / 5);   /* 1 for the smallest cell */
        SetAPen(rp, g->mark[c]);
        RectFill(rp, x + mx, y + my, x + w - 1 - mx, y + h - 1 - my);
    }
}

static void draw_legend(struct Gui *g)
{
    struct RastPort *rp = g->win->RPort;
    WORD x = text_left(g), y = g->legend_y, right = text_right(g), sw = (WORD)(g->fh - 2);
    UBYTE c;
    SetDrMd(rp, JAM1);
    SetAPen(rp, 0);
    RectFill(rp, x, y, right, y + g->fh - 1);
    for (c = 0; c < BLK_CLASSES; c++) {
        const char *nm = FsMap_ClassName(c);
        UWORD len = strlen(nm);
        WORD  w   = TextLength(rp, (CONST_STRPTR)nm, len);
        if (x + g->fh + 2 + w - 1 > right) break;      /* no room for this one */
        draw_square(g, x, (WORD)(y + 1), sw, sw, c);
        SetAPen(rp, 1);
        Move(rp, x, y + g->fh - 1); Draw(rp, x + g->fh - 2, y + g->fh - 1); Draw(rp, x + g->fh - 2, y + 1);
        x += g->fh + 2;
        Move(rp, x, y + g->baseline);
        Text(rp, (CONST_STRPTR)nm, len);
        x += w + 12;
    }
}

static void draw_map_frame(struct Gui *g)
{
    struct RastPort *rp = g->win->RPort;
    struct TagItem tags[] = { { GT_VisualInfo, (ULONG)g->vi }, { GTBB_Recessed, TRUE }, { TAG_DONE, 0 } };
    DrawBevelBoxA(rp, g->map_x - 2, g->map_y - 2, g->map_w + 4, g->map_h + 4, tags);
    SetAPen(rp, 0);
    RectFill(rp, g->map_x, g->map_y, g->map_x + g->map_w - 1, g->map_y + g->map_h - 1);
}

/* Work out the grid for the map at hand and centre it in the map area. */
static void fit_grid(struct Gui *g)
{
    struct MapGrid *gr = &g->grid;
    /* + 1: the last column and row need no gap after them */
    FsMap_GridFit(gr, g->have_map ? g->map.nblocks : 0, g->map_w + 1, g->map_h + 1, PITCH);
    g->grid_x = g->map_x + (g->map_w + 1 - gr->cols * gr->pitch_x) / 2;
    g->grid_y = g->map_y + (g->map_h + 1 - gr->rows * gr->pitch_y) / 2;
}

static void draw_cells(struct Gui *g, ULONG first_cell, ULONG last_cell)
{
    const struct MapGrid *gr = &g->grid;
    ULONG i, blk, next, step, frac, err;
    if (!g->have_map || gr->cells == 0) return;
    if (last_cell >= gr->cells) last_cell = gr->cells - 1;
    /* FsMap_GridBlock() for each cell, stepped to save its 64-bit division */
    step = gr->nblocks / gr->cells;
    frac = gr->nblocks % gr->cells;
    err  = (ULONG)((UQUAD)first_cell * frac % gr->cells);
    blk  = FsMap_GridBlock(gr, first_cell);
    for (i = first_cell; i <= last_cell; i++, blk = next) {
        next = blk + step;
        err += frac;
        if (err >= gr->cells) { err -= gr->cells; next++; }
        draw_square(g, (WORD)(g->grid_x + (i % gr->cols) * gr->pitch_x),
                       (WORD)(g->grid_y + (i / gr->cols) * gr->pitch_y),
                       (WORD)(gr->pitch_x - 1), (WORD)(gr->pitch_y - 1),
                       FsMap_Cell(&g->map, blk, next - blk));
    }
}

static void draw_map(struct Gui *g)
{
    draw_cells(g, 0, 0xFFFFFFFFUL);
}

static UWORD lines_wanted(struct Gui *g)
{
    WORD width = (WORD)(text_right(g) - text_left(g) + 1);
    return g->status_wrap && TextLength(g->win->RPort, (CONST_STRPTR)g->status, strlen(g->status)) > width ? 2 : 1;
}

/* From the bottom up: status, legend, and the map takes what is left below
 * map_y. */
static void place_map(struct Gui *g)
{
    WORD map_h;
    g->status_lines = lines_wanted(g);
    g->status_y = g->win_h - g->win->BorderBottom - PAD / 2 - g->status_lines * g->fh;
    g->legend_y = g->status_y - g->fh - 4;
    map_h       = (WORD)(g->legend_y - PAD / 2 - 2 - g->map_y);
    g->map_h    = map_h > 0 ? map_h : 1;         /* huge font on a small screen */
    fit_grid(g);
}

static void redraw_all(struct Gui *g)
{
    draw_map_frame(g);
    draw_map(g);
    draw_legend(g);
    draw_status(g);
}

static void show_status(struct Gui *g, const char *s, BOOL wrap)
{
    strncpy(g->status, s, sizeof(g->status) - 1);
    g->status_wrap = wrap;
    if (lines_wanted(g) == g->status_lines) { draw_status(g); return; }
    place_map(g);
    SetAPen(g->win->RPort, 0);
    SetDrMd(g->win->RPort, JAM1);
    RectFill(g->win->RPort, g->bor_l, g->map_y - 2, g->win_w - g->win->BorderRight - 1,
             g->win_h - g->win->BorderBottom - 1);
    redraw_all(g);
}

/* A result or an error: it stays, so when it is too long for one line the
 * map gives up a little height for a second one. */
static void set_status(struct Gui *g, const char *s)   { show_status(g, s, TRUE); }
/* A passing message: always one line, so the map holds still. */
static void set_progress(struct Gui *g, const char *s) { show_status(g, s, FALSE); }

/* Repaint the cells covering blocks [blk, blk+n). */
static void draw_blocks(struct Gui *g, ULONG blk, ULONG n)
{
    if (!g->have_map || n == 0) return;
    draw_cells(g, FsMap_GridCell(&g->grid, blk), FsMap_GridCell(&g->grid, blk + n - 1));
}

static void set_enabled(struct Gui *g, struct Gadget *gad, BOOL on)
{
    struct TagItem t[] = { { GA_Disabled, !on }, { TAG_DONE, 0 } };
    if (gad) GT_SetGadgetAttrsA(gad, g->win, NULL, t);
}

static void set_analyze_enabled(struct Gui *g, BOOL on)
{
    g->analyze_on = on;
    set_enabled(g, g->analyze_gad, on);
}

static void set_defrag_enabled(struct Gui *g, BOOL on)
{
    g->defrag_on = on;
    set_enabled(g, g->defrag_gad, on);
}

/* The Stop button is live only while a scan or a defragmentation runs. */
static void set_stop_enabled(struct Gui *g, BOOL on)
{
    g->stop    = FALSE;
    g->stop_on = on;
    set_enabled(g, g->stop_gad, on);
}

/* ------------------------------------------------------------------ */
/* volume list                                                         */
/* ------------------------------------------------------------------ */

static void init_list(struct List *l)
{
    l->lh_Head     = (struct Node *)&l->lh_Tail;
    l->lh_Tail     = NULL;
    l->lh_TailPred = (struct Node *)&l->lh_Head;
}

static void fill_labels(struct Gui *g)
{
    UWORD i;
    char fs[32], sz[24];
    init_list(&g->labels);
    Volume_EnumerateMounted(g->vols);
    for (i = 0; i < g->vols->count; i++) {
        struct VolumeInfo *v = &g->vols->v[i];
        Volume_FsName(v->dostype, fs, sizeof(fs));
        Volume_SizeString(v->num_blocks, v->sector_size, sz, sizeof(sz));
        /* DH0  Work  FFS (DOS\3)  120 MB  scsi.device:0  - the device tells a
         * real partition from a directory mount or a CD at a glance. */
        AD_SNPRINTF(g->texts[i], "%-5s %-14s %-13s %8s  %s:%lu", v->dosname,
                    v->volname[0] ? v->volname : "-", fs, sz,
                    v->devname, (unsigned long)v->unit);
        g->nodes[i].ln_Name = g->texts[i];
        g->nodes[i].ln_Pri  = 0;
        AddTail(&g->labels, &g->nodes[i]);
    }
}

/* The list entry for the same partition with the same volume in it, or -1. */
static WORD find_volume(const struct VolumeList *vl, const struct VolumeInfo *want)
{
    UWORD i;
    for (i = 0; i < vl->count; i++) {
        const struct VolumeInfo *v = &vl->v[i];
        if (v->unit == want->unit && v->start_block == want->start_block &&
            v->num_blocks == want->num_blocks && v->dostype == want->dostype &&
            strcmp(v->devname, want->devname) == 0 && strcmp(v->dosname, want->dosname) == 0 &&
            strcmp(v->volname, want->volname) == 0)
            return (WORD)i;
    }
    return -1;
}

/* Read the DOS device list again.  Partitions can appear, go away and
 * change places in it, so the selection and the map follow their volume; a
 * map whose volume is gone is dropped, and Defragment with it. */
static void rescan(struct Gui *g)
{
    struct TagItem detach[] = { { GTLV_Labels, (ULONG)~0UL }, { TAG_DONE, 0 } };
    struct VolumeInfo sel, mapped;
    BOOL had_sel = g->selected >= 0 && g->selected < (WORD)g->vols->count;

    if (had_sel)     sel    = g->vols->v[g->selected];
    if (g->have_map) mapped = g->vols->v[g->map_vol];

    if (g->lv_gad) GT_SetGadgetAttrsA(g->lv_gad, g->win, NULL, detach);
    fill_labels(g);
    g->selected = had_sel ? find_volume(g->vols, &sel) : -1;
    if (g->selected < 0 && g->vols->count) g->selected = 0;
    if (g->have_map) {
        g->map_vol = find_volume(g->vols, &mapped);
        if (g->map_vol < 0) {
            FsMap_Free(&g->map);
            g->have_map = FALSE;
            set_defrag_enabled(g, FALSE);
            draw_map_frame(g);
        }
    }
    if (g->lv_gad) {
        struct TagItem attach[] = { { GTLV_Labels, (ULONG)&g->labels },
                                    { GTLV_Selected, (ULONG)(g->selected < 0 ? ~0UL : (ULONG)g->selected) },
                                    { g->selected < 0 ? TAG_IGNORE : GTLV_MakeVisible, (ULONG)g->selected },
                                    { TAG_DONE, 0 } };
        GT_SetGadgetAttrsA(g->lv_gad, g->win, NULL, attach);
    }
}

/* ------------------------------------------------------------------ */
/* keyboard shortcuts                                                  */
/* ------------------------------------------------------------------ */

static UBYTE lower_latin1(UBYTE c)
{
    return ((c >= 'A' && c <= 'Z') || (c >= 0xC0 && c <= 0xDE && c != 0xD7)) ? (UBYTE)(c + 32) : c;
}

/* The button whose label has this key underlined ("_Analyze"), 0 if none.
 * Taken from the labels, so translated ones work too. */
static UWORD button_for_key(UWORD code)
{
    static const WORD btn[][2] = {
        { MSG_BTN_ANALYZE, GID_ANALYZE }, { MSG_BTN_RESCAN, GID_RESCAN }, { MSG_BTN_DEFRAGMENT, GID_DEFRAG },
        { MSG_BTN_STOP, GID_STOP },       { MSG_BTN_ABOUT, GID_ABOUT },
    };
    UWORD i;
    for (i = 0; i < sizeof(btn) / sizeof(btn[0]); i++) {
        const char *p = GS(btn[i][0]);
        while (*p && *p != '_') p++;
        if (*p && p[1] && lower_latin1((UBYTE)p[1]) == lower_latin1((UBYTE)code)) return (UWORD)btn[i][1];
    }
    return 0;
}

/* The button a message presses, by mouse or by key; 0 for anything else. */
static UWORD pressed_button(ULONG iclass, UWORD code, const struct Gadget *gad)
{
    if (iclass == IDCMP_GADGETUP && gad->GadgetID != GID_LIST) return gad->GadgetID;
    if (iclass == IDCMP_VANILLAKEY) return button_for_key(code);
    return 0;
}

/* ------------------------------------------------------------------ */
/* scanning                                                            */
/* ------------------------------------------------------------------ */

static void relayout(struct Gui *g);

static void refresh(struct Gui *g)
{
    GT_BeginRefresh(g->win);
    /* after a resize relayout() draws everything for the new size anyway */
    if (g->win->Width == g->win_w && g->win->Height == g->win_h) redraw_all(g);
    GT_EndRefresh(g->win, TRUE);
}

/* Drain the window's messages while a scan or an engine runs.  Returns
 * FALSE when it must stop (Stop button or close gadget); the engines stop
 * between files / steps, so the item in flight is committed first, and
 * stop_text (may be NULL) tells the user so. */
static BOOL drain_msgs(struct Gui *g, const char *stop_text)
{
    struct IntuiMessage *imsg;
    while ((imsg = GT_GetIMsg(g->win->UserPort)) != NULL) {
        ULONG iclass = imsg->Class;
        UWORD code   = imsg->Code;
        struct Gadget *gad = (struct Gadget *)imsg->IAddress;
        GT_ReplyIMsg(imsg);
        if (iclass == IDCMP_CLOSEWINDOW) g->quit = TRUE;
        else if (iclass == IDCMP_REFRESHWINDOW) refresh(g);
        else if (iclass == IDCMP_GADGETUP && gad->GadgetID == GID_LIST) g->selected = (WORD)code;
        else if (pressed_button(iclass, code, gad) == GID_STOP && !g->stop) {
            g->stop = TRUE;
            if (stop_text) set_progress(g, stop_text);
        }
    }
    relayout(g);
    return !g->quit && !g->stop;
}

static BOOL scan_progress(void *ud, ULONG done, ULONG total, const char *what)
{
    struct Gui *g = (struct Gui *)ud;
    ULONG pct = total ? (done >= total ? 100 : done * 100 / total) : 0xFFFF;

    if (!drain_msgs(g, NULL)) return FALSE;
    if (pct != g->last_pct) {
        char s[96];
        g->last_pct = pct;
        if (pct == 0xFFFF) AD_SNPRINTF(s, GS(MSG_GUI_PROGRESS_COUNT), what, (unsigned long)done);
        else               AD_SNPRINTF(s, GS(MSG_GUI_PROGRESS_PCT), what, (unsigned long)pct);
        set_progress(g, s);
    }
    return TRUE;
}

static void summarize(struct Gui *g, const char *suffix)
{
    const struct FsMap *m = &g->map;
    char s[300], sz[24];
    ULONG p = m->files ? m->frag_files * 1000 / m->files : 0;
    size_t n;
    Volume_SizeString(m->count[BLK_FREE], m->blocksize, sz, sizeof(sz));
    AD_SNPRINTF(s, GS(MSG_GUI_SUMMARY),
                m->volname, (unsigned long)m->files, (unsigned long)m->frag_files,
                (unsigned long)(p / 10), (unsigned long)(p % 10),
                (unsigned long)m->extra_runs, sz,
                m->note[0] ? " - " : "", m->note);
    n = strlen(s);
    snprintf(s + n, sizeof(s) - n, "%s", suffix);
    set_status(g, s);
}

static void analyze(struct Gui *g)
{
    struct VolumeInfo *v;
    struct BlockDev *bd;
    WORD vol = g->selected;      /* the list stays live during the scan: a click there changes g->selected */

    if (g->selected < 0 || g->selected >= (WORD)g->vols->count) { set_status(g, GS(MSG_GUI_SELECT_FIRST)); return; }
    v = &g->vols->v[vol];
    if (v->fskind == FS_UNKNOWN) { set_status(g, GS(MSG_GUI_UNSUPPORTED_FS)); return; }

    if (g->have_map) { FsMap_Free(&g->map); g->have_map = FALSE; }
    set_defrag_enabled(g, FALSE);
    draw_map_frame(g);

    bd = BlockDev_Open(v->devname, v->unit);
    if (!bd) {
        char s[120];
        AD_SNPRINTF(s, GS(MSG_GUI_CANNOT_OPEN_UNIT), v->devname, (unsigned long)v->unit);
        set_status(g, s);
        return;
    }
    set_analyze_enabled(g, FALSE);
    set_stop_enabled(g, TRUE);
    g->scanning = TRUE;
    g->last_pct = 0xFFFFFFFFUL;
    if (FsMap_Build(bd, v, &g->map, scan_progress, g)) {
        g->have_map = TRUE;
        g->map_vol  = vol;
        fit_grid(g);
        draw_map(g);
        /* Boot volume: say so on the status line and keep the button
         * enabled, so a click explains the refusal instead of a ghosted
         * button leaving the user guessing. */
        summarize(g, (v->fskind == FS_FFS || v->fskind == FS_PFS) && v->is_boot ? GS(MSG_GUI_BOOT_SUFFIX) : "");
        /* FFS: only when there is a fragmented file to move.  SFS: the
         * handler's defragmenter also packs files together, so it has
         * work even when no file is fragmented. */
        set_defrag_enabled(g, ((v->fskind == FS_FFS || v->fskind == FS_PFS) && g->map.frag_files > 0) ||
                              SfsDefrag_Available(v));
    } else {
        char s[160];
        AD_SNPRINTF(s, "%s: %s", v->dosname, g->map.note);
        set_status(g, s);
    }
    g->scanning = FALSE;
    set_stop_enabled(g, FALSE);
    set_analyze_enabled(g, TRUE);
    BlockDev_Close(bd);
}

/* ------------------------------------------------------------------ */
/* defragment                                                          */
/* ------------------------------------------------------------------ */

static void defrag_log(void *ud, const char *line)
{
    set_progress((struct Gui *)ud, line);
}

/* FFS engine callback: a block range changed class (cls 0xFF = idle poll). */
static BOOL defrag_move(void *ud, ULONG blk, ULONG n, UBYTE cls)
{
    struct Gui *g = (struct Gui *)ud;
    if (cls != 0xFF && g->have_map) {
        FsMap_SetRange(&g->map, blk, n, cls);
        draw_blocks(g, blk, n);
    }
    return drain_msgs(g, GS(MSG_GUI_STOPPING_FILE));
}

/* Seconds since 1978 from a DateStamp, for elapsed-time display. */
static ULONG now_seconds(void)
{
    struct DateStamp ds;
    DateStamp(&ds);
    return (ULONG)ds.ds_Days * 86400UL + (ULONG)ds.ds_Minute * 60UL + (ULONG)ds.ds_Tick / 50UL;
}

/* SFS engine callback: the handler moved n blocks src -> dst (n == 0 is
 * the between-steps poll).  Whether the destination is now contiguous
 * is not known here; the re-analysis after the run colours it right. */
struct SfsRunUi { struct Gui *g; ULONG t0, last_secs, moved; };

/* The engine hands the same user pointer to the log and move callbacks,
 * and in the SFS run that pointer is the SfsRunUi, not the Gui. */
static void sfs_log(void *ud, const char *line)
{
    set_progress(((struct SfsRunUi *)ud)->g, line);
}

static BOOL sfs_move(void *ud, ULONG src, ULONG dst, ULONG n)
{
    struct SfsRunUi *u = (struct SfsRunUi *)ud;
    struct Gui *g = u->g;
    ULONG secs;
    if (n && g->have_map) {
        FsMap_SetRange(&g->map, src, n, BLK_FREE); draw_blocks(g, src, n);
        FsMap_SetRange(&g->map, dst, n, BLK_DATA); draw_blocks(g, dst, n);
        u->moved += n;
    }
    secs = now_seconds() - u->t0;
    if (secs != u->last_secs) {
        char s[160], mv[24];
        u->last_secs = secs;
        Volume_SizeString(u->moved, g->map.blocksize, mv, sizeof(mv));
        AD_SNPRINTF(s, GS(MSG_GUI_SFS_RUNNING), g->map.volname, mv,
                    (unsigned long)(secs / 60), (unsigned long)(secs % 60),
                    g->stop ? GS(MSG_GUI_SFS_STOPPING_SUFFIX) : "");
        set_progress(g, s);
    }
    return drain_msgs(g, GS(MSG_GUI_STOPPING_STEP));
}

static LONG ask(struct Gui *g, const char *title, const char *body, const char *gadgets)
{
    struct EasyStruct es;
    es.es_StructSize   = sizeof(es);
    es.es_Flags        = 0;
    es.es_Title        = (UBYTE *)title;
    es.es_TextFormat   = (UBYTE *)body;
    es.es_GadgetFormat = (UBYTE *)gadgets;
    return EasyRequestArgs(g->win, &es, NULL, NULL);
}

static void show_about(struct Gui *g)
{
    char body[1000];
    static char title[64];
    AD_SNPRINTF(body,
        GS(MSG_ABOUT_BODY),
        AMIDEFRAG_VERSION, AmiDefrag_BuildStamp);
    AD_SNPRINTF(title, GS(MSG_ABOUT_TITLE), AMIDEFRAG_VERTITLE);
    {
        struct EasyStruct es;
        es.es_StructSize   = sizeof(es);
        es.es_Flags        = 0;
        es.es_Title        = (UBYTE *)title;
        es.es_TextFormat   = (UBYTE *)body;
        es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
        EasyRequestArgs(g->win, &es, NULL, NULL);
    }
}

/* SFS: drive the handler's own defragmenter, follow it on the map, then
 * analyze again for the real after-numbers. */
static void defragment_sfs(struct Gui *g, struct VolumeInfo *v)
{
    struct SfsDefragStats st;
    struct SfsRunUi u;
    char err[160], body[900], volname[32], moved[24];
    ULONG frag0 = g->map.frag_files, runs0 = g->map.extra_runs, files0 = g->map.files, secs;
    LONG rc;

    if (!SfsDefrag_Available(v)) { set_status(g, GS(MSG_GUI_SFS_NEEDS_MOUNT)); return; }
    if (!SfsDefrag_Probe(v, &st, err, sizeof(err))) { set_status(g, err); ask(g, GS(MSG_APPNAME), err, GS(MSG_OK)); return; }
    strncpy(volname, g->map.volname, sizeof(volname) - 1); volname[sizeof(volname) - 1] = '\0';
    AD_SNPRINTF(body,
        GS(MSG_SFS_WARNING_BODY),
        volname, v->dosname,
        (unsigned long)(st.version >> 16), (unsigned long)(st.version & 0xFFFF), (unsigned long)st.stack,
        (unsigned long)files0, (unsigned long)frag0, (unsigned long)runs0);
    if (ask(g, GS(MSG_WARNING_TITLE), body, GS(MSG_BACKUP_DEFRAGMENT_CANCEL)) != 1) {
        set_status(g, GS(MSG_CANCELLED));
        return;
    }

    set_defrag_enabled(g, FALSE);
    g->scanning = TRUE;
    set_stop_enabled(g, TRUE);
    u.g = g; u.t0 = now_seconds(); u.last_secs = 0xFFFFFFFFUL; u.moved = 0;
    rc = SfsDefrag_Run(v, g->map.nblocks, g->map.blocksize, sfs_log, sfs_move, &u, &st, err, sizeof(err));
    secs = now_seconds() - u.t0;
    g->scanning = FALSE;
    set_stop_enabled(g, FALSE);
    if (g->quit) return;

    if (rc == RETURN_ERROR || rc == RETURN_FAIL) {
        set_status(g, err);
        ask(g, GS(MSG_APPNAME), err, GS(MSG_OK));
        set_defrag_enabled(g, TRUE);
        return;
    }

    /* fresh analysis: colours and counts the handler's result properly */
    Volume_SizeString(st.moved_blocks, g->map.blocksize, moved, sizeof(moved));
    g->selected = g->map_vol;
    {
        struct TagItem t[] = { { GTLV_Selected, (ULONG)g->selected }, { TAG_DONE, 0 } };
        if (g->lv_gad) GT_SetGadgetAttrsA(g->lv_gad, g->win, NULL, t);
    }
    analyze(g);
    if (!g->have_map) return;
    AD_SNPRINTF(body,
        GS(MSG_SFS_RESULT_BODY),
        volname, st.aborted ? GS(MSG_SFS_RESULT_STOPPED) : GS(MSG_SFS_RESULT_FINISHED),
        moved, (unsigned long)st.moved_blocks, (unsigned long)st.steps,
        (unsigned long)(secs / 60), (unsigned long)(secs % 60),
        (unsigned long)frag0, (unsigned long)g->map.frag_files,
        (unsigned long)runs0, (unsigned long)g->map.extra_runs,
        st.aborted ? GS(MSG_SFS_RESULT_CONTINUE_SUFFIX) : "");
    ask(g, GS(MSG_APPNAME), body, GS(MSG_OK));
}

static void defragment(struct Gui *g)
{
    struct VolumeInfo *v;
    struct BlockDev *bd;
    struct FfsDefragOpts  o;
    struct FfsDefragStats st;
    const struct FfsDefragPlatform *pf = FfsDefrag_DefaultPlatform();
    char err[160], body[1300], backup[200];
    BOOL pack = FALSE;           /* rearrange the disk as a whole */
    LONG rc;

    if (!g->have_map || g->map_vol < 0 || g->map_vol >= (WORD)g->vols->count) return;
    v = &g->vols->v[g->map_vol];
    if (v->fskind == FS_SFS) { defragment_sfs(g, v); return; }
    if (v->fskind != FS_FFS && v->fskind != FS_PFS) { set_status(g, GS(MSG_GUI_ONLY_SUPPORTED_FS)); return; }
    /* boot volume: only in live mode, and only after the user chose it */
    memset(&o, 0, sizeof(o));
    if (v->is_boot) {
        AD_SNPRINTF(body, GS(MSG_GUI_BOOT_BODY), g->map.volname, v->dosname, g->map.volname);
        if (ask(g, GS(MSG_GUI_BOOT_TITLE), body, GS(MSG_GUI_BOOT_LIVE_GADGETS)) != 1) {
            set_status(g, GS(MSG_CANCELLED));
            return;
        }
        o.live_boot = TRUE;
    }

    bd = BlockDev_Open(v->devname, v->unit);
    if (!bd) { set_status(g, GS(MSG_GUI_CANNOT_OPEN_DEVICE)); return; }

    /* dry run first: tells the user what will happen before anything is written */
    o.dry_run = TRUE;
    set_defrag_enabled(g, FALSE);
    rc = (v->fskind == FS_PFS ? PfsDefrag_Run : FfsDefrag_Run)
             (bd, v, &o, FfsDefrag_DefaultPlatform(), defrag_log, NULL, g, &st, err, sizeof(err));
    if (rc == RETURN_ERROR || st.candidates == 0) {
        AD_SNPRINTF(body, "%s", err[0] ? err : GS(MSG_GUI_NOTHING_TO_DO));
        set_status(g, body);
        BlockDev_Close(bd);
        set_defrag_enabled(g, TRUE);
        return;
    }
    if (FfsPack_Usable(v) && pf->find_backup(pf->ud, v, v->num_blocks * v->sector_size, backup, sizeof(backup))) {
        AD_SNPRINTF(body, GS(MSG_PACK_WARNING_BODY), g->map.volname, v->dosname, (unsigned long)st.candidates,
                    backup, (unsigned long)st.moved, (unsigned long)st.needs_room);
        rc = ask(g, GS(MSG_WARNING_TITLE), body, GS(MSG_PACK_GADGETS));
        pack = rc == 1;
    } else {
        AD_SNPRINTF(body,
            GS(MSG_FFS_WARNING_BODY),
            g->map.volname, v->dosname, (unsigned long)st.candidates, (unsigned long)st.cand_blocks,
            (unsigned long)st.moved, (unsigned long)(st.skipped_space + st.needs_room),
            st.needs_room ? GS(MSG_FFS_WARNING_PFS_ROOM_SUFFIX) : "");
        if (FfsPack_Usable(v)) {
            size_t n = strlen(body);
            snprintf(body + n, sizeof(body) - n, GS(MSG_PACK_NO_BACKUP), (unsigned long)(v->num_blocks * v->sector_size / 1024));
        }
        rc = ask(g, GS(MSG_WARNING_TITLE), body, GS(MSG_BACKUP_DEFRAGMENT_CANCEL));
    }
    if (rc == 0) {
        set_status(g, GS(MSG_CANCELLED));
        BlockDev_Close(bd);
        set_defrag_enabled(g, TRUE);
        return;
    }

    o.dry_run = FALSE;
    g->scanning = TRUE;
    set_stop_enabled(g, TRUE);
    {
        ULONG t0 = now_seconds(), secs;
        if (pack) rc = FfsPack_Run(bd, v, &o, backup, pf, defrag_log, defrag_move, g, &st, err, sizeof(err));
        else rc = (v->fskind == FS_PFS ? PfsDefrag_Run : FfsDefrag_Run)
                      (bd, v, &o, pf, defrag_log, defrag_move, g, &st, err, sizeof(err));
        secs = now_seconds() - t0;
        g->scanning = FALSE;
        set_stop_enabled(g, FALSE);
        BlockDev_Close(bd);
        if (pack && (rc == RETURN_ERROR || rc == RETURN_FAIL)) {     /* nothing changed, or disk damaged */
            analyze(g);
            if (rc == RETURN_ERROR) AD_SNPRINTF(body, "%s", err);
            else AD_SNPRINTF(body, GS(MSG_PACK_DAMAGED_BODY), err, v->dosname, backup, v->dosname, v->dosname, backup);
            set_status(g, err);
            ask(g, GS(MSG_APPNAME), body, GS(MSG_OK));
            return;
        }
        if (rc != RETURN_FAIL && !st.needs_validation && !g->quit) {
            char moved[24], aside[24];
            Volume_SizeString(st.moved_blocks, g->map.blocksize, moved, sizeof(moved));
            Volume_SizeString(st.moved_aside_blocks, g->map.blocksize, aside, sizeof(aside));
            AD_SNPRINTF(body,
                GS(MSG_FFS_RESULT_BODY),
                g->map.volname, (unsigned long)st.moved, (unsigned long)st.candidates,
                moved, (unsigned long)st.moved_blocks,
                (unsigned long)st.moved_aside, aside,
                (unsigned long)(secs / 60), (unsigned long)(secs % 60),
                (unsigned long)st.skipped_space,
                st.aborted ? GS(MSG_FFS_RESULT_STOPPED_SUFFIX) : "");
            if (st.skipped_open) {
                size_t n = strlen(body);
                snprintf(body + n, sizeof(body) - n, GS(MSG_FFS_RESULT_OPEN_SKIPPED), (unsigned long)st.skipped_open);
            }
            ask(g, GS(MSG_APPNAME), body, GS(MSG_OK));
        }
    }

    if (g->have_map) { FsMap_Recount(&g->map); g->map.frag_files = st.candidates - st.moved; draw_map(g); }
    AD_SNPRINTF(body, GS(MSG_GUI_RUN_SUMMARY),
        g->map.volname, (unsigned long)st.moved, (unsigned long)st.candidates,
        (unsigned long)st.moved_blocks, (unsigned long)st.skipped_space,
        st.needs_validation ? (v->fskind == FS_PFS ? GS(MSG_GUI_RUN_AGAIN_SUFFIX) : GS(MSG_GUI_NEEDS_VALIDATION_SUFFIX)) : "",
        err[0] ? " - " : "", err);
    if (st.skipped_open) {
        size_t n = strlen(body);
        snprintf(body + n, sizeof(body) - n, GS(MSG_GUI_OPEN_SKIPPED_SUFFIX), (unsigned long)st.skipped_open);
    }
    set_status(g, body);
    if (rc == RETURN_FAIL || st.needs_validation)
        ask(g, GS(MSG_APPNAME), v->fskind == FS_PFS
            ? GS(MSG_PFS_INTERRUPTED_BODY)
            : GS(MSG_FFS_INTERRUPTED_BODY), GS(MSG_OK));
    set_defrag_enabled(g, !st.needs_validation && (st.candidates - st.moved) > 0);
}

/* ------------------------------------------------------------------ */
/* window                                                              */
/* ------------------------------------------------------------------ */

static void handle_msg(struct Gui *g, ULONG iclass, UWORD code, struct Gadget *gad)
{
    switch (iclass) {
    case IDCMP_CLOSEWINDOW:   g->quit = TRUE; break;
    case IDCMP_REFRESHWINDOW: refresh(g); break;
    case IDCMP_GADGETUP:
        if (gad->GadgetID == GID_LIST) g->selected = (WORD)code;
        break;
    }
    switch (pressed_button(iclass, code, gad)) {
    case GID_ANALYZE: analyze(g); break;
    case GID_RESCAN:  rescan(g); set_status(g, GS(MSG_GUI_LIST_REFRESHED)); break;
    case GID_DEFRAG:  if (g->defrag_on && !g->scanning) defragment(g); break;
    case GID_STOP:    break;   /* only meaningful inside a run; handled by drain_msgs */
    case GID_ABOUT:   show_about(g); break;
    }
}

static struct Gadget *add_button(struct Gadget *prev, struct NewGadget *ng,
                                 WORD msg, UWORD id, BOOL on)
{
    struct TagItem t[] = { { GA_Disabled, !on }, { GT_Underscore, '_' }, { TAG_DONE, 0 } };
    struct Gadget *gad;
    ng->ng_GadgetText = (UBYTE *)GS(msg);
    ng->ng_GadgetID   = id;
    gad = CreateGadgetA(BUTTON_KIND, prev, ng, t);
    ng->ng_LeftEdge  += ng->ng_Width + PAD;
    return gad;
}

/* Create the gadgets for the window's current size, add them to it and
 * work out where the map, the legend and the status lines go. */
static BOOL layout(struct Gui *g)
{
    struct Window *w = g->win;
    struct Gadget *prev;
    struct NewGadget ng;
    UWORD inner_w, inner_h, lv_rows, lv_h, y;

    g->win_w = w->Width;
    g->win_h = w->Height;
    g->bor_l = w->BorderLeft;
    g->bor_t = w->BorderTop;
    inner_w  = g->win_w - g->bor_l - w->BorderRight;
    inner_h  = g->win_h - g->bor_t - w->BorderBottom;

    /* the list shows more volumes when there are more and the window is tall */
    lv_rows = inner_h / 5 / (g->fh + 1);
    if (lv_rows > g->vols->count) lv_rows = g->vols->count;
    if (lv_rows < LIST_ROWS)      lv_rows = LIST_ROWS;
    lv_h = lv_rows * (g->fh + 1) + 4;

    prev = CreateContext(&g->glist);
    if (!prev) return FALSE;
    memset(&ng, 0, sizeof(ng));
    ng.ng_VisualInfo = g->vi;
    ng.ng_TextAttr   = g->scr->Font;

    y = g->bor_t + PAD;
    ng.ng_LeftEdge = g->bor_l + PAD;  ng.ng_TopEdge = y;
    ng.ng_Width = inner_w - PAD * 2;  ng.ng_Height = lv_h;
    ng.ng_GadgetID = GID_LIST;
    {
        struct TagItem t[] = { { GTLV_Labels, (ULONG)&g->labels },
                               { GTLV_Selected, (ULONG)(g->selected < 0 ? ~0UL : (ULONG)g->selected) },
                               { g->selected < 0 ? TAG_IGNORE : GTLV_MakeVisible, (ULONG)g->selected },
                               { GTLV_ShowSelected, 0 }, { TAG_DONE, 0 } };
        prev = g->lv_gad = CreateGadgetA(LISTVIEW_KIND, prev, &ng, t);
    }
    y += lv_h + PAD;

    ng.ng_TopEdge = y;  ng.ng_Height = g->fh + 6;
    ng.ng_Width   = (inner_w - PAD * 6) / 5;
    prev = g->analyze_gad = add_button(prev, &ng, MSG_BTN_ANALYZE,    GID_ANALYZE, g->analyze_on);
    prev =                  add_button(prev, &ng, MSG_BTN_RESCAN,     GID_RESCAN,  TRUE);
    prev = g->defrag_gad  = add_button(prev, &ng, MSG_BTN_DEFRAGMENT, GID_DEFRAG,  g->defrag_on);
    prev = g->stop_gad    = add_button(prev, &ng, MSG_BTN_STOP,       GID_STOP,    g->stop_on);
    prev =                  add_button(prev, &ng, MSG_BTN_ABOUT,      GID_ABOUT,   TRUE);
    if (!prev) return FALSE;          /* a failed CreateGadget fails all that follow */
    y += ng.ng_Height + PAD;

    /* map takes what is left above legend + status */
    g->map_x = g->bor_l + PAD + 2;
    g->map_y = y + 2;
    g->map_w = inner_w - PAD * 2 - 4;
    place_map(g);

    AddGList(w, g->glist, (UWORD)~0, -1, NULL);
    RefreshGList(g->glist, w, NULL, -1);
    GT_RefreshWindow(w, NULL);
    return TRUE;
}

static void drop_gadgets(struct Gui *g)
{
    FreeGadgets(g->glist);
    g->glist = g->lv_gad = g->analyze_gad = g->defrag_gad = g->stop_gad = NULL;
}

/* Rebuild the window's contents if its size changed.  Call it only when no
 * message is being looked at: the gadgets are replaced. */
static void relayout(struct Gui *g)
{
    struct Window *w = g->win;
    struct IntuiMessage *imsg;

    if (w->Width == g->win_w && w->Height == g->win_h) return;

    RemoveGList(w, g->glist, -1);
    /* messages still queued may point at the gadgets about to be freed */
    while ((imsg = GT_GetIMsg(w->UserPort)) != NULL) {
        ULONG iclass = imsg->Class;
        GT_ReplyIMsg(imsg);
        if (iclass == IDCMP_CLOSEWINDOW)        g->quit = TRUE;
        else if (iclass == IDCMP_REFRESHWINDOW) { GT_BeginRefresh(w); GT_EndRefresh(w, TRUE); }
    }
    drop_gadgets(g);

    SetAPen(w->RPort, 0);
    SetDrMd(w->RPort, JAM1);
    RectFill(w->RPort, w->BorderLeft, w->BorderTop,
             w->Width - w->BorderRight - 1, w->Height - w->BorderBottom - 1);
    RefreshWindowFrame(w);
    if (!layout(g)) {            /* out of memory: nothing to click any more */
        drop_gadgets(g);
        g->quit = TRUE;
        return;
    }
    redraw_all(g);
}

/* The smallest size the contents still fit in; never more than the size
 * the window opened with. */
static void set_limits(struct Gui *g)
{
    static const WORD btn[] = { MSG_BTN_ANALYZE, MSG_BTN_RESCAN, MSG_BTN_DEFRAGMENT, MSG_BTN_STOP, MSG_BTN_ABOUT };
    struct Window *w = g->win;
    WORD  btn_w = 0, min_w, min_h;
    UWORD i;
    for (i = 0; i < sizeof(btn) / sizeof(btn[0]); i++) {
        const char *s = GS(btn[i]);
        WORD tw = TextLength(&g->scr->RastPort, (CONST_STRPTR)s, strlen(s));
        if (tw > btn_w) btn_w = tw;
    }
    min_w = (WORD)(w->BorderLeft + w->BorderRight + 5 * (btn_w + 8) + 6 * PAD);
    min_h = (WORD)(w->BorderTop + PAD + LIST_ROWS * (g->fh + 1) + 4 + PAD + g->fh + 6 + PAD +
                   2 + MIN_MAP_ROWS * PITCH + 2 + PAD / 2 +
                   g->fh + 4 + g->fh + PAD / 2 + w->BorderBottom);
    if (min_w > w->Width)  min_w = w->Width;
    if (min_h > w->Height) min_h = w->Height;
    WindowLimits(w, min_w, min_h, ~0, ~0);
}

static BOOL build_window(struct Gui *g)
{
    WORD  bar, zoom[4];
    UWORD win_w, win_h;
    BOOL  roomy;

    g->scr = LockPubScreen(NULL);
    if (!g->scr) return FALSE;
    g->vi = GetVisualInfoA(g->scr, NULL);
    if (!g->vi) return FALSE;

    g->fh       = g->scr->Font->ta_YSize;
    g->baseline = g->scr->RastPort.Font ? g->scr->RastPort.Font->tf_Baseline : g->fh - 2;

    win_w = g->scr->Width  < 640 ? g->scr->Width : 640;
    win_h = g->scr->Height < 480 ? g->scr->Height - 2 : 480;

    /* the zoom gadget goes to the full screen below the title bar, unless
     * the window opens at about that size already */
    bar     = (WORD)(g->scr->BarHeight + 1);
    zoom[0] = 0;               zoom[1] = bar;
    zoom[2] = g->scr->Width;   zoom[3] = (WORD)(g->scr->Height - bar);
    roomy   = g->scr->Width > 640 || g->scr->Height > 480 + bar;

    obtain_pens(g);

    {
        struct TagItem wt[] = {
            { WA_Left,      (ULONG)((g->scr->Width  - win_w) / 2) },
            { WA_Top,       (ULONG)((g->scr->Height - win_h) / 2) },
            { WA_Width,     win_w },
            { WA_Height,    win_h },
            { WA_Title,     (ULONG)AMIDEFRAG_VERTITLE },
            { WA_PubScreen, (ULONG)g->scr },
            { WA_IDCMP,     IDCMP_CLOSEWINDOW | IDCMP_GADGETUP | IDCMP_REFRESHWINDOW |
                            IDCMP_NEWSIZE | IDCMP_VANILLAKEY | LISTVIEWIDCMP | BUTTONIDCMP },
            { WA_Flags,     WFLG_DRAGBAR | WFLG_DEPTHGADGET | WFLG_CLOSEGADGET |
                            WFLG_SIZEGADGET | WFLG_SIZEBBOTTOM |
                            WFLG_ACTIVATE | WFLG_SMART_REFRESH },
            { roomy ? WA_Zoom : TAG_IGNORE, (ULONG)zoom },
            { TAG_DONE, 0 }
        };
        g->win = OpenWindowTagList(NULL, wt);
    }
    if (!g->win) return FALSE;
    /* a window starts with the system's fixed-width font; the layout goes by
     * the screen's */
    if (g->scr->RastPort.Font) SetFont(g->win->RPort, g->scr->RastPort.Font);
    set_limits(g);
    return layout(g);
}

int gui_run(void)
{
    struct Gui *g = (struct Gui *)AllocVec(sizeof(*g), MEMF_PUBLIC | MEMF_CLEAR);
    int rc = 0;

    if (!g) return 20;
    g->vols = (struct VolumeList *)AllocVec(sizeof(*g->vols), MEMF_PUBLIC | MEMF_CLEAR);
    if (!g->vols) { FreeVec(g); return 20; }

    fill_labels(g);
    g->selected = g->vols->count ? 0 : -1;
    g->analyze_on = TRUE;

    if (!build_window(g)) { rc = 20; goto done; }

    redraw_all(g);
    set_status(g, g->vols->count ? GS(MSG_GUI_SELECT_AND_ANALYZE)
                                 : GS(MSG_GUI_NO_PARTITIONS));

    while (!g->quit) {
        struct IntuiMessage *imsg;
        WaitPort(g->win->UserPort);
        while ((imsg = GT_GetIMsg(g->win->UserPort)) != NULL) {
            ULONG  iclass = imsg->Class;
            UWORD  code   = imsg->Code;
            struct Gadget *gad = (struct Gadget *)imsg->IAddress;
            GT_ReplyIMsg(imsg);
            handle_msg(g, iclass, code, gad);
            if (g->quit) break;
        }
        if (!g->quit) relayout(g);
    }

done:
    if (g->have_map) FsMap_Free(&g->map);
    if (g->win) {
        if (g->glist) RemoveGList(g->win, g->glist, -1);
        CloseWindow(g->win);
    }
    if (g->glist) FreeGadgets(g->glist);
    if (g->scr)   release_pens(g);
    if (g->vi)    FreeVisualInfo(g->vi);
    if (g->scr)   UnlockPubScreen(NULL, g->scr);
    FreeVec(g->vols);
    FreeVec(g);
    return rc;
}
