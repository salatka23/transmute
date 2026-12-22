// Loopback TCP between a program and its child process. Winsock behaves the
// same whether or not both ends of a connection are in one process, so every
// check here holds on Windows too.
#include "api.h"

typedef u64 Socket;
typedef struct { u16 family, port; u32 ip; u8 zero[8]; } Address;
typedef struct { u32 count, pad; Socket fd[2]; } Set;
typedef struct { int seconds, micros; } Timeout;
typedef struct {
    u32 cb, pad0; u16 *reserved, *desktop, *title;
    u32 x, y, w, h, cx, cy, fill, flags; u16 show, reserved2; u32 pad1;
    void* reserved3; handle input, output, error;
} Startup;
typedef struct { handle process, thread; u32 pid, tid; } Process;

IMPORT int WSAStartup(u16, void*);
IMPORT int WSACleanup(void);
IMPORT int WSAGetLastError(void);
IMPORT Socket socket(int,int,int);
IMPORT int bind(Socket,const Address*,int);
IMPORT int listen(Socket,int);
IMPORT int connect(Socket,const Address*,int);
IMPORT Socket accept(Socket,Address*,int*);
IMPORT int closesocket(Socket);
IMPORT int getsockname(Socket,Address*,int*);
IMPORT int getpeername(Socket,Address*,int*);
IMPORT int ioctlsocket(Socket,u32,u32*);
IMPORT int getsockopt(Socket,int,int,void*,int*);
IMPORT int select(int,Set*,Set*,Set*,const Timeout*);
IMPORT int send(Socket,const void*,int,int);
IMPORT int recv(Socket,void*,int,int);
IMPORT int shutdown(Socket,int);
IMPORT u16* GetCommandLineW(void);
IMPORT u32 GetModuleFileNameW(handle,u16*,u32);
IMPORT int CreateProcessW(const u16*,u16*,void*,void*,int,u32,void*,const u16*,Startup*,Process*);
IMPORT int GetExitCodeProcess(handle,u32*);

#define BAD (~(Socket)0)
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define FAILED(x,e) CHECK((Socket)(long long)(x) == BAD && WSAGetLastError() == (e))

enum { big = 300000 }; // more than any buffer between the two programs
static u64 startup[51];
static u8 data[big];

static u8 pattern(u32 i, u32 seed) { return (u8)(i * 7 + (i >> 8) + seed); }
static u16 swap(u16 v) { return (u16)(v << 8 | v >> 8); }
static Address local(u16 port) { Address a = {2, port, 0x0100007f, {0}}; return a; } // network order

static int send_all(Socket s, u32 count, u32 seed) {
    for (u32 i = 0; i < count; ++i) data[i] = pattern(i, seed);
    for (u32 done = 0; done < count;) {
        const int n = send(s, data + done, (int)(count - done), 0);
        if (n <= 0) return 0;
        done += (u32)n;
    }
    return 1;
}

// Reads to the end of the stream and compares every byte.
static int receive_all(Socket s, u32 count, u32 seed) {
    u32 done = 0;
    for (;;) {
        static u8 part[20000];
        const int n = recv(s, part, sizeof part, 0);
        if (n < 0) return 0;
        if (!n) return done == count;
        for (int i = 0; i < n; ++i) if (part[i] != pattern(done + (u32)i, seed)) return 0;
        done += (u32)n;
        if (done > count) return 0;
    }
}

