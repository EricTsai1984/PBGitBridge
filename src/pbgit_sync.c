/*
 * pb9_sync.c - PB9 Git Bridge automatic synchronizer (PBGitSync.exe)
 *
 * One-click chain:
 *   1. Wait for PowerBuilder 9 to close (PBL files are locked while PB9 runs,
 *      and PB9 caches loaded objects in memory; restarting is unavoidable).
 *   2. git pull (unless --no-pull)
 *   3. Restore the full PBG mapping table
 *   4. Incrementally compile ws_objects/*.sr* into PBL via pbgit_import.exe
 *      (ORCA), with crash-safe batching, crash-object exclusion and retry pass
 *   5. Reopen PB9 with the workspace (--reopen)
 *   6. Show a short summary
 *
 * Invoked automatically by PBGitBridge.dll on SccGet / SccRunScc, or directly
 * by double-clicking SyncFromGit.bat / PBGitSync.exe.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#define MAXP 2048
#define MAXOUT (2 * 1024 * 1024)

static char g_repo[MAXP]    = "E:\\MYREPO\\myproject";
static char g_proj[MAXP]    = "E:\\pb9src";
static char g_ws[MAXP]      = "E:\\pb9src\\ws_objects";
static char g_state[MAXP]   = "E:\\PBGitBridge\\import_state.txt";
static char g_faillog[MAXP] = "E:\\PBGitBridge\\import_failed.txt";
static char g_crashf[MAXP]  = "E:\\PBGitBridge\\import_exclude.txt";
static char g_donef[MAX_PATH];
static char g_pbw[MAXP]     = ""; /* auto: --pbw arg / SccOpenProject dir scan */
static char g_pb90[MAXP]    = ""; /* auto: registry / common roots / --pb90 arg */
static char g_importer[MAXP]= "E:\\PBGitBridge\\pbgit_import.exe";
static char g_git[MAXP]     = "E:\\Git\\mingw64\\libexec\\git-core\\git.exe";
static char g_cfg[MAXP]     = "E:\\PBGitBridge\\bridge.ini";

static char g_logpath[MAX_PATH];
static char g_outpath[MAX_PATH];
static char g_errpath[MAX_PATH];

static void slog(const char *fmt, ...)
{
    FILE *f;
    va_list ap;
    char buf[2048];
    SYSTEMTIME st;
    GetLocalTime(&st);
    snprintf(buf, sizeof(buf), "[%04d-%02d-%02d %02d:%02d:%02d] ",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    va_start(ap, fmt);
    vsnprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), fmt, ap);
    va_end(ap);
    strncat(buf, "\n", sizeof(buf) - strlen(buf) - 1);
    f = fopen(g_logpath, "ab");
    if (f) { fputs(buf, f); fclose(f); }
}

/* All Chinese text in this program is UTF-8; MessageBoxA would interpret it
 * as the local ANSI code page (GBK on Chinese Windows) and show mojibake. */
static int msgbox_u8(const char *u8, UINT type)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, u8, -1, NULL, 0);
    if (n > 0) {
        wchar_t *w = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
        if (w) {
            MultiByteToWideChar(CP_UTF8, 0, u8, -1, w, n);
            n = MessageBoxW(NULL, w, L"PB9 Git Bridge", type);
            free(w);
            return n;
        }
    }
    return MessageBoxA(NULL, u8, "PB9 Git Bridge", type);
}

static void set_cfg(char *dst, int sz, const char *val)
{
    if (val && *val) {
        strncpy(dst, val, sz - 1);
        dst[sz - 1] = '\0';
    }
}

static void load_config(void)
{
    FILE *f = fopen(g_cfg, "rb");
    char line[2048];
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        char *p = line, *eq, *v;
        size_t len;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == ';' || *p == '[') continue;
        eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        v = eq + 1;
        len = strlen(v);
        while (len > 0 && (v[len - 1] == '\r' || v[len - 1] == '\n')) v[--len] = '\0';
        while (*v == ' ' || *v == '\t') v++;
        if (_stricmp(p, "Repo") == 0) set_cfg(g_repo, MAXP, v);
        else if (_stricmp(p, "Project") == 0) set_cfg(g_proj, MAXP, v);
        else if (_stricmp(p, "WSObjects") == 0) set_cfg(g_ws, MAXP, v);
        else if (_stricmp(p, "StateFile") == 0) set_cfg(g_state, MAXP, v);
        else if (_stricmp(p, "PBW") == 0) set_cfg(g_pbw, MAXP, v);
        else if (_stricmp(p, "PB90") == 0) set_cfg(g_pb90, MAXP, v);
        else if (_stricmp(p, "Importer") == 0) set_cfg(g_importer, MAXP, v);
        else if (_stricmp(p, "GitExe") == 0) set_cfg(g_git, MAXP, v);
    }
    fclose(f);
}

