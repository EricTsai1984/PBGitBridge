/*
 * PBGitBridge - Minimal MSSCCI 1.3 provider for PowerBuilder -> Git
 *
 * Design goals:
 *   - 32-bit native DLL (PB9 is a 32-bit process)
 *   - Delegate all Git work to external git.exe (no libgit2, no 2GB pack limit)
 *   - Explicit ANSI/GBK <-> UTF-8 conversion for Chinese paths
 *   - Every git.exe call has a hard timeout; never block PB9 indefinitely
 *   - Conservative MSSCCI capability set; no modal dialogs
 *   - Detailed diagnostic log to %TEMP%\pbgitbridge.log
 *
 * Build: i686-w64-mingw32-gcc -shared -O2 -municode? (no) -o PBGitBridge.dll pbgitbridge.c -lkernel32 -luser32
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <richedit.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

/* ---------- MSSCCI 1.3 definitions (facts of the interface) ---------- */
typedef long SCCRTN;
typedef long *LPLONG;
typedef void *LPVOID;
typedef const char *LPCSTR;
typedef char *LPSTR;
typedef SCCRTN (__cdecl *LPTEXTOUTPROC)(LPCSTR lpText);
typedef void *LPCMDOPTS;
typedef int BOOL_SCC;

#define SCC_OK                      0
#define SCC_I_OPERATIONCANCELED     2
#define SCC_I_FILENOTAFFECTED       4
#define SCC_I_FILEDIFFERS           6
#define SCC_E_INITIALIZEFAILED     -1
#define SCC_E_UNKNOWNPROJECT       -2
#define SCC_E_COULDNOTCREATEPROJECT -3
#define SCC_E_NOTCHECKEDOUT        -4
#define SCC_E_ALREADYCHECKEDOUT    -5
#define SCC_E_ACCESSFAILURE        -8
#define SCC_E_NOTAUTHORIZED       -26
#define SCC_E_INVALIDFILEPATH     -24
#define SCC_E_PROJNOTOPEN         -25
#define SCC_E_OPNOTSUPPORTED      -14
#define SCC_E_NONSPECIFICERROR    -15
#define SCC_E_UNKNOWNERROR        -30

#define SCC_STATUS_NOTCONTROLLED   0x00000000L
#define SCC_STATUS_CONTROLLED      0x00000001L
#define SCC_STATUS_CHECKEDOUT      0x00000002L
#define SCC_STATUS_OUTOFDATE       0x00000020L
#define SCC_STATUS_MODIFIED        0x00000800L
#define SCC_STATUS_OUTBYUSER       0x00001000L

#define SCC_CAP_REMOVE             0x00000001L
#define SCC_CAP_RENAME             0x00000002L
#define SCC_CAP_CHECKOUT_ALL       0x00000004L
#define SCC_CAP_CHECKIN_ALL        0x00000008L
#define SCC_CAP_UNDO_CHECKOUT_ALL  0x00000010L
#define SCC_CAP_QUERYINFO          0x00000080L
#define SCC_CAP_GETPROJPATH        0x00000200L
#define SCC_CAP_COMMENTCHECKIN     0x00001000L
#define SCC_CAP_COMMENTADD         0x00002000L
#define SCC_CAP_TEXTOUT            0x00008000L
#define SCC_CAP_RUNSCC             0x00010000L
#define SCC_CAP_MULTICHECKOUT      0x08000000L
#define SCC_CAP_REENTRANT          0x40000000L

#define SCC_NAME_LEN   31
#define SCC_AUXLABEL_LEN 31
#define SCC_USER_LEN   31
#define SCC_PRJPATH_LEN 300
#define SCC_NAME_SIZE  (SCC_NAME_LEN + 1)
#define SCC_AUXLABEL_SIZE (SCC_AUXLABEL_LEN + 1)
#define SCC_USER_SIZE  (SCC_USER_LEN + 1)
#define SCC_PRJPATH_SIZE (SCC_PRJPATH_LEN + 1)

#define SCC_OP_CREATEIFNEW  0x00000001L
#define SCC_OP_SILENTOPEN   0x00000002L

#define DLLAPI __declspec(dllexport) SCCRTN __cdecl

#define PROVIDER_NAME "PB Git Bridge"
#define GIT_TIMEOUT_MS 30000
#define PUSH_TIMEOUT_MS 120000
#define MAXU8 4096
#define MAXANSI 4096
#define RAW_SIZE (8 * 1024 * 1024)

/* Junction alias -> real directory learned at SccOpenProject.
 * Allows mapping PB9's virtual object paths (e.g. e:\pb9src\w_xxx.srw)
 * that do not exist on disk. */
/* Resolve tool files relative to this DLL's folder so the whole toolkit is
 * portable (copy to any drive / machine without editing paths). */
static HINSTANCE g_hInst = NULL;
static char g_tool_dir[MAX_PATH] = "";
static void init_tool_dir(void)
{
    char path[MAX_PATH];
    char *slash;
    if (g_tool_dir[0]) return;
    if (g_hInst) GetModuleFileNameA(g_hInst, path, MAX_PATH);
    else GetModuleFileNameA(NULL, path, MAX_PATH);
    slash = strrchr(path, '\\');
    if (slash) *slash = '\0';
    else path[0] = '\0';
    strncpy(g_tool_dir, path, MAX_PATH - 1);
    g_tool_dir[MAX_PATH - 1] = '\0';
}
static void tool_path(const char *name, char *out, size_t sz)
{
    init_tool_dir();
    if (!g_tool_dir[0]) snprintf(out, sz, "%s", name);
    else snprintf(out, sz, "%s\\%s", g_tool_dir, name);
}

static char g_link_u8[MAXU8] = "";
static char g_target_u8[MAXU8] = "";
static char g_sync_exe[MAXU8] = "";
/* Each target has its own ws_objects next to its .pbt/.pbl/.pbg files:
 * <proj>/<obj> -> <proj>/ws_objects/<obj>,
 * <proj>/update/<obj> -> <proj>/update/ws_objects/<obj>.
 * The target directory prefix disambiguates same-named PBLs and objects
 * across targets, so no cross-target fallback is ever used. */
/* Auto-detected PB9 rebuild inputs (only feed PBGitSync.exe). Ini values
 * (PBW=/PB90=) always win when present. */
static char g_pbw_auto[MAXU8] = "";    /* first *.pbw found in the PB workspace dir */
static char g_pb90_auto[MAXANSI] = ""; /* PB90.EXE via Sybase registry / common paths */
static int  g_ini_has_pbw = 0;
static int  g_ini_has_pb90 = 0;
static int g_auto_import = 1;
static int g_pull_on_get = 1;
static int g_close_pb9_on_get = 0;
static int g_online_import = 1;
static int g_push_on_checkin = 1;
static int g_rebase_before_push = 1;
static char g_merge_tool[MAXANSI] = "";
static char g_importer[MAXU8] = "";
static char g_repo_u8[MAXU8] = "";
static char g_exclude_file[MAXU8] = "";
/* pending online-import job (snapshot of the connection that triggered it) */
static char g_job_proj[MAXU8] = "";
static char g_job_wso[MAXU8] = "";
static char g_job_state[MAXU8] = "";
/* Workspace-root ws_objects path relative to the git repo (forward slashes,
 * no trailing slash), set on each SccOpenProject. Main and sub targets share
 * one PBL set, so object names are unique workspace-wide: a sub-target path
 * like <proj>/update/<obj> must resolve to the same tracked source file as
 * the main target's <proj>/<obj>, i.e. <proj>/ws_objects/<obj>. Used by
 * map_ws_rel (tracked-hit fallback) and derive_ws_rel (brand-new objects). */
static char g_wso_pref[MAXU8] = "";
static DWORD g_last_get_tick = 0;
static int g_get_dirty = 0;
static HANDLE g_watch_thread = NULL;
static DWORD g_last_sync_tick = 0;
static DWORD g_last_pull_tick = 0;
static int g_fetch_on_query = 1;
static DWORD g_fetch_throttle_ms = 120000;
/* Experimental: extra MSSCCI status bits OR'd into clean tracked objects in
 * SccQueryInfo, to find a combination that removes PB9's '?' without '+'. */
static long g_query_status_extra = 0;
static DWORD g_cfg_reload_tick = 0;
/* If the OS temporarily denies child-process creation (ERROR_ACCESS_DENIED 5),
 * keep serving the last successful git snapshot for a short window instead of
 * flipping the whole workspace to SCC_STATUS_NOTCONTROLLED (green '+'). */
static DWORD g_git_fail_tick = 0;
#define GIT_FAIL_BACKOFF_MS 15000
static DWORD g_last_fetch_tick = 0;
static LONG g_fetch_busy = 0;
/* Objects explicitly checked out by the user in this PB9 session.
 * Git has no exclusive lock, but MSSCCI requires SccQueryInfo to report
 * SCC_STATUS_CHECKEDOUT after SccCheckout; otherwise PB9 prints
 * "Check out ... appears to have failed" even though SccCheckout returned OK. */
static char g_checkedout[64 * 1024] = "";
static DWORD g_checkedout_len = 0;
static char g_co_file[MAX_PATH] = "";
static FILETIME g_co_stamp;         /* checkedout.txt last-write time at load */
static CRITICAL_SECTION g_co_cs;
static int co_has(const char *key);
static void co_load(void);
static void co_refresh(void);
static void co_save_ex(const char *exclude_key);
#define QUERY_CACHE_MS 90000
static char g_q_tracked[RAW_SIZE];
static DWORD g_q_tracked_len = 0;
static DWORD g_q_tracked_tick = 0;
static char g_q_status[RAW_SIZE];
static DWORD g_q_status_len = 0;
static DWORD g_q_status_tick = 0;
static char g_q_remote_changed[RAW_SIZE];
static DWORD g_q_remote_changed_len = 0;
static DWORD g_q_remote_changed_tick = 0;
static char g_q_head_short[64] = "";
static char g_q_upstream_short[64] = "";
/* Per-object version strings for SccQueryInfoEx (blob SHA of HEAD:<path>).
 * PowerBuilder compares the version stored in each PBL against the tip
 * version returned by the callback; a global HEAD hash would mark every
 * object out of sync after any commit, so versions must be per-object. */
static char g_q_tree[RAW_SIZE];
static DWORD g_q_tree_len = 0;
static DWORD g_q_tree_tick = 0;
static void pb_log(const char *fmt, ...);
static void save_tracked_cache(void)
{
    char path[MAX_PATH];
    FILE *f;
    tool_path("tracked_cache.bin", path, sizeof(path));
    f = fopen(path, "wb");
    if (!f) return;
    if (g_q_tracked_len > 0 && g_q_tracked_len < sizeof(g_q_tracked))
        fwrite(g_q_tracked, 1, g_q_tracked_len + 1, f);
    fclose(f);
}
static void load_persisted_tracked(void)
{
    char path[MAX_PATH];
    FILE *f;
    long n;
    tool_path("tracked_cache.bin", path, sizeof(path));
    f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END); n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n > 1 && n < (long)sizeof(g_q_tracked)) {
        if (fread(g_q_tracked, 1, (size_t)n, f) == (size_t)n &&
            g_q_tracked[n - 1] == '\0') {
            g_q_tracked_len = (DWORD)(n - 1);
            g_q_tracked_tick = GetTickCount();
            pb_log("  loaded persisted tracked cache (%lu bytes)", (unsigned long)g_q_tracked_len);
        }
    }
    fclose(f);
}
static DWORD g_q_last_tick = 0;
static CRITICAL_SECTION g_git_cs;
static CRITICAL_SECTION g_sync_cs;

/* ---------- context ---------- */
typedef struct {
    int active;
    char repo_utf8[MAXU8];   /* git work tree root, UTF-8, backslashes */
    char repo_ansi[MAXANSI]; /* same, ANSI/GBK for PB9 */
    char user_ansi[SCC_USER_SIZE];
    /* online-importer paths derived from this connection (plan B:
     * multi-project support, bridge.ini carries behavior switches only) */
    char imp_project[MAXU8]; /* LocalRoot, the PBL directory */
    char imp_wso[MAXU8];     /* LocalRoot\ws_objects */
    char imp_state[MAXU8];   /* import_state_<repo>.txt next to the DLL */
} GITCTX;

static GITCTX g_ctx;
static CRITICAL_SECTION g_cs;
static int g_cs_ready = 0;
static char g_raw[RAW_SIZE];
static DWORD g_raw_len = 0;

/* ---------- logging ---------- */
static void pb_log(const char *fmt, ...)
{
    char path[MAX_PATH];
    char buf[2048];
    va_list ap;
    DWORD written;
    HANDLE h;
    SYSTEMTIME st;

    GetTempPathA(MAX_PATH, path);
    strncat(path, "pbgitbridge.log", MAX_PATH - strlen(path) - 1);

    GetLocalTime(&st);
    snprintf(buf, sizeof(buf), "[%04d-%02d-%02d %02d:%02d:%02d T%lu] ",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
             (unsigned long)GetCurrentThreadId());
    va_start(ap, fmt);
    vsnprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), fmt, ap);
    va_end(ap);
    /* keep every log entry on a single line: embedded CR/LF (e.g. from
     * git stderr or a malformed field) become visible escapes instead of
     * silently splitting the entry across lines.
     * EVERY write is bounds-checked: the escape expands 1 char to 2, so a
     * text with many newlines would otherwise smash this stack frame
     * (and the caller's) past buf[2048] - found via the 12-29 conflict
     * E2E test (stack full of 'n' bytes from the \\n escapes). */
    {
        char *src2, *dst2;
        const char * const end = buf + sizeof(buf) - 1;
        for (src2 = dst2 = buf; *src2 && dst2 < end; ) {
            if (*src2 == '\r' || *src2 == '\n') {
                if (dst2 + 2 < buf + sizeof(buf)) {
                    *dst2++ = '\\';
                    *dst2++ = (*src2 == '\r') ? 'r' : 'n';
                }
                src2++;
            } else {
                *dst2++ = *src2++;
            }
        }
        *dst2 = '\0';
    }
    strncat(buf, "\r\n", sizeof(buf) - strlen(buf) - 1);

    h = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    SetFilePointer(h, 0, NULL, FILE_END);
    /* newly created log: prepend a UTF-8 BOM so Notepad detects the
     * encoding instead of showing the (UTF-8) Chinese path bytes as
     * mojibake under the ANSI default */
    if (SetFilePointer(h, 0, NULL, FILE_CURRENT) == 0) {
        static const unsigned char bom[3] = { 0xEF, 0xBB, 0xBF };
        WriteFile(h, bom, 3, &written, NULL);
    }
    WriteFile(h, buf, (DWORD)strlen(buf), &written, NULL);
    CloseHandle(h);
}

/* ---------- encoding helpers ---------- */
/* copy src into an MSSCCI caller buffer WITHOUT strncpy's zero padding:
 * strncpy(dst, src, n) fills the whole n with NULs when src is shorter,
 * which writes far past the actual string if the caller's buffer is sized
 * for its content - corrupting adjacent PB9 heap (e.g. the LocalRoot). */
static void scc_copy(LPSTR dst, const char *src, int cap)
{
    size_t n;
    if (!dst || !src) return;
    n = strlen(src);
    if (n > (size_t)cap) n = (size_t)cap;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int ansi_to_utf8(const char *src, char *dst, int dstsz)
{
    int wlen, ulen;
    wchar_t *w;
    if (!src || !dst || dstsz <= 0) return 0;
    wlen = MultiByteToWideChar(CP_ACP, 0, src, -1, NULL, 0);
    if (wlen <= 0) return 0;
    w = (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t));
    if (!w) return 0;
    MultiByteToWideChar(CP_ACP, 0, src, -1, w, wlen);
    ulen = WideCharToMultiByte(CP_UTF8, 0, w, -1, dst, dstsz, NULL, NULL);
    free(w);
    return ulen > 0 ? ulen - 1 : 0;
}

static int utf8_to_ansi(const char *src, char *dst, int dstsz)
{
    int wlen, alen;
    wchar_t *w;
    if (!src || !dst || dstsz <= 0) return 0;
    wlen = MultiByteToWideChar(CP_UTF8, 0, src, -1, NULL, 0);
    if (wlen <= 0) return 0;
    w = (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t));
    if (!w) return 0;
    MultiByteToWideChar(CP_UTF8, 0, src, -1, w, wlen);
    alen = WideCharToMultiByte(CP_ACP, 0, w, -1, dst, dstsz, NULL, NULL);
    free(w);
    return alen > 0 ? alen - 1 : 0;
}

static int utf8_to_wide(const char *src, wchar_t *dst, int dstsz)
{
    return MultiByteToWideChar(CP_UTF8, 0, src, -1, dst, dstsz);
}

/* MessageBoxA interprets UTF-8 bytes as ANSI (GBK), producing mojibake for
 * Chinese text/paths. Convert UTF-8 -> UTF-16 and use MessageBoxW instead. */
static void msgbox_u8(HWND h, const char *text_utf8, const char *title_utf8)
{
    int tn = MultiByteToWideChar(CP_UTF8, 0, text_utf8, -1, NULL, 0);
    int cn = MultiByteToWideChar(CP_UTF8, 0, title_utf8, -1, NULL, 0);
    wchar_t *wt = (wchar_t *)malloc((size_t)(tn > 0 ? tn : 1) * sizeof(wchar_t));
    wchar_t *wc = (wchar_t *)malloc((size_t)(cn > 0 ? cn : 1) * sizeof(wchar_t));
    if (wt && wc && tn > 0 && cn > 0 &&
        MultiByteToWideChar(CP_UTF8, 0, text_utf8, -1, wt, tn) > 0 &&
        MultiByteToWideChar(CP_UTF8, 0, title_utf8, -1, wc, cn) > 0) {
        MessageBoxW(h ? h : NULL, wt, wc, MB_OK | MB_ICONINFORMATION);
    } else {
        MessageBoxA(h ? h : NULL, text_utf8, title_utf8, MB_OK | MB_ICONINFORMATION);
    }
    free(wt);
    free(wc);
}

/* ---------- locate git.exe ---------- */
static int find_git_exe(wchar_t *out, int outsz)
{
    const char *cands[] = {
        "E:\\Git\\mingw64\\libexec\\git-core\\git.exe",
        "E:\\Git\\bin\\git.exe",
        "E:\\Git\\cmd\\git.exe",
        "C:\\Program Files\\Git\\bin\\git.exe",
        "C:\\Program Files\\Git\\cmd\\git.exe",
        "C:\\Program Files (x86)\\Git\\bin\\git.exe",
        NULL
    };
    char u8[MAXU8];
    int i;
    for (i = 0; cands[i]; i++) {
        if (GetFileAttributesA(cands[i]) != INVALID_FILE_ATTRIBUTES) {
            if (ansi_to_utf8(cands[i], u8, sizeof(u8)) > 0 &&
                utf8_to_wide(u8, out, outsz) > 0) {
                pb_log("git.exe = %s", cands[i]);
                return 1;
            }
        }
    }
    /* fall back to PATH */
    if (utf8_to_wide("git.exe", out, outsz) > 0) {
        pb_log("git.exe = git.exe (from PATH)");
        return 1;
    }
    return 0;
}

/* Build a minimal, predictable Unicode environment block for git.exe.
 * PB9 may inherit a polluted PATH (e.g. missing System32, mixed MSYS2 runtimes)
 * plus BASH_ENV/MSYS/SHLVL from a host process, which makes git.exe exit with
 * code 5 and no output. Giving git its own clean env isolates it completely. */
static wchar_t *make_clean_env(void)
{
    static wchar_t env[16384];
    wchar_t tmppath[MAX_PATH], home[MAX_PATH];
    wchar_t *p = env;
    size_t left = sizeof(env) / sizeof(wchar_t);
    int n;

    GetTempPathW(MAX_PATH, tmppath);
    /* MSYS2 git needs a Windows-style HOME; PB9 can inherit a POSIX HOME
     * (e.g. /c/Users/...) from a Git Bash launcher. */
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

    ENV_ADD(L"PATH=C:\\Windows\\system32;C:\\Windows;C:\\Windows\\system32\\wbem;E:\\Git\\bin");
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
    *p = L'\0';   /* second NUL terminator */
    return env;
}

/* Limit inherited handles to exactly the pipes/files we created.
 * PB9 may hold hundreds of inheritable handles (SCC/DLL leftovers) that make
 * MSYS2 git.exe fail immediately with exit code 5 and empty stderr. */
#define PB9_EXTENDED_STARTUPINFO_PRESENT 0x00080000
#define PB9_PROC_THREAD_ATTRIBUTE_HANDLE_LIST 0x00020002
typedef struct {
    STARTUPINFOW StartupInfo;
    void *lpAttributeList;
} PB9_STARTUPINFOEXW;
typedef BOOL (WINAPI *FN_INITATTRLIST)(void *, DWORD, SIZE_T *, SIZE_T *);
typedef BOOL (WINAPI *FN_UPDATEATTR)(void *, DWORD, DWORD, PVOID, SIZE_T, SIZE_T *);
typedef VOID (WINAPI *FN_DELATTRLIST)(void *);

static int create_git_process(wchar_t *cmdline, wchar_t *env,
                              HANDLE hOutW, HANDLE hErr, HANDLE hNul,
                              STARTUPINFOW *si, PROCESS_INFORMATION *pi, int mode)
{
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    FN_INITATTRLIST pInit = k32 ? (FN_INITATTRLIST)GetProcAddress(k32, "InitializeProcThreadAttributeList") : NULL;
    FN_UPDATEATTR pUpdate = k32 ? (FN_UPDATEATTR)GetProcAddress(k32, "UpdateProcThreadAttribute") : NULL;
    FN_DELATTRLIST pDel = k32 ? (FN_DELATTRLIST)GetProcAddress(k32, "DeleteProcThreadAttributeList") : NULL;
    HANDLE handles[3];
    DWORD n = 0;
    BYTE *attr = NULL;
    SIZE_T attrsz = 0;
    DWORD flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT;
    BOOL ok = FALSE;

    handles[n++] = hOutW;
    if (hErr) handles[n++] = hErr;
    if (hNul) handles[n++] = hNul;

    /* mode 0: restrict inherited handles + breakaway from PB9's job.
     * mode 1/2: plain CreateProcessW (with/without breakaway) as fallback
     * when MSYS2 git exits with code 5 and no stderr. */
    if (mode == 0 && pInit && pUpdate && pDel && pInit(NULL, 1, &attrsz, NULL)) {
        attr = (BYTE *)malloc(attrsz);
        if (attr && pInit(attr, 1, &attrsz, NULL) &&
            pUpdate(attr, 0, PB9_PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                    handles, (SIZE_T)n * sizeof(HANDLE), NULL)) {
            PB9_STARTUPINFOEXW siEx;
            memset(&siEx, 0, sizeof(siEx));
            siEx.StartupInfo = *si;
            siEx.StartupInfo.cb = sizeof(siEx);
            siEx.lpAttributeList = attr;
            ok = CreateProcessW(NULL, cmdline, NULL, NULL, TRUE,
                                flags | CREATE_BREAKAWAY_FROM_JOB | PB9_EXTENDED_STARTUPINFO_PRESENT,
                                env, L"C:\\", &siEx.StartupInfo, pi);
            if (!ok) {
                pb_log("  CreateProcessW(handle list, breakaway) failed %lu", GetLastError());
                ok = CreateProcessW(NULL, cmdline, NULL, NULL, TRUE,
                                    flags | PB9_EXTENDED_STARTUPINFO_PRESENT,
                                    env, L"C:\\", &siEx.StartupInfo, pi);
                if (!ok) pb_log("  CreateProcessW(handle list) failed %lu", GetLastError());
            }
        }
    }
    if (attr) { if (pDel) pDel(attr); free(attr); }
    if (ok) return 1;

    if (mode <= 1 && CreateProcessW(NULL, cmdline, NULL, NULL, TRUE,
                                    flags | CREATE_BREAKAWAY_FROM_JOB, env, L"C:\\", si, pi)) return 1;
    pb_log("  CreateProcessW (mode=%d, breakaway) failed %lu; retrying plain", mode, GetLastError());
    if (CreateProcessW(NULL, cmdline, NULL, NULL, TRUE, flags, env, L"C:\\", si, pi)) return 1;
    pb_log("ERROR: CreateProcessW failed %lu", GetLastError());
    return 0;
}

/* ---------- out-of-process git agent ----------
 * PB9 can be blocked from spawning MSYS2 git.exe (exit code 5, empty stderr)
 * while the exact same git.exe launched outside PB9 succeeds. A small native
 * agent running outside PB9 executes git over a named pipe; PB9 then never
 * needs to spawn git.exe directly. Falls back to in-process execution if the
 * agent is unavailable. */
#define AGENT_PIPE_NAME L"\\\\.\\pipe\\pbgitbridge_agent_v1"
static DWORD g_agent_fail_tick = 0;

static int pipe_write_all(HANDLE h, const void *src, DWORD len)
{
    const char *p = (const char *)src;
    DWORD done = 0, got;
    while (done < len) {
        if (!WriteFile(h, p + done, len - done, &got, NULL) || got == 0) return 0;
        done += got;
    }
    return 1;
}

static int pipe_read_all(HANDLE h, void *dst, DWORD len)
{
    char *p = (char *)dst;
    DWORD done = 0, got;
    while (done < len) {
        if (!ReadFile(h, p + done, len - done, &got, NULL) || got == 0) return 0;
        done += got;
    }
    return 1;
}

