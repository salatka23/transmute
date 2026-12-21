// Owned Win64 PE for Winsock, name resolution and IP Helper in both network
// modes. Host-mode phases bind 127.0.0.1 or ::1 only. No SDK or CRT.
#include "api.h"

typedef u64 Socket;
typedef struct { u16 family, port; u8 ip[4]; u8 zero[8]; } Address;
typedef struct { u16 family, port; u32 flow; u8 ip[16]; u32 scope; } Address6;
typedef struct { u32 len, padding; void* data; } Buffer;
typedef struct { u32 count, padding; Socket items[4]; } Set;
typedef struct { int seconds, micros; } Timeout;
typedef struct { Socket fd; short events, revents; u32 padding; } PollFd;
typedef struct { int events; int errors[10]; } NetworkEvents;
typedef struct { u64 internal, high; u32 offset, offset_high; handle event; } Overlapped;
typedef struct AddrInfo {
    int flags, family, socktype, protocol;
    u64 addrlen;
    char* canonname;
    void* addr;
    struct AddrInfo* next;
} AddrInfo;
typedef struct { u32 a; u16 b, c; u8 d[8]; } Guid;
typedef int (*AcceptExFn)(Socket,Socket,void*,u32,u32,u32,u32*,Overlapped*);
typedef int (*ConnectExFn)(Socket,const void*,int,const void*,u32,u32*,Overlapped*);
_Static_assert(sizeof(Address6) == 28 && sizeof(PollFd) == 16 && sizeof(NetworkEvents) == 44 &&
               sizeof(Overlapped) == 32 && sizeof(AddrInfo) == 48 &&
               __builtin_offsetof(AddrInfo,addr) == 32, "Win64 ABI");

IMPORT int WSAStartup(u16,void*);
IMPORT int WSACleanup(void);
IMPORT int WSAGetLastError(void);
IMPORT Socket socket(int,int,int);
IMPORT Socket WSASocketW(int,int,int,void*,u32,u32);
IMPORT int bind(Socket,const void*,int);
IMPORT int connect(Socket,const void*,int);
IMPORT int listen(Socket,int);
IMPORT Socket accept(Socket,void*,int*);
IMPORT int closesocket(Socket);
IMPORT int getsockname(Socket,void*,int*);
IMPORT int getpeername(Socket,void*,int*);
IMPORT int setsockopt(Socket,int,int,const void*,int);
IMPORT int getsockopt(Socket,int,int,void*,int*);
IMPORT int ioctlsocket(Socket,u32,u32*);
IMPORT int select(int,Set*,Set*,Set*,const Timeout*);
IMPORT int __WSAFDIsSet(Socket,const Set*);
IMPORT int send(Socket,const void*,int,int);
IMPORT int recv(Socket,void*,int,int);
IMPORT int sendto(Socket,const void*,int,int,const void*,int);
IMPORT int recvfrom(Socket,void*,int,int,void*,int*);
IMPORT int shutdown(Socket,int);
IMPORT int WSAPoll(PollFd*,u32,int);
IMPORT handle WSACreateEvent(void);
IMPORT int WSACloseEvent(handle);
IMPORT int WSAEventSelect(Socket,handle,int);
IMPORT int WSAEnumNetworkEvents(Socket,handle,NetworkEvents*);
IMPORT u32 WSAWaitForMultipleEvents(u32,const handle*,int,u32,int);
IMPORT int WSAIoctl(Socket,u32,void*,u32,void*,u32,u32*,void*,void*);
IMPORT int WSASend(Socket,Buffer*,u32,u32*,u32,Overlapped*,void*);
IMPORT int WSARecv(Socket,Buffer*,u32,u32*,u32*,Overlapped*,void*);
IMPORT int WSAGetOverlappedResult(Socket,Overlapped*,u32*,int,u32*);
IMPORT int getaddrinfo(const char*,const char*,const AddrInfo*,AddrInfo**);
IMPORT void freeaddrinfo(AddrInfo*);
IMPORT int getnameinfo(const void*,int,char*,u32,char*,u32,int);
IMPORT int inet_pton(int,const char*,void*);
IMPORT const char* inet_ntop(int,const void*,char*,u64);
IMPORT int gethostname(char*,int);
IMPORT void* getservbyname(const char*,const char*);
IMPORT u16 htons(u16);
IMPORT u16 ntohs(u16);
IMPORT handle CreateIoCompletionPort(handle,handle,u64,u32);
IMPORT int GetQueuedCompletionStatus(handle,u32*,u64*,Overlapped**,u32);
IMPORT u32 GetAdaptersAddresses(u32,u32,void*,void*,u32*);
IMPORT u32 ConvertInterfaceIndexToLuid(u32,u64*);
IMPORT u32 ConvertInterfaceLuidToNameW(const u64*,u16*,u64);
IMPORT u32 if_nametoindex(const char*);
IMPORT u32 GetBestRoute2(u64*,u32,const void*,const void*,u32,void*,void*);
IMPORT u32 GetIfTable2(void**);
IMPORT void FreeMibTable(void*);

