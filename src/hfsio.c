/* hfsio.c - file I/O layer.  AmigaDOS (dos.library) build and a POSIX host build. */
#include "hfsio.h"
#include <string.h>
#include <stdlib.h>

/* Seconds between 1904-01-01 and 1978-01-01 (Amiga epoch): 27029 days. */
#define MAC_AMIGA_DELTA 2335305600UL
/* Seconds between 1904-01-01 and 1970-01-01 (Unix epoch). */
#define MAC_UNIX_DELTA  2082844800UL

void *xrealloc(void *p, unsigned long n) { return p ? realloc(p, n) : malloc(n); }

#if defined(AMIGA) || defined(__amigaos__)
/* ------------------------------------------------------------------ AmigaDOS */
#include <exec/types.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <proto/exec.h>
#include <proto/dos.h>

struct IOF { BPTR fh; long pos; int raw; uint32_t hdr; };

static char errbuf[80];

static IOF *os_open(const char *name, int mode)
{
    IOF *f = malloc(sizeof(IOF));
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

void io_close(IOF *f) { if (f) { Close(f->fh); free(f); } }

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
    if (seekto(f, off)) return -1;
    r = Read(f->fh, buf, (LONG)len);
    if (r < 0) { f->pos = -1; return -1; }
    f->pos += r;
    return (uint32_t)r == len ? 0 : -1;
}

static int os_pwrite(IOF *f, uint32_t off, const void *buf, uint32_t len)
{
    LONG r;
    if (seekto(f, off)) return -1;
    r = Write(f->fh, (APTR)buf, (LONG)len);
    if (r < 0) { f->pos = -1; return -1; }
    f->pos += r;
    return (uint32_t)r == len ? 0 : -1;
}

int io_write(IOF *f, const void *buf, uint32_t len)
{
    LONG r = Write(f->fh, (APTR)buf, (LONG)len);
    if (r > 0) f->pos += r;
    return (uint32_t)r == len ? 0 : -1;
}

static long os_size(IOF *f)
{
    long cur = Seek(f->fh, 0, OFFSET_END), sz;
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

struct IOF { int fd; int raw; uint32_t hdr; };

static IOF *os_open(const char *name, int mode)
{
    IOF *f = malloc(sizeof(IOF));
    int fl = mode == IO_UPDATE ? O_RDWR : mode == IO_READX ? O_RDONLY : mode == IO_CREATE ? (O_WRONLY | O_CREAT | O_TRUNC) : O_RDONLY;
    if (!f) return NULL;
    f->fd = open(name, fl, 0644);
    if (f->fd < 0) { free(f); return NULL; }
    return f;
}
void io_close(IOF *f) { if (f) { close(f->fd); free(f); } }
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
    f->raw = 0; f->hdr = 0;
    if (mode != IO_CREATE && !os_pread(f, 0, s, 16) && !memcmp(s, cd_sync, 12)) {
        if (mode == IO_UPDATE) { io_close(f); return NULL; }        /* read-only */
        f->raw = 1;
        f->hdr = s[15] == 2 ? 24 : 16;
    }
    return f;
}
int io_pread(IOF *f, uint32_t off, void *buf, uint32_t len)
{
    unsigned char *b = buf;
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
    if (f->raw) return -1;
    return os_pwrite(f, off, buf, len);
}
long io_size(IOF *f)
{
    long sz = os_size(f);
    return f->raw && sz > 0 ? sz / 2352 * 2048 : sz;
}