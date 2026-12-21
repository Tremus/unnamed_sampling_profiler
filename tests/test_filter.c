#include <stdio.h>
#include <string.h>

#include "session/session.h"
#include "ui/filter_ids.h"

static int g_f;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "test_filter.c:%d: %s\n", __LINE__, #c); g_f++; } } while (0)

static void ids(void)
{
    uint32_t out[8];
    const uint32_t a[] = { 2, 5, 9 };
    CHECK(filter_ids_has(a, 3, 5) && !filter_ids_has(a, 3, 6) && !filter_ids_has(a, 0, 0) && !filter_ids_has(a, 3, 0));
    uint32_t n = filter_ids_set(a, 3, 7, true, out);
    CHECK(n == 4 && out[0] == 2 && out[1] == 5 && out[2] == 7 && out[3] == 9);
    n = filter_ids_set(a, 3, 1, true, out);
    CHECK(n == 4 && out[0] == 1 && out[3] == 9);
    n = filter_ids_set(a, 3, 20, true, out);
    CHECK(n == 4 && out[3] == 20);
    n = filter_ids_set(a, 3, 5, true, out); /* already there */
    CHECK(n == 3 && out[1] == 5);
    n = filter_ids_set(a, 3, 5, false, out);
    CHECK(n == 2 && out[0] == 2 && out[1] == 9);
    n = filter_ids_set(a, 3, 4, false, out); /* absent */
    CHECK(n == 3);
    n = filter_ids_set(a, 0, 3, true, out);
    CHECK(n == 1 && out[0] == 3);
    n = filter_ids_prune(a, 3, 6, out);
    CHECK(n == 2 && out[1] == 5);
    n = filter_ids_prune(a, 3, 0, out);
    CHECK(n == 0);
    uint32_t u[] = { 9, 3, 3, 1, 9 };
    n = filter_ids_unique(u, 5);
    CHECK(n == 3 && u[0] == 1 && u[1] == 3 && u[2] == 9);
}

static void trim(void)
{
    uint32_t len;
    const char *p = filter_search_trim("  burn_sin \t", &len);
    CHECK(len == 8 && !strncmp(p, "burn_sin", 8));
    p = filter_search_trim("   ", &len);
    CHECK(len == 0);
    p = filter_search_trim("", &len);
    CHECK(len == 0);
    p = filter_search_trim("a b", &len);
    CHECK(len == 3 && p[0] == 'a');
}

static void system_mode(void)
{
    CHECK(filter_system_mode(0) == FILTER_SYS_SHOW);
    CHECK(filter_system_mode(QUERY_HIDE_SYSTEM) == FILTER_SYS_HIDE);
    CHECK(filter_system_mode(QUERY_COLLAPSE_SYSTEM) == FILTER_SYS_COLLAPSE);
    CHECK(filter_system_mode(QUERY_HIDE_SYSTEM | QUERY_COLLAPSE_SYSTEM) == FILTER_SYS_HIDE);
    uint32_t f = QUERY_FOLD_STUBS | QUERY_HIDE_SYSTEM;
    CHECK(filter_system_flags(f, FILTER_SYS_COLLAPSE) == (QUERY_FOLD_STUBS | QUERY_COLLAPSE_SYSTEM));
    CHECK(filter_system_flags(f, FILTER_SYS_SHOW) == QUERY_FOLD_STUBS);
    CHECK(filter_system_flags(QUERY_INLINED, FILTER_SYS_HIDE) == (QUERY_INLINED | QUERY_HIDE_SYSTEM));
}

static void spec(void)
{
    FilterSpec s;
    CHECK(filter_spec_parse("hide-system", &s) && s.flags == QUERY_HIDE_SYSTEM && !s.has_search);
    CHECK(filter_spec_parse("collapse-system,inlined", &s) && s.flags == (QUERY_COLLAPSE_SYSTEM | QUERY_INLINED));
    CHECK(filter_spec_parse("hide-system,search=burn,x", &s) && s.has_search && !strcmp(s.search, "burn,x"));
    CHECK(!filter_spec_parse("", &s));
    CHECK(!filter_spec_parse(NULL, &s));
    CHECK(!filter_spec_parse("bogus", &s));
    CHECK(!filter_spec_parse("hide-system,", &s));
    CHECK(!filter_spec_parse(",hide-system", &s));
    CHECK(!filter_spec_parse("hide-system,collapse-system", &s));
    CHECK(!filter_spec_parse("search=", &s));
    /* the parser keeps the text as given; callers trim (app_create) */
    CHECK(filter_spec_parse("search= 0x1110 ", &s) && !strcmp(s.search, " 0x1110 "));
    { uint32_t len; const char *t = filter_search_trim(s.search, &len); CHECK(len == 6 && !strncmp(t, "0x1110", 6)); }
    char big[FILTER_SEARCH_MAX + 16] = "search=";
    memset(big + 7, 'a', FILTER_SEARCH_MAX);
    big[7 + FILTER_SEARCH_MAX] = 0;
    CHECK(!filter_spec_parse(big, &s));
    big[7 + FILTER_SEARCH_MAX - 1] = 0; /* FILTER_SEARCH_MAX - 1 bytes: fits with the NUL */
    CHECK(filter_spec_parse(big, &s) && strlen(s.search) == FILTER_SEARCH_MAX - 1);
}

int test_filter(void)
{
    g_f = 0;
    ids();
    trim();
    system_mode();
    spec();
    return g_f;
}
