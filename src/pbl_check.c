/* pbl_check.c - verify every PBL is readable via ORCA.
 * Usage: pbl_check.exe <dir_with_pbls>
 * For each *.pbl in <dir>: PBORCA_LibraryEntryList; reports object count
 * or the ORCA error. Exit code = number of BAD libraries. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>

typedef void *HPBORCA;

typedef int (WINAPI *FN_SESSIONOPEN)(void);
typedef void (WINAPI *FN_SESSIONCLOSE)(HPBORCA);
typedef void (WINAPI *FN_SESSIONGETERROR)(HPBORCA, char *, int);
typedef int (WINAPI *FN_LIBENTRYLIST)(HPBORCA, char *, void *, void *);

static FN_SESSIONOPEN     pSessionOpen;
static FN_SESSIONCLOSE    pSessionClose;
static FN_SESSIONGETERROR pSessionGetError;
static FN_LIBENTRYLIST    pLibEntryList;

static int g_count;

static void WINAPI on_entry(void *pEntry, void *pUser)
{
    (void)pEntry; (void)pUser;
    g_count++;
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : ".";
    char pattern[512], path[600], errbuf[512];
    WIN32_FIND_DATAA fd;
    HANDLE fh;
    HMODULE h;
    HPBORCA sess;
    int bad = 0;

    h = LoadLibraryA("E:\\Sybase\\Shared\\PowerBuilder\\pborc90.dll");
    if (!h) { printf("LoadLibrary pborc90.dll failed %lu\n", GetLastError()); return 99; }
    pSessionOpen    = (FN_SESSIONOPEN)GetProcAddress(h, "PBORCA_SessionOpen");
    pSessionClose   = (FN_SESSIONCLOSE)GetProcAddress(h, "PBORCA_SessionClose");
    pSessionGetError= (FN_SESSIONGETERROR)GetProcAddress(h, "PBORCA_SessionGetError");
    pLibEntryList   = (FN_LIBENTRYLIST)GetProcAddress(h, "PBORCA_EntryList");
    if (!pSessionOpen || !pSessionClose || !pLibEntryList) {
        printf("missing ORCA exports\n"); return 99;
    }

    setvbuf(stdout, NULL, _IONBF, 0);
    snprintf(pattern, sizeof(pattern), "%s\\*.pbl", dir);
    sess = (HPBORCA)(uintptr_t)pSessionOpen();
    if (!sess) { printf("SessionOpen failed\n"); return 99; }

    fh = FindFirstFileA(pattern, &fd);
    if (fh == INVALID_HANDLE_VALUE) { printf("no pbl found\n"); return 0; }
    do {
        char *list[1];
        snprintf(path, sizeof(path), "%s\\%s", dir, fd.cFileName);
        g_count = 0;
        list[0] = path;
        {
            /* PBORCA_LibraryEntryList(session, libname, callback, user) */
            typedef int (WINAPI *FN_LEL)(HPBORCA, char *, void *, void *);
            FN_LEL lel = (FN_LEL)pLibEntryList;
            int rc = lel(sess, path, (void *)on_entry, NULL);
            if (rc != 0) {
                errbuf[0] = '\0';
                if (pSessionGetError) pSessionGetError(sess, errbuf, sizeof(errbuf));
                printf("BAD   %-28s rc=%d err=%s\n", fd.cFileName, rc,
                       errbuf[0] ? errbuf : "(no detail)");
                bad++;
            } else {
                printf("OK    %-28s entries=%d\n", fd.cFileName, g_count);
            }
        }
    } while (FindNextFileA(fh, &fd));
    FindClose(fh);
    pSessionClose(sess);
    printf("\nbad=%d\n", bad);
    return bad;
}
