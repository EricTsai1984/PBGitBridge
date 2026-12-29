/* test_ws_isolation.c - verify same-named objects in two targets map to
 * separate <target>/ws_objects paths during SccAdd.
 *
 * Usage:
 *   test_ws_isolation.exe <dll_path> <local_root> <file1> [file2 ...]
 *
 * The caller sets up a temporary git repo containing <local_root>/update and
 * two files with the same basename but different contents, then checks
 * `git ls-files` after this harness returns SCC_OK.
 */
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
typedef SCCRTN (__cdecl *PFN_ADD)(void *, HWND, LONG, LPCSTR *, LPCSTR, LPLONG, void *);
typedef SCCRTN (__cdecl *PFN_GET)(void *, HWND, LONG, LPCSTR *, LONG, void *);

int main(int argc, char **argv)
{
    HMODULE h;
    void *ctx = NULL;
    char name[64], aux[512], proj[512], user[64];
    LONG caps = 0, c1 = 0, c2 = 0, flags = 0;
    PFN_INIT pInit; PFN_UNINIT pUninit; PFN_OPEN pOpen; PFN_CLOSE pClose;
    PFN_ADD pAdd; PFN_GET pGet;
    SCCRTN r;
    int n, i, do_get = 0, first;

    if (argc < 5) {
        printf("usage: %s <dll> <local_root> [--get] <file1> [file2 ...]\n", argv[0]);
        return 2;
    }
    first = 3;
    if (strcmp(argv[first], "--get") == 0) { do_get = 1; first++; }
    h = LoadLibraryA(argv[1]);
    if (!h) { printf("LoadLibrary failed %lu\n", GetLastError()); return 1; }
    pInit = (PFN_INIT)GetProcAddress(h, "SccInitialize");
    pUninit = (PFN_UNINIT)GetProcAddress(h, "SccUninitialize");
    pOpen = (PFN_OPEN)GetProcAddress(h, "SccOpenProject");
    pClose = (PFN_CLOSE)GetProcAddress(h, "SccCloseProject");
    pAdd = (PFN_ADD)GetProcAddress(h, "SccAdd");
    pGet = (PFN_GET)GetProcAddress(h, "SccGet");

    r = pInit ? pInit(&ctx, NULL, "test", name, &caps, aux, &c1, &c2) : -999;
    printf("SccInitialize -> %ld caps=0x%lx\n", r, caps);
    r = pOpen ? pOpen(ctx, NULL, user, proj, argv[2], aux, NULL, NULL, 0) : -999;
    printf("SccOpenProject -> %ld proj=%s aux=%s\n", r, proj, aux);

    n = argc - first;
    for (i = 0; i < n; i++) printf("  file[%d] = %s\n", i, argv[first + i]);
    if (do_get)
        r = pGet ? pGet(ctx, NULL, n, (LPCSTR *)(argv + first), 0, NULL) : -999;
    else
        r = pAdd ? pAdd(ctx, NULL, n, (LPCSTR *)(argv + first), "", &flags, NULL) : -999;
    printf("%s -> %ld (flags=0x%lx)\n", do_get ? "SccGet" : "SccAdd", r, flags);

    if (pClose) pClose(ctx);
    if (pUninit) pUninit(ctx);
    FreeLibrary(h);
    return r == 0 ? 0 : 1;
}
