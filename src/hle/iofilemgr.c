/* psprecomp — IoFileMgrForUser.
 *
 * The PSP's file API, mapped onto a host directory. Games address the UMD as
 * `disc0:/` and the Memory Stick as `ms0:/`, so those prefixes are rewritten to
 * subdirectories of a root the host chooses.
 *
 * Reads go straight into guest memory, which means a game loading assets is
 * doing the real thing -- and a texture or model that arrives byte-correct is
 * strong evidence the recompiled code around it is behaving too.
 */

#include "psprecomp/hle.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>
#include <time.h>

#ifdef _WIN32
#  include <io.h>
#else
#  include <dirent.h>
#endif

#define MAX_FILES 64
#define MAX_DIRS  16

/* Open flags, as the guest passes them. */
#define PSP_O_RDONLY 0x0001
#define PSP_O_WRONLY 0x0002
#define PSP_O_RDWR   0x0003
#define PSP_O_APPEND 0x0100
#define PSP_O_CREAT  0x0200
#define PSP_O_TRUNC  0x0400

typedef struct { FILE *f; int used; } io_file;

typedef struct {
    int used;
#ifdef _WIN32
    intptr_t handle;
    struct _finddata_t data;
    int first;
    int done;
#else
    DIR *dir;
#endif
} io_dir;

static io_file g_file[MAX_FILES];
static io_dir  g_dir[MAX_DIRS];
static char    g_root[512];
static uint64_t g_bytes_read;

void psp_io_set_root(const char *root) {
    snprintf(g_root, sizeof g_root, "%s", root ? root : ".");
}

void psp_io_reset(void) {
    for (int i = 0; i < MAX_FILES; i++) {
        if (g_file[i].used && g_file[i].f) fclose(g_file[i].f);
        g_file[i].used = 0;
        g_file[i].f = NULL;
    }
    memset(g_dir, 0, sizeof g_dir);
    g_bytes_read = 0;
    if (!g_root[0]) psp_io_set_root(".");
}

void psp_io_init(void) { g_root[0] = '\0'; psp_io_reset(); }

uint64_t psp_io_bytes_read(void) { return g_bytes_read; }

static int lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

/* ASCII case-insensitive prefix test: device names are not case-sensitive on the PSP. */
static int has_prefix(const char *s, const char *prefix) {
    for (; *prefix; s++, prefix++)
        if (lower((unsigned char)*s) != *prefix) return 0;
    return 1;
}

#ifndef _WIN32
/* The Memory Stick is FAT (case-insensitive); a POSIX host is not. Resolve each
 * component of `rel` under `base` by exact match first, then by ASCII case-insensitive
 * match. A component that does not exist yet (create, mkdir) is kept as given. */
static void resolve_ci(const char *base, const char *rel, char *out, size_t cap) {
    snprintf(out, cap, "%s/%s", base, rel);
    struct stat st;
    if (!*rel || stat(out, &st) == 0) return;
    char cur[1024];
    snprintf(cur, sizeof cur, "%s", base);
    while (*rel) {
        while (*rel == '/') rel++;
        if (!*rel) break;
        size_t len = strcspn(rel, "/");
        char seg[256], cand[1024];
        snprintf(seg, sizeof seg, "%.*s", (int)len, rel);
        snprintf(cand, sizeof cand, "%s/%s", cur, seg);
        if (stat(cand, &st) != 0) {
            DIR *d = opendir(cur);
            struct dirent *de;
            while (d && (de = readdir(d)) != NULL) {
                size_t i = 0;
                while (seg[i] && lower((unsigned char)seg[i]) == lower((unsigned char)de->d_name[i])) i++;
                if (!seg[i] && !de->d_name[i]) { snprintf(cand, sizeof cand, "%s/%s", cur, de->d_name); break; }
            }
            if (d) closedir(d);
        }
        snprintf(cur, sizeof cur, "%s", cand);
        rel += len;
    }
    snprintf(out, cap, "%s", cur);
}
#endif

/* Rewrite a PSP path into a host path. The device prefix becomes a
 * subdirectory so a disc image and a memory-stick image can coexist under one
 * root without colliding. Backslashes are separators, device names ignore case,
 * and under ms0: so do file names on POSIX hosts. */
