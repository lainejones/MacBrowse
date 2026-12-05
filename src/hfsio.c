/* hfsio.c - file I/O layer.  AmigaDOS (dos.library) build and a POSIX host build. */
#include "hfsio.h"
#include <string.h>
#include <stdlib.h>

/* Seconds between 1904-01-01 and 1978-01-01 (Amiga epoch): 27029 days. */
#define MAC_AMIGA_DELTA 2335305600UL
/* Seconds between 1904-01-01 and 1970-01-01 (Unix epoch). */
#define MAC_UNIX_DELTA  2082844800UL

void *xrealloc(void *p, unsigned long n) { return p ? realloc(p, n) : malloc(n); }

struct NDIF;
static void ndif_free(struct NDIF *d);      /* (DiskCopy 6 images: below) */

#if defined(AMIGA) || defined(__amigaos__)
/* ------------------------------------------------------------------ AmigaDOS */
#include <exec/types.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <proto/exec.h>
#include <proto/dos.h>

#include <exec/io.h>
#include <devices/trackdisk.h>
#include <dos/filehandler.h>

/* dev: a disk read straight from its exec device (a Mac CD in the CD drive): see dev_open */
struct IOF { BPTR fh; long pos; int raw; uint32_t hdr; struct NDIF *nd;
             struct MsgPort *port; struct IOStdReq *io; uint32_t base, blk, size, cpos, clen; unsigned char *cbuf; };

static char errbuf[80];
static const char *ioerr;               /* a message of our own for the last error, else IoErr() */

/* ---- a drive instead of an image file ----
 * "CD0:" (a mounted AmigaDOS device: its exec device, unit and partition start come from its
 * startup message, whatever filesystem it has or fails to recognise) or "scsi.device/2" (an exec
 * device and unit). The disk is read-only and read in whole blocks; a 32 KB cache keeps the
 * small B-tree node reads from going to the drive one by one. */