/* Clean, predictable environment for child processes (see pb9git.c notes). */
static wchar_t *make_clean_env(void)
{
    static wchar_t env[16384];
    wchar_t tmppath[MAX_PATH], home[MAX_PATH];
    wchar_t *p = env;
    size_t left = sizeof(env) / sizeof(wchar_t);
    int n;
    GetTempPathW(MAX_PATH, tmppath);
    if (!GetEnvironmentVariableW(L"HOME", home, MAX_PATH))
        GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH);
#define ENV_ADD(...) do { \
    n = _snwprintf(p, left, __VA_ARGS__); \
    if (n <= 0 || (size_t)n >= left) return env; \
    p += n + 1; left -= (size_t)n + 1; \
} while (0)
    ENV_ADD(L"PATH=C:\\Windows\\system32;C:\\Windows;C:\\Windows\\system32\\wbem;E:\\Git\\bin");
    ENV_ADD(L"SystemRoot=C:\\Windows");
    ENV_ADD(L"WINDIR=C:\\Windows");
    ENV_ADD(L"COMSPEC=C:\\Windows\\system32\\cmd.exe");
    ENV_ADD(L"PATHEXT=.COM;.EXE;.BAT;.CMD");
    ENV_ADD(L"TEMP=%s", tmppath);
    ENV_ADD(L"TMP=%s", tmppath);
    if (home[0]) { ENV_ADD(L"HOME=%s", home); ENV_ADD(L"USERPROFILE=%s", home); }
    ENV_ADD(L"GIT_TERMINAL_PROMPT=0");
    ENV_ADD(L"LC_ALL=C");
#undef ENV_ADD
    *p = L'\0';
    return env;
}

/* Run a child process with clean env, breakaway from Job Object, output to files. */
static int run_child(const char *exe, const char *args,
                     const char *outfile, const char *errfile, DWORD timeout_ms)
{
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    HANDLE hOut = NULL, hErr = NULL, hNul = NULL;
    SECURITY_ATTRIBUTES sa;
    char cmdline[MAXP * 3];
    DWORD flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_BREAKAWAY_FROM_JOB;
    DWORD rc = 1;
    BOOL ok;

    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    hOut = CreateFileA(outfile, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    hErr = CreateFileA(errfile, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    hNul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       &sa, OPEN_EXISTING, 0, NULL);

    snprintf(cmdline, sizeof(cmdline), "\"%s\" %s", exe, args ? args : "");
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = hNul;
    si.hStdOutput = hOut ? hOut : hNul;
    si.hStdError = hErr ? hErr : hOut;

    memset(&pi, 0, sizeof(pi));
    ok = CreateProcessA(NULL, cmdline, NULL, NULL, TRUE, flags,
                        make_clean_env(), NULL, &si, &pi);
    if (!ok) {
        flags &= ~CREATE_BREAKAWAY_FROM_JOB;
        ok = CreateProcessA(NULL, cmdline, NULL, NULL, TRUE, flags,
                            make_clean_env(), NULL, &si, &pi);
    }
    if (hOut) CloseHandle(hOut);
    if (hErr) CloseHandle(hErr);
    if (hNul) CloseHandle(hNul);
    if (!ok) {
        slog("CreateProcess failed (%lu): %s %s", GetLastError(), exe, args ? args : "");
        return -1;
    }
    if (WaitForSingleObject(pi.hProcess, timeout_ms) == WAIT_TIMEOUT) {
        slog("TIMEOUT %lu ms: %s %s", timeout_ms, exe, args ? args : "");
        TerminateProcess(pi.hProcess, 1);
        rc = (DWORD)-1;
    } else {
        GetExitCodeProcess(pi.hProcess, &rc);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)rc;
}

static char *read_file_text(const char *path, int maxbytes)
{
    FILE *f = fopen(path, "rb");
    char *buf;
    long n;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    if (n > maxbytes) n = maxbytes;
    fseek(f, 0, SEEK_SET);
    buf = (char *)malloc((size_t)n + 1);
    if (!buf) { fclose(f); return NULL; }
    n = (long)fread(buf, 1, (size_t)n, f);
    buf[n] = '\0';
    fclose(f);
    return buf;
}

static void clear_file(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (f) fclose(f);
}

static int count_lines(const char *path)
{
    FILE *f = fopen(path, "rb");
    char buf[8192];
    int n = 0;
    size_t got;
    if (!f) return 0;
    while ((got = fread(buf, 1, sizeof(buf), f)) > 0) {
        size_t i;
        for (i = 0; i < got; i++) if (buf[i] == '\n') n++;
    }
    fclose(f);
    return n;
}

static int file_has_name(const char *path, const char *name)
{
    FILE *f = fopen(path, "rb");
    char line[1024];
    int found = 0;
    if (!f) return 0;
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n')) line[--len] = '\0';
        if (len && _stricmp(line, name) == 0) { found = 1; break; }
    }
    fclose(f);
    return found;
}

