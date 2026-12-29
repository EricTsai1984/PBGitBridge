/* Headless regression harness for two PB12.6 multi-target fixes:
 *  1) SccHistory canonical path with Chinese directories (no double UTF-8 conversion)
 *  2) SccQueryInfoEx per-object version callback (blob hash, not global HEAD)
 * Usage:
 *   PBGITBRIDGE_HIST_NOUI=1 test_hist_version.exe <dll> <local_root_ansi> <obj1> [obj2 ...]
 * The caller passes paths in the system ANSI code page (GBK), exactly like PB. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef long SCCRTN;
typedef long *LPLONG;
typedef SCCRTN (__cdecl *PFN_INIT)(void **, HWND, LPCSTR, LPSTR, LPLONG, LPSTR, LPLONG, LPLONG);
typedef SCCRTN (__cdecl *PFN_UNINIT)(void *);
typedef SCCRTN (__cdecl *PFN_OPEN)(void *, HWND, LPSTR, LPSTR, LPCSTR, LPSTR, LPCSTR, void *, LONG);
typedef SCCRTN (__cdecl *PFN_CLOSE)(void *);
typedef SCCRTN (__cdecl *PFN_QUERYEX)(void *, LONG, LPCSTR *, LPLONG,
                                      int (__cdecl *)(void *, void *), void *);
typedef SCCRTN (__cdecl *PFN_HISTORY)(void *, HWND, LONG, LPCSTR *, LONG, void *);

typedef struct {
    unsigned long cb, dw1, status;
    char *object;
    char *version;
    unsigned long dw2, dw3, dw4, dw5;
} IEXP;

static int g_idx = 0;
static int g_bad_fields = 0;
static char g_vers[16][64];

static int __cdecl ex_cb(void *parm, void *pparm)
{
    IEXP *p = (IEXP *)pparm;
    (void)parm;
    if (!p) { g_bad_fields++; g_idx++; return 0; }
    if (p->cb != sizeof(IEXP) || p->status != 1 ||
        p->dw1 || p->dw2 || p->dw3 || p->dw4 || p->dw5 || !p->object) {
        printf("  BAD INFOEXCALLBACKPARM cb=%lu status=%lu dw=(%lu,%lu,%lu,%lu,%lu) object=%p\n",
               p->cb, p->status, p->dw1, p->dw2, p->dw3, p->dw4, p->dw5,
               (void *)p->object);
        g_bad_fields++;
    }
    if (p->version) {
        strncpy(g_vers[g_idx], p->version, sizeof(g_vers[0]) - 1);
        g_vers[g_idx][sizeof(g_vers[0]) - 1] = '\0';
    }
    g_idx++;
    return 0;
}

int main(int argc, char **argv)
{
    HMODULE h;
    void *ctx = NULL;
    char name[64], aux[512], proj[512], user[64];
    LONG caps = 0, c1 = 0, c2 = 0;
    PFN_INIT pInit; PFN_UNINIT pUninit; PFN_OPEN pOpen; PFN_CLOSE pClose;
    PFN_QUERYEX pQueryEx; PFN_HISTORY pHistory;
    SCCRTN r;
    int n, i;
    LPCSTR *files;
    LONG *st;

    if (argc < 4) {
        printf("usage: %s <dll> <local_root_ansi> <obj1> [obj2 ...]\n", argv[0]);
        return 2;
    }
    h = LoadLibraryA(argv[1]);
    if (!h) { printf("LoadLibrary failed %lu\n", GetLastError()); return 1; }
    pInit = (PFN_INIT)GetProcAddress(h, "SccInitialize");
    pUninit = (PFN_UNINIT)GetProcAddress(h, "SccUninitialize");
    pOpen = (PFN_OPEN)GetProcAddress(h, "SccOpenProject");
    pClose = (PFN_CLOSE)GetProcAddress(h, "SccCloseProject");
    pQueryEx = (PFN_QUERYEX)GetProcAddress(h, "SccQueryInfoEx");
    pHistory = (PFN_HISTORY)GetProcAddress(h, "SccHistory");

    r = pInit(&ctx, NULL, "test", name, &caps, aux, &c1, &c2);
    printf("SccInitialize -> %ld\n", r);
    user[0] = '\0'; proj[0] = '\0'; aux[0] = '\0';
    r = pOpen(ctx, NULL, user, proj, argv[2], aux, NULL, NULL, 0);
    printf("SccOpenProject -> %ld aux=[%s]\n", r, aux);

    n = argc - 3;
    files = (LPCSTR *)calloc((size_t)n, sizeof(LPCSTR));
    st = (LONG *)calloc((size_t)n, sizeof(LONG));
    for (i = 0; i < n; i++) files[i] = argv[3 + i];
    g_idx = 0;
    r = pQueryEx(ctx, n, files, st, ex_cb, (void *)0x1234);
    printf("SccQueryInfoEx -> %ld cb_calls=%d\n", r, g_idx);
    for (i = 0; i < n && i < 16; i++)
        printf("  ver[%d] = [%s] status=0x%lx\n", i, g_vers[i], st[i]);

    for (i = 0; i < n; i++) {
        r = pHistory(ctx, NULL, 1, files + i, 0, NULL);
        printf("SccHistory[%d] -> %ld\n", i, r);
    }
    if (pClose) pClose(ctx);
    if (pUninit) pUninit(ctx);
    FreeLibrary(h);
    free(files); free(st);
    printf("INFOEXCALLBACKPARM bad_fields=%d\n", g_bad_fields);
    printf("DONE\n");
    return g_bad_fields ? 1 : 0;
}
