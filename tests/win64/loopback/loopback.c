// Freestanding Win64 PE. The runner supplies a private entry argument and
// verifies the binary stream independently. No Windows SDK or C runtime.
#include "api.h"

typedef u64 Socket;
typedef struct { u16 family, port; u32 ip; u8 zero[8]; } Address;
typedef struct { u32 count, pad; Socket fd[3]; } Set;
typedef struct { int seconds, micros; } Timeout;
_Static_assert(sizeof(Address) == 16 && sizeof(Set) == 32 && sizeof(Timeout) == 8, "Win64 ABI");

IMPORT int WSAStartup(u16, void*);
IMPORT int WSACleanup(void);
IMPORT int WSAGetLastError(void);
IMPORT void WSASetLastError(int);
IMPORT Socket WSASocketA(int,int,int,void*,u32,u32);
IMPORT Socket WSASocketW(int,int,int,void*,u32,u32);
IMPORT Socket socket(int,int,int);
IMPORT int bind(Socket,const Address*,int);
IMPORT int listen(Socket,int);
IMPORT int connect(Socket,const Address*,int);
IMPORT Socket accept(Socket,Address*,int*);
IMPORT int closesocket(Socket);
IMPORT int getsockname(Socket,Address*,int*);
IMPORT int getpeername(Socket,Address*,int*);
IMPORT int getsockopt(Socket,int,int,void*,int*);
IMPORT int ioctlsocket(Socket,u32,u32*);
IMPORT int select(int,Set*,Set*,Set*,const Timeout*);
IMPORT int __WSAFDIsSet(Socket,const Set*);
IMPORT int send(Socket,const void*,int,int);
IMPORT int recv(Socket,void*,int,int);
IMPORT int shutdown(Socket,int);
IMPORT u16 htons(u16);
IMPORT u16 ntohs(u16);
IMPORT u32 htonl(u32);
IMPORT u32 GetFileAttributesW(const u16*);
IMPORT void Sleep(u32);

#define BAD (~(Socket)0)
#define FIONBIO 0x8004667eu
#define FIONREAD 0x4004667fu
#define SOL_SOCKET 0xffff
#define SOCKET() socket(2,1,6)
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define FAILED(x,e) CHECK((Socket)(x) == BAD && WSAGetLastError() == (e))
#define TRY(x) do { u32 result_ = (x); if (result_) return result_; } while (0)
#define WRITE(p,n) CHECK(print_text((const char*)(p),(n)))
#define INVALID_PTR ((void*)~(u64)0)

static u64 startup[51];
static const Timeout poll = {0,0};
static const u32 marker = 0xabcddcba;
static const u16 server_port = 0x98ab, client_port = 0x8123;
static u32 errors[64], error_count;
static u8 source[65536 + 4097], received[sizeof source];

// Error numbers are part of the output. The reference is in verify.py.
#define RECORD(x) do { \
    CHECK((Socket)(x) == BAD && error_count < sizeof errors / sizeof *errors); \
    errors[error_count++] = WSAGetLastError(); \
    CHECK(errors[error_count-1] == GetLastError()); \
} while (0)

static Address local(u16 port) {
    Address a = {2,htons(port),htonl(0x7f000001u),{0}};
    return a;
}

static void single(Set* set, Socket s) {
    set->count = 1;
    set->pad = marker;
    set->fd[0] = s;
    set->fd[1] = set->fd[2] = BAD;
}

static int mode(Socket s, u32 nonblocking) {
    return ioctlsocket(s,FIONBIO,&nonblocking);
}

static int option(Socket s, int which) {
    int value = -1, length = 4;
    if (getsockopt(s,SOL_SOCKET,which,&value,&length) || length != 4) return -1;
    return value;
}

