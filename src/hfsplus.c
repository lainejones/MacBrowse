/* hfsplus.c - read-only HFS+ (Mac OS Extended) for MacBrowse, MacMount and MacHFS-Handler.
 *
 * hfs.c's read functions call these when the volume is HFS+ (a bare HFS+ volume, one in an
 * Apple partition map, or one inside an HFS wrapper). Entries come out as HFS entries: names
 * in Mac Roman (Unicode converted, decomposed accents composed, at most 31 characters), up to
 * eight extents per fork in the HEnt, and the extents-overflow B-tree for the rest. Folders are
 * found by their parent ID alone and names compared after conversion, so no Unicode ordering
 * is needed. Writing is refused (hfs_open). Files and volumes of 4 GB and more are not read.
 */
#include "hfs.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

typedef struct {
    HExtList x;                 /* the B-tree file's extents */
    uint32_t ns, root, first, depth, leafrecs, total, freen;
} PTree;

#define NCACHE 8
typedef struct HPlus {
    PTree cat, ext;
    uint8_t vh[512];
    struct { const PTree *t; uint32_t n; uint8_t *b; uint32_t sz; } c[NCACHE];
    int cnext;
} HPlus;

static int pfail(HVol *v, const char *m) { snprintf(v->err, sizeof v->err, "HFS+: %s", m); return -1; }

/* ---- Unicode -> Mac Roman ---- */
static const uint16_t macroman[128] = {
    0xC4,0xC5,0xC7,0xC9,0xD1,0xD6,0xDC,0xE1,0xE0,0xE2,0xE4,0xE3,0xE5,0xE7,0xE9,0xE8,
    0xEA,0xEB,0xED,0xEC,0xEE,0xEF,0xF1,0xF3,0xF2,0xF4,0xF6,0xF5,0xFA,0xF9,0xFB,0xFC,
    0x2020,0xB0,0xA2,0xA3,0xA7,0x2022,0xB6,0xDF,0xAE,0xA9,0x2122,0xB4,0xA8,0x2260,0xC6,0xD8,
    0x221E,0xB1,0x2264,0x2265,0xA5,0xB5,0x2202,0x2211,0x220F,0x3C0,0x222B,0xAA,0xBA,0x3A9,0xE6,0xF8,
    0xBF,0xA1,0xAC,0x221A,0x192,0x2248,0x2206,0xAB,0xBB,0x2026,0xA0,0xC0,0xC3,0xD5,0x152,0x153,
    0x2013,0x2014,0x201C,0x201D,0x2018,0x2019,0xF7,0x25CA,0xFF,0x178,0x2044,0x20AC,0x2039,0x203A,0xFB01,0xFB02,
    0x2021,0xB7,0x201A,0x201E,0x2030,0xC2,0xCA,0xC1,0xCB,0xC8,0xCD,0xCE,0xCF,0xCC,0xD3,0xD4,
    0xF8FF,0xD2,0xDA,0xDB,0xD9,0x131,0x2C6,0x2DC,0xAF,0x2D8,0x2D9,0x2DA,0xB8,0x2DD,0x2DB,0x2C7
};
/* a base letter and a combining mark -> the precomposed letter, or 0 */
static uint16_t compose(uint16_t b, uint16_t m)
{
    static const char *const base[7] = { "AEIOUaeiou", "AEIOUYaeiouy", "AEIOUaeiou", "ANOano", "AEIOUaeiouyY", "Aa", "Cc" };
    static const uint16_t mark[7] = { 0x300, 0x301, 0x302, 0x303, 0x308, 0x30A, 0x327 };
    static const uint16_t res[7][12] = {
        { 0xC0,0xC8,0xCC,0xD2,0xD9,0xE0,0xE8,0xEC,0xF2,0xF9 },
        { 0xC1,0xC9,0xCD,0xD3,0xDA,0xDD,0xE1,0xE9,0xED,0xF3,0xFA,0xFD },
        { 0xC2,0xCA,0xCE,0xD4,0xDB,0xE2,0xEA,0xEE,0xF4,0xFB },
        { 0xC3,0xD1,0xD5,0xE3,0xF1,0xF5 },
        { 0xC4,0xCB,0xCF,0xD6,0xDC,0xE4,0xEB,0xEF,0xF6,0xFC,0xFF,0x178 },
        { 0xC5,0xE5 },
        { 0xC7,0xE7 } };
    int k;
    for (k = 0; k < 7; k++) if (mark[k] == m && b < 128) {
        const char *p = strchr(base[k], (char)b);
        if (p) return res[k][p - base[k]];
    }
    return 0;
}
static uint8_t tomac(uint16_t u)
{
    int i;
    if (u < 0x80) return (uint8_t)u;
    for (i = 0; i < 128; i++) if (macroman[i] == u) return (uint8_t)(0x80 + i);
    return '?';
}
/* HFSUniStr255 (length + UTF-16BE) -> Pascal string, Mac Roman, at most 31 characters */
static void uniname(const uint8_t *s, uint8_t *out)
{
    int n = be16(s), i, o = 0;
    for (i = 0; i < n && o < 31; i++) {
        uint16_t u = be16(s + 2 + 2 * i), c;
        if (i + 1 < n && (c = compose(u, be16(s + 4 + 2 * i)))) { u = c; i++; }
        out[1 + o++] = tomac(u);
    }
    out[0] = (uint8_t)o;
}

