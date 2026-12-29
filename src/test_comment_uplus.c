/* test_comment_uplus.c - verify PB12.6 "U+XXXX" SCC comments are decoded into
 * real UTF-8 Chinese commit messages.
 *
 * Usage:
 *   test_comment_uplus.exe <dll> <local_root> <file> <comment>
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
    SCCRTN r;
    LPCSTR files[1];

    if (argc < 5) {
        printf("usage: %s <dll> <local_root> <file> <comment>\n", argv[0]);
        return 2;
    }
    h = LoadLibraryA(argv[1]);
    if (!h) { printf("LoadLibrary failed %lu\n", GetLastError()); return 1; }
    pInit = (PFN_INIT)GetProcAddress(h, "SccInitialize");
    pUninit = (PFN_UNINIT)GetProcAddress(h, "SccUninitialize");
    pOpen = (PFN_OPEN)GetProcAddress(h, "SccOpenProject");
    pClose = (PFN_CLOSE)GetProcAddress(h, "SccCloseProject");
    pAdd = (PFN_ADD)GetProcAddress(h, "SccAdd");
    pCheckin = (PFN_CHECKIN)GetProcAddress(h, "SccCheckin");

    r = pInit(&ctx, NULL, "test", name, &caps, aux, &c1, &c2);
    printf("SccInitialize -> %ld\n", r);
    r = pOpen(ctx, NULL, user, proj, argv[2], aux, NULL, NULL, 0);
    printf("SccOpenProject -> %ld proj=%s\n", r, proj);

    files[0] = argv[3];
    r = pAdd(ctx, NULL, 1, files, "", &flags, NULL);
    printf("SccAdd -> %ld\n", r);
    r = pCheckin(ctx, NULL, 1, files, argv[4], 0, NULL);
    printf("SccCheckin -> %ld (comment=[%s])\n", r, argv[4]);

    if (pClose) pClose(ctx);
    if (pUninit) pUninit(ctx);
    FreeLibrary(h);
    return r == 0 ? 0 : 1;
}
