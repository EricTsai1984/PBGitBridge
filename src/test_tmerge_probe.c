/* Standalone probe: verify find_tortoise_merge registry logic from 32-bit. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

static int find_tortoise_merge(char *out, int outsz)
{
    char path[MAX_PATH];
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
            printf("view %d: rc=%ld type=%lu val=[%s]\n",
                   v, rc, (unsigned long)type, path);
            if (rc == ERROR_SUCCESS && type == REG_SZ &&
                path[0] && GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) {
                snprintf(out, outsz, "%s", path);
                return 1;
            }
        } else {
            printf("view %d: open failed rc=%ld\n", v, rc);
        }
    }
    (void)pf; (void)pf86;
    return 0;
}

int main(void)
{
    char out[MAX_PATH];
    if (find_tortoise_merge(out, sizeof(out))) {
        printf("FOUND: %s\n", out);
        return 0;
    }
    printf("NOT FOUND\n");
    return 1;
}
