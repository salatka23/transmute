// Freestanding AMD64 guest. The verifier supplies inputs only. Send back the
// actual offsets, lengths, copied buffers, reconstructed URLs and SYSTEMTIMEs.
#include "api.h"

typedef struct {
    u32 size;
    void *scheme;
    u32 scheme_len, id;
    void *host;
    u32 host_len;
    u16 port, padding;
    void *user;
    u32 user_len;
    void *password;
    u32 password_len;
    void *path;
    u32 path_len;
    void *extra;
    u32 extra_len;
} Components;
typedef struct { u16 year, month, weekday, day, hour, minute, second, ms; } SystemTime;
_Static_assert(sizeof(Components) == 104 && __builtin_offsetof(Components, port) == 36 &&
               __builtin_offsetof(Components, extra_len) == 96, "x64 URL_COMPONENTS");
_Static_assert(sizeof(SystemTime) == 16, "SYSTEMTIME");

IMPORT int InternetCrackUrlA(const char*, u32, u32, Components*);
IMPORT int InternetCrackUrlW(const u16*, u32, u32, Components*);
IMPORT int WinHttpCrackUrl(const u16*, u32, u32, Components*);
IMPORT int InternetCreateUrlA(const Components*, u32, char*, u32*);
IMPORT int InternetCreateUrlW(const Components*, u32, u16*, u32*);
IMPORT int WinHttpCreateUrl(const Components*, u32, u16*, u32*);
IMPORT int InternetCanonicalizeUrlA(const char*, char*, u32*, u32);
IMPORT int InternetCanonicalizeUrlW(const u16*, u16*, u32*, u32);
IMPORT int InternetTimeFromSystemTimeA(const SystemTime*, u32, char*, u32);
IMPORT int InternetTimeFromSystemTimeW(const SystemTime*, u32, u16*, u32);
IMPORT int WinHttpTimeFromSystemTime(const SystemTime*, u16*);
IMPORT int InternetTimeToSystemTimeA(const char*, SystemTime*, u32);
IMPORT int InternetTimeToSystemTimeW(const u16*, SystemTime*, u32);
IMPORT int WinHttpTimeToSystemTime(const u16*, SystemTime*);

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
#define FAILS(expr, code) do { SetLastError(0xabcd); CHECK(!(expr) && GetLastError() == (code)); } while (0)
#define ESCAPE 0x80000000u
#define DECODE 0x10000000u
#define REJECT_USERPWD 0x4000u
enum { ANSI, WIDE, HTTP, CANON_A, CANON_W, TIME_A, TIME_W, TIME_HTTP };
enum { COPY = 1, JOIN_EXTRA = 2, RECREATE = 4 };
typedef struct {
    u32 api, flags, count, options;
    u16 text[256];
} Vector;
_Static_assert(sizeof(Vector) == 528, "input record");

static handle output;
static u16 buffers[6][257], result[513];

static void fill(void* pointer, u32 count, u8 value) {
    volatile u8* p = pointer;
    for (u32 i = 0; i < count; ++i) p[i] = value;
}

static void reset(Components* c) {
    fill(c, sizeof(*c), 0);
    c->size = sizeof(*c);
    c->padding = 0xcafe;
}

static void send(const void* data, u32 count) {
    u32 written;
    if (!WriteFile(output, data, count, &written, 0) || written != count) ExitProcess(__LINE__);
}

static void number(u32 value) { send(&value, sizeof(value)); }

static int build(u32 api, const void* source, u32 flags, void* out, u32* size) {
    if (api == ANSI) return InternetCreateUrlA(source, flags, out, size);
    if (api == WIDE) return InternetCreateUrlW(source, flags, out, size);
    if (api == HTTP) return WinHttpCreateUrl(source, flags, out, size);
    if (api == CANON_A) return InternetCanonicalizeUrlA(source, out, size, flags);
    return InternetCanonicalizeUrlW(source, out, size, flags);
}