static void map_path(const char *guest, char *out, size_t cap) {
    const char *p = guest;
    const char *sub = "disc";

    if      (has_prefix(p, "disc0:")) { p += 6; sub = "disc"; }
    else if (has_prefix(p, "umd0:"))  { p += 5; sub = "disc"; }
    else if (has_prefix(p, "ms0:"))   { p += 4; sub = "ms";   }
    else if (has_prefix(p, "flash0:")){ p += 7; sub = "flash";}
    else if (has_prefix(p, "host0:")) { p += 6; sub = "host"; }

    while (*p == '/' || *p == '\\') p++;
    char rel[1024];
    size_t n = 0;
    for (; *p && n + 1 < sizeof rel; p++) rel[n++] = *p == '\\' ? '/' : *p;
    rel[n] = '\0';
#ifndef _WIN32
    if (!strcmp(sub, "ms")) {
        char base[1024];
        snprintf(base, sizeof base, "%s/ms", g_root);
        resolve_ci(base, rel, out, cap);
        return;
    }
#endif
    snprintf(out, cap, "%s/%s/%s", g_root, sub, rel);
}

static void hle_Open(void) {
    char guest[512], host[1024];
    uint32_t name = psp_arg(0);
    if (!name) {
        if (getenv("PSPRECOMP_TRACE_IO"))
            fprintf(stderr, "io: open (null): invalid argument\n");
        psp_ret(0x80010016u);  /* EINVAL; address zero may still be mapped */
        return;
    }
    psp_str(name, guest, sizeof guest);
    uint32_t flags = psp_arg(1);
    /* An empty filename maps to root/disc/. POSIX fopen may open that directory
     * successfully, handing the guest a file descriptor that cannot read data. */
    if (!guest[0]) {
        if (getenv("PSPRECOMP_TRACE_IO"))
            fprintf(stderr, "io: open (empty): not found\n");
        psp_ret(0x80010002u);  /* ENOENT */
        return;
    }
    map_path(guest, host, sizeof host);

    const char *mode = "rb";
    if (flags & PSP_O_TRUNC)                  mode = (flags & PSP_O_RDWR) == PSP_O_RDWR ? "w+b" : "wb";
    else if (flags & PSP_O_APPEND)            mode = "ab";
    else if ((flags & PSP_O_RDWR) == PSP_O_RDWR) mode = "r+b";
    else if (flags & PSP_O_WRONLY)            mode = (flags & PSP_O_CREAT) ? "wb" : "r+b";

    FILE *f = fopen(host, mode);
    if (!f && (flags & PSP_O_CREAT)) f = fopen(host, "w+b");
    /* PSPRECOMP_TRACE_IO=1 names every open and whether it worked. A game
     * that cannot find its assets usually does not crash; it waits. */
    if (getenv("PSPRECOMP_TRACE_IO"))
        fprintf(stderr, "io: open \"%s\" -> \"%s\" flags 0x%X: %s\n",
                guest, host, flags, f ? "ok" : "not found");
    if (!f) {
        /* A failed open is normal (a game probing for a save file) and is not
         * worth a warning, but the mapped path is worth knowing when a game
         * cannot find assets it expects. */
        psp_ret(0x80010002);          /* ENOENT */
        return;
    }

    for (int i = 0; i < MAX_FILES; i++) {
        if (g_file[i].used) continue;
        g_file[i].f = f;
        g_file[i].used = 1;
        psp_ret((uint32_t)(i + 3));   /* 0-2 are reserved for the std streams */
        return;
    }
    fclose(f);
    psp_ret(0x80010018);              /* too many open files */
}

/* SceIoStat is 88 guest bytes, independent of the host's struct stat layout.
 * Layout and type bits: PSPSDK src/user/pspiofilemgr_stat.h (BSD).
 * The file-backed mount has no disc-sector metadata: st_private stays zero.
 * Times use UTC and whole seconds; ctime is the host birth time on macOS and
 * the host ctime elsewhere (not a promise of portable creation-time support). */
static void stat_date(uint32_t at, time_t value) {
    struct tm date;
#ifdef _WIN32
    if (gmtime_s(&date, &value) != 0) return;
#else
    if (!gmtime_r(&value, &date)) return;
#endif
    psp_write16(at,      (uint16_t)(date.tm_year + 1900));
    psp_write16(at + 2,  (uint16_t)(date.tm_mon + 1));
    psp_write16(at + 4,  (uint16_t)date.tm_mday);
    psp_write16(at + 6,  (uint16_t)date.tm_hour);
    psp_write16(at + 8,  (uint16_t)date.tm_min);
    psp_write16(at + 10, (uint16_t)date.tm_sec);
}

