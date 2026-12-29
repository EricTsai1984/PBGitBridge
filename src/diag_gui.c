#include <windows.h>
#include <stdio.h>
#include <wchar.h>

static void test_run(int use_nul_stdin, const char *tag)
{
    wchar_t cmdline[4096];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    SECURITY_ATTRIBUTES sa;
    HANDLE hOutR = NULL, hOutW = NULL, hNul = NULL;
    DWORD got = 0, total = 0, exit_code = 1;
    char buf[4096];
    FILE *f = fopen("C:\\Users\\username\\AppData\\Local\\Temp\\pb9_diag_gui.txt", "a");

    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    CreatePipe(&hOutR, &hOutW, &sa, 0);
    SetHandleInformation(hOutR, HANDLE_FLAG_INHERIT, 0);

    if (use_nul_stdin) {
        sa.bInheritHandle = TRUE;
        hNul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           &sa, OPEN_EXISTING, 0, NULL);
    }

    swprintf(cmdline, 4096,
        L"\"E:\\Git\\bin\\git.exe\" -C \"E:/MYREPO/myproject\" -c core.quotepath=false ls-files -z");
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = hNul;
    si.hStdOutput = hOutW;
    si.hStdError = hOutW;

    if (!CreateProcessW(NULL, cmdline, NULL, NULL, TRUE, CREATE_NO_WINDOW,
                        NULL, NULL, &si, &pi)) {
        fprintf(f, "[%s] CreateProcessW failed %lu\n", tag, GetLastError());
    } else {
        CloseHandle(hOutW);
        for (;;) {
            DWORD avail = 0;
            if (!PeekNamedPipe(hOutR, NULL, 0, NULL, &avail, NULL)) break;
            if (avail == 0) {
                if (WaitForSingleObject(pi.hProcess, 20) == WAIT_OBJECT_0) {
                    PeekNamedPipe(hOutR, NULL, 0, NULL, &avail, NULL);
                    if (!avail) break;
                }
                continue;
            }
            if (avail > sizeof(buf) - 1) avail = sizeof(buf) - 1;
            if (!ReadFile(hOutR, buf, avail, &got, NULL) || got == 0) break;
            total += got;
            if (total >= sizeof(buf) - 1) break;
        }
        CloseHandle(hOutR);
        WaitForSingleObject(pi.hProcess, 5000);
        GetExitCodeProcess(pi.hProcess, &exit_code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        fprintf(f, "[%s] rc=%lu sampled_out=%lu\n", tag, exit_code, total);
    }
    if (hNul) CloseHandle(hNul);
    fclose(f);
}

int WINAPI WinMain(HINSTANCE h, HINSTANCE p, LPSTR c, int n)
{
    (void)h; (void)p; (void)c; (void)n;
    test_run(0, "NULL_STDIN");
    test_run(1, "NUL_STDIN");
    return 0;
}