#define BAD (~(Socket)0)
#define FIONBIO 0x8004667eu
#define FIONREAD 0x4004667fu
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define TRY(x) do { u32 code_ = (x); if (code_) return code_; } while (0)
#define SAY(s) CHECK(print_text(s, sizeof(s) - 1))

static u8 startup[512], scratch[65536], other[65536];
static int host_mode;

static int equal(const char* a, const char* b) {
    while (*a && *a == *b) ++a, ++b;
    return *a == *b;
}
static void fill(u8* p, u32 n, u32 seed) { for (u32 i = 0; i < n; ++i) p[i] = (u8)(seed + i * 31 + (i >> 8)); }
static int same(const u8* a, const u8* b, u32 n) { for (u32 i = 0; i < n; ++i) if (a[i] != b[i]) return 0; return 1; }
static void zero(void* p, u32 n) { for (u32 i = 0; i < n; ++i) ((volatile u8*)p)[i] = 0; }

static Address loopback(u16 port) {
    Address a;
    zero(&a, sizeof a);
    a.family = 2;
    a.port = htons(port);
    a.ip[0] = 127; a.ip[3] = 1;
    return a;
}

static int readable(Socket s, int ms) {
    Set set = {1, 0, {s}};
    Timeout t = {ms / 1000, (ms % 1000) * 1000};
    return select(0, &set, 0, 0, &t) == 1 && __WSAFDIsSet(s, &set);
}

// A connected TCP pair through a listener on 127.0.0.1.
static u32 tcp_pair(Socket* client, Socket* server) {
    Socket l = socket(2, 1, 6);
    CHECK(l != BAD);
    Address a = loopback(0);
    int size = sizeof a;
    CHECK(!bind(l, &a, sizeof a) && !listen(l, 4) && !getsockname(l, &a, &size) && a.port);
    Socket c = socket(2, 1, 6);
    u32 on = 1;
    CHECK(c != BAD && !ioctlsocket(c, FIONBIO, &on));
    CHECK(connect(c, &a, sizeof a) == -1 && WSAGetLastError() == 10035);
    Set w = {1, 0, {c}};
    Timeout t = {5, 0};
    CHECK(select(0, 0, &w, 0, &t) == 1);
    Address peer;
    size = sizeof peer;
    Socket s = accept(l, &peer, &size);
    CHECK(s != BAD && size == 16 && peer.ip[0] == 127);
    u32 off = 0;
    CHECK(!ioctlsocket(c, FIONBIO, &off) && !closesocket(l));
    *client = c;
    *server = s;
    return 0;
}

static u32 resolve(void) {
    AddrInfo hints, *list = 0;
    zero(&hints, sizeof hints);
    hints.family = 2;
    hints.socktype = 1;
    CHECK(!getaddrinfo("localhost", "80", &hints, &list) && list && list->family == 2 && list->addrlen == 16);
    const Address* a = list->addr;
    CHECK(a->port == htons(80) && a->ip[0] == 127 && a->ip[3] == 1 && list->socktype == 1);
    freeaddrinfo(list);
    hints.flags = 4; // AI_NUMERICHOST
    hints.family = 0;
    CHECK(!getaddrinfo("::1", "8080", &hints, &list) && list->family == 23 && list->addrlen == 28);
    freeaddrinfo(list);
    CHECK(getaddrinfo("localhost", 0, &hints, &list) == 11001);
    hints.flags = 0;
    CHECK(!getaddrinfo("TRANSMUTE", 0, &hints, &list) && list);
    freeaddrinfo(list);
    if (!host_mode) {
        // Private mode never consults the host resolver.
        CHECK(getaddrinfo("example.invalid", "80", &hints, &list) == 11001 && WSAGetLastError() == 11001);
    }
    u8 v6[16];
    char text[64];
    CHECK(inet_pton(23, "2001:db8::1", v6) == 1 && v6[0] == 0x20 && v6[15] == 1);
    CHECK(inet_ntop(23, v6, text, sizeof text) == text && equal(text, "2001:db8::1"));
    CHECK(inet_pton(2, "1.2.3", v6) == 0);
    Address a80 = loopback(80);
    char host[64], service[32];
    CHECK(!getnameinfo(&a80, 16, host, sizeof host, service, sizeof service, 2 | 8) &&
          equal(host, "127.0.0.1") && equal(service, "80"));
    CHECK(!gethostname(host, sizeof host) && equal(host, "TRANSMUTE"));
    const u8* entry = getservbyname("http", "tcp");
    CHECK(entry && *(const u16*)(entry + 24) == htons(80));
    SAY("resolve ok\n");
    return 0;
}

