#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef long SCCRTN;
typedef long *LPLONG;
typedef SCCRTN (__cdecl *PFN_INIT)(void **, HWND, LPCSTR, LPSTR, LPLONG, LPSTR, LPLONG, LPLONG);
typedef SCCRTN (__cdecl *PFN_OPEN)(void *, HWND, LPSTR, LPSTR, LPCSTR, LPSTR, LPCSTR, void *, LONG);
typedef SCCRTN (__cdecl *PFN_PROP)(void *, HWND, LPCSTR);
typedef SCCRTN (__cdecl *PFN_HIST)(void *, HWND, LONG, LPCSTR *, LONG, void *);

static void append_wide_utf8(FILE *f, const wchar_t *w)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    char *u = (char *)malloc((size_t)(n > 0 ? n : 1));
    if (u && n > 0) {
        WideCharToMultiByte(CP_UTF8, 0, w, -1, u, n, NULL, NULL);
        fputs(u, f);
        fputc('\n', f);
    }
    free(u);
}

static BOOL CALLBACK enum_child(HWND child, LPARAM lp)
{
    FILE *f = (FILE *)lp;
    wchar_t cls[128], txt[8192];
    GetClassNameW(child, cls, 128);
    if (wcscmp(cls, L"Static") == 0) {
        GetWindowTextW(child, txt, 8192);
        if (txt[0]) append_wide_utf8(f, txt);
    }
    return TRUE;
}

static DWORD WINAPI watcher(LPVOID arg)
{
    const wchar_t *titles[2] = { L"PB9 Git Bridge - Properties", L"PB9 Git Bridge - History" };
    FILE *f = (FILE *)arg;
    int i;
    for (i = 0; i < 80; i++) {
        int k;
        for (k = 0; k < 2; k++) {
            HWND w = FindWindowW(NULL, titles[k]);
            if (w) {
                append_wide_utf8(f, titles[k]);
                EnumChildWindows(w, enum_child, (LPARAM)f);
                fflush(f);
                PostMessageW(w, WM_CLOSE, 0, 0);
                return 0;
            }
        }
        Sleep(100);
    }
    fputs("(no dialog captured)\n", f);
    fflush(f);
    return 0;
}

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
    char name[64], aux[512], proj[512], user[64], path_ansi[MAX_PATH], file_ansi[MAX_PATH];
    LONG caps = 0, c1 = 0, c2 = 0;
    LPCSTR files[1];
    PFN_INIT pInit; PFN_OPEN pOpen; PFN_PROP pProp; PFN_HIST pHist;
    const char *which = argc > 1 ? argv[1] : "properties";
    const char *file = argc > 2 ? argv[2] : "e:\\pb9src\\w_sample.srw";
    FILE *cap = fopen("props_capture.txt", "wb");

    utf8_to_ansi("E:\\pb9src", path_ansi, sizeof(path_ansi));
    utf8_to_ansi(file, file_ansi, sizeof(file_ansi));
    h = LoadLibraryA("PBGitBridge.dll");
    if (!h) { printf("LoadLibrary failed %lu\n", GetLastError()); return 1; }
    pInit = (PFN_INIT)GetProcAddress(h, "SccInitialize");
    pOpen = (PFN_OPEN)GetProcAddress(h, "SccOpenProject");
    pProp = (PFN_PROP)GetProcAddress(h, "SccProperties");
    pHist = (PFN_HIST)GetProcAddress(h, "SccHistory");
    printf("SccInitialize -> %ld\n", pInit(&ctx, NULL, "test", name, &caps, aux, &c1, &c2));
    printf("SccOpenProject -> %ld\n", pOpen(ctx, NULL, user, proj, path_ansi, aux, NULL, NULL, 0));
    if (cap) CreateThread(NULL, 0, watcher, cap, 0, NULL);
    files[0] = file_ansi;
    if (strcmp(which, "history") == 0)
        printf("SccHistory -> %ld\n", pHist(ctx, NULL, 1, files, 0, NULL));
    else
        printf("SccProperties -> %ld\n", pProp(ctx, NULL, file_ansi));
    Sleep(500);
    if (cap) fclose(cap);
    FreeLibrary(h);
    return 0;
}
