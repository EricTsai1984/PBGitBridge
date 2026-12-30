/*
 * pbgit_import.c - Batch import ws_objects/*.sr* back into PB9 PBL libraries
 * using the official PowerBuilder 9 ORCA API (pborc90.dll).
 *
 * Usage:
 *   pbgit_import.exe <project_dir> <ws_objects_dir> [options]
 *
 * Options:
 *   --limit N          import at most N objects (for crash-safe batching)
 *   --skip N           start at object N
 *   --out <dir>        write/import PBL copies in <dir> instead of project_dir
 *   --dry              parse and list only, do not import
 *   --app <pbl> <name> override application library / name
 *   --state <file>     incremental sync state file (append-style, crash safe)
 *   --only <file>      import only base object names listed in <file>
 *   --exclude <file>   skip base object names listed in <file>
 *
 * With --state, unchanged .sr* files are skipped automatically; only entries
 * whose size or mtime changed since their last successful import are compiled.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

typedef void *HPBORCA;
typedef void (WINAPI *ERRPROC)(void *pErr, void *pUser);

typedef HPBORCA (WINAPI *FN_SESSIONOPEN)(void);
typedef void    (WINAPI *FN_SESSIONCLOSE)(HPBORCA);
typedef void    (WINAPI *FN_SESSIONGETERROR)(HPBORCA, char *, int);
typedef int     (WINAPI *FN_SETLIBLIST)(HPBORCA, char **, int);
typedef int     (WINAPI *FN_SETCURRENTAPPL)(HPBORCA, char *, char *);
typedef int     (WINAPI *FN_COMPILEIMPORT)(HPBORCA, char *, char *, int, char *, char *, long, ERRPROC, void *);
typedef int     (WINAPI *FN_ENTRYLIST)(HPBORCA, char *, void *, void *);

static FN_ENTRYLIST pEntryList;

typedef struct {
    int          iLevel;
    char        *lpszMessageNumber;
    char        *lpszMessageText;
    unsigned int iColumnNumber;
    unsigned int iLineNumber;
} COMPERR;

static FN_SESSIONOPEN     pSessionOpen;
static FN_SESSIONCLOSE    pSessionClose;
static FN_SESSIONGETERROR pSessionGetError;
static FN_SETLIBLIST      pSetLibList;
static FN_SETCURRENTAPPL  pSetCurrentAppl;
static FN_COMPILEIMPORT   pCompileImport;

static int g_errs = 0;

static void WINAPI on_comp_err(void *pErr, void *pUser)
{
    COMPERR *e = (COMPERR *)pErr;
    (void)pUser;
    g_errs++;
    if (g_errs <= 40) {
        fprintf(stderr, "    [COMP ERR] lvl=%d msg=%s:%s line=%u col=%u\n",
                e->iLevel,
                e->lpszMessageNumber ? e->lpszMessageNumber : "?",
                e->lpszMessageText ? e->lpszMessageText : "?",
                e->iLineNumber, e->iColumnNumber);
    }
}

static void norm_slashes(char *s)
{
    for (; *s; s++) if (*s == '/') *s = '\\';
}

/* PBORCA_TYPE from export extension */
static int type_from_ext(const char *fname)
{
    const char *dot = strrchr(fname, '.');
    char ext[8];
    int i = 0;
    if (!dot) return -1;
    dot++;
    while (*dot && i < 7) { ext[i++] = (char)tolower((unsigned char)*dot); dot++; }
    ext[i] = '\0';
    /* PBORCA_APPLICATION=0, DATAWINDOW=1, FUNCTION=2, MENU=3, QUERY=4,
       STRUCTURE=5, USEROBJECT=6, WINDOW=7, PIPELINE=8, PROJECT=9,
       PROXYOBJECT=10, BINARY=11 */
    if (strcmp(ext, "sra") == 0) return 0;
    if (strcmp(ext, "srd") == 0) return 1;
    if (strcmp(ext, "srf") == 0) return 2;
    if (strcmp(ext, "srm") == 0) return 3;
    if (strcmp(ext, "srq") == 0) return 4;
    if (strcmp(ext, "srs") == 0) return 5;
    if (strcmp(ext, "sru") == 0) return 6;
    if (strcmp(ext, "srw") == 0) return 7;
    if (strcmp(ext, "srp") == 0) return 8;
    if (strcmp(ext, "srj") == 0) return 9;
    if (strcmp(ext, "srx") == 0) return 10;
    return -1;
}

