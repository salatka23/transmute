// WinHTTP and WinINet against a server inside the guest: no request of this
// test leaves the private network. The server answers one connection at a time.
#include "compat.h"
#pragma clang diagnostic ignored "-Wdeprecated-non-prototype"

typedef unsigned long long Va;
typedef Va (*Function)();
#define CHECK(c) do { if (!(c)) { printf("line %d: error %lu\n",__LINE__,GetLastError()); return 1; } } while (0)

static HMODULE kernel, sockets, http, inet;
#define K(name) ((Function)GetProcAddress(kernel,#name))
#define S(name) ((Function)GetProcAddress(sockets,#name))
#define H(name) ((Function)GetProcAddress(http,#name))
#define I(name) ((Function)GetProcAddress(inet,#name))

static Va listener;
static unsigned short port;
static int served;
static char seen[4096]; // the last request

static int text_length(const char* s) { int n = 0; while (s[n]) ++n; return n; }
static int starts(const char* text, const char* with) { while (*with) if (*text++ != *with++) return 0; return 1; }
static int holds(const char* text, const char* part) {
    for (; *text; ++text) if (starts(text,part)) return 1;
    return 0;
}
static DWORD WINAPI serve(void* unused) {
    (void)unused;
    for (;;) {
        const Va client = S(accept)(listener,(void*)0,(void*)0);
        if (client == ~0ull) return 0;
        int size = 0, n;
        while ((n = (int)S(recv)(client,seen+size,(int)sizeof seen-1-size,0)) > 0) {
            seen[size += n] = 0;
            if (holds(seen,"\r\n\r\n")) break;
        }
        ++served;
        const char* reply = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nX-Item: a\r\nX-Item: b\r\n\r\nhello";
        if (starts(seen,"GET /secret") && !holds(seen,"Authorization: Basic dXNlcjpwYXNz\r\n"))
            reply = "HTTP/1.1 401 Denied\r\nWWW-Authenticate: Basic realm=\"x\"\r\nWWW-Authenticate: NTLM\r\nContent-Length: 2\r\n\r\nno";
        if (starts(seen,"GET /moved")) reply = "HTTP/1.1 302 Found\r\nLocation: /there\r\nContent-Length: 0\r\n\r\n";
        S(send)(client,reply,text_length(reply),0);
        S(closesocket)(client);
    }
}

static int start_server(void) {
    char data[512];
    CHECK(S(WSAStartup)(0x202,data) == 0);
    listener = S(socket)(2,1,6);
    struct { unsigned short family, port; unsigned address; char rest[8]; } name = {2,0,0x0100007f,{0}};
    int size = sizeof name;
    CHECK(listener != ~0ull && (int)S(bind)(listener,&name,size) == 0 && (int)S(listen)(listener,8) == 0);
    CHECK((int)S(getsockname)(listener,&name,&size) == 0);
    port = (unsigned short)(name.port >> 8 | name.port << 8);
    CHECK(K(CreateThread)((void*)0,0,serve,(void*)0,0,(void*)0));
    return 0;
}

static Va closing[4];
static int closings;
static void WINAPI notice(Va handle, Va context, DWORD status, void* info, DWORD size) {
    (void)context; (void)info; (void)size;
    if (status == 70 && closings < 4) closing[closings++] = handle;
}