static int ensure_agent_running(void)
{
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    char tool_dir[MAX_PATH], script[MAX_PATH], py1[MAX_PATH], py2[MAX_PATH];
    char cmd[MAX_PATH * 2];
    const char *cands[3];
    DWORD now = GetTickCount(), err;
    int k;
    if (g_agent_fail_tick && (int)(now - g_agent_fail_tick) >= 0 &&
        now - g_agent_fail_tick < 10000) return 0;

    /* Resolve everything relative to this DLL's folder so the whole tool
     * works when copied to another machine (green / no-install). */
    tool_dir[0] = '\0';
    if (g_hInst) GetModuleFileNameA(g_hInst, tool_dir, MAX_PATH);
    else GetModuleFileNameA(NULL, tool_dir, MAX_PATH);
    {
        char *slash = strrchr(tool_dir, '\\');
        if (slash) *slash = '\0';
        else tool_dir[0] = '\0';
    }
    if (!tool_dir[0] || strlen(tool_dir) + 40 >= MAX_PATH) {
        g_agent_fail_tick = now;
        return 0;
    }
    snprintf(script, sizeof(script), "%s\\pbgitbridge_agent.py", tool_dir);
    if (GetFileAttributesA(script) == INVALID_FILE_ATTRIBUTES) {
        pb_log("  agent script missing: %s", script);
        g_agent_fail_tick = now;
        return 0;
    }
    snprintf(py1, sizeof(py1), "%s\\python64\\python.exe", tool_dir);
    snprintf(py2, sizeof(py2), "%s\\python.exe", tool_dir);
    cands[0] = py1;
    cands[1] = py2;
    cands[2] = "python.exe"; /* fallback: 64-bit Python on PATH */

    for (k = 0; k < 3; k++) {
        if (k < 2 && GetFileAttributesA(cands[k]) == INVALID_FILE_ATTRIBUTES) continue;
        snprintf(cmd, sizeof(cmd), "\"%s\" \"%s\"", cands[k], script);
        memset(&si, 0, sizeof(si));
        si.cb = sizeof(si);
        memset(&pi, 0, sizeof(pi));
        if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE,
                           CREATE_BREAKAWAY_FROM_JOB | DETACHED_PROCESS | CREATE_NO_WINDOW,
                           NULL, NULL, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            pb_log("  started git agent: %s", cmd);
            Sleep(300);
            return 1;
        }
        err = GetLastError();
        if (err == ERROR_ACCESS_DENIED &&
            CreateProcessA(NULL, cmd, NULL, NULL, FALSE,
                           DETACHED_PROCESS | CREATE_NO_WINDOW,
                           NULL, NULL, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            pb_log("  started git agent (no breakaway): %s", cmd);
            Sleep(300);
            return 1;
        }
        pb_log("  failed to start git agent [%s] err=%lu", cands[k], (unsigned long)err);
    }
    g_agent_fail_tick = now;
    return 0;
}

static int git_run_agent(const char *cmd_u8, char *out_ansi, int out_ansi_sz,
                         DWORD *exit_code, char *err_buf, int err_sz)
{
    HANDLE h;
    DWORD len, ec = 1, olen = 0, elen = 0;
    char magic[8], *out = NULL, *err = NULL;
    int ok = 0;

    h = CreateFileW(AGENT_PIPE_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                    OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        if (!ensure_agent_running()) return 0;
        h = CreateFileW(AGENT_PIPE_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                        OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) return 0;
    }
    len = (DWORD)strlen(cmd_u8);
    if (!pipe_write_all(h, "PB9GIT01", 8) || !pipe_write_all(h, &len, 4) ||
        !pipe_write_all(h, cmd_u8, len)) goto done;
    if (!pipe_read_all(h, magic, 8) || memcmp(magic, "PB9RSP01", 8) != 0) goto done;
    if (!pipe_read_all(h, &ec, 4) || !pipe_read_all(h, &olen, 4)) goto done;
    if (olen > 8 * 1024 * 1024) goto done;
    out = (char *)malloc((size_t)olen + 1);
    if (!out) goto done;
    if (olen && !pipe_read_all(h, out, olen)) goto done;
    out[olen] = '\0';
    if (!pipe_read_all(h, &elen, 4)) goto done;
    if (elen > 65535) elen = 65535;
    err = (char *)malloc((size_t)elen + 1);
    if (!err) goto done;
    if (elen && !pipe_read_all(h, err, elen)) goto done;
    err[elen] = '\0';
    *exit_code = ec;
    if (err_buf && err_sz > 0) {
        strncpy(err_buf, err, (size_t)err_sz - 1);
        err_buf[err_sz - 1] = '\0';
    }
    ok = 1;

done:
    if (!ok) pb_log("  agent protocol failed err=%lu", (unsigned long)GetLastError());
    CloseHandle(h);
    if (ok) {
        if (olen > sizeof(g_raw) - 1) olen = sizeof(g_raw) - 1;
        g_raw_len = olen;
        memcpy(g_raw, out, (size_t)olen + 1);
        if (out_ansi && out_ansi_sz > 0) utf8_to_ansi(out, out_ansi, out_ansi_sz);
    }
    free(out);
    free(err);
    return ok;
}

/*
 * Run git with UTF-8 arguments, collect UTF-8 output, convert to ANSI.
 * cmd_u8: e.g. "-C \"E:/repo\" status --porcelain -z"
 * Returns 0 on success, non-zero on git error, -1 on process failure.
 */
static int git_run_once(const char *cmd_u8, char *out_ansi, int out_ansi_sz, DWORD timeout_ms, int mode)
{
    wchar_t gitpath[MAX_PATH];
    DWORD agent_ec = 0;
    char agent_err[1024];

    if (out_ansi && out_ansi_sz > 0) out_ansi[0] = '\0';
    if (git_run_agent(cmd_u8, out_ansi, out_ansi_sz, &agent_ec,
                      agent_err, sizeof(agent_err))) {
        pb_log("git (agent) rc=%ld mode=%d cmd=[%s] outlen=%lu",
               (long)agent_ec, mode, cmd_u8, (unsigned long)g_raw_len);
        if (agent_ec != 0 && agent_err[0])
            pb_log("git stderr: %s", agent_err);
        return (int)agent_ec;
    }
    wchar_t cmdline[MAXU8 * 2];
    wchar_t errpath[MAX_PATH];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    HANDLE hOutR = NULL, hOutW = NULL, hErr = NULL, hNul = NULL;
    SECURITY_ATTRIBUTES sa;
    static char raw[RAW_SIZE];
    DWORD got = 0, total = 0, exit_code = 1;
    DWORD wait_ret;

    if (out_ansi && out_ansi_sz > 0) out_ansi[0] = '\0';
    if (!find_git_exe(gitpath, MAX_PATH)) {
        pb_log("ERROR: git.exe not found");
        return -1;
    }

    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    if (!CreatePipe(&hOutR, &hOutW, &sa, 0)) {
        pb_log("ERROR: CreatePipe failed %lu", GetLastError());
        return -1;
    }
    SetHandleInformation(hOutR, HANDLE_FLAG_INHERIT, 0);

    GetTempPathW(MAX_PATH, errpath);
    wcscat(errpath, L"pbgitbridge_stderr.txt");
    hErr = CreateFileW(errpath, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    hNul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       &sa, OPEN_EXISTING, 0, NULL);

    {
        wchar_t *wargs = (wchar_t *)malloc((size_t)MAXU8 * 4 * sizeof(wchar_t));
        if (!wargs) { CloseHandle(hOutR); CloseHandle(hOutW); return -1; }
        utf8_to_wide(cmd_u8, wargs, MAXU8 * 4);
        _snwprintf(cmdline, MAXU8 * 2 - 1, L"\"%s\" %s", gitpath, wargs);
        free(wargs);
    }

    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = hNul;
    si.hStdOutput = hOutW;
    si.hStdError = hErr ? hErr : hOutW;

    memset(&pi, 0, sizeof(pi));
    if (!create_git_process(cmdline, make_clean_env(), hOutW, hErr, hNul, &si, &pi, mode)) {
        pb_log("ERROR: CreateProcessW failed for [%s]", cmd_u8);
        CloseHandle(hOutR); CloseHandle(hOutW);
        if (hErr) CloseHandle(hErr);
        if (hNul) CloseHandle(hNul);
        return -1;
    }
    CloseHandle(hOutW);
    if (hErr) CloseHandle(hErr);
    if (hNul) CloseHandle(hNul);

    /* read output with a bounded loop; drain pipe after process exits */
    {
        int done = 0;
        for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(hOutR, NULL, 0, NULL, &avail, NULL)) break;
        if (avail == 0) {
            if (done) break;
            if (WaitForSingleObject(pi.hProcess, 20) == WAIT_OBJECT_0) done = 1;
            continue;
        }
        if (total + avail >= sizeof(raw) - 1) avail = sizeof(raw) - 1 - total;
        if (avail == 0) break;
        if (!ReadFile(hOutR, raw + total, avail, &got, NULL) || got == 0) break;
        total += got;
        raw[total] = '\0';
        }
        }
    CloseHandle(hOutR);

    wait_ret = WaitForSingleObject(pi.hProcess, timeout_ms);
    if (wait_ret == WAIT_TIMEOUT) {
        pb_log("ERROR: git timed out after %lu ms: [%s]", timeout_ms, cmd_u8);
        TerminateProcess(pi.hProcess, 1);
        exit_code = -1;
    } else {
        GetExitCodeProcess(pi.hProcess, &exit_code);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    raw[total] = '\0';
    g_raw_len = total;
    memcpy(g_raw, raw, (size_t)total + 1);
    if (out_ansi && out_ansi_sz > 0) {
        utf8_to_ansi(raw, out_ansi, out_ansi_sz);
    }
    pb_log("git rc=%ld mode=%d cmd=[%s] outlen=%lu", (long)exit_code, mode, cmd_u8, (unsigned long)total);
    if (exit_code != 0) {
        HANDLE hf = CreateFileW(errpath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                NULL, OPEN_EXISTING, 0, NULL);
        if (hf != INVALID_HANDLE_VALUE) {
            char eb[1024];
            DWORD en = 0;
            if (ReadFile(hf, eb, sizeof(eb) - 1, &en, NULL)) {
                eb[en] = '\0';
                pb_log("git stderr: %s", eb);
            }
            CloseHandle(hf);
        }
    }
    return (int)exit_code;
}

/* Serialize git.exe launches (PB9 queries SCC status from multiple threads)
 * and retry occasional startup failures (exit 5, no output).  Keep retries
 * sparse: PB9 can be temporarily blocked from spawning children by endpoint
 * security when too many git.exe processes are created in a short burst. */
static int git_run_ex(const char *cmd_u8, char *out_ansi, int out_ansi_sz,
                      DWORD timeout_ms, int critical)
{
    int attempt, rc = 0, mode, max_attempts;
    DWORD now;
    EnterCriticalSection(&g_git_cs);
    now = GetTickCount();
    /* Short backoff after a system-level child-process block: PB9's status
     * refresh can fire dozens of git calls in a burst, and retrying all of
     * them makes Get/Checkin hang and fail with dialogs.
     * User-initiated operations (Add/Checkin/Get) are critical: they must NOT
     * be skipped just because a preceding status refresh hit rc=5. */
    if (!critical && g_git_fail_tick && (int)(now - g_git_fail_tick) >= 0 &&
        now - g_git_fail_tick < 6000) {
        pb_log("  git spawn blocked (backoff %lums); skip [%s]",
               (unsigned long)(now - g_git_fail_tick), cmd_u8);
        LeaveCriticalSection(&g_git_cs);
        return -1;
    }
    max_attempts = critical ? 8 : 3;
    for (attempt = 0; attempt < max_attempts; attempt++) {
        mode = attempt % 3;
        rc = git_run_once(cmd_u8, out_ansi, out_ansi_sz, timeout_ms, mode);
        if (rc == 0 || rc != 5) break;
        pb_log("  retry git after rc=5 (attempt %d, next mode %d, critical=%d)",
               attempt + 1, mode + 1, critical);
        Sleep(critical ? 250 : 400);
    }
    if (rc == 5 || rc == -1) g_git_fail_tick = GetTickCount();
    LeaveCriticalSection(&g_git_cs);
    return rc;
}

static int git_run(const char *cmd_u8, char *out_ansi, int out_ansi_sz, DWORD timeout_ms)
{
    return git_run_ex(cmd_u8, out_ansi, out_ansi_sz, timeout_ms, 0);
}

static int git_run_critical(const char *cmd_u8, char *out_ansi, int out_ansi_sz, DWORD timeout_ms)
{
    return git_run_ex(cmd_u8, out_ansi, out_ansi_sz, timeout_ms, 1);
}

/* ---------- path helpers ---------- */
static void slash_to_back(char *s)
{
    for (; *s; s++) if (*s == '/') *s = '\\';
}

static void back_to_slash(char *s)
{
    for (; *s; s++) if (*s == '\\') *s = '/';
}

/* Resolve NTFS junction / symlink to its real path (UTF-8, backslashes, no \\?\ prefix).
 * Falls back to the caller's path if the API is unavailable or the path does not exist. */
static void resolve_real_u8(const char *ansi_path, char *out_u8, int out_sz)
{
    wchar_t wpath[MAXU8], final[MAXU8];
    HANDLE h;
    DWORD n;
    const wchar_t *src;
    typedef DWORD (WINAPI *PFN_FINAL)(HANDLE, LPWSTR, DWORD, DWORD);
    PFN_FINAL pfn;
    HMODULE k32;

    if (ansi_to_utf8(ansi_path, out_u8, out_sz) <= 0) { out_u8[0] = '\0'; return; }
    if (utf8_to_wide(out_u8, wpath, MAXU8) <= 0) return;
    h = CreateFileW(wpath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        /* Path does not exist on disk (PB9 passes virtual object paths such as
         * e:\pb9src\w_pay_way_dict.srw). Apply the junction prefix mapping. */
        if (*g_link_u8 && *g_target_u8) {
            char tmp[MAXU8];
            size_t llen = strlen(g_link_u8);
            slash_to_back(out_u8);
            if (_strnicmp(out_u8, g_link_u8, llen) == 0 &&
                (out_u8[llen] == '\\' || out_u8[llen] == '\0')) {
                snprintf(tmp, sizeof(tmp), "%s%s", g_target_u8, out_u8 + llen);
                strncpy(out_u8, tmp, (size_t)out_sz - 1);
                out_u8[out_sz - 1] = '\0';
                pb_log("  virtual path mapped: %s -> %s", ansi_path, out_u8);
            }
        }
        return;
    }
    k32 = GetModuleHandleW(L"kernel32.dll");
    pfn = k32 ? (PFN_FINAL)GetProcAddress(k32, "GetFinalPathNameByHandleW") : NULL;
    if (pfn) {
        n = pfn(h, final, MAXU8, 0);
        if (n > 0 && n < MAXU8) {
            final[n] = L'\0';
            src = (wcsncmp(final, L"\\\\?\\", 4) == 0) ? final + 4 : final;
            if (WideCharToMultiByte(CP_UTF8, 0, src, -1, out_u8, out_sz, NULL, NULL) > 0) {
                slash_to_back(out_u8);
            }
        }
    }
    CloseHandle(h);
}

/* find .git root by walking up from an ANSI path; writes UTF-8 root */
static int find_repo_root(const char *ansi_path, char *root_u8, int root_sz)
{
    char u8[MAXU8];
    wchar_t wpath[MAXU8];
    wchar_t probe[MAXU8 + 16];
    char *p;
    size_t len;

    if (!ansi_path || !*ansi_path) return 0;
    resolve_real_u8(ansi_path, u8, sizeof(u8));
    if (!*u8) return 0;
    slash_to_back(u8);
    len = strlen(u8);
    if (len > 0 && u8[len - 1] == '\\') u8[len - 1] = '\0';

    /* if a file path was passed, start from its parent directory */
    {
        DWORD attr = GetFileAttributesA(ansi_path);
        if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
            p = strrchr(u8, '\\');
            if (p) *p = '\0';
        }
    }

    while (*u8) {
        if (utf8_to_wide(u8, wpath, MAXU8) <= 0) break;
        _snwprintf(probe, MAXU8 + 15, L"%s\\.git", wpath);
        DWORD attr = GetFileAttributesW(probe);
        if (attr != INVALID_FILE_ATTRIBUTES) {
            strncpy(root_u8, u8, root_sz - 1);
            root_u8[root_sz - 1] = '\0';
            pb_log("repo root = %s", root_u8);
            return 1;
        }
        p = strrchr(u8, '\\');
        if (!p) break;
        if (p == u8) { u8[1] = '\0'; break; } /* drive root */
        *p = '\0';
    }
    pb_log("no .git found from %s", ansi_path);
    return 0;
}

/* convert absolute ANSI file path to repo-relative UTF-8 path with forward slashes */
static int rel_path_u8(const char *root_u8, const char *ansi_file, char *rel_u8, int rel_sz)
{
    char file_u8[MAXU8];
    char root_copy[MAXU8];
    size_t rlen, flen;
    resolve_real_u8(ansi_file, file_u8, sizeof(file_u8));
    if (!*file_u8) return 0;
    slash_to_back(file_u8);
    strncpy(root_copy, root_u8, sizeof(root_copy) - 1);
    root_copy[sizeof(root_copy) - 1] = '\0';
    slash_to_back(root_copy);
    rlen = strlen(root_copy);
    flen = strlen(file_u8);
    if (flen <= rlen || _strnicmp(file_u8, root_copy, rlen) != 0 || file_u8[rlen] != '\\')
        return 0;
    strncpy(rel_u8, file_u8 + rlen + 1, rel_sz - 1);
    rel_u8[rel_sz - 1] = '\0';
    back_to_slash(rel_u8);
    return 1;
}

static void set_file_ro(const char *ansi_path, int readonly)
{
    DWORD a = GetFileAttributesA(ansi_path);
    if (a == INVALID_FILE_ATTRIBUTES) return;
    if (readonly) {
        if (!(a & FILE_ATTRIBUTE_READONLY)) SetFileAttributesA(ansi_path, a | FILE_ATTRIBUTE_READONLY);
    } else {
        if (a & FILE_ATTRIBUTE_READONLY) SetFileAttributesA(ansi_path, a & ~FILE_ATTRIBUTE_READONLY);
    }
}

/* quote a UTF-8 path for git command line */
static void quote_append(char *dst, size_t dstsz, const char *s)
{
    if (strlen(dst) > 0 && dst[strlen(dst) - 1] != ' ')
        strncat(dst, " ", dstsz - strlen(dst) - 1);
    strncat(dst, "\"", dstsz - strlen(dst) - 1);
    strncat(dst, s, dstsz - strlen(dst) - 1);
    strncat(dst, "\"", dstsz - strlen(dst) - 1);
}

/* ---------- optional configuration & auto-sync launcher ---------- */
static void load_bridge_config(void)
{
    char path[MAX_PATH];
    FILE *f;
    char line[1024];
    tool_path("bridge.ini", path, sizeof(path));
    f = fopen(path, "rb");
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
        if (_stricmp(p, "AutoImport") == 0) g_auto_import = (atoi(v) != 0);
        else if (_stricmp(p, "PullOnGet") == 0) g_pull_on_get = (atoi(v) != 0);
        else if (_stricmp(p, "ClosePB9OnGet") == 0) g_close_pb9_on_get = (atoi(v) != 0);
        else if (_stricmp(p, "OnlineImportOnGet") == 0) g_online_import = (atoi(v) != 0);
        else if (_stricmp(p, "PushOnCheckin") == 0) g_push_on_checkin = (atoi(v) != 0);
        else if (_stricmp(p, "RebaseBeforePush") == 0) g_rebase_before_push = (atoi(v) != 0);
        else if (_stricmp(p, "MergeTool") == 0 && *v) {
            strncpy(g_merge_tool, v, MAXANSI - 1); g_merge_tool[MAXANSI - 1] = '\0';
            /* plain exe path: normalize to backslashes (CreateProcessA fails
             * on forward-slash executables). Templates containing {tags} keep
             * their verbatim slashes — /base: style switches must survive. */
            if (!strchr(g_merge_tool, '{')) slash_to_back(g_merge_tool);
        }
        else if (_stricmp(p, "FetchOnQuery") == 0) g_fetch_on_query = (atoi(v) != 0);
        else if (_stricmp(p, "FetchThrottleSec") == 0) {
            int sec = atoi(v);
            if (sec > 0) g_fetch_throttle_ms = (DWORD)sec * 1000;
        }
        else if (_stricmp(p, "QueryStatusExtra") == 0) {
            g_query_status_extra = (long)strtol(v, NULL, 0);
        }
        else if (_stricmp(p, "SyncExe") == 0 && *v) {
            strncpy(g_sync_exe, v, MAXU8 - 1); g_sync_exe[MAXU8 - 1] = '\0';
        }
        else if (_stricmp(p, "Importer") == 0 && *v) {
            strncpy(g_importer, v, MAXU8 - 1); g_importer[MAXU8 - 1] = '\0';
        }
        else if (_stricmp(p, "Repo") == 0 && *v) {
            strncpy(g_repo_u8, v, MAXU8 - 1); g_repo_u8[MAXU8 - 1] = '\0';
            back_to_slash(g_repo_u8);
        }
        else if (_stricmp(p, "PBW") == 0 && *v) {
            g_ini_has_pbw = 1;
        }
        else if (_stricmp(p, "PB90") == 0 && *v) {
            g_ini_has_pb90 = 1;
        }
        /* Project=/WSObjects=/StateFile= are retired (plan B): importer paths
         * now derive from each connection's LocalRoot; leftover keys in old
         * bridge.ini files are simply ignored. */
        else if (_stricmp(p, "ExcludeFile") == 0 && *v) {
            strncpy(g_exclude_file, v, MAXU8 - 1); g_exclude_file[MAXU8 - 1] = '\0';
        }
    }
    fclose(f);
}

/* Per-repo importer state file name: import_state_<sanitized repo base>.txt
 * so simultaneous projects never share a resume marker. */
static void repo_state_name(const char *repo_u8, char *out, size_t sz)
{
    const char *p1 = strrchr(repo_u8, '/'), *p2 = strrchr(repo_u8, '\\');
    const char *base = (p1 > p2 ? p1 : p2);
    char clean[64];
    int i = 0;
    base = base ? base + 1 : repo_u8;
    for (; *base && i < 40; base++) {
        char c = *base;
        int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                 (c >= '0' && c <= '9') || c == '_' || c == '-';
        clean[i++] = ok ? c : '_';
    }
    clean[i] = '\0';
    if (!clean[0]) strcpy(clean, "repo");
    snprintf(out, sz, "import_state_%s.txt", clean);
}

/* Snapshot the current connection's importer paths as a pending job. */
static void import_enqueue(GITCTX *ctx)
{
    if (!g_online_import || !ctx || !ctx->active) return;
    if (!ctx->imp_project[0] || !ctx->imp_wso[0] || !ctx->imp_state[0]) return;
    EnterCriticalSection(&g_git_cs);
    strncpy(g_job_proj, ctx->imp_project, MAXU8 - 1); g_job_proj[MAXU8 - 1] = '\0';
    strncpy(g_job_wso, ctx->imp_wso, MAXU8 - 1); g_job_wso[MAXU8 - 1] = '\0';
    strncpy(g_job_state, ctx->imp_state, MAXU8 - 1); g_job_state[MAXU8 - 1] = '\0';
    g_last_get_tick = GetTickCount();
    g_get_dirty = 1;
    LeaveCriticalSection(&g_git_cs);
}

/* Find an exact entry in a NUL-separated list, case-insensitive, returning the
 * original spelling from the list (git paths are case-sensitive even though
 * our matching is not). */
static const char *find_nul_list(const char *list, size_t listsz, const char *item)
{
    const char *p = list;
    const char *end = list + listsz;
    size_t n = strlen(item);
    while (p < end && *p) {
        if (strlen(p) == n && _strnicmp(p, item, n) == 0) return p;
        p += strlen(p) + 1;
    }
    return NULL;
}

static int run_importer_batch(const char *args, const char *outpath)
{
    char cmdline[MAXU8 * 4];
    wchar_t wcmd[MAXU8 * 4];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    SECURITY_ATTRIBUTES sa;
    HANDLE hOut, hNul;
    DWORD rc = 1;

    snprintf(cmdline, sizeof(cmdline), "\"%s\" %s", g_importer, args);
    utf8_to_wide(cmdline, wcmd, MAXU8 * 4);
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    hOut = CreateFileA(outpath, GENERIC_WRITE, FILE_SHARE_READ, &sa,
                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    hNul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       &sa, OPEN_EXISTING, 0, NULL);
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = hNul;
    si.hStdOutput = hOut;
    si.hStdError = hOut;
    if (CreateProcessW(NULL, wcmd, NULL, NULL, TRUE, CREATE_NO_WINDOW,
                       NULL, NULL, &si, &pi)) {
        if (WaitForSingleObject(pi.hProcess, 180000) == WAIT_OBJECT_0)
            GetExitCodeProcess(pi.hProcess, &rc);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        pb_log("online import CreateProcessW failed err=%lu", (unsigned long)GetLastError());
    }
    if (hOut != INVALID_HANDLE_VALUE) CloseHandle(hOut);
    if (hNul != INVALID_HANDLE_VALUE) CloseHandle(hNul);
    return (int)rc;
}

/* Run one target's incremental ORCA import loop (small batches, crash-safe). */
static void run_online_import_target(const char *proj, const char *wso,
                                     const char *state, const char *outpath)
{
    char args[MAXU8 * 2];
    int batch = 20, round, stall = 0, rc;
    pb_log("online import start project=%s wso=%s", proj, wso);
    for (round = 0; round < 250; round++) {
        FILE *f;
        int done = 0, okcount = -1;
        snprintf(args, sizeof(args),
                 "\"%s\" \"%s\" --state \"%s\" --exclude \"%s\" --limit %d",
                 proj, wso, state, g_exclude_file, batch);
        rc = run_importer_batch(args, outpath);
        f = fopen(outpath, "rb");
        if (f) {
            char line[512];
            while (fgets(line, sizeof(line), f)) {
                if (strstr(line, "selected 0 objects")) { done = 1; break; }
                if (strncmp(line, "DONE: ok=", 9) == 0) okcount = atoi(line + 9);
            }
            fclose(f);
        }
        if (done) { pb_log("online import: no pending objects"); break; }
        if (rc == 0 || rc == 4) {
            if (okcount > 0) {
                stall = 0;
                if (batch < 20) batch = 20;
            } else if (++stall >= 3) {
                pb_log("online import stopped: %d batches with no progress (rc=%d)", stall, rc);
                break;
            }
            continue;
        }
        pb_log("online import batch crashed rc=%d, reducing limit", rc);
        batch /= 2;
        stall++;
        if (batch < 1 || stall >= 6) {
            pb_log("online import stopped after repeated crashes");
            break;
        }
    }
    pb_log("online import finished after %d batches", round);
}