#define DEVCACHE 32768
static void dev_close(IOF *f)
{
    if (f->io) { if (f->io->io_Device) CloseDevice((struct IORequest *)f->io); DeleteIORequest((struct IORequest *)f->io); }
    if (f->port) DeleteMsgPort(f->port);
    if (f->cbuf) FreeMem(f->cbuf, DEVCACHE);
}
static IOF *dev_open(const char *name)
{
    char dev[64], dn[40];
    ULONG unit = 0, flags = 0, base = 0, blk = 2048;
    const char *sl = strchr(name, '/');
    size_t n = strlen(name);
    IOF *f;
    if (n > 1 && name[n - 1] == ':' && !strchr(name, '/') && n < sizeof dn) {
        struct DosList *dl;
        struct FileSysStartupMsg *fs = 0;
        memcpy(dn, name, n - 1); dn[n - 1] = 0;
        dev[0] = 0;
        dl = LockDosList(LDF_DEVICES | LDF_READ);
        if (!(dl = FindDosEntry(dl, (STRPTR)dn, LDF_DEVICES))) {
            UnLockDosList(LDF_DEVICES | LDF_READ);
            ioerr = "no such device is mounted";   /* (an Open() of it would ask for a volume) */
            return NULL;
        }
        if ((fs = (struct FileSysStartupMsg *)BADDR(dl->dol_misc.dol_handler.dol_Startup))
            && (ULONG)fs > 1024 && TypeOfMem(fs)) {
            const UBYTE *b = BADDR(fs->fssm_Device);
            struct DosEnvec *de = BADDR(fs->fssm_Environ);
            if (b && b[0] < sizeof dev) { memcpy(dev, b + 1, b[0]); dev[b[0]] = 0; }
            unit = fs->fssm_Unit; flags = fs->fssm_Flags;
            if (de && de->de_TableSize >= DE_UPPERCYL) {
                blk = de->de_SizeBlock * 4;
                base = de->de_LowCyl * de->de_Surfaces * de->de_BlocksPerTrack * blk;
            }
        }
        UnLockDosList(LDF_DEVICES | LDF_READ);
        if (!dev[0]) { ioerr = "not a disk device (no exec device behind it)"; return NULL; }
    } else if (sl && sl - name < (int)sizeof dev - 1 && (sl - name > 7 && !strncmp(sl - 7, ".device", 7))) {
        memcpy(dev, name, sl - name); dev[sl - name] = 0;
        unit = strtoul(sl + 1, NULL, 10);
    } else return NULL;
    if (!(f = calloc(1, sizeof(IOF)))) return NULL;
    f->port = CreateMsgPort();
    f->io = f->port ? (struct IOStdReq *)CreateIORequest(f->port, sizeof(struct IOStdReq)) : 0;
    f->cbuf = AllocMem(DEVCACHE, MEMF_PUBLIC);
    if (!f->io || !f->cbuf || OpenDevice((STRPTR)dev, unit, (struct IORequest *)f->io, flags)) {
        if (f->io) f->io->io_Device = 0;
        dev_close(f); free(f);
        ioerr = "cannot open the drive's device";
        return NULL;
    }
    {   /* the block size and the disk's size, from the drive itself when it says */
        struct DriveGeometry g;
        f->io->io_Command = TD_GETGEOMETRY; f->io->io_Data = &g; f->io->io_Length = sizeof g;
        if (!DoIO((struct IORequest *)f->io) && g.dg_SectorSize >= 512 && g.dg_SectorSize <= 4096) {
            blk = g.dg_SectorSize;
            f->size = g.dg_TotalSectors * g.dg_SectorSize;
        }
        f->io->io_Command = TD_CHANGESTATE;
        if (!DoIO((struct IORequest *)f->io) && f->io->io_Actual) {
            dev_close(f); free(f);
            ioerr = "no disk in the drive";
            return NULL;
        }
    }
    f->base = base; f->blk = blk; f->clen = 0;
    return f;
}
/* fill the cache with the blocks from off (block-aligned) on */
static int dev_fill(IOF *f, uint32_t off)
{
    f->io->io_Command = CMD_READ;
    f->io->io_Data = f->cbuf;
    f->io->io_Length = DEVCACHE;
    f->io->io_Offset = f->base + off;
    if (f->size && off + DEVCACHE > f->size) f->io->io_Length = (f->size - off + f->blk - 1) / f->blk * f->blk;
    if (DoIO((struct IORequest *)f->io) || !f->io->io_Actual) { f->clen = 0; ioerr = "read error on the drive"; return -1; }
    f->cpos = off; f->clen = f->io->io_Actual;
    return 0;
}
static int dev_pread(IOF *f, uint32_t off, void *buf, uint32_t len)
{
    unsigned char *b = buf;
    while (len) {
        uint32_t n;
        if (!f->clen || off < f->cpos || off >= f->cpos + f->clen)
            if (dev_fill(f, off / f->blk * f->blk)) return -1;
        n = f->cpos + f->clen - off;
        if (n > len) n = len;
        memcpy(b, f->cbuf + (off - f->cpos), n);
        off += n; b += n; len -= n;
    }
    return 0;
}

static IOF *os_open(const char *name, int mode)
{
    IOF *f;
    ioerr = 0;
    if ((f = dev_open(name)) || ioerr) {
        if (f && mode != IO_READ && mode != IO_READX) { dev_close(f); free(f); ioerr = "a drive is read-only here"; return NULL; }
        return f;
    }
    f = calloc(1, sizeof(IOF));
    if (!f) return NULL;
    f->pos = 0;
    if (mode == IO_UPDATE || mode == IO_READX) {
        /* Take an exclusive lock first: this fails if anyone else (e.g. ShapeShifter)
           has the file open, and keeps them out while we write. */
        BPTR lk = Lock((STRPTR)name, EXCLUSIVE_LOCK);
        if (!lk) { free(f); return NULL; }
        f->fh = OpenFromLock(lk);
        if (!f->fh) {
            /* No OpenFromLock (e.g. the vamos test runner): the exclusive lock has proved
               nobody else has the file open, so open it normally (MODE_OLDFILE is read/write). */
            UnLock(lk);
            f->fh = Open((STRPTR)name, MODE_OLDFILE);
        }
    } else if (mode == IO_CREATE) {
        f->fh = Open((STRPTR)name, MODE_NEWFILE);
    } else {
        f->fh = Open((STRPTR)name, MODE_OLDFILE);
    }
    if (!f->fh) { free(f); return NULL; }
    return f;
}

