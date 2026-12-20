typedef unsigned word;
typedef unsigned long long quad;
typedef void (*Callback)(void*, word, void*);

word _tls_index;
__attribute__((section(".tls"))) word template_words[] = {0x11112222, 0x33334444};
void on_tls(void* image, word reason, void* reserved) {
    (void)image;
    (void)reason;
    (void)reserved;
}
Callback callbacks[] = {on_tls, 0};
const struct {
    word *begin, *end, *index;
    Callback* callbacks;
    word zero, options;
} _tls_used = {template_words, template_words + 2, &_tls_index, callbacks, 4, 0x00300000};

quad anchor = 0x1122334455667788ULL;
quad* pointer = &anchor;

unsigned ordinal_answer(unsigned x) { return x + 17; }
unsigned named_answer(unsigned x) {
    volatile unsigned local[8];
    local[0] = x;
    return local[0] * 9;
}
