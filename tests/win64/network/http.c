// Owned Win64 PE for WinINet and WinHTTP against the loopback server in
// http_server.py. Prints one line per check. No SDK or CRT.
#include "api.h"

typedef void* Net;
typedef struct {
    u32 size, padding;
    void* next;
    const u16* header;
    u32 header_length, header_total;
    void* buffer;
    u32 buffer_length, buffer_total, offset_low, offset_high;
} InternetBuffers;
_Static_assert(sizeof(InternetBuffers) == 56 && __builtin_offsetof(InternetBuffers,buffer) == 32, "Win64 ABI");

IMPORT Net InternetOpenW(const u16*,u32,const u16*,const u16*,u32);
IMPORT Net InternetConnectW(Net,const u16*,u16,const u16*,const u16*,u32,u32,u64);
IMPORT Net HttpOpenRequestW(Net,const u16*,const u16*,const u16*,const u16*,const u16**,u32,u64);
IMPORT int HttpAddRequestHeadersW(Net,const u16*,u32,u32);
IMPORT int HttpSendRequestW(Net,const u16*,u32,const void*,u32);
IMPORT int HttpSendRequestExW(Net,InternetBuffers*,void*,u32,u64);
IMPORT int HttpEndRequestW(Net,void*,u32,u64);
IMPORT int InternetWriteFile(Net,const void*,u32,u32*);
IMPORT int HttpQueryInfoW(Net,u32,void*,u32*,u32*);
IMPORT int InternetReadFile(Net,void*,u32,u32*);
IMPORT int InternetQueryDataAvailable(Net,u32*,u32,u64);
IMPORT Net InternetOpenUrlW(Net,const u16*,const u16*,u32,u32,u64);
IMPORT int InternetSetOptionW(Net,u32,const void*,u32);
IMPORT int InternetCloseHandle(Net);
IMPORT void* InternetSetStatusCallbackW(Net,void*);
IMPORT void* WinHttpSetStatusCallback(Net,void*,u32,u64);
IMPORT void* CreateEventW(void*,int,int,const u16*);
IMPORT int SetEvent(void*);
IMPORT u32 WaitForSingleObject(void*,u32);
IMPORT int CloseHandle(void*);
IMPORT int InternetSetCookieW(const u16*,const u16*,const u16*);
IMPORT int InternetGetCookieW(const u16*,const u16*,u16*,u32*);
IMPORT Net WinHttpOpen(const u16*,u32,const u16*,const u16*,u32);
IMPORT Net WinHttpConnect(Net,const u16*,u16,u32);
IMPORT Net WinHttpOpenRequest(Net,const u16*,const u16*,const u16*,const u16*,const u16**,u32);
IMPORT int WinHttpAddRequestHeaders(Net,const u16*,u32,u32);
IMPORT int WinHttpSendRequest(Net,const u16*,u32,const void*,u32,u32,u64);
IMPORT int WinHttpWriteData(Net,const void*,u32,u32*);
IMPORT int WinHttpReceiveResponse(Net,void*);
IMPORT int WinHttpQueryHeaders(Net,u32,const u16*,void*,u32*,u32*);
IMPORT int WinHttpQueryDataAvailable(Net,u32*);
IMPORT int WinHttpReadData(Net,void*,u32,u32*);
IMPORT int WinHttpSetOption(Net,u32,const void*,u32);
IMPORT int WinHttpSetTimeouts(Net,int,int,int,int);
IMPORT int WinHttpCloseHandle(Net);
typedef void (*Status)(Net,u64,u32,void*,u32);
#define SetStatus(net,callback,mask) ((Status)WinHttpSetStatusCallback(net,(void*)(callback),mask,0))

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define TRY(x) do { u32 code_ = (x); if (code_) return code_; } while (0)
#define SAY(s) CHECK(print_text(s, sizeof(s) - 1))
#define SECURE 0x00800000u
#define NUMBER 0x20000000u

static u8 body[400000];
static u16 wide[4096];
static u16 port;

