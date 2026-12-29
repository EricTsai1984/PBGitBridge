/* Isolated E2E test: Check In with a REAL rebase conflict, resolved by a
 * fake GUI merge tool (fake_merge.exe). Verifies: conflict detected ->
 * tool invoked -> merged content written back -> staged -> rebase --continue
 * -> push succeeded; teammate's commit preserved; no markers committed. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SCC_OK 0
typedef long SCCRTN;
typedef long *LPLONG;
typedef SCCRTN (__cdecl *PFN_INIT)(void **, HWND, LPCSTR, LPSTR, LPLONG, LPSTR, LPLONG, LPLONG);
typedef SCCRTN (__cdecl *PFN_UNINIT)(void *);
typedef SCCRTN (__cdecl *PFN_OPEN)(void *, HWND, LPSTR, LPSTR, LPCSTR, LPSTR, LPCSTR, void *, LONG);
typedef SCCRTN (__cdecl *PFN_CLOSE)(void *);
typedef SCCRTN (__cdecl *PFN_CHECKIN)(void *, HWND, LONG, LPCSTR *, LPCSTR, LONG, void *);

static const char *GIT = "E:\\Git\\bin\\git.exe";

static void run_git(const char *fmt, const char *a, const char *b, const char *c)
{
    char tmp[4096], cmd[4096];
    snprintf(tmp, sizeof(tmp), fmt, a, b, c);
    snprintf(cmd, sizeof(cmd), "call %s", tmp);
    if (system(cmd) != 0) fprintf(stderr, "CMD FAILED: %s\n", cmd);
}

static void write_file(const char *path, const char *text)
{
    FILE *f;
    SetFileAttributesA(path, FILE_ATTRIBUTE_NORMAL);
    f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "cannot write %s\n", path); exit(1); }
    fputs(text, f);
    fclose(f);
}

static int read_file(const char *path, char *buf, int sz)
{
    FILE *f = fopen(path, "rb");
    int n;
    if (!f) return -1;
    n = (int)fread(buf, 1, sz - 1, f);
    buf[n] = '\0';
    fclose(f);
    return n;
}

static void utf8_to_ansi(const char *s, char *d, int n)
{
    int w = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *buf = (wchar_t *)malloc((size_t)w * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, s, -1, buf, w);
    WideCharToMultiByte(CP_ACP, 0, buf, -1, d, n, NULL, NULL);
    free(buf);
}

static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
    HMODULE hm = GetModuleHandleA("PBGitBridge.dll");
    if (ep->ExceptionRecord->ExceptionCode == 0xC0000005 && hm) {
        DWORD base = (DWORD)hm;
        DWORD ebp = ep->ContextRecord->Ebp;
        int depth;
        printf("AV at %p RVA=0x%08lx access=%lu badaddr=%p\n",
               ep->ExceptionRecord->ExceptionAddress,
               (unsigned long)((DWORD)ep->ExceptionRecord->ExceptionAddress - base),
               (unsigned long)ep->ExceptionRecord->ExceptionInformation[0],
               (ep->ExceptionRecord->ExceptionInformation[0] <= 1)
                   ? (void *)ep->ExceptionRecord->ExceptionInformation[1] : NULL);
        printf("--- ebp chain (RVAs into PBGitBridge.dll / others raw) ---\n");
        for (depth = 0; depth < 24 && ebp && ebp % 4 == 0; depth++) {
            DWORD ret = *(DWORD *)(ebp + 4);
            DWORD rva = ret - base;
            if (ret > 0x10000 && ret < 0x7fff0000)
                printf("  #%02d ret=%08lx rva=0x%06lx\n", depth,
                       (unsigned long)ret, (unsigned long)rva);
            else
                printf("  #%02d ret=%08lx\n", depth, (unsigned long)ret);
            ebp = *(DWORD *)ebp;
        }
        fflush(stdout);
        ExitProcess(200);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

int main(int argc, char **argv)
{
    AddVectoredExceptionHandler(1, veh);
    char root[MAX_PATH], remote[MAX_PATH], work[MAX_PATH], other[MAX_PATH];
    char ws[MAX_PATH], flat[MAX_PATH], cmd[4096], buf[512], comment_ansi[256];
    char name[64], aux[512], proj[512], user[64];
    LONG caps = 0, c1 = 0, c2 = 0;
    LPVOID ctx = NULL;
    HMODULE h;
    PFN_INIT pInit; PFN_UNINIT pUninit; PFN_OPEN pOpen; PFN_CLOSE pClose;
    PFN_CHECKIN pCheckin;
    LPCSTR files[1];
    SCCRTN rc;
    const char *utf8_comment = "conflict test";
    int fail = 0;

    if (argc > 1) strncpy(root, argv[1], sizeof(root) - 1);
    else snprintf(root, sizeof(root), "%s\\pb9_conflict_test", getenv("TEMP"));
    root[MAX_PATH - 1] = '\0';
    snprintf(remote, sizeof(remote), "%s\\remote.git", root);
    snprintf(work, sizeof(work), "%s\\work", root);
    snprintf(other, sizeof(other), "%s\\other", root);
    snprintf(ws, sizeof(ws), "%s\\ws_objects", work);
    snprintf(flat, sizeof(flat), "%s\\d_test_obj.srd", work);

    {
        char c[4096];
        snprintf(c, sizeof(c), "rd /s /q \"%s\" >nul 2>&1", root);
        system(c);
        snprintf(c, sizeof(c), "mkdir \"%s\" >nul", root);
        system(c);
    }
    run_git("\"%s\" init --bare -q \"%s\"", GIT, remote, NULL);
    run_git("\"%s\" clone -q \"%s\" \"%s\"", GIT, remote, work);
    run_git("\"%s\" -C \"%s\" config user.name tester", GIT, work, NULL);
    run_git("\"%s\" -C \"%s\" config user.email tester@example.com", GIT, work, NULL);
    {
        char c[4096];
        snprintf(c, sizeof(c), "mkdir \"%s\" >nul", ws);
        system(c);
    }
    {
        char p[4096];
        snprintf(p, sizeof(p), "%s\\ws_objects\\d_test_obj.srd", work);
        write_file(p, "line1 shared\nline2 shared\nline3 shared\n");
    }
    run_git("\"%s\" -C \"%s\" add .", GIT, work, NULL);
    run_git("\"%s\" -C \"%s\" commit -q -m init", GIT, work, NULL);
    run_git("\"%s\" -C \"%s\" push -q origin HEAD", GIT, work, NULL);

    h = LoadLibraryA("PBGitBridge.dll");
    if (!h) { printf("LoadLibrary failed %lu\n", GetLastError()); return 1; }
    pInit = (PFN_INIT)GetProcAddress(h, "SccInitialize");
    pUninit = (PFN_UNINIT)GetProcAddress(h, "SccUninitialize");
    pOpen = (PFN_OPEN)GetProcAddress(h, "SccOpenProject");
    pClose = (PFN_CLOSE)GetProcAddress(h, "SccCloseProject");
    pCheckin = (PFN_CHECKIN)GetProcAddress(h, "SccCheckin");
    rc = pInit(&ctx, NULL, "test", name, &caps, aux, &c1, &c2);
    printf("SccInitialize -> %ld\n", rc);
    rc = pOpen(ctx, NULL, user, proj, ws, aux, NULL, NULL, 0);
    printf("SccOpenProject(%s) -> %ld\n", ws, rc);
    utf8_to_ansi(utf8_comment, comment_ansi, sizeof(comment_ansi));
    files[0] = flat;

    /* teammate edits line2 and pushes FIRST */
    run_git("\"%s\" clone -q \"%s\" \"%s\"", GIT, remote, other);
    run_git("\"%s\" -C \"%s\" config user.name teammate", GIT, other, NULL);
    run_git("\"%s\" -C \"%s\" config user.email teammate@example.com", GIT, other, NULL);
    {
        char p[4096];
        snprintf(p, sizeof(p), "%s\\ws_objects\\d_test_obj.srd", other);
        write_file(p, "line1 shared\nline2 teammate edit\nline3 shared\n");
    }
    run_git("\"%s\" -C \"%s\" add .", GIT, other, NULL);
    run_git("\"%s\" -C \"%s\" commit -q -m teammate-edit", GIT, other, NULL);
    run_git("\"%s\" -C \"%s\" push -q origin HEAD", GIT, other, NULL);

    /* PB9 edits the SAME line2 and checks in -> pull --rebase conflicts */
    write_file(flat, "line1 shared\nline2 local edit\nline3 shared\n");
    rc = pCheckin(ctx, NULL, 1, files, comment_ansi, 0, NULL);
    printf("CASE-CONFLICT SccCheckin -> %ld\n", rc);
    if (rc != SCC_OK) { printf("FAIL: checkin rc != 0\n"); fail = 1; }

    /* remote must contain the merged (fake tool) content */
    run_git("\"%s\" -C \"%s\" show HEAD:ws_objects/d_test_obj.srd > \"%s\\out.txt\"",
            GIT, remote, root);
    {
        char p[4096];
        snprintf(p, sizeof(p), "%s\\out.txt", root);
        read_file(p, buf, sizeof(buf));
        printf("remote HEAD content = [%s]\n", buf);
        if (strcmp(buf, "resolved by fake tool\n") != 0) {
            printf("FAIL: remote content unexpected\n");
            fail = 1;
        }
    }
    /* teammate's commit must survive in history */
    run_git("\"%s\" -C \"%s\" log --format=%%s > \"%s\\log.txt\"", GIT, work, root);
    {
        char p[4096];
        snprintf(p, sizeof(p), "%s\\log.txt", root);
        read_file(p, buf, sizeof(buf));
        printf("local log = [%s]\n", buf);
        if (strstr(buf, "teammate-edit") == NULL) {
            printf("FAIL: teammate commit lost\n");
            fail = 1;
        }
    }
    /* no leftover conflict markers or rebase state */
    run_git("\"%s\" -C \"%s\" status --porcelain > \"%s\\st.txt\"", GIT, work, root);
    {
        char p[4096];
        snprintf(p, sizeof(p), "%s\\st.txt", root);
        read_file(p, buf, sizeof(buf));
        printf("local status = [%s]\n", buf);
        if (strstr(buf, "UU") != NULL || strstr(buf, "rebase") != NULL) {
            printf("FAIL: conflict state remains\n");
            fail = 1;
        }
    }
    {
        char p[4096];
        snprintf(p, sizeof(p), "%s\\.git\\rebase-merge", work);
        if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) {
            printf("FAIL: rebase-merge dir still present\n");
            fail = 1;
        }
    }

    if (pClose) pClose(ctx);
    if (pUninit) pUninit(ctx);
    FreeLibrary(h);
    printf("RESULT=%s\n", fail ? "FAIL" : "PASS");
    return fail;
}
