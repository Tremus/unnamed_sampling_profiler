/* Windows symbol fixture, file A. Built by CMake as sym_fixture.exe with /Zi /O2 and never
 * run by the tests: they read its PDB through DbgHelp. A comment "L:tag" marks the line the test
 * expects the debug info to report for that tag; do not move one without moving the test's reading.
 * Keep each marked line a statement of its own so the compiler gives it a line-table row. */
#include <stdio.h>

volatile int fx_sink;

/* A known function with a known line. */
__declspec(noinline) int fx_known_add(int a, int b)
{
    fx_sink = a;                    /* L:fx_known_add */
    return a + b + fx_sink;
}

/* One static name in two files (the other is in sym_fixture_b.c). */
static __declspec(noinline) int fx_twin(int x)
{
    fx_sink = x;                    /* L:fx_twin_a */
    return x * 3 + fx_sink;
}

__declspec(noinline) int fx_call_twin_a(int x)
{
    return fx_twin(x) + 1;          /* L:fx_call_twin_a */
}

/* A forced-inline chain three deep: root -> in1 -> in2 -> in3. A marker on a call line is the line
 * the outer frame reports while the inner one runs. */
static __forceinline int fx_in3(int x)
{
    fx_sink += x;                   /* L:fx_in3 */
    return fx_sink ^ 5;
}

static __forceinline int fx_in2(int x)
{
    fx_sink = x + 2;
    return fx_in3(fx_sink) + 2;     /* L:fx_in2 */
}

static __forceinline int fx_in1(int x)
{
    fx_sink = x + 1;
    return fx_in2(fx_sink) + 1;     /* L:fx_in1 */
}

__declspec(noinline) int fx_chain_root(int x)
{
    fx_sink = x;
    x = fx_in1(x) + 7;              /* L:fx_chain_root */
    fx_sink = x;
    return x;
}

/* A function in a section of its own. */
__declspec(code_seg(".fxsec")) __declspec(noinline) int fx_section_func(int x)
{
    fx_sink = x * 11;               /* L:fx_section_func */
    return fx_sink + 4;
}

int fx_call_twin_b(int x);

int main(int argc, char **argv)
{
    int r = fx_known_add(argc, 2);
    (void)argv;
    r += fx_call_twin_a(r);
    r += fx_call_twin_b(r);
    r += fx_chain_root(r);
    r += fx_section_func(r);
    printf("%d\n", r);
    return 0;
}