static int same(const u8* a, const char* b, u32 n) { for (u32 i = 0; i < n; ++i) if (a[i] != (u8)b[i]) return 0; return 1; }
static int wequal(const u16* a, const char* b) {
    while (*a && *a == (u8)*b) ++a, ++b;
    return *a == (u8)*b;
}
static u32 checksum(const u8* p, u32 n) { u32 h = 2166136261u; for (u32 i = 0; i < n; ++i) h = (h ^ p[i]) * 16777619u; return h; }

// "http://127.0.0.1:PORT/path" or https with a host name.
static const u16* url(const char* scheme, const char* host, u16 p, const char* path) {
    static u16 text[256];
    u32 n = 0;
    for (const char* s = scheme; *s; ++s) text[n++] = (u8)*s;
    for (const char* s = "://"; *s; ++s) text[n++] = (u8)*s;
    for (const char* s = host; *s; ++s) text[n++] = (u8)*s;
    text[n++] = ':';
    char digits[6]; int d = 0;
    do { digits[d++] = (char)('0' + p % 10); p /= 10; } while (p);
    while (d) text[n++] = (u8)digits[--d];
    for (const char* s = path; *s; ++s) text[n++] = (u8)*s;
    text[n] = 0;
    return text;
}

static u32 inet_read(Net r, u32* total) {
    *total = 0;
    for (;;) {
        u32 n = 0;
        CHECK(InternetReadFile(r, body + *total, 7000, &n));
        if (!n) return 0;
        *total += n;
        CHECK(*total + 7000 <= sizeof body);
    }
}

static u32 http_read(Net r, u32* total) {
    *total = 0;
    for (;;) {
        u32 available = 0, n = 0;
        CHECK(WinHttpQueryDataAvailable(r, &available));
        if (!available) return 0;
        if (available > 5000) available = 5000;
        CHECK(WinHttpReadData(r, body + *total, available, &n) && n == available);
        *total += n;
        CHECK(*total + 5000 <= sizeof body);
    }
}

static u32 status(Net r) {
    u32 code = 0, size = 4;
    if (!HttpQueryInfoW(r, 19 | NUMBER, &code, &size, 0) || size != 4) return 0;
    return code;
}

