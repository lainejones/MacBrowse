/* mount.c - mount / unmount an HFS image as an AmigaDOS device with MacHFS-Handler.
 * Shared by MacMount and "MacBrowse <image> MOUNT <device>".  Amiga only.
 */
#include <exec/types.h>
#include <exec/memory.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <stdio.h>
#include <string.h>
#include "hfs.h"
#include "charset.h"
#include "mount.h"
#include "hfsio.h"
#include <stdarg.h>

/* Messages go to stdout, or (hfv_silent, the MacBrowse window) only into hfv_msg. */
int hfv_silent;
char hfv_msg[256];

static void say(const char *fmt, ...)
{
    va_list ap;
    int n = strlen(hfv_msg);
    va_start(ap, fmt);
    vsnprintf(hfv_msg + n, sizeof hfv_msg - n, fmt, ap);
    va_end(ap);
    if (!hfv_silent) fputs(hfv_msg + n, stdout);
}

/* The handler: the one asked for, else L:MacHFS-Handler, else the one in the
   program's own drawer (so an unpacked archive works without installing). */
static int find_handler(const char *want, char *out, int len)
{
    BPTR lk;
    if (want) { strncpy(out, want, len - 1); out[len - 1] = 0; }
    else strcpy(out, HFV_HANDLER);
    if ((lk = Lock((STRPTR)out, SHARED_LOCK))) { UnLock(lk); return 0; }
    if (!want && (lk = Lock((STRPTR)"PROGDIR:MacHFS-Handler", SHARED_LOCK))) {
        int ok = NameFromLock(lk, (STRPTR)out, len);
        UnLock(lk);
        if (ok) return 0;
    }
    say("Cannot find %s (copy MacHFS-Handler to L:)\n", want ? want : HFV_HANDLER);
    return -1;
}

/* BSTR in public memory: it must outlive the program that mounts. */
static BSTR mkbstr(const char *s)
{
    int n = strlen(s);
    UBYTE *b;
    if (n > 255) return 0;
    b = AllocVec(n + 2, MEMF_PUBLIC | MEMF_CLEAR);
    if (!b) return 0;
    b[0] = (UBYTE)n;
    memcpy(b + 1, s, n);
    return MKBADDR(b);
}

static int ncase_eq(const char *a, const char *b, int n)
{
    while (n--) {
        int x = (unsigned char)*a++, y = (unsigned char)*b++;
        if (x >= 0x41 && x <= 0x5A) x += 32;
        if (y >= 0x41 && y <= 0x5A) y += 32;
        if (x != y) return 0;
    }
    return 1;
}

static void devname(char *out, const char *dev)
{
    int n;
    strncpy(out, dev, 31);
    out[31] = 0;
    n = strlen(out);
    if (n && out[n - 1] == ':') out[n - 1] = 0;
}

static struct DosList *find_dev(const char *name, ULONG flags)
{
    struct DosList *dl = LockDosList(LDF_DEVICES | flags);
    dl = FindDosEntry(dl, (STRPTR)name, LDF_DEVICES);
    if (!dl) UnLockDosList(LDF_DEVICES | flags);
    return dl;          /* still locked when found */
}

