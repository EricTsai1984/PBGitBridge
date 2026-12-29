/* probe_scc.c - emulate PB9's (32-bit) SCC provider resolution chain */
#include <windows.h>
#include <stdio.h>

static void dump(HKEY root, const char *path, const char *value)
{
    HKEY k;
    LONG r = RegOpenKeyExA(root, path, 0, KEY_READ, &k);
    if (r != ERROR_SUCCESS) {
        printf("  [%-6s %s] OPEN FAIL rc=%ld\n",
               root == HKEY_LOCAL_MACHINE ? "HKLM" : "HKCU", path, r);
        return;
    }
    char buf[MAX_PATH];
    DWORD sz = sizeof(buf), type = 0;
    r = RegQueryValueExA(k, value, NULL, &type, (BYTE *)buf, &sz);
    if (r == ERROR_SUCCESS)
        printf("  [%-6s %s] %s = %s (type=%lu)\n",
               root == HKEY_LOCAL_MACHINE ? "HKLM" : "HKCU", path,
               value, buf, type);
    else
        printf("  [%-6s %s] QUERY '%s' FAIL rc=%ld\n",
               root == HKEY_LOCAL_MACHINE ? "HKLM" : "HKCU", path, value, r);
    RegCloseKey(k);
}

int main(void)
{
    BOOL wow = FALSE;
    IsWow64Process(GetCurrentProcess(), &wow);
    printf("probe process: %d-bit\n", wow ? 32 : 64);

    /* 1. enumerate what a plain 32-bit read sees */
    dump(HKEY_LOCAL_MACHINE,
         "SOFTWARE\\SourceCodeControlProvider\\InstalledSCCProviders",
         "PB Git Bridge");
    dump(HKEY_CURRENT_USER,
         "SOFTWARE\\SourceCodeControlProvider\\InstalledSCCProviders",
         "PB Git Bridge");

    /* 2. entity keys: where does provider data point? */
    dump(HKEY_CURRENT_USER, "Software\\PBGitBridge\\PB Git Bridge", "SCCServerPath");
    dump(HKEY_CURRENT_USER, "Software\\PBGitBridge\\PB Git Bridge", "SCCServerName");
    dump(HKEY_LOCAL_MACHINE, "Software\\PBGitBridge\\PB Git Bridge", "SCCServerPath");
    dump(HKEY_LOCAL_MACHINE, "Software\\PBGitBridge\\PB Git Bridge", "SCCServerName");

    /* 3. old names (should be gone) */
    dump(HKEY_LOCAL_MACHINE,
         "SOFTWARE\\SourceCodeControlProvider\\InstalledSCCProviders",
         "PB9 Git Bridge");
    dump(HKEY_CURRENT_USER,
         "SOFTWARE\\SourceCodeControlProvider\\InstalledSCCProviders",
         "PB9 Git Bridge");
    return 0;
}