static u32 wininet(void) {
    Net session = InternetOpenW(W("transmute-fixture"), 1, 0, 0, 0);
    Net connection = InternetConnectW(session, W("127.0.0.1"), port, 0, 0, 3, 0, 0);
    CHECK(session && connection);
    Net r = HttpOpenRequestW(connection, W("GET"), W("/hello"), 0, 0, 0, 0, 0);
    CHECK(r && HttpSendRequestW(r, 0, 0, 0, 0) && status(r) == 200);
    u32 size = sizeof wide, index = 0, total;
    CHECK(HttpQueryInfoW(r, 1, wide, &size, 0) && wequal(wide, "text/plain") && size == 20);
    // Repeated headers by index, then ERROR_HTTP_HEADER_NOT_FOUND.
    const char* expected[] = {"one", "two"};
    for (u32 i = 0; i < 2; ++i) {
        u16* name = wide;
        const char* x = "X-Test";
        while (*x) *name++ = (u8)*x++;
        *name = 0;
        size = sizeof wide;
        CHECK(HttpQueryInfoW(r, 65535, wide, &size, &index) && wequal(wide, expected[i]) && index == i + 1);
    }
    size = sizeof wide;
    wide[0] = 'X'; wide[1] = '-'; wide[2] = 'T'; wide[3] = 'e'; wide[4] = 's'; wide[5] = 't'; wide[6] = 0;
    CHECK(!HttpQueryInfoW(r, 65535, wide, &size, &index) && GetLastError() == 12150);
    u16 time[8];
    size = sizeof time;
    CHECK(HttpQueryInfoW(r, 11 | 0x40000000, time, &size, 0) && time[0] == 1994 && time[1] == 11 &&
          time[3] == 15 && time[4] == 8 && time[2] == 2);
    size = 2;
    CHECK(!HttpQueryInfoW(r, 1, wide, &size, 0) && GetLastError() == 122 && size == 22);
    TRY(inet_read(r, &total));
    CHECK(total == 16 && same(body, "hello from host\n", 16));
    CHECK(InternetCloseHandle(r));
    SAY("wininet get 200 16\n");

    const char* paths[] = {"/chunked", "/close", "/redirect", "/missing"};
    const u32 codes[] = {200, 200, 200, 404}, sizes[] = {5011, 11, 16, 13};
    for (u32 i = 0; i < 4; ++i) {
        u16 path[32];
        u32 n = 0;
        for (const char* p = paths[i]; *p; ++p) path[n++] = (u8)*p;
        path[n] = 0;
        r = HttpOpenRequestW(connection, W("GET"), path, 0, 0, 0, 0, 0);
        CHECK(r && HttpSendRequestW(r, 0, 0, 0, 0) && status(r) == codes[i]);
        TRY(inet_read(r, &total));
        CHECK(total == sizes[i] && InternetCloseHandle(r));
    }
    CHECK(same(body, "no such thing", 13));
    SAY("wininet chunked close redirect missing\n");

    // Streamed upload with HttpSendRequestEx and InternetWriteFile.
    r = HttpOpenRequestW(connection, W("POST"), W("/echo"), 0, 0, 0, 0, 0);
    InternetBuffers in = {sizeof in, 0, 0, 0, 0, 0, 0, 0, 3000, 0, 0};
    CHECK(r && HttpSendRequestExW(r, &in, 0, 0, 0));
    for (u32 i = 0; i < 3; ++i) {
        static u8 part[1000];
        for (u32 j = 0; j < sizeof part; ++j) part[j] = (u8)('a' + (i + j) % 26);
        u32 written = 0;
        CHECK(InternetWriteFile(r, part, sizeof part, &written) && written == sizeof part);
    }
    CHECK(HttpEndRequestW(r, 0, 0, 0) && status(r) == 200);
    u32 available = 0;
    CHECK(InternetQueryDataAvailable(r, &available, 0, 0) && available > 0);
    TRY(inet_read(r, &total));
    CHECK(total == 3000 && body[0] == 'a' && body[1000] == 'b' && body[2999] == (u8)('a' + (2 + 999) % 26));
    CHECK(InternetCloseHandle(r));
    SAY("wininet post 3000\n");

    // InternetOpenUrl follows an absolute redirect and keeps added headers.
    r = InternetOpenUrlW(session, url("http", "localhost", port, "/redirect-abs"), W("X-Extra: 1\r\n"), (u32)-1, 0, 0);
    CHECK(r && status(r) == 200);
    TRY(inet_read(r, &total));
    CHECK(total > 20 && same(body, "Host: localhost:", 16));
    int extra = 0;
    for (u32 i = 0; i + 10 <= total; ++i) if (same(body + i, "X-Extra: 1", 10)) extra = 1;
    CHECK(extra && InternetCloseHandle(r));
    CHECK(!InternetOpenUrlW(session, url("http", "127.0.0.1", 1, "/"), 0, 0, 0, 0) && GetLastError() == 12029);
    CHECK(!InternetOpenUrlW(session, W("gopher://127.0.0.1/"), 0, 0, 0, 0) && GetLastError() == 12006);
    CHECK(InternetCloseHandle(connection) && InternetCloseHandle(session));
    SAY("wininet openurl\n");
    return 0;
}

// Records each step a status callback hears of, and checks what it carries.
static u32 steps[32], step_count, step_bad, step_bytes;
static Net step_handle;
static void on_step(Net h, u64 context, u32 what, void* info, u32 length) {
    if (step_count < 32) steps[step_count] = what;
    ++step_count;
    const u16* text = info;
    switch (what) {
    case 0x1: case 0x2: case 0x4: case 0x8: // the server's name or address
        for (u32 i = 0; i < 9; ++i) if (text[i] != (u8)"127.0.0.1"[i]) ++step_bad;
        if (text[9] || length != 9) ++step_bad;
        break;
    case 0x20: case 0x80: step_bytes = *(u32*)info; if (length != 4 || !step_bytes) ++step_bad; break;
    case 0x400: case 0x800: if (*(Net*)info != h) ++step_bad; break;
    case 0x4000: if (text[0] != 'h' || text[length] || length < 20) ++step_bad; break;
    default: if (info) ++step_bad;
    }
    if (what < 0x400 && (h != step_handle || context != 77)) ++step_bad;
}
static u32 noted(const u32* expected, u32 count) {
    const u32 same_steps = step_count == count && !step_bad;
    for (u32 i = 0; same_steps && i < count; ++i) if (steps[i] != expected[i]) return 0;
    step_count = 0;
    return same_steps;
}
#define HEARD(...) do { static const u32 list[] = {__VA_ARGS__}; CHECK(noted(list, sizeof list / 4)); } while (0)