/* ---- B-tree nodes ---- */
static const uint8_t *node(HVol *v, const PTree *t, uint32_t n)
{
    HPlus *p = v->hp;
    int i;
    for (i = 0; i < NCACHE; i++) if (p->c[i].t == t && p->c[i].n == n && p->c[i].b) return p->c[i].b;
    i = p->cnext; p->cnext = (p->cnext + 1) % NCACHE;
    if (p->c[i].sz < t->ns) { free(p->c[i].b); p->c[i].b = malloc(t->ns); p->c[i].sz = p->c[i].b ? t->ns : 0; }
    p->c[i].t = 0;
    if (!p->c[i].b || hfs_fork_read(v, &t->x, n * t->ns, p->c[i].b, t->ns)) return 0;
    p->c[i].t = t; p->c[i].n = n;
    return p->c[i].b;
}
static int nrecs(const uint8_t *nd) { return be16(nd + 10); }
static const uint8_t *rec(const PTree *t, const uint8_t *nd, int i) { return nd + be16(nd + t->ns - 2 * (i + 1)); }
static const uint8_t *recdata(const uint8_t *r) { return r + 2 + be16(r); }
static int isleaf(const uint8_t *nd) { return (int8_t)nd[8] == -1; }

static int tree_open(HVol *v, PTree *t, const uint8_t *fork, uint32_t cnid)
{
    static uint8_t h[512];
    HExt e8[8];
    int i;
    memset(t, 0, sizeof *t);
    if (be32(fork)) return pfail(v, "B-tree file over 4 GB");
    for (i = 0; i < 8; i++) { e8[i].start = be32(fork + 16 + 8 * i); e8[i].count = be32(fork + 20 + 8 * i); }
    /* (a fragmented catalog goes on in the extents-overflow file, opened first) */
    if (hfsp_fork_extents(v, cnid, FORK_DATA, e8, be32(fork + 4), &t->x)) return -1;
    if (hfs_fork_read(v, &t->x, 0, h, 512)) return pfail(v, "cannot read a B-tree header");
    t->depth = be16(h + 14); t->root = be32(h + 16); t->leafrecs = be32(h + 20);
    t->first = be32(h + 24); t->ns = be16(h + 32); t->total = be32(h + 36); t->freen = be32(h + 40);
    if (t->ns < 512 || t->ns > 32768 || (t->ns & 511)) return pfail(v, "bad B-tree node size");
    return 0;
}

/* catalog: the first leaf record with parent ID par (or the place where it would be) */
static int cat_first(HVol *v, uint32_t par, const uint8_t **pnd, int *pi)
{
    HPlus *p = v->hp;
    const PTree *t = &p->cat;
    uint32_t n = t->root;
    int lvl;
    for (lvl = 0; lvl < 20; lvl++) {
        const uint8_t *nd = node(v, t, n);
        int i, k = 0;
        if (!nd) return pfail(v, "cannot read a catalog node");
        if (isleaf(nd)) {
            for (i = 0; i < nrecs(nd) && be32(rec(t, nd, i) + 2) < par; i++) ;
            *pnd = nd; *pi = i;
            return 0;
        }
        for (i = 0; i < nrecs(nd); i++) {
            const uint8_t *r = rec(t, nd, i);
            uint32_t rp = be32(r + 2);
            if (rp < par || (rp == par && be16(r + 6) == 0)) k = i; else break;
        }
        n = be32(recdata(rec(t, nd, k)));
    }
    return pfail(v, "catalog B-tree too deep");
}