static u32 stream(void) {
    Socket c, s;
    TRY(tcp_pair(&c, &s));
    Address a, b;
    int na = sizeof a, nb = sizeof b;
    CHECK(!getsockname(c, &a, &na) && !getpeername(s, &b, &nb) && a.port == b.port);
    int on = 1, value = 0, size = 4;
    CHECK(!setsockopt(c, 6, 1, &on, 4) && !getsockopt(c, 6, 1, &value, &size) && value && size == 4);
    size = 4;
    CHECK(!getsockopt(c, 0xffff, 0x1008, &value, &size) && value == 1); // SO_TYPE
    fill(scratch, sizeof scratch, 7);
    u32 sent = 0, got = 0;
    // Interleave so neither side's buffers can fill and deadlock.
    while (got < sizeof scratch) {
        if (sent < sizeof scratch) {
            int n = send(c, scratch + sent, (int)(sizeof scratch - sent > 4096 ? 4096 : sizeof scratch - sent), 0);
            CHECK(n > 0);
            sent += (u32)n;
        }
        if (readable(s, 2000)) {
            u32 pending = 0;
            CHECK(!ioctlsocket(s, FIONREAD, &pending) && pending);
            int n = recv(s, other + got, (int)(sizeof other - got), 0);
            CHECK(n > 0);
            got += (u32)n;
        }
    }
    CHECK(same(scratch, other, sizeof scratch));
    CHECK(!shutdown(c, 1));
    CHECK(readable(s, 2000) && recv(s, other, 16, 0) == 0);
    CHECK(send(s, "back", 4, 0) == 4 && recv(c, other, 16, 0) == 4 && same(other, (const u8*)"back", 4));
    CHECK(!closesocket(c) && !closesocket(s));
    // A refused connection on a closed port.
    Socket l = socket(2, 1, 6);
    Address closed = loopback(0);
    int n = sizeof closed;
    CHECK(!bind(l, &closed, 16) && !getsockname(l, &closed, &n) && !closesocket(l));
    Socket r = socket(2, 1, 6);
    CHECK(connect(r, &closed, 16) == -1 && WSAGetLastError() == 10061 && !closesocket(r));
    SAY("stream ok 65536\n");
    return 0;
}

static u32 events(void) {
    Socket c, s;
    TRY(tcp_pair(&c, &s));
    handle e = WSACreateEvent();
    CHECK(e && !WSAEventSelect(s, e, 1 | 2 | 32)); // FD_READ | FD_WRITE | FD_CLOSE
    NetworkEvents ne;
    CHECK(WSAWaitForMultipleEvents(1, &e, 0, 2000, 0) == 0);
    CHECK(!WSAEnumNetworkEvents(s, e, &ne) && (ne.events & 2) && !(ne.events & 1));
    CHECK(send(c, "ping", 4, 0) == 4);
    CHECK(WSAWaitForMultipleEvents(1, &e, 0, 2000, 0) == 0);
    CHECK(!WSAEnumNetworkEvents(s, e, &ne) && (ne.events & 1) && !ne.errors[0]);
    CHECK(recv(s, other, 16, 0) == 4);
    CHECK(!closesocket(c));
    CHECK(WSAWaitForMultipleEvents(1, &e, 0, 2000, 0) == 0);
    CHECK(!WSAEnumNetworkEvents(s, e, &ne) && (ne.events & 32));
    CHECK(!WSAEventSelect(s, 0, 0) && WSACloseEvent(e) && !closesocket(s));

    TRY(tcp_pair(&c, &s));
    PollFd fds[2] = {{s, 0x100, 0, 0}, {c, 0x10, 0, 0}}; // POLLRDNORM, POLLWRNORM
    CHECK(WSAPoll(fds, 2, 0) == 1 && !fds[0].revents && fds[1].revents == 0x10);
    CHECK(send(c, "x", 1, 0) == 1);
    CHECK(WSAPoll(fds, 1, 2000) == 1 && fds[0].revents == 0x100);
    CHECK(WSAPoll(fds, 2, 0) == 2 && fds[0].revents == 0x100 && fds[1].revents == 0x10);
    CHECK(recv(s, other, 4, 0) == 1 && !closesocket(c));
    fds[0].events = 0x100;
    CHECK(WSAPoll(fds, 1, 2000) == 1 && (fds[0].revents & (0x100 | 2)));
    CHECK(!closesocket(s));
    SAY("events ok\n");
    return 0;
}