int hfv_mount(const MountOpts *m)
{
    static char name[32], abspath[256], startup[400], full[40], hpath[256];
    static HVol v;
    struct DosList *dl;
    struct MsgPort *mp;
    BPTR lk;
    BSTR hb, sb;
    char vname[40];
    int n, bad;

    hfv_msg[0] = 0;
    devname(name, m->device);
    if (!name[0] || strchr(name, ':') || strchr(name, '/')) { say("Bad device name %s\n", m->device); return 10; }
    if ((dl = find_dev(name, LDF_READ))) {
        UnLockDosList(LDF_DEVICES | LDF_READ);
        say("%s: is already mounted\n", name);
        return 10;
    }
    if (find_handler(m->handler, hpath, sizeof hpath)) return 20;
    /* the handler has no current directory: give it the full path (a drive, "CD0:" or
       "scsi.device/2", goes as it is, read-only) */
    if (io_isdrivename(m->image)) {
        if (strlen(m->image) >= sizeof abspath) return 20;
        strcpy(abspath, m->image);
        ((MountOpts *)m)->ro = 1;
    } else if (!(lk = Lock((STRPTR)m->image, SHARED_LOCK))) {
        LONG e = IoErr();
        if (e == ERROR_OBJECT_IN_USE) say("%s: in use (mounted already, or open in ShapeShifter)\n", m->image);
        else { char f[80]; Fault(e, (STRPTR)m->image, (STRPTR)f, sizeof f); say("%s\n", f); }
        return 20;
    } else {
        n = NameFromLock(lk, (STRPTR)abspath, sizeof(abspath));
        UnLock(lk);
        if (!n) { say("%s: path too long\n", m->image); return 20; }
    }
    if (strchr(abspath, '"')) { say("%s: the path cannot contain quotes\n", abspath); return 20; }
    /* Not every file system enforces the handler's exclusive lock (host-folder
       drives in emulators may not): refuse an image another MacHFS device has. */
    {
        struct DosList *d = LockDosList(LDF_DEVICES | LDF_READ);
        char other[40];
        other[0] = 0;
        while ((d = NextDosEntry(d, LDF_DEVICES))) {
            UBYTE *st = BADDR(d->dol_misc.dol_handler.dol_Startup);
            int al = strlen(abspath);
            if (!d->dol_Task || !st || (ULONG)st < 0x400 || st[0] < al + 2) continue;
            if (st[1] == '"' && ncase_eq((char *)st + 2, abspath, al) && st[2 + al] == '"') {
                UBYTE *nm = BADDR(d->dol_Name);
                int k = nm[0] < 38 ? nm[0] : 38;
                memcpy(other, nm + 1, k);
                other[k] = 0;
                break;
            }
        }
        UnLockDosList(LDF_DEVICES | LDF_READ);
        if (other[0]) { say("%s: already mounted as %s:\n", abspath, other); return 20; }
    }
    /* an image that can only be read (HFS+, a DiskCopy 6 image, a raw CD, a drive): read-only */
    if (!m->ro && !hfs_open(&v, abspath, HFS_EXCL, m->part)) {
        int ro = v.plus || io_readonly(v.f);
        hfs_close(&v);
        if (ro) {
            ((MountOpts *)m)->ro = 1;
            if (!m->quiet) say("%s: can only be read here: mounted read-only\n", m->image);
        }
    }
    /* check it now, for a clear message (the handler checks again) */
    bad = hfs_open(&v, abspath, m->ro ? HFS_EXCL : 1, m->part);
    if (bad && !m->ro && strstr(v.err, "marked as mounted") && !hfs_open(&v, abspath, HFS_EXCL, m->part)) {
        /* not marked cleanly unmounted (common on CD images; or ShapeShifter has it): reading is safe */
        bad = 0;
        ((MountOpts *)m)->ro = 1;
        if (!m->quiet) say("%s: not marked as cleanly unmounted: mounted read-only\n", m->image);
    }
    if (bad) {
        char *nl;
        while ((nl = strchr(v.err, '\n'))) *nl = ' ';
        say("%s: %s\n", m->image, v.err);
        if (strstr(v.err, "mounted")) say("Quit ShapeShifter first, or mount it read-only (RO).\n");
        return 20;
    }
    amiga_name(vname, v.name, 0);
    hfs_close(&v);

    /* always an option after the quoted path: the handler strips the quotes of a
       startup line that is one quoted string (what Mount passes) */
    n = snprintf(startup, sizeof(startup), "\"%s\" %s%s", abspath, m->ro ? "RO" : "RW", m->nodouble ? " NODOUBLE" : "");
    if (m->part >= 0) n += snprintf(startup + n, sizeof(startup) - n, " PART=%d", m->part);
    if (m->log) n += snprintf(startup + n, sizeof(startup) - n, " LOG=%s", m->log);
    if (n > 255) { say("Image path too long\n"); return 20; }
    hb = mkbstr(hpath);
    sb = mkbstr(startup);
    dl = MakeDosEntry((STRPTR)name, DLT_DEVICE);
    if (!hb || !sb || !dl) { say("Out of memory\n"); return 20; }
    dl->dol_misc.dol_handler.dol_Handler = hb;
    dl->dol_misc.dol_handler.dol_StackSize = m->stack > 4096 ? m->stack : 16384;
    dl->dol_misc.dol_handler.dol_Priority = 5;
    dl->dol_misc.dol_handler.dol_Startup = sb;
    dl->dol_misc.dol_handler.dol_SegList = 0;
    dl->dol_misc.dol_handler.dol_GlobVec = -1;
    LockDosList(LDF_DEVICES | LDF_WRITE);
    n = AddDosEntry(dl);
    UnLockDosList(LDF_DEVICES | LDF_WRITE);
    if (!n) { say("%s: cannot add the device\n", name); FreeDosEntry(dl); return 20; }

    /* start the handler now, so errors show here */
    snprintf(full, sizeof(full), "%s:", name);
    mp = DeviceProc((STRPTR)full);
    if (!mp) {
        char msg[80];
        LONG e = IoErr();
        Fault(e, (STRPTR)"", (STRPTR)msg, sizeof(msg));
        say("%s: the handler did not start%s\n", name, msg);
        if ((dl = find_dev(name, LDF_WRITE))) {
            RemDosEntry(dl);
            UnLockDosList(LDF_DEVICES | LDF_WRITE);
        }
        return 20;
    }
    if (!m->quiet) say("%s mounted: %s as volume \"%s\"%s\n", full, abspath, vname, m->ro ? " (read-only)" : "");
    return 0;
}

int hfv_unmount(const char *device, int quiet)
{
    static char name[32];
    struct DosList *dl;
    struct MsgPort *mp;
    BPTR seg;

    hfv_msg[0] = 0;
    devname(name, device);
    if (!(dl = find_dev(name, LDF_READ))) { say("%s: is not mounted\n", name); return 10; }
    mp = dl->dol_Task;
    UnLockDosList(LDF_DEVICES | LDF_READ);
    if (mp) {
        if (!DoPkt(mp, ACTION_DIE, 0, 0, 0, 0, 0)) {
            LONG e = IoErr();
            if (e == ERROR_OBJECT_IN_USE) say("%s: files or drawers on it are still in use\n", name);
            else { char f[80]; Fault(e, (STRPTR)name, (STRPTR)f, sizeof f); say("%s\n", f); }
            return 10;
        }
    }
    if ((dl = find_dev(name, LDF_WRITE))) {
        if (dl->dol_Task) {     /* started again meanwhile */
            UnLockDosList(LDF_DEVICES | LDF_WRITE);
            say("%s: is busy again\n", name);
            return 10;
        }
        seg = dl->dol_misc.dol_handler.dol_SegList;
        RemDosEntry(dl);
        UnLockDosList(LDF_DEVICES | LDF_WRITE);
        /* the handler replied to ACTION_DIE inside Forbid() and then ended: its code is free */
        if (seg) UnLoadSeg(seg);
    }
    if (!quiet) say("%s: unmounted\n", name);
    return 0;
}