/* a catalog leaf record -> HEnt; 1 if it is not a file or folder */
static int parse(HVol *v, const uint8_t *r, HEnt *e)
{
    const uint8_t *d = recdata(r);
    int t = be16(d), i;
    memset(e, 0, sizeof *e);
    if (t != 1 && t != 2) return 1;
    if (be16(r + 6) && !be16(r + 8)) return 1;  /* names starting with U+0000: HFS+ private data */
    e->parid = be32(r + 2);
    uniname(r + 6, e->name);
    e->flags = (uint8_t)be16(d + 2);
    e->id = be32(d + 8);
    e->crdat = be32(d + 12);
    e->mddat = be32(d + 16);
    e->bkdat = be32(d + 28);
    memcpy(e->finfo, d + 48, 16);
    memcpy(e->fxinfo, d + 64, 16);
    if (t == 1) {
        uint32_t val = be32(d + 4);
        e->type = CDR_DIR;
        e->valence = val > 65535 ? 65535 : (uint16_t)val;
        return 0;
    }
    e->type = CDR_FILE;
    e->dlen = be32(d + 88) ? 0xFFFFFFFF : be32(d + 92);
    e->dpyl = be32(d + 100) * v->alsize;
    e->rlen = be32(d + 168) ? 0xFFFFFFFF : be32(d + 172);
    e->rpyl = be32(d + 180) * v->alsize;
    for (i = 0; i < 8; i++) {
        e->dext[i].start = be32(d + 104 + 8 * i); e->dext[i].count = be32(d + 108 + 8 * i);
        e->rext[i].start = be32(d + 184 + 8 * i); e->rext[i].count = be32(d + 188 + 8 * i);
    }
    return 0;
}

int hfsp_readdir(HVol *v, uint32_t dirid, hfs_dircb cb, void *ud)
{
    const PTree *t = &v->hp->cat;
    const uint8_t *nd;
    uint8_t *own;
    HEnt *e;
    int i, r, guard = 0;
    if (cat_first(v, dirid, &nd, &i)) return -1;
    /* the callback may come back in here: a node and an entry of our own */
    if (!(own = malloc(t->ns + sizeof(HEnt)))) return pfail(v, "out of memory");
    e = (HEnt *)(own + t->ns);
    memcpy(own, nd, t->ns);
    for (;;) {
        for (; i < nrecs(own); i++) {
            const uint8_t *rc = rec(t, own, i);
            if (be32(rc + 2) != dirid) { free(own); return 0; }
            if (!parse(v, rc, e) && (r = cb(v, e, ud))) { free(own); return r; }
        }
        if (!be32(own) || ++guard > 1000000) { free(own); return 0; }
        if (!(nd = node(v, t, be32(own)))) { free(own); return pfail(v, "cannot read a catalog node"); }
        memcpy(own, nd, t->ns);
        i = 0;
    }
}

enum { BY_NAME, BY_ID, AFTER, FIRST };
typedef struct { int mode; const uint8_t *name; uint32_t id; HEnt *out; int found, seen; } Find;
static int find_cb(HVol *v, const HEnt *e, void *ud)
{
    Find *f = ud;
    int hit = 0;
    (void)v;
    switch (f->mode) {
    case BY_NAME: hit = !hfs_relstring(e->name + 1, e->name[0], f->name + 1, f->name[0]); break;
    case BY_ID: hit = e->id == f->id; break;
    case FIRST: hit = 1; break;
    case AFTER:                                     /* the entry after the one named f->name */
        if (f->seen) hit = 1;
        else if (!hfs_relstring(e->name + 1, e->name[0], f->name + 1, f->name[0])) f->seen = 1;
        break;
    }
    if (hit) { *f->out = *e; f->found = 1; return 1; }
    return 0;
}