static u32 datagrams(void) {
    Socket a = socket(2, 2, 17), b = socket(2, 2, 17);
    Address aa = loopback(0), ba = loopback(0), from;
    int n = 16;
    CHECK(a != BAD && b != BAD && !bind(a, &aa, 16) && !bind(b, &ba, 16));
    CHECK(!getsockname(a, &aa, &n) && (n = 16, !getsockname(b, &ba, &n)));
    CHECK(sendto(a, "first", 5, 0, &ba, 16) == 5 && readable(b, 2000));
    n = 16;
    CHECK(recvfrom(b, other, 64, 0, &from, &n) == 5 && n == 16 && from.port == aa.port);
    CHECK(!connect(b, &aa, 16) && send(b, "reply", 5, 0) == 5 && readable(a, 2000));
    CHECK(recv(a, other, 3, 0) == -1 && WSAGetLastError() == 10040); // truncated datagram
    CHECK(!closesocket(a) && !closesocket(b));
    SAY("datagrams ok\n");
    return 0;
}

static u32 overlapped(void) {
    Socket l = WSASocketW(2, 1, 6, 0, 0, 1), c = WSASocketW(2, 1, 6, 0, 0, 1), s = WSASocketW(2, 1, 6, 0, 0, 1);
    CHECK(l != BAD && c != BAD && s != BAD);
    Address a = loopback(0), any = loopback(0);
    int n = 16;
    CHECK(!bind(l, &a, 16) && !listen(l, 4) && !getsockname(l, &a, &n));
    Guid accept_id = {0xb5367df1, 0xcbac, 0x11cf, {0x95, 0xca, 0x00, 0x80, 0x5f, 0x48, 0xa1, 0x92}};
    Guid connect_id = {0x25a207b9, 0xddf3, 0x4660, {0x8e, 0xe9, 0x76, 0xe5, 0x8c, 0x74, 0x06, 0x3e}};
    AcceptExFn accept_ex = 0;
    ConnectExFn connect_ex = 0;
    u32 bytes = 0;
    CHECK(!WSAIoctl(l, 0xc8000006u, &accept_id, 16, &accept_ex, 8, &bytes, 0, 0) && accept_ex && bytes == 8);
    CHECK(!WSAIoctl(c, 0xc8000006u, &connect_id, 16, &connect_ex, 8, &bytes, 0, 0) && connect_ex);
    handle port = CreateIoCompletionPort((handle)~(u64)0, 0, 0, 0);
    CHECK(port && CreateIoCompletionPort((handle)l, port, 1, 0) == port &&
          CreateIoCompletionPort((handle)c, port, 2, 0) == port && CreateIoCompletionPort((handle)s, port, 3, 0) == port);
    Overlapped ao, co;
    zero(&ao, sizeof ao);
    zero(&co, sizeof co);
    static u8 block[2 * (16 + 16) + 8];
    CHECK(!accept_ex(l, s, block, 4, 32, 32, &bytes, &ao) && WSAGetLastError() == 997);
    CHECK(!bind(c, &any, 16));
    if (!connect_ex(c, &a, 16, "data", 4, &bytes, &co)) CHECK(WSAGetLastError() == 997);
    u32 seen = 0;
    for (int i = 0; i < 2; ++i) {
        u32 count = 0;
        u64 key = 0;
        Overlapped* done = 0;
        CHECK(GetQueuedCompletionStatus(port, &count, &key, &done, 5000));
        if (key == 1) CHECK(done == &ao && count == 4 && same(block, (const u8*)"data", 4));
        else CHECK(key == 2 && done == &co && count == 4);
        seen |= 1u << key;
    }
    CHECK(seen == 6);
    CHECK(!setsockopt(s, 0xffff, 0x700b, &l, 8) && !setsockopt(c, 0xffff, 0x7010, 0, 0));
    Buffer buffer = {8, 0, other};
    Overlapped ro;
    zero(&ro, sizeof ro);
    u32 flags = 0;
    if (WSARecv(c, &buffer, 1, &bytes, &flags, &ro, 0)) CHECK(WSAGetLastError() == 997);
    Buffer out = {7, 0, (void*)"overlap"};
    Overlapped so;
    zero(&so, sizeof so);
    if (WSASend(s, &out, 1, &bytes, 0, &so, 0)) CHECK(WSAGetLastError() == 997);
    seen = 0;
    for (int i = 0; i < 2; ++i) {
        u32 count = 0;
        u64 key = 0;
        Overlapped* done = 0;
        CHECK(GetQueuedCompletionStatus(port, &count, &key, &done, 5000) && count == 7);
        seen |= 1u << key;
    }
    CHECK(seen == 12 && same(other, (const u8*)"overlap", 7));
    CHECK(WSAGetOverlappedResult(c, &ro, &bytes, 0, &flags) && bytes == 7);
    CHECK(!closesocket(c) && !closesocket(s) && !closesocket(l) && CloseHandle(port));
    SAY("overlapped ok\n");
    return 0;
}

