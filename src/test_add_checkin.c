/* test_add_checkin.c - 32-bit MSSCCI harness for PBGitBridge Add Source / Check In
 *
 * Usage:
 *   test_add_checkin.exe add     <file1> [file2 ...]
 *   test_add_checkin.exe checkin <comment> <file1> [file2 ...]
 *
 * The file arguments are the exact ANSI paths PB9 passes to SccAdd/SccCheckin,
 * e.g. "e:\pb9src\z_probe_add.srf" "e:\pb9src\samplelib.pbg".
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
typedef SCCRTN (__cdecl *PFN_CHECKIN)(void *, HWND, LONG, LPCSTR *, LPCSTR, LONG, void *);

int main(int argc, char **argv)
{
    HMODULE h;
    void *ctx = NULL;
    char name[64], aux[512], proj[512], user[64];
    LONG caps = 0, c1 = 0, c2 = 0, flags = 0;
    PFN_INIT pInit; PFN_UNINIT pUninit; PFN_OPEN pOpen; PFN_CLOSE pClose;
    PFN_ADD pAdd; PFN_CHECKIN pCheckin;
    int mode, first, i, n;
    SCCRTN r;

    {
        const char *dll = "E:\\PBGitBridge\\PBGitBridge.dll";
        int arg0 = 1;
        if (argc > 2 && strcmp(argv[1], "--dll") == 0) {
            dll = argv[2];
            arg0 = 3;
        }
        if (argc - arg0 < 2) {
            printf("usage: %s [--dll <path>] add <file...> | checkin <comment> <file...>\n", argv[0]);
            return 2;
        }
        if (strcmp(argv[arg0], "add") == 0) { mode = 0; first = arg0 + 1; }
        else if (strcmp(argv[arg0], "checkin") == 0) { mode = 1; first = arg0 + 2; }
        else { printf("unknown mode: %s\n", argv[arg0]); return 2; }
        n = argc - first;
        if (n < 1) { printf("no files given\n"); return 2; }
        h = LoadLibraryA(dll);
    }
    if (!h) { printf("LoadLibrary failed %lu\n", GetLastError()); return 1; }
    pInit = (PFN_INIT)GetProcAddress(h, "SccInitialize");
    pUninit = (PFN_UNINIT)GetProcAddress(h, "SccUninitialize");
    pOpen = (PFN_OPEN)GetProcAddress(h, "SccOpenProject");
    pClose = (PFN_CLOSE)GetProcAddress(h, "SccCloseProject");
    pAdd = (PFN_ADD)GetProcAddress(h, "SccAdd");
    pCheckin = (PFN_CHECKIN)GetProcAddress(h, "SccCheckin");

    r = pInit ? pInit(&ctx, NULL, "test", name, &caps, aux, &c1, &c2) : -999;
    printf("SccInitialize -> %ld caps=0x%lx\n", r, caps);
    r = pOpen ? pOpen(ctx, NULL, user, proj, "E:\\pb9src", aux, NULL, NULL, 0) : -999;
    printf("SccOpenProject -> %ld proj=%s aux=%s\n", r, proj, aux);

    printf("%s nFiles=%d\n", mode ? "SccCheckin" : "SccAdd", n);
    for (i = 0; i < n; i++) printf("  file[%d] = %s\n", i, argv[first + i]);
    if (mode == 0)
        r = pAdd ? pAdd(ctx, NULL, n, (LPCSTR *)(argv + first), "", &flags, NULL) : -999;
    else
        r = pCheckin ? pCheckin(ctx, NULL, n, (LPCSTR *)(argv + first),
                                argv[2], 0, NULL) : -999;
    printf("%s -> %ld (flags=0x%lx)\n", mode ? "SccCheckin" : "SccAdd", r, flags);

    if (pClose) pClose(ctx);
    if (pUninit) pUninit(ctx);
    FreeLibrary(h);
    return r == 0 ? 0 : 1;
}