/* Enumerate every secondary target's ws_objects under the workspace root.
 * Each target gets its own state file; same-named PBLs/objects in different
 * targets therefore never collide in the importer's incremental cache. */
static void import_ws_tree(const char *dir, int depth, const char *state,
                           const char *outpath, const char *primary_wso)
{
    char pat[MAXU8], sub[MAXU8], sub_state[MAXU8];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    if (depth > 4) return;
    snprintf(pat, sizeof(pat), "%s\\*", dir);
    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const char *slash;
        unsigned long hash = 2166136261UL;
        const char *q;
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        snprintf(sub, sizeof(sub), "%s\\%s", dir, fd.cFileName);
        if (_stricmp(fd.cFileName, "ws_objects") == 0) {
            if (_stricmp(sub, primary_wso) != 0) {
                for (q = sub; *q; q++) {
                    hash ^= (unsigned char)*q;
                    hash *= 16777619UL;
                }
                slash = strrchr(state, '\\');
                if (slash) {
                    snprintf(sub_state, sizeof(sub_state), "%.*s\\%s_%08lx.txt",
                             (int)(slash - state), state,
                             "pbgitbridge_state", hash);
                } else {
                    snprintf(sub_state, sizeof(sub_state), "%s_%08lx.txt", state, hash);
                }
                run_online_import_target(dir, sub, sub_state, outpath);
            }
            continue; /* never recurse into ws_objects itself */
        }
        import_ws_tree(sub, depth + 1, state, outpath, primary_wso);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

/* Debounced online ORCA import after a Get Latest Version finishes.
 * PB9's batch Get stages .sr* files then deletes them without importing them
 * into PBL, and we verified ORCA can write PBL while PB9 is running (PBLs are
 * not exclusively locked). So once SccGet activity settles for 6 seconds we
 * run the incremental importer in small batches silently - no dialogs, no PB9
 * restart. Small batches avoid an ORCA crash seen when importing >10 objects
 * in a single session. */
static DWORD WINAPI online_import_watch(LPVOID param)
{
    (void)param;
    for (;;) {
        DWORD now, idle;
        char proj[MAXU8], wso[MAXU8], state[MAXU8];
        Sleep(2000);
        now = GetTickCount();
        if (!g_get_dirty || !g_last_get_tick) continue;
        idle = (int)(now - g_last_get_tick) >= 0 ? now - g_last_get_tick : 0;
        if (idle < 6000) continue;
        EnterCriticalSection(&g_git_cs);
        g_get_dirty = 0;
        memcpy(proj, g_job_proj, MAXU8); g_job_proj[0] = '\0';
        memcpy(wso, g_job_wso, MAXU8);   g_job_wso[0] = '\0';
        memcpy(state, g_job_state, MAXU8); g_job_state[0] = '\0';
        LeaveCriticalSection(&g_git_cs);
        if (!g_online_import) continue;
        if (!proj[0] || !wso[0] || !state[0]) continue;
        {
            char outpath[MAX_PATH];
            GetTempPathA(MAX_PATH, outpath);
            snprintf(outpath + strlen(outpath), MAX_PATH - strlen(outpath),
                     "pbgitbridge_online_out_%lu.txt", (unsigned long)GetCurrentProcessId());
            run_online_import_target(proj, wso, state, outpath);
            import_ws_tree(proj, 0, state, outpath, wso);
        }
    }
    return 0;
}

/* Auto-detect the .pbw sitting in the workspace directory PB passes to
 * SccOpenProject (PB keeps the .pbw in the LocalRoot dir). When several
 * .pbw exist, prefer the one named after the directory (PB convention),
 * e.g. dir "demoapp" -> "DemoApp.pbw". */
static void auto_detect_pbw(const char *local_ansi)
{
    char pat[MAXANSI], found[MAXANSI] = "", dirlc[MAXANSI];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    char *slash, *dot;
    const char *base;
    if (g_pbw_auto[0] || !local_ansi || !local_ansi[0]) return;
    slash = strrchr(local_ansi, '\\');
    base = slash ? slash + 1 : local_ansi;
    snprintf(dirlc, sizeof(dirlc), "%s", base);
    _strlwr(dirlc);
    dot = strrchr(dirlc, '.');
    if (dot) *dot = '\0';

    snprintf(pat, sizeof(pat), "%s\\*.pbw", local_ansi);
    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        char namelc[MAX_PATH];
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!found[0])
            snprintf(found, sizeof(found), "%s\\%s", local_ansi, fd.cFileName);
        snprintf(namelc, sizeof(namelc), "%s", fd.cFileName);
        _strlwr(namelc);
        if ((dot = strrchr(namelc, '.')) != NULL) *dot = '\0';
        if (strcmp(namelc, dirlc) == 0) {
            snprintf(found, sizeof(found), "%s\\%s", local_ansi, fd.cFileName);
            break; /* dir-name match wins */
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    if (found[0]) {
        snprintf(g_pbw_auto, sizeof(g_pbw_auto), "%s", found);
        pb_log("  auto-detect pbw: %s", found);
    }
}

/* PB90.EXE via Sybase install registry (Location value), then common roots.
 * The 32-bit DLL's HKLM read is WOW64-redirected into WOW6432Node, which is
 * where the 32-bit installer writes; retry with the 64-bit view as fallback. */
static int reg_pb90(char *out, int outsz)
{
    HKEY hk;
    LONG rc;
    char loc[MAXANSI];
    DWORD type, sz;
    static const REGSAM views[] = { KEY_READ, KEY_READ | KEY_WOW64_64KEY };
    int v;
    for (v = 0; v < 2; v++) {
        rc = RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                           "SOFTWARE\\Sybase\\PowerBuilder\\9.0", 0, views[v], &hk);
        if (rc != ERROR_SUCCESS) continue;
        sz = sizeof(loc);
        rc = RegQueryValueExA(hk, "Location", NULL, &type, (BYTE *)loc, &sz);
        RegCloseKey(hk);
        if (rc == ERROR_SUCCESS && type == REG_SZ && loc[0]) {
            snprintf(out, outsz, "%s\\PowerBuilder 9.0\\PB90.EXE", loc);
            if (GetFileAttributesA(out) != INVALID_FILE_ATTRIBUTES) return 1;
        }
    }
    return 0;
}

static void auto_detect_pb90(void)
{
    static const char *roots[] = { "E:\\Sybase", "D:\\Sybase", "C:\\Sybase",
        "C:\\Program Files (x86)\\Sybase", "C:\\Program Files\\Sybase" };
    int k;
    char p[MAXANSI];
    if (g_pb90_auto[0]) return;
    if (reg_pb90(g_pb90_auto, sizeof(g_pb90_auto))) {
        pb_log("  auto-detect pb90: %s", g_pb90_auto);
        return;
    }
    for (k = 0; k < 5; k++) {
        snprintf(p, sizeof(p), "%s\\PowerBuilder 9.0\\PB90.EXE", roots[k]);
        if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) {
            snprintf(g_pb90_auto, sizeof(g_pb90_auto), "%s", p);
            pb_log("  auto-detect pb90 (path): %s", p);
            return;
        }
    }
}

/* Launch PBGitSync.exe detached so it survives PB9 closing/reopening.
 * A 30s guard prevents duplicate launches from batch SccGet calls. */
static void spawn_sync(const char *args)
{
    char cmdline[MAXU8 * 2];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    DWORD now = GetTickCount();
    BOOL ok;

    if (!g_auto_import) return;
    EnterCriticalSection(&g_sync_cs);
    if (g_last_sync_tick && (int)(now - g_last_sync_tick) >= 0 &&
        now - g_last_sync_tick < 30000) {
        pb_log("spawn_sync skipped (recent sync in progress)");
        LeaveCriticalSection(&g_sync_cs);
        return;
    }
    if (GetFileAttributesA(g_sync_exe) == INVALID_FILE_ATTRIBUTES) {
        pb_log("spawn_sync: %s not found", g_sync_exe);
        LeaveCriticalSection(&g_sync_cs);
        return;
    }
    char extra[MAXANSI * 2] = "";
    size_t used = 0;
    if (!g_ini_has_pbw && g_pbw_auto[0])
        used += (size_t)snprintf(extra + used, sizeof(extra) - used,
                                 " --pbw \"%s\"", g_pbw_auto);
    if (!g_ini_has_pb90) {
        auto_detect_pb90();
        if (g_pb90_auto[0])
            used += (size_t)snprintf(extra + used, sizeof(extra) - used,
                                     " --pb90 \"%s\"", g_pb90_auto);
    }
    snprintf(cmdline, sizeof(cmdline), "\"%s\" %s%s", g_sync_exe, args ? args : "", extra);
    memset(&si, 0, sizeof(si)); si.cb = sizeof(si);
    memset(&pi, 0, sizeof(pi));
    ok = CreateProcessA(NULL, cmdline, NULL, NULL, FALSE,
                        CREATE_NEW_CONSOLE | CREATE_NEW_PROCESS_GROUP | CREATE_BREAKAWAY_FROM_JOB,
                        NULL, NULL, &si, &pi);
    if (!ok) {
        ok = CreateProcessA(NULL, cmdline, NULL, NULL, FALSE,
                            CREATE_NEW_CONSOLE | CREATE_NEW_PROCESS_GROUP,
                            NULL, NULL, &si, &pi);
    }
    if (ok) {
        g_last_sync_tick = now;
        pb_log("spawn_sync OK: %s", cmdline);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    } else {
        pb_log("spawn_sync FAILED %lu: %s", GetLastError(), cmdline);
    }
    LeaveCriticalSection(&g_sync_cs);
}

/* ---------- DLL entry ---------- */
BOOL WINAPI DllMain(HINSTANCE hInst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        g_hInst = hInst;
        InitializeCriticalSection(&g_cs);
        InitializeCriticalSection(&g_git_cs);
        InitializeCriticalSection(&g_sync_cs);
        InitializeCriticalSection(&g_co_cs);
        g_cs_ready = 1;
        init_tool_dir();
        tool_path("PBGitSync.exe", g_sync_exe, sizeof(g_sync_exe));
        tool_path("pbgit_import.exe", g_importer, sizeof(g_importer));
        tool_path("import_exclude.txt", g_exclude_file, sizeof(g_exclude_file));
        tool_path("checkedout.txt", g_co_file, sizeof(g_co_file));
        co_load();
        pb_log("=== PBGitBridge loaded (PID %lu) ===", (unsigned long)GetCurrentProcessId());
    } else if (reason == DLL_PROCESS_DETACH) {
        pb_log("=== PBGitBridge unloaded ===");
        if (g_cs_ready) { DeleteCriticalSection(&g_co_cs); DeleteCriticalSection(&g_sync_cs); DeleteCriticalSection(&g_git_cs); DeleteCriticalSection(&g_cs); g_cs_ready = 0; }
    }
    return TRUE;
}

/* ---------- MSSCCI exports ---------- */
__declspec(dllexport) LONG __cdecl SccGetVersion(void)
{
    pb_log("SccGetVersion -> 0x00010003");
    return 0x00010003L; /* 1.3 */
}

__declspec(dllexport) SCCRTN __cdecl SccGetProviderName(LPSTR lpProviderName)
{
    if (lpProviderName) {
        scc_copy(lpProviderName, PROVIDER_NAME, SCC_NAME_LEN);
    }
    return SCC_OK;
}

__declspec(dllexport) SCCRTN __cdecl SccInitialize(
    LPVOID *ppContext, HWND hWnd, LPCSTR lpCallerName,
    LPSTR lpSccName, LPLONG lpSccCaps, LPSTR lpAuxPathLabel,
    LPLONG pnCheckoutCommentLen, LPLONG pnCommentLen)
{
    (void)hWnd; (void)lpCallerName;
    pb_log("SccInitialize caller=%s", lpCallerName ? lpCallerName : "(null)");
    load_bridge_config();
    ensure_agent_running();
    pb_log("  config: auto_import=%d pull_on_get=%d close_pb9_on_get=%d online_import=%d push_on_checkin=%d rebase_before_push=%d fetch_on_query=%d fetch_throttle_ms=%lu query_status_extra=0x%lx sync_exe=%s mergetool=%s",
           g_auto_import, g_pull_on_get, g_close_pb9_on_get, g_online_import,
           g_push_on_checkin, g_rebase_before_push, g_fetch_on_query,
           (unsigned long)g_fetch_throttle_ms, g_query_status_extra, g_sync_exe,
           g_merge_tool[0] ? g_merge_tool : "(auto)");
    if (!g_watch_thread) {
        HMODULE hSelf = NULL;
        /* Pin the DLL: the watcher thread runs forever, so a FreeLibrary
         * during PB9 shutdown must not unload the module underneath it -
         * otherwise the next loop iteration jumps into freed memory
         * (0xc0000005 reported as "PBGitBridge.dll_unloaded"). The OS
         * reclaims the pinned module at process exit. */
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN |
                                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                                (LPCWSTR)(uintptr_t)&online_import_watch,
                                &hSelf))
            pb_log("  module pin failed err=%lu", (unsigned long)GetLastError());
        g_watch_thread = CreateThread(NULL, 0, online_import_watch, NULL, 0, NULL);
        pb_log("  online import watcher started handle=%p", (void *)g_watch_thread);
    }
    if (!ppContext || !lpSccName || !lpSccCaps) return SCC_E_INITIALIZEFAILED;
    memset(&g_ctx, 0, sizeof(g_ctx));
    *ppContext = &g_ctx;
    scc_copy(lpSccName, PROVIDER_NAME, SCC_NAME_LEN);
    if (lpAuxPathLabel) {
        scc_copy(lpAuxPathLabel, "Git Repository", SCC_AUXLABEL_LEN);
        lpAuxPathLabel[SCC_AUXLABEL_LEN] = '\0';
    }
    /* Conservative capability set: no batch, no events, no dir status, no UI popups */
    *lpSccCaps = SCC_CAP_REMOVE | SCC_CAP_RENAME |
                 SCC_CAP_CHECKOUT_ALL | SCC_CAP_CHECKIN_ALL |
                 SCC_CAP_UNDO_CHECKOUT_ALL | SCC_CAP_QUERYINFO |
                 SCC_CAP_GETPROJPATH | SCC_CAP_COMMENTCHECKIN |
                 SCC_CAP_COMMENTADD | SCC_CAP_TEXTOUT | SCC_CAP_RUNSCC |
                 SCC_CAP_MULTICHECKOUT | SCC_CAP_REENTRANT |
                 0x10000000L; /* SCC_CAP_DIFFALWAYS: diff controlled files in any state */
    if (pnCheckoutCommentLen) *pnCheckoutCommentLen = 0;
    if (pnCommentLen) *pnCommentLen = 255;
    pb_log("SccInitialize caps=0x%lx", *lpSccCaps);
    return SCC_OK;
}

__declspec(dllexport) SCCRTN __cdecl SccUninitialize(LPVOID pContext)
{
    GITCTX *ctx = (GITCTX *)pContext;
    pb_log("SccUninitialize");
    if (ctx) ctx->active = 0;
    return SCC_OK;
}

__declspec(dllexport) SCCRTN __cdecl SccOpenProject(
    LPVOID pContext, HWND hWnd, LPSTR lpUser, LPSTR lpProjName,
    LPCSTR lpLocalProjPath, LPSTR lpAuxProjPath, LPCSTR lpComment,
    LPTEXTOUTPROC lpTextOutProc, LONG dwFlags)
{
    GITCTX *ctx = (GITCTX *)pContext;
    char root_u8[MAXU8];
    char cmd[MAXU8 * 2];
    char out[MAXANSI];
    char *p;

    (void)hWnd; (void)lpComment; (void)lpTextOutProc;
    pb_log("SccOpenProject user=%s proj=%s local=%s aux=%s flags=0x%lx",
           lpUser ? lpUser : "", lpProjName ? lpProjName : "",
           lpLocalProjPath ? lpLocalProjPath : "",
           lpAuxProjPath ? lpAuxProjPath : "", (unsigned long)dwFlags);
    if (!ctx || !lpLocalProjPath) return SCC_E_INVALIDFILEPATH;
    if (ctx->active) return SCC_OK;
    pb_log("  open: local len=%d", (int)strlen(lpLocalProjPath));
    auto_detect_pbw(lpLocalProjPath);
    load_persisted_tracked();

    if (!find_repo_root(lpLocalProjPath, root_u8, sizeof(root_u8))) {
        if (dwFlags & SCC_OP_CREATEIFNEW) {
            char dir_u8[MAXU8];
            if (ansi_to_utf8(lpLocalProjPath, dir_u8, sizeof(dir_u8)) <= 0)
                return SCC_E_COULDNOTCREATEPROJECT;
            back_to_slash(dir_u8);
            snprintf(cmd, sizeof(cmd), "-C \"%s\" init -q", dir_u8);
            if (git_run(cmd, out, sizeof(out), GIT_TIMEOUT_MS) != 0)
                return SCC_E_COULDNOTCREATEPROJECT;
            if (!find_repo_root(lpLocalProjPath, root_u8, sizeof(root_u8)))
                return SCC_E_COULDNOTCREATEPROJECT;
        } else {
            return SCC_E_UNKNOWNPROJECT;
        }
    }

    utf8_to_ansi(root_u8, ctx->repo_ansi, sizeof(ctx->repo_ansi));
    strncpy(ctx->repo_utf8, root_u8, MAXU8 - 1);
    ctx->repo_utf8[MAXU8 - 1] = '\0';
    back_to_slash(ctx->repo_utf8); /* forward slashes for git.exe */
    if (lpUser) strncpy(ctx->user_ansi, lpUser, SCC_USER_LEN);
    ctx->active = 1;

    /* Record junction alias -> real directory for virtual PB9 object paths */
    {
        char link_u8[MAXU8], target_u8[MAXU8];
        size_t n;
        if (ansi_to_utf8(lpLocalProjPath, link_u8, sizeof(link_u8)) > 0) {
            slash_to_back(link_u8);
            n = strlen(link_u8);
            while (n > 0 && (link_u8[n - 1] == '\\' || link_u8[n - 1] == '/')) link_u8[--n] = '\0';
            resolve_real_u8(lpLocalProjPath, target_u8, sizeof(target_u8));
            slash_to_back(target_u8);
            n = strlen(target_u8);
            while (n > 0 && target_u8[n - 1] == '\\') target_u8[--n] = '\0';
            if (*target_u8 && _strnicmp(link_u8, target_u8, strlen(link_u8)) != 0) {
                strncpy(g_link_u8, link_u8, MAXU8 - 1); g_link_u8[MAXU8 - 1] = '\0';
                strncpy(g_target_u8, target_u8, MAXU8 - 1); g_target_u8[MAXU8 - 1] = '\0';
                pb_log("  junction map: %s -> %s", g_link_u8, g_target_u8);
            }
        }
    }

    if (lpAuxProjPath) {
        scc_copy(lpAuxProjPath, ctx->repo_ansi, SCC_PRJPATH_LEN);
    }
    if (lpProjName) {
        p = strrchr(ctx->repo_ansi, '\\');
        scc_copy(lpProjName, p ? p + 1 : ctx->repo_ansi, SCC_PRJPATH_LEN);
    }
    /* Repos other than the configured production one are test sandboxes;
     * keep their checked-out marks in a separate file so tests can never
     * overwrite the production list. */
    if (*g_repo_u8 && _stricmp(ctx->repo_utf8, g_repo_u8) != 0) {
        char tname[MAX_PATH];
        const char *base = strrchr(ctx->repo_utf8, '/');
        _snprintf(tname, sizeof(tname), "checkedout_%s.txt",
                  (base && base[1]) ? base + 1 : "test");
        tname[MAX_PATH - 1] = '\0';
        tool_path(tname, g_co_file, sizeof(g_co_file));
        EnterCriticalSection(&g_co_cs);
        g_checkedout_len = 0;
        g_checkedout[0] = '\0';
        LeaveCriticalSection(&g_co_cs);
        co_load();
        pb_log("  isolated repo: checked-out list -> %s", g_co_file);
    }

    /* Plan B: importer paths derive from this connection, not bridge.ini —
     * multiple projects on one machine each get their own import scope. */
    {
        char proj[MAXU8];
        size_t n;
        pb_log("  derive: local len=%d", lpLocalProjPath ? (int)strlen(lpLocalProjPath) : -1);
        strncpy(proj, lpLocalProjPath, MAXU8 - 1); proj[MAXU8 - 1] = '\0';
        n = strlen(proj);
        while (n > 0 && (proj[n - 1] == '\\' || proj[n - 1] == '/')) proj[--n] = '\0';
        strncpy(ctx->imp_project, proj, MAXU8 - 1); ctx->imp_project[MAXU8 - 1] = '\0';
        snprintf(ctx->imp_wso, MAXU8, "%s\\ws_objects", proj);
        if (GetFileAttributesA(ctx->imp_wso) == INVALID_FILE_ATTRIBUTES) {
            pb_log("  online import: no ws_objects under %s (auto import off)", proj);
            ctx->imp_wso[0] = '\0';
            ctx->imp_state[0] = '\0';
            g_wso_pref[0] = '\0';
        } else {
            char nm[80], legacy[MAXU8];
            if (!rel_path_u8(ctx->repo_utf8, ctx->imp_wso, g_wso_pref, sizeof(g_wso_pref)))
                g_wso_pref[0] = '\0';
            pb_log("  ws rel prefix: [%s]", g_wso_pref);
            repo_state_name(ctx->repo_utf8, nm, sizeof(nm));
            tool_path(nm, ctx->imp_state, MAXU8);
            /* first use of a per-repo state file: seed it from the legacy
             * import_state.txt so already-imported objects are not redone */
            if (GetFileAttributesA(ctx->imp_state) == INVALID_FILE_ATTRIBUTES) {
                tool_path("import_state.txt", legacy, sizeof(legacy));
                if (GetFileAttributesA(legacy) != INVALID_FILE_ATTRIBUTES) {
                    CopyFileA(legacy, ctx->imp_state, TRUE);
                    pb_log("  seeded %s from legacy import_state.txt", nm);
                }
            }
        }
        pb_log("  import paths: project=%s wso=%s state=%s",
               ctx->imp_project, ctx->imp_wso[0] ? ctx->imp_wso : "(none)",
               ctx->imp_state[0] ? ctx->imp_state : "(none)");
    }

    pb_log("SccOpenProject OK repo=%s", ctx->repo_ansi);
    return SCC_OK;
}

__declspec(dllexport) SCCRTN __cdecl SccCloseProject(LPVOID pContext)
{
    GITCTX *ctx = (GITCTX *)pContext;
    pb_log("SccCloseProject");
    if (ctx) ctx->active = 0;
    return SCC_OK;
}

__declspec(dllexport) SCCRTN __cdecl SccGetProjPath(
    LPVOID pContext, HWND hWnd, LPSTR lpUser, LPSTR lpProjName,
    LPSTR lpLocalPath, LPSTR lpAuxProjPath, BOOL bAllowChangePath, LPBOOL pbNew)
{
    GITCTX *ctx = (GITCTX *)pContext;
    char root_u8[MAXU8];
    char root_ansi[MAXANSI];
    char *p;
    (void)hWnd; (void)bAllowChangePath;
    pb_log("SccGetProjPath local=%s", lpLocalPath ? lpLocalPath : "");
    if (ctx && ctx->active) {
        strncpy(root_ansi, ctx->repo_ansi, sizeof(root_ansi) - 1);
        root_ansi[sizeof(root_ansi) - 1] = 0;
    } else if (lpLocalPath && find_repo_root(lpLocalPath, root_u8, sizeof(root_u8))) {
        slash_to_back(root_u8);
        utf8_to_ansi(root_u8, root_ansi, sizeof(root_ansi));
    } else {
        return SCC_E_UNKNOWNPROJECT;
    }
    if (lpAuxProjPath) { scc_copy(lpAuxProjPath, root_ansi, SCC_PRJPATH_LEN); }
    if (lpProjName) { p = strrchr(root_ansi, '\\'); scc_copy(lpProjName, p ? p + 1 : root_ansi, SCC_PRJPATH_LEN); }
    if (pbNew) *pbNew = FALSE;
    (void)lpUser;
    return SCC_OK;
}

/* exact match in a NUL-separated list (git -z output) */
static int in_nul_list(const char *list, size_t listsz, const char *item, int skip3)
{
    const char *p = list;
    const char *end = list + listsz;
    size_t n = strlen(item);
    while (p < end && *p) {
        const char *name = skip3 ? p + 3 : p;
        if (name < end && strlen(name) == n && _strnicmp(name, item, n) == 0) return 1;
        p += strlen(p) + 1;
    }
    return 0;
}

/* PB9 resolves workspace targets (e.g. demoapp.pbt, PBL objects) in the
 * workspace root, while Git tracks PB9's text exports under ws_objects/.
 * Map a repo-relative path to the actually tracked export path when needed. */
