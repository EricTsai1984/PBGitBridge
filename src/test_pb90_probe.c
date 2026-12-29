/* Probe: verify autodetect_pb90 registry logic from a 32-bit binary. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>

int main(void)
{
    HKEY hk;
    LONG rc;
    char loc[MAX_PATH], p[MAX_PATH];
    DWORD type, sz;
    static const REGSAM views[] = { KEY_READ, KEY_READ | KEY_WOW64_64KEY };
    static const char *roots[] = { "E:\\Sybase", "D:\\Sybase", "C:\\Sybase",
        "C:\\Program Files (x86)\\Sybase", "C:\\Program Files\\Sybase" };
    int v, k;
    for (v = 0; v < 2; v++) {
        rc = RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                           "SOFTWARE\\Sybase\\PowerBuilder\\9.0", 0, views[v], &hk);
        if (rc != ERROR_SUCCESS) { printf("view %d: open rc=%ld\n", v, rc); continue; }
        sz = sizeof(loc);
        rc = RegQueryValueExA(hk, "Location", NULL, &type, (BYTE *)loc, &sz);
        RegCloseKey(hk);
        printf("view %d: Location rc=%ld val=[%s]\n", v, rc, loc);
        if (rc == ERROR_SUCCESS && type == REG_SZ && loc[0]) {
            snprintf(p, sizeof(p), "%s\\PowerBuilder 9.0\\PB90.EXE", loc);
            if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) {
                printf("FOUND: %s\n", p);
                return 0;
            }
            printf("  (not exists: %s)\n", p);
        }
    }
    for (k = 0; k < 5; k++) {
        snprintf(p, sizeof(p), "%s\\PowerBuilder 9.0\\PB90.EXE", roots[k]);
        if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) {
            printf("FOUND (path): %s\n", p);
            return 0;
        }
    }
    printf("NOT FOUND\n");
    return 1;
}