typedef struct {
    char src_file[512];   /* e.g. d_bill.srd */
    char lib_file[512];   /* e.g. demoapp.pbl */
} ENTRY;

static ENTRY *g_entries = NULL;
static int g_count = 0, g_cap = 0;

static void add_entry(const char *src, const char *lib)
{
    if (g_count >= g_cap) {
        g_cap = g_cap ? g_cap * 2 : 4096;
        g_entries = (ENTRY *)realloc(g_entries, (size_t)g_cap * sizeof(ENTRY));
        if (!g_entries) { fprintf(stderr, "out of memory\n"); exit(2); }
    }
    strncpy(g_entries[g_count].src_file, src, sizeof(g_entries[g_count].src_file) - 1);
    g_entries[g_count].src_file[sizeof(g_entries[g_count].src_file) - 1] = '\0';
    strncpy(g_entries[g_count].lib_file, lib, sizeof(g_entries[g_count].lib_file) - 1);
    g_entries[g_count].lib_file[sizeof(g_entries[g_count].lib_file) - 1] = '\0';
    g_count++;
}

/* parse "name" "lib"; lines inside @begin Objects */
static void parse_pbg(const char *path)
{
    FILE *f = fopen(path, "rb");
    char line[2048];
    int in_objects = 0;
    if (!f) { fprintf(stderr, "cannot open PBG: %s\n", path); return; }
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (_strnicmp(p, "@begin", 6) == 0) {
            char *q = p + 6;
            while (*q == ' ' || *q == '\t') q++;
            in_objects = (_strnicmp(q, "Objects", 7) == 0);
            continue;
        }
        if (_strnicmp(p, "@end", 4) == 0) { in_objects = 0; continue; }
        if (!in_objects || *p != '"') continue;
        {
            char src[512], lib[512];
            char *e1, *e2, *e3;
            e1 = strchr(p + 1, '"');
            if (!e1) continue;
            *e1 = '\0';
            strncpy(src, p + 1, sizeof(src) - 1); src[sizeof(src) - 1] = '\0';
            e2 = e1 + 1;
            while (*e2 == ' ' || *e2 == '\t') e2++;
            if (*e2 != '"') continue;
            e3 = strchr(e2 + 1, '"');
            if (!e3) continue;
            *e3 = '\0';
            strncpy(lib, e2 + 1, sizeof(lib) - 1); lib[sizeof(lib) - 1] = '\0';
            if (type_from_ext(src) >= 0) add_entry(src, lib);
        }
    }
    fclose(f);
}

/* ---------- incremental sync state ---------- */
typedef struct {
    char key[1024];
    unsigned __int64 size;
    unsigned __int64 mtime;
} STATE;

static STATE *g_state = NULL;
static int g_state_n = 0, g_state_cap = 0;

static void state_set(const char *key, unsigned __int64 size, unsigned __int64 mtime)
{
    int i;
    for (i = g_state_n - 1; i >= 0; i--) {
        if (strcmp(g_state[i].key, key) == 0) {
            g_state[i].size = size;
            g_state[i].mtime = mtime;
            return;
        }
    }
    if (g_state_n >= g_state_cap) {
        g_state_cap = g_state_cap ? g_state_cap * 2 : 4096;
        g_state = (STATE *)realloc(g_state, (size_t)g_state_cap * sizeof(STATE));
        if (!g_state) { fprintf(stderr, "out of memory\n"); exit(2); }
    }
    strncpy(g_state[g_state_n].key, key, sizeof(g_state[g_state_n].key) - 1);
    g_state[g_state_n].key[sizeof(g_state[g_state_n].key) - 1] = '\0';
    g_state[g_state_n].size = size;
    g_state[g_state_n].mtime = mtime;
    g_state_n++;
}