static int map_ws_rel(const char *rel, const char *tracked, size_t tracked_len,
                      char *out, int outsz)
{
    const char *slash, *base, *dot;
    size_t dirlen;

    if (in_nul_list(tracked, tracked_len, rel, 0)) {
        strncpy(out, rel, (size_t)outsz - 1);
        out[outsz - 1] = '\0';
        return 1;
    }
    slash = strrchr(rel, '/');
    if (!slash) {
        /* object directly under repo root (e.g. flat export in a bare test repo) */
        snprintf(out, (size_t)outsz, "ws_objects/%s", rel);
        if (in_nul_list(tracked, tracked_len, out, 0)) return 1;
        return 0;
    }
    base = slash + 1;
    dirlen = (size_t)(slash - rel);
    if (dirlen >= 11 && memcmp(rel + dirlen - 11, "/ws_objects", 11) == 0) return 0;

    /* <dir>/<file> -> <dir>/ws_objects/<file> */
    snprintf(out, (size_t)outsz, "%.*s/ws_objects/%s", (int)dirlen, rel, base);
    if (in_nul_list(tracked, tracked_len, out, 0)) return 1;

    /* <dir>/<lib>.pbl -> <dir>/ws_objects/<lib>.pbt or .pbg */
    dot = strrchr(base, '.');
    if (dot && _stricmp(dot, ".pbl") == 0) {
        snprintf(out, (size_t)outsz, "%.*s/ws_objects/%.*s.pbt",
                 (int)dirlen, rel, (int)(dot - base), base);
        if (in_nul_list(tracked, tracked_len, out, 0)) return 1;
        snprintf(out, (size_t)outsz, "%.*s/ws_objects/%.*s.pbg",
                 (int)dirlen, rel, (int)(dot - base), base);
        if (in_nul_list(tracked, tracked_len, out, 0)) return 1;
    }

    /* Sub-target fallback: main and sub targets share one PBL set, so the
     * tracked source of a sub-target object lives in the workspace root's
     * ws_objects. <proj>/update/<file> -> <proj>/ws_objects/<file>. */
    if (g_wso_pref[0]) {
        size_t wlen = strlen(g_wso_pref);
        size_t plen = wlen > 11 ? wlen - 11 : 0; /* strip "/ws_objects" */
        if (plen > 0 && dirlen > plen &&
            _strnicmp(rel, g_wso_pref, plen) == 0 && rel[plen] == '/') {
            snprintf(out, (size_t)outsz, "%s/%s", g_wso_pref, base);
            if (in_nul_list(tracked, tracked_len, out, 0)) return 1;
            if (dot && _stricmp(dot, ".pbl") == 0) {
                snprintf(out, (size_t)outsz, "%s/%.*s.pbt",
                         g_wso_pref, (int)(dot - base), base);
                if (in_nul_list(tracked, tracked_len, out, 0)) return 1;
                snprintf(out, (size_t)outsz, "%s/%.*s.pbg",
                         g_wso_pref, (int)(dot - base), base);
                if (in_nul_list(tracked, tracked_len, out, 0)) return 1;
            }
        }
    }

    return 0;
}

/* Read-only remote freshness check for "Refresh Status".
 * A throttled `git fetch` updates only remote-tracking refs - it never touches HEAD,
 * the working tree, ws_objects or PBL files, and never produces a merge
 * conflict.  The diff against @{upstream} tells us exactly which tracked paths
 * have newer commits on the remote, so SccQueryInfo can flag only those
 * objects as SCC_STATUS_OUTOFDATE (PBSCC-style "remote has a newer version"). */
static void refresh_remote_status(GITCTX *ctx, DWORD now)
{
    char cmd[MAXU8 * 2], out[MAXANSI];
    int rc;
    DWORD t0, t1;

    if (!g_fetch_on_query) return;
    if (g_git_fail_tick && (int)(now - g_git_fail_tick) >= 0 &&
        now - g_git_fail_tick < GIT_FAIL_BACKOFF_MS) return;
    if (g_last_fetch_tick && (int)(now - g_last_fetch_tick) >= 0 &&
        now - g_last_fetch_tick < g_fetch_throttle_ms) return;
    if (InterlockedCompareExchange(&g_fetch_busy, 1, 0) != 0) return;

    t0 = GetTickCount();
    snprintf(cmd, sizeof(cmd), "-C \"%s\" fetch --no-tags origin", ctx->repo_utf8);
    rc = git_run(cmd, out, sizeof(out), 45000);
    g_last_fetch_tick = GetTickCount();
    /* If spawn was blocked (rc=5), allow a retry after 30s instead of 120s. */
    if (rc != 0 && g_fetch_throttle_ms > 30000)
        g_last_fetch_tick -= (g_fetch_throttle_ms - 30000);
    pb_log("  refresh fetch origin rc=%d in %lums", rc, (unsigned long)(GetTickCount() - t0));
    if (rc == 0) {
        snprintf(cmd, sizeof(cmd), "-C \"%s\" rev-parse --short HEAD", ctx->repo_utf8);
        if (git_run(cmd, out, sizeof(out), GIT_TIMEOUT_MS) == 0) {
            strncpy(g_q_head_short, g_raw, sizeof(g_q_head_short) - 1);
            g_q_head_short[sizeof(g_q_head_short) - 1] = '\0';
            char *nl = strpbrk(g_q_head_short, "\r\n");
            if (nl) *nl = '\0';
        }
        snprintf(cmd, sizeof(cmd), "-C \"%s\" rev-parse --short @{upstream}", ctx->repo_utf8);
        if (git_run(cmd, out, sizeof(out), GIT_TIMEOUT_MS) == 0) {
            strncpy(g_q_upstream_short, g_raw, sizeof(g_q_upstream_short) - 1);
            g_q_upstream_short[sizeof(g_q_upstream_short) - 1] = '\0';
            char *nl = strpbrk(g_q_upstream_short, "\r\n");
            if (nl) *nl = '\0';
        }
        snprintf(cmd, sizeof(cmd), "-C \"%s\" diff --name-only -z HEAD..@{upstream}", ctx->repo_utf8);
        if (git_run(cmd, out, sizeof(out), GIT_TIMEOUT_MS) == 0 &&
            g_raw_len < sizeof(g_q_remote_changed)) {
            memcpy(g_q_remote_changed, g_raw, (size_t)g_raw_len + 1);
            g_q_remote_changed_len = g_raw_len;
            g_q_remote_changed_tick = GetTickCount();
        } else {
            g_q_remote_changed_len = 0;
        }
        pb_log("  refresh upstream: HEAD=%s upstream=%s outdate_bytes=%lu",
               g_q_head_short, g_q_upstream_short, (unsigned long)g_q_remote_changed_len);
        /* Force the 30s index/status cache to be rebuilt from fresh refs. */
        g_q_tracked_tick = 0;
        g_q_status_tick = 0;
    }
    t1 = GetTickCount();
    pb_log("  refresh_remote_status total=%lums", (unsigned long)(t1 - t0));
    InterlockedExchange(&g_fetch_busy, 0);
}

static DWORD load_tracked(GITCTX *ctx, char *buf, size_t sz)
{
    char cmd[MAXU8 * 2], out[MAXANSI];
    DWORD now = GetTickCount();
    /* Reuse the recent SccQueryInfo cache (PB9 refreshes hundreds of files in a burst) */
    if (g_q_tracked_tick && (int)(now - g_q_tracked_tick) >= 0 &&
        now - g_q_tracked_tick < QUERY_CACHE_MS && g_q_tracked_len < sz) {
        memcpy(buf, g_q_tracked, (size_t)g_q_tracked_len + 1);
        return g_q_tracked_len;
    }
    snprintf(cmd, sizeof(cmd), "-C \"%s\" -c core.quotepath=false ls-files -z", ctx->repo_utf8);
    if (git_run(cmd, out, sizeof(out), GIT_TIMEOUT_MS) != 0) return 0;
    if (g_raw_len >= sz) return 0;
    memcpy(buf, g_raw, (size_t)g_raw_len + 1);
    if (g_raw_len < sizeof(g_q_tracked)) {
        memcpy(g_q_tracked, g_raw, (size_t)g_raw_len + 1);
        g_q_tracked_len = g_raw_len;
        g_q_tracked_tick = GetTickCount();
    }
    return g_raw_len;
}

/* MSSCCI 1.3 SccQueryInfoEx callback protocol. The interface is undocumented;
 * the structure layout below was reverse-engineered by pbscc-proxy and
 * verified against PB11/PB12.x. PB passes an internal structure pointer as
 * cbParm; we fill one INFOEXCALLBACKPARM per file and call cbFunc. The
 * callback's return value is ignored (same behavior as pbscc). */
typedef struct {
    DWORD cb;      /* structure size */
    DWORD dw1;     /* unknown, observed 0 */
    DWORD status;  /* object status, observed 1 = controlled */
    LPSTR object;  /* object full path */
    LPSTR version; /* object version string */
    DWORD dw2;     /* unknown, observed 0 */
    DWORD dw3;     /* unknown, observed 0 */
    DWORD dw4;     /* unknown, observed 0 */
    DWORD dw5;     /* unknown, observed 0 */
} INFOEXCALLBACKPARM;
typedef int (*INFOEXCALLBACK)(LPVOID cbParm, INFOEXCALLBACKPARM *parm);

/* Look up the HEAD blob hash for one repo-relative UTF-8 path in the cached
 * `git ls-tree -r -z HEAD` output. Each entry is:
 *   "<mode> blob <40-hex sha>\t<path>\0"
 * Returning a per-object version prevents PB12.6 from treating every object
 * as out of sync after an unrelated commit. */
/* Each callback gets its own persistent slot: PB12.6 may keep the version
 * pointer after cbFunc returns instead of copying it immediately. */
#define VER_SLOTS 512
static char g_vers[VER_SLOTS][16];
static char g_vers_empty[16] = "";

static const char *tree_blob_version(const char *rel_u8, long slot)
{
    char *ver = g_vers[(slot >= 0 && slot < VER_SLOTS) ? slot : VER_SLOTS - 1];
    const char *p = g_q_tree, *end = g_q_tree + g_q_tree_len;
    size_t rlen = rel_u8 ? strlen(rel_u8) : 0;
    ver[0] = '\0';
    if (!rlen || !g_q_tree_len) return ver;
    while (p < end) {
        const char *tab = memchr(p, '\t', (size_t)(end - p));
        const char *nul = tab ? memchr(tab + 1, '\0', (size_t)(end - tab - 1)) : NULL;
        size_t plen;
        if (!tab || !nul) break;
        plen = (size_t)(nul - (tab + 1));
        if (plen == rlen && _strnicmp(tab + 1, rel_u8, rlen) == 0 &&
            tab - p >= 52 && memcmp(p + 7, "blob ", 5) == 0) {
            /* PB12.6/PBNative store SCC versions as numeric revision strings
             * (pbscc returns SVN revisions). Emit an 8-digit decimal derived
             * from the blob hash: stable, per-object, and purely numeric. */
            char hex[9];
            unsigned long num;
            memcpy(hex, p + 12, 8);
            hex[8] = '\0';
            num = strtoul(hex, NULL, 16) % 100000000UL;
            snprintf(ver, 16, "%08lu", num);
            return ver;
        }
        p = nul + 1;
    }
    return ver;
}

/* Query status for files in one shot using git ls-files + git status.
 * Shared by SccQueryInfo (PB9 path) and SccQueryInfoEx (PB11+/PB12.6 path):
 * identical status computation, Ex additionally fires the version callback. */
static SCCRTN scc_query_info_impl(
    LPVOID pContext, LONG nFiles, LPCSTR *lpFileNames, LPLONG lpStatus,
    INFOEXCALLBACK cbFunc, LPVOID cbParm)
{
    GITCTX *ctx = (GITCTX *)pContext;
    char cmd[MAXU8 * 2];
    char out[MAXANSI];
    DWORD now = GetTickCount();
    long i;
    int rc1 = 0, rc2 = 0, rc3 = 0, cached = 0;
    INFOEXCALLBACKPARM cbp;

    if (!ctx || !ctx->active) return SCC_E_PROJNOTOPEN;
    if (nFiles <= 0 || !lpFileNames || !lpStatus) return SCC_OK;

    /* PB9 "Refresh Status" calls SccQueryInfo once per object (hundreds of
     * times in a few seconds). Cache the two full-repo git results for 30s,
     * but first do a throttled, non-destructive fetch so remote-only commits
     * can be reported as SCC_STATUS_OUTOFDATE. */
    /* Reload bridge.ini at most once per second so status-bit experiments can
     * be switched without restarting PB9 / replacing the DLL. */
    if (!g_cfg_reload_tick || (int)(now - g_cfg_reload_tick) >= 1000) {
        load_bridge_config();
        g_cfg_reload_tick = now;
        pb_log("  reload config query_status_extra=0x%lx", g_query_status_extra);
    }
    g_q_last_tick = now;
    refresh_remote_status(ctx, now);
    now = GetTickCount();
    if (g_git_fail_tick && (int)(now - g_git_fail_tick) >= 0 &&
        now - g_git_fail_tick < GIT_FAIL_BACKOFF_MS && g_q_tracked_len > 0) {
        cached = 1;
        pb_log("  git spawn blocked: serving stale tracked snapshot (%lu bytes, age=%lums)",
               (unsigned long)g_q_tracked_len, (unsigned long)(now - g_git_fail_tick));
    } else if (g_q_tracked_tick && (int)(now - g_q_tracked_tick) >= 0 &&
        now - g_q_tracked_tick < QUERY_CACHE_MS &&
        g_q_status_tick && (int)(now - g_q_status_tick) >= 0 &&
        now - g_q_status_tick < QUERY_CACHE_MS) {
        cached = 1;
    } else {
        snprintf(cmd, sizeof(cmd), "-C \"%s\" -c core.quotepath=false ls-files -z", ctx->repo_utf8);
        rc1 = git_run(cmd, out, sizeof(out), GIT_TIMEOUT_MS);
        if (rc1 == 0 && g_raw_len < sizeof(g_q_tracked)) {
            memcpy(g_q_tracked, g_raw, (size_t)g_raw_len + 1);
            g_q_tracked_len = g_raw_len;
            g_q_tracked_tick = GetTickCount();
            g_git_fail_tick = 0;
            save_tracked_cache();
        } else if (rc1 != 0) {
            g_git_fail_tick = GetTickCount();
            /* Keep the last good snapshot: an empty result must never turn
             * controlled objects into NOTCONTROLLED (green '+'). */
            if (g_q_tracked_len == 0) load_persisted_tracked();
            if (g_q_tracked_len > 0) { rc1 = 0; cached = 1; }
            else g_q_tracked_tick = 0;
        }
        /* Per-object tip version (blob hash at HEAD) for SccQueryInfoEx.
         * Single ls-tree -r -z call covers the whole repo; keep output in
         * UTF-8 (no ANSI conversion) and preserve the last good snapshot
         * when git spawn is temporarily blocked. */
        snprintf(cmd, sizeof(cmd), "-C \"%s\" ls-tree -r -z HEAD", ctx->repo_utf8);
        rc3 = git_run(cmd, NULL, 0, GIT_TIMEOUT_MS);
        if (rc3 == 0 && g_raw_len < sizeof(g_q_tree)) {
            memcpy(g_q_tree, g_raw, (size_t)g_raw_len + 1);
            g_q_tree_len = g_raw_len;
            g_q_tree_tick = GetTickCount();
        } else if (rc3 == 0) {
            g_q_tree_len = 0;
        }
        snprintf(cmd, sizeof(cmd), "-C \"%s\" -c core.quotepath=false status --porcelain -z --untracked-files=no", ctx->repo_utf8);
        rc2 = git_run(cmd, out, sizeof(out), GIT_TIMEOUT_MS);
        if (rc2 == 0 && g_raw_len < sizeof(g_q_status)) {
            memcpy(g_q_status, g_raw, (size_t)g_raw_len + 1);
            g_q_status_len = g_raw_len;
            g_q_status_tick = GetTickCount();
        } else if (rc2 != 0) {
            g_git_fail_tick = GetTickCount();
            if (g_q_status_tick) rc2 = 0;  /* serve last good status snapshot */
            else g_q_status_tick = 0;
        }
    }

    co_refresh(); /* pick up marks written by other instances */

    if (cbFunc) {
        memset(&cbp, 0, sizeof(cbp));
        cbp.cb = sizeof(cbp);
        cbp.status = 1;
    }

    for (i = 0; i < nFiles; i++) {
        char rel[MAXU8], rel_map[MAXU8];
        long st = SCC_STATUS_NOTCONTROLLED;
        if (!lpFileNames[i] || !rel_path_u8(ctx->repo_utf8, lpFileNames[i], rel, sizeof(rel))) {
            pb_log("  query RAW=[%s] -> rel FAILED", lpFileNames[i] ? lpFileNames[i] : "(null)");
            lpStatus[i] = SCC_STATUS_NOTCONTROLLED;
            continue;
        }
        {
            int in_tracked = (rc1 == 0 || cached) &&
                             map_ws_rel(rel, g_q_tracked, g_q_tracked_len, rel_map, sizeof(rel_map));
            int in_mod = in_tracked && (rc2 == 0 || cached) &&
                         in_nul_list(g_q_status, g_q_status_len, rel_map, 1);
            int in_outdate = in_tracked && !in_mod && g_q_remote_changed_len > 0 &&
                             in_nul_list(g_q_remote_changed, g_q_remote_changed_len, rel_map, 0);
            int in_co = in_tracked && co_has(rel_map);
            if (in_tracked) {
                /* PB9 maps SCC_STATUS_CHECKEDOUT to a green "+"; report
                 * CONTROLLED only for untouched objects so they show the green
                 * dot. After an explicit Check Out, report CHECKEDOUT so PB9's
                 * post-checkout verification succeeds. OUTOFDATE marks objects
                 * whose remote commit is newer than HEAD. */
                st |= SCC_STATUS_CONTROLLED;
                if (in_mod) st |= SCC_STATUS_MODIFIED;
                else if (in_outdate) st |= SCC_STATUS_OUTOFDATE;
                else if (g_query_status_extra) st |= g_query_status_extra;
                if (in_co) st |= SCC_STATUS_CHECKEDOUT | SCC_STATUS_OUTBYUSER;
            }
            pb_log("  query RAW=[%s] rel=[%s] map=[%s] tracked=%d mod=%d outdate=%d co=%d st=0x%lx cached=%d ver=%s",
                   lpFileNames[i], rel, in_tracked ? rel_map : "-", in_tracked, in_mod,
                   in_outdate, in_co, st, cached,
                   in_tracked ? tree_blob_version(rel_map, i) : "-");
            if (cbFunc) {
                /* Mirror pbscc: cb=size, status=1 (controlled), all reserved
                 * fields zero, object = the path PB passed in, version = tip
                 * blob hash of THIS object (empty when not tracked). Leaving
                 * this struct uninitialized makes PB12.6 read random stack
                 * garbage and can crash PBVM126 during a later Check Out. */
                memset(&cbp, 0, sizeof(cbp));
                cbp.cb = sizeof(cbp);
                cbp.status = 1;
                cbp.object = (LPSTR)lpFileNames[i];
                cbp.version = in_tracked ? (LPSTR)tree_blob_version(rel_map, i)
                                         : (LPSTR)g_vers_empty;
                cbFunc(cbParm, &cbp);
            }
        }
        lpStatus[i] = st;
    }
    pb_log("SccQueryInfo nFiles=%ld (cached=%d outdate_bytes=%lu HEAD=%s upstream=%s)",
           nFiles, cached, (unsigned long)g_q_remote_changed_len,
           g_q_head_short, g_q_upstream_short);
    return SCC_OK;
}

/* PB9 calls the plain 1.1 entry; PB11+ / PB12.6 prefer the Ex entry. */
__declspec(dllexport) SCCRTN __cdecl SccQueryInfo(
    LPVOID pContext, LONG nFiles, LPCSTR *lpFileNames, LPLONG lpStatus)
{
    return scc_query_info_impl(pContext, nFiles, lpFileNames, lpStatus, NULL, NULL);
}

/* MSSCCI 1.3: preferred status query of PB11+ (incl. PB12.6). Same status
 * bits as SccQueryInfo plus a per-file version callback into PB internals. */
__declspec(dllexport) SCCRTN __cdecl SccQueryInfoEx(
    LPVOID pContext, LONG nFiles, LPCSTR *lpFileNames, LPLONG lpStatus,
    INFOEXCALLBACK cbFunc, LPVOID cbParm)
{
    pb_log("SccQueryInfoEx nFiles=%ld cbFunc=%p", nFiles, (void *)cbFunc);
    return scc_query_info_impl(pContext, nFiles, lpFileNames, lpStatus, cbFunc, cbParm);
}

/* MSSCCI 1.3 export kept for interface completeness: PB12.x resolves every
 * SCC symbol at load time. We cannot offer objects from source control, so
 * decline politely instead of being absent (pbscc does the same). */
__declspec(dllexport) SCCRTN __cdecl SccAddFromScc(
    LPVOID pContext, HWND hWnd, LPLONG pnFiles, LPCSTR **lplpFileNames)
{
    (void)pContext; (void)hWnd; (void)pnFiles; (void)lplpFileNames;
    pb_log("SccAddFromScc -> SCC_E_OPNOTSUPPORTED");
    return SCC_E_OPNOTSUPPORTED;
}

/* helper: run a git command on a list of files */
/* Derive <dir>/ws_objects/<basename> without requiring the path to already
 * exist in git ls-files. Needed for brand-new objects during Add Source /
 * Check In, which by definition are not yet tracked. */
static int derive_ws_rel(const char *rel, char *out, int outsz)
{
    const char *slash;
    size_t dirlen;
    if (!rel || !out || outsz <= 0) return 0;
    slash = strrchr(rel, '/');
    if (!slash) {
        snprintf(out, (size_t)outsz, "ws_objects/%s", rel);
        return 1;
    }
    dirlen = (size_t)(slash - rel);
    /* already inside ws_objects (as "<dir>/ws_objects/x" or "ws_objects/x"):
     * keep the path as-is instead of stacking another ws_objects segment */
    if (dirlen >= 11 && memcmp(rel + dirlen - 11, "/ws_objects", 11) == 0) return 0;
    if (dirlen == 10 && memcmp(rel, "ws_objects", 10) == 0) return 0;
    if (dirlen == 11 && memcmp(rel, "/ws_objects", 11) == 0) return 0;

    /* Sub-target fallback for brand-new objects (not yet in git ls-files):
     * main and sub targets share one PBL set, so a new sub-target object
     * like <proj>/update/<obj> belongs in the workspace root's ws_objects,
     * matching map_ws_rel. */
    if (g_wso_pref[0]) {
        size_t wlen = strlen(g_wso_pref);
        size_t plen = wlen > 11 ? wlen - 11 : 0; /* strip "/ws_objects" */
        if (plen > 0 && dirlen > plen &&
            _strnicmp(rel, g_wso_pref, plen) == 0 && rel[plen] == '/') {
            snprintf(out, (size_t)outsz, "%s/%s", g_wso_pref, slash + 1);
            return 1;
        }
    }

    snprintf(out, (size_t)outsz, "%.*s/ws_objects/%s", (int)dirlen, rel, slash + 1);
    return 1;
}

/* Normalize a PB9 virtual object path to the same relative key SccQueryInfo
 * uses, so Check Out / Check In / Query Info agree on the object identity. */
static void collapse_slashes_u8(char *s)
{
    char *r = s, *w = s;
    while (*r) {
        if (*r == '/' && (w > s && w[-1] == '/')) { r++; continue; }
        *w++ = *r++;
    }
    *w = '\0';
    while (*s == '/') memmove(s, s + 1, strlen(s));
}

static void co_normalize(const char *root_u8, const char *ansi_path,
                         char *out, int outsz)
{
    char rel[MAXU8], rel_map[MAXU8];
    const char *canon;
    out[0] = '\0';
    if (!root_u8 || !root_u8[0] || !ansi_path || !*ansi_path || outsz <= 0) return;
    if (!rel_path_u8(root_u8, ansi_path, rel, sizeof(rel))) return;
    collapse_slashes_u8(rel);
    if (map_ws_rel(rel, g_q_tracked, g_q_tracked_len, rel_map, sizeof(rel_map)) ||
        derive_ws_rel(rel, rel_map, sizeof(rel_map))) {
        canon = find_nul_list(g_q_tracked, g_q_tracked_len, rel_map);
        strncpy(out, canon ? canon : rel_map, (size_t)outsz - 1);
    } else {
        strncpy(out, rel, (size_t)outsz - 1);
    }
    out[outsz - 1] = '\0';
}

static int co_has(const char *key)
{
    const char *p = g_checkedout;
    const char *end = g_checkedout + g_checkedout_len;
    if (!key || !*key) return 0;
    while (p < end) {
        size_t n = strlen(p);
        if (n == 0) { p++; continue; }
        if (p + n <= end && _stricmp(p, key) == 0) return 1;
        p += n + 1;
    }
    return 0;
}

/* Persist checked-out marks in the tool directory so PB9 restarts keep them.
 * The file is shared by every DLL instance, so every load records its
 * last-write time and every save first merges entries written by other
 * processes; otherwise concurrent writers overwrite each other and marks
 * silently disappear (objects "lose" their check mark). */