void io_close(IOF *f) { if (f) { if (f->io) dev_close(f); else Close(f->fh); ndif_free(f->nd); free(f); } }
/* "CD0:" (a mounted device's name, nothing after the colon) or "scsi.device/2" */
int io_isdrivename(const char *name)
{
    const char *sl = strchr(name, '/'), *c = strchr(name, ':');
    size_t n = strlen(name);
    if (sl && sl - name > 7 && !strncmp(sl - 7, ".device", 7) && !c) return 1;
    if (n > 1 && c == name + n - 1 && !sl) {
        char dn[40];
        struct DosList *dl;
        int r;
        if (n > sizeof dn) return 0;
        memcpy(dn, name, n - 1); dn[n - 1] = 0;
        dl = LockDosList(LDF_DEVICES | LDF_READ);
        r = FindDosEntry(dl, (STRPTR)dn, LDF_DEVICES) != 0;
        UnLockDosList(LDF_DEVICES | LDF_READ);
        return r;
    }
    return 0;
}
int io_isdrive(IOF *f) { return f->io != 0; }

static int seekto(IOF *f, uint32_t off)
{
    if ((long)off == f->pos) return 0;
    if (Seek(f->fh, (LONG)off, OFFSET_BEGINNING) < 0) return -1;
    f->pos = (long)off;
    return 0;
}

static int os_pread(IOF *f, uint32_t off, void *buf, uint32_t len)
{
    LONG r;
    if (f->io) return dev_pread(f, off, buf, len);
    if (seekto(f, off)) return -1;
    r = Read(f->fh, buf, (LONG)len);
    if (r < 0) { f->pos = -1; return -1; }
    f->pos += r;
    return (uint32_t)r == len ? 0 : -1;
}

static int os_pwrite(IOF *f, uint32_t off, const void *buf, uint32_t len)
{
    LONG r;
    if (f->io) return -1;
    if (seekto(f, off)) return -1;
    r = Write(f->fh, (APTR)buf, (LONG)len);
    if (r < 0) { f->pos = -1; return -1; }
    f->pos += r;
    return (uint32_t)r == len ? 0 : -1;
}

int io_write(IOF *f, const void *buf, uint32_t len)
{
    LONG r;
    if (f->io) return -1;
    r = Write(f->fh, (APTR)buf, (LONG)len);
    if (r > 0) f->pos += r;
    return (uint32_t)r == len ? 0 : -1;
}

static long os_size(IOF *f)
{
    long cur, sz;
    if (f->io) return f->size ? (long)f->size : 0x7FFFFFFF;
    cur = Seek(f->fh, 0, OFFSET_END);
    if (cur < 0) return -1;
    sz = Seek(f->fh, cur, OFFSET_BEGINNING);
    f->pos = cur;
    return sz;
}

int io_exists(const char *name)
{
    BPTR lk = Lock((STRPTR)name, SHARED_LOCK);
    if (!lk) return 0;
    UnLock(lk);
    return 1;
}

int io_isdir(const char *name)
{
    struct FileInfoBlock *fib;
    int r = 0;
    BPTR lk = Lock((STRPTR)name, SHARED_LOCK);
    if (!lk) return 0;
    fib = AllocDosObject(DOS_FIB, NULL);
    if (fib) {
        if (Examine(lk, fib)) r = fib->fib_DirEntryType > 0;
        FreeDosObject(DOS_FIB, fib);
    }
    UnLock(lk);
    return r;
}