static int state_get(const char *key, unsigned __int64 size, unsigned __int64 mtime)
{
    int i;
    for (i = g_state_n - 1; i >= 0; i--) {
        if (strcmp(g_state[i].key, key) == 0)
            return (g_state[i].size == size && g_state[i].mtime == mtime);
    }
    return 0;
}

/* append-style log: last line for a key wins, so a crash cannot corrupt state */
static void state_load(const char *path)
{
    FILE *f = fopen(path, "rb");
    char line[2048];
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        char *t1 = strchr(line, '\t');
        char *t2;
        unsigned __int64 sz, mt;
        char keybuf[1024];
        if (!t1) continue;
        *t1 = '\0';
        t2 = strchr(t1 + 1, '\t');
        if (!t2) continue;
        *t2 = '\0';
        sz = strtoull(t1 + 1, NULL, 10);
        mt = strtoull(t2 + 1, NULL, 10);
        strncpy(keybuf, line, sizeof(keybuf) - 1); keybuf[sizeof(keybuf) - 1] = '\0';
        state_set(keybuf, sz, mt);
    }
    fclose(f);
}

static void state_append(const char *path, const char *key,
                         unsigned __int64 size, unsigned __int64 mtime)
{
    FILE *f = fopen(path, "ab");
    if (!f) return;
    fprintf(f, "%s\t%llu\t%llu\n", key,
            (unsigned long long)size, (unsigned long long)mtime);
    fclose(f);
}

static int file_stamp(const char *path, unsigned __int64 *size, unsigned __int64 *mtime)
{
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(path, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    FindClose(h);
    *size = ((unsigned __int64)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
    *mtime = ((unsigned __int64)fd.ftLastWriteTime.dwHighDateTime << 32) |
             fd.ftLastWriteTime.dwLowDateTime;
    return 1;
}

/* ---------- name list (--only / --exclude) ---------- */
typedef struct {
    char **names;
    int n, cap;
} NAMELIST;

static void namelist_load(NAMELIST *l, const char *path)
{
    FILE *f;
    char line[1024];
    memset(l, 0, sizeof(*l));
    if (!path) return;
    f = fopen(path, "rb");
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        size_t len;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        len = strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == '\n')) p[--len] = '\0';
        if (!len) continue;
        if (l->n >= l->cap) {
            l->cap = l->cap ? l->cap * 2 : 256;
            l->names = (char **)realloc(l->names, (size_t)l->cap * sizeof(char *));
            if (!l->names) exit(2);
        }
        l->names[l->n++] = _strdup(p);
    }
    fclose(f);
}

static int namelist_has(const NAMELIST *l, const char *base)
{
    int i;
    for (i = 0; i < l->n; i++)
        if (_stricmp(l->names[i], base) == 0) return 1;
    return 0;
}

/* base name without extension */
static void base_name(const char *src, char *out, int outsz)
{
    const char *dot = strrchr(src, '.');
    size_t len = dot ? (size_t)(dot - src) : strlen(src);
    if (len >= (size_t)outsz) len = (size_t)outsz - 1;
    memcpy(out, src, len);
    out[len] = '\0';
}