static u32 rebuild(u32 api, const void* source, u32 flags) {
    const u32 unit = api == ANSI || api == CANON_A ? 1 : 2;
    u32 required = 0;
    FAILS(build(api, source, flags, 0, &required), 122);
    // Only InternetCreateUrlW measures a failed request in bytes.
    const u32 capacity = api == WIDE ? required / 2 : required;
    CHECK(capacity && capacity <= 512);
    fill(result, sizeof(result), 0xa5);
    u32 size = capacity - 1;
    FAILS(build(api, source, flags, result, &size), 122);
    CHECK(size == required && result[0] == 0xa5a5);
    size = capacity;
    CHECK(build(api, source, flags, result, &size) && size == capacity - 1);
    const u8* bytes = (const u8*)result;
    CHECK(bytes[unit * capacity] == 0xa5 && !bytes[unit * size] && !bytes[unit * capacity - 1]);
    number(required);
    number(size);
    send(result, unit * capacity);
    return 0;
}

static u32 exercise_url(const Vector* v) {
    Components c;
    reset(&c);
    const u32 copy = v->options & COPY, split = !(v->options & JOIN_EXTRA);
    const u32 unit = v->api == ANSI ? 1 : 2;
    c.scheme_len = c.host_len = c.user_len = c.password_len = c.path_len = copy ? 256 : (u32)-1;
    if (split) c.extra_len = c.path_len;
    if (copy) {
        fill(buffers, sizeof(buffers), 0xa5);
        c.scheme = buffers[0];
        c.host = buffers[1];
        c.user = buffers[2];
        c.password = buffers[3];
        c.path = buffers[4];
        if (split) c.extra = buffers[5];
    }
    if (v->api == ANSI) CHECK(InternetCrackUrlA((const char*)v->text, v->count, v->flags, &c));
    else if (v->api == WIDE) CHECK(InternetCrackUrlW(v->text, v->count, v->flags, &c));
    else CHECK(WinHttpCrackUrl(v->text, v->count, v->flags, &c));
    CHECK(c.size == sizeof(c) && c.padding == 0xcafe);
    number(c.id);
    number(c.port);
    const void* addresses[] = {c.scheme, c.host, c.user, c.password, c.path, c.extra};
    const u32 lengths[] = {c.scheme_len, c.host_len, c.user_len, c.password_len, c.path_len, c.extra_len};
    if (!split) CHECK(!c.extra && !c.extra_len);
    for (u32 i = 0; i < 5 + split; ++i) {
        const u32 n = lengths[i];
        const u8* p = addresses[i];
        CHECK(n < 256);
        if (copy) {
            CHECK(addresses[i] == buffers[i] && !p[n * unit] && !p[(n + 1) * unit - 1]);
            CHECK(p[(n + 1) * unit] == 0xa5);
            number(n);
            send(p, (n + 1) * unit);
        } else {
            const u64 offset = (u64)p - (u64)v->text;
            CHECK(p ? (offset <= sizeof(v->text) - unit * n && !(offset % unit)) : !n);
            number(p ? (u32)offset : (u32)-1);
            number(n);
        }
    }
    if (v->options & RECREATE) return rebuild(v->api, &c, 0);
    return 0;
}

static u32 exercise_time(const Vector* v) {
    SystemTime t;
    fill(&t, sizeof(t), 0xa5);
    fill(result, sizeof(result), 0xa5);
    if (v->api == TIME_A) {
        CHECK(InternetTimeToSystemTimeA((const char*)v->text, &t, 0));
        CHECK(InternetTimeFromSystemTimeA(&t, 0, (char*)result, 30));
    } else if (v->api == TIME_W) {
        CHECK(InternetTimeToSystemTimeW(v->text, &t, 0));
        CHECK(InternetTimeFromSystemTimeW(&t, 0, result, 60));
    } else {
        CHECK(WinHttpTimeToSystemTime(v->text, &t));
        CHECK(WinHttpTimeFromSystemTime(&t, result));
    }
    const u32 bytes = v->api == TIME_A ? 30 : 60;
    CHECK(((u8*)result)[bytes] == 0xa5);
    send(&t, sizeof(t));
    send(result, bytes);
    return 0;
}