static void hle_Getstat(void) {
    uint32_t name = psp_arg(0), out = psp_arg(1);
    char guest[512], host[1024];
    if (!name || !out || !psp_mem_ptr(out, 88)) {
        psp_ret(0x80010016u);  /* EINVAL; reject before any output write */
        return;
    }
    unsigned n;
    for (n = 0; n < sizeof guest; n++) {
        const char *p = (const char *)psp_mem_ptr(name + n, 1);
        if (!p) { psp_ret(0x80010016u); return; }
        guest[n] = *p;
        if (!guest[n]) break;
    }
    if (!n || n == sizeof guest) { psp_ret(0x80010016u); return; }
    map_path(guest, host, sizeof host);
#ifdef _WIN32
    struct _stat64 st;
    int rc = _stat64(host, &st);
#else
    struct stat st;
    int rc = stat(host, &st);
#endif
    if (rc != 0) {
        uint32_t error = 0x80010005u;  /* EIO for other host failures */
        if (errno == ENOENT || errno == ENOTDIR) error = 0x80010002u;
        else if (errno == EACCES) error = 0x8001000Du;
        psp_ret(error);
        return;
    }
#ifdef _WIN32
    int directory = (st.st_mode & _S_IFMT) == _S_IFDIR;
    int regular = (st.st_mode & _S_IFMT) == _S_IFREG;
#else
    int directory = S_ISDIR(st.st_mode);
    int regular = S_ISREG(st.st_mode);
#endif
    if (!directory && !regular) { psp_ret(0x80010016u); return; }
    for (unsigned i = 0; i < 88; i++) psp_write8(out + i, 0);
    psp_write32(out, (directory ? 0x1000u : 0x2000u) | (st.st_mode & 0777u));
    psp_write32(out + 4, directory ? 0x10u : 0x20u);
    uint64_t size = (uint64_t)st.st_size;
    psp_write32(out + 8, (uint32_t)size);
    psp_write32(out + 12, (uint32_t)(size >> 32));
#ifdef __APPLE__
    stat_date(out + 16, st.st_birthtime);
#else
    stat_date(out + 16, st.st_ctime);
#endif
    stat_date(out + 32, st.st_atime);
    stat_date(out + 48, st.st_mtime);
    psp_ret(0);
}

static io_file *fd_arg(void) {
    int32_t fd = (int32_t)psp_arg(0) - 3;
    if (fd < 0 || fd >= MAX_FILES || !g_file[fd].used) return NULL;
    return &g_file[fd];
}

static void hle_Close(void) {
    io_file *h = fd_arg();
    if (!h) { psp_ret(0x80020323); return; }
    fclose(h->f);
    h->f = NULL;
    h->used = 0;
    psp_ret(0);
}

static void hle_Read(void) {
    io_file *h = fd_arg();
    uint32_t dst = psp_arg(1), size = psp_arg(2);
    if (!h) { psp_ret(0x80020323); return; }
    if (!size) { psp_ret(0); return; }

    /* Read through a host buffer and then place it, so a read that straddles
     * the end of a guest region is rejected by the memory layer rather than
     * writing past it. */
    uint8_t *tmp = (uint8_t *)malloc(size);
    if (!tmp) { psp_ret(0x80020190); return; }

    size_t got = fread(tmp, 1, size, h->f);
    if (got && psp_mem_write_block(dst, tmp, (uint32_t)got) != 0) {
        /* Fall back to byte-at-a-time so a partially mapped destination still
         * gets what fits, and the bad-access counter records the rest. */
        for (size_t i = 0; i < got; i++) psp_write8(dst + (uint32_t)i, tmp[i]);
    }
    free(tmp);
    g_bytes_read += got;
    psp_ret((uint32_t)got);
}

static void hle_Write(void) {
    io_file *h = fd_arg();
    uint32_t src = psp_arg(1), size = psp_arg(2);

    /* fd 1 and 2 are stdout/stderr: a game writing there is talking to us. */
    int32_t fd = (int32_t)psp_arg(0);
    if (fd == 1 || fd == 2) {
        for (uint32_t i = 0; i < size; i++) fputc(psp_read8(src + i), stderr);
        psp_ret(size);
        return;
    }
    if (!h) { psp_ret(0x80020323); return; }

    uint8_t *tmp = (uint8_t *)malloc(size ? size : 1);
    if (!tmp) { psp_ret(0x80020190); return; }
    for (uint32_t i = 0; i < size; i++) tmp[i] = psp_read8(src + i);
    size_t put = fwrite(tmp, 1, size, h->f);
    free(tmp);
    psp_ret((uint32_t)put);
}

/* sceIoLseek takes a 64-bit offset and returns one. Under o32 a 64-bit
 * argument is register-aligned, so it lands in $a2:$a3 rather than $a1:$a2 --
 * and the result comes back in $v0:$v1. Getting either wrong makes every seek
 * land somewhere plausible but wrong. */
static void hle_Lseek(void) {
    io_file *h = fd_arg();
    uint64_t off = (uint64_t)psp_arg(2) | ((uint64_t)psp_arg(3) << 32);
    uint32_t whence = psp_arg(4);
    if (!h) { psp_ret(0x80020323); return; }

    int w = (whence == 1) ? SEEK_CUR : (whence == 2) ? SEEK_END : SEEK_SET;
    if (fseek(h->f, (long)(int64_t)off, w) != 0) { psp_ret(0xFFFFFFFFu); return; }

    long pos = ftell(h->f);
    psp_cpu.r[PSP_REG_V0] = (uint32_t)pos;
    psp_cpu.r[PSP_REG_V1] = 0;
}