int io_mkdir(const char *name)
{
    BPTR lk;
    if (io_isdir(name)) return 0;
    lk = CreateDir((STRPTR)name);
    if (!lk) return -1;
    UnLock(lk);
    return 0;
}

int io_delete(const char *name) { return DeleteFile((STRPTR)name) ? 0 : -1; }

const char *io_errstr(void)
{
    LONG e = IoErr();
    if (ioerr) { strncpy(errbuf, ioerr, sizeof errbuf - 1); ioerr = 0; return errbuf; }
    if (!Fault(e, NULL, errbuf, sizeof(errbuf))) {
        strcpy(errbuf, "error ");
    }
    return errbuf;
}

int io_scandir(const char *dir, io_dircb cb, void *ud)
{
    struct FileInfoBlock *fib;
    BPTR lk = Lock((STRPTR)dir, SHARED_LOCK);
    int r = 0;
    if (!lk) return -1;
    fib = AllocDosObject(DOS_FIB, NULL);
    if (!fib) { UnLock(lk); return -1; }
    if (Examine(lk, fib) && fib->fib_DirEntryType > 0) {
        while (ExNext(lk, fib)) {
            r = cb(fib->fib_FileName, fib->fib_DirEntryType > 0, ud);
            if (r) break;
        }
    } else r = -1;
    FreeDosObject(DOS_FIB, fib);
    UnLock(lk);
    return r;
}

uint32_t io_mactime(void)
{
    struct DateStamp ds;
    DateStamp(&ds);
    return MAC_AMIGA_DELTA + (uint32_t)ds.ds_Days * 86400UL + ds.ds_Minute * 60UL + ds.ds_Tick / 50;
}

uint32_t io_filemactime(const char *name)
{
    struct FileInfoBlock *fib;
    uint32_t t = 0;
    BPTR lk = Lock((STRPTR)name, SHARED_LOCK);
    if (!lk) return 0;
    fib = AllocDosObject(DOS_FIB, NULL);
    if (fib) {
        if (Examine(lk, fib))
            t = MAC_AMIGA_DELTA + (uint32_t)fib->fib_Date.ds_Days * 86400UL +
                fib->fib_Date.ds_Minute * 60UL + fib->fib_Date.ds_Tick / 50;
        FreeDosObject(DOS_FIB, fib);
    }
    UnLock(lk);
    return t;
}

void io_setfiletime(const char *name, uint32_t mt)
{
    struct DateStamp ds;
    if (mt < MAC_AMIGA_DELTA) return;
    mt -= MAC_AMIGA_DELTA;
    ds.ds_Days = mt / 86400UL;
    mt %= 86400UL;
    ds.ds_Minute = mt / 60;
    ds.ds_Tick = (mt % 60) * 50;
    SetFileDate((STRPTR)name, &ds);
}

void io_setcomment(const char *name, const char *c) { SetComment((STRPTR)name, (STRPTR)c); }

#else
/* ------------------------------------------------------------------ POSIX host */
#include <stdio.h>
#include <errno.h>
#include <time.h>
#include <sys/stat.h>
#include <dirent.h>
#include <utime.h>
#include <fcntl.h>
#include <unistd.h>

struct IOF { int fd; int raw; uint32_t hdr; struct NDIF *nd; };