static u32 creation_examples(void) {
    Components c;
    reset(&c);
    // Explicit lengths exclude the garbage suffix even for nonterminated views.
    c.id = 3;
    c.scheme = "ftp!";
    c.scheme_len = 3;
    c.host = "mirror.test:ignored";
    c.host_len = 11;
    c.port = 21;
    c.user = "one";
    c.password = "two";
    c.path = "a b/☃";
    c.extra = "?q=c d";
    u32 error = rebuild(ANSI, &c, ESCAPE);
    if (error) return error;
    reset(&c);
    c.id = 4;
    c.host = L"例子.test";
    c.port = 443;
    c.path = L"/café/🧪/ok";
    c.extra = L"?k=1 2";
    error = rebuild(WIDE, &c, ESCAPE);
    if (error) return error;
    reset(&c);
    c.id = 2;
    c.host = L"2001:db8::a";
    c.port = 8443;
    c.path = L"/docs and notes";
    c.path_len = 9;
    c.extra = L"?a=b c";
    error = rebuild(HTTP, &c, ESCAPE);
    if (error) return error;
    reset(&c);
    c.host = "default.test";
    c.path = "/index";
    return rebuild(ANSI, &c, 0);
}

static u32 boundaries(void) {
    // The byte immediately following this counted URL is inaccessible.
    static const char exact[] = "http://t.test:81/path";
    u8* pages = VirtualAlloc(0, 8192, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    u32 old;
    CHECK(pages && VirtualProtect(pages + 4096, 4096, 1, &old));
    char* url = (char*)pages + 4096 - (sizeof(exact) - 1);
    for (u32 i = 0; i < sizeof(exact) - 1; ++i) url[i] = exact[i];
    Components c;
    reset(&c);
    c.host_len = c.path_len = 1;
    CHECK(InternetCrackUrlA(url, sizeof(exact) - 1, 0, &c));
    CHECK(c.id == 3 && c.port == 81 && !c.scheme && !c.scheme_len && c.host == url + 7);
    CHECK(c.host_len == 6 && c.path == url + 16 && c.path_len == 5);
    u32 size = sizeof(exact);
    CHECK(InternetCreateUrlA(&c, 0, (char*)result, &size) && size == sizeof(exact) - 1);
    for (u32 i = 0; i < sizeof(exact); ++i) CHECK(((char*)result)[i] == exact[i]);
    FAILS(InternetCrackUrlA(url, 0, 0, &c), 998);
    CHECK(VirtualFree(pages, 0, MEM_RELEASE));
    return 0;
}

static u32 invalid_inputs(void) {
    handle inet = GetModuleHandleW(L"WININET.dll");
    handle http = GetModuleHandleW(L"winhttp.dll");
    CHECK(inet && http && inet != http);
    CHECK(GetProcAddress(inet, "InternetCreateUrlW") && GetProcAddress(http, "WinHttpCrackUrl"));
    FAILS(GetProcAddress(inet, "WinHttpCrackUrl"), 127);
    FAILS(GetProcAddress(http, "InternetCreateUrlW"), 127);
    // Session functions resolve only in their own library.
    CHECK(GetProcAddress(http, "WinHttpOpenRequest") && GetProcAddress(inet, "InternetOpenUrlA"));
    FAILS(GetProcAddress(inet, "WinHttpOpenRequest"), 127);
    FAILS(GetProcAddress(http, "InternetOpenUrlA"), 127);

    Components c;
    reset(&c);
    c.size = 103;
    FAILS(InternetCrackUrlA("http://x/", 0, 0, &c), 87);
    FAILS(WinHttpCreateUrl(&c, 0, 0, 0), 87);
    reset(&c);
    FAILS(WinHttpCrackUrl(0, 1, 0, &c), 87);
    FAILS(InternetCrackUrlW(L"https://x/", 0, 0, 0), 87);
    FAILS(InternetCrackUrlA("http://x/", (u32)-1, 0, &c), 87);
    FAILS(WinHttpCrackUrl((const u16*)1, 0, 0, &c), 998);
    FAILS(InternetCrackUrlA("not a url", 0, 0, &c), 12005);
    FAILS(WinHttpCrackUrl(L"ftp://example.test/a", 0, 0, &c), 12006);
    FAILS(WinHttpCrackUrl(L"http://user:pw@host/", 0, REJECT_USERPWD, &c), 12005);
    FAILS(WinHttpCrackUrl(L"https://host:65536/", 0, 0, &c), 12005);
    FAILS(InternetCrackUrlW(L"http://[::1:80/", 0, 0, &c), 12005);
    FAILS(InternetCrackUrlA("http://x:8x/", 0, 0, &c), 12005);
    FAILS(InternetCrackUrlA("http://x:/", 0, 0, &c), 12005);
    FAILS(WinHttpCrackUrl(L"https:///empty", 0, 0, &c), 12005);
    FAILS(InternetCrackUrlA("http://x/", 0, 1, &c), 87);
    c.path_len = 1;
    FAILS(WinHttpCrackUrl(L"http://host/a%20b", 0, DECODE, &c), 87);
    FAILS(InternetCrackUrlW(L"http://host/a b", 0, ESCAPE, &c), 87);

    // Check an exact-fit copy and retry, including the terminator and guard.
    reset(&c);
    c.host = buffers[0];
    c.host_len = 4;
    c.path = buffers[1];
    c.path_len = 2;
    fill(buffers, sizeof(buffers), 0xa5);
    FAILS(WinHttpCrackUrl(L"http://host/a", 0, 0, &c), 122);
    CHECK(c.host_len == 5 && c.path_len == 3 && buffers[0][0] == 0xa5a5 && buffers[1][0] == 0xa5a5);
    CHECK(WinHttpCrackUrl(L"http://host/a", 0, 0, &c) && c.host_len == 4 && c.path_len == 2);
    CHECK(!buffers[0][4] && buffers[0][5] == 0xa5a5 && !buffers[1][2] && buffers[1][3] == 0xa5a5);
    c.host_len = 5;
    c.path = (void*)1;
    c.path_len = 4;
    FAILS(InternetCrackUrlW(L"http://next/b", 0, 0, &c), 998);
    CHECK(buffers[0][0] == 'h');
    reset(&c);
    c.id = 1;
    c.host = L"host";
    c.user = L"alice";
    u32 size = 32;
    FAILS(WinHttpCreateUrl(&c, REJECT_USERPWD, result, &size), 12005);
    c.user = 0;
    c.password = L"leak";
    FAILS(WinHttpCreateUrl(&c, 0, result, &size), 87);
    c.password = 0;
    c.host_len = (u32)-1;
    FAILS(InternetCreateUrlW(&c, 0, result, &size), 87);
    c.host_len = 0;
    FAILS(WinHttpCreateUrl(&c, 0, result, 0), 87);
    FAILS(WinHttpCreateUrl(&c, 0, (u16*)1, &size), 998);
    FAILS(InternetCanonicalizeUrlA(0, 0, &size, 0), 87);
    FAILS(InternetCanonicalizeUrlW(L"http://test/", result, &size, 8), 87);

    SystemTime t;
    FAILS(InternetTimeToSystemTimeA("Sun, 31 Feb 2020 10:00:00 GMT", &t, 0), 87);
    FAILS(InternetTimeToSystemTimeW(L"bad", &t, 0), 87);
    FAILS(WinHttpTimeToSystemTime(L"Sun, 06 Nov 1994 24:49:37 GMT", &t), 87);
    FAILS(InternetTimeToSystemTimeA("Sun, 06 Nov 1994 08:49:37 GMT", &t, 1), 87);
    CHECK(WinHttpTimeToSystemTime(L"Sun, 06 Nov 1994 08:49:37 GMT", &t));
    FAILS(InternetTimeFromSystemTimeW(&t, 0, result, 59), 122);
    FAILS(InternetTimeFromSystemTimeA(&t, 0, (char*)result, 29), 122);
    FAILS(InternetTimeFromSystemTimeW(&t, 1, result, 60), 87);
    t.month = 13;
    FAILS(WinHttpTimeFromSystemTime(&t, result), 87);
    return 0;
}

u32 entry(void) {
    output = GetStdHandle((u32)-11);
    u32 error = invalid_inputs();
    if (error) return error;
    error = boundaries();
    if (error) return error;
    error = creation_examples();
    if (error) return error;
    handle file = CreateFileW(L"C:\\urls.bin", 0x80000000, 1, 0, 3, 0, 0);
    CHECK(file != (handle)-1);
    static Vector v;
    for (;;) {
        u32 n;
        CHECK(ReadFile(file, &v, sizeof(v), &n, 0));
        if (!n) break;
        CHECK(n == sizeof(v) && v.api <= TIME_HTTP);
        if (v.api < CANON_A) error = exercise_url(&v);
        else if (v.api <= CANON_W) error = rebuild(v.api, v.text, v.flags);
        else error = exercise_time(&v);
        if (error) return error;
    }
    CHECK(CloseHandle(file));
    return 0;
}