static void hle_Rename(void) {
    char a[512], b[512], ha[1024], hb[1024];
    psp_str(psp_arg(0), a, sizeof a);
    psp_str(psp_arg(1), b, sizeof b);
    map_path(a, ha, sizeof ha);
    map_path(b, hb, sizeof hb);
    psp_ret(rename(ha, hb) == 0 ? 0 : 0x80010002);
}

/* ---- directories --------------------------------------------------------- */

static void hle_Dopen(void) {
    char guest[512], host[1024];
    psp_str(psp_arg(0), guest, sizeof guest);
    map_path(guest, host, sizeof host);

    for (int i = 0; i < MAX_DIRS; i++) {
        if (g_dir[i].used) continue;
#ifdef _WIN32
        char pattern[1088];
        snprintf(pattern, sizeof pattern, "%s/*", host);
        g_dir[i].handle = _findfirst(pattern, &g_dir[i].data);
        if (g_dir[i].handle == -1) { psp_ret(0x80010002); return; }
        g_dir[i].first = 1;
        g_dir[i].done = 0;
#else
        g_dir[i].dir = opendir(host);
        if (!g_dir[i].dir) { psp_ret(0x80010002); return; }
#endif
        g_dir[i].used = 1;
        psp_ret((uint32_t)(i + 1));
        return;
    }
    psp_ret(0x80010018);
}

/* Fill a SceIoDirent. Only the name is populated: games use Dread to enumerate
 * save slots and asset directories by name, and a wrong stat block would be
 * worse than an empty one. */
static void hle_Dread(void) {
    int32_t id = (int32_t)psp_arg(0) - 1;
    uint32_t dirent = psp_arg(1);
    if (id < 0 || id >= MAX_DIRS || !g_dir[id].used) { psp_ret(0x80020323); return; }

    const char *name = NULL;
#ifdef _WIN32
    if (g_dir[id].done) { psp_ret(0); return; }
    if (g_dir[id].first) {
        g_dir[id].first = 0;
        name = g_dir[id].data.name;
    } else if (_findnext(g_dir[id].handle, &g_dir[id].data) == 0) {
        name = g_dir[id].data.name;
    } else {
        g_dir[id].done = 1;
        psp_ret(0);
        return;
    }
#else
    struct dirent *de = readdir(g_dir[id].dir);
    if (!de) { psp_ret(0); return; }
    name = de->d_name;
#endif

    /* SceIoDirent: a 52-byte SceIoStat, then char d_name[256]. */
    for (int i = 0; i < 52; i++) psp_write8(dirent + (uint32_t)i, 0);
    uint32_t at = dirent + 52;
    for (uint32_t i = 0; i < 255 && name[i]; i++) psp_write8(at + i, (uint8_t)name[i]);
    psp_write8(at + (uint32_t)strlen(name), 0);

    psp_ret(1);                       /* more entries may follow */
}

static void hle_Dclose(void) {
    int32_t id = (int32_t)psp_arg(0) - 1;
    if (id < 0 || id >= MAX_DIRS || !g_dir[id].used) { psp_ret(0x80020323); return; }
#ifdef _WIN32
    if (g_dir[id].handle != -1) _findclose(g_dir[id].handle);
#else
    if (g_dir[id].dir) closedir(g_dir[id].dir);
#endif
    g_dir[id].used = 0;
    psp_ret(0);
}

void psp_io_register(void) {
    psp_hle_register(0xACE946E8, "IoFileMgrForUser", "sceIoGetstat", hle_Getstat);
    psp_hle_register(0x109F50BC, "IoFileMgrForUser", "sceIoOpen",   hle_Open);
    psp_hle_register(0x810C4BC3, "IoFileMgrForUser", "sceIoClose",  hle_Close);
    psp_hle_register(0x6A638D83, "IoFileMgrForUser", "sceIoRead",   hle_Read);
    psp_hle_register(0x42EC03AC, "IoFileMgrForUser", "sceIoWrite",  hle_Write);
    psp_hle_register(0x27EB27B8, "IoFileMgrForUser", "sceIoLseek",  hle_Lseek);
    psp_hle_register(0x779103A0, "IoFileMgrForUser", "sceIoRename", hle_Rename);
    psp_hle_register(0xB29DDF9C, "IoFileMgrForUser", "sceIoDopen",  hle_Dopen);
    psp_hle_register(0xE3EB004C, "IoFileMgrForUser", "sceIoDread",  hle_Dread);
    psp_hle_register(0xEB092469, "IoFileMgrForUser", "sceIoDclose", hle_Dclose);
}