static int load_orca(void)
{
    /* Default is the PB9 ORCA; PB12.6 repositories must override it via the
     * PBGITBRIDGE_ORCA environment variable (or --orca) because a PB9 ORCA
     * cannot open PB12.6-format PBLs ("failed to open" on SetLibraryList). */
    const char *orca = getenv("PBGITBRIDGE_ORCA");
    HMODULE h;
    if (!orca || !*orca) orca = "E:\\Sybase\\Shared\\PowerBuilder\\pborc90.dll";
    h = LoadLibraryA(orca);
    if (!h) { fprintf(stderr, "LoadLibrary %s failed %lu\n", orca, GetLastError()); return 0; }
    pSessionOpen    = (FN_SESSIONOPEN)GetProcAddress(h, "PBORCA_SessionOpen");
    pSessionClose   = (FN_SESSIONCLOSE)GetProcAddress(h, "PBORCA_SessionClose");
    pSessionGetError= (FN_SESSIONGETERROR)GetProcAddress(h, "PBORCA_SessionGetError");
    pSetLibList     = (FN_SETLIBLIST)GetProcAddress(h, "PBORCA_SessionSetLibraryList");
    pSetCurrentAppl = (FN_SETCURRENTAPPL)GetProcAddress(h, "PBORCA_SessionSetCurrentAppl");
    pCompileImport  = (FN_COMPILEIMPORT)GetProcAddress(h, "PBORCA_CompileEntryImport");
    pEntryList      = (FN_ENTRYLIST)GetProcAddress(h, "PBORCA_EntryList");
    if (!pSessionOpen || !pSessionClose || !pSetLibList || !pCompileImport) {
        fprintf(stderr, "missing ORCA export\n"); return 0;
    }
    return 1;
}