static u32 ipv6(void) {
    Socket l = socket(23, 1, 6);
    CHECK(l != BAD);
    Address6 a;
    zero(&a, sizeof a);
    a.family = 23;
    a.ip[15] = 1;
    int n = sizeof a, v6only = 0, size = 4;
    CHECK(!getsockopt(l, 41, 27, &v6only, &size) && v6only == 1);
    CHECK(!bind(l, &a, sizeof a) && !listen(l, 1) && !getsockname(l, &a, &n) && n == 28 && a.port);
    Socket c = socket(23, 1, 6);
    CHECK(!connect(c, &a, sizeof a));
    Address6 peer;
    n = sizeof peer;
    Socket s = accept(l, &peer, &n);
    CHECK(s != BAD && n == 28 && peer.family == 23 && peer.ip[15] == 1);
    CHECK(send(c, "v6", 2, 0) == 2 && recv(s, other, 8, 0) == 2);
    char text[64];
    CHECK(inet_ntop(23, peer.ip, text, sizeof text) && equal(text, "::1"));
    CHECK(!closesocket(c) && !closesocket(s) && !closesocket(l));
    SAY("ipv6 ok\n");
    return 0;
}

static u32 interfaces(void) {
    u32 size = 0;
    CHECK(GetAdaptersAddresses(0, 0, 0, 0, &size) == 111 && size >= 448 && size <= sizeof scratch);
    CHECK(!GetAdaptersAddresses(0, 0, 0, scratch, &size));
    u32 adapters = 0, loopbacks = 0;
    for (const u8* p = scratch; p; p = *(const u8* const*)(p + 8)) {
        ++adapters;
        if (*(const u32*)(p + 100) != 24) continue;
        ++loopbacks;
        CHECK(*(const u32*)(p + 4) == 1 && *(const u64*)(p + 224) == 0x18000000000000ull);
        const u8* unicast = *(const u8* const*)(p + 24);
        int found = 0;
        for (; unicast; unicast = *(const u8* const*)(unicast + 8)) {
            const Address* a = *(const Address* const*)(unicast + 16);
            if (a->family == 2 && a->ip[0] == 127 && a->ip[3] == 1 && unicast[56] == 8) found = 1;
        }
        CHECK(found);
    }
    CHECK(loopbacks == 1 && (host_mode || adapters == 1));
    u64 luid = 0;
    u16 name[64];
    CHECK(!ConvertInterfaceIndexToLuid(1, &luid) && luid == 0x18000000000000ull);
    CHECK(!ConvertInterfaceLuidToNameW(&luid, name, 64) && name[0] == 'l' && name[8] == '_' && name[9] == '0');
    CHECK(if_nametoindex("loopback_0") == 1 && if_nametoindex("no-such-interface") == 0);
    static u8 destination[28], route[104], source[28];
    destination[0] = 2; destination[4] = 127; destination[7] = 1;
    CHECK(!GetBestRoute2(0, 0, 0, destination, 0, route, source));
    CHECK(*(const u32*)(route + 8) == 1 && source[4] == 127 && source[7] == 1);
    void* table = 0;
    CHECK(!GetIfTable2(&table) && table && *(const u32*)table == adapters);
    FreeMibTable(table);
    SAY("interfaces ok\n");
    return 0;
}

u32 entry(u32 tag, u32 phase) {
    CHECK(tag == 0x4e455457);
    CHECK(!WSAStartup(0x202, startup));
    // WSADATA.szSystemStatus names the mode.
    host_mode = startup[273] == 'H';
    switch (phase) {
    case 0: TRY(resolve()); break;
    case 1: TRY(stream()); break;
    case 2: TRY(events()); break;
    case 3: TRY(datagrams()); break;
    case 4: TRY(interfaces()); break;
    case 5: CHECK(host_mode); TRY(overlapped()); break;
    case 6: CHECK(host_mode); TRY(ipv6()); break;
    default: return __LINE__;
    }
    CHECK(!WSACleanup());
    return 0;
}