static void co_stamp(FILETIME *ft)
{
    FILETIME wt, ct;
    HANDLE h;
    ft->dwLowDateTime = ft->dwHighDateTime = 0;
    if (!g_co_file[0]) return;
    h = CreateFileA(g_co_file, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    if (GetFileTime(h, &ct, NULL, &wt)) *ft = wt;
    CloseHandle(h);
}

static void co_load(void)
{
    FILE *f;
    long n;
    char buf[sizeof(g_checkedout)];
    if (!g_co_file[0]) return;
    f = fopen(g_co_file, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n > 0 && n < (long)sizeof(buf)) {
        if (fread(buf, 1, (size_t)n, f) == (size_t)n) {
            /* ensure a trailing NUL for the last entry */
            if (buf[n - 1] != '\0') {
                if (n + 1 >= (long)sizeof(buf)) n--;
                buf[n] = '\0';
            }
            EnterCriticalSection(&g_co_cs);
            memcpy(g_checkedout, buf, (size_t)n + 1);
            g_checkedout_len = (DWORD)n;
            LeaveCriticalSection(&g_co_cs);
            pb_log("  loaded checked-out list (%lu bytes)", (unsigned long)n);
        }
    }
    fclose(f);
    co_stamp(&g_co_stamp);
}

/* Reload the list if another process rewrote it since our last load. */
static void co_refresh(void)
{
    FILETIME now_ft;
    if (!g_co_file[0]) return;
    co_stamp(&now_ft);
    if (now_ft.dwLowDateTime != g_co_stamp.dwLowDateTime ||
        now_ft.dwHighDateTime != g_co_stamp.dwHighDateTime)
        co_load();
}

static void co_save_ex(const char *exclude_key)
{
    FILE *f;
    char tmp[MAX_PATH + 32];
    char buf[sizeof(g_checkedout)];
    long n;
    /* merge: pick up entries other processes added since our last load so
     * concurrent writers never wipe each other's marks */
    if (g_co_file[0]) {
        f = fopen(g_co_file, "rb");
        if (f) {
            fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
            if (n > 0 && n < (long)sizeof(buf) &&
                fread(buf, 1, (size_t)n, f) == (size_t)n) {
                const char *p = buf;
                const char *end = buf + n;
                EnterCriticalSection(&g_co_cs);
                while (p < end) {
                    size_t m = strlen(p);
                    if (m == 0) { p++; continue; }
                    if (p + m > end) break;
                    if (!(exclude_key && _stricmp(p, exclude_key) == 0) &&
                        !co_has(p) &&
                        g_checkedout_len + m + 2 <= sizeof(g_checkedout)) {
                        memcpy(g_checkedout + g_checkedout_len, p, m + 1);
                        g_checkedout_len += (DWORD)(m + 1);
                        g_checkedout[g_checkedout_len] = '\0';
                        pb_log("  co merge picked up [%s]", p);
                    }
                    p += m + 1;
                }
                LeaveCriticalSection(&g_co_cs);
            }
            fclose(f);
        }
    }
    if (!g_co_file[0]) return;
    /* per-process temp name: a shared .tmp lets two instances overwrite each
     * other's file between DeleteFile and MoveFile, wiping the whole list */
    snprintf(tmp, sizeof(tmp), "%s.%lu.tmp", g_co_file,
             (unsigned long)GetCurrentProcessId());
    f = fopen(tmp, "wb");
    if (!f) return;
    EnterCriticalSection(&g_co_cs);
    if (g_checkedout_len > 0) fwrite(g_checkedout, 1, g_checkedout_len, f);
    LeaveCriticalSection(&g_co_cs);
    fclose(f);
    DeleteFileA(g_co_file);
    if (!MoveFileA(tmp, g_co_file))
        pb_log("  co_save MoveFileA failed %lu", (unsigned long)GetLastError());
    else if (g_checkedout_len == 0)
        pb_log("  co_save wrote EMPTY list (exclude=%s)", exclude_key ? exclude_key : "(none)");
    else
        pb_log("  co_save wrote %lu bytes", (unsigned long)g_checkedout_len);
    co_stamp(&g_co_stamp);
}

static void co_add(const char *key)
{
    size_t n;
    int changed = 0;
    if (!key || !*key) return;
    co_refresh();
    EnterCriticalSection(&g_co_cs);
    if (!co_has(key)) {
        n = strlen(key);
        if (g_checkedout_len + n + 2 <= sizeof(g_checkedout)) {
            memcpy(g_checkedout + g_checkedout_len, key, n + 1);
            g_checkedout_len += (DWORD)(n + 1);
            g_checkedout[g_checkedout_len] = '\0';
            changed = 1;
        }
    }
    LeaveCriticalSection(&g_co_cs);
    if (changed) co_save_ex(NULL);
}

static void co_remove(const char *key)
{
    const char *p, *end;
    char buf[64 * 1024];
    DWORD pos = 0;
    int changed = 0;
    if (!key || !*key) return;
    co_refresh();
    EnterCriticalSection(&g_co_cs);
    if (co_has(key)) {
        changed = 1;
        pb_log("  co remove [%s] (list had %lu bytes)", key,
               (unsigned long)g_checkedout_len);
        p = g_checkedout;
        end = g_checkedout + g_checkedout_len;
        while (p < end) {
            size_t n = strlen(p);
            if (n == 0) { p++; continue; }
            if (p + n <= end && _stricmp(p, key) != 0 &&
                pos + n + 2 <= sizeof(buf)) {
                memcpy(buf + pos, p, n + 1);
                pos += (DWORD)(n + 1);
            }
            p += n + 1;
        }
        buf[pos] = '\0';
        memcpy(g_checkedout, buf, pos + 1);
        g_checkedout_len = pos;
    }
    LeaveCriticalSection(&g_co_cs);
    if (changed) co_save_ex(key);
}

static void co_mark_files(const char *root_u8, LONG nFiles, LPCSTR *lpFileNames)
{
    LONG i;
    if (!root_u8 || !root_u8[0] || nFiles <= 0 || !lpFileNames) return;
    for (i = 0; i < nFiles; i++) {
        char key[MAXU8];
        co_normalize(root_u8, lpFileNames[i], key, sizeof(key));
        if (*key) {
            co_add(key);
            pb_log("  SccCheckout marked checked out: [%s]", key);
        }
    }
}

static void co_clear_files(const char *root_u8, LONG nFiles, LPCSTR *lpFileNames)
{
    LONG i;
    if (!root_u8 || !root_u8[0] || nFiles <= 0 || !lpFileNames) return;
    for (i = 0; i < nFiles; i++) {
        char key[MAXU8];
        co_normalize(root_u8, lpFileNames[i], key, sizeof(key));
        if (*key) co_remove(key);
    }
}

/* Create every missing parent directory of an ANSI file path so a secondary
 * target's own ws_objects directory is created on first Add Source. */
static void ensure_parent_dir(const char *ansi_path)
{
    char dir[MAXANSI];
    char *p;
    size_t n;
    if (!ansi_path || !*ansi_path) return;
    n = strlen(ansi_path);
    if (n >= sizeof(dir)) return;
    memcpy(dir, ansi_path, n + 1);
    for (p = dir + 3; *p; p++) {
        if (*p == '\\' || *p == '/') {
            char sep = *p;
            *p = '\0';
            CreateDirectoryA(dir, NULL);
            *p = sep;
        }
    }
}

/* PB9 exports freshly modified objects to the flat local path it passes to
 * SCC (e:\pb9src\<obj>.sr*), while Git tracks <dir>/ws_objects/<obj>.sr*.
 * Copy the exported file into the tracked path of its own target before
 * staging, so a Check In commits the IDE's latest code into the right target. */
static void sync_flat_to_ws(GITCTX *ctx, LPCSTR ansi_file,
                            const char *tracked, DWORD tracked_len)
{
    char rel[MAXU8], rel_map[MAXU8], dst_u8[MAXU8], dst_ansi[MAXANSI];
    const char *canon;
    FILE *fs, *fd;
    char b1[8192], b2[8192];
    size_t n1, n2;
    int same = 1;

    if (!ansi_file || !*ansi_file || !ctx || !ctx->active) return;
    if (!rel_path_u8(ctx->repo_utf8, ansi_file, rel, sizeof(rel))) return;
    if (strstr(rel, "/ws_objects/") != NULL) return;
    if (!map_ws_rel(rel, tracked, tracked_len, rel_map, sizeof(rel_map)) &&
        !derive_ws_rel(rel, rel_map, sizeof(rel_map))) return;
    canon = find_nul_list(tracked, tracked_len, rel_map);
    snprintf(dst_u8, sizeof(dst_u8), "%s/%s", ctx->repo_utf8, canon ? canon : rel_map);
    slash_to_back(dst_u8);
    if (!utf8_to_ansi(dst_u8, dst_ansi, sizeof(dst_ansi))) return;

    fs = fopen(ansi_file, "rb");
    if (!fs) return;
    fd = fopen(dst_ansi, "rb");
    if (fd) {
        for (;;) {
            n1 = fread(b1, 1, sizeof(b1), fs);
            n2 = fread(b2, 1, sizeof(b2), fd);
            if (n1 != n2 || memcmp(b1, b2, n1) != 0) { same = 0; break; }
            if (n1 == 0) break;
        }
        fclose(fd);
    } else same = 0;
    fclose(fs);
    if (same) return;

    ensure_parent_dir(dst_ansi);
    set_file_ro(dst_ansi, 0);
    if (CopyFileA(ansi_file, dst_ansi, FALSE)) {
        HANDLE h = CreateFileA(dst_ansi, FILE_WRITE_ATTRIBUTES,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            FILETIME ft;
            GetSystemTimeAsFileTime(&ft);
            SetFileTime(h, NULL, NULL, &ft);
            CloseHandle(h);
        }
        pb_log("  synced PB9 export [%s] -> [%s]", ansi_file, dst_ansi);
    } else {
        pb_log("  sync PB9 export FAILED [%s] -> [%s] err=%lu",
               ansi_file, dst_ansi, (unsigned long)GetLastError());
    }
}

/* PB9's Add Source / Check In passes only the new object's .sr*, not the .pbg
 * that maps object -> PBL. Stage every tracked .pbg in the SAME ws_objects
 * directory as the requested files, so a teammate's Get imports new objects
 * into the right PBL without touching other projects in the same Git repo.
 * Unchanged .pbg files are a no-op for git add. */
static void append_tracked_pbgs(char *cmd, size_t cmd_sz,
                                const char *tracked, DWORD tracked_len,
                                const char *scope_dir)
{
    const char *p = tracked;
    const char *end = tracked + tracked_len;
    size_t scope_len;
    if (!p || !tracked_len || !scope_dir) return;
    scope_len = strlen(scope_dir);
    if (scope_len == 0) return;
    while (p < end) {
        size_t len = strlen(p);
        if (len == 0) { p++; continue; }
        if (p + len <= end && len > scope_len + 4 &&
            strncmp(p, scope_dir, scope_len) == 0 &&
            _stricmp(p + len - 4, ".pbg") == 0) {
            quote_append(cmd, cmd_sz, p);
        }
        p += len + 1;
    }
}

static SCCRTN stage_files(GITCTX *ctx, LONG nFiles, LPCSTR *lpFileNames)
{
    char cmd[MAXU8 * 4];
    char out[MAXANSI];
    char scope_dir[MAXU8];
    static char tracked[RAW_SIZE];
    DWORD tracked_len;
    LONG i;
    int rc;

    if (!ctx || !ctx->active) return SCC_E_PROJNOTOPEN;
    if (nFiles <= 0 || !lpFileNames) return SCC_OK;

    scope_dir[0] = '\0';
    tracked_len = load_tracked(ctx, tracked, sizeof(tracked));
    for (i = 0; i < nFiles; i++)
        sync_flat_to_ws(ctx, lpFileNames[i], tracked, tracked_len);

    snprintf(cmd, sizeof(cmd), "-C \"%s\" add -- ", ctx->repo_utf8);
    for (i = 0; i < nFiles; i++) {
        char rel[MAXU8], rel_map[MAXU8];
        const char *use = NULL;
        if (rel_path_u8(ctx->repo_utf8, lpFileNames[i], rel, sizeof(rel))) {
            use = map_ws_rel(rel, tracked, tracked_len, rel_map, sizeof(rel_map)) ? rel_map : NULL;
            if (!use && derive_ws_rel(rel, rel_map, sizeof(rel_map))) use = rel_map;
            if (!use) use = rel;
            {
                const char *canon = find_nul_list(tracked, tracked_len, use);
                if (canon) use = canon;
            }
            quote_append(cmd, sizeof(cmd), use);
            if (!scope_dir[0]) {
                const char *slash = strrchr(use, '/');
                if (slash) {
                    size_t dlen = (size_t)(slash - use + 1);
                    if (dlen < sizeof(scope_dir)) {
                        memcpy(scope_dir, use, dlen);
                        scope_dir[dlen] = '\0';
                    }
                }
            }
        }
    }
    append_tracked_pbgs(cmd, sizeof(cmd), tracked, tracked_len, scope_dir);
    rc = git_run_critical(cmd, out, sizeof(out), GIT_TIMEOUT_MS);
    if (rc != 0) {
        pb_log("  git add failed rc=%d: %s", rc, out);
        return SCC_E_NONSPECIFICERROR;
    }
    return SCC_OK;
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Parse a "U+XXXX" escape (UTF-16 code unit) at s; return 6 on match. */
static int uplus_cp(const char *s, unsigned long *cp)
{
    int i, v = 0;
    if (!s || s[0] != 'U' || s[1] != '+') return 0;
    for (i = 2; i < 6; i++) {
        int d = hex_digit(s[i]);
        if (d < 0) return 0;
        v = (v << 4) | d;
    }
    *cp = (unsigned long)v;
    return 6;
}

static int utf8_put_cp(char *dst, int cap, int *len, unsigned long cp)
{
    int n, k;
    static const unsigned char lead[4] = {0, 0xC0, 0xE0, 0xF0};
    if (cp < 0x80) n = 1;
    else if (cp < 0x800) n = 2;
    else if (cp < 0x10000) n = 3;
    else if (cp <= 0x10FFFF) n = 4;
    else return 0;
    if (*len + n >= cap) return 0;
    if (n == 1) dst[(*len)++] = (char)cp;
    else {
        dst[(*len)++] = (char)(lead[n - 1] | (cp >> (6 * (n - 1))));
        for (k = n - 2; k >= 0; k--)
            dst[(*len)++] = (char)(0x80 | ((cp >> (6 * k)) & 0x3F));
    }
    return 1;
}

/* PB12.6 serializes non-ASCII characters in MSSCCI comments as literal
 * "U+XXXX" (UTF-16 code unit) text, e.g. "U+4FEEU+6539" means "修改".
 * Decode those escapes into real UTF-8 so git commit messages preserve the
 * user's original Chinese comment. Returns 1 when any escape was decoded. */
static int decode_comment_uplus(const char *src_u8, char *dst, int dstsz)
{
    int i = 0, len = 0, decoded = 0;
    if (!src_u8 || !dst || dstsz <= 0) return 0;
    dst[0] = '\0';
    while (src_u8[i]) {
        unsigned long cp, lo;
        int n = uplus_cp(src_u8 + i, &cp);
        if (n == 6 && cp >= 0xD800 && cp <= 0xDBFF &&
            uplus_cp(src_u8 + i + 6, &lo) == 6 &&
            lo >= 0xDC00 && lo <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            n = 12;
        }
        if (n > 0) {
            if (!utf8_put_cp(dst, dstsz, &len, cp)) break;
            i += n;
            decoded = 1;
        } else {
            if (len + 1 >= dstsz) break;
            dst[len++] = src_u8[i++];
        }
    }
    dst[len] = '\0';
    return decoded;
}

/* Convert an SCC comment (ANSI/GBK, possibly PB12.6 "U+XXXX" escapes) to
 * UTF-8 suitable for `git commit -m`. */
static void make_commit_comment(LPCSTR lpComment, const char *fallback,
                                char *out, int outsz)
{
    char ansi_u8[1024];
    int decoded;
    if (lpComment && *lpComment) {
        if (!ansi_to_utf8(lpComment, ansi_u8, sizeof(ansi_u8))) {
            strncpy(ansi_u8, lpComment, sizeof(ansi_u8) - 1);
            ansi_u8[sizeof(ansi_u8) - 1] = '\0';
        }
        decoded = decode_comment_uplus(ansi_u8, out, outsz);
        if (decoded) pb_log("  comment U+XXXX decoded: %s", out);
    } else {
        strncpy(out, fallback, (size_t)outsz - 1);
        out[outsz - 1] = '\0';
    }
}

/* Commit staged changes; made_commit=1 only when a new commit was created. */
static SCCRTN commit_files(GITCTX *ctx, LPCSTR lpComment, int *made_commit)
{
    char cmd[MAXU8 * 2];
    char out[MAXANSI];
    char comment_u8[1024];
    LONG i;
    int rc;
    *made_commit = 0;
    if (!ctx || !ctx->active) return SCC_E_PROJNOTOPEN;

    make_commit_comment(lpComment, "PB9 checkin", comment_u8, sizeof(comment_u8));
    /* avoid breaking command line with quotes in comment */
    for (i = 0; comment_u8[i]; i++) if (comment_u8[i] == '"') comment_u8[i] = '\'';
    /* Nothing staged? `git commit -q` on a large repo with untracked files
     * dumps a full status (no "nothing to commit" line) and returns 1. */
    snprintf(cmd, sizeof(cmd), "-C \"%s\" diff --cached --quiet", ctx->repo_utf8);
    rc = git_run_critical(cmd, out, sizeof(out), GIT_TIMEOUT_MS);
    if (rc == 0) {
        pb_log("  commit: nothing staged");
        return SCC_OK;
    }
    snprintf(cmd, sizeof(cmd), "-C \"%s\" commit -q -m \"%s\"", ctx->repo_utf8, comment_u8);
    rc = git_run_critical(cmd, out, sizeof(out), GIT_TIMEOUT_MS);
    if (rc == 0) {
        *made_commit = 1;
        pb_log("  commit OK: %s", comment_u8);
        return SCC_OK;
    }
    if (strstr(out, "nothing to commit") != NULL ||
        strstr(out, "no changes added to commit") != NULL ||
        strstr(out, "nothing added to commit") != NULL) {
        pb_log("  commit: nothing to commit");
        return SCC_OK;
    }
    pb_log("  commit failed rc=%d: %s", rc, out);
    return SCC_E_NONSPECIFICERROR;
}

/* ---------- conflict auto-merge: run a GUI merge tool on rebase conflicts ---------- */

/* Launch an arbitrary command line (ANSI/GBK) and wait for exit; TRUE iff rc==0. */
static BOOL run_tool_wait(const char *cmdline)
{
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    DWORD code = 1;
    memset(&si, 0, sizeof(si)); si.cb = sizeof(si);
    memset(&pi, 0, sizeof(pi));
    if (!CreateProcessA(NULL, (LPSTR)cmdline, NULL, NULL, FALSE, 0, NULL, NULL,
                        &si, &pi)) {
        pb_log("  merge tool launch FAILED err=%lu: %.200s",
               (unsigned long)GetLastError(), cmdline);
        return FALSE;
    }
    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess, 3600000); /* user may take time in the GUI */
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    return code == 0;
}

/* TRUE iff the merged file still contains git conflict markers. */
static BOOL merged_still_dirty(const char *path)
{
    FILE *f;
    char buf[8192];
    size_t n;
    BOOL hit = FALSE;
    f = fopen(path, "rb");
    if (!f) return TRUE;
    while (!hit && (n = fread(buf, 1, sizeof(buf) - 8, f)) > 0) {
        size_t i;
        for (i = 0; i + 7 < n; i++)
            if (memcmp(buf + i, "<<<<<<<", 7) == 0 ||
                memcmp(buf + i, ">>>>>>>", 7) == 0) { hit = TRUE; break; }
    }
    fclose(f);
    return hit;
}

/* Standard TortoiseGit 3-way merge window, if installed.
 * 1) Registry TMergePath (works for any install drive). A 32-bit process
 *    reading HKLM\SOFTWARE\TortoiseGit is redirected to WOW6432Node by
 *    default; retry with KEY_WOW64_64KEY for machines where the installer
 *    only wrote the native 64-bit view.
 * 2) Program Files / Program Files (x86) standard paths. */
static int find_tortoise_merge(char *out, int outsz)
{
    char path[MAXANSI];
    const char *pf = getenv("ProgramFiles");
    const char *pf86 = getenv("ProgramFiles(x86)");
    HKEY hk;
    LONG rc;
    static const REGSAM views[] = { KEY_READ, KEY_READ | KEY_WOW64_64KEY };
    int v;
    for (v = 0; v < 2; v++) {
        rc = RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\TortoiseGit",
                           0, views[v], &hk);
        if (rc == ERROR_SUCCESS) {
            DWORD type = 0, sz = sizeof(path);
            rc = RegQueryValueExA(hk, "TMergePath", NULL, &type,
                                  (BYTE *)path, &sz);
            RegCloseKey(hk);
            if (rc == ERROR_SUCCESS && type == REG_SZ &&
                path[0] && GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) {
                snprintf(out, outsz, "%s", path);
                return 1;
            }
        }
    }
    if (pf && strlen(pf) + 40 < (size_t)outsz) {
        snprintf(path, sizeof(path), "%s\\TortoiseGit\\bin\\TortoiseGitMerge.exe", pf);
        if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) {
            snprintf(out, outsz, "%s", path);
            return 1;
        }
    }
    if (pf86 && strlen(pf86) + 40 < (size_t)outsz) {
        snprintf(path, sizeof(path), "%s\\TortoiseGit\\bin\\TortoiseGitMerge.exe", pf86);
        if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) {
            snprintf(out, outsz, "%s", path);
            return 1;
        }
    }
    return 0;
}

/* Substitute {base}/{theirs}/{mine}/{merged}/{file} placeholders in a template. */
static void subst_tpl(const char *tpl, const char *base, const char *theirs,
                      const char *mine, const char *merged, const char *file,
                      char *out, int outsz)
{
    struct { const char *tag; const char *val; } m[5];
    int o = 0, k;
    m[0].tag = "base";   m[0].val = base;
    m[1].tag = "theirs"; m[1].val = theirs;
    m[2].tag = "mine";   m[2].val = mine;
    m[3].tag = "merged"; m[3].val = merged;
    m[4].tag = "file";   m[4].val = file;
    out[0] = '\0';
    for (; *tpl && o < outsz - 1; tpl++) {
        if (*tpl == '{') {
            int done = 0;
            for (k = 0; k < 5 && !done; k++) {
                size_t tl = strlen(m[k].tag);
                if (strncmp(tpl + 1, m[k].tag, tl) == 0 && tpl[1 + tl] == '}') {
                    snprintf(out + o, outsz - o, "%s", m[k].val);
                    o += (int)strlen(out + o);
                    tpl += tl;  /* loop ++ consumes the closing '}' */
                    done = 1;
                }
            }
            if (done) continue;
        }
        out[o++] = *tpl;
        out[o] = '\0';
    }
}

/* Dump one index stage of a conflicted file ("git show :N:path") to an ANSI
 * temp file. Missing stage (add/add, delete/modify) yields an empty file. */
static void dump_stage(GITCTX *ctx, const char *spec_u8, const char *out_ansi)
{
    char cmd[MAXU8 * 2];
    char out[16];
    FILE *f;
    int rc;
    snprintf(cmd, sizeof(cmd), "-C \"%s\" show \"%s\"", ctx->repo_utf8, spec_u8);
    out[0] = '\0';
    rc = git_run(cmd, out, sizeof(out), GIT_TIMEOUT_MS);
    f = fopen(out_ansi, "wb");
    if (f) {
        if (rc == 0 && g_raw_len > 0) fwrite(g_raw, 1, g_raw_len, f);
        fclose(f);
    }
}

/* Resolve the current rebase conflict with the configured GUI merge tool:
 * stage -> tool -> verify no markers -> git add -> rebase --continue.
 * Returns 1 when the rebase completed; 0 leaves the rebase pending (retryable). */
static int auto_resolve_conflicts(GITCTX *ctx)
{
    char cmd[MAXU8 * 2];
    char out[MAXANSI];
    char tool[MAXANSI];
    char tmpdir[MAXANSI];
    const char *p, *end, *list_snapshot;
    size_t list_len;
    int rc, resolved = 0, unresolved = 0, nconf = 0;

    if (!ctx || !ctx->active) return 0;

    snprintf(cmd, sizeof(cmd),
             "-C \"%s\" -c core.quotepath=false diff --name-only -z --diff-filter=U",
             ctx->repo_utf8);
    out[0] = '\0';
    rc = git_run(cmd, out, sizeof(out), GIT_TIMEOUT_MS);
    if (rc != 0 || g_raw_len == 0) {
        pb_log("  auto-merge: no unmerged files (pull failure was not a conflict)");
        return 0;
    }

    tool[0] = '\0';
    if (g_merge_tool[0]) {
        snprintf(tool, sizeof(tool), "%s", g_merge_tool);
    } else if (!find_tortoise_merge(tool, sizeof(tool))) {
        pb_log("  auto-merge: MergeTool not set and TortoiseGit not found; "
               "resolve manually (see recovery command below)");
        return 0;
    }

    {
        char tp[MAXANSI];
        GetTempPathA(sizeof(tp), tp);
        snprintf(tmpdir, sizeof(tmpdir), "%spbgitbridge_merge_%lu\\", tp,
                 (unsigned long)GetCurrentProcessId());
        CreateDirectoryA(tmpdir, NULL);
    }

    /* CRITICAL: git_run overwrites the global g_raw on every call, and the
     * loop below iterates over it — snapshot the file list first (bug
     * symptom at -O2: ":2:" spec picked up stage content as its path). */
    {
        static char file_list[RAW_SIZE];
        memcpy(file_list, g_raw, (size_t)g_raw_len + 1);
        list_snapshot = file_list;
        list_len = g_raw_len;
    }
    p = list_snapshot; end = list_snapshot + list_len;
    while (p < end) {
        size_t len = strlen(p);
        const char *base_u8;
        char base_ansi[MAXANSI];
        char b_base[MAXANSI], b_theirs[MAXANSI], b_mine[MAXANSI], b_merged[MAXANSI];
        char rel_ansi[MAXANSI];
        char wt_u8[MAXU8], wt_ansi[MAXANSI];   /* working-tree copy to write back */
        char spec[MAXU8], cmdline[MAXU8];
        if (len == 0) { p++; continue; }
        nconf++;
        base_u8 = strrchr(p, '/');
        base_u8 = base_u8 ? base_u8 + 1 : p;
        if (!utf8_to_ansi(base_u8, base_ansi, sizeof(base_ansi)) ||
            !utf8_to_ansi(p, rel_ansi, sizeof(rel_ansi))) {
            pb_log("  conflict path [%s] not convertible to ANSI; skipped", p);
            unresolved++;
            p += len + 1;
            continue;
        }
        snprintf(b_base,   sizeof(b_base),   "%sbase_%s",   tmpdir, base_ansi);
        snprintf(b_theirs, sizeof(b_theirs), "%stheirs_%s", tmpdir, base_ansi);
        snprintf(b_mine,   sizeof(b_mine),   "%smine_%s",   tmpdir, base_ansi);
        snprintf(b_merged, sizeof(b_merged), "%smerged_%s", tmpdir, base_ansi);
        snprintf(spec, sizeof(spec), ":1:%s", p);
        dump_stage(ctx, spec, b_base);
        snprintf(spec, sizeof(spec), ":2:%s", p);
        dump_stage(ctx, spec, b_mine);
        snprintf(spec, sizeof(spec), ":3:%s", p);
        dump_stage(ctx, spec, b_theirs);
        /* seed merged with ours: a failed/aborted tool run never loses our content */
        CopyFileA(b_mine, b_merged, FALSE);
        snprintf(wt_u8, sizeof(wt_u8), "%s/%s", ctx->repo_utf8, p);
        slash_to_back(wt_u8);
        if (!utf8_to_ansi(wt_u8, wt_ansi, sizeof(wt_ansi))) {
            pb_log("  conflict path [%s] working-tree path not convertible; skipped", p);
            unresolved++;
            p += len + 1;
            continue;
        }

        if (strchr(tool, '{')) {
            subst_tpl(tool, b_base, b_theirs, b_mine, b_merged, rel_ansi,
                      cmdline, sizeof(cmdline));
        } else {
            snprintf(cmdline, sizeof(cmdline),
                     "\"%s\" /base:\"%s\" /theirs:\"%s\" /mine:\"%s\" /merged:\"%s\"",
                     tool, b_base, b_theirs, b_mine, b_merged);
        }
        pb_log("  conflict [%s] -> merge tool", rel_ansi);
        if (run_tool_wait(cmdline) && !merged_still_dirty(b_merged) &&
            CopyFileA(b_merged, wt_ansi, FALSE)) {
            snprintf(cmd, sizeof(cmd), "-C \"%s\" add -- \"%s\"", ctx->repo_utf8, p);
            out[0] = '\0';
            rc = git_run(cmd, out, sizeof(out), GIT_TIMEOUT_MS);
            if (rc == 0) {
                resolved++;
                pb_log("    resolved + written back + staged");
            } else {
                unresolved++;
                pb_log("    git add FAILED rc=%d: %s", rc, out);
            }
        } else {
            unresolved++;
            pb_log("    NOT resolved (tool error or markers remain); rebase left pending");
        }
        p += len + 1;
    }

    if (unresolved > 0) {
        pb_log("  auto-merge: %d/%d unresolved; finish manually, then: "
               "git -C \"%s\" rebase --continue", unresolved, nconf, ctx->repo_utf8);
        return 0;
    }
    snprintf(cmd, sizeof(cmd),
             "-C \"%s\" -c core.editor=true rebase --continue", ctx->repo_utf8);
    out[0] = '\0';
    rc = git_run(cmd, out, sizeof(out), GIT_TIMEOUT_MS);
    if (rc != 0) {
        pb_log("  rebase --continue FAILED rc=%d: %s", rc, out);
        return 0;
    }
    pb_log("  auto-merge: %d conflict(s) resolved via merge tool; rebase continued",
           resolved);
    return 1;
}

