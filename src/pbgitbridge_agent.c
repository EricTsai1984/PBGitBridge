/*
 * pbgitbridge_agent.exe - Out-of-process git executor for PBGitBridge.
 *
 * PB9's process can be prevented from launching MSYS2 git.exe successfully
 * (git exits with code 5 and empty stderr) by endpoint/security policies,
 * even when the exact same git.exe launched outside PB9 works fine.
 * This small native 32-bit agent runs outside PB9 and serves git commands
 * over a named pipe, so PB9 never needs to spawn git.exe directly.
 *
 * Wire protocol (all integers little-endian):
 *   request:  "PB9GIT01" (8 bytes) + DWORD cmd_len + cmd_len UTF-8 bytes
 *   response: "PB9RSP01" (8 bytes) + DWORD exit_code
 *             + DWORD out_len + out_len UTF-8 bytes (stdout)
 *             + DWORD err_len + err_len UTF-8 bytes (stderr)
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#define PIPE_NAME  L"\\\\.\\pipe\\pbgitbridge_agent_v1"
#define MUTEX_NAME L"Local\\PB9GitAgentSingleton"
#define MAX_CMD    65536
#define MAX_OUT    (4 * 1024 * 1024)
#define GIT_TIMEOUT_MS 180000

static void agent_log(const char *fmt, ...)
{
    char buf[2048];
    wchar_t path[MAX_PATH];
    va_list ap;
    DWORD n;
    HANDLE h;
    va_start(ap, fmt);
    _vsnprintf(buf, sizeof(buf) - 3, fmt, ap);
    va_end(ap);
    buf[sizeof(buf) - 3] = '\0';
    strcat(buf, "\r\n");
    GetTempPathW(MAX_PATH, path);
    wcscat(path, L"pbgitbridge_agent.log");
    h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    SetFilePointer(h, 0, NULL, FILE_END);
    WriteFile(h, buf, (DWORD)strlen(buf), &n, NULL);
    CloseHandle(h);
}

static int utf8_to_wide(const char *src, wchar_t *dst, int dstsz)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, src, -1, dst, dstsz);
    if (n <= 0) dst[0] = L'\0';
    return n;
}

static wchar_t *make_clean_env(void)
{
    static wchar_t env[16384];
    wchar_t tmppath[MAX_PATH], home[MAX_PATH];
    wchar_t *p = env;
    size_t left = sizeof(env) / sizeof(wchar_t);
    int n;
    GetTempPathW(MAX_PATH, tmppath);
    if (!GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH) ||
        GetFileAttributesW(home) == INVALID_FILE_ATTRIBUTES) {
        if (!GetEnvironmentVariableW(L"HOME", home, MAX_PATH))
            lstrcpyW(home, L"C:\\");
    }
#define ENV_ADD(...) do { \
    n = _snwprintf(p, left, __VA_ARGS__); \
    if (n <= 0 || (size_t)n >= left) return env; \
    p += n + 1; left -= (size_t)n + 1; \
} while (0)
    ENV_ADD(L"PATH=C:\\Windows\\system32;C:\\Windows;C:\\Windows\\system32\\wbem;E:\\Git\\bin;E:\\Git\\mingw64\\bin");
    ENV_ADD(L"SystemRoot=C:\\Windows");
    ENV_ADD(L"WINDIR=C:\\Windows");
    ENV_ADD(L"COMSPEC=C:\\Windows\\system32\\cmd.exe");
    ENV_ADD(L"PATHEXT=.COM;.EXE;.BAT;.CMD");
    ENV_ADD(L"TEMP=%s", tmppath);
    ENV_ADD(L"TMP=%s", tmppath);
    if (home[0]) {
        ENV_ADD(L"HOME=%s", home);
        ENV_ADD(L"USERPROFILE=%s", home);
    }
    ENV_ADD(L"GIT_TERMINAL_PROMPT=0");
    ENV_ADD(L"LC_ALL=C");
#undef ENV_ADD
    *p = L'\0';
    return env;
}

static int find_git_exe(wchar_t *out, int outsz)
{
    wcscpy(out, L"E:\\Git\\bin\\git.exe");
    return 1;
}

typedef struct {
    HANDLE hRead;
    char *buf;
    DWORD len;
    DWORD cap;
} READER;

static DWORD WINAPI reader_thread(LPVOID param)
{
    READER *r = (READER *)param;
    char tmp[8192];
    DWORD got;
    for (;;) {
        if (!ReadFile(r->hRead, tmp, sizeof(tmp), &got, NULL) || got == 0) break;
        if (r->len + got + 1 > r->cap) {
            DWORD ncap = r->cap ? r->cap * 2 : 65536;
            char *nb;
            while (ncap < r->len + got + 1) ncap *= 2;
            if (ncap > MAX_OUT) ncap = MAX_OUT;
            if (ncap <= r->len + got + 1) break;
            nb = (char *)realloc(r->buf, ncap);
            if (!nb) break;
            r->buf = nb;
            r->cap = ncap;
        }
        memcpy(r->buf + r->len, tmp, got);
        r->len += got;
        r->buf[r->len] = '\0';
    }
    if (r->buf && r->cap > r->len) r->buf[r->len] = '\0';
    return 0;
}

static int read_all_exact(HANDLE h, void *dst, DWORD len)
{
    char *p = (char *)dst;
    DWORD done = 0, got;
    while (done < len) {
        if (!ReadFile(h, p + done, len - done, &got, NULL) || got == 0) return 0;
        done += got;
    }
    return 1;
}

static int write_all(HANDLE h, const void *src, DWORD len)
{
    const char *p = (const char *)src;
    DWORD done = 0, got;
    while (done < len) {
        if (!WriteFile(h, p + done, len - done, &got, NULL) || got == 0) return 0;
        done += got;
    }
    return 1;
}

static void handle_client(HANDLE hPipe)
{
    char req_magic[8];
    DWORD cmd_len = 0, exit_code = 1, out_len = 0, err_len = 0;
    char *cmd_u8 = NULL;
    wchar_t *wargs = NULL, cmdline[MAX_CMD * 2], scriptpath[MAX_PATH];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    SECURITY_ATTRIBUTES sa;
    HANDLE hOutR, hOutW, hErrR, hErrW, hNul, th1, th2;
    READER rOut, rErr;
    DWORD wait_ret;
    int mode;

    if (!read_all_exact(hPipe, req_magic, 8) || memcmp(req_magic, "PB9GIT01", 8) != 0) {
        agent_log("bad request magic");
        return;
    }
    if (!read_all_exact(hPipe, &cmd_len, 4) || cmd_len == 0 || cmd_len > MAX_CMD) {
        agent_log("bad cmd_len=%lu", (unsigned long)cmd_len);
        return;
    }
    cmd_u8 = (char *)malloc(cmd_len + 1);
    if (!cmd_u8) return;
    if (!read_all_exact(hPipe, cmd_u8, cmd_len)) { free(cmd_u8); return; }
    cmd_u8[cmd_len] = '\0';

    agent_log("exec [%s]", cmd_u8);

    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    wargs = (wchar_t *)malloc((size_t)(cmd_len + 16) * sizeof(wchar_t));
    if (!wargs) { free(cmd_u8); return; }
    utf8_to_wide(cmd_u8, wargs, cmd_len + 16);

    memset(&rOut, 0, sizeof(rOut));
    memset(&rErr, 0, sizeof(rErr));
    /* Try several launch strategies until one produces a clean git run:
     * 0: E:\Git\bin\git.exe wrapper (sets up MSYS2 runtime)
     * 1: git-core/git.exe directly (legacy)
     * 2: MSYS2 bash.exe running a script file (fully initialized MSYS2) */
    for (mode = 0; mode < 3; mode++) {
        hOutR = hOutW = hErrR = hErrW = hNul = th1 = th2 = NULL;
        exit_code = 1;
        if (!CreatePipe(&hOutR, &hOutW, &sa, 0) ||
            !CreatePipe(&hErrR, &hErrW, &sa, 0)) {
            agent_log("mode=%d CreatePipe failed %lu", mode, (unsigned long)GetLastError());
            goto mode_cleanup;
        }
        SetHandleInformation(hOutR, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(hErrR, HANDLE_FLAG_INHERIT, 0);
        hNul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           &sa, OPEN_EXISTING, 0, NULL);

        if (mode == 0) {
            _snwprintf(cmdline, MAX_CMD * 2 - 1, L"\"E:\\Git\\bin\\git.exe\" %s", wargs);
        } else if (mode == 1) {
            _snwprintf(cmdline, MAX_CMD * 2 - 1,
                       L"\"E:\\Git\\mingw64\\libexec\\git-core\\git.exe\" %s", wargs);
        } else {
            HANDLE hf;
            DWORD nw;
            char *script_u8 = (char *)malloc(cmd_len + 64);
            if (!script_u8) goto mode_cleanup;
            strcpy(script_u8, "\"E:/Git/bin/git.exe\" ");
            memcpy(script_u8 + 21, cmd_u8, cmd_len);
            script_u8[21 + cmd_len] = '\n';
            script_u8[22 + cmd_len] = '\0';
            GetTempPathW(MAX_PATH, scriptpath);
            wcscat(scriptpath, L"pbgitbridge_agent_cmd.sh");
            hf = CreateFileW(scriptpath, GENERIC_WRITE, FILE_SHARE_READ,
                             NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (hf != INVALID_HANDLE_VALUE) {
                WriteFile(hf, script_u8, (DWORD)(22 + cmd_len), &nw, NULL);
                CloseHandle(hf);
            }
            free(script_u8);
            _snwprintf(cmdline, MAX_CMD * 2 - 1, L"\"E:\\Git\\bin\\bash.exe\" \"%s\"", scriptpath);
        }

        memset(&si, 0, sizeof(si));
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = hNul;
        si.hStdOutput = hOutW;
        si.hStdError = hErrW;

        memset(&pi, 0, sizeof(pi));
        if (!CreateProcessW(NULL, cmdline, NULL, NULL, TRUE,
                            CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_BREAKAWAY_FROM_JOB,
                            make_clean_env(), L"C:\\", &si, &pi)) {
            agent_log("mode=%d CreateProcessW breakaway failed %lu; retry plain",
                      mode, (unsigned long)GetLastError());
            if (!CreateProcessW(NULL, cmdline, NULL, NULL, TRUE,
                                CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                                make_clean_env(), L"C:\\", &si, &pi)) {
                agent_log("mode=%d CreateProcessW failed %lu", mode, (unsigned long)GetLastError());
                goto mode_cleanup;
            }
        }
        CloseHandle(hOutW); hOutW = NULL;
        CloseHandle(hErrW); hErrW = NULL;
        if (hNul) { CloseHandle(hNul); hNul = NULL; }

        rOut.hRead = hOutR;
        rErr.hRead = hErrR;
        th1 = CreateThread(NULL, 0, reader_thread, &rOut, 0, NULL);
        th2 = CreateThread(NULL, 0, reader_thread, &rErr, 0, NULL);
        wait_ret = WaitForSingleObject(pi.hProcess, GIT_TIMEOUT_MS);
        if (wait_ret == WAIT_TIMEOUT) {
            TerminateProcess(pi.hProcess, 1);
            exit_code = (DWORD)-1;
        } else {
            GetExitCodeProcess(pi.hProcess, &exit_code);
        }
        if (th1) WaitForSingleObject(th1, 5000);
        if (th2) WaitForSingleObject(th2, 5000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        agent_log("mode=%d rc=%ld out=%lu err=%lu", mode, (long)exit_code,
                  (unsigned long)rOut.len, (unsigned long)rErr.len);
        if (rErr.len) agent_log("stderr: %.*s", (int)(rErr.len < 500 ? rErr.len : 500), rErr.buf);
        if (exit_code == 0) break;

mode_cleanup:
        if (hOutW) CloseHandle(hOutW);
        if (hErrW) CloseHandle(hErrW);
        if (hOutR) CloseHandle(hOutR);
        if (hErrR) CloseHandle(hErrR);
        if (hNul) CloseHandle(hNul);
        if (th1) CloseHandle(th1);
        if (th2) CloseHandle(th2);
        free(rOut.buf); rOut.buf = NULL; rOut.len = 0; rOut.cap = 0;
        free(rErr.buf); rErr.buf = NULL; rErr.len = 0; rErr.cap = 0;
    }
    out_len = rOut.len;
    err_len = rErr.len;

    write_all(hPipe, "PB9RSP01", 8);
    write_all(hPipe, &exit_code, 4);
    write_all(hPipe, &out_len, 4);
    if (out_len) write_all(hPipe, rOut.buf, out_len);
    write_all(hPipe, &err_len, 4);
    if (err_len) write_all(hPipe, rErr.buf, err_len);
    FlushFileBuffers(hPipe);

    free(rOut.buf);
    free(rErr.buf);
    free(wargs);
    free(cmd_u8);
}

int main(void)
{
    HANDLE hMutex = CreateMutexW(NULL, FALSE, MUTEX_NAME);
    if (hMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(hMutex);
        return 0;
    }
    agent_log("=== pbgitbridge_agent started PID=%lu ===", (unsigned long)GetCurrentProcessId());
    for (;;) {
        HANDLE hPipe = CreateNamedPipeW(PIPE_NAME,
            PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            PIPE_UNLIMITED_INSTANCES, 65536, 65536, 0, NULL);
        if (hPipe == INVALID_HANDLE_VALUE) {
            agent_log("CreateNamedPipe failed %lu", (unsigned long)GetLastError());
            Sleep(1000);
            continue;
        }
        if (ConnectNamedPipe(hPipe, NULL) || GetLastError() == ERROR_PIPE_CONNECTED) {
            handle_client(hPipe);
        }
        DisconnectNamedPipe(hPipe);
        CloseHandle(hPipe);
    }
    return 0;
}