static u32 exports(void) {
    static const struct { u16 ordinal; const char* name; } entries[] = {
        {1,"accept"}, {2,"bind"}, {3,"closesocket"}, {4,"connect"}, {5,"getpeername"},
        {6,"getsockname"}, {7,"getsockopt"}, {10,"ioctlsocket"}, {11,"inet_addr"}, {12,"inet_ntoa"},
        {13,"listen"}, {16,"recv"}, {21,"setsockopt"},
        {18,"select"}, {19,"send"}, {22,"shutdown"}, {23,"socket"}, {151,"__WSAFDIsSet"}
    };
    handle ws = GetModuleHandleW(W("WS2_32.dll")), kernel = GetModuleHandleW(W("kernel32.dll"));
    CHECK(ws && kernel);
    for (u32 i = 0; i < sizeof entries / sizeof *entries; ++i) {
        void* named = GetProcAddress(ws,entries[i].name);
        CHECK(named && named == GetProcAddress(ws,(const char*)(u64)entries[i].ordinal));
        CHECK(!GetProcAddress(kernel,entries[i].name) && GetLastError() == 127);
    }
    return 0;
}

static u32 malformed(void) {
    Address a = local(server_port), out;
    int n = 16;
    u32 value;
    RECORD(socket(23,1,6));             // IPv6
    RECORD(socket(2,3,17));             // unsupported raw socket
    RECORD(socket(2,1,17));             // UDP with a stream type
    RECORD(socket(2,1,222));
    RECORD(WSASocketA(2,1,0,INVALID_PTR,0,0));
    RECORD(WSASocketW(2,1,6,0,1,0));
    RECORD(WSASocketW(2,1,6,0,0,0x400));
    Socket s = SOCKET(), other = SOCKET();
    CHECK(s != BAD && other != BAD && s != other);
    RECORD(listen(s,1));
    RECORD(accept(s,0,0));
    RECORD(getsockname(s,&out,&n));
    RECORD(getpeername(s,&out,&n));
    RECORD(send(s,"x",1,0));
    RECORD(recv(s,&out,1,0));
    RECORD(shutdown(s,1));
    RECORD(bind(BAD,&a,16));
    RECORD(bind(s,0,16));
    RECORD(bind(s,&a,-1));
    RECORD(bind(s,&a,15));
    RECORD(connect(s,INVALID_PTR,16));
    a.family = 23;
    RECORD(bind(s,&a,16));
    RECORD(connect(s,&a,16));
    a.family = 2;
    a.ip = 0;
    {   // A wildcard bind takes the namespace's single interface and port space.
        Socket w = SOCKET(), clash = SOCKET();
        Address seen, at = local(server_port);
        int length = 16;
        CHECK(w != BAD && clash != BAD && !bind(w,&a,16) && !getsockname(w,&seen,&length) &&
              length == 16 && seen.ip == 0 && seen.port == a.port);
        FAILED(bind(clash,&at,16),10048);
        CHECK(!closesocket(w) && !closesocket(clash));
    }
    RECORD(connect(s,&a,16));           // no wildcard destination
    a.ip = htonl(0xc0000201u);          // TEST-NET-1, rejected by the guest
    RECORD(bind(s,&a,16));
    RECORD(connect(s,&a,16));
    a.ip = htonl(0x7f000002u);
    RECORD(bind(s,&a,16));
    RECORD(connect(s,&a,16));
    a = local(0);
    RECORD(connect(s,&a,16));
    a = local(server_port);
    RECORD(connect(s,&a,16));           // no listener
    CHECK(!bind(s,&a,16));
    RECORD(bind(s,&a,16));
    RECORD(bind(other,&a,16));
    RECORD(connect(other,&a,16));       // bound but not listening
    RECORD(getsockname(s,&out,0));
    RECORD(getsockname(s,0,&n));
    n = 15;
    RECORD(getsockname(s,&out,&n));
    CHECK(n == 15);
    RECORD(ioctlsocket(s,FIONBIO,0));
    RECORD(ioctlsocket(s,FIONREAD,INVALID_PTR));
    RECORD(ioctlsocket(s,0,&value));
    RECORD(getsockopt(s,SOL_SOCKET,123,&value,&n));
    n = 3;
    RECORD(getsockopt(s,SOL_SOCKET,0x1008,&value,&n));
    Set set;
    single(&set,s);
    Timeout bad = {-1,0};
    RECORD(select(0,&set,0,0,&bad));
    bad.seconds = 0;
    bad.micros = 1000000;
    RECORD(select(0,&set,0,0,&bad));
    RECORD(select(0,&set,0,0,INVALID_PTR));
    RECORD(select(0,0,0,0,&poll));
    set.count = 0;
    RECORD(select(0,&set,0,0,&poll));
    set.count = 65;
    RECORD(select(0,&set,0,0,&poll));
    single(&set,BAD);
    RECORD(select(0,&set,0,0,&poll));
    CHECK(set.count == 1 && set.pad == marker && set.fd[0] == BAD);
    CHECK(!closesocket(other));
    RECORD(closesocket(other));
    CHECK(!WSAStartup(0x202,startup) && !WSACleanup() && !listen(s,1));
    CHECK(!WSACleanup());
    RECORD(socket(2,1,0));
    RECORD(closesocket(s));
    CHECK(!WSAStartup(0x202,startup));
    RECORD(closesocket(s));             // stale across cleanup and restart
    Socket fresh = SOCKET();
    CHECK(fresh != BAD && fresh != s && !bind(fresh,&a,16) && !closesocket(fresh));
    WRITE(errors,error_count * sizeof *errors);
    return 0;
}

