/* Reproduce: list holds [a, b]; SccCheckin(a) must leave [b] on disk.
 * Usage: test_co_clear2 <repo_dir_ansi> <file_a_ansi> <file_b_ansi> */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>

typedef long SCCRTN;
typedef long *LPLONG;
typedef SCCRTN (__cdecl *PFN_INIT)(void **, HWND, LPCSTR, LPSTR, LPLONG, LPSTR, LPLONG, LPLONG);
typedef SCCRTN (__cdecl *PFN_OPEN)(void *, HWND, LPSTR, LPSTR, LPCSTR, LPSTR, LPCSTR, void *, LONG);
typedef SCCRTN (__cdecl *PFN_CO)(void *, HWND, LONG, LPCSTR *, LPCSTR, LONG, void *);
typedef SCCRTN (__cdecl *PFN_CI)(void *, HWND, LONG, LPCSTR *, LPCSTR, LONG, void *);

int main(int argc, char **argv)
{
    HMODULE h;
    LPVOID ctx = NULL;
    char name[64], aux[512], proj[512], user[64];
    LONG caps = 0, c1 = 0, c2 = 0, rc;
    LPCSTR files[1];
    PFN_INIT pInit; PFN_OPEN pOpen; PFN_CI pCi;

    if (argc < 4) { printf("usage: %s repo file_a file_b\n", argv[0]); return 2; }
    h = LoadLibraryA("PBGitBridge.dll");
    if (!h) { printf("LoadLibrary failed %lu\n", GetLastError()); return 1; }
    pInit = (PFN_INIT)GetProcAddress(h, "SccInitialize");
    pOpen = (PFN_OPEN)GetProcAddress(h, "SccOpenProject");
    pCi = (PFN_CI)GetProcAddress(h, "SccCheckin");
    rc = pInit(&ctx, NULL, "test", name, &caps, aux, &c1, &c2);
    printf("init rc=%ld\n", rc);
    memset(user, 0, sizeof(user));
    rc = pOpen(ctx, NULL, user, proj, argv[1], aux, NULL, NULL, 0);
    printf("open rc=%ld\n", rc);
    files[0] = argv[3];
    rc = pCi(ctx, NULL, 1, files, "test checkin b-noop", 0, NULL);
    printf("checkin(b) rc=%ld\n", rc);
    files[0] = argv[2];
    rc = pCi(ctx, NULL, 1, files, "test checkin a", 0, NULL);
    printf("checkin(a) rc=%ld\n", rc);
    FreeLibrary(h);
    return 0;
}
