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
typedef SCCRTN (__cdecl *PFN_GET)(void *, HWND, LONG, LPCSTR *, LONG, void *);

int main(int argc, char **argv)
{
    HMODULE h = LoadLibraryA("E:\\PBGitBridge\\PBGitBridge.dll");
    void *ctx = NULL;
    char name[64], aux[512], proj[512], user[64];
    LONG caps = 0, c1 = 0, c2 = 0;
    LPCSTR files[1];
    SCCRTN r;
    PFN_INIT pInit; PFN_UNINIT pUninit; PFN_OPEN pOpen; PFN_CLOSE pClose; PFN_GET pGet;
    const char *local = "E:\\pb9src";
    const char *fname = "e:\\pb9src\\d_sample_info.srd";
    if (argc > 1) fname = argv[1];
    if (!h) { printf("LoadLibrary failed %lu\n", GetLastError()); return 1; }
    pInit = (PFN_INIT)GetProcAddress(h, "SccInitialize");
    pUninit = (PFN_UNINIT)GetProcAddress(h, "SccUninitialize");
    pOpen = (PFN_OPEN)GetProcAddress(h, "SccOpenProject");
    pClose = (PFN_CLOSE)GetProcAddress(h, "SccCloseProject");
    pGet = (PFN_GET)GetProcAddress(h, "SccGet");
    pInit(&ctx, NULL, "test", name, &caps, aux, &c1, &c2);
    pOpen(ctx, NULL, user, proj, local, aux, NULL, NULL, 0);
    files[0] = fname;
    r = pGet(ctx, NULL, 1, files, 0, NULL);
    printf("SccGet(%s) -> %ld\n", fname, r);
    printf("staged file exists: %s\n", GetFileAttributesA(fname) != INVALID_FILE_ATTRIBUTES ? "YES" : "NO");
    pClose(ctx);
    pUninit(ctx);
    FreeLibrary(h);
    return 0;
}