static u32 stream_cases(void) {
    static const u8 request[] = {0,0xff,'a',0x80,'b',0,1,2,3,4,5};
    static const u8 reply[] = {9,8,7,0,6};
    Address server = local(server_port), client = local(client_port), out;
    Socket l = WSASocketW(2,1,0,0,0,0x81), c = WSASocketA(2,1,6,0,0,0);
    CHECK(l != BAD && c != BAD && !bind(l,&server,16) && !bind(c,&client,16));
    CHECK(option(l,2) == 0 && !listen(l,4) && option(l,2) == 1 && option(c,0x1008) == 1);
    CHECK(!mode(l,1) && !mode(c,1));
    FAILED(accept(l,0,0),10035);
    Set rd, wr, ex;
    single(&rd,l);
    Timeout finite = {0,1000};
    CHECK(!select(99,&rd,0,0,&finite) && !rd.count && rd.pad == marker && finite.micros == 1000);
    FAILED(connect(c,&server,16),10035);
    FAILED(connect(c,&server,16),10056);
    single(&rd,c);
    rd.count = 2;
    rd.fd[1] = l;
    single(&wr,c);
    single(&ex,c);
    CHECK(select(-1,&rd,&wr,&ex,&poll) == 2);
    CHECK(rd.count == 1 && rd.fd[0] == l && rd.pad == marker && rd.fd[2] == BAD);
    CHECK(wr.count == 1 && wr.fd[0] == c && wr.fd[1] == BAD && wr.pad == marker && !ex.count);
    CHECK(__WSAFDIsSet(l,&rd) && !__WSAFDIsSet(c,&rd) && !__WSAFDIsSet(c,&ex));
    CHECK(option(c,0x1007) == 0);
    FAILED(recv(c,received,1,0),10035);
    CHECK(!send(c,0,0,0));
    FAILED(send(c,request,-1,0),10022);
    FAILED(send(c,request,1,1),10045);
    FAILED(send(c,request,1,0x200),10022);
    FAILED(send(c,INVALID_PTR,1,0),10014);
    CHECK(send(c,request,6,0) == 6 && send(c,request + 6,5,4) == 5);
    FAILED(shutdown(c,-1),10022);
    CHECK(!shutdown(c,1));
    FAILED(send(c,request,1,0),10058);

    int n = 15;
    FAILED(accept(l,&out,&n),10014);
    n = 16;
    FAILED(accept(l,INVALID_PTR,&n),10014);
    FAILED(accept(l,&out,0),10014);
    n = 32;
    Socket s = accept(l,&out,&n);
    CHECK(s != BAD && s != l && n == 16);
    WRITE(&out,16);                     // accept peer
    CHECK(!getsockname(s,&out,&n) && n == 16);
    WRITE(&out,16);                     // server local
    CHECK(!getpeername(s,&out,&n) && n == 16);
    WRITE(&out,16);                     // server peer
    CHECK(!getsockname(c,&out,&n) && n == 16);
    WRITE(&out,16);                     // client local
    CHECK(!getpeername(c,&out,&n) && n == 16);
    WRITE(&out,16);                     // client peer
    CHECK(!closesocket(l));             // accepted stream stays alive
    u32 available;
    CHECK(!ioctlsocket(s,FIONREAD,&available) && available == 11);
    FAILED(recv(s,received,0,0),10022);
    FAILED(recv(s,received,-1,0),10022);
    FAILED(recv(s,received,11,8),10045); // inherited nonblocking mode
    FAILED(recv(s,received,11,1),10045);
    FAILED(recv(s,received,1,0x100),10022);
    // A cross-page fault must not consume input or partially write the buffer.
    u8* pages = VirtualAlloc(0,8192,MEM_RESERVE | MEM_COMMIT,PAGE_READWRITE);
    u32 old;
    CHECK(pages && VirtualProtect(pages + 4096,4096,PAGE_READONLY,&old));
    pages[4095] = 0x55;
    FAILED(recv(s,pages + 4095,2,0),10014);
    CHECK(pages[4095] == 0x55 && VirtualFree(pages,0,MEM_RELEASE));
    CHECK(recv(s,received,7,2) == 7);
    WRITE(received,7);                  // MSG_PEEK
    CHECK(!ioctlsocket(s,FIONREAD,&available) && available == 11);
    CHECK(recv(s,received,3,0) == 3 && recv(s,received + 3,30,0) == 8);
    WRITE(received,11);
    single(&rd,s);
    single(&wr,s);
    CHECK(select(0,&rd,&wr,0,&poll) == 2 && !recv(s,received,1,0));
    CHECK(send(s,reply,5,0) == 5 && !closesocket(s));
    CHECK(recv(c,received,9,0) == 5 && !recv(c,received + 5,1,0));
    WRITE(received,5);
    CHECK(!closesocket(c));
    return 0;
}

