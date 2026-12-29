/* orca_list.c - enumerate objects in a PBL via ORCA PBORCA_EntryList.
 * usage: orca_list.exe <libpath> [name-to-search]
 * prints "<type>\t<name>" per entry; exit 0 if name found, 1 if not. */
#include <windows.h>
#include <stdio.h>
#include <string.h>

typedef void *HPBORCA;
typedef void (WINAPI *ERRPROC)(void *pErr, void *pUser);
typedef HPBORCA (WINAPI *FN_SESSIONOPEN)(void);
typedef void    (WINAPI *FN_SESSIONCLOSE)(HPBORCA);
typedef void    (WINAPI *FN_SESSIONGETERROR)(HPBORCA, char *, int);
typedef int     (WINAPI *FN_SETLIBLIST)(HPBORCA, char **, int);
typedef int     (WINAPI *FN_SETCURRENTAPPL)(HPBORCA, char *, char *);
typedef int     (WINAPI *FN_ENTRYLIST)(HPBORCA, char *, void *, void *);

static FN_SESSIONOPEN     pSessionOpen;
static FN_SESSIONCLOSE    pSessionClose;
static FN_SESSIONGETERROR pSessionGetError;
static FN_SETLIBLIST      pSetLibList;
static FN_SETCURRENTAPPL  pSetCurrentAppl;
static FN_ENTRYLIST       pEntryList;

/* PBORCA_LISTITEM */
typedef struct {
    char *lpszEntryName;
    char *lpszEntryComments;
    int   otEntryType;
} LISTITEM;

static const char *tname(int t)
{
    switch (t) {
    case 0: return "application";
    case 1: return "datawindow";
    case 2: return "function";
    case 3: return "menu";
    case 4: return "pipeline";
    case 5: return "project";
    case 6: return "query";
    case 7: return "structure";
    case 8: return "userobject";
    case 9: return "window";
    default: return "other";
    }
}

static const char *g_search;
static const char *g_appname;
static int g_found = 0;

static void list_cb(void *info, void *user)
{
    LISTITEM *it = (LISTITEM *)info;
    if (!it || !it->lpszEntryName) return;
    printf("%s\t%s\n", tname(it->otEntryType), it->lpszEntryName);
    if (g_search && strcmp(it->lpszEntryName, g_search) == 0) g_found = 1;
    (void)user;
}

int main(int argc, char **argv)
{
    HMODULE h;
    HPBORCA s;
    char *list1[1];
    int rc;

    if (argc < 2) { fprintf(stderr, "usage: orca_list <libpath> [search-name]\n"); return 2; }
    g_search = argc > 3 ? argv[3] : NULL;
    g_appname = argc > 2 ? argv[2] : NULL;

    h = LoadLibraryA("E:\\Sybase\\Shared\\PowerBuilder\\pborc90.dll");
    if (!h) { fprintf(stderr, "LoadLibrary pborc90 failed %lu\n", GetLastError()); return 2; }
    pSessionOpen     = (FN_SESSIONOPEN)GetProcAddress(h, "PBORCA_SessionOpen");
    pSessionClose    = (FN_SESSIONCLOSE)GetProcAddress(h, "PBORCA_SessionClose");
    pSessionGetError = (FN_SESSIONGETERROR)GetProcAddress(h, "PBORCA_SessionGetError");
    pSetLibList      = (FN_SETLIBLIST)GetProcAddress(h, "PBORCA_SessionSetLibraryList");
    pSetCurrentAppl  = (FN_SETCURRENTAPPL)GetProcAddress(h, "PBORCA_SessionSetCurrentAppl");
    pEntryList       = (FN_ENTRYLIST)GetProcAddress(h, "PBORCA_EntryList");
    if (!pSessionOpen || !pEntryList) { fprintf(stderr, "GetProcAddress failed\n"); return 2; }

    s = pSessionOpen();
    if (!s) { fprintf(stderr, "SessionOpen failed\n"); return 2; }
    list1[0] = argv[1];
    rc = pSetLibList(s, list1, 1);
    if (rc != 0) {
        char errbuf[256] = "";
        if (pSessionGetError) pSessionGetError(s, errbuf, sizeof(errbuf));
        fprintf(stderr, "SetLibList rc=%d err=%s\n", rc, errbuf);
        pSessionClose(s);
        return 2;
    }
    /* ORCA requires a current application before object operations */
    if (pSetCurrentAppl) {
        rc = pSetCurrentAppl(s, argv[1], (char *)(g_appname ? g_appname : "x"));
        if (rc != 0) {
            char errbuf[256] = "";
            if (pSessionGetError) pSessionGetError(s, errbuf, sizeof(errbuf));
            fprintf(stderr, "SetCurrentAppl rc=%d err=%s\n", rc, errbuf);
            /* continue: listing may still work */
        }
    }
    rc = pEntryList(s, argv[1], (void *)list_cb, NULL);
    if (rc != 0) {
        char errbuf[256] = "";
        if (pSessionGetError) pSessionGetError(s, errbuf, sizeof(errbuf));
        fprintf(stderr, "EntryList rc=%d err=%s\n", rc, errbuf);
        pSessionClose(s);
        return 2;
    }
    pSessionClose(s);
    if (g_search && !g_found) return 1;
    return 0;
}