static u32 callbacks(void) {
    Net session = WinHttpOpen(W("transmute-fixture"), 1, 0, 0, 0);
    CHECK(!SetStatus(session, on_step, 0xffffffff));
    CHECK(SetStatus(session, on_step, 0xffffffff) == on_step);
    CHECK(SetStatus(0, on_step, 0xffffffff) == (Status)-1 && GetLastError() == 6);
    Net connection = WinHttpConnect(session, W("127.0.0.1"), port, 0);
    Net r = step_handle = WinHttpOpenRequest(connection, W("GET"), W("/hello"), 0, 0, 0, 0);
    HEARD(0x400, 0x400); // derived handles inherit the callback
    CHECK(r && WinHttpSendRequest(r, 0, 0, 0, 0, 0, 77));
    HEARD(0x1, 0x2, 0x4, 0x8, 0x10, 0x20);
    CHECK(WinHttpReceiveResponse(r, 0));
    HEARD(0x40, 0x80);
    u32 total;
    TRY(http_read(r, &total));
    CHECK(total == 16 && WinHttpCloseHandle(r));
    HEARD(0x800); // the connection stays, so nothing is said of it (winhttp/tests/notification.c:177)
    // Only the steps that were asked for, and a redirect on the way.
    r = step_handle = WinHttpOpenRequest(connection, W("GET"), W("/redirect"), 0, 0, 0, 0);
    HEARD(0x400);
    CHECK(r && SetStatus(r, on_step, 0x4000 | 0x30) == on_step);
    CHECK(WinHttpSendRequest(r, 0, 0, 0, 0, 0, 77) && WinHttpReceiveResponse(r, 0));
    HEARD(0x10, 0x20, 0x4000, 0x10, 0x20);
    CHECK(SetStatus(r, 0, 0xffffffff) == on_step && WinHttpCloseHandle(r));
    CHECK(!step_count && WinHttpCloseHandle(connection) && WinHttpCloseHandle(session));
    HEARD(0x800, 0x800);
    SAY("winhttp status callback\n");
    return 0;
}

