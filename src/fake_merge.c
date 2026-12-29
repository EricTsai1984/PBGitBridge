/* fake_merge.c - test double for a GUI 3-way merge tool.
 * Parses /merged:"path" (TortoiseGitMerge-style args), writes a fixed
 * resolved content (no conflict markers), exits 0. */
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
    int i;
    const char *merged = NULL;
    FILE *f;
    for (i = 1; i < argc; i++) {
        if (strncmp(argv[i], "/merged:", 8) == 0)
            merged = argv[i] + 8;
        else if (strncmp(argv[i], "/merged=", 8) == 0)
            merged = argv[i] + 8;
        else if (strncmp(argv[i], "/merged", 7) == 0 && argv[i][7] == ':')
            merged = argv[i] + 8;
    }
    if (!merged) { fprintf(stderr, "fake_merge: no /merged argument\n"); return 2; }
    f = fopen(merged, "wb");
    if (!f) { fprintf(stderr, "fake_merge: cannot open %s\n", merged); return 3; }
    fputs("resolved by fake tool\n", f);
    fclose(f);
    return 0;
}
