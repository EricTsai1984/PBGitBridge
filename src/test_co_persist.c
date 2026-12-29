#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef long SCCRTN;
typedef long *LPLONG;
typedef SCCRTN (__cdecl *PFN_INIT)(void **, HWND, LPCSTR, LPSTR, LPLONG, LPSTR, LPLONG, LPLONG);
typedef SCCRTN (__cdecl *PFN_OPEN)(void *, HWND, LPSTR, LPSTR, LPCSTR, LPSTR, LPCSTR, void *, LONG);
typedef SCCRTN (__cdecl *PFN_QUERY)(void *, LONG, LPCSTR *, LPLONG);
typedef SCCRTN (__cdecl *PFN_CO)(void *, HWND, LONG, LPCSTR *, LPCSTR, LONG, void *);
typedef SCCRTN (__cdecl *PFN_UN)(void *, HWND, LONG, LPCSTR *, LONG, void *);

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
    const char *mode = argc > 1 ? argv[1] : "query";
    const char *file = argc > 2 ? argv[2] : "e:\\pb9src\\w_sample.srw";
    char name[64], aux[512], proj[512], user[64], path_ansi[MAX_PATH], file_ansi[MAX_PATH];
    LONG caps = 0, c1 = 0, c2 = 0, st = 0;
    LPCSTR files[1];
    PFN_INIT pInit; PFN_OPEN pOpen; PFN_QUERY pQuery;
    PFN_CO pCo; PFN_UN pUn;

    utf8_to_ansi("E:\\pb9src", path_ansi, sizeof(path_ansi));
    utf8_to_ansi(file, file_ansi, sizeof(file_ansi));

    h = LoadLibraryA("PBGitBridge.dll");
    if (!h) { printf("LoadLibrary failed %lu\n", GetLastError()); return 1; }
    pInit = (PFN_INIT)GetProcAddress(h, "SccInitialize");
    pOpen = (PFN_OPEN)GetProcAddress(h, "SccOpenProject");
    pQuery = (PFN_QUERY)GetProcAddress(h, "SccQueryInfo");
    pCo = (PFN_CO)GetProcAddress(h, "SccCheckout");
    pUn = (PFN_UN)GetProcAddress(h, "SccUncheckout");
    printf("SccInitialize -> %ld\n", pInit(&ctx, NULL, "test", name, &caps, aux, &c1, &c2));
    printf("SccOpenProject -> %ld\n", pOpen(ctx, NULL, user, proj, path_ansi, aux, NULL, NULL, 0));
    files[0] = file_ansi;
    if (strcmp(mode, "checkout") == 0) {
        printf("before: SccQueryInfo -> %ld st=0x%lx\n", pQuery(ctx, 1, files, &st), st);
        printf("SccCheckout -> %ld\n", pCo(ctx, NULL, 1, files, "", 0, NULL));
        st = 0;
        printf("after:  SccQueryInfo -> %ld st=0x%lx (want 0x1003)\n", pQuery(ctx, 1, files, &st), st);
    } else if (strcmp(mode, "uncheckout") == 0) {
        printf("SccUncheckout -> %ld\n", pUn(ctx, NULL, 1, files, 0, NULL));
        st = 0;
        printf("after:  SccQueryInfo -> %ld st=0x%lx (want 0x1)\n", pQuery(ctx, 1, files, &st), st);
    } else {
        printf("query:  SccQueryInfo -> %ld st=0x%lx\n", pQuery(ctx, 1, files, &st), st);
    }
    FreeLibrary(h);
    return 0;
}