static u32 winhttp(void) {
    Net session = WinHttpOpen(W("transmute-fixture"), 1, 0, 0, 0);
    CHECK(session && WinHttpSetTimeouts(session, 0, 5000, 5000, 5000));
    Net connection = WinHttpConnect(session, W("127.0.0.1"), port, 0);
    Net r = WinHttpOpenRequest(connection, W("PUT"), W("/echo"), 0, 0, 0, 0);
    CHECK(connection && r && WinHttpAddRequestHeaders(r, W("X-Kind: stream\r\n"), (u32)-1, 0x20000000));
    CHECK(WinHttpSendRequest(r, 0, 0, "head", 4, 4 + 3 * 5000, 0));
    static u8 part[5000];
    for (u32 i = 0; i < sizeof part; ++i) part[i] = (u8)(i * 13);
    for (u32 i = 0; i < 3; ++i) {
        u32 written = 0;
        CHECK(WinHttpWriteData(r, part, sizeof part, &written) && written == sizeof part);
    }
    CHECK(WinHttpReceiveResponse(r, 0));
    u32 size = 0;
    CHECK(!WinHttpQueryHeaders(r, 22, 0, 0, &size, 0) && GetLastError() == 122 && size > 40);
    CHECK(size <= sizeof wide && WinHttpQueryHeaders(r, 22, 0, wide, &size, 0));
    for (u32 i = 0; i < 17; ++i) CHECK(wide[i] == (u8)"HTTP/1.1 200 OK\r\n"[i]);
    u32 code = 0, index = 0;
    size = 4;
    CHECK(WinHttpQueryHeaders(r, 0xffff | NUMBER, W("X-Seen-Length"), &code, &size, &index) && code == 15004 && index == 1);
    u32 total;
    TRY(http_read(r, &total));
    CHECK(total == 15004 && same(body, "head", 4) && body[4 + 5000 + 7] == (u8)(7 * 13));
    CHECK(WinHttpCloseHandle(r));
    SAY("winhttp put 15004\n");

    r = WinHttpOpenRequest(connection, W("GET"), W("/big/300000"), 0, 0, 0, 0);
    CHECK(r && WinHttpSendRequest(r, 0, 0, 0, 0, 0, 0) && WinHttpReceiveResponse(r, 0));
    TRY(http_read(r, &total));
    for (u32 i = 0; i < total; ++i) CHECK(body[i] == (u8)(i * 7 + 3));
    CHECK(total == 300000 && WinHttpCloseHandle(r));
    r = WinHttpOpenRequest(connection, W("POST"), W("/see-other"), 0, 0, 0, 0);
    CHECK(r && WinHttpSendRequest(r, W("Content-Type: text/plain\r\n"), (u32)-1, "abc", 3, 3, 0) &&
          WinHttpReceiveResponse(r, 0));
    TRY(http_read(r, &total));
    // 303 turns the POST into a GET that drops the body headers.
    int typed = 0;
    for (u32 i = 0; i + 12 <= total; ++i) if (same(body + i, "Content-Type", 12)) typed = 1;
    CHECK(total > 0 && !typed && WinHttpCloseHandle(r));
    // Redirects can be turned off per request.
    r = WinHttpOpenRequest(connection, W("GET"), W("/redirect"), 0, 0, 0, 0);
    u32 disable = 2;
    CHECK(r && WinHttpSetOption(r, 63, &disable, 4) && WinHttpSendRequest(r, 0, 0, 0, 0, 0, 0) &&
          WinHttpReceiveResponse(r, 0));
    size = 4;
    CHECK(WinHttpQueryHeaders(r, 19 | NUMBER, 0, &code, &size, 0) && code == 302 && WinHttpCloseHandle(r));
    CHECK(WinHttpCloseHandle(connection));
    connection = WinHttpConnect(session, W("127.0.0.1"), 1, 0);
    r = WinHttpOpenRequest(connection, W("GET"), W("/"), 0, 0, 0, 0);
    CHECK(r && !WinHttpSendRequest(r, 0, 0, 0, 0, 0, 0) && GetLastError() == 12029);
    CHECK(WinHttpCloseHandle(r) && WinHttpCloseHandle(connection) && WinHttpCloseHandle(session));
    SAY("winhttp big see-other no-redirect refused\n");
    return callbacks();
}

// The line of the reply that names the cookies the server saw.
static int cookies(u32 total, const char* expected) {
    u32 length = 0;
    while (expected[length]) ++length;
    for (u32 i = 0; i + 8 <= total; ++i)
        if (same(body + i, "Cookie: ", 8))
            return i + 8 + length < total && same(body + i + 8, expected, length) && body[i + 8 + length] == '\n';
    return !length;
}

