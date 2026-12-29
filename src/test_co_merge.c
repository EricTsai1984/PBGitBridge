/* Verify checked-out list hardening:
 *  1. isolated (non-production) repo keeps its own checkedout_<name>.txt
 *  2. co_refresh() hot-reloads entries another process appended
 *  3. co_save_ex() merges concurrent entries instead of wiping them
 * Usage: test_co_merge <repo_dir> <mode> [file]
 *   modes: query | checkout | wait   (wait: query, sleep 3s, query again) */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>

typedef long SCCRTN;
typedef long *LPLONG;
typedef SCCRTN (__cdecl *PFN_INIT)(void **, HWND, LPCSTR, LPSTR, LPLONG, LPSTR, LPLONG, LPLONG);
typedef SCCRTN (__cdecl *PFN_OPEN)(void *, HWND, LPSTR, LPSTR, LPCSTR, LPSTR, LPCSTR, void *, LONG);
typedef SCCRTN (__cdecl *PFN_QUERY)(void *, LONG, LPCSTR *, LPLONG);
typedef SCCRTN (__cdecl *PFN_CO)(void *, HWND, LONG, LPCSTR *, LPCSTR, LONG, void *);

int main(int argc, char **argv)
{
    HMODULE h;
    LPVOID ctx = NULL;
    const char *repo = argc > 1 ? argv[1] : ".";
    const char *mode = argc > 2 ? argv[2] : "query";
    const char *file = argc > 3 ? argv[3] : "ws_objects/zz_co_test_a.srw";
    char name[64], aux[512], proj[512], user[64];
    LONG caps = 0, c1 = 0, c2 = 0, st = 0, rc;
    LPCSTR files[1];
    PFN_INIT pInit; PFN_OPEN pOpen; PFN_QUERY pQuery; PFN_CO pCo;

    h = LoadLibraryA("PBGitBridge.dll");
    if (!h) { printf("LoadLibrary failed %lu\n", GetLastError()); return 1; }
    pInit = (PFN_INIT)GetProcAddress(h, "SccInitialize");
    pOpen = (PFN_OPEN)GetProcAddress(h, "SccOpenProject");
    pQuery = (PFN_QUERY)GetProcAddress(h, "SccQueryInfo");
    pCo = (PFN_CO)GetProcAddress(h, "SccCheckout");
    rc = pInit(&ctx, NULL, "test", name, &caps, aux, &c1, &c2);
    printf("init rc=%ld\n", rc);
    memset(user, 0, sizeof(user));
    rc = pOpen(ctx, NULL, user, proj, (LPCSTR)repo, aux, NULL, NULL, 0);
    printf("open rc=%ld\n", rc);
    files[0] = file;

    if (strcmp(mode, "checkout") == 0 || strcmp(mode, "merge") == 0) {
        if (strcmp(mode, "merge") == 0) Sleep(2000); /* external writer edits list */
        rc = pCo(ctx, NULL, 1, files, "", 0, NULL);
        printf("checkout rc=%ld\n", rc);
    }
    st = 0;
    rc = pQuery(ctx, 1, files, &st);
    printf("query1 rc=%ld st=0x%lx\n", rc, st);
    if (strcmp(mode, "wait") == 0) {
        Sleep(3000);
        st = 0;
        rc = pQuery(ctx, 1, files, &st);
        printf("query2 rc=%ld st=0x%lx\n", rc, st);
    }
    FreeLibrary(h);
    return 0;
}