static u32 pair(Socket* listener, Socket* client, Socket* server) {
    Address a = local(0);
    int n = 16;
    *listener = SOCKET();
    *client = SOCKET();
    CHECK(*listener != BAD && *client != BAD && !bind(*listener,&a,16));
    CHECK(!getsockname(*listener,&a,&n) && n == 16 && ntohs(a.port) >= 49152);
    CHECK(!listen(*listener,0x7fffffff) && !connect(*client,&a,16));
    *server = accept(*listener,0,0);
    CHECK(*server != BAD);
    u16 port = a.port;
    CHECK(!getsockname(*client,&a,&n) && ntohs(a.port) >= 49152 && port != a.port);
    return 0;
}

static u32 capacity(void) {
    Socket l, c, s;
    TRY(pair(&l,&c,&s));
    CHECK(!closesocket(l) && !mode(c,1));
    CHECK(option(c,0x1001) == 65536 && option(s,0x1002) == 65536);
    for (u32 i = 0; i < sizeof source; ++i) source[i] = (u8)(i * 13 + (i >> 7) + 71);
    CHECK(send(c,source,sizeof source,0) == 65536);
    FAILED(send(c,"!",1,0),10035);
    Set wr;
    single(&wr,c);
    CHECK(!select(0,0,&wr,0,&poll) && !wr.count);
    CHECK(recv(s,received,8193,0) == 8193);
    single(&wr,c);
    CHECK(select(0,0,&wr,0,&poll) == 1 && wr.count == 1);
    CHECK(send(c,source + 65536,4097,0) == 4097);
    u32 available;
    CHECK(!ioctlsocket(s,FIONREAD,&available) && available == sizeof source - 8193);
    CHECK(recv(s,received + 8193,available,8) == (int)available);
    WRITE(received,sizeof received);
    CHECK(!shutdown(s,0));
    FAILED(recv(s,received,1,0),10058);
    FAILED(send(c,"!",1,0),10054);
    CHECK(!closesocket(c) && !closesocket(s));
    return 0;
}

enum { ACCEPT, READ, WRITE_ONE, SELECT, WAIT_ALL };
typedef struct {
    handle started, thread;
    Socket s, result;
    u32 operation, error;
    u8 data[6];
} Task;