static IOF *os_open(const char *name, int mode)
{
    IOF *f = calloc(1, sizeof(IOF));
    int fl = mode == IO_UPDATE ? O_RDWR : mode == IO_READX ? O_RDONLY : mode == IO_CREATE ? (O_WRONLY | O_CREAT | O_TRUNC) : O_RDONLY;
    if (!f) return NULL;
    f->fd = open(name, fl, 0644);
    if (f->fd < 0) { free(f); return NULL; }
    return f;
}
void io_close(IOF *f) { if (f) { close(f->fd); ndif_free(f->nd); free(f); } }
int io_isdrive(IOF *f) { (void)f; return 0; }
int io_isdrivename(const char *name) { (void)name; return 0; }
static int os_pread(IOF *f, uint32_t off, void *buf, uint32_t len)
{ return pread(f->fd, buf, len, off) == (ssize_t)len ? 0 : -1; }
static int os_pwrite(IOF *f, uint32_t off, const void *buf, uint32_t len)
{ return pwrite(f->fd, buf, len, off) == (ssize_t)len ? 0 : -1; }
int io_write(IOF *f, const void *buf, uint32_t len)
{ return write(f->fd, buf, len) == (ssize_t)len ? 0 : -1; }
static long os_size(IOF *f) { struct stat st; return fstat(f->fd, &st) ? -1 : (long)st.st_size; }
int io_exists(const char *n) { struct stat st; return stat(n, &st) == 0; }
int io_isdir(const char *n) { struct stat st; return stat(n, &st) == 0 && S_ISDIR(st.st_mode); }
int io_mkdir(const char *n) { if (io_isdir(n)) return 0; return mkdir(n, 0755); }
int io_delete(const char *n) { return io_isdir(n) ? rmdir(n) : unlink(n); }
const char *io_errstr(void) { return strerror(errno); }
int io_scandir(const char *dir, io_dircb cb, void *ud)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    char p[1024];
    int r = 0;
    if (!d) return -1;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
        if ((r = cb(e->d_name, io_isdir(p), ud))) break;
    }
    closedir(d);
    return r;
}
static long tzoff(time_t t) { struct tm lt = *localtime(&t), gt = *gmtime(&t); return (long)(mktime(&lt) - mktime(&gt)); }
uint32_t io_mactime(void) { time_t t = time(NULL); return (uint32_t)(t + tzoff(t)) + MAC_UNIX_DELTA; }
uint32_t io_filemactime(const char *n)
{ struct stat st; if (stat(n, &st)) return 0; return (uint32_t)(st.st_mtime + tzoff(st.st_mtime)) + MAC_UNIX_DELTA; }
void io_setfiletime(const char *n, uint32_t mt)
{
    struct utimbuf ub; time_t t;
    if (mt < MAC_UNIX_DELTA) return;
    t = (time_t)(mt - MAC_UNIX_DELTA);
    t -= tzoff(t);
    ub.actime = ub.modtime = t;
    utime(n, &ub);
}
void io_setcomment(const char *n, const char *c) { (void)n; (void)c; }
#endif

/* ------------------------------------------------------------------ raw CD images
 * A CD image with 2352-byte raw sectors (.bin, MODE1/2352 or MODE2/2352) is read as the 2048-byte
 * sectors the filesystem sees: each sector starts with the sync pattern 00 FF*10 00, then the header
 * (16 bytes, MODE2 form 1 another 8 of subheader), then the user data. A .cue given as the image opens
 * the first FILE it names (next to the .cue). Raw images are read-only. */
static const unsigned char cd_sync[12] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };

static int ends_ci(const char *s, const char *suf)
{
    size_t a = strlen(s), b = strlen(suf), i;
    if (a < b) return 0;
    for (i = 0; i < b; i++) {
        char x = s[a - b + i], y = suf[i];
        if (x >= 'A' && x <= 'Z') x += 32;
        if (x != y) return 0;
    }
    return 1;
}
/* the image file a .cue names: written to out (at most n bytes); 0 if found */
static int cue_file(const char *cue, char *out, size_t n)
{
    IOF *f = os_open(cue, IO_READ);
    static char buf[2048];
    char *p, *q;
    long sz;
    size_t dl;
    const char *slash;
    if (!f) return -1;
    sz = os_size(f);
    if (sz <= 0) { io_close(f); return -1; }
    if (sz > (long)sizeof buf - 1) sz = sizeof buf - 1;
    if (os_pread(f, 0, buf, (uint32_t)sz)) { io_close(f); return -1; }
    io_close(f);
    buf[sz] = 0;
    for (p = buf; *p; p++) {
        if ((p == buf || p[-1] == '\n' || p[-1] == ' ' || p[-1] == '\t') && !strncmp(p, "FILE", 4)) break;
    }
    if (!*p || !(p = strchr(p, '"')) || !(q = strchr(p + 1, '"'))) return -1;
    *q = 0; p++;
    slash = strrchr(cue, '/');
    if (!slash) slash = strrchr(cue, ':');
    dl = slash ? (size_t)(slash - cue + 1) : 0;
    if (dl + strlen(p) + 1 > n) return -1;
    memcpy(out, cue, dl); strcpy(out + dl, p);
    return 0;
}

