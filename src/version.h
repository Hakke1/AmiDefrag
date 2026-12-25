#ifndef VERSION_H
#define VERSION_H

/* VERNUM is what the AmigaOS "Version" command compares.  VERSUFFIX marks a
   development build ("-dev3", counted up for every build handed out) and is
   "" in a release. */
#define AMIDEFRAG_VERNUM   "0.6"
#define AMIDEFRAG_VERSUFFIX "-dev3"
#define AMIDEFRAG_VERDATE  "25.12.2026"      /* dd.mm.yyyy, update with VERNUM */
#define AMIDEFRAG_VERSION  "V" AMIDEFRAG_VERNUM AMIDEFRAG_VERSUFFIX
#define AMIDEFRAG_VERTITLE "AmiDefrag " AMIDEFRAG_VERSION
/* AmigaOS "Version" command string; defined in main.c (kept alive there). */
#define AMIDEFRAG_VERSTRING "$VER: AmiDefrag " AMIDEFRAG_VERNUM " (" AMIDEFRAG_VERDATE ")" AMIDEFRAG_VERSUFFIX

/* Defined in build.c, recompiled on every build (see Makefile). */
extern const char AmiDefrag_BuildStamp[];

#endif /* VERSION_H */
