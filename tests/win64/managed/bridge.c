// The fifth and sixth arguments cross the Win64 stack ABI boundary.
// A relative call into an independently loaded native PE must still be
// translated by the selected x64 engine.
__declspec(noinline) static int combine(int a, int b, int c) {
    return a * 11 + b * 7 - c;
}
__declspec(dllexport) int weighted(int a, int b, int c, int d, int e, int f) {
    return combine(a,b,c) + combine(d,e,f);
}