/* ------------------------------------------------------------------ DiskCopy 6 (NDIF) images
 * A compressed Disk Copy 6 image keeps its chunk table in its resource fork ('bcem' 128): a
 * 128-byte header (the size in 512-byte sectors at 0x44), then 12-byte entries - start sector
 * (3 bytes), type (1: 0 zeros, 2 raw, 0x83 ADC, 0xFF end), offset and length in the data fork.
 * On the Amiga the resource fork is the image's ._name (AppleDouble) or name.rsrc. Read-only;
 * a decompressed chunk (256 KB is usual) is kept for the reads that follow. */
typedef struct NDIF {
    uint32_t n, total;
    uint32_t *sec, *off, *len;
    uint8_t *type;
    int cidx;                   /* the chunk in cbuf, -1 none */
    uint8_t *cbuf, *ibuf;
    uint32_t ccap, icap;
} NDIF;

static void ndif_free(NDIF *d)
{
    if (!d) return;
    free(d->sec); free(d->off); free(d->len); free(d->type); free(d->cbuf); free(d->ibuf); free(d);
}

/* the resource fork of name: ._name or name.rsrc, read whole; NULL if none (or over 1 MB) */
static uint8_t *rsrc_of(const char *name, uint32_t *plen)
{
    static char p[600];
    const char *b = strrchr(name, '/');
    IOF *f;
    uint8_t *d = 0;
    long sz;
    int ad;
    if (!b) b = strrchr(name, ':');
    b = b ? b + 1 : name;
    for (ad = 1; ad >= 0; ad--) {
        if (strlen(name) + 8 > sizeof p) return 0;
        if (ad) { memcpy(p, name, b - name); strcpy(p + (b - name), "._"); strcat(p, b); }
        else { strcpy(p, name); strcat(p, ".rsrc"); }
        if (!(f = os_open(p, IO_READ))) continue;
        sz = os_size(f);
        if (sz > 0 && sz < 1048576 && (d = malloc(sz)) && !os_pread(f, 0, d, (uint32_t)sz)) {
            io_close(f);
            if (ad) {                           /* AppleDouble: entry 2 is the resource fork */
                uint32_t i, ne = (d[24] << 8) | d[25];
                if (sz < 26 || d[0] || d[1] != 5 || d[2] != 0x16 || d[3] != 7) { free(d); return 0; }
                for (i = 0; i < ne && 26 + 12 * i + 12 <= (uint32_t)sz; i++) {
                    const uint8_t *e = d + 26 + 12 * i;
                    uint32_t id = (uint32_t)e[0] << 24 | e[1] << 16 | e[2] << 8 | e[3];
                    uint32_t o = (uint32_t)e[4] << 24 | e[5] << 16 | e[6] << 8 | e[7];
                    uint32_t l = (uint32_t)e[8] << 24 | e[9] << 16 | e[10] << 8 | e[11];
                    if (id == 2 && o + l <= (uint32_t)sz) { memmove(d, d + o, l); *plen = l; return d; }
                }
                free(d);
                return 0;
            }
            *plen = (uint32_t)sz;
            return d;
        }
        free(d); d = 0;
        io_close(f);
    }
    return 0;
}
static uint32_t g32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* the 'bcem' resource of a resource fork -> its chunk table; NULL if there is none */
static NDIF *ndif_load(const uint8_t *r, uint32_t rl)
{
    uint32_t dof, mof, tl, nt, i, j;
    NDIF *d;
    if (rl < 16 || (dof = g32(r)) >= rl || (mof = g32(r + 4)) + 30 > rl) return 0;
    tl = mof + ((r[mof + 24] << 8) | r[mof + 25]);
    if (tl + 2 > rl) return 0;
    nt = ((r[tl] << 8) | r[tl + 1]) + 1;
    for (i = 0; i < nt && tl + 2 + 8 * i + 8 <= rl; i++) {
        const uint8_t *t = r + tl + 2 + 8 * i;
        uint32_t cnt = ((t[4] << 8) | t[5]) + 1, ref = tl + ((t[6] << 8) | t[7]);
        if (memcmp(t, "bcem", 4)) continue;
        for (j = 0; j < cnt && ref + 12 * j + 12 <= rl; j++) {
            const uint8_t *rf = r + ref + 12 * j;
            uint32_t at = dof + (((uint32_t)rf[5] << 16) | (rf[6] << 8) | rf[7]), bl, k, n;
            const uint8_t *b;
            if (at + 4 > rl || (bl = g32(r + at)) < 128 + 12 || at + 4 + bl > rl) continue;
            b = r + at + 4;
            n = (bl - 128) / 12;
            if (!(d = calloc(1, sizeof *d))) return 0;
            d->sec = malloc(4 * (n + 1)); d->off = malloc(4 * n); d->len = malloc(4 * n); d->type = malloc(n);
            if (!d->sec || !d->off || !d->len || !d->type) { ndif_free(d); return 0; }
            d->total = g32(b + 0x44);
            for (k = 0; k < n; k++) {
                const uint8_t *e = b + 128 + 12 * k;
                d->sec[k] = (uint32_t)e[0] << 16 | e[1] << 8 | e[2];
                d->type[k] = e[3]; d->off[k] = g32(e + 4); d->len[k] = g32(e + 8);
                if (e[3] == 0xFF) break;
            }
            d->n = k;                           /* chunks before the end marker */
            d->sec[k] = k < n ? d->sec[k] : d->total;
            if (k < n && d->sec[k] > d->total) d->total = d->sec[k];
            d->cidx = -1;
            return d;
        }
    }
    return 0;
}