static u32 child(u16 port) {
    Address a = local(port), peer;
    int size = sizeof peer;
    // The parent's port is in use on this machine; another one is free.
    Socket s = socket(2, 1, 6);
    CHECK(s != BAD);
    FAILED(bind(s, &a, sizeof a), 10048);
    Address nothing = local(swap(7));
    FAILED(connect(s, &nothing, sizeof nothing), 10061);
    CHECK(!closesocket(s));

    // 1: large transfers in both directions with a half close.
    s = socket(2, 1, 6);
    CHECK(!connect(s, &a, sizeof a));
    FAILED(connect(s, &a, sizeof a), 10056);
    CHECK(!getpeername(s, &peer, &size) && peer.port == port && peer.ip == 0x0100007f);
    CHECK(send_all(s, big, 1));
    CHECK(!shutdown(s, 1));
    CHECK(receive_all(s, big, 2));
    CHECK(!closesocket(s));

    // 2: a server in the child. Its port travels over a second connection.
    Socket server = socket(2, 1, 6);
    Address any = local(0), own;
    size = sizeof own;
    CHECK(!bind(server, &any, sizeof any) && !listen(server, 2) && !getsockname(server, &own, &size));
    CHECK(own.port != port);
    s = socket(2, 1, 6);
    u32 on = 1;
    CHECK(!ioctlsocket(s, 0x8004667e, &on)); // FIONBIO
    FAILED(connect(s, &a, sizeof a), 10035);
    Set writable = {1, 0, {s}};
    const Timeout limit = {20, 0};
    CHECK(select(0, 0, &writable, 0, &limit) == 1);
    int error = -1;
    size = sizeof error;
    CHECK(!getsockopt(s, 0xffff, 0x1007, &error, &size) && !error); // SO_ERROR
    CHECK(send(s, &own.port, 2, 0) == 2);
    Set readable = {1, 0, {server}};
    CHECK(select(0, &readable, 0, 0, &limit) == 1);
    size = sizeof peer;
    Socket caller = accept(server, &peer, &size);
    CHECK(caller != BAD && peer.ip == 0x0100007f);
    // The parent told its own port; accept must report the same.
    u16 told = 0;
    CHECK(recv(caller, &told, 2, 0) == 2 && told == peer.port);
    CHECK(!closesocket(server));

    // 3: data sent just before the process ends still arrives.
    CHECK(send_all(caller, 50000, 3));
    return 77;
}

static u32 parent(void) {
    static u16 self[300], command[340];
    Address any = local(0), own, peer;
    int size = sizeof own;
    Socket server = socket(2, 1, 6);
    CHECK(server != BAD);
    CHECK(!bind(server, &any, sizeof any) && !listen(server, 4) && !getsockname(server, &own, &size));
    CHECK(GetModuleFileNameW(0, self, 300));
    u32 n = 0;
    command[n++] = '"';
    for (u32 i = 0; self[i]; ++i) command[n++] = self[i];
    command[n++] = '"';
    command[n++] = ' ';
    command[n++] = '#';
    for (int shift = 12; shift >= 0; shift -= 4) command[n++] = (u16)('a' + (own.port >> shift & 15));
    command[n] = 0;
    Startup si = {0};
    si.cb = sizeof si;
    Process pi;
    CHECK(CreateProcessW(0, command, 0, 0, 0, 0, 0, 0, &si, &pi));

    size = sizeof peer;
    Socket s = accept(server, &peer, &size);
    CHECK(s != BAD && peer.ip == 0x0100007f && peer.port && peer.port != own.port);
    CHECK(receive_all(s, big, 1));
    CHECK(send_all(s, big, 2));
    CHECK(!closesocket(s));

    s = accept(server, 0, 0);
    u16 port = 0;
    CHECK(s != BAD && recv(s, &port, 2, 0) == 2 && port);
    Socket back = socket(2, 1, 6);
    Address there = local(port);
    CHECK(!connect(back, &there, sizeof there));
    size = sizeof own;
    CHECK(!getsockname(back, &own, &size) && send(back, &own.port, 2, 0) == 2);
    CHECK(!WaitForSingleObject(pi.process, 30000));
    u32 code = 0;
    CHECK(GetExitCodeProcess(pi.process, &code));
    if (code != 77) return 1000 + code;
    CHECK(receive_all(back, 50000, 3));
    // The child and its listener are gone.
    Socket late = socket(2, 1, 6);
    FAILED(connect(late, &there, sizeof there), 10061);
    CHECK(!closesocket(late) && !closesocket(back) && !closesocket(s) && !closesocket(server));
    CHECK(!WSACleanup());
    return 0;
}

int entry(void) {
    if (WSAStartup(0x202, startup)) return 2;
    const u16* line = GetCommandLineW();
    u32 i = 0;
    while (line[i] && line[i] != '#') ++i;
    if (!line[i]) {
        const u32 code = parent();
        if (code) return (int)code;
        return PRINT("loopback TCP across two processes OK\n") ? 0 : 99;
    }
    u16 port = 0;
    for (u32 k = 1; k <= 4; ++k) port = (u16)(port << 4 | (line[i + k] - 'a'));
    return (int)child(port);
}