// Cookies come back to the paths that set them. WinINet keeps one jar for the
// process, WinHTTP one for each session.
static u32 jars(void) {
    Net session = InternetOpenW(W("transmute-fixture"), 1, 0, 0, 0);
    u32 total;
    Net r = InternetOpenUrlW(session, url("http", "127.0.0.1", port, "/cookies"), 0, 0, 0, 0);
    CHECK(r && status(r) == 200);
    TRY(inet_read(r, &total));
    CHECK(cookies(total, "first=1; second=two") && InternetCloseHandle(r));
    CHECK(InternetSetCookieW(url("http", "127.0.0.1", port, "/headers"), W("mine"), W("3; path=/")));
    u32 size = sizeof wide;
    CHECK(InternetGetCookieW(url("http", "127.0.0.1", port, "/other"), 0, wide, &size));
    // A program does not see the cookies marked HttpOnly, only the server does.
    CHECK(InternetGetCookieW(url("http", "127.0.0.1", port, "/headers"), 0, wide, &size) &&
          wequal(wide, "first=1; mine=3"));
    CHECK(InternetCloseHandle(session));
    session = InternetOpenW(W("transmute-fixture"), 1, 0, 0, 0);
    r = InternetOpenUrlW(session, url("http", "127.0.0.1", port, "/headers"), 0, 0, 0x00080000, 0); // NO_COOKIES
    CHECK(r);
    TRY(inet_read(r, &total));
    CHECK(cookies(total, "") && InternetCloseHandle(r) && InternetCloseHandle(session));
    SAY("wininet cookies\n");

    for (u32 i = 0; i < 2; ++i) {
        session = WinHttpOpen(W("transmute-fixture"), 1, 0, 0, 0);
        Net connection = WinHttpConnect(session, W("127.0.0.1"), port, 0);
        static const char* const paths[] = {"/headers", "/cookies", "/headers"};
        static const char* const seen[] = {"", "second=two; first=1", "second=two; first=1"};
        for (u32 j = 0; j < 3; ++j) {
            u16 path[16];
            u32 n = 0;
            for (const char* p = paths[j]; *p; ++p) path[n++] = (u8)*p;
            path[n] = 0;
            r = WinHttpOpenRequest(connection, W("GET"), path, 0, 0, 0, 0);
            u32 disable = 1;
            CHECK(r && (!i || WinHttpSetOption(r, 63, &disable, 4)));
            CHECK(WinHttpSendRequest(r, 0, 0, 0, 0, 0, 0) && WinHttpReceiveResponse(r, 0));
            TRY(http_read(r, &total));
            CHECK(cookies(total, i ? "" : seen[j]) && WinHttpCloseHandle(r));
        }
        CHECK(WinHttpCloseHandle(connection) && WinHttpCloseHandle(session));
    }
    SAY("winhttp cookies\n");
    return 0;
}

// What the callbacks have heard, in order.
static struct Told { u32 count, status[64], error, thread; u64 result; void* event; } told;
static u32 total_read;
IMPORT u32 GetCurrentThreadId(void);