/* Apple Data Compression: n bytes at in -> at most cap bytes; returns the bytes made */
static uint32_t adc(const uint8_t *in, uint32_t n, uint8_t *out, uint32_t cap)
{
    uint32_t i = 0, o = 0;
    while (i < n && o < cap) {
        unsigned b = in[i++];
        if (b & 0x80) { uint32_t l = (b & 0x7F) + 1; while (l-- && o < cap && i < n) out[o++] = in[i++]; }
        else {
            uint32_t l, d;
            if (b & 0x40) { if (i + 2 > n) break; l = (b & 0x3F) + 4; d = ((uint32_t)in[i] << 8 | in[i + 1]) + 1; i += 2; }
            else { if (i + 1 > n) break; l = ((b >> 2) & 0xF) + 3; d = ((uint32_t)(b & 3) << 8 | in[i]) + 1; i++; }
            if (d > o) break;
            while (l-- && o < cap) { out[o] = out[o - d]; o++; }
        }
    }
    return o;
}

/* chunk k into d->cbuf */
static int ndif_chunk(IOF *f, NDIF *d, uint32_t k)
{
    uint32_t want = (d->sec[k + 1] - d->sec[k]) * 512, got;
    if ((int)k == d->cidx) return 0;
    d->cidx = -1;
    if (want > d->ccap) { free(d->cbuf); if (!(d->cbuf = malloc(want))) { d->ccap = 0; return -1; } d->ccap = want; }
    if (d->type[k] == 0 || d->type[k] == 1) { memset(d->cbuf, 0, want); d->cidx = k; return 0; }
    if (d->len[k] > d->icap) { free(d->ibuf); if (!(d->ibuf = malloc(d->len[k]))) { d->icap = 0; return -1; } d->icap = d->len[k]; }
    if (os_pread(f, d->off[k], d->ibuf, d->len[k])) return -1;
    if (d->type[k] == 2) got = d->len[k] < want ? d->len[k] : want, memcpy(d->cbuf, d->ibuf, got);
    else if (d->type[k] == 0x83) got = adc(d->ibuf, d->len[k], d->cbuf, want);
    else return -1;
    if (got < want) memset(d->cbuf + got, 0, want - got);
    d->cidx = k;
    return 0;
}
static int ndif_pread(IOF *f, uint32_t off, void *buf, uint32_t len)
{
    NDIF *d = f->nd;
    uint8_t *b = buf;
    while (len) {
        uint32_t sec = off / 512, lo = 0, hi = d->n, k, in, n;
        while (hi - lo > 1) { k = (lo + hi) / 2; if (d->sec[k] <= sec) lo = k; else hi = k; }
        if (lo >= d->n || sec >= d->sec[lo + 1] || ndif_chunk(f, d, lo)) return -1;
        in = off - d->sec[lo] * 512;
        n = (d->sec[lo + 1] - d->sec[lo]) * 512 - in;
        if (n > len) n = len;
        memcpy(b, d->cbuf + in, n);
        off += n; b += n; len -= n;
    }
    return 0;
}

