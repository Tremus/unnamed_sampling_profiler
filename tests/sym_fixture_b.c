/* Windows symbol fixture, file B: the second static fx_twin. See sym_fixture_a.c. */

extern volatile int fx_sink;

static __declspec(noinline) int fx_twin(int x)
{
    fx_sink = x + 100;              /* L:fx_twin_b */
    return x * 5 + fx_sink;
}

__declspec(noinline) int fx_call_twin_b(int x)
{
    return fx_twin(x) + 2;          /* L:fx_call_twin_b */
}