static int winhttp(void) {
    const Va session = H(WinHttpOpen)(L"local",1,(void*)0,(void*)0,0);
    const Va connection = H(WinHttpConnect)(session,L"localhost",port,0);
    Va request = H(WinHttpOpenRequest)(connection,L"GET",L"/moved",(void*)0,(void*)0,(void*)0,0);
    CHECK(session && connection && request);

    // The headers a request will carry can be read back before it goes out.
    DWORD size = 64, index = 0, value = 0;
    WCHAR text[64];
    CHECK(H(WinHttpAddRequestHeaders)(request,L"X-Mine: 1\r\n",-1,0x20000000));
    CHECK(H(WinHttpQueryHeaders)(request,65535|0x80000000,L"X-Mine",text,&size,&index) && size == 2 && text[0] == '1' && index == 1);
    CHECK(!H(WinHttpAddRequestHeaders)(request,L"X Mine: 1\r\n",-1,0x20000000) && GetLastError() == 12153);

    CHECK(H(WinHttpSendRequest)(request,(void*)0,0,(void*)0,0,0,(Va)0) && H(WinHttpReceiveResponse)(request,(void*)0));
    CHECK(served == 2 && starts(seen,"GET /there ") && holds(seen,"X-Mine: 1\r\n") && GetLastError() == 0);
    size = 4;
    CHECK(H(WinHttpQueryHeaders)(request,19|0x20000000,(void*)0,&value,&size,(void*)0) && value == 200);
    index = 0;
    for (int i = 0; i < 2; ++i) {
        size = sizeof text;
        CHECK(H(WinHttpQueryHeaders)(request,65535,L"X-Item",text,&size,&index) && text[0] == 'a'+i && index == (DWORD)i+1);
    }
    size = sizeof text;
    CHECK(!H(WinHttpQueryHeaders)(request,65535,L"X-Item",text,&size,&index) && GetLastError() == 12150);
    char body[8] = {0};
    CHECK(H(WinHttpReadData)(request,body,8,&size) && size == 5 && starts(body,"hello"));
    DWORD all = 9, first = 9, target = 9;
    CHECK(!H(WinHttpQueryAuthSchemes)(request,&all,&first,&target) && GetLastError() == 4317 && all == 9);
    H(WinHttpCloseHandle)(request);

    // Names set as options go out after the server asked, credentials at once.
    for (int early = 0; early < 2; ++early) {
        served = 0;
        request = H(WinHttpOpenRequest)(connection,L"GET",L"/secret",(void*)0,(void*)0,(void*)0,0);
        if (early) CHECK(H(WinHttpSetCredentials)(request,0,1,L"user",L"pass",(void*)0));
        else CHECK(H(WinHttpSetOption)(request,0x1000,L"user",4) && H(WinHttpSetOption)(request,0x1001,L"pass",4));
        CHECK(H(WinHttpSendRequest)(request,(void*)0,0,(void*)0,0,0,(Va)0) && H(WinHttpReceiveResponse)(request,(void*)0));
        size = 4;
        CHECK(H(WinHttpQueryHeaders)(request,19|0x20000000,(void*)0,&value,&size,(void*)0) && value == 200);
        CHECK(served == (early ? 1 : 2));
        H(WinHttpCloseHandle)(request);
    }
    request = H(WinHttpOpenRequest)(connection,L"GET",L"/secret",(void*)0,(void*)0,(void*)0,0);
    CHECK(!H(WinHttpSetCredentials)(request,0,1,L"user",(void*)0,(void*)0) && GetLastError() == 87);
    CHECK(H(WinHttpSendRequest)(request,(void*)0,0,(void*)0,0,0,(Va)0) && H(WinHttpReceiveResponse)(request,(void*)0));
    CHECK(H(WinHttpQueryAuthSchemes)(request,&all,&first,&target) && all == 3 && first == 1 && target == 0);

    // Timeouts belong to sessions and requests.
    value = 0x123;
    size = 4;
    CHECK(H(WinHttpSetOption)(session,3,&value,4) && (value = 0, H(WinHttpQueryOption)(connection,3,&value,&size)) && value == 0x123);
    CHECK(!H(WinHttpSetOption)(connection,3,&value,4) && GetLastError() == 12018);
    CHECK(!H(WinHttpSetOption)(session,3,&value,3) && GetLastError() == 122);

    unsigned short time[8];
    CHECK(H(WinHttpTimeToSystemTime)(L" mon 28 jul 2008 10 05 52\n",time) && time[0] == 2008 && time[1] == 7 && time[2] == 1 &&
          time[3] == 28 && time[4] == 10 && time[5] == 5 && time[6] == 52 && !time[7]);
    CHECK(!H(WinHttpTimeToSystemTime)(L"Mon, 32 Jul 2008 10:05:52 GMT",time));

    request = H(WinHttpOpenRequest)(H(WinHttpConnect)(session,L"nowhere.example",80,0),L"GET",L"/",(void*)0,(void*)0,(void*)0,0);
    CHECK(request && !H(WinHttpSendRequest)(request,(void*)0,0,(void*)0,0,0,(Va)0) && GetLastError() == 12007);
    request = H(WinHttpOpenRequest)(H(WinHttpConnect)(session,L"127.0.0.1",1,0),L"GET",L"/",(void*)0,(void*)0,(void*)0,0);
    CHECK(request && !H(WinHttpSendRequest)(request,(void*)0,0,(void*)0,0,0,(Va)0) && GetLastError() == 12029);
    return 0;
}

static int wininet(void) {
    const Va session = I(InternetOpenA)("local",1,(void*)0,(void*)0,0);
    CHECK(session && I(InternetSetStatusCallbackA)(session,notice) == 0);
    const Va connection = I(InternetConnectA)(session,"127.0.0.1",port,"user","pass",3,0,(Va)7);
    const Va request = I(HttpOpenRequestA)(connection,"GET","/secret",(void*)0,(void*)0,(void*)0,0,(Va)8);
    CHECK(connection && request);

    // Before there is a response it has no headers and the status zero.
    DWORD flags = 0, size = 4, value = 9;
    char text[64] = "x";
    CHECK(I(InternetQueryOptionA)(request,23,&flags,&size) && flags == 8);
    CHECK(I(HttpQueryInfoA)(request,19|0x20000000,&value,&size,(void*)0) && value == 0);
    size = sizeof text;
    CHECK(I(HttpQueryInfoA)(request,21,text,&size,(void*)0) && size == 0 && !text[0]);
    served = 0;
    CHECK(I(HttpSendRequestA)(request,(void*)0,0,(void*)0,0) && served == 2);
    size = 4;
    CHECK(I(HttpQueryInfoA)(request,19|0x20000000,&value,&size,(void*)0) && value == 200);
    size = 4;
    CHECK(I(InternetQueryOptionA)(request,23,&flags,&size) && flags == 0);
    CHECK(I(InternetReadFile)(request,text,64,&size) && size == 5 && starts(text,"hello"));

    // What was opened with a handle closes with it, the requests first.
    CHECK(I(InternetCloseHandle)(session) && closings == 2 && closing[0] == request && closing[1] == connection);
    CHECK(!I(InternetCloseHandle)(request) && GetLastError() == 6);
    CHECK(!I(InternetCloseHandle)(connection) && GetLastError() == 6);

    size = 4;
    CHECK(!I(InternetQueryOptionA)(0ull,23,&flags,&size) && GetLastError() == 12018 && size == 0);
    size = 4;
    CHECK(I(InternetQueryOptionA)(0ull,73,&value,&size) && value == 2);
    return 0;
}

int main(void) {
    kernel = GetModuleHandleA("kernel32.dll");
    sockets = LoadLibraryA("ws2_32.dll");
    http = LoadLibraryA("winhttp.dll");
    inet = LoadLibraryA("wininet.dll");
    if (start_server() || winhttp() || wininet()) return 1;
    printf("local requests ok\n");
    return 0;
}
