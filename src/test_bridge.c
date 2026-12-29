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
typedef SCCRTN (__cdecl *PFN_QUERY)(void *, LONG, LPCSTR *, LPLONG);
typedef SCCRTN (__cdecl *PFN_GETPROJ)(void *, HWND, LPSTR, LPSTR, LPSTR, LPSTR, BOOL, LPBOOL);
typedef LONG (__cdecl *PFN_VER)(void);

static void utf8_to_ansi(const char *s, char *d, int n)
{
    int w = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *buf = (wchar_t *)malloc((size_t)w * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, s, -1, buf, w);
    WideCharToMultiByte(CP_ACP, 0, buf, -1, d, n, NULL, NULL);
    free(buf);
}

int main(int argc, char **argv)
{
    HMODULE h;
    LPVOID ctx = NULL;
    char name[64], aux[512], proj[512], user[64];
    char path_ansi[MAX_PATH], file_ansi[MAX_PATH];
    LONG caps = 0, c1 = 0, c2 = 0, st = 0;
    LPCSTR files[1];
    PFN_INIT pInit; PFN_UNINIT pUninit; PFN_OPEN pOpen; PFN_CLOSE pClose;
    PFN_QUERY pQuery; PFN_GETPROJ pGetProj; PFN_VER pVer;
    const char *path_utf8 = "E:\\MYREPO\\myproject\\src\\PB9\\sample\\示例业务系统\\demoapp";
    const char *file_utf8 = "E:\\MYREPO\\myproject\\src\\PB126\\sample\\示例检查系统\\demoexam\\ws_objects\\app_print.pbg";

    if (argc > 1) {
        utf8_to_ansi(argv[1], path_ansi, sizeof(path_ansi));
        strncpy(file_ansi, path_ansi, sizeof(file_ansi) - 1);
        strncat(file_ansi, "\\SampleLib.pbl", sizeof(file_ansi) - strlen(file_ansi) - 1);
    } else {
        utf8_to_ansi(path_utf8, path_ansi, sizeof(path_ansi));
        utf8_to_ansi(file_utf8, file_ansi, sizeof(file_ansi));
    }
    if (argc > 2) utf8_to_ansi(argv[2], file_ansi, sizeof(file_ansi));

    h = LoadLibraryA("PBGitBridge.dll");
    if (!h) { printf("LoadLibrary failed %lu\n", GetLastError()); return 1; }
    printf("DLL loaded at %p\n", (void *)h);
    pVer = (PFN_VER)GetProcAddress(h, "SccGetVersion");
    pInit = (PFN_INIT)GetProcAddress(h, "SccInitialize");
    pUninit = (PFN_UNINIT)GetProcAddress(h, "SccUninitialize");
    pOpen = (PFN_OPEN)GetProcAddress(h, "SccOpenProject");
    pClose = (PFN_CLOSE)GetProcAddress(h, "SccCloseProject");
    pQuery = (PFN_QUERY)GetProcAddress(h, "SccQueryInfo");
    pGetProj = (PFN_GETPROJ)GetProcAddress(h, "SccGetProjPath");
    printf("version=0x%lx\n", pVer ? pVer() : 0);

    {
        SCCRTN r = pInit ? pInit(&ctx, NULL, "test", name, &caps, aux, &c1, &c2) : -999;
        printf("SccInitialize -> %ld caps=0x%lx name=%s\n", r, caps, name);
    }
    printf("SccOpenProject(%s) -> %ld proj=%s aux=%s\n", path_ansi,
           pOpen ? pOpen(ctx, NULL, user, proj, path_ansi, aux, NULL, NULL, 0) : -999, proj, aux);
    printf("SccGetProjPath -> %ld proj=%s aux=%s\n",
           pGetProj ? pGetProj(ctx, NULL, user, proj, path_ansi, aux, TRUE, (LPBOOL)&c1) : -999, proj, aux);
    files[0] = file_ansi;
    {
        SCCRTN qr = pQuery ? pQuery(ctx, 1, files, &st) : -999;
        printf("SccQueryInfo(%s) -> %ld status=0x%lx\n", file_ansi, qr, st);
    }
    if (pClose) pClose(ctx);
    if (pUninit) pUninit(ctx);
    FreeLibrary(h);
    printf("DONE\n");
    return 0;
}