static u32 worker(void* arg) {
    Task* task = arg;
    Set rd;
    single(&rd,task->s);
    CHECK(SetEvent(task->started));
    WSASetLastError(4242);
    switch (task->operation) {
    case ACCEPT: task->result = accept(task->s,0,0); break;
    case READ: task->result = recv(task->s,task->data,6,0); break;
    case WRITE_ONE: task->result = send(task->s,"!",1,0); break;
    case SELECT: task->result = select(0,&rd,0,0,0); break;
    case WAIT_ALL: task->result = recv(task->s,task->data,6,8); break;
    default: return __LINE__;
    }
    task->error = WSAGetLastError();
    if (task->operation == SELECT && task->result == 1)
        CHECK(rd.count == 1 && rd.fd[0] == task->s);
    return 0;
}

static u32 begin(Task* task, u32 operation, Socket s) {
    task->operation = operation;
    task->s = s;
    task->started = CreateEventW(0,0,0,0);
    CHECK(task->started);
    task->thread = CreateThread(0,0,worker,task,0,0);
    CHECK(task->thread && !WaitForSingleObject(task->started,3000));
    CHECK(WaitForSingleObject(task->thread,10) == 258);
    return 0;
}

static u32 finish(Task* task) {
    u32 code;
    CHECK(!WaitForSingleObject(task->thread,3000));
    CHECK(GetExitCodeThread(task->thread,&code) && !code);
    CHECK(CloseHandle(task->started) && CloseHandle(task->thread));
    return 0;
}

static u32 threaded(void) {
    Address a = local(server_port);
    Socket l = SOCKET(), c = SOCKET();
    CHECK(l != BAD && c != BAD && !bind(l,&a,16) && !listen(l,1));
    Task task;
    TRY(begin(&task,ACCEPT,l));
    CHECK(!connect(c,&a,16));
    TRY(finish(&task));
    Socket s = task.result;
    CHECK(s != BAD && !closesocket(l));
    TRY(begin(&task,SELECT,s));
    CHECK(send(c,"abc",3,0) == 3);
    TRY(finish(&task));
    CHECK(task.result == 1);
    TRY(begin(&task,WAIT_ALL,s));       // block with a partial prefix in the queue
    CHECK(send(c,"DEF",3,0) == 3);
    TRY(finish(&task));
    CHECK(task.result == 6);
    WRITE(task.data,6);
    CHECK(send(s,source,65536,0) == 65536);
    TRY(begin(&task,WRITE_ONE,s));
    CHECK(recv(c,received,65536,0) == 65536);
    TRY(finish(&task));
    CHECK(task.result == 1 && recv(c,received,1,0) == 1);
    WRITE(received,1);
    TRY(begin(&task,READ,c));
    CHECK(!shutdown(s,1));
    TRY(finish(&task));
    CHECK(!task.result);
    TRY(begin(&task,READ,s));
    WSASetLastError(777);
    CHECK(!closesocket(s));
    TRY(finish(&task));
    CHECK(task.result == BAD && task.error == 10038 && WSAGetLastError() == 777);
    CHECK(!closesocket(c));
    return 0;
}

static u32 cancel_waits(u32 exit_now) {
    Socket l, c, s;
    TRY(pair(&l,&c,&s));
    CHECK(send(c,source,65536,0) == 65536);
    Task tasks[4];
    CHECK(!WSAStartup(0x202,startup));
    TRY(begin(&tasks[0],ACCEPT,l));
    TRY(begin(&tasks[1],SELECT,l));
    TRY(begin(&tasks[2],READ,c));
    TRY(begin(&tasks[3],WRITE_ONE,c));
    CHECK(!WSACleanup());               // still one reference
    for (u32 i = 0; i < 4; ++i) CHECK(WaitForSingleObject(tasks[i].thread,5) == 258);
    if (exit_now) {
        WRITE("exit",4);
        ExitProcess(0);                 // all four workers must be interrupted before join
    }
    CHECK(!WSACleanup());
    CHECK(!WSAStartup(0x202,startup));  // a new generation may start before workers return
    FAILED(closesocket(c),10038);
    for (u32 i = 0; i < 4; ++i) {
        TRY(finish(&tasks[i]));
        CHECK(tasks[i].result == BAD);
        WRITE(&tasks[i].error,4);
    }
    return 0;
}