/* PBSCC-style Check In: integrate remote changes with rebase, then push so
 * the check-in is immediately visible to the team (SVN-like one-step commit).
 * On conflict we keep the rebase state and log the exact recovery command. */
static int push_after_commit(GITCTX *ctx)
{
    char cmd[MAXU8 * 2];
    char out[MAXANSI];
    int rc;
    if (g_rebase_before_push) {
        snprintf(cmd, sizeof(cmd),
                 "-C \"%s\" -c core.quotepath=false pull --rebase --autostash",
                 ctx->repo_utf8);
        rc = git_run_critical(cmd, out, sizeof(out), PUSH_TIMEOUT_MS);
        if (rc != 0) {
            pb_log("  pull --rebase failed rc=%d: %s", rc, out);
            /* conflict? hand the files to the GUI merge tool and resume */
            if (!auto_resolve_conflicts(ctx)) {
                pb_log("  resolve with: git -C \"%s\" rebase --continue (or --abort)",
                       ctx->repo_utf8);
                return 0;
            }
            pb_log("  conflicts auto-resolved; continuing push");
        }
        pb_log("  pull --rebase OK: %s", out);
    }
    snprintf(cmd, sizeof(cmd), "-C \"%s\" push origin HEAD", ctx->repo_utf8);
    rc = git_run_critical(cmd, out, sizeof(out), PUSH_TIMEOUT_MS);
    if (rc != 0) {
        pb_log("  push failed rc=%d: %s", rc, out);
        return 0;
    }
    pb_log("  push OK: %s", out);
    return 1;
}

__declspec(dllexport) SCCRTN __cdecl SccAdd(
    LPVOID pContext, HWND hWnd, LONG nFiles, LPCSTR *lpFileNames,
    LPCSTR lpComment, LPLONG pdwFlags, LPCMDOPTS pvOptions)
{
    GITCTX *ctx = (GITCTX *)pContext;
    SCCRTN rc;
    LONG i;
    (void)hWnd; (void)lpComment; (void)pdwFlags; (void)pvOptions;
    pb_log("SccAdd nFiles=%ld", nFiles);
    rc = stage_files(ctx, nFiles, lpFileNames);
    if (rc == SCC_OK && ctx && ctx->active) {
        /* PB9 immediately re-queries status after Add Source; drop the stale
         * tracked cache so the freshly added object reports CONTROLLED
         * instead of '+' (which made PB9 show "failed to add"). */
        g_q_tracked_tick = 0;
        g_q_status_tick = 0;
        for (i = 0; i < nFiles; i++) if (lpFileNames[i]) set_file_ro(lpFileNames[i], 1);
    }
    return rc;
}

__declspec(dllexport) SCCRTN __cdecl SccCheckin(
    LPVOID pContext, HWND hWnd, LONG nFiles, LPCSTR *lpFileNames,
    LPCSTR lpComment, LONG dwFlags, LPCMDOPTS pvOptions)
{
    GITCTX *ctx = (GITCTX *)pContext;
    SCCRTN rc;
    LONG i;
    int made_commit = 0;
    (void)hWnd; (void)dwFlags; (void)pvOptions;
    pb_log("SccCheckin nFiles=%ld push_on_checkin=%d", nFiles, g_push_on_checkin);
    rc = stage_files(ctx, nFiles, lpFileNames);
    if (rc != SCC_OK) return rc;
    rc = commit_files(ctx, lpComment, &made_commit);
    if (rc != SCC_OK) return rc;
    if (ctx && ctx->active) co_clear_files(ctx->repo_utf8, nFiles, lpFileNames);

    if (made_commit && g_push_on_checkin && ctx && ctx->active) {
        if (!push_after_commit(ctx)) {
            pb_log("SccCheckin: push failed; commit kept locally, see %%TEMP%%\\pbgitbridge.log");
            return SCC_E_NONSPECIFICERROR;
        }
        /* rebase may have brought in teammates' files; refresh status and let
         * the online importer compile those changes into PBL without closing
         * PB9. Every connected repo may import — paths are per-connection. */
        g_q_tracked_tick = 0; g_q_status_tick = 0; g_q_remote_changed_len = 0;
        import_enqueue(ctx);
    }
    if (ctx && ctx->active) {
        for (i = 0; i < nFiles; i++) if (lpFileNames[i]) set_file_ro(lpFileNames[i], 1);
    }
    return SCC_OK;
}

/* defined below; forward declaration so SccCheckout can stage sources */
static int stage_to_pb9(GITCTX *ctx, LPCSTR ansi_file,
                        const char *tracked, DWORD tracked_len);

__declspec(dllexport) SCCRTN __cdecl SccCheckout(
    LPVOID pContext, HWND hWnd, LONG nFiles, LPCSTR *lpFileNames,
    LPCSTR lpComment, LONG dwFlags, LPCMDOPTS pvOptions)
{
    GITCTX *ctx = (GITCTX *)pContext;
    LONG i;
    int staged = 0;
    (void)hWnd; (void)lpComment; (void)dwFlags; (void)pvOptions;
    pb_log("SccCheckout nFiles=%ld", nFiles);
    if (!ctx || !ctx->active) return SCC_E_PROJNOTOPEN;
    /* Right after SccCheckout, PB9 imports the object's .sr* source from the
     * exact flat path passed in lpFileNames. Git keeps sources in ws_objects/,
     * so stage the matching file before returning; otherwise PB9 pops
     * "Internal Error: Import file name could not be found." */
    for (i = 0; i < nFiles; i++) {
        if (!lpFileNames[i]) continue;
        if (stage_to_pb9(ctx, lpFileNames[i], g_q_tracked, g_q_tracked_len)) staged++;
        set_file_ro(lpFileNames[i], 0);
    }
    pb_log("  SccCheckout staged %d/%ld source file(s)", staged, nFiles);
    co_mark_files(ctx->repo_utf8, nFiles, lpFileNames);
    return SCC_OK;
}

__declspec(dllexport) SCCRTN __cdecl SccGet(
    LPVOID pContext, HWND hWnd, LONG nFiles, LPCSTR *lpFileNames,
    LONG dwFlags, LPCMDOPTS pvOptions);

__declspec(dllexport) SCCRTN __cdecl SccUncheckout(
    LPVOID pContext, HWND hWnd, LONG nFiles, LPCSTR *lpFileNames,
    LONG dwFlags, LPCMDOPTS pvOptions)
{
    GITCTX *ctx = (GITCTX *)pContext;
    SCCRTN rc;
    pb_log("SccUncheckout nFiles=%ld", nFiles);
    rc = SccGet(pContext, hWnd, nFiles, lpFileNames, dwFlags, pvOptions);
    if (rc == SCC_OK && ctx && ctx->active)
        co_clear_files(ctx->repo_utf8, nFiles, lpFileNames);
    return rc;
}

/* PB9 "Refresh Status" issues one SccGet per .pbg file in the workspace.
 * Those calls are internal housekeeping, not a user "Get Latest Version",
 * so they must not trigger git pull or the PBL rebuild dialog.
 * Only suppress .pbg calls that arrive inside an active status-refresh burst;
 * a user-initiated Get Latest Version on a workspace/target/library node still
 * performs the full pull + PBL rebuild. */
static int is_pbg_only_refresh(LONG nFiles, LPCSTR *lpFileNames)
{
    DWORD now = GetTickCount();
    LONG i;
    int in_refresh;
    if (nFiles <= 0 || !lpFileNames) return 0;
    in_refresh = g_q_last_tick && (int)(now - g_q_last_tick) >= 0 &&
                 now - g_q_last_tick < 8000;
    if (!in_refresh) return 0;
    for (i = 0; i < nFiles; i++) {
        size_t n;
        if (!lpFileNames[i]) return 0;
        n = strlen(lpFileNames[i]);
        if (n < 4 || _strnicmp(lpFileNames[i] + n - 4, ".pbg", 4) != 0) return 0;
    }
    return 1;
}

/* PBSCC-style staging: copy the latest exported source file from the Git
 * working tree (ws_objects/<name>.sr*) to the exact local path PB9 passed to
 * SccGet (e.g. E:\pb9src\d_xxx.srd). Once the file exists on disk at the path
 * PB9 expects, PB9 loads/updates the object itself - no PB9 restart, no ORCA
 * import, no external PBL manipulation. This is how PBSCC works with SVN. */
static int stage_to_pb9(GITCTX *ctx, LPCSTR ansi_file,
                        const char *tracked, DWORD tracked_len)
{
    char rel[MAXU8], rel_map[MAXU8], src_u8[MAXU8], src_ansi[MAXANSI];
    DWORD a;
    if (!ansi_file || !*ansi_file) return 0;
    if (!rel_path_u8(ctx->repo_utf8, ansi_file, rel, sizeof(rel))) return 0;
    if (!map_ws_rel(rel, tracked, tracked_len, rel_map, sizeof(rel_map))) {
        /* Git subprocess blocked: derive <dir>/ws_objects/<basename> directly
         * so a single-object Get still succeeds from the local Git tree. */
        char dir[MAXU8];
        char *slash;
        const char *base;
        strncpy(dir, rel, sizeof(dir) - 1);
        dir[sizeof(dir) - 1] = '\0';
        slash = strrchr(dir, '/');
        if (!slash) return 0;
        *slash = '\0';
        base = slash + 1;
        snprintf(rel_map, sizeof(rel_map), "%s/ws_objects/%s", dir, base);
        pb_log("  stage ws_objects heuristic: [%s]", rel_map);
    }
    snprintf(src_u8, sizeof(src_u8), "%s/%s", ctx->repo_utf8, rel_map);
    slash_to_back(src_u8);
    if (!utf8_to_ansi(src_u8, src_ansi, sizeof(src_ansi))) {
        pb_log("  stage: utf8_to_ansi FAILED for [%s]", src_u8);
        return 0;
    }
    a = GetFileAttributesA(src_ansi);
    /* Stale tracked cache (e.g. persisted snapshot from before a layout
     * change) can map to a directory that no longer exists. Fall back to the
     * workspace root ws_objects, matching the shared-PBL layout. */
    if (a == INVALID_FILE_ATTRIBUTES && g_wso_pref[0]) {
        char fb[MAXU8], fb_u8[MAXU8], fb_ansi[MAXANSI];
        const char *bs = strrchr(rel_map, '/');
        DWORD a2;
        if (bs && _strnicmp(rel_map, g_wso_pref, strlen(g_wso_pref)) != 0) {
            /* g_wso_pref is UTF-8: build the full path in UTF-8 around
             * repo_utf8, then convert once - never mix encodings. */
            snprintf(fb, sizeof(fb), "%s/%s", g_wso_pref, bs + 1);
            snprintf(fb_u8, sizeof(fb_u8), "%s/%s", ctx->repo_utf8, fb);
            slash_to_back(fb_u8);
            a2 = INVALID_FILE_ATTRIBUTES;
            if (utf8_to_ansi(fb_u8, fb_ansi, sizeof(fb_ansi)))
                a2 = GetFileAttributesA(fb_ansi);
            pb_log("  stage fallback try: [%s] attr=0x%lx", fb_ansi, (unsigned long)a2);
            if (a2 != INVALID_FILE_ATTRIBUTES) {
                pb_log("  stage fallback: [%s] -> [%s]", src_ansi, fb_ansi);
                strncpy(src_u8, fb_u8, sizeof(src_u8) - 1); src_u8[sizeof(src_u8) - 1] = '\0';
                strcpy(src_ansi, fb_ansi);
                a = a2;
            }
        }
    }
    if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_DIRECTORY)) return 0;
    /* destination may be read-only from a previous get */
    set_file_ro(ansi_file, 0);
    if (!CopyFileA(src_ansi, ansi_file, FALSE)) {
        pb_log("  stage FAILED: [%s] -> [%s] err=%lu", src_ansi, ansi_file,
               (unsigned long)GetLastError());
        return 0;
    }
    /* CopyFileA preserves the source mtime. Git checkout leaves every exported
     * .sr* file stamped with the clone time (2026-12-24), which is OLDER than
     * the PBLs. PB9's batch Get compares the staged file timestamp against the
     * PBL object timestamp and skips importing anything that is not newer -
     * it then deletes the staged file. Stamp the staged copy with "now" so PB9
     * treats it as a freshly fetched revision and imports it into the PBL. */
    {
        FILETIME ft;
        ULARGE_INTEGER uli;
        HANDLE h = CreateFileA(ansi_file, FILE_WRITE_ATTRIBUTES,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            GetSystemTimeAsFileTime(&ft);
            uli.LowPart = ft.dwLowDateTime;
            uli.HighPart = ft.dwHighDateTime;
            uli.QuadPart += (ULONGLONG)50000000; /* +5s margin */
            ft.dwLowDateTime = uli.LowPart;
            ft.dwHighDateTime = uli.HighPart;
            if (!SetFileTime(h, NULL, NULL, &ft))
                pb_log("  stage SetFileTime failed err=%lu", (unsigned long)GetLastError());
            CloseHandle(h);
        }
    }
    set_file_ro(ansi_file, 0);
    pb_log("  staged: [%s] -> [%s]", src_ansi, ansi_file);
    return 1;
}

/* ---------- pbg auto-sync (Get side) ----------
 * The authoritative .pbg registration lives in ws_objects (committed to git);
 * the copy next to the .pbl is PB's working file. PB9 keeps them in sync by
 * issuing one SccGet per .pbg on Refresh Status, but PB12.6 never requests
 * .pbg files, so objects a teammate registered never appear in the local .pbg
 * and "Get Latest Version" silently skips them (case 12-29: w_film_fee.srw).
 * After every real SccGet, merge each tracked ws_objects .pbg into the
 * project-root copy:
 *  - root copy missing -> plain copy of the ws_objects version;
 *  - identical         -> no-op;
 *  - differs           -> append lines missing from the root copy.
 * Root-only lines are never removed, so registrations of locally added but
 * not-yet-checked-in objects survive. Throttled to once per 10 seconds. */
static DWORD g_pbg_sync_tick = 0;

static int pbg_has_line(const char *buf, size_t len, const char *line)
{
    const char *p = buf, *end = buf + len;
    size_t ll = strlen(line);
    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t seg = nl ? (size_t)(nl - p) : (size_t)(end - p);
        while (seg > 0 && p[seg - 1] == '\r') seg--;
        if (seg == ll && seg > 0 && _strnicmp(p, line, ll) == 0) return 1;
        if (!nl) break;
        p = nl + 1;
    }
    return 0;
}

static char *pbg_read_file(const char *ansi_path, size_t *out_len)
{
    FILE *f = fopen(ansi_path, "rb");
    long sz;
    char *buf;
    *out_len = 0;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 4 * 1024 * 1024) { fclose(f); return NULL; }
    buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf); fclose(f); return NULL;
    }
    fclose(f);
    buf[sz] = '\0';
    *out_len = (size_t)sz;
    return buf;
}

static void sync_root_pbgs(GITCTX *ctx)
{
    static char tracked[RAW_SIZE];
    const char *p, *end;
    DWORD tracked_len, now = GetTickCount();
    int synced = 0, copied = 0, merged = 0;

    if (!ctx || !ctx->imp_project[0]) return;
    if (g_pbg_sync_tick && (int)(now - g_pbg_sync_tick) >= 0 &&
        now - g_pbg_sync_tick < 10000) return;
    g_pbg_sync_tick = now;

    tracked_len = load_tracked(ctx, tracked, sizeof(tracked));
    if (!tracked_len) return;

    /* Every target owns its ws_objects: sync <dir>/ws_objects/<lib>.pbg into
     * <dir>/<lib>.pbg so PB12.6 sees registrations of newly added objects in
     * that target only, never overwriting another target's .pbg with the same
     * library name. Tracked entries are repo-relative UTF-8 with '/' separators. */
    p = tracked; end = tracked + tracked_len;
    while (p < end) {
        size_t len = strlen(p);
        if (len == 0) { p++; continue; }
        if (len > 15 && _stricmp(p + len - 4, ".pbg") == 0) {
            const char *pend = p + len - 4;
            const char *q = p, *wso = NULL, *base;
            char wso_u8[MAXU8], root_u8[MAXU8];
            char wso_file_ansi[MAXU8], root_file_ansi[MAXU8];
            char *wso_buf, *root_buf;
            size_t wso_n = 0, root_n = 0;
            while (q < pend) {
                const char *slash = (const char *)memchr(q, '/', (size_t)(pend - q));
                size_t seglen = slash ? (size_t)(slash - q) : (size_t)(pend - q);
                if (seglen == 10 && _strnicmp(q, "ws_objects", 10) == 0 && slash) {
                    wso = q;
                    break;
                }
                if (!slash) break;
                q = slash + 1;
            }
            if (!wso) { p += len + 1; continue; }
            base = wso + 11; /* skip "ws_objects/" */
            if (memchr(base, '/', (size_t)(pend - base)) != NULL) { p += len + 1; continue; }
            snprintf(wso_u8, sizeof(wso_u8), "%s/%s", ctx->repo_utf8, p);
            if (wso > p)
                snprintf(root_u8, sizeof(root_u8), "%s/%.*s/%s",
                         ctx->repo_utf8, (int)(wso - p - 1), p, base);
            else
                snprintf(root_u8, sizeof(root_u8), "%s/%s", ctx->repo_utf8, base);
            if (!utf8_to_ansi(wso_u8, wso_file_ansi, sizeof(wso_file_ansi)) ||
                !utf8_to_ansi(root_u8, root_file_ansi, sizeof(root_file_ansi))) {
                p += len + 1; continue;
            }
            wso_buf = pbg_read_file(wso_file_ansi, &wso_n);
            if (!wso_buf) { p += len + 1; continue; }
            root_buf = pbg_read_file(root_file_ansi, &root_n);
            if (!root_buf) {
                set_file_ro(root_file_ansi, 0);
                if (CopyFileA(wso_file_ansi, root_file_ansi, FALSE)) {
                    copied++; synced++;
                    pb_log("  pbg sync: copied [%s] -> [%s]",
                           wso_file_ansi, root_file_ansi);
                }
            } else if (wso_n != root_n || memcmp(wso_buf, root_buf, wso_n) != 0) {
                /* merge: keep root content, append ws_objects-only lines just
                 * before the LAST "@end;" line - pbg entries must stay inside
                 * the final @begin/@end section, never after it. */
                FILE *t;
                char tmp_ansi[MAXANSI + 16];
                size_t ins = root_n; /* default: plain append */
                {
                    const char *q = root_buf, *fend = root_buf + root_n;
                    while (q < fend) {
                        const char *nl = memchr(q, '\n', (size_t)(fend - q));
                        size_t seg = nl ? (size_t)(nl - q) : (size_t)(fend - q);
                        while (seg > 0 && q[seg - 1] == '\r') seg--;
                        if (seg >= 5 && memcmp(q, "@end;", 5) == 0) ins = (size_t)(q - root_buf);
                        if (!nl) break;
                        q = nl + 1;
                    }
                }
                snprintf(tmp_ansi, sizeof(tmp_ansi), "%s.pbgtmp", root_file_ansi);
                t = fopen(tmp_ansi, "wb");
                if (t) {
                    const char *q = wso_buf, *wend = wso_buf + wso_n;
                    int added = 0;
                    fwrite(root_buf, 1, ins, t);
                    while (q < wend) {
                        const char *nl = memchr(q, '\n', (size_t)(wend - q));
                        size_t seg = nl ? (size_t)(nl - q) : (size_t)(wend - q);
                        while (seg > 0 && q[seg - 1] == '\r') seg--;
                        if (seg > 0 && seg < 1024) {
                            char line[1024];
                            memcpy(line, q, seg);
                            line[seg] = '\0';
                            if (!pbg_has_line(root_buf, root_n, line)) {
                                fwrite(q, 1, seg, t);
                                fwrite("\r\n", 1, 2, t);
                                added++;
                            }
                        }
                        if (!nl) break;
                        q = nl + 1;
                    }
                    fwrite(root_buf + ins, 1, root_n - ins, t);
                    fclose(t);
                    set_file_ro(root_file_ansi, 0);
                    if (MoveFileExA(tmp_ansi, root_file_ansi,
                                    MOVEFILE_REPLACE_EXISTING)) {
                        merged++; synced++;
                        pb_log("  pbg sync: merged +%d lines -> [%s]",
                               added, root_file_ansi);
                    } else {
                        DeleteFileA(tmp_ansi);
                        pb_log("  pbg sync: merge replace FAILED err=%lu [%s]",
                               (unsigned long)GetLastError(), root_file_ansi);
                    }
                }
            }
            free(root_buf);
            free(wso_buf);
        }
        p += len + 1;
    }
    if (synced)
        pb_log("  pbg sync done: %d updated (%d copied, %d merged)",
               synced, copied, merged);
}

__declspec(dllexport) SCCRTN __cdecl SccGet(
    LPVOID pContext, HWND hWnd, LONG nFiles, LPCSTR *lpFileNames,
    LONG dwFlags, LPCMDOPTS pvOptions)
{
    GITCTX *ctx = (GITCTX *)pContext;
    char cmd[MAXU8 * 2];
    char out[MAXANSI];
    static char tracked[RAW_SIZE];
    DWORD tracked_len;
    DWORD now;
    LONG i;
    int pbg_refresh, staged = 0;
    (void)hWnd; (void)pvOptions;
    pbg_refresh = is_pbg_only_refresh(nFiles, lpFileNames);
    pb_log("SccGet nFiles=%ld pbg_refresh=%d flags=0x%lx", nFiles, pbg_refresh, (unsigned long)dwFlags);
    if (!ctx || !ctx->active) return SCC_E_PROJNOTOPEN;
    if (nFiles <= 0 || !lpFileNames) return SCC_OK;
    /* PB9's internal .pbg status housekeeping needs no git operation at all. */
    if (pbg_refresh) return SCC_OK;

    /* Only a real Get Latest Version pulls from origin, and at most once per
     * 120s so a multi-file user selection never spawns repeated git pulls. */
    now = GetTickCount();
    if (g_pull_on_get &&
        (!g_last_pull_tick || (int)(now - g_last_pull_tick) >= 0 &&
         now - g_last_pull_tick >= 120000)) {
        snprintf(cmd, sizeof(cmd), "-C \"%s\" pull", ctx->repo_utf8);
        if (git_run_critical(cmd, out, sizeof(out), 90000) != 0)
            pb_log("  git pull failed (offline or conflict?); continuing with local HEAD");
        else {
            g_last_pull_tick = GetTickCount();
            g_q_remote_changed_len = 0;
        }
    }

    tracked_len = load_tracked(ctx, tracked, sizeof(tracked));
    if (tracked_len == 0) {
        load_persisted_tracked();
        if (g_q_tracked_len > 0 && g_q_tracked_len < sizeof(tracked)) {
            memcpy(tracked, g_q_tracked, g_q_tracked_len + 1);
            tracked_len = g_q_tracked_len;
            pb_log("  SccGet using persisted tracked cache (%lu bytes)",
                   (unsigned long)tracked_len);
        }
    }
    snprintf(cmd, sizeof(cmd), "-C \"%s\" checkout HEAD -- ", ctx->repo_utf8);
    {
        size_t base = strlen(cmd);
        for (i = 0; i < nFiles; i++) {
            char rel[MAXU8], rel_map[MAXU8];
            const char *canon;
            if (rel_path_u8(ctx->repo_utf8, lpFileNames[i], rel, sizeof(rel)) &&
                map_ws_rel(rel, tracked, tracked_len, rel_map, sizeof(rel_map))) {
                /* Use the exact spelling from git ls-files: git itself is
                 * case-sensitive, while our mapping matches case-insensitively. */
                canon = find_nul_list(tracked, tracked_len, rel_map);
                if (canon) quote_append(cmd, sizeof(cmd), canon);
            }
        }
        if (strlen(cmd) > base) {
            if (git_run_critical(cmd, out, sizeof(out), GIT_TIMEOUT_MS) != 0)
                pb_log("  checkout HEAD failed (continuing with working tree)");
        }
    }
    g_q_tracked_tick = 0; g_q_status_tick = 0;
    for (i = 0; i < nFiles; i++)
        if (stage_to_pb9(ctx, lpFileNames[i], tracked, tracked_len)) staged++;
    pb_log("SccGet staged %ld/%ld files to PB9 local paths", staged, nFiles);

    /* PB12.6 never issues per-.pbg SccGet calls (PB9 does), so refresh the
     * project-root .pbg copies from the authoritative ws_objects versions
     * here - otherwise remotely added objects stay unregistered. */
    sync_root_pbgs(ctx);

    /* Never report an SCC error to PB9 here: a single non-SCC path in the batch
     * (e.g. .pbt/pbg) makes PB9 drop the status cache and show '?' icons. */
    if (staged > 0)
        import_enqueue(ctx);

    /* Optional legacy mode: close PB9 + ORCA full PBL rebuild. Off by default
     * because normal Get Latest Version should behave like PBSCC (no restart). */
    if (g_close_pb9_on_get)
        spawn_sync("--auto --no-pull --reopen");
    return SCC_OK;
}