static void append_name_file(const char *path, const char *name)
{
    FILE *f;
    if (!name || !*name || file_has_name(path, name)) return;
    f = fopen(path, "ab");
    if (f) { fprintf(f, "%s\n", name); fclose(f); }
}

/* ---------- PB9 process management ---------- */
static int list_pb9_pids(DWORD *pids, int maxpids)
{
    HANDLE h = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32 pe;
    int n = 0;
    if (h == INVALID_HANDLE_VALUE) return 0;
    pe.dwSize = sizeof(pe);
    if (Process32First(h, &pe)) {
        do {
            if (_stricmp(pe.szExeFile, "pb90.exe") == 0 && n < maxpids)
                pids[n++] = pe.th32ProcessID;
        } while (Process32Next(h, &pe));
    }
    CloseHandle(h);
    return n;
}

typedef struct { DWORD *pids; int n; } WMCTX;
static BOOL CALLBACK close_pb9_window(HWND hwnd, LPARAM lp)
{
    WMCTX *c = (WMCTX *)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid) {
        int i;
        for (i = 0; i < c->n; i++) {
            if (c->pids[i] == pid) {
                if (IsWindowVisible(hwnd)) PostMessageA(hwnd, WM_CLOSE, 0, 0);
                return TRUE;
            }
        }
    }
    return TRUE;
}

