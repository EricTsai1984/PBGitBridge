#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static wchar_t *make_env(void)
{
    static wchar_t env[8192];
    wchar_t *p = env;
#define ADD(s) do { wcscpy(p, s); p += wcslen(p) + 1; } while (0)
    ADD(L"PATH=C:\\Windows\\system32;C:\\Windows;C:\\Windows\\system32\\wbem;E:\\Git\\bin");
    ADD(L"SystemRoot=C:\\Windows");
    ADD(L"WINDIR=C:\\Windows");
    ADD(L"COMSPEC=C:\\Windows\\system32\\cmd.exe");
    ADD(L"PATHEXT=.COM;.EXE;.BAT;.CMD");
    ADD(L"TEMP=C:\\Users\\username\\AppData\\Local\\Temp");
    ADD(L"TMP=C:\\Users\\username\\AppData\\Local\\Temp");
    ADD(L"HOME=C:\\Users\\username");
    ADD(L"USERPROFILE=C:\\Users\\username");
    ADD(L"GIT_TERMINAL_PROMPT=0");
    ADD(L"LC_ALL=C");
#undef ADD
    *p = L'\0';
    return env;
}

int main(int argc, char **argv)
{
    int mode = argc > 1 ? atoi(argv[1]) : 0;
    int i;
    wchar_t cmdline[2048];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    SECURITY_ATTRIBUTES sa;
    HANDLE hOutR, hOutW, hErr, hNul;
    DWORD flags, rc = 999;
    BOOL inherit;
    char buf[4096];
    DWORD got;

    for (i = 0; i < 5; i++) {
        memset(&sa, 0, sizeof(sa)); sa.nLength = sizeof(sa); sa.bInheritHandle = TRUE;
        CreatePipe(&hOutR, &hOutW, &sa, 0);
        SetHandleInformation(hOutR, HANDLE_FLAG_INHERIT, 0);
        hErr = CreateFileW(L"C:\\Users\\username\\AppData\\Local\\Temp\\diag_stderr.txt",
                           GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        hNul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           &sa, OPEN_EXISTING, 0, NULL);
        wcscpy(cmdline, L"\"E:\\Git\\mingw64\\libexec\\git-core\\git.exe\" -C \"E:/MYREPO/myproject\" -c core.quotepath=false status --porcelain -z --untracked-files=no");
        memset(&si, 0, sizeof(si)); si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = hNul; si.hStdOutput = hOutW;
        si.hStdError = (mode == 5) ? hOutW : hErr;
        inherit = (mode == 2 || mode == 3) ? FALSE : TRUE;
        flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT;
        if (mode != 1 && mode != 3 && mode != 4) flags |= CREATE_BREAKAWAY_FROM_JOB;
        memset(&pi, 0, sizeof(pi));
        if (!CreateProcessW(NULL, cmdline, NULL, NULL, inherit, flags,
                            make_env(), NULL, &si, &pi)) {
            printf("mode=%d iter=%d CreateProcess FAILED %lu\n", mode, i, GetLastError());
            return 1;
        }
        CloseHandle(hOutW); CloseHandle(hErr); CloseHandle(hNul);
        got = 0;
        ReadFile(hOutR, buf, sizeof(buf) - 1, &got, NULL);
        buf[got] = 0;
        WaitForSingleObject(pi.hProcess, 15000);
        GetExitCodeProcess(pi.hProcess, &rc);
        CloseHandle(hOutR); CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        printf("mode=%d iter=%d rc=%lu outlen=%lu\n", mode, i, rc, got);
        fflush(stdout);
    }
    return 0;
}
