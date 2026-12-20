__declspec(dllimport) unsigned ordinal_answer(unsigned);
__declspec(dllimport) unsigned named_answer(unsigned);

// Only the eager-loader test binds these slots. The linker still needs a
// helper symbol to emit its lazy thunks. A mistaken late call returns null.
void* __delayLoadHelper2(void* descriptor, void** slot) {
    (void)descriptor;
    (void)slot;
    return (void*)0;
}
unsigned entry(void) { return ordinal_answer(named_answer(3)); }