int hfsp_lookup(HVol *v, uint32_t parid, const uint8_t *pname, HEnt *e)
{
    Find f;
    memset(&f, 0, sizeof f);
    f.mode = BY_NAME; f.name = pname; f.out = e;
    if (hfsp_readdir(v, parid, find_cb, &f) < 0) return -1;
    return f.found ? 0 : 1;
}

int hfsp_get_id(HVol *v, uint32_t id, HEnt *e)
{
    const PTree *t = &v->hp->cat;
    const uint8_t *nd, *r, *d;
    uint32_t par;
    Find f;
    int i;
    if (cat_first(v, id, &nd, &i)) return -1;
    if (i >= nrecs(nd)) {                       /* the thread record starts the next leaf */
        if (!be32(nd) || !(nd = node(v, t, be32(nd)))) return 1;
        i = 0;
    }
    r = rec(t, nd, i);
    if (be32(r + 2) != id || be16(r + 6)) return 1;
    d = recdata(r);
    if (be16(d) != 3 && be16(d) != 4) return 1;
    par = be32(d + 4);
    memset(&f, 0, sizeof f);
    f.mode = BY_ID; f.id = id; f.out = e;
    if (hfsp_readdir(v, par, find_cb, &f) < 0) return -1;
    return f.found ? 0 : 1;
}

int hfsp_dir_next(HVol *v, uint32_t dirid, const uint8_t *after, HEnt *e)
{
    Find f;
    memset(&f, 0, sizeof f);
    f.out = e;
    if (after && after[0]) { f.mode = AFTER; f.name = after; } else f.mode = FIRST;
    if (hfsp_readdir(v, dirid, find_cb, &f) < 0) return -1;
    return f.found ? 0 : 1;
}

int hfsp_walk_all(HVol *v, hfs_dircb cb, void *ud)
{
    const PTree *t = &v->hp->cat;
    uint32_t n = t->first, guard = 0;
    uint8_t *own = malloc(t->ns + sizeof(HEnt));
    HEnt *e;
    int i, r;
    if (!own) return pfail(v, "out of memory");
    e = (HEnt *)(own + t->ns);
    while (n) {
        const uint8_t *nd = node(v, t, n);
        if (!nd) { free(own); return pfail(v, "cannot read a catalog node"); }
        memcpy(own, nd, t->ns);
        for (i = 0; i < nrecs(own); i++)
            if (!parse(v, rec(t, own, i), e) && (r = cb(v, e, ud))) { free(own); return r; }
        n = be32(own);
        if (++guard > t->total) { free(own); return pfail(v, "catalog leaf chain loops"); }
    }
    free(own);
    return 0;
}

/* extents-overflow record for (fork, id, start block): its 8 extents into out; 1 = none */
static int ext_find(HVol *v, int fork, uint32_t id, uint32_t start, HExtList *out)
{
    const PTree *t = &v->hp->ext;
    uint32_t n = t->root;
    int lvl, i;
    if (!t->root) return 1;
    for (lvl = 0; lvl < 20; lvl++) {
        const uint8_t *nd = node(v, t, n);
        int k = 0;
        if (!nd) return pfail(v, "cannot read an extents node");
        for (i = 0; i < nrecs(nd); i++) {
            const uint8_t *r = rec(t, nd, i);
            uint32_t rid = be32(r + 4), rst = be32(r + 8);
            int rf = r[2], c = rid != id ? (rid < id ? -1 : 1) : rf != fork ? (rf < fork ? -1 : 1) : rst != start ? (rst < start ? -1 : 1) : 0;
            if (isleaf(nd)) {
                if (!c) {
                    const uint8_t *d = recdata(r);
                    int j;
                    for (j = 0; j < 8; j++) {
                        uint32_t s = be32(d + 8 * j), cn = be32(d + 4 + 8 * j);
                        if (cn) { HExt *ne = xrealloc(out->e, (out->n + 1) * sizeof(HExt)); if (!ne) return pfail(v, "out of memory");
                                  out->e = ne; out->e[out->n].start = s; out->e[out->n].count = cn; out->n++; out->blocks += cn; }
                    }
                    return 0;
                }
                if (c > 0) return 1;
            } else if (c <= 0) k = i; else break;
        }
        if (isleaf(nd)) return 1;
        n = be32(recdata(rec(t, nd, k)));
    }
    return pfail(v, "extents B-tree too deep");
}