__declspec(dllexport) SCCRTN __cdecl SccRemove(
    LPVOID pContext, HWND hWnd, LONG nFiles, LPCSTR *lpFileNames,
    LPCSTR lpComment, LONG dwFlags, LPCMDOPTS pvOptions)
{
    GITCTX *ctx = (GITCTX *)pContext;
    char cmd[MAXU8 * 2], paths[MAXU8 * 2], out[MAXANSI], comment_u8[1024];
    LONG i;
    int rc, made_commit = 0;
    (void)hWnd; (void)dwFlags; (void)pvOptions;
    pb_log("SccRemove nFiles=%ld", nFiles);
    if (!ctx || !ctx->active) return SCC_E_PROJNOTOPEN;
    /* PB9 passes E:\pb9src\<obj>.sr*, while Git tracks ws_objects/<obj>.sr*.
     * Use co_normalize (junction map + ws_objects derive) so git rm targets
     * the actual tracked path instead of failing with pathspec error.
     * Do not use --cached: the object must disappear from remote Git too,
     * while the PB9 PBL and E:\pb9src flat export stay untouched. */
    paths[0] = '\0';
    for (i = 0; i < nFiles; i++) {
        char key[MAXU8];
        if (!lpFileNames[i]) continue;
        co_normalize(ctx->repo_utf8, lpFileNames[i], key, sizeof(key));
        if (key[0]) quote_append(paths, sizeof(paths), key);
    }
    if (!paths[0]) return SCC_I_FILENOTAFFECTED;
    snprintf(cmd, sizeof(cmd), "-C \"%s\" rm -q -- %s", ctx->repo_utf8, paths);
    out[0] = '\0';
    rc = git_run_critical(cmd, out, sizeof(out), GIT_TIMEOUT_MS);
    pb_log("  SccRemove git rc=%d cmd=[%s]", rc, cmd);
    if (rc != 0) {
        pb_log("  SccRemove failed: %s", out);
        return SCC_E_NONSPECIFICERROR;
    }
    /* Commit and push the deletion right away (no separate Check In needed) */
    make_commit_comment(lpComment, "PB9 remove from source control",
                        comment_u8, sizeof(comment_u8));
    for (i = 0; comment_u8[i]; i++) if (comment_u8[i] == '"') comment_u8[i] = '\'';
    snprintf(cmd, sizeof(cmd), "-C \"%s\" commit -q -m \"%s\" -- %s",
             ctx->repo_utf8, comment_u8, paths);
    out[0] = '\0';
    rc = git_run_critical(cmd, out, sizeof(out), GIT_TIMEOUT_MS);
    if (rc == 0) {
        made_commit = 1;
        pb_log("  SccRemove commit OK: %s", comment_u8);
    } else if (strstr(out, "nothing to commit") != NULL) {
        pb_log("  SccRemove commit: nothing to commit");
    } else {
        pb_log("  SccRemove commit failed rc=%d: %s", rc, out);
        return SCC_E_NONSPECIFICERROR;
    }
    if (made_commit && !push_after_commit(ctx)) {
        pb_log("  SccRemove: push failed; deletion committed locally, see %%TEMP%%\\pbgitbridge.log");
        return SCC_E_NONSPECIFICERROR;
    }
    /* Invalidate status caches so PB9 immediately sees the object as '+' */
    g_q_tracked_tick = 0;
    g_q_status_tick = 0;
    g_q_remote_changed_len = 0;
    co_clear_files(ctx->repo_utf8, nFiles, lpFileNames);
    return SCC_OK;
}

__declspec(dllexport) SCCRTN __cdecl SccRename(
    LPVOID pContext, HWND hWnd, LPCSTR lpFileName, LPCSTR lpNewName)
{
    GITCTX *ctx = (GITCTX *)pContext;
    char cmd[MAXU8 * 2];
    char out[MAXANSI];
    char rel1[MAXU8], rel2[MAXU8];
    (void)hWnd;
    pb_log("SccRename %s -> %s", lpFileName ? lpFileName : "", lpNewName ? lpNewName : "");
    if (!ctx || !ctx->active) return SCC_E_PROJNOTOPEN;
    co_normalize(ctx->repo_utf8, lpFileName, rel1, sizeof(rel1));
    co_normalize(ctx->repo_utf8, lpNewName, rel2, sizeof(rel2));
    if (!rel1[0] || !rel2[0]) return SCC_OK;
    snprintf(cmd, sizeof(cmd), "-C \"%s\" mv -q -f", ctx->repo_utf8);
    quote_append(cmd, sizeof(cmd), rel1);
    strncat(cmd, " ", sizeof(cmd) - strlen(cmd) - 1);
    quote_append(cmd, sizeof(cmd), rel2);
    out[0] = '\0';
    if (git_run_critical(cmd, out, sizeof(out), GIT_TIMEOUT_MS) == 0) {
        g_q_tracked_tick = 0;
        g_q_status_tick = 0;
        if (co_has(rel1)) { co_remove(rel1); co_add(rel2); }
    } else {
        pb_log("  SccRename failed: %s", out);
    }
    return SCC_OK;
}

__declspec(dllexport) SCCRTN __cdecl SccIsMultiCheckoutEnabled(
    LPVOID pContext, LPBOOL pbMultiCheckout)
{
    (void)pContext;
    if (pbMultiCheckout) *pbMultiCheckout = TRUE;
    return SCC_OK;
}

__declspec(dllexport) SCCRTN __cdecl SccSetOption(
    LPVOID pContext, LONG nOption, LONG dwVal)
{
    (void)pContext; (void)nOption; (void)dwVal;
    return SCC_OK;
}

/* Safe no-op stubs for optional functions (never show modal dialogs) */
__declspec(dllexport) SCCRTN __cdecl SccBeginBatch(void) { return SCC_OK; }
__declspec(dllexport) SCCRTN __cdecl SccEndBatch(void) { return SCC_OK; }

/* Byte-for-byte comparison for PB9's "Perform Diff on Status Update".
 * Lets PB9 distinguish "in sync with Git" (SCC_OK -> green dot '.') from
 * "indeterminate status" (the cyan '?' overlay icon). */
static int files_equal_ansi(const char *pa, const char *pb)
{
    FILE *fa = fopen(pa, "rb"), *fb = fopen(pb, "rb");
    char ba[65536], bb[65536];
    size_t na, nb;
    int equal = 0;
    if (!fa || !fb) {
        if (fa) fclose(fa);
        if (fb) fclose(fb);
        return -1;
    }
    for (;;) {
        na = fread(ba, 1, sizeof(ba), fa);
        nb = fread(bb, 1, sizeof(bb), fb);
        if (na != nb || memcmp(ba, bb, na) != 0) break;
        if (na == 0) { equal = 1; break; }
    }
    fclose(fa);
    fclose(fb);
    return equal;
}

__declspec(dllexport) SCCRTN __cdecl SccDiff(LPVOID c, HWND h, LPCSTR f, LONG d, LPCMDOPTS o)
{
    GITCTX *ctx = (GITCTX *)c;
    static char tracked[RAW_SIZE];
    char rel[MAXU8], rel_map[MAXU8];
    char src_u8[MAXU8], src_ansi[MAXANSI];
    DWORD tlen;
    DWORD attr;
    int eq;
    (void)h; (void)d; (void)o;
    if (!ctx || !ctx->active || !f || !*f) return SCC_I_FILENOTAFFECTED;
    if (!rel_path_u8(ctx->repo_utf8, f, rel, sizeof(rel))) return SCC_I_FILENOTAFFECTED;
    /* PB9's "Delete generated object files" may have removed the local .sr*
     * after the last SCC operation. Nothing local means nothing modified. */
    attr = GetFileAttributesA(f);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY))
        return SCC_OK;

    tlen = load_tracked(ctx, tracked, sizeof(tracked));
    if (tlen == 0) {
        load_persisted_tracked();
        if (g_q_tracked_len > 0 && g_q_tracked_len < sizeof(tracked)) {
            memcpy(tracked, g_q_tracked, g_q_tracked_len + 1);
            tlen = g_q_tracked_len;
        }
    }
    if (!map_ws_rel(rel, tracked, tlen, rel_map, sizeof(rel_map)) &&
        !derive_ws_rel(rel, rel_map, sizeof(rel_map))) {
        return SCC_I_FILENOTAFFECTED;
    }
    snprintf(src_u8, sizeof(src_u8), "%s/%s", ctx->repo_utf8, rel_map);
    slash_to_back(src_u8);
    if (!utf8_to_ansi(src_u8, src_ansi, sizeof(src_ansi))) return SCC_I_FILENOTAFFECTED;
    attr = GetFileAttributesA(src_ansi);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY))
        return SCC_I_FILENOTAFFECTED;
    eq = files_equal_ansi(f, src_ansi);
    pb_log("SccDiff [%s] vs [%s] equal=%d", f, src_ansi, eq);
    if (eq < 0) return SCC_I_FILENOTAFFECTED;
    return eq ? SCC_OK : SCC_I_FILEDIFFERS;
}
__declspec(dllexport) SCCRTN __cdecl SccDirDiff(LPVOID c, HWND h, LPCSTR f, LONG d, LPCMDOPTS o) { (void)c;(void)h;(void)f;(void)d;(void)o; return SCC_I_FILENOTAFFECTED; }
static void props_canon(const char *root_u8, LPCSTR f, char *canon, size_t sz)
{
    char rel[MAXU8];
    const char *hit;
    canon[0] = '\0';
    if (!root_u8 || !f || !*f || sz == 0) return;
    if (!rel_path_u8(root_u8, f, rel, sizeof(rel))) return;
    if (map_ws_rel(rel, g_q_tracked, g_q_tracked_len, canon, sz) ||
        derive_ws_rel(rel, canon, sz)) {
        hit = find_nul_list(g_q_tracked, g_q_tracked_len, canon);
        if (hit) strncpy(canon, hit, sz - 1);
    } else {
        strncpy(canon, rel, sz - 1);
    }
    canon[sz - 1] = '\0';
}

/* ===================================================================
 * PBSCC-style history window: commit list + version compare + view +
 * rollback. Diff text is shown in a RichEdit with +/- line coloring.
 * All git output goes through the same agent pipe as the rest.
 * =================================================================== */

#define HIST_MAX_ROWS   200
#define TV_MAX_LINES    12000

#define IDC_HIST_VIEW    2001
#define IDC_HIST_DIFFCUR 2002
#define IDC_HIST_DIFF2   2003
#define IDC_HIST_REVERT  2004
#define IDC_HIST_CLOSE   2005
#define IDC_HIST_LIST    4000
#define IDC_HIST_HINT    4001
#define IDC_TV_EDIT      3000

typedef struct {
    char hash[41];
    char date[32];
    char author[96];
    char subject[256];
} HIST_ROW;

static HIST_ROW g_hist[HIST_MAX_ROWS];
static int g_hist_n = 0;
static char g_hist_repo_u8[MAXU8];
static char g_hist_canon[MAXU8];
static char g_hist_objname[MAXU8];
static char g_hist_pb9_ansi[MAXANSI];
static GITCTX *g_hist_ctx = NULL;
static HMODULE g_rich_mod = NULL;
static const wchar_t *g_rich_class = NULL;

/* Convert one text line to UTF-16: try UTF-8 first (git metadata is UTF-8),
 * fall back to GBK (PB9 exports raw source bytes in the system code page). */
static int hist_line_to_wide(const char *s, int len, wchar_t *w, int wsz)
{
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, len, w, wsz);
    if (n > 0) return n;
    return MultiByteToWideChar(936, 0, s, len, w, wsz);
}

static void hist_field_w(const char *s, wchar_t *w, int wsz)
{
    int n;
    w[0] = 0;
    if (!s || !*s || wsz <= 1) return;
    n = hist_line_to_wide(s, (int)strlen(s), w, wsz - 1);
    if (n > 0) w[n] = 0;
}

/* RichEdit 2.0+ loader; NULL => plain EDIT fallback (no colors). */
static const wchar_t *hist_rich_class(void)
{
    if (!g_rich_mod) {
        g_rich_mod = LoadLibraryA("Msftedit.dll");
        if (g_rich_mod) g_rich_class = L"RICHEDIT50W";
    }
    if (!g_rich_mod) {
        g_rich_mod = LoadLibraryA("RICHED20.DLL");
        if (g_rich_mod) g_rich_class = L"RICHEDIT20W";
    }
    return g_rich_class;
}

/* Modal dialogs built from in-memory DLGTEMPLATEs. Using DialogBoxIndirect-
 * Param keeps us on the exact same native modal loop as MessageBoxW, which
 * PB9 demonstrably tolerates (our own Properties dialog uses it). A hand
 * rolled PeekMessage pump crashed PB9 with stack overflow (0xc00000fd) in
 * PBLIB90.dll when the window closed. */

#define DLG_STYLE_BASE (WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_SETFONT | \
                        DS_MODALFRAME | DS_CENTER | DS_NOFAILCREATE)

static LPBYTE dlg_align(LPBYTE p)
{
    return (LPBYTE)(((uintptr_t)p + 3) & ~(uintptr_t)3);
}

static LPBYTE dlg_wstr(LPBYTE p, const wchar_t *s)
{
    size_t n = wcslen(s) + 1;
    memcpy(p, s, n * sizeof(wchar_t));
    return p + n * sizeof(wchar_t);
}

static LPBYTE dlg_header(LPBYTE p, DWORD style, WORD cdit,
                         short cx, short cy, const wchar_t *title)
{
    DLGTEMPLATE *t = (DLGTEMPLATE *)p;
    t->style = style;
    t->dwExtendedStyle = WS_EX_DLGMODALFRAME;
    t->cdit = cdit;
    t->x = 0; t->y = 0; t->cx = cx; t->cy = cy;
    p = (LPBYTE)(t + 1);
    *(WORD *)p = 0; p += 2;              /* no menu */
    *(WORD *)p = 0; p += 2;              /* default dialog class */
    p = dlg_wstr(p, title);              /* caption */
    *(WORD *)p = 9; p += 2;              /* 9pt font */
    p = dlg_wstr(p, L"MS Shell Dlg 2");
    return dlg_align(p);
}

static LPBYTE dlg_item(LPBYTE p, DWORD style, DWORD ex,
                       short x, short y, short cx, short cy, WORD id,
                       const wchar_t *cls, const wchar_t *text)
{
    DLGITEMTEMPLATE *it = (DLGITEMTEMPLATE *)dlg_align(p);
    it->style = style;
    it->dwExtendedStyle = ex;
    it->x = x; it->y = y; it->cx = cx; it->cy = cy;
    it->id = id;
    p = (LPBYTE)(it + 1);
    p = dlg_wstr(p, cls);
    if (text && *text) p = dlg_wstr(p, text);
    else { *(WORD *)p = 0; p += 2; }     /* no caption */
    *(WORD *)p = 0; p += 2;              /* no extra creation data */
    return p;
}

/* ---------- text / diff viewer window ---------- */

typedef struct { int start, end; COLORREF c; } TV_SPAN;

static COLORREF tv_line_color(const char *s, int llen, int is_diff)
{
    if (!is_diff) return RGB(0, 0, 0);
    if (llen >= 6 && memcmp(s, "index ", 6) == 0) return RGB(128, 128, 128);
    if (llen >= 5 && memcmp(s, "diff ", 5) == 0) return RGB(128, 128, 128);
    if (llen >= 3 && memcmp(s, "+++", 3) == 0) return RGB(128, 128, 128);
    if (llen >= 3 && memcmp(s, "---", 3) == 0) return RGB(128, 128, 128);
    if (s[0] == '@') return RGB(0, 0, 200);
    if (s[0] == '+') return RGB(0, 140, 0);
    if (s[0] == '-') return RGB(190, 0, 0);
    return RGB(0, 0, 0);
}

static HFONT hist_mono_font(void)
{
    static HFONT mono = NULL;
    if (!mono)
        mono = CreateFontW(-14, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                           OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                           CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN,
                           L"Courier New");
    return mono;
}

/* viewer content kept in globals while the dialog runs (single SCC UI thread) */
static char *g_tv_bytes = NULL;
static DWORD g_tv_blen = 0;
static int g_tv_is_diff = 0;

static void tv_fill_edit(HWND edit, const char *bytes, DWORD blen, int is_diff)
{
    const wchar_t *rich = hist_rich_class();
    wchar_t *buf = NULL, *tmp = NULL;
    TV_SPAN *spans = NULL;
    int bcap, bpos = 0, nspans = 0;

    /* build UTF-16 text + color spans (per line, UTF-8 else GBK) */
    bcap = (int)blen * 2 + 8192;
    buf = (wchar_t *)malloc((size_t)bcap * sizeof(wchar_t));
    spans = (TV_SPAN *)malloc(sizeof(TV_SPAN) * (TV_MAX_LINES + 2));
    if (buf && spans) {
        DWORD i = 0;
        int lines = 0;
        DWORD maxlen = 1, len2;
        const char *p;
        /* first pass: max line length for one conversion buffer */
        p = bytes;
        while (p < bytes + blen) {
            const char *nl = (const char *)memchr(p, '\n', (size_t)(bytes + blen - p));
            len2 = nl ? (DWORD)(nl - p) : (DWORD)(bytes + blen - p);
            if (len2 > maxlen) maxlen = len2;
            if (!nl) break;
            p = nl + 1;
        }
        tmp = (wchar_t *)malloc(((size_t)maxlen + 4) * sizeof(wchar_t));
        if (tmp) {
            while (i <= blen && lines < TV_MAX_LINES) {
                const char *ls = bytes + i;
                const char *nl = (const char *)memchr(ls, '\n', (size_t)(bytes + blen - i));
                int llen = nl ? (int)(nl - ls) : (int)(bytes + blen - i);
                int wl;
                if (nl) i += (int)(nl - ls) + 1; else i = blen + 1;
                if (llen > 0 && ls[llen - 1] == '\r') llen--;
                wl = hist_line_to_wide(ls, llen, tmp, llen + 2);
                if (wl < 0) wl = 0;
                if (bpos + wl + 2 < bcap) {
                    memcpy(buf + bpos, tmp, (size_t)wl * sizeof(wchar_t));
                    buf[bpos + wl] = L'\r';
                    buf[bpos + wl + 1] = L'\n';
                    spans[nspans].start = bpos;
                    spans[nspans].end = bpos + wl;
                    spans[nspans].c = tv_line_color(ls, llen, is_diff);
                    nspans++;
                    bpos += wl + 2;
                }
                lines++;
            }
            if (i <= blen && bpos + 96 < bcap) {
                static const wchar_t note[] =
                    L"\r\n... (内容过长，仅显示前面部分) ...";
                int nl2 = (int)wcslen(note);
                memcpy(buf + bpos, note, (size_t)nl2 * sizeof(wchar_t));
                bpos += nl2;
            }
            buf[bpos] = 0;
        }
        free(tmp);
    }

    if (buf) {
        SetWindowTextW(edit, buf);
        if (is_diff && rich) {
            CHARFORMAT2W cf;
            int s2;
            for (s2 = 0; s2 < nspans; s2++) {
                if (spans[s2].c == RGB(0, 0, 0)) continue;
                memset(&cf, 0, sizeof(cf));
                cf.cbSize = (UINT)sizeof(cf);
                cf.dwMask = CFM_COLOR;
                cf.crTextColor = spans[s2].c;
                SendMessageW(edit, EM_SETSEL,
                             (WPARAM)spans[s2].start, (LPARAM)spans[s2].end);
                SendMessageW(edit, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&cf);
            }
        }
        SendMessageW(edit, EM_SETSEL, 0, 0);
        SendMessageW(edit, EM_SCROLLCARET, 0, 0);
    }
    free(buf);
    free(spans);
}

static INT_PTR CALLBACK tv_dlg_proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m) {
    case WM_INITDIALOG: {
        HWND e = GetDlgItem(w, IDC_TV_EDIT);
        char ac[16];
        if (e) {
            SendMessageW(e, WM_SETFONT, (WPARAM)hist_mono_font(), MAKELPARAM(TRUE, 0));
            tv_fill_edit(e, g_tv_bytes, g_tv_blen, g_tv_is_diff);
        }
        if (GetEnvironmentVariableA("PB9GIT_HIST_AUTOCLOSE", ac, sizeof(ac)) > 0 &&
            atoi(ac) > 0)
            SetTimer(w, 1, (UINT)(atoi(ac) * 1000), NULL);
        return FALSE;
    }
    case WM_SIZE: {
        HWND e = GetDlgItem(w, IDC_TV_EDIT);
        if (e) MoveWindow(e, 0, 0, LOWORD(lp), HIWORD(lp), TRUE);
        return TRUE;
    }
    case WM_TIMER:
        EndDialog(w, 0);
        return TRUE;
    case WM_CLOSE:
        EndDialog(w, 0);
        return TRUE;
    }
    return FALSE;
}

static void tv_open(HWND owner, const wchar_t *title,
                    const char *bytes, DWORD blen, int is_diff)
{
    static BYTE tmpl[4096];
    LPBYTE p;
    const wchar_t *rich = hist_rich_class();

    g_tv_bytes = (char *)malloc((size_t)blen + 1);
    if (!g_tv_bytes) {
        msgbox_u8(owner, "内存不足，无法显示内容。", "查看");
        return;
    }
    memcpy(g_tv_bytes, bytes, blen);
    g_tv_bytes[blen] = '\0';
    g_tv_blen = blen;
    g_tv_is_diff = is_diff;

    p = dlg_header(tmpl, DLG_STYLE_BASE | WS_THICKFRAME | WS_MAXIMIZEBOX,
                   1, 420, 240, title);
    p = dlg_item(p,
                 WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL | WS_TABSTOP |
                 ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | ES_AUTOHSCROLL,
                 WS_EX_CLIENTEDGE,
                 2, 2, 416, 236, IDC_TV_EDIT,
                 rich ? rich : L"EDIT", NULL);
    DialogBoxIndirectParamW(GetModuleHandleW(NULL), (LPCDLGTEMPLATEW)tmpl,
                            owner, tv_dlg_proc, 0);
    free(g_tv_bytes);
    g_tv_bytes = NULL;
}

/* ---------- history window ---------- */

static int hist_parse_log(const char *s)
{
    g_hist_n = 0;
    if (!s) return 0;
    while (*s && g_hist_n < HIST_MAX_ROWS) {
        HIST_ROW *r = &g_hist[g_hist_n];
        const char *e;
        const char *f[3];
        int i, len;
        size_t rec;
        /* records are separated by \x1e followed by \n; skip the leftover */
        while (*s == '\r' || *s == '\n') s++;
        if (!*s) break;
        e = strchr(s, '\x1e');
        rec = e ? (size_t)(e - s) : strlen(s);
        memset(r, 0, sizeof(*r));
        /* fields: hash \x1f date \x1f author \x1f subject */
        f[0] = memchr(s, '\x1f', rec);
        if (!f[0]) break;
        f[1] = memchr(f[0] + 1, '\x1f', rec - (size_t)(f[0] - s) - 1);
        if (!f[1]) break;
        f[2] = memchr(f[1] + 1, '\x1f', rec - (size_t)(f[1] - s) - 1);
        if (!f[2]) break;
        len = (int)(f[0] - s);
        if (len > 40) len = 40;
        memcpy(r->hash, s, (size_t)len);
        r->hash[len] = '\0';
        /* defensive: keep hex chars only, so a stray separator never
         * leaks into the git command line */
        for (i = 0; r->hash[i]; i++) {
            char c = r->hash[i];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                  (c >= 'A' && c <= 'F'))) {
                r->hash[i] = '\0';
                break;
            }
        }
        len = (int)(f[1] - f[0] - 1);
        if (len > 30) len = 30;
        memcpy(r->date, f[0] + 1, (size_t)len);
        r->date[len] = '\0';
        len = (int)(f[2] - f[1] - 1);
        if (len > 90) len = 90;
        memcpy(r->author, f[1] + 1, (size_t)len);
        r->author[len] = '\0';
        len = (int)(s + rec - f[2] - 1);
        if (len > 250) len = 250;
        memcpy(r->subject, f[2] + 1, (size_t)len);
        r->subject[len] = '\0';
        /* strip CR/LF from subject */
        for (i = 0; r->subject[i]; i++)
            if (r->subject[i] == '\r' || r->subject[i] == '\n') {
                r->subject[i] = ' ';
                if (r->subject[i + 1] == '\0') { r->subject[i] = '\0'; break; }
            }
        g_hist_n++;
        if (!e) break;
        s = e + 1;
    }
    return g_hist_n;
}

