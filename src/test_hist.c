/* Verify the PBSCC-style history window:
 *  1. SccHistory opens the GUI and populates the commit list
 *  2. PB9GIT_HIST_AUTOCLOSE makes it close itself (no interaction needed)
 * Usage: test_hist <repo_dir> <virtual_file_path>
 * The window auto-closes after 3 seconds; check %TEMP%\pb9git.log for
 * "history log rc=... rows=N" and "history rows=N". */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>

typedef long SCCRTN;
typedef long *LPLONG;
typedef SCCRTN (__cdecl *PFN_INIT)(void **, HWND, LPCSTR, LPSTR, LPLONG, LPSTR, LPLONG, LPLONG);
typedef SCCRTN (__cdecl *PFN_OPEN)(void *, HWND, LPSTR, LPSTR, LPCSTR, LPSTR, LPCSTR, void *, LONG);
typedef SCCRTN (__cdecl *PFN_HIST)(void *, HWND, LONG, LPCSTR *, LONG, void *);
typedef SCCRTN (__cdecl *PFN_CLOSE)(void *);
typedef SCCRTN (__cdecl *PFN_UNINIT)(void *);

int main(int argc, char **argv)
{
    HMODULE h;
    LPVOID ctx = NULL;
    const char *repo = argc > 1 ? argv[1] : ".";
    const char *file = argc > 2 ? argv[2] : "e:\\pb9src\\d_dept.srd";
    char name[64], aux[512], proj[512], user[64];
    LONG caps = 0, c1 = 0, c2 = 0, rc;
    LPCSTR files[1];
    PFN_INIT pInit; PFN_OPEN pOpen; PFN_HIST pHist;
    PFN_CLOSE pClose; PFN_UNINIT pUninit;

    h = LoadLibraryA("PBGitBridge.dll");
    if (!h) { printf("LoadLibrary failed %lu\n", GetLastError()); return 1; }
    pInit = (PFN_INIT)GetProcAddress(h, "SccInitialize");
    pOpen = (PFN_OPEN)GetProcAddress(h, "SccOpenProject");
    pHist = (PFN_HIST)GetProcAddress(h, "SccHistory");
    pClose = (PFN_CLOSE)GetProcAddress(h, "SccCloseProject");
    pUninit = (PFN_UNINIT)GetProcAddress(h, "SccUninitialize");
    rc = pInit(&ctx, NULL, "test", name, &caps, aux, &c1, &c2);
    printf("init rc=%ld\n", rc);
    memset(user, 0, sizeof(user));
    rc = pOpen(ctx, NULL, user, proj, (LPCSTR)repo, aux, NULL, NULL, 0);
    printf("open rc=%ld\n", rc);
    files[0] = file;
    rc = pHist(ctx, NULL, 1, files, 0, NULL);
    printf("history rc=%ld\n", rc);
    if (pClose) { rc = pClose(ctx); printf("close rc=%ld\n", rc); }
    if (pUninit) { rc = pUninit(ctx); printf("uninit rc=%ld\n", rc); }
    FreeLibrary(h);
    return 0;
}