static Socket held[512];

static u32 backlog(void) {
    Address a = local(server_port);
    Socket l = SOCKET(), first = SOCKET(), second = SOCKET();
    CHECK(l != BAD && first != BAD && second != BAD && !bind(l,&a,16) && !listen(l,1));
    CHECK(!connect(first,&a,16));
    FAILED(connect(second,&a,16),10061);
    CHECK(!mode(second,1));
    FAILED(connect(second,&a,16),10035);
    Set wr, ex;
    single(&wr,second);
    single(&ex,second);
    CHECK(select(0,0,&wr,&ex,&poll) == 1 && !wr.count && ex.count == 1);
    CHECK(option(second,0x1007) == 10061 && option(second,0x1007) == 0);
    CHECK(!select(0,0,0,&ex,&poll) && !ex.count);
    CHECK(send(first,"q",1,0) == 1 && !closesocket(first));
    Socket peer = accept(l,0,0);
    CHECK(peer != BAD && recv(peer,received,1,0) == 1 && !recv(peer,received + 1,1,0));
    WRITE(received,1);
    CHECK(!closesocket(peer) && !mode(second,0) && !connect(second,&a,16));
    CHECK(!closesocket(l));
    FAILED(recv(second,received,1,0),10054);
    CHECK(!closesocket(second));

    // The pending server consumes the last slot. Accept transfers that
    // reservation to a handle even while the namespace is otherwise full.
    for (u32 i = 0; i < 511; ++i) {
        held[i] = SOCKET();
        CHECK(held[i] != BAD);
    }
    CHECK(!bind(held[0],&a,16) && !listen(held[0],3) && !connect(held[1],&a,16));
    FAILED(SOCKET(),10024);
    FAILED(connect(held[2],&a,16),10055);
    held[511] = accept(held[0],0,0);
    CHECK(held[511] != BAD);
    FAILED(SOCKET(),10024);
    for (u32 i = 0; i < 512; ++i) CHECK(!closesocket(held[i]));
    return 0;
}

// Two simultaneous runtimes use the same guest address. The only barrier
// between them is in the first runner's disposable test prefix.
static u32 isolated(u32 holder) {
    Address a = local(server_port);
    Socket l = SOCKET(), c = SOCKET();
    CHECK(l != BAD && c != BAD);
    FAILED(connect(c,&a,16),10061);
    CHECK(!bind(l,&a,16) && !listen(l,1));
    if (holder) {
        handle gate = CreateFileW(W("C:\\ready"),0x40000000,7,0,2,0,0);
        CHECK(gate != (handle)BAD && CloseHandle(gate));
        u32 attempts = 0;
        while (GetFileAttributesW(W("C:\\release")) == ~0u) {
            CHECK(++attempts < 2000);
            Sleep(5);
        }
        Set rd;
        single(&rd,l);
        CHECK(!select(0,&rd,0,0,&poll) && !rd.count);
    }
    CHECK(!connect(c,&a,16));
    Socket peer = accept(l,0,0);
    CHECK(peer != BAD && send(c,holder ? "A" : "B",1,0) == 1 && recv(peer,received,1,0) == 1);
    WRITE(received,1);
    CHECK(!closesocket(c) && !closesocket(peer) && !closesocket(l));
    return 0;
}

u32 entry(u32 tag, u32 phase) {
    // Refuse to run as a normal Windows executable.
    CHECK(tag == 0x7a11beef);
    CHECK(!WSAStartup(0x202,startup));
    const u8* description = (const u8*)startup + 16;
    CHECK(description[0] == 'T' && description[1] == 'r' && description[2] == 'a');
    switch (phase) {
    case 0: TRY(exports()); TRY(malformed()); break;
    case 1: TRY(stream_cases()); break;
    case 2: TRY(capacity()); break;
    case 3: TRY(threaded()); break;
    case 4: case 5: TRY(cancel_waits(phase == 5)); break;
    case 6: TRY(backlog()); break;
    case 7: case 8: TRY(isolated(phase == 7)); break;
    default: return __LINE__;
    }
    CHECK(!WSACleanup());
    FAILED(socket(2,1,0),10093);
    return 0;
}
