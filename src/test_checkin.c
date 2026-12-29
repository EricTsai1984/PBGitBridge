/* Isolated end-to-end test for PBSCC-style Check In (commit + pull --rebase + push).
 * Uses a temporary bare remote + working clone under %TEMP%; never touches real repos. */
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

int main(int argc, char **argv)
{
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
    const char *utf8_comment = "PB9 中文注释测试";
    int fail = 0;

    if (argc > 1) strncpy(root, argv[1], sizeof(root) - 1);
    else snprintf(root, sizeof(root), "%s\\pb9_checkin_test", getenv("TEMP"));
    root[MAX_PATH - 1] = '\0';
    snprintf(remote, sizeof(remote), "%s\\remote.git", root);
    snprintf(work, sizeof(work), "%s\\work", root);
    snprintf(other, sizeof(other), "%s\\other", root);
    snprintf(ws, sizeof(ws), "%s\\ws_objects", work);
    snprintf(flat, sizeof(flat), "%s\\d_test_obj.srd", work);

    snprintf(cmd, sizeof(cmd), "rd /s /q \"%s\" >nul 2>&1", root);
    system(cmd);
    snprintf(cmd, sizeof(cmd), "mkdir \"%s\" >nul", root);
    system(cmd);
    run_git("\"%s\" init --bare -q \"%s\"", GIT, remote, NULL);
    run_git("\"%s\" clone -q \"%s\" \"%s\"", GIT, remote, work);
    run_git("\"%s\" -C \"%s\" config user.name tester", GIT, work, NULL);
    run_git("\"%s\" -C \"%s\" config user.email tester@example.com", GIT, work, NULL);
    snprintf(cmd, sizeof(cmd), "mkdir \"%s\" >nul", ws);
    system(cmd);
    snprintf(cmd, sizeof(cmd), "%s\\ws_objects\\d_test_obj.srd", work);
    write_file(cmd, "v1\n");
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
    printf("SccInitialize -> %ld caps=0x%lx\n", rc, caps);
    rc = pOpen(ctx, NULL, user, proj, ws, aux, NULL, NULL, 0);
    printf("SccOpenProject(%s) -> %ld\n", ws, rc);
    utf8_to_ansi(utf8_comment, comment_ansi, sizeof(comment_ansi));
    files[0] = flat;

    /* Case 1: simple check-in with PB9 flat export -> commit + push */
    write_file(flat, "v2 from PB9\n");
    rc = pCheckin(ctx, NULL, 1, files, comment_ansi, 0, NULL);
    printf("CASE1 SccCheckin -> %ld\n", rc);
    run_git("\"%s\" -C \"%s\" show HEAD:ws_objects/d_test_obj.srd > \"%s\\out1.txt\"", GIT, remote, root);
    snprintf(cmd, sizeof(cmd), "%s\\out1.txt", root);
    read_file(cmd, buf, sizeof(buf));
    printf("CASE1 remote HEAD content = [%s]\n", buf);
    if (strcmp(buf, "v2 from PB9\n") != 0) fail = 1;
    run_git("\"%s\" -C \"%s\" log -1 --format=%%s > \"%s\\msg1.txt\"", GIT, remote, root);
    snprintf(cmd, sizeof(cmd), "%s\\msg1.txt", root);
    read_file(cmd, buf, sizeof(buf));
    printf("CASE1 remote HEAD message = [%s]\n", buf);
    if (strstr(buf, "PB9") == NULL) fail = 1;

    /* Case 2: teammate pushed first -> pull --rebase --autostash + push */
    run_git("\"%s\" clone -q \"%s\" \"%s\"", GIT, remote, other);
    run_git("\"%s\" -C \"%s\" config user.name teammate", GIT, other, NULL);
    run_git("\"%s\" -C \"%s\" config user.email teammate@example.com", GIT, other, NULL);
    snprintf(cmd, sizeof(cmd), "%s\\ws_objects\\d_teammate.srf", other);
    write_file(cmd, "from teammate\n");
    run_git("\"%s\" -C \"%s\" add .", GIT, other, NULL);
    run_git("\"%s\" -C \"%s\" commit -q -m teammate", GIT, other, NULL);
    run_git("\"%s\" -C \"%s\" push -q origin HEAD", GIT, other, NULL);

    write_file(flat, "v3 from PB9 after teammate\n");
    rc = pCheckin(ctx, NULL, 1, files, comment_ansi, 0, NULL);
    printf("CASE2 SccCheckin (behind remote) -> %ld\n", rc);
    if (rc != SCC_OK) fail = 1;
    run_git("\"%s\" -C \"%s\" show HEAD:ws_objects/d_test_obj.srd > \"%s\\out2.txt\"", GIT, remote, root);
    snprintf(cmd, sizeof(cmd), "%s\\out2.txt", root);
    read_file(cmd, buf, sizeof(buf));
    printf("CASE2 remote HEAD content = [%s]\n", buf);
    if (strcmp(buf, "v3 from PB9 after teammate\n") != 0) fail = 1;
    run_git("\"%s\" -C \"%s\" show HEAD:ws_objects/d_teammate.srf > \"%s\\out3.txt\"", GIT, remote, root);
    snprintf(cmd, sizeof(cmd), "%s\\out3.txt", root);
    read_file(cmd, buf, sizeof(buf));
    printf("CASE2 teammate file preserved = [%s]\n", buf);
    if (strcmp(buf, "from teammate\n") != 0) fail = 1;
    run_git("\"%s\" -C \"%s\" status --porcelain > \"%s\\st.txt\"", GIT, work, root);
    snprintf(cmd, sizeof(cmd), "%s\\st.txt", root);
    read_file(cmd, buf, sizeof(buf));
    printf("CASE2 local status = [%s]\n", buf);

    if (pClose) pClose(ctx);
    if (pUninit) pUninit(ctx);
    FreeLibrary(h);
    printf("RESULT=%s\n", fail ? "FAIL" : "PASS");
    return fail;
}