IOF *io_open(const char *name, int mode)
{
    static char bin[512];           /* (static: MacBrowse runs in a 4 KB stack, and folder copies recurse) */
    unsigned char s[16];
    IOF *f;
    if (ends_ci(name, ".cue")) {
        if (mode != IO_READ && mode != IO_READX) return NULL;
        if (cue_file(name, bin, sizeof bin)) return NULL;
        name = bin;
    }
    f = os_open(name, mode);
    if (!f) return NULL;
    f->raw = 0; f->hdr = 0; f->nd = 0;
    if (mode != IO_CREATE && !io_isdrive(f) && !os_pread(f, 0, s, 16) && !memcmp(s, cd_sync, 12)) {
        if (mode == IO_UPDATE) { io_close(f); return NULL; }        /* read-only */
        f->raw = 1;
        f->hdr = s[15] == 2 ? 24 : 16;
    }
    if (mode != IO_CREATE && !f->raw && !io_isdrive(f)) {     /* a DiskCopy 6 image: its chunk table */
        uint32_t rl;
        uint8_t *r = rsrc_of(name, &rl);
        if (r) { f->nd = ndif_load(r, rl); free(r); }
        if (f->nd && mode == IO_UPDATE) { io_close(f); return NULL; }   /* read-only */
    }
    return f;
}
int io_pread(IOF *f, uint32_t off, void *buf, uint32_t len)
{
    unsigned char *b = buf;
    if (f->nd) return ndif_pread(f, off, buf, len);
    if (!f->raw) return os_pread(f, off, buf, len);
    while (len) {
        uint32_t sec = off / 2048, in = off % 2048, n = 2048 - in;
        if (n > len) n = len;
        if (os_pread(f, sec * 2352 + f->hdr + in, b, n)) return -1;
        off += n; b += n; len -= n;
    }
    return 0;
}
int io_pwrite(IOF *f, uint32_t off, const void *buf, uint32_t len)
{
    if (f->raw || f->nd) return -1;
    return os_pwrite(f, off, buf, len);
}
int io_readonly(IOF *f) { return f->raw || f->nd || io_isdrive(f); }
long io_size(IOF *f)
{
    long sz = os_size(f);
    if (f->nd) return (long)f->nd->total * 512;
    return f->raw && sz > 0 ? sz / 2352 * 2048 : sz;
}