static int wait_pb9_close(int interactive)
{
    DWORD pids[32];
    WMCTX ctx;
    int n, waited;
    char msg[1024];

    n = list_pb9_pids(pids, 32);
    if (!n) return 1;
    slog("PB90.EXE running (%d process(es)), asking to close", n);
    if (interactive) {
        snprintf(msg, sizeof(msg),
            "PB9 Git Bridge \xe8\x87\xaa\xe5\x8a\xa8\xe5\x90\x8c\xe6\xad\xa5\n\n"
            "\xe5\xb7\xb2\xe4\xbb\x8e Git \xe8\x8e\xb7\xe5\x8f\x96\xe6\x9c\x80\xe6\x96\xb0\xe4\xbb\xa3\xe7\xa0\x81\xe3\x80\x82\n"
            "\xe8\xa6\x81\xe6\x8a\x8a ws_objects \xe4\xb8\xad\xe7\x9a\x84\xe6\x96\xb0\xe4\xbb\xa3\xe7\xa0\x81\xe7\xbc\x96\xe8\xaf\x91\xe5\x9b\x9e PBL\xef\xbc\x8c"
            "\xe5\xbf\x85\xe9\xa1\xbb\xe5\x85\x88\xe5\x85\xb3\xe9\x97\xad PowerBuilder 9\xef\xbc\x88PBL \xe8\xa2\xab\xe5\x8d\xa0\xe7\x94\xa8\xe4\xb8\x94 PB9 \xe4\xbc\x9a\xe7\xbc\x93\xe5\xad\x98\xe6\x97\xa7\xe5\xaf\xb9\xe8\xb1\xa1\xef\xbc\x89\xe3\x80\x82\n\n"
            "\xe8\xaf\xb7\xe5\x85\x88\xe4\xbf\x9d\xe5\xad\x98\xe6\x9c\xaa\xe4\xbf\x9d\xe5\xad\x98\xe7\x9a\x84\xe4\xbf\xae\xe6\x94\xb9\xef\xbc\x8c\xe7\x84\x6e\xe5\x90\x8e\xe7\x82\xb9\xe3\x80\x90\xe7\xa1\xae\xe5\xae\x9a\xe3\x80\x91\xe8\x87\xaa\xe5\x8a\xa8\xe5\x85\xb3\xe9\x97\xad\xe5\xb9\xb6\xe5\xae\x8c\xe6\x88\x90\xe5\x90\x8c\xe6\xad\xa5\xef\xbc\x8c\xe5\x90\x8c\xe6\xad\xa5\xe5\x90\x8e\xe4\xbc\x9a\xe8\x87\xaa\xe5\x8a\xa8\xe9\x87\x8d\xe6\x96\xb0\xe6\x89\x93\xe5\xbc\x80\xe5\xb7\xa5\xe4\xbd\x9c\xe5\x8c\xba\xe3\x80\x82\n"
            "\xe7\x82\xb9\xe3\x80\x90\xe5\x8f\x96\xe6\xb6\x88\xe3\x80\x91\xe6\x94\xbe\xe5\xbc\x83\xe6\x9c\xac\xe6\xac\xa1\xe8\x87\xaa\xe5\x8a\xa8\xe5\xaf\xbc\xe5\x85\xa5\xe3\x80\x82");
        if (msgbox_u8(msg, MB_OKCANCEL | MB_ICONINFORMATION) == IDCANCEL) {
            slog("user canceled auto import");
            return 0;
        }
    }
    ctx.pids = pids; ctx.n = n;
    EnumWindows(close_pb9_window, (LPARAM)&ctx);
    for (waited = 0; waited < 60; waited++) {
        if (list_pb9_pids(pids, 32) == 0) return 1;
        Sleep(1000);
    }
    slog("WM_CLOSE did not exit PB9 within 60s; running graceful taskkill");
    run_child("C:\\Windows\\System32\\taskkill.exe", "/IM PB90.EXE",
              g_outpath, g_errpath, 20000);
    for (waited = 0; waited < 20; waited++) {
        if (list_pb9_pids(pids, 32) == 0) return 1;
        Sleep(1000);
    }
    if (interactive) {
        msgbox_u8(
            "PB9 \xe4\xbb\x8d\xe6\x9c\xaa\xe9\x80\x80\xe5\x87\xba\xe3\x80\x82\xe8\xaf\xb7\xe5\x85\x88\xe4\xbf\x9d\xe5\xad\x98\xe5\xb9\xb6\xe6\x89\x8b\xe5\x8a\xa8\xe5\x85\xb3\xe9\x97\xad PB9\xef\xbc\x8c\xe7\x84\x6e\xe5\x90\x8e\xe7\x82\xb9\xe3\x80\x90\xe7\xa1\xae\xe5\xae\x9a\xe3\x80\x91\xe7\xbb\xa7\xe7\xbb\xad\xe3\x80\x82",
            MB_OK | MB_ICONWARNING);
        for (waited = 0; waited < 180; waited++) {
            if (list_pb9_pids(pids, 32) == 0) return 1;
            Sleep(1000);
        }
    }
    slog("ERROR: PB90.EXE still running, aborting PBL import (no force kill)");
    return -1;
}

/* PB90.EXE auto-detect: Sybase install registry Location value, then common
 * roots. The sync exe is 32-bit, so HKLM\SOFTWARE\Sybase reads are
 * WOW64-redirected into WOW6432Node where the installer writes. */
static int autodetect_pb90(void)
{
    HKEY hk;
    LONG rc;
    char loc[MAXP], p[MAXP];
    DWORD type, sz;
    static const REGSAM views[] = { KEY_READ, KEY_READ | KEY_WOW64_64KEY };
    static const char *roots[] = { "E:\\Sybase", "D:\\Sybase", "C:\\Sybase",
        "C:\\Program Files (x86)\\Sybase", "C:\\Program Files\\Sybase" };
    int v, k;
    if (g_pb90[0]) return 1;
    for (v = 0; v < 2; v++) {
        rc = RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                           "SOFTWARE\\Sybase\\PowerBuilder\\9.0", 0, views[v], &hk);
        if (rc != ERROR_SUCCESS) continue;
        sz = sizeof(loc);
        rc = RegQueryValueExA(hk, "Location", NULL, &type, (BYTE *)loc, &sz);
        RegCloseKey(hk);
        if (rc == ERROR_SUCCESS && type == REG_SZ && loc[0]) {
            snprintf(p, sizeof(p), "%s\\PowerBuilder 9.0\\PB90.EXE", loc);
            if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) {
                snprintf(g_pb90, sizeof(g_pb90), "%s", p);
                slog("auto-detect pb90 (registry): %s", g_pb90);
                return 1;
            }
        }
    }
    for (k = 0; k < 5; k++) {
        snprintf(p, sizeof(p), "%s\\PowerBuilder 9.0\\PB90.EXE", roots[k]);
        if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) {
            snprintf(g_pb90, sizeof(g_pb90), "%s", p);
            slog("auto-detect pb90 (path): %s", g_pb90);
            return 1;
        }
    }
    return 0;
}