int hfsp_fork_extents(HVol *v, uint32_t cnid, int fork, const HExt *first, uint32_t len, HExtList *out)
{
    uint32_t need = (len + v->alsize - 1) / v->alsize;
    int i, guard = 0;
    memset(out, 0, sizeof *out);
    if (len == 0xFFFFFFFF) return pfail(v, "file over 4 GB");
    if (first)
        for (i = 0; i < 8; i++) if (first[i].count) {
            HExt *ne = xrealloc(out->e, (out->n + 1) * sizeof(HExt));
            if (!ne) return pfail(v, "out of memory");
            out->e = ne; out->e[out->n] = first[i]; out->n++; out->blocks += first[i].count;
        }
    while (out->blocks < need) {
        int r = ext_find(v, fork, cnid, out->blocks, out);
        if (r < 0) return -1;
        if (r) return pfail(v, "missing extents record");
        if (++guard > 10000) return pfail(v, "extents loop");
    }
    return 0;
}

/* vh: the volume header (at v->base + 1024). Sets up v for reading. */
int hfsp_open(HVol *v, const uint8_t *vh)
{
    HEnt root;
    HPlus *p = calloc(1, sizeof(HPlus));
    if (!p) return pfail(v, "out of memory");
    v->hp = p;
    v->plus = 1;
    memcpy(p->vh, vh, 512);
    vh = p->vh;                                 /* (vh may be v->mdb, which is rewritten below) */
    v->alsize = be32(vh + 40);
    v->alst = 0;
    v->nblocks = be32(vh + 44);
    v->pfree = be32(vh + 48);
    if (v->alsize < 512 || (v->alsize & 511)) return pfail(v, "bad block size");
    if (tree_open(v, &p->ext, vh + 0xC0, 3)) return -1;
    if (tree_open(v, &p->cat, vh + 0x110, 4)) return -1;
    /* the volume name: the root folder's thread record */
    {
        const uint8_t *nd, *r;
        int i;
        if (cat_first(v, HFS_ROOT_ID, &nd, &i)) return -1;
        if (i < nrecs(nd) && be32((r = rec(&p->cat, nd, i)) + 2) == HFS_ROOT_ID && !be16(r + 6)) {
            uniname(recdata(r) + 8, v->name);
            if (v->name[0] > 27) v->name[0] = 27;
        }
    }
    if (hfsp_get_id(v, HFS_ROOT_ID, &root)) return pfail(v, "root folder not found");
    /* INFO's fields, HFS style, in the MDB copy: dates, counts */
    memset(v->mdb, 0, 512);
    v->mdb[0] = vh[0]; v->mdb[1] = vh[1];
    wb32(v->mdb + 2, be32(vh + 16)); wb32(v->mdb + 6, be32(vh + 20)); wb32(v->mdb + 64, be32(vh + 28));
    wb16(v->mdb + 10, (uint16_t)be32(vh + 4));
    wb32(v->mdb + 30, be32(vh + 64)); wb32(v->mdb + 70, be32(vh + 68));
    wb32(v->mdb + 84, be32(vh + 32)); wb32(v->mdb + 88, be32(vh + 36));
    v->cat.size = p->cat.x.blocks * v->alsize; v->cat.total = p->cat.total; v->cat.freen = p->cat.freen;
    v->cat.depth = (uint16_t)p->cat.depth; v->cat.leafrecs = p->cat.leafrecs;
    v->ext.size = p->ext.x.blocks * v->alsize; v->ext.total = p->ext.total; v->ext.freen = p->ext.freen;
    v->ext.depth = (uint16_t)p->ext.depth; v->ext.leafrecs = p->ext.leafrecs;
    return 0;
}

void hfsp_close(HVol *v)
{
    HPlus *p = v->hp;
    int i;
    if (!p) return;
    for (i = 0; i < NCACHE; i++) free(p->c[i].b);
    hfs_extlist_free(&p->cat.x);
    hfs_extlist_free(&p->ext.x);
    free(p);
    v->hp = 0;
}