static int hist_fetch_log(GITCTX *ctx)
{
    char cmd[MAXU8 * 2];
    char out_ansi[16];
    int rc;
    snprintf(cmd, sizeof(cmd),
             "-C \"%s\" -c core.quotepath=false log -n %d "
             "--date=format:\"%%Y-%%m-%%d %%H:%%M\" "
             "--format=\"%%H%%x1f%%ad%%x1f%%an%%x1f%%s%%x1e\" -- \"%s\"",
             g_hist_repo_u8, HIST_MAX_ROWS, g_hist_canon);
    out_ansi[0] = '\0';
    rc = git_run(cmd, out_ansi, sizeof(out_ansi), GIT_TIMEOUT_MS);
    if (rc != 0) return 0;
    hist_parse_log(g_raw);
    pb_log("  history log rc=0 rawlen=%lu rows=%d",
           (unsigned long)g_raw_len, g_hist_n);
    return 1;
}

static int hist_get_sel(HWND lv, int *first, int *second)
{
    int i = -1, n = 0;
    *first = *second = -1;
    for (;;) {
        i = (int)SendMessageW(lv, LVM_GETNEXTITEM, (WPARAM)i,
                              MAKELPARAM(LVNI_SELECTED, 0));
        if (i == -1) break;
        if (n == 0) *first = i;
        else if (n == 1) *second = i;
        n++;
        if (n >= 3) break;
    }
    return n;
}

static void hist_view_version(HWND owner, const char *hash)
{
    char cmd[MAXU8 * 2];
    char out_ansi[16];
    wchar_t title[320], objw[128], hw[48];
    int rc;
    snprintf(cmd, sizeof(cmd), "-C \"%s\" show \"%s:%s\"",
             g_hist_repo_u8, hash, g_hist_canon);
    out_ansi[0] = '\0';
    rc = git_run(cmd, out_ansi, sizeof(out_ansi), GIT_TIMEOUT_MS);
    if (rc != 0) {
        msgbox_u8(owner, "读取该版本内容失败 (git show 出错，详见日志)", "查看内容");
        return;
    }
    if (g_raw_len == 0) {
        msgbox_u8(owner, "该版本内容为空文件。", "查看内容");
        return;
    }
    hist_field_w(g_hist_objname, objw, 128);
    hist_field_w(hash, hw, 48);
    _snwprintf(title, 300, L"内容查看 - %s @ %s", objw, hw);
    title[299] = 0;
    tv_open(owner, title, g_raw, g_raw_len, 0);
}

static void hist_diff(HWND owner, const char *h_old, const char *h_new,
                      const wchar_t *h_old_w, const wchar_t *h_new_w)
{
    char cmd[MAXU8 * 2];
    char out_ansi[16];
    wchar_t title[400], objw[128];
    int rc;
    if (h_new)
        snprintf(cmd, sizeof(cmd),
                 "-C \"%s\" -c core.quotepath=false diff --no-color "
                 "--no-ext-diff -U5 %s %s -- \"%s\"",
                 g_hist_repo_u8, h_old, h_new, g_hist_canon);
    else
        snprintf(cmd, sizeof(cmd),
                 "-C \"%s\" -c core.quotepath=false diff --no-color "
                 "--no-ext-diff -U5 %s -- \"%s\"",
                 g_hist_repo_u8, h_old, g_hist_canon);
    out_ansi[0] = '\0';
    rc = git_run(cmd, out_ansi, sizeof(out_ansi), GIT_TIMEOUT_MS);
    if (rc > 1) {
        msgbox_u8(owner, "git diff 执行失败 (详见日志)", "版本对比");
        return;
    }
    hist_field_w(g_hist_objname, objw, 128);
    if (g_raw_len == 0) {
        msgbox_u8(owner, "两个版本内容完全相同，没有差异。", "版本对比");
        return;
    }
    if (h_new)
        _snwprintf(title, 380, L"版本对比 - %s : %s -> %s", objw, h_old_w, h_new_w);
    else
        _snwprintf(title, 380, L"版本对比 - %s : 当前工作区 vs %s", objw, h_old_w);
    title[379] = 0;
    tv_open(owner, title, g_raw, g_raw_len, 1);
}

static void hist_revert_version(HWND owner, int idx)
{
    char cmd[MAXU8 * 2];
    char out_ansi[16];
    wchar_t msgw[512], subjw[256], hw[48];
    int rc;
    snprintf(cmd, sizeof(cmd), "-C \"%s\" checkout %s -- \"%s\"",
             g_hist_repo_u8, g_hist[idx].hash, g_hist_canon);
    out_ansi[0] = '\0';
    rc = git_run(cmd, out_ansi, sizeof(out_ansi), GIT_TIMEOUT_MS);
    if (rc != 0) {
        msgbox_u8(owner, "取回版本失败 (git checkout 出错，详见日志)", "取回此版本");
        return;
    }
    /* sync the retrieved source to the PB9 flat path so Check Out imports it */
    if (g_q_tracked_len == 0 && g_hist_ctx)
        g_q_tracked_len = load_tracked(g_hist_ctx, g_q_tracked, sizeof(g_q_tracked));
    if (g_hist_ctx && g_hist_pb9_ansi[0])
        stage_to_pb9(g_hist_ctx, g_hist_pb9_ansi, g_q_tracked, g_q_tracked_len);
    g_q_tracked_tick = 0;
    g_q_status_tick = 0;
    pb_log("  history revert to %s [%s] staged=%s",
           g_hist[idx].hash, g_hist_canon, g_hist_pb9_ansi[0] ? "yes" : "no");
    hist_field_w(g_hist[idx].subject, subjw, 256);
    hist_field_w(g_hist[idx].hash, hw, 48);
    _snwprintf(msgw, 500,
               L"已取回历史版本 %s 到 Git 工作区：\n\"%s\"\n\n"
               L"后续操作：\n"
               L"1. 在 PB9 中对该对象执行 Check Out，源码会导入 IDE；\n"
               L"2. 再执行 Check In 即可把该历史版本提交为新版本。\n"
               L"(若不想要，请再执行一次拉最新/刷新恢复)",
               hw, subjw);
    msgw[499] = 0;
    MessageBoxW(owner, msgw, L"取回此版本", MB_OK | MB_ICONINFORMATION);
}

static void hist_setup_list(HWND lv)
{
    LVCOLUMNW col;
    int i;
    wchar_t wh[64], wd[64], wa[64], ws[256];
    SendMessageW(lv, LVM_SETEXTENDEDLISTVIEWSTYLE, 0,
                 LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);
    memset(&col, 0, sizeof(col));
    col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
    col.fmt = LVCFMT_LEFT;
    wcscpy(wh, L"版本");       col.pszText = wh; col.cx = 100;
    SendMessageW(lv, LVM_INSERTCOLUMNW, 0, (LPARAM)&col);
    wcscpy(wd, L"提交时间");   col.pszText = wd; col.cx = 130;
    SendMessageW(lv, LVM_INSERTCOLUMNW, 1, (LPARAM)&col);
    wcscpy(wa, L"作者");       col.pszText = wa; col.cx = 90;
    SendMessageW(lv, LVM_INSERTCOLUMNW, 2, (LPARAM)&col);
    wcscpy(ws, L"提交说明");   col.pszText = ws; col.cx = 420;
    SendMessageW(lv, LVM_INSERTCOLUMNW, 3, (LPARAM)&col);
    for (i = 0; i < g_hist_n; i++) {
        LVITEMW it;
        wchar_t th[41], td[32], ta[96], ts[256];
        memset(&it, 0, sizeof(it));
        hist_field_w(g_hist[i].hash, th, 41);
        hist_field_w(g_hist[i].date, td, 32);
        hist_field_w(g_hist[i].author, ta, 96);
        hist_field_w(g_hist[i].subject, ts, 256);
        it.mask = LVIF_TEXT;
        it.iItem = i;
        it.iSubItem = 0;
        it.pszText = th;
        SendMessageW(lv, LVM_INSERTITEMW, 0, (LPARAM)&it);
        it.iSubItem = 1; it.pszText = td;
        SendMessageW(lv, LVM_SETITEMW, 0, (LPARAM)&it);
        it.iSubItem = 2; it.pszText = ta;
        SendMessageW(lv, LVM_SETITEMW, 0, (LPARAM)&it);
        it.iSubItem = 3; it.pszText = ts;
        SendMessageW(lv, LVM_SETITEMW, 0, (LPARAM)&it);
    }
}

static INT_PTR CALLBACK hist_dlg_proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m) {
    case WM_INITDIALOG: {
        char ac[16];
        hist_setup_list(GetDlgItem(w, IDC_HIST_LIST));
        if (GetEnvironmentVariableA("PB9GIT_HIST_AUTOCLOSE", ac, sizeof(ac)) > 0 &&
            atoi(ac) > 0)
            SetTimer(w, 1, (UINT)(atoi(ac) * 1000), NULL);
        /* test hook: select rows 1+2 (skipping row 0) and auto-click
         * "compare two versions" to exercise the multi-hash diff path */
        if (GetEnvironmentVariableA("PB9GIT_HIST_AUTODIFF2", ac, sizeof(ac)) > 0 &&
            atoi(ac) == 1 && g_hist_n >= 2)
            SetTimer(w, 2, 300, NULL);  /* click after init completes */
        return FALSE;
    }
    case WM_SIZE: {
        int cw = LOWORD(lp), ch = HIWORD(lp);
        MoveWindow(GetDlgItem(w, IDC_HIST_LIST), 8, 8, cw - 16, ch - 84, TRUE);
        MoveWindow(GetDlgItem(w, IDC_HIST_HINT), 8, ch - 70, cw - 16, 20, TRUE);
        MoveWindow(GetDlgItem(w, IDC_HIST_VIEW), 8, ch - 42, 110, 28, TRUE);
        MoveWindow(GetDlgItem(w, IDC_HIST_DIFFCUR), 126, ch - 42, 120, 28, TRUE);
        MoveWindow(GetDlgItem(w, IDC_HIST_DIFF2), 254, ch - 42, 120, 28, TRUE);
        MoveWindow(GetDlgItem(w, IDC_HIST_REVERT), 382, ch - 42, 110, 28, TRUE);
        MoveWindow(GetDlgItem(w, IDC_HIST_CLOSE), cw - 90, ch - 42, 80, 28, TRUE);
        return TRUE;
    }
    case WM_TIMER:
        if (wp == 2 && g_hist_n >= 2) {
            /* auto-test: select rows 0+1 and click "compare two versions" */
            HWND lv = GetDlgItem(w, IDC_HIST_LIST);
            LVITEMW sel;
            KillTimer(w, 2);  /* fire once only */
            memset(&sel, 0, sizeof(sel));
            sel.mask = LVIF_STATE;
            sel.state = LVIS_SELECTED;
            sel.stateMask = LVIS_SELECTED;
            SendMessageW(lv, LVM_SETITEMSTATE, 1, (LPARAM)&sel);
            SendMessageW(lv, LVM_SETITEMSTATE, 0, (LPARAM)&sel);
            SendMessageW(w, WM_COMMAND,
                         MAKEWPARAM(IDC_HIST_DIFF2, BN_CLICKED), 0);
            return TRUE;
        }
        EndDialog(w, 0);
        return TRUE;
    case WM_CLOSE:
        EndDialog(w, 0);
        return TRUE;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_HIST_CLOSE:
        case IDCANCEL:
            EndDialog(w, 0);
            return TRUE;
        case IDC_HIST_VIEW: {
            int i1, i2;
            if (hist_get_sel(GetDlgItem(w, IDC_HIST_LIST), &i1, &i2) == 1 &&
                i1 >= 0 && i1 < g_hist_n)
                hist_view_version(w, g_hist[i1].hash);
            else
                MessageBoxW(w, L"请先在列表中选中一行。", L"查看内容",
                            MB_OK | MB_ICONINFORMATION);
            return TRUE;
        }
        case IDC_HIST_DIFFCUR: {
            int i1, i2;
            if (hist_get_sel(GetDlgItem(w, IDC_HIST_LIST), &i1, &i2) == 1 &&
                i1 >= 0 && i1 < g_hist_n) {
                wchar_t hw[48];
                hist_field_w(g_hist[i1].hash, hw, 48);
                hist_diff(w, g_hist[i1].hash, NULL, hw, NULL);
            } else
                MessageBoxW(w, L"请先在列表中选中一行。", L"对比当前版本",
                            MB_OK | MB_ICONINFORMATION);
            return TRUE;
        }
        case IDC_HIST_DIFF2: {
            int i1, i2;
            if (hist_get_sel(GetDlgItem(w, IDC_HIST_LIST), &i1, &i2) == 2 &&
                i1 >= 0 && i2 >= 0) {
                wchar_t hw1[48], hw2[48];
                /* list is newest-first: i1 < i2 means i1 is newer */
                hist_field_w(g_hist[i2].hash, hw1, 48);
                hist_field_w(g_hist[i1].hash, hw2, 48);
                hist_diff(w, g_hist[i2].hash, g_hist[i1].hash, hw1, hw2);
            } else
                MessageBoxW(w, L"请按住 Ctrl 选中两行。", L"对比两个版本",
                            MB_OK | MB_ICONINFORMATION);
            return TRUE;
        }
        case IDC_HIST_REVERT: {
            int i1, i2;
            if (hist_get_sel(GetDlgItem(w, IDC_HIST_LIST), &i1, &i2) == 1 &&
                i1 >= 0 && i1 < g_hist_n) {
                wchar_t msgw[512], subjw[256], hw[48], dtw[32];
                int yn;
                hist_field_w(g_hist[i1].subject, subjw, 256);
                hist_field_w(g_hist[i1].hash, hw, 48);
                hist_field_w(g_hist[i1].date, dtw, 32);
                _snwprintf(msgw, 500,
                           L"确认取回此版本？\n\n版本: %s  (%s)\n说明: %s\n\n"
                           L"取回后 Git 工作区将恢复为该版本内容，"
                           L"当前未提交的修改会被覆盖。",
                           hw, dtw, subjw);
                msgw[499] = 0;
                yn = MessageBoxW(w, msgw, L"取回此版本",
                                 MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
                if (yn == IDYES)
                    hist_revert_version(w, i1);
            } else
                MessageBoxW(w, L"请先在列表中选中一行。", L"取回此版本",
                            MB_OK | MB_ICONINFORMATION);
            return TRUE;
        }
        }
        return TRUE;
    case WM_NOTIFY: {
        NMHDR *nm = (NMHDR *)lp;
        if (nm && nm->idFrom == IDC_HIST_LIST && nm->code == NM_DBLCLK) {
            NMITEMACTIVATE *ia = (NMITEMACTIVATE *)lp;
            if (ia->iItem >= 0 && ia->iItem < g_hist_n) {
                wchar_t hw[48];
                hist_field_w(g_hist[ia->iItem].hash, hw, 48);
                hist_diff(w, g_hist[ia->iItem].hash, NULL, hw, NULL);
            }
        }
        return TRUE;
    }
    }
    return FALSE;
}

/* set the history target before fetching; hist_open() reuses these */
static void hist_set_target(GITCTX *ctx, const char *pb9_ansi,
                            const char *objname_utf8, const char *canon)
{
    strncpy(g_hist_repo_u8, ctx->repo_utf8, sizeof(g_hist_repo_u8) - 1);
    g_hist_repo_u8[sizeof(g_hist_repo_u8) - 1] = '\0';
    strncpy(g_hist_canon, canon, sizeof(g_hist_canon) - 1);
    g_hist_canon[sizeof(g_hist_canon) - 1] = '\0';
    strncpy(g_hist_objname, objname_utf8, sizeof(g_hist_objname) - 1);
    g_hist_objname[sizeof(g_hist_objname) - 1] = '\0';
    strncpy(g_hist_pb9_ansi, pb9_ansi ? pb9_ansi : "", sizeof(g_hist_pb9_ansi) - 1);
    g_hist_pb9_ansi[sizeof(g_hist_pb9_ansi) - 1] = '\0';
    g_hist_ctx = ctx;
}

static void hist_open(HWND parent, GITCTX *ctx, const char *pb9_ansi,
                      const char *objname_utf8, const char *canon)
{
    static BYTE tmpl[8192];
    static int cc_done = 0;
    INITCOMMONCONTROLSEX icc;
    LPBYTE p;
    wchar_t title[200], objw[128];

    if (!cc_done) {
        memset(&icc, 0, sizeof(icc));
        icc.dwSize = sizeof(icc);
        icc.dwICC = ICC_LISTVIEW_CLASSES;
        InitCommonControlsEx(&icc);
        cc_done = 1;
    }
    hist_set_target(ctx, pb9_ansi, objname_utf8, canon);

    pb_log("  history rows=%d for [%s]", g_hist_n, g_hist_canon);
    if (g_hist_n == 0) {
        msgbox_u8(parent, "该对象暂无提交历史记录。", "提交历史");
        return;
    }

    hist_field_w(objname_utf8, objw, 128);
    _snwprintf(title, 190, L"提交历史 - %s (Git)", objw);
    title[189] = 0;
    p = dlg_header(tmpl, DLG_STYLE_BASE | WS_THICKFRAME | WS_MAXIMIZEBOX,
                   7, 400, 224, title);
    p = dlg_item(p,
                 WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_TABSTOP |
                 LVS_REPORT | LVS_SHOWSELALWAYS,
                 WS_EX_CLIENTEDGE,
                 2, 2, 396, 188, IDC_HIST_LIST, L"SysListView32", NULL);
    p = dlg_item(p, WS_CHILD | WS_VISIBLE, 0,
                 4, 192, 392, 8, IDC_HIST_HINT, L"Static",
                 L"双击行 = 与当前版本对比 | 选中 2 行 = 对比两个版本 | 取回此版本 = 恢复历史源码");
    p = dlg_item(p, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0,
                 4, 204, 44, 14, IDC_HIST_VIEW, L"Button", L"查看内容");
    p = dlg_item(p, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0,
                 52, 204, 52, 14, IDC_HIST_DIFFCUR, L"Button", L"对比当前版本");
    p = dlg_item(p, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0,
                 108, 204, 52, 14, IDC_HIST_DIFF2, L"Button", L"对比两个版本");
    p = dlg_item(p, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0,
                 164, 204, 46, 14, IDC_HIST_REVERT, L"Button", L"取回此版本");
    p = dlg_item(p, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0,
                 352, 204, 46, 14, IDC_HIST_CLOSE, L"Button", L"关闭");
    DialogBoxIndirectParamW(GetModuleHandleW(NULL), (LPCDLGTEMPLATEW)tmpl,
                            parent, hist_dlg_proc, 0);
}

__declspec(dllexport) SCCRTN __cdecl SccHistory(LPVOID c, HWND h, LONG n, LPCSTR *f, LONG d, LPCMDOPTS o)
{
    GITCTX *ctx = (GITCTX *)c;
    char canon[MAXU8], f_utf8[MAXU8];
    (void)d; (void)o;
    pb_log("SccHistory nFiles=%ld", n);
    if (!ctx || !ctx->active) return SCC_E_PROJNOTOPEN;
    if (n <= 0 || !f || !f[0]) return SCC_OK;
    if (!ansi_to_utf8(f[0], f_utf8, sizeof(f_utf8))) {
        strncpy(f_utf8, f[0], sizeof(f_utf8) - 1);
        f_utf8[sizeof(f_utf8) - 1] = '\0';
    }
    /* props_canon -> rel_path_u8 expects an ANSI (GBK) path and converts it
     * internally; passing f_utf8 here would double-convert Chinese directory
     * names into mojibake and git log would find no commits. */
    props_canon(ctx->repo_utf8, f[0], canon, sizeof(canon));
    pb_log("  history object [%s] -> [%s]", f_utf8, canon);
    if (!canon[0]) {
        char msg[640];
        snprintf(msg, sizeof(msg),
                 "对象未纳入版本控制（Git 中没有对应源文件）：\n%s\n\n"
                 "请先 Add Source 提交该对象。",
                 f_utf8);
        msgbox_u8(h, msg, "提交历史");
        return SCC_OK;
    }
    hist_set_target(ctx, f[0], f_utf8, canon);
    if (!hist_fetch_log(ctx)) {
        msgbox_u8(h, "读取提交历史失败 (git log 出错，详见日志)", "提交历史");
        return SCC_OK;
    }
    /* Test hook for headless regression harnesses; normal IDE runs never set it. */
    if (getenv("PBGITBRIDGE_HIST_NOUI")) return SCC_OK;
    hist_open(h, ctx, f[0], f_utf8, canon);
    return SCC_OK;
}

__declspec(dllexport) SCCRTN __cdecl SccProperties(LPVOID c, HWND h, LPCSTR f)
{
    GITCTX *ctx = (GITCTX *)c;
    char canon[MAXU8], msg[4096], f_utf8[MAXU8];
    int co = 0, mod = 0;
    if (!ctx || !ctx->active) return SCC_E_PROJNOTOPEN;
    if (!f || !*f) return SCC_E_INVALIDFILEPATH;
    if (!ansi_to_utf8(f, f_utf8, sizeof(f_utf8))) {
        strncpy(f_utf8, f, sizeof(f_utf8) - 1);
        f_utf8[sizeof(f_utf8) - 1] = '\0';
    }
    props_canon(ctx->repo_utf8, f, canon, sizeof(canon));
    co = canon[0] && co_has(canon);
    mod = canon[0] && in_nul_list(g_q_status, g_q_status_len, canon, 1);
    snprintf(msg, sizeof(msg),
             "PB Git Bridge - 对象属性\n\n"
             "IDE 路径: %s\n"
             "Git 路径: %s\n"
             "仓库: %s\n"
             "HEAD: %s\n"
             "状态: %s\n\n"
             "说明: Git 无独占锁；Check Out 只记录签出标记，\n"
             "Check In / Undo Check Out 后自动恢复为绿点。",
             f_utf8, canon[0] ? canon : "(未跟踪)", ctx->repo_utf8,
             g_q_head_short[0] ? g_q_head_short : "(未知)",
             co ? "已签出 (Check Out)" : (mod ? "已修改" : "受控 / 未修改"));
    pb_log("SccProperties [%s] -> [%s] co=%d mod=%d", f, canon, co, mod);
    msgbox_u8(h, msg, "PB Git Bridge - Properties");
    return SCC_OK;
}
/* PB9 "Source Control -> Run Source Control" = one-click full sync */
__declspec(dllexport) SCCRTN __cdecl SccRunScc(LPVOID c, HWND h, LONG n, LPCSTR *f)
{
    (void)c; (void)h; (void)n; (void)f;
    pb_log("SccRunScc -> full auto sync");
    spawn_sync("--auto --reopen");
    return SCC_OK;
}
__declspec(dllexport) SCCRTN __cdecl SccGetCommandOptions(LPVOID c, HWND h, int cmd, LPCMDOPTS *o) { (void)c;(void)h;(void)cmd; if (o) *o = NULL; return SCC_I_FILENOTAFFECTED; }
__declspec(dllexport) SCCRTN __cdecl SccGetEvents(LPVOID c, LPSTR f, LPLONG s, LPLONG r) { (void)c;(void)f;(void)s; if (r) *r = 0; return SCC_OK; }
typedef void (__stdcall *SCC_STATUS_CB)(LPVOID, LPCSTR, LONG);
/* Directory nodes (workspace / target / library) are under Git control,
 * otherwise PB9 hides the Source Control context menu on those nodes. */
__declspec(dllexport) SCCRTN __cdecl SccDirQueryInfo(LPVOID c, LONG n, LPCSTR *d, LPLONG s)
{
    LONG i;
    (void)c; (void)d;
    for (i = 0; i < n; i++) s[i] = SCC_STATUS_CONTROLLED;
    return SCC_OK;
}
/* Used by PB9's Check In / Check Out dialogs to populate the file list. */
__declspec(dllexport) SCCRTN __cdecl SccPopulateList(
    LPVOID c, int cmd, LONG n, LPCSTR *f, void *pfn, void *data, LPLONG s, LONG flags)
{
    GITCTX *ctx = (GITCTX *)c;
    LONG i;
    (void)cmd; (void)flags;
    if (!ctx || !ctx->active) return SCC_E_PROJNOTOPEN;
    if (n <= 0 || !f) return SCC_OK;
    if (g_q_tracked_len == 0)
        g_q_tracked_len = load_tracked(ctx, g_q_tracked, sizeof(g_q_tracked));
    for (i = 0; i < n; i++) {
        char rel[MAXU8], rel_map[MAXU8];
        long st = SCC_STATUS_NOTCONTROLLED;
        if (f[i] && rel_path_u8(ctx->repo_utf8, f[i], rel, sizeof(rel)) &&
            map_ws_rel(rel, g_q_tracked, g_q_tracked_len, rel_map, sizeof(rel_map)))
            st = SCC_STATUS_CONTROLLED;
        if (s) s[i] = st;
        if (pfn && f[i]) ((SCC_STATUS_CB)pfn)(data, f[i], st);
    }
    return SCC_OK;
}
__declspec(dllexport) SCCRTN __cdecl SccWillCreateSccFile(LPVOID c, LONG n, LPCSTR *f, LPBOOL r) { (void)c;(void)f; LONG i; for (i=0;i<n;i++) r[i]=FALSE; return SCC_OK; }
__declspec(dllexport) SCCRTN __cdecl SccGetExtendedCapabilities(LPVOID c, LONG cap, LPBOOL sup) { (void)c;(void)cap; if (sup) *sup = FALSE; return SCC_OK; }