// Drives a request from its own callback, as asynchronous programs do.
static void on_http(Net r, u64 context, u32 what, void* info, u32 size) {
    struct Told* t = (struct Told*)context;
    if (t->count < 64) t->status[t->count++] = what;
    switch (what) {
    case 0x400000: WinHttpReceiveResponse(r, 0); break;
    case 0x20000: WinHttpQueryDataAvailable(r, 0); break;
    case 0x40000: {
        u32 n = *(u32*)info;
        if (!n || size != 4) { SetEvent(t->event); break; }
        if (n > 3000) n = 3000;
        WinHttpReadData(r, body + total_read, n, 0);
        break;
    }
    case 0x80000:
        if (info == body + total_read) total_read += size;
        WinHttpQueryDataAvailable(r, 0);
        break;
    case 0x200000: t->result = *(u64*)info; t->error = *(u32*)((u8*)info + 8); SetEvent(t->event); break;
    case 0x800: if (*(Net*)info == r) t->thread = GetCurrentThreadId(); SetEvent(t->event); break;
    }
}
static void on_inet(Net r, u64 context, u32 what, void* info, u32 size) {
    struct Told* t = (struct Told*)context;
    (void)r;
    if (t->count < 64) t->status[t->count++] = what;
    if (what == 100 && size == 16) { t->result = *(u64*)info; t->error = *(u32*)((u8*)info + 8); SetEvent(t->event); }
}
static int heard(const u32* expected, u32 n) {
    if (told.count < n) return 0;
    for (u32 i = 0; i < n; ++i) if (told.status[i] != expected[i]) return 0;
    return 1;
}
static u32 asynchronous(void) {
    static const u32 begun[] = {0x400, 0x400, 1, 2, 4, 8, 0x10, 0x20, 0x400000, 0x40, 0x80, 0x20000, 0x40000, 0x80000};
    told.event = CreateEventW(0, 0, 0, 0);
    Net session = WinHttpOpen(W("transmute-fixture"), 1, 0, 0, 0x10000000);
    u64 context = (u64)&told;
    CHECK(session && !WinHttpSetStatusCallback(session, on_http, 0xffffffff, 0));
    CHECK(WinHttpSetOption(session, 45, &context, 8));
    Net connection = WinHttpConnect(session, W("127.0.0.1"), port, 0);
    Net r = WinHttpOpenRequest(connection, W("GET"), W("/big/20000"), 0, 0, 0, 0);
    CHECK(r && WinHttpSendRequest(r, W("X-Own: 1\r\n"), (u32)-1, 0, 0, 0, 0));
    CHECK(WaitForSingleObject(told.event, 20000) == 0 && heard(begun, 14) && !told.error);
    CHECK(total_read == 20000);
    for (u32 i = 0; i < 20000; ++i) CHECK(body[i] == (u8)(i * 7 + 3));
    CHECK(WinHttpCloseHandle(r) && WaitForSingleObject(told.event, 20000) == 0 && told.status[told.count - 1] == 0x800);
    CHECK(told.thread && told.thread != GetCurrentThreadId());
    CHECK(WinHttpCloseHandle(connection) && told.thread == GetCurrentThreadId() && WaitForSingleObject(told.event, 0) == 0);
    // A server that is not there: the call succeeds, its request fails.
    told.count = 0;
    connection = WinHttpConnect(session, W("127.0.0.1"), 1, 0);
    r = WinHttpOpenRequest(connection, W("GET"), W("/"), 0, 0, 0, 0);
    CHECK(WinHttpSendRequest(r, 0, 0, 0, 0, 0, 0) && WaitForSingleObject(told.event, 20000) == 0);
    CHECK(told.result == 5 && told.error == 12029);
    // Without the notices of a callback the calls still end.
    CHECK(WinHttpSetStatusCallback(r, 0, 0, 0) == (void*)on_http && WinHttpCloseHandle(r));
    CHECK(WinHttpCloseHandle(connection) && WinHttpCloseHandle(session));
    CHECK(WinHttpSetStatusCallback(session, on_http, 0, 0) == (void*)-1 && GetLastError() == 6);
    SAY("winhttp asynchronous\n");

    static const u32 opened[] = {60, 10, 11, 20, 21, 30, 31, 40, 41, 100};
    while (WaitForSingleObject(told.event, 0) == 0) {}
    told.count = 0;
    session = InternetOpenW(W("transmute-fixture"), 1, 0, 0, 0x10000000);
    CHECK(session && !InternetSetStatusCallbackW(session, on_inet));
    CHECK(!InternetOpenUrlW(session, url("http", "127.0.0.1", port, "/chunked"), 0, 0, 0, context) && GetLastError() == 997);
    CHECK(WaitForSingleObject(told.event, 20000) == 0 && heard(opened, 10) && told.result && !told.error);
    r = (Net)told.result;
    CHECK(status(r) == 200);
    u32 total = 0;
    for (;;) {
        static u32 n; // written when the read ends
        n = 0;
        if (!InternetReadFile(r, body + total, 1000, &n)) {
            CHECK(GetLastError() == 997 && WaitForSingleObject(told.event, 20000) == 0 && told.result && !told.error);
        }
        if (!n) break;
        total += n;
    }
    CHECK(total == 5011 && InternetCloseHandle(r));
    // Without a context every call is synchronous.
    r = InternetOpenUrlW(session, url("http", "127.0.0.1", port, "/hello"), 0, 0, 0, 0);
    CHECK(r && status(r) == 200 && InternetCloseHandle(r) && InternetCloseHandle(session) && CloseHandle(told.event));
    SAY("wininet asynchronous\n");
    return 0;
}