static void launch_pb9(void)
{
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    char cmdline[MAXP * 2];
    if (!g_pb90[0] && !autodetect_pb90()) {
        slog("skip reopen: PB90.EXE not found (set PB90= in bridge.ini)");
        return;
    }
    if (!g_pbw[0]) {
        slog("skip reopen: no .pbw known (set PBW= in bridge.ini)");
        return;
    }
    if (GetFileAttributesA(g_pb90) == INVALID_FILE_ATTRIBUTES) return;
    snprintf(cmdline, sizeof(cmdline), "\"%s\" \"%s\"", g_pb90, g_pbw);
    memset(&si, 0, sizeof(si)); si.cb = sizeof(si);
    memset(&pi, 0, sizeof(pi));
    if (CreateProcessA(NULL, cmdline, NULL, NULL, FALSE,
                       DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP,
                       NULL, NULL, &si, &pi)) {
        slog("reopened PB9: %s", cmdline);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    } else {
        slog("reopen PB9 failed %lu", GetLastError());
    }
}

static void build_import_args(char *buf, int sz, const char *extra)
{
    snprintf(buf, sz,
        "\"%s\" \"%s\" --state \"%s\" --exclude \"%s\" --exclude \"%s\" %s",
        g_proj, g_ws, g_state, g_crashf, g_donef, extra ? extra : "");
}

static int parse_selected(const char *text)
{
    char *p;
    int n = 0;
    if (!text) return -1;
    p = strstr(text, "selected ");
    if (p) sscanf(p + 9, "%d", &n);
    return n;
}

