/* prof-symcheck against `atos` for every function in spike_target (T3v):
 * the resolver and atos must print the same text for each function's first
 * address and an address a few bytes in. macOS only (atos, nm). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static int failures;

#if defined(__APPLE__) && defined(SPIKE_TARGET_PATH) && defined(PROF_SYMCHECK_PATH)

#define TIMEOUT "perl -e 'alarm 30; exec @ARGV' "

static char *slurp_cmd(const char *cmd)
{
    FILE *f = popen(cmd, "r");
    if (!f) return NULL;
    size_t cap = 1 << 14, len = 0, n;
    char *out = malloc(cap);
    while (out && (n = fread(out + len, 1, cap - len - 1, f)) > 0) {
        len += n;
        if (len + 1 >= cap) { cap *= 2; out = realloc(out, cap); }
    }
    if (out) out[len] = 0;
    pclose(f);
    return out;
}

int test_symcheck(void)
{
    failures = 0;
    char *nm = slurp_cmd(TIMEOUT "nm -n " SPIKE_TARGET_PATH " 2>/dev/null");
    CHECK(nm != NULL);
    if (!nm) return failures;

    /* "0000000100000a4c t _burn_sin": every text symbol but the Mach header. */
    char addrs[8192] = "";
    int nfunc = 0;
    for (char *line = strtok(nm, "\n"); line; line = strtok(NULL, "\n")) {
        unsigned long long a;
        char type, name[256];
        if (sscanf(line, "%llx %c %255s", &a, &type, name) != 3) continue;
        if ((type != 'T' && type != 't') || strcmp(name, "__mh_execute_header") == 0) continue;
        char one[64];
        snprintf(one, sizeof one, " 0x%llx 0x%llx", a, a + 4);
        if (strlen(addrs) + strlen(one) + 1 >= sizeof addrs) break;
        strcat(addrs, one);
        nfunc++;
    }
    free(nm);
    CHECK(nfunc >= 8);

    char cmd[16384];
    snprintf(cmd, sizeof cmd, TIMEOUT "%s %s%s 2>&1", PROF_SYMCHECK_PATH, SPIKE_TARGET_PATH, addrs);
    char *mine = slurp_cmd(cmd);
    snprintf(cmd, sizeof cmd, TIMEOUT "atos -o %s -arch arm64 -l 0x100000000%s 2>&1", SPIKE_TARGET_PATH, addrs);
    char *theirs = slurp_cmd(cmd);
    CHECK(mine && theirs && mine[0] && theirs[0]);
    if (mine && theirs && strcmp(mine, theirs) != 0) {
        fprintf(stderr, "symcheck differs from atos:\n--- prof-symcheck\n%s--- atos\n%s", mine, theirs);
        failures++;
    }
    if (!failures) printf("symcheck: %d functions (x2 addresses) match atos\n", nfunc);
    free(mine);
    free(theirs);
    return failures;
}

#else

int test_symcheck(void)
{
    printf("symcheck: SKIPPED (not macOS)\n");
    return 0;
}

#endif