// A self-signed loopback certificate: rejected by default, accepted when
// the caller ignores the unknown authority.
static u32 https(void) {
    Net session = InternetOpenW(W("transmute-fixture"), 1, 0, 0, 0);
    CHECK(!InternetOpenUrlW(session, url("https", "localhost", port, "/hello"), 0, 0, 0, 0) &&
          GetLastError() == 12045);
    Net connection = InternetConnectW(session, W("localhost"), port, 0, 0, 3, 0, 0);
    Net r = HttpOpenRequestW(connection, W("GET"), W("/chunked"), 0, 0, 0, SECURE, 0);
    u32 flags = 0x100 | 0x1000 | 0x2000, total;
    CHECK(r && InternetSetOptionW(r, 31, &flags, 4) && HttpSendRequestW(r, 0, 0, 0, 0) && status(r) == 200);
    TRY(inet_read(r, &total));
    CHECK(total == 5011 && checksum(body, 6) == checksum((const u8*)"alpha-", 6));
    CHECK(InternetCloseHandle(r) && InternetCloseHandle(connection) && InternetCloseHandle(session));
    SAY("wininet https 12045 5011\n");

    session = WinHttpOpen(W("transmute-fixture"), 1, 0, 0, 0);
    connection = WinHttpConnect(session, W("localhost"), port, 0);
    r = WinHttpOpenRequest(connection, W("GET"), W("/hello"), 0, 0, 0, SECURE);
    CHECK(r && !WinHttpSendRequest(r, 0, 0, 0, 0, 0, 0) && GetLastError() == 12175 && WinHttpCloseHandle(r));
    r = WinHttpOpenRequest(connection, W("GET"), W("/hello"), 0, 0, 0, SECURE);
    CHECK(r && WinHttpSetOption(r, 31, &flags, 4) && WinHttpSendRequest(r, 0, 0, 0, 0, 0, 0) &&
          WinHttpReceiveResponse(r, 0));
    TRY(http_read(r, &total));
    CHECK(total == 16 && same(body, "hello from host\n", 16));
    CHECK(WinHttpCloseHandle(r) && WinHttpCloseHandle(connection) && WinHttpCloseHandle(session));
    SAY("winhttp https 12175 16\n");
    return 0;
}

// Private mode: nothing leaves the guest.
static u32 isolated(void) {
    Net session = InternetOpenW(W("transmute-fixture"), 1, 0, 0, 0);
    CHECK(session);
    CHECK(!InternetOpenUrlW(session, url("http", "127.0.0.1", port, "/hello"), 0, 0, 0, 0) && GetLastError() == 12029);
    CHECK(!InternetOpenUrlW(session, W("http://example.invalid/"), 0, 0, 0, 0) && GetLastError() == 12007);
    Net connection = InternetConnectW(session, W("example.invalid"), 0, 0, 0, 3, 0, 0);
    Net r = HttpOpenRequestW(connection, W("GET"), W("/"), 0, 0, 0, SECURE, 0);
    CHECK(r && !HttpSendRequestW(r, 0, 0, 0, 0) && GetLastError() == 12007);
    u32 size = 4, code;
    CHECK(HttpQueryInfoW(r, 19 | NUMBER, &code, &size, 0) && !code); // no response has the status zero
    CHECK(InternetCloseHandle(r) && InternetCloseHandle(connection) && InternetCloseHandle(session));
    session = WinHttpOpen(W("transmute-fixture"), 0, 0, 0, 0);
    connection = WinHttpConnect(session, W("localhost"), port, 0);
    r = WinHttpOpenRequest(connection, W("GET"), W("/"), 0, 0, 0, 0);
    CHECK(r && !WinHttpSendRequest(r, 0, 0, 0, 0, 0, 0) && GetLastError() == 12029);
    CHECK(!WinHttpReceiveResponse(r, 0) && GetLastError() == 12019);
    CHECK(WinHttpCloseHandle(r) && WinHttpCloseHandle(connection) && WinHttpCloseHandle(session));
    SAY("private 12029 12007\n");
    return 0;
}

u32 entry(u32 tag, u32 phase, u32 server) {
    CHECK(tag == 0x48545450);
    CHECK(server && server < 65536);
    port = (u16)server;
    switch (phase) {
    case 0: TRY(wininet()); break;
    case 1: TRY(winhttp()); break;
    case 2: TRY(https()); break;
    case 3: TRY(isolated()); break;
    case 4: TRY(jars()); break;
    case 5: TRY(asynchronous()); break;
    default: return __LINE__;
    }
    return 0;
}
