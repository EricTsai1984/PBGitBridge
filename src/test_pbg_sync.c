/* verify: SccGet on the PB126 project triggers sync_root_pbgs - the stale
 * project-root hisapi.pbg must be re-merged from ws_objects/hisapi.pbg. */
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

int main(void)
{
    HMODULE h;
    LPVOID ctx = NULL;
    char name[64], aux[512], proj[512], user[64], file_ansi[MAX_PATH];
    LONG caps = 0, c1 = 0, c2 = 0;
    LPCSTR files[1];
    PFN_INIT pInit; PFN_UNINIT pUninit; PFN_OPEN pOpen; PFN_CLOSE pClose;
    PFN_GET pGet;
    SCCRTN r;

    /* E:\DEMO_PB\pb\src\PB126\sample\示例检查系统\demoexam */
    const char *gbk_path =
        "E:\\DEMO_PB\\pb\\src\\PB126\\sample\\"
        "\xBC\xEC\xB2\xE9\xC8\xB7\xC8\xCF\xCF\xB5\xCD\xB3"
        "\\demoexam";

    h = LoadLibraryA("PBGitBridge.dll");
    if (!h) { printf("LoadLibrary failed %lu\n", GetLastError()); return 1; }
    pInit = (PFN_INIT)GetProcAddress(h, "SccInitialize");
    pUninit = (PFN_UNINIT)GetProcAddress(h, "SccUninitialize");
    pOpen = (PFN_OPEN)GetProcAddress(h, "SccOpenProject");
    pClose = (PFN_CLOSE)GetProcAddress(h, "SccCloseProject");
    pGet = (PFN_GET)GetProcAddress(h, "SccGet");

    r = pInit(&ctx, NULL, "test", name, &caps, aux, &c1, &c2);
    printf("SccInitialize -> %ld\n", r);
    user[0] = '\0'; proj[0] = '\0'; aux[0] = '\0';
    r = pOpen(ctx, NULL, user, proj, gbk_path, aux, NULL, NULL, 0);
    printf("SccOpenProject -> %ld aux=[%s]\n", r, aux);
    strncpy(file_ansi, gbk_path, sizeof(file_ansi) - 1);
    file_ansi[sizeof(file_ansi) - 1] = '\0';
    strncat(file_ansi, "\\u_hisapi_film.sru", sizeof(file_ansi) - strlen(file_ansi) - 1);
    files[0] = file_ansi;
    r = pGet ? pGet(ctx, NULL, 1, files, 0, NULL) : -999;
    printf("SccGet -> %ld\n", r);
    if (pClose) pClose(ctx);
    if (pUninit) pUninit(ctx);
    FreeLibrary(h);
    printf("DONE\n");
    return 0;
}