int main(int argc, char **argv)
{
    const char *proj = NULL, *wsdir = NULL, *outdir = NULL;
    const char *state_path = NULL, *only_path = NULL;
    const char *applib = "DemoApp.pbl", *appname = "demoapp";
    int limit = -1, skip = 0, dry = 0, check = 0;
    const char *check_one = NULL;
    int i, nlibs = 0, ok = 0, fail = 0, skipped = 0, unchanged = 0;
    char **libs = NULL;
    char path[1024], libpath[1024], srcpath[1024], key[1200];
    HPBORCA h;
    WIN32_FIND_DATAA fd;
    HANDLE find;
    char errbuf[256];
    NAMELIST only, exclude;

    memset(&only, 0, sizeof(only));
    memset(&exclude, 0, sizeof(exclude));
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--limit") == 0 && i + 1 < argc) limit = atoi(argv[++i]);
        else if (strcmp(argv[i], "--skip") == 0 && i + 1 < argc) skip = atoi(argv[++i]);
        else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) outdir = argv[++i];
        else if (strcmp(argv[i], "--state") == 0 && i + 1 < argc) state_path = argv[++i];
        else if (strcmp(argv[i], "--only") == 0 && i + 1 < argc) only_path = argv[++i];
        else if (strcmp(argv[i], "--exclude") == 0 && i + 1 < argc) {
            NAMELIST extra;
            int j;
            namelist_load(&extra, argv[++i]);
            for (j = 0; j < extra.n; j++) {
                if (exclude.n >= exclude.cap) {
                    exclude.cap = exclude.cap ? exclude.cap * 2 : 256;
                    exclude.names = (char **)realloc(exclude.names, (size_t)exclude.cap * sizeof(char *));
                    if (!exclude.names) exit(2);
                }
                exclude.names[exclude.n++] = extra.names[j];
            }
            free(extra.names);
        }
        else if (strcmp(argv[i], "--dry") == 0) dry = 1;
        else if (strcmp(argv[i], "--check") == 0) check = 1;
        else if (strcmp(argv[i], "--check-one") == 0 && i + 1 < argc) { check = 1; check_one = argv[++i]; }
        else if (strcmp(argv[i], "--app") == 0 && i + 2 < argc) {
            applib = argv[++i]; appname = argv[++i];
        }
        else if (!proj) proj = argv[i];
        else if (!wsdir) wsdir = argv[i];
    }
    if (!proj || !wsdir) {
        fprintf(stderr, "usage: pbgit_import.exe <project_dir> <ws_objects_dir> [--limit N] [--skip N] [--out dir] [--state file] [--only file] [--exclude file] [--dry]\n");
        return 1;
    }
    if (!outdir) outdir = proj;
    /* Git Bash / MSYS may convert backslashes in argv to forward slashes;
     * ORCA requires identical path strings in SetLibraryList and CompileEntryImport. */
    {
        static char p_buf[1024], w_buf[1024], o_buf[1024], a_buf[1024];
        strncpy(p_buf, proj, sizeof(p_buf) - 1); p_buf[sizeof(p_buf) - 1] = 0; norm_slashes(p_buf); proj = p_buf;
        strncpy(w_buf, wsdir, sizeof(w_buf) - 1); w_buf[sizeof(w_buf) - 1] = 0; norm_slashes(w_buf); wsdir = w_buf;
        strncpy(o_buf, outdir, sizeof(o_buf) - 1); o_buf[sizeof(o_buf) - 1] = 0; norm_slashes(o_buf); outdir = o_buf;
        strncpy(a_buf, applib, sizeof(a_buf) - 1); a_buf[sizeof(a_buf) - 1] = 0; norm_slashes(a_buf); applib = a_buf;
    }

    namelist_load(&only, only_path);
    if (state_path) state_load(state_path);

    /* parse all ws_objects/*.pbg */
    snprintf(path, sizeof(path), "%s\\*.pbg", wsdir);
    find = FindFirstFileA(path, &fd);
    if (find == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "no PBG files in %s\n", wsdir);
        return 1;
    }
    do {
        snprintf(path, sizeof(path), "%s\\%s", wsdir, fd.cFileName);
        parse_pbg(path);
    } while (FindNextFileA(find, &fd));
    FindClose(find);
    printf("parsed %d objects from PBG files\n", g_count);

    /* compact entries by --only / --exclude / --state before chunking */
    {
        int out = 0, i2;
        char base[512];
        for (i2 = 0; i2 < g_count; i2++) {
            unsigned __int64 sz = 0, mt = 0;
            base_name(g_entries[i2].src_file, base, sizeof(base));
            if (only.n && !namelist_has(&only, base)) continue;
            if (exclude.n && namelist_has(&exclude, base)) continue;
            if (state_path) {
                snprintf(key, sizeof(key), "%s|%s", g_entries[i2].src_file, g_entries[i2].lib_file);
                snprintf(srcpath, sizeof(srcpath), "%s\\%s", wsdir, g_entries[i2].src_file);
                if (!file_stamp(srcpath, &sz, &mt) || state_get(key, sz, mt)) {
                    unchanged++;
                    continue;
                }
            }
            if (out != i2) g_entries[out] = g_entries[i2];
            out++;
        }
        printf("selected %d objects (%d unchanged skipped)\n", out, unchanged);
        g_count = out;
    }

    /* collect unique target PBL names from selected entries */
    libs = (char **)calloc((size_t)g_count + 1, sizeof(char *));
    for (i = 0; i < g_count; i++) {
        int j, found = 0;
        for (j = 0; j < nlibs; j++) {
            if (_stricmp(libs[j], g_entries[i].lib_file) == 0) { found = 1; break; }
        }
        if (!found) {
            libs[nlibs] = (char *)malloc(strlen(g_entries[i].lib_file) + 1);
            strcpy(libs[nlibs], g_entries[i].lib_file);
            nlibs++;
        }
    }
    /* Always include the application library in the ORCA library list;
     * PBORCA_SessionSetCurrentAppl requires applib to be present in that list,
     * even when no selected object belongs to it. */
    {
        int found = 0;
        for (i = 0; i < nlibs; i++)
            if (_stricmp(libs[i], applib) == 0) { found = 1; break; }
        if (!found) {
            libs[nlibs] = (char *)malloc(strlen(applib) + 1);
            strcpy(libs[nlibs], applib);
            nlibs++;
        }
    }
    printf("unique target PBLs: %d\n", nlibs);

    if (dry) {
        for (i = 0; i < (limit > 0 ? limit : g_count) && i < g_count; i++)
            printf("  %-40s -> %s\\%s\n", g_entries[i].src_file, outdir, g_entries[i].lib_file);
        return 0;
    }

    if (!load_orca()) return 2;
    h = pSessionOpen();
    if (!h) {
        fprintf(stderr, "PBORCA_SessionOpen failed (is PB9 installed?)\n");
        return 2;
    }

    if (check) {
        /* per-library health probe: SetLibraryList with only this lib,
         * then enumerate its entries. Reports OK/BAD for each *.pbl.
         * With --check-one <name>, probe just that library (a badly
         * corrupt library can crash ORCA outright, so the driver script
         * runs one process per library and treats a crash as BAD). */
        char pat[1024], libfull[1024];
        WIN32_FIND_DATAA fe;
        HANDLE fh;
        int nbad = 0, nok = 0;
        if (check_one) {
            snprintf(libfull, sizeof(libfull), "%s\\%s", outdir, check_one);
            printf("probing %s\n", libfull);
            {
                char *list1[1];
                int rc;
                list1[0] = libfull;
                rc = pSetLibList(h, list1, 1);
                if (rc != 0) {
                    pSessionGetError(h, errbuf, sizeof(errbuf));
                    printf("BAD   %-28s SetLibList rc=%d err=%s\n", check_one, rc, errbuf);
                    pSessionClose(h);
                    return 1;
                }
                printf("OK    %s\n", check_one);
                pSessionClose(h);
                return 0;
            }
        }
        snprintf(pat, sizeof(pat), "%s\\*.pbl", outdir);
        fh = FindFirstFileA(pat, &fe);
        if (fh == INVALID_HANDLE_VALUE) { fprintf(stderr, "no pbl in %s\n", outdir); return 1; }
        do {
            char *list1[1];
            int rc;
            snprintf(libfull, sizeof(libfull), "%s\\%s", outdir, fe.cFileName);
            list1[0] = libfull;
            rc = pSetLibList(h, list1, 1);
            if (rc != 0) {
                pSessionGetError(h, errbuf, sizeof(errbuf));
                printf("BAD   %-28s SetLibList rc=%d err=%s\n", fe.cFileName, rc, errbuf);
                nbad++; continue;
            }
            printf("OK    %-28s\n", fe.cFileName);
            nok++;
        } while (FindNextFileA(fh, &fe));
        FindClose(fh);
        printf("\nsummary: ok=%d bad=%d\n", nok, nbad);
        pSessionClose(h);
        return nbad ? 10 : 0;
    }
    {
        char **plibs = (char **)malloc((size_t)nlibs * sizeof(char *));
        int nvalid = 0;
        for (i = 0; i < nlibs; i++) {
            snprintf(libpath, sizeof(libpath), "%s\\%s", outdir, libs[i]);
            if (GetFileAttributesA(libpath) == INVALID_FILE_ATTRIBUTES) {
                fprintf(stderr, "  [WARN] PBL missing, skip: %s\n", libpath);
                continue;
            }
            plibs[nvalid++] = _strdup(libpath);
        }
        i = pSetLibList(h, plibs, nvalid);
        if (i != 0) {
            pSessionGetError(h, errbuf, sizeof(errbuf));
            fprintf(stderr, "PBORCA_SessionSetLibraryList failed %d: %s\n", i, errbuf);
            return 3;
        }
        for (i = 0; i < nvalid; i++) free(plibs[i]);
        free(plibs);
    }
    {
        char applibpath[1024];
        snprintf(applibpath, sizeof(applibpath), "%s\\%s", outdir, applib);
        if (GetFileAttributesA(applibpath) != INVALID_FILE_ATTRIBUTES) {
            i = pSetCurrentAppl(h, applibpath, (char *)appname);
            if (i != 0) {
                pSessionGetError(h, errbuf, sizeof(errbuf));
                fprintf(stderr, "PBORCA_SessionSetCurrentAppl failed %d: %s\n", i, errbuf);
                pSessionClose(h);
                return 3;
            }
        }
    }

    for (i = skip; i < g_count; i++) {
        int typ, rc;
        char *data;
        long sz;
        FILE *f;
        char entryname[512], comments[256] = "";
        unsigned __int64 fsize = 0, fmtime = 0;

        if (limit > 0 && ok + fail + skipped >= limit) break;

        typ = type_from_ext(g_entries[i].src_file);
        snprintf(srcpath, sizeof(srcpath), "%s\\%s", wsdir, g_entries[i].src_file);
        f = fopen(srcpath, "rb");
        if (!f) { fprintf(stderr, "  [WARN] missing source %s\n", srcpath); skipped++; continue; }
        fseek(f, 0, SEEK_END);
        sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        data = (char *)malloc((size_t)sz + 1);
        if (!data) { fclose(f); skipped++; continue; }
        if (fread(data, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); free(data); skipped++; continue; }
        data[sz] = '\0';
        fclose(f);

        /* entry name = file name without extension */
        strncpy(entryname, g_entries[i].src_file, sizeof(entryname) - 1);
        entryname[sizeof(entryname) - 1] = '\0';
        {
            char *dot = strrchr(entryname, '.');
            if (dot) *dot = '\0';
        }
        /* extract $PBExportComments$ line if present */
        {
            char *c = strstr(data, "$PBExportComments$");
            if (c) {
                char *e = c + 18;
                char *nl = strchr(e, '\r');
                if (!nl) nl = strchr(e, '\n');
                if (nl) {
                    size_t clen = (size_t)(nl - e);
                    if (clen >= sizeof(comments)) clen = sizeof(comments) - 1;
                    memcpy(comments, e, clen);
                    comments[clen] = '\0';
                }
            }
        }
        /* strip $PBExportHeader$ and $PBExportComments$ lines from syntax */
        {
            char *out = data, *in = data;
            while (*in) {
                char *nl = strchr(in, '\n');
                size_t llen = nl ? (size_t)(nl - in + 1) : strlen(in);
                if (!(_strnicmp(in, "$PBExportHeader$", 16) == 0 ||
                      _strnicmp(in, "$PBExportComments$", 18) == 0)) {
                    if (out != in) memmove(out, in, llen);
                    out += llen;
                }
                if (!nl) break;
                in = nl + 1;
            }
            *out = '\0';
            sz = (long)(out - data);
        }
        snprintf(libpath, sizeof(libpath), "%s\\%s", outdir, g_entries[i].lib_file);
        if (GetFileAttributesA(libpath) == INVALID_FILE_ATTRIBUTES) { skipped++; free(data); continue; }
        file_stamp(srcpath, &fsize, &fmtime);
        g_errs = 0;
        rc = pCompileImport(h, libpath, entryname, typ,
                            comments[0] ? comments : NULL,
                            data, sz, on_comp_err, NULL);
        if (rc == 0) {
            ok++;
            if (state_path) {
                snprintf(key, sizeof(key), "%s|%s", g_entries[i].src_file, g_entries[i].lib_file);
                state_set(key, fsize, fmtime);
                state_append(state_path, key, fsize, fmtime);
            }
            if (ok <= 10 || ok % 200 == 0) printf("  [%d/%d] OK %s -> %s\n", ok + fail + skipped, g_count, entryname, g_entries[i].lib_file);
        } else {
            fail++;
            pSessionGetError(h, errbuf, sizeof(errbuf));
            fprintf(stderr, "  [FAIL %d] %s -> %s rc=%d err=%s\n", fail, entryname, libpath, rc, errbuf);
        }
        free(data);
    }

    pSessionClose(h);
    printf("DONE: ok=%d fail=%d skipped=%d unchanged=%d\n", ok, fail, skipped, unchanged);
    return fail ? 4 : 0;
}