/* first object name from --dry output (for crash exclusion) */
static char *first_dry_name(const char *text, char *out, int sz)
{
    const char *p = text;
    out[0] = '\0';
    if (!text) return out;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len > 3 && p[0] == ' ' && p[1] == ' ') {
            const char *q = p + 2;
            const char *arrow = strstr(q, " -> ");
            if (arrow && (size_t)(arrow - q) < sz) {
                memcpy(out, q, (size_t)(arrow - q));
                out[arrow - q] = '\0';
                return out;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    return out;
}

/* parse "[FAIL k] name -> ..." from importer stderr */
static int collect_fail_names(const char *err, const char *donef,
                              char *faillist, int faillist_sz)
{
    const char *p = err;
    int n = 0;
    if (!err) return 0;
    while ((p = strstr(p, "[FAIL ")) != NULL) {
        const char *sp = strchr(p + 6, ']');
        const char *arr = strchr(p, ' ');
        if (sp && arr && arr < sp) {
            const char *name = sp + 1;
            const char *arrow = strstr(name, " -> ");
            if (arrow && (size_t)(arrow - name) < 200) {
                char tmp[256];
                size_t l = (size_t)(arrow - name);
                memcpy(tmp, name, l); tmp[l] = '\0';
                append_name_file(donef, tmp);
                if (!file_has_name(faillist, tmp)) {
                    if (strlen(faillist) + l + 2 < (size_t)faillist_sz) {
                        strcat(faillist, tmp);
                        strcat(faillist, "\n");
                    }
                }
                n++;
            }
        }
        p += 6;
    }
    return n;
}

int main(int argc, char **argv)
{
    int no_pull = 0, reopen = 0, interactive = 1, quiet = 0, check = 0;
    int i, rc, batch, round, state_before, state_after;
    char args[MAXP * 4], first[512], faillist[65536], msg[2048];
    char *text;

    GetTempPathA(MAX_PATH, g_logpath); strncat(g_logpath, "pb9git_sync.log", MAX_PATH - strlen(g_logpath) - 1);
    GetTempPathA(MAX_PATH, g_outpath); strncat(g_outpath, "pb9git_sync_out.txt", MAX_PATH - strlen(g_outpath) - 1);
    GetTempPathA(MAX_PATH, g_errpath); strncat(g_errpath, "pb9git_sync_err.txt", MAX_PATH - strlen(g_errpath) - 1);
    GetTempPathA(MAX_PATH, g_donef);  strncat(g_donef, "pb9git_sync_done.txt", MAX_PATH - strlen(g_donef) - 1);
    load_config();
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-pull") == 0) no_pull = 1;
        else if (strcmp(argv[i], "--reopen") == 0) reopen = 1;
        else if (strcmp(argv[i], "--quiet") == 0) { quiet = 1; interactive = 0; }
        else if (strcmp(argv[i], "--auto") == 0) interactive = 1;
        else if (strcmp(argv[i], "--check") == 0) check = 1;
        else if (i + 1 < argc && strcmp(argv[i], "--pbw") == 0) {
            snprintf(g_pbw, sizeof(g_pbw), "%s", argv[++i]);
        }
        else if (i + 1 < argc && strcmp(argv[i], "--pb90") == 0) {
            snprintf(g_pb90, sizeof(g_pb90), "%s", argv[++i]);
        }
    }
    if (check) {
        int remaining;
        build_import_args(args, sizeof(args), "--dry");
        rc = run_child(g_importer, args, g_outpath, g_errpath, 120000);
        text = read_file_text(g_outpath, MAXOUT);
        remaining = parse_selected(text);
        free(text);
        printf("PBGitBridge check: repo=%s project=%s state=%s\n", g_repo, g_proj, g_state);
        printf("importer=%s rc=%d pending_objects=%d\n", g_importer, rc, remaining);
        return rc == 0 ? 0 : 1;
    }
    slog("=== PBGitSync start (interactive=%d no_pull=%d reopen=%d) ===", interactive, no_pull, reopen);
    state_before = count_lines(g_state);
    faillist[0] = '\0';

    if (!no_pull) {
        snprintf(args, sizeof(args), "-C \"%s\" pull", g_repo);
        slog("git pull: %s", args);
        rc = run_child(g_git, args, g_outpath, g_errpath, 180000);
        text = read_file_text(g_outpath, 65536);
        slog("git pull rc=%d out=%s", rc, text ? text : "");
        free(text);
        if (rc != 0) {
            text = read_file_text(g_errpath, 65536);
            slog("git pull stderr=%s", text ? text : "");
            free(text);
            if (interactive)
                msgbox_u8("git pull \xe5\xa4\xb1\xe8\xb4\xa5\xef\xbc\x8c\xe8\xaf\xb7\xe6\xa3\x80\xe6\x9f\xa5\xe7\xbd\x91\xe7\xbb\x9c\xe6\x88\x96 Git \xe9\x85\x8d\xe7\xbd\xae\xe3\x80\x82\xe8\xaf\xa6\xe6\x83\x85\xe8\xa7\x81 %TEMP%\\pb9git_sync.log",
                          MB_OK | MB_ICONERROR);
            return 1;
        }
    }

    /* PB9 must be closed before ORCA writes the PBLs */
    {
        int wrc = wait_pb9_close(interactive);
        if (wrc == 0) { slog("aborted by user"); return 0; }
        if (wrc < 0) {
            if (interactive) msgbox_u8("PB9 \xe6\x9c\xaa\xe5\x85\xb3\xe9\x97\xad\xef\xbc\x8cPBL \xe5\xaf\xbc\xe5\x85\xa5\xe5\xb7\xb2\xe4\xb8\xad\xe6\xad\xa2\xe3\x80\x82",
                                       MB_OK | MB_ICONERROR);
            return 2;
        }
    }

    /* Restore full PBG mapping table from ws_objects */
    {
        char src[MAXP], dst[MAXP];
        snprintf(src, sizeof(src), "%s\\demoapp.pbg", g_ws);
        snprintf(dst, sizeof(dst), "%s\\demoapp.pbg", g_proj);
        if (GetFileAttributesA(src) != INVALID_FILE_ATTRIBUTES) {
            CopyFileA(src, dst, FALSE);
            slog("restored PBG: %s -> %s", src, dst);
        }
    }

    /* Import changed objects in crash-safe batches; retry failed objects once */
    batch = 128;
    for (round = 0; round < 3; round++) {
        int iter;
        int round_fails = 0;
        clear_file(g_donef);
        for (iter = 0; iter < 400; iter++) {
            int remaining, ok = 0, fail = 0, skipped = 0, done;
            char extra[128];
            char *err;

            build_import_args(args, sizeof(args), "--dry");
            rc = run_child(g_importer, args, g_outpath, g_errpath, 120000);
            text = read_file_text(g_outpath, MAXOUT);
            remaining = parse_selected(text);
            free(text);
            if (rc != 0 || remaining <= 0) break;

            snprintf(extra, sizeof(extra), "--limit %d", batch);
            build_import_args(args, sizeof(args), extra);
            rc = run_child(g_importer, args, g_outpath, g_errpath, 300000);
            text = read_file_text(g_outpath, MAXOUT);
            err = read_file_text(g_errpath, MAXOUT);
            {
                char *fp = text ? strstr(text, "DONE: ok=") : NULL;
                if (fp) sscanf(fp, "DONE: ok=%d fail=%d skipped=%d",
                               &ok, &fail, &skipped);
                collect_fail_names(err, g_donef, faillist, sizeof(faillist));
            }
            free(text);
            free(err);

            if (rc != 0 && rc != 4) {
                /* ORCA crashed mid-batch: exclude the first remaining object */
                build_import_args(args, sizeof(args), "--dry");
                run_child(g_importer, args, g_outpath, g_errpath, 120000);
                text = read_file_text(g_outpath, MAXOUT);
                first_dry_name(text, first, sizeof(first));
                free(text);
                slog("ORCA abnormal rc=%d batch=%d; excluding [%s]", rc, batch, first);
                if (*first) {
                    append_name_file(g_crashf, first);
                    append_name_file(g_donef, first);
                }
                if (batch > 1) batch /= 2;
                continue;
            }
            done = ok + fail + skipped;
            slog("round=%d iter=%d remaining=%d batch=%d ok=%d fail=%d skipped=%d",
                 round, iter, remaining, batch, ok, fail, skipped);
            if (done <= 0) break;
            round_fails += fail;
            if (fail == 0 && batch < 256) batch *= 2;
            if (ok == 0 && fail == 0) break;
        }
        if (round_fails == 0) break;
    }

    state_after = count_lines(g_state);
    {
        int final_fail = 0;
        build_import_args(args, sizeof(args), "--dry");
        rc = run_child(g_importer, args, g_outpath, g_errpath, 120000);
        text = read_file_text(g_outpath, MAXOUT);
        final_fail = parse_selected(text);
        free(text);
        slog("final unresolved objects = %d (newly imported = %d)",
             final_fail, state_after - state_before);
        {
            FILE *f = fopen(g_faillog, "wb");
            if (f) { fputs(faillist, f); fclose(f); }
        }
        {
            FILE *f = fopen("E:\\PBGitBridge\\sync_last.txt", "wb");
            if (f) {
                SYSTEMTIME st; GetLocalTime(&st);
                fprintf(f, "time=%04d-%02d-%02d %02d:%02d:%02d\n",
                        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
                fprintf(f, "imported=%d unresolved=%d\n",
                        state_after - state_before, final_fail < 0 ? 0 : final_fail);
                fprintf(f, "log=%s\nfailed_list=%s\n", g_logpath, g_faillog);
                fclose(f);
            }
        }
        if (reopen) launch_pb9();
        if (!quiet) {
            snprintf(msg, sizeof(msg),
                "PB9 Git Bridge \xe5\x90\x8c\xe6\xad\xa5\xe5\xae\x8c\xe6\x88\x90\n\n"
                "\xe6\x9c\xac\xe6\xac\xa1\xe6\x96\xb0\xe5\xaf\xbc\xe5\x85\xa5 PBL: %d \xe4\xb8\xaa\xe5\xaf\xb9\xe8\xb1\xa1\n"
                "\xe4\xbe\x9d\xe7\x95\x99\xe7\xbc\x96\xe8\xaf\x91\xe5\xa4\xb1\xe8\xb4\xa5: %d \xe4\xb8\xaa\n\n"
                "\xe8\xaf\xa6\xe6\x83\x85\xe8\xa7\x81 %s",
                state_after - state_before, final_fail < 0 ? 0 : final_fail, g_faillog);
            msgbox_u8(msg,
                      final_fail > 0 ? MB_OK | MB_ICONWARNING : MB_OK | MB_ICONINFORMATION);
        }
    }
    slog("=== PBGitSync done ===");
    return 0;
}
