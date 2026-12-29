/* minimal repro: SccInitialize -> SccOpenProject with GBK Chinese LocalRoot,
 * then inspect pbgitbridge.log for the "import paths" derivation result. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>

typedef long SCCRTN;
typedef long *LPLONG;
typedef SCCRTN (__cdecl *PFN_INIT)(void **, HWND, LPCSTR, LPSTR, LPLONG, LPSTR, LPLONG, LPLONG);
typedef SCCRTN (__cdecl *PFN_UNINIT)(void *);
typedef SCCRTN (__cdecl *PFN_OPEN)(void *, HWND, LPSTR, LPSTR, LPCSTR, LPSTR, LPCSTR, void *, LONG);
typedef SCCRTN (__cdecl *PFN_CLOSE)(void *);
typedef SCCRTN (__cdecl *PFN_QUERY)(void *, LONG, LPCSTR *, LPLONG);
typedef SCCRTN (__cdecl *PFN_QUERYEX)(void *, LONG, LPCSTR *, LPLONG,
                                      int (__cdecl *)(void *, void *), void *);
typedef SCCRTN (__cdecl *PFN_ADDFROMSCC)(void *, HWND, LPLONG, LPCSTR **);

/* mirrors the INFOEXCALLBACKPARM layout the bridge fills (pbscc reverse eng.) */
typedef struct {
    unsigned long cb;
    unsigned long dw1;
    unsigned long status;
    char *object;
    char *version;
    unsigned long dw2, dw3, dw4, dw5;
} IEXP;

static int g_ex_called = 0;
static char g_ex_ver[64];

static int __cdecl ex_cb(void *parm, void *pparm)
{
    IEXP *p = (IEXP *)pparm;
    g_ex_called++;
    if (p && p->version && p->version[0]) { strncpy(g_ex_ver, p->version, sizeof(g_ex_ver) - 1); g_ex_ver[sizeof(g_ex_ver) - 1] = 0; }
    (void)parm;
    return 0;
}

int main(void)
{
    HMODULE h;
    LPVOID ctx = NULL;
    char name[64], aux[512], proj[512], user[64], file_ansi[MAX_PATH];
    LONG caps = 0, c1 = 0, c2 = 0, st = 0;
    LPCSTR files[1];
    PFN_INIT pInit; PFN_UNINIT pUninit; PFN_OPEN pOpen; PFN_CLOSE pClose;
    PFN_QUERY pQuery;
    PFN_QUERYEX pQueryEx;
    PFN_ADDFROMSCC pAddFromScc;
    SCCRTN r;

    /* 示例业务系统 in GBK: CA BE C0 FD D2 B5 CE F1 CF B5 CD B3 */
    const char *gbk_path =
        "E:\\DEMO_PB\\pb\\src\\PB9\\sample\\"
        "\xCA\xBE\xC0\xFD\xD2\xB5\xCE\xF1\xCF\xB5\xCD\xB3"
        "\\demoapp";

    h = LoadLibraryA("PBGitBridge.dll");
    if (!h) { printf("LoadLibrary failed %lu\n", GetLastError()); return 1; }
    pInit = (PFN_INIT)GetProcAddress(h, "SccInitialize");
    pUninit = (PFN_UNINIT)GetProcAddress(h, "SccUninitialize");
    pOpen = (PFN_OPEN)GetProcAddress(h, "SccOpenProject");
    pClose = (PFN_CLOSE)GetProcAddress(h, "SccCloseProject");
    pQuery = (PFN_QUERY)GetProcAddress(h, "SccQueryInfo");
    pQueryEx = (PFN_QUERYEX)GetProcAddress(h, "SccQueryInfoEx");
    pAddFromScc = (PFN_ADDFROMSCC)GetProcAddress(h, "SccAddFromScc");
    printf("exports: SccQueryInfoEx=%p SccAddFromScc=%p\n", (void *)pQueryEx, (void *)pAddFromScc);

    r = pInit(&ctx, NULL, "test", name, &caps, aux, &c1, &c2);
    printf("SccInitialize -> %ld\n", r);
    user[0] = '\0'; proj[0] = '\0'; aux[0] = '\0';
    r = pOpen(ctx, NULL, user, proj, gbk_path, aux, NULL, NULL, 0);
    printf("SccOpenProject -> %ld aux=[%s]\n", r, aux);
    /* PB9 passes object paths (no ws_objects); bridge maps to <dir>/ws_objects */
    strncpy(file_ansi, gbk_path, sizeof(file_ansi) - 1);
    strncat(file_ansi, "\\uo_comm.sru", sizeof(file_ansi) - strlen(file_ansi) - 1);
    files[0] = file_ansi;
    st = -1;
    r = pQuery ? pQuery(ctx, 1, files, &st) : -999;
    printf("SccQueryInfo -> %ld status=0x%lx (%s)\n", r, st,
           (st & 0x1) ? "CONTROLLED" : "NOTCONTROLLED(+)");
    /* PB12.6 path: Ex entry with version callback */
    if (pQueryEx) {
        st = -1; g_ex_called = 0; g_ex_ver[0] = 0;
        r = pQueryEx(ctx, 1, files, &st, ex_cb, (void *)0x1234);
        printf("SccQueryInfoEx -> %ld status=0x%lx cb_calls=%d version=[%s]\n",
               r, st, g_ex_called, g_ex_ver);
    }
    if (pAddFromScc) {
        LONG n = 0; LPCSTR *fl = NULL;
        r = pAddFromScc(ctx, NULL, &n, &fl);
        printf("SccAddFromScc -> %ld (expect -14 OPNOTSUPPORTED)\n", r);
    }
    if (pClose) pClose(ctx);
    if (pUninit) pUninit(ctx);
    FreeLibrary(h);
    printf("DONE\n");
    return 0;
}
