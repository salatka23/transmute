// Owned Win64 PE. Only the private runtime can enter these tests. No SDK or CRT.
#include "api.h"

typedef u64 Socket;
typedef struct { u16 family, port; u32 ip; u8 zero[8]; } Address;
typedef struct { u32 len, padding; void* data; } Buffer;
typedef struct { u32 count, padding; Socket items[3]; } Set;
typedef struct { int seconds, micros; } Timeout;
_Static_assert(sizeof(Address) == 16 && sizeof(Buffer) == 16 &&
               __builtin_offsetof(Buffer,data) == 8 && sizeof(Set) == 32, "Win64 ABI");

IMPORT int WSAStartup(u16,void*);
IMPORT int WSACleanup(void);
IMPORT int WSAGetLastError(void);
IMPORT void WSASetLastError(int);
IMPORT Socket WSASocketA(int,int,int,void*,u32,u32);
IMPORT Socket WSASocketW(int,int,int,void*,u32,u32);
IMPORT Socket socket(int,int,int);
IMPORT int bind(Socket,const Address*,int);
IMPORT int connect(Socket,const Address*,int);
IMPORT int listen(Socket,int);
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
IMPORT int sendto(Socket,const void*,int,int,const Address*,int);
IMPORT int recvfrom(Socket,void*,int,int,Address*,int*);
IMPORT int WSASend(Socket,Buffer*,u32,u32*,u32,void*,void*);
IMPORT int WSARecv(Socket,Buffer*,u32,u32*,u32*,void*,void*);
IMPORT int WSASendTo(Socket,Buffer*,u32,u32*,u32,const Address*,int,void*,void*);
IMPORT int WSARecvFrom(Socket,Buffer*,u32,u32*,u32*,Address*,int*,void*,void*);
IMPORT int shutdown(Socket,int);
IMPORT u16 htons(u16);
IMPORT u16 ntohs(u16);
IMPORT u32 htonl(u32);

#define BAD (~(Socket)0)
#define INVALID_PTR ((void*)BAD)
#define UDP() socket(2,2,17)
#define FIONBIO 0x8004667eu
#define FIONREAD 0x4004667fu
#define PEEK 2
#define WAITALL 8
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define TRY(x) do { u32 code_ = (x); if (code_) return code_; } while (0)
#define FAILED(x,e) CHECK((Socket)(x) == BAD && WSAGetLastError() == (e))
#define WRITE(p,n) CHECK(print_text((const char*)(p),(n)))
#define RECORD(x) do { \
    WSASetLastError(4242); \
    CHECK((Socket)(x) == BAD && error_count < sizeof errors / sizeof *errors); \
    errors[error_count++] = WSAGetLastError(); \
    CHECK(errors[error_count - 1] == GetLastError()); \
} while (0)

static const Timeout poll = {0,0};
static const u32 marker = 0xbaadbeef;
static const u16 server_port = 0x9234, a_port = 0x8142, b_port = 0xace1;
static u64 startup[51];
static u32 errors[96], error_count;
static u8 source[65536], output[65536];

static Address local(u16 port) {
    Address a = {2,htons(port),htonl(0x7f000001u),{0}};
    return a;
}

static int mode(Socket s, u32 nonblocking) {
    return ioctlsocket(s,FIONBIO,&nonblocking);
}

static int option(Socket s, int which) {
    int value = -1, size = 4;
    if (getsockopt(s,0xffff,which,&value,&size) || size != 4) return -1;
    return value;
}

static int available(Socket s, u32 expected) {
    u32 count = marker;
    return !ioctlsocket(s,FIONREAD,&count) && count == expected;
}

static int ready(Socket s, int reading) {
    Set set = {1,marker,{s,BAD,BAD}};
    int result = select(0,reading ? &set : 0,reading ? 0 : &set,0,&poll);
    if ((u32)result != set.count || set.padding != marker || set.items[1] != BAD ||
        __WSAFDIsSet(s,&set) != result) return -1;
    return result;
}

static u32 exports(void) {
    static const char* names[] = {"recvfrom","sendto","WSASendTo","WSARecvFrom","WSASend","WSARecv"};
    handle ws = GetModuleHandleW(W("WS2_32.dll")), kernel = GetModuleHandleW(W("kernel32.dll"));
    CHECK(ws && kernel);
    for (u32 i = 0; i < sizeof names / sizeof *names; ++i) {
        void* named = GetProcAddress(ws,names[i]);
        CHECK(named && !GetProcAddress(kernel,names[i]) && GetLastError() == 127);
        if (i < 2) CHECK(named == GetProcAddress(ws,(const char*)(u64)(17 + 3*i)));
    }
    return 0;
}

// Emit actual error codes. The expected table lives only in the Python oracle.
static u32 malformed(void) {
    Address server = local(server_port), from = local(a_port), zero = local(0);
    int n = 16;
    u32 flags = 0, count = marker;
    Buffer one = {1,marker,output}, broken[2] = {{1,marker,output},{1,marker,INVALID_PTR}};
    Socket a = UDP(), s = UDP();
    CHECK(a != BAD && s != BAD && !mode(s,1));
    RECORD(socket(2,2,6));
    RECORD(socket(2,2,222));
    RECORD(WSASocketA(2,2,17,0,1,1));
    RECORD(listen(s,4));
    RECORD(accept(s,0,0));
    RECORD(getsockname(s,&from,&n));
    RECORD(getpeername(s,&from,&n));
    RECORD(send(a,"x",1,0));
    RECORD(WSASend(a,&one,1,&count,0,0,0));
    RECORD(recvfrom(s,output,1,0,&from,&n));
    RECORD(WSARecv(s,&one,1,&count,&flags,0,0));
    RECORD(shutdown(s,0));
    RECORD(sendto(a,"x",1,0,0,0));
    RECORD(WSASendTo(a,&one,1,&count,0,0,0,0,0));
    RECORD(sendto(a,"x",1,0,INVALID_PTR,16));
    RECORD(sendto(a,"x",1,0,&server,15));
    RECORD(sendto(a,"x",1,0,&zero,16));
    zero.ip = 0;
    RECORD(sendto(a,"x",1,0,&zero,16));
    zero.family = 23;
    RECORD(WSASendTo(a,&one,1,&count,0,&zero,16,0,0));
    RECORD(sendto(a,0,1,0,&server,16));
    RECORD(sendto(a,"x",-1,0,&server,16));
    RECORD(sendto(a,"x",1,1,&server,16));
    RECORD(sendto(a,"x",1,PEEK,&server,16));
    RECORD(sendto(a,source,65508,0,&server,16));
    RECORD(getsockname(a,&from,&n));       // failed sends did not auto-bind
    CHECK(!bind(s,&server,16));
    RECORD(bind(a,&server,16));
    RECORD(recvfrom(s,output,1,0,0,0));
    RECORD(recvfrom(s,output,-1,0,0,0));
    RECORD(recvfrom(s,output,1,WAITALL,0,0));
    RECORD(recvfrom(s,output,1,1,0,0));
    RECORD(recvfrom(s,output,1,4,0,0));
    RECORD(recvfrom(s,0,1,0,0,0));
    RECORD(recvfrom(s,output,1,0,&from,0));
    n = 15;
    RECORD(recvfrom(s,output,1,0,&from,&n));
    CHECK(n == 15);
    n = 16;
    RECORD(recvfrom(s,output,1,0,INVALID_PTR,&n));
    RECORD(WSASendTo(a,0,1,&count,0,&server,16,0,0));
    RECORD(WSASendTo(a,&one,0,&count,0,&server,16,0,0));
    RECORD(WSASendTo(a,&one,~0u,&count,0,&server,16,0,0));
    RECORD(WSASendTo(a,INVALID_PTR,1,&count,0,&server,16,0,0));
    RECORD(WSASendTo(a,&one,1,0,0,&server,16,0,0));
    RECORD(WSASendTo(a,&one,1,INVALID_PTR,0,&server,16,0,0));
    RECORD(WSASendTo(a,&one,1,&count,0,&server,16,&one,0));
    RECORD(WSASendTo(a,&one,1,&count,0,&server,16,0,&one));
    RECORD(WSASendTo(a,&one,1,&count,0x8000,&server,16,0,0));
    RECORD(WSASendTo(a,broken,2,&count,0,&server,16,0,0));
    Buffer huge[2] = {{0xffffffffu,marker,source},{2,marker,source}};
    RECORD(WSASendTo(a,huge,2,&count,0,&server,16,0,0));
    CHECK(!ready(s,1) && count == marker);
    CHECK(sendto(a,"safe",4,0,&server,16) == 4);
    output[0] = 0x5c;
    RECORD(WSARecvFrom(s,broken,2,&count,&flags,&from,&n,0,0));
    RECORD(WSARecvFrom(s,&one,1,0,&flags,&from,&n,0,0));
    RECORD(WSARecvFrom(s,&one,1,&count,0,&from,&n,0,0));
    RECORD(WSARecvFrom(s,&one,1,&count,&flags,&from,INVALID_PTR,0,0));
    RECORD(WSARecvFrom(s,&one,1,&count,&flags,&from,&n,&one,0));
    RECORD(WSARecvFrom(s,&one,1,&count,&flags,&from,&n,0,&one));
    RECORD(WSARecv(s,&one,0,&count,&flags,0,0));
    RECORD(WSARecv(s,&one,~0u,&count,&flags,0,0));
    RECORD(WSARecv(s,INVALID_PTR,1,&count,&flags,0,0));
    CHECK(output[0] == 0x5c && count == marker && !flags && n == 16 && from.port == htons(a_port));
    CHECK(available(s,4) && recvfrom(s,output,4,0,0,0) == 4);
    RECORD(shutdown(a,3));
    CHECK(!closesocket(s));
    RECORD(WSARecvFrom(s,&one,1,&count,&flags,&from,&n,0,0));
    RECORD(sendto(s,"x",1,0,&server,16));
    CHECK(!WSACleanup());
    RECORD(recvfrom(a,output,1,0,0,0));
    RECORD(WSASend(a,&one,1,&count,0,0,0));
    CHECK(!WSAStartup(0x202,startup));
    RECORD(closesocket(a));
    WRITE(errors,error_count*4);
    WRITE(output,4);
    return 0;
}

static u32 packets(void) {
    static const u8 first[] = {0,0xff,'a',0x80,'z',0,1,2};
    Address server = local(server_port), addr = local(a_port), from, auto_addr;
    Socket s = WSASocketW(2,2,0,0,0,0x81), a = WSASocketA(2,2,17,0,0,0), b = socket(2,2,0);
    CHECK(s != BAD && a != BAD && b != BAD);
    CHECK(option(s,0x1008) == 2 && !option(a,2) && !option(b,0x1007));
    CHECK(option(s,0x2003) == 65507 && option(s,0x1002) == 65536);
    CHECK(!bind(s,&server,16) && !bind(a,&addr,16) && !mode(s,1));
    CHECK(!ready(s,1) && ready(a,0) == 1 && !ready(a,1));
    CHECK(sendto(a,first,sizeof first,4,&server,16) == sizeof first);
    CHECK(sendto(b,"abc",3,0,&server,16) == 3);        // implicit bind
    int n = 16;
    CHECK(!getsockname(b,&auto_addr,&n) && n == 16 && ntohs(auto_addr.port) >= 49152);
    CHECK(auto_addr.family == 2 && !auto_addr.ip);    // unconnected implicit local address
    CHECK(sendto(a,0,0,0,&server,16) == 0);
    CHECK(available(s,11));                             // total bytes, three packets
    Set rd = {3,marker,{a,s,b}}, wr = {2,marker,{s,a}}, ex = {1,marker,{s}};
    CHECK(select(0,&rd,&wr,&ex,&poll) == 3);
    CHECK(rd.count == 1 && rd.items[0] == s && rd.padding == marker && !ex.count);
    CHECK(wr.count == 2 && wr.items[0] == s && wr.items[1] == a);
    n = 32;
    FAILED(recvfrom(s,output,3,PEEK,&from,&n),10040);
    CHECK(n == 16 && available(s,11));
    WRITE(&from,16);
    WRITE(output,3);
    CHECK(recvfrom(s,output,32,PEEK,&from,&n) == 8 && available(s,11));
    WRITE(output,8);
    CHECK(recv(s,output,32,0) == 8 && available(s,3));
    WRITE(output,8);
    CHECK(recvfrom(s,output,32,0,&from,&n) == 3 && n == 16);
    CHECK(from.port == auto_addr.port && from.family == 2 && from.ip == server.ip);
    WRITE(output,3);
    CHECK(sendto(s,"reply",5,0,&from,n) == 5);
    CHECK(recvfrom(b,output,32,0,&from,&n) == 5);
    WRITE(&from,16);
    WRITE(output,5);
    CHECK(available(s,0) && ready(s,1) == 1);          // empty packet, not EOF
    CHECK(!recvfrom(s,0,0,PEEK,&from,&n) && ready(s,1) == 1);
    WRITE(&from,16);
    CHECK(!recvfrom(s,output,1,0,0,INVALID_PTR) && !ready(s,1));
    CHECK(sendto(a,"truncate",8,0,&server,16) == 8);
    CHECK(sendto(a,"tail",4,0,&server,16) == 4);
    FAILED(recvfrom(s,output,4,0,&from,&n),10040);
    WRITE(output,4);
    CHECK(available(s,4) && recvfrom(s,output,32,0,0,0) == 4);
    WRITE(output,4);
    CHECK(sendto(a,"x",1,0,&server,16) == 1);
    FAILED(recv(s,0,0,0),10040);
    FAILED(recvfrom(s,output,1,0,0,0),10035);
    CHECK(!closesocket(b) && !closesocket(a) && !closesocket(s));
    return 0;
}

static u32 peers(void) {
    Address server = local(server_port), left = local(a_port), right = local(b_port), out;
    Socket s = UDP(), a = UDP(), b = UDP();
    int n = 16;
    CHECK(s != BAD && a != BAD && b != BAD);
    CHECK(!bind(s,&server,16) && !mode(s,1) && !connect(s,&left,16));
    CHECK(send(s,"absent",6,0) == 6);                 // no receiver, no host ICMP
    CHECK(!bind(a,&left,16) && !bind(b,&right,16) && !ready(a,1));
    CHECK(!connect(a,&server,16) && !connect(b,&server,16));
    CHECK(send(b,"filtered",8,0) == 8 && !ready(s,1));
    CHECK(send(a,"first",5,0) == 5 && !connect(s,&left,16)); // same peer keeps data
    CHECK(recv(s,output,16,0) == 5);
    WRITE(output,5);
    CHECK(sendto(s,"other",5,0,&right,16) == 5);
    CHECK(sendto(s,"default",7,0,0,0) == 7);
    CHECK(recv(b,output,16,0) == 5 && recv(a,output + 5,16,0) == 7);
    WRITE(output,12);
    CHECK(!getpeername(s,&out,&n) && n == 16);
    WRITE(&out,16);
    CHECK(send(a,"old",3,0) == 3 && available(s,3));
    CHECK(!connect(s,&right,16) && !ready(s,1) && available(s,0));
    CHECK(!getpeername(s,&out,&n));
    WRITE(&out,16);
    CHECK(send(a,"bad",3,0) == 3 && send(b,"new",3,0) == 3);
    CHECK(recv(s,output,8,0) == 3 && !ready(s,1));
    WRITE(output,3);
    Address clear = {2,0,0,{0}};
    CHECK(!connect(s,&clear,16));
    FAILED(getpeername(s,&out,&n),10057);
    FAILED(send(s,"?",1,0),10057);
    FAILED(recv(s,output,1,0),10057);
    CHECK(send(a,"ok",2,0) == 2 && recvfrom(s,output,16,0,&out,&n) == 2);
    WRITE(&out,16);
    WRITE(output,2);
    CHECK(!connect(s,&left,16) && !shutdown(s,1) && !ready(s,0));
    FAILED(send(s,"?",1,0),10058);
    FAILED(sendto(s,"?",1,0,&right,16),10058);
    CHECK(send(a,"r",1,0) == 1 && recv(s,output,2,0) == 1);
    WRITE(output,1);
    CHECK(!shutdown(s,0) && send(a,"?",1,0) == 1 && available(s,1));
    FAILED(recvfrom(s,output,1,0,0,0),10058);
    CHECK(!closesocket(s));
    s = UDP();
    CHECK(s != BAD && !bind(s,&server,16) && !ready(s,1));
    CHECK(send(a,"rebound",7,0) == 7 && recvfrom(s,output,32,0,0,0) == 7);
    WRITE(output,7);
    CHECK(!closesocket(s) && !closesocket(a) && !closesocket(b));
    return 0;
}

static u32 scatter(void) {
    Address server = local(server_port), client = local(a_port), from;
    Socket s = UDP(), a = UDP();
    CHECK(s != BAD && a != BAD && !bind(s,&server,16) && !bind(a,&client,16));
    CHECK(!mode(s,1) && !connect(a,&server,16));
    Buffer parts[] = {{2,marker,"\xff\0"},{0,marker,INVALID_PTR},{3,0,"abc"},{2,marker,"\x80!"}};
    Buffer slots[] = {{2,marker,output + 8},{0,marker,0},{1,marker,output},{5,marker,output + 3}};
    u32 count = marker, flags = PEEK;
    int n = 18;
    for (u32 i = 0; i < 12; ++i) output[i] = 0x55;
    CHECK(!WSASendTo(a,parts,4,&count,4,&server,16,0,0) && count == 7);
    CHECK(!WSASend(a,parts + 1,3,&count,0,0,0) && count == 5 && available(s,12));
    CHECK(!WSARecvFrom(s,slots,4,&count,&flags,&from,&n,0,0) && count == 7);
    CHECK(n == 16 && !flags && available(s,12));
    WRITE(&from,16);
    WRITE(output,12);                                  // check untouched holes and padding
    CHECK(!WSARecv(s,slots,4,&count,&flags,0,0) && count == 7 && !flags);
    WRITE(output,12);
    FAILED(WSARecvFrom(s,slots,3,&count,&flags,&from,&n,0,0),10040);
    CHECK(count == 3 && !flags && !ready(s,1));
    WRITE(output,12);
    CHECK(!WSASendTo(a,parts + 1,1,&count,0,0,0,0,0) && !count && ready(s,1) == 1);
    CHECK(!WSARecvFrom(s,slots + 1,1,&count,&flags,0,0,0,0) && !count && !ready(s,1));
    CHECK(!connect(s,&client,16) && !WSASend(s,parts,4,&count,0,0,0) && count == 7);
    CHECK(!WSARecv(a,slots,4,&count,&flags,0,0) && count == 7 && !flags);
    WRITE(output,12);

    // TCP and UDP can use the same local port. The stream variants ignore
    // address arguments, retain excess bytes, and accept a short write.
    Socket l = socket(2,1,6), c = socket(2,1,0);
    CHECK(l != BAD && c != BAD && !bind(l,&server,16) && !listen(l,1));
    CHECK(!bind(c,&client,16) && !connect(c,&server,16));
    Socket peer = accept(l,0,0);
    CHECK(peer != BAD && !closesocket(l));
    CHECK(!WSASendTo(c,parts,4,&count,0,INVALID_PTR,-1,0,0) && count == 7);
    CHECK(!WSARecvFrom(peer,slots,3,&count,&flags,INVALID_PTR,INVALID_PTR,0,0));
    CHECK(count == 3 && available(peer,4) && !flags);
    WRITE(output,12);
    CHECK(sendto(c,"1",1,0,INVALID_PTR,-1) == 1);
    CHECK(recvfrom(peer,output,5,0,INVALID_PTR,INVALID_PTR) == 5);
    WRITE(output,5);
    CHECK(!mode(c,1) && send(c,source,65533,0) == 65533);
    // Just the first span fits. An inaccessible second span must still
    // reject the call before the three available bytes can be published.
    Buffer broken[] = {{3,marker,"bad"},{1,0,INVALID_PTR}};
    count = marker;
    FAILED(WSASend(c,broken,2,&count,0,0,0),10014);
    CHECK(count == marker && available(peer,65533));
    FAILED(WSASend(c,parts,4,&count,0,&from,0),10045);
    FAILED(WSARecv(peer,slots,4,&count,&flags,0,&from),10045);
    CHECK(!WSASend(c,parts,4,&count,0,0,0) && count == 3);
    FAILED(WSASend(c,parts,4,&count,0,0,0),10035);
    CHECK(recv(peer,output,65533,WAITALL) == 65533);
    flags = WAITALL;
    CHECK(!WSARecv(peer,slots,3,&count,&flags,0,0) && count == 3 && !flags);
    WRITE(output + 8,2);
    WRITE(output,1);
    CHECK(!shutdown(c,1) && !WSARecv(peer,slots,4,&count,&flags,0,0) && !count);
    CHECK(!closesocket(c) && !closesocket(peer) && !closesocket(a) && !closesocket(s));
    return 0;
}

static u32 page_edges(void) {
    Address server = local(server_port), client = local(a_port), from = local(b_port);
    Socket s = UDP(), a = UDP();
    CHECK(s != BAD && a != BAD && !bind(s,&server,16) && !bind(a,&client,16));
    CHECK(!mode(s,1) && !connect(a,&server,16));
    u8* pages = VirtualAlloc(0,8192,MEM_RESERVE | MEM_COMMIT,PAGE_READWRITE);
    CHECK(pages);
    u32 old, count = marker, flags = 0;
    int n = 16;
    Buffer* end = (Buffer*)(pages + 4080);
    end->data = output;
    end->padding = marker;
    end->len = 2;
    u32* readonly = (u32*)(pages + 4096);
    readonly[0] = 0;
    readonly[1] = 16;
    CHECK(VirtualProtect(pages + 4096,4096,PAGE_READONLY,&old));
    FAILED(WSASend(a,end,1,readonly,0,0,0),10014);
    CHECK(!ready(s,1) && send(a,"PAGE",4,0) == 4);
    output[0] = 0x5c;
    Buffer ranges[] = {{2,marker,output},{2,marker,pages + 4095}};
    FAILED(WSARecvFrom(s,ranges,2,&count,&flags,&from,&n,0,0),10014);
    FAILED(WSARecv(s,end,1,readonly,&flags,0,0),10014);
    FAILED(WSARecv(s,end,1,&count,readonly,0,0),10014);
    FAILED(recvfrom(s,output,4,0,&from,(int*)(readonly + 1)),10014);
    FAILED(recvfrom(s,output,4,0,(Address*)(pages + 4088),&n),10014);
    CHECK(count == marker && !flags && n == 16 && from.port == htons(b_port));
    CHECK(output[0] == 0x5c && available(s,4));
    CHECK(VirtualProtect(pages + 4096,4096,1,&old));     // PAGE_NOACCESS
    FAILED(WSASend(a,end,2,&count,0,0,0),10014);
    FAILED(WSASend(a,ranges,2,&count,0,0,0),10014);
    FAILED(WSARecv(s,end,2,&count,&flags,0,0),10014);
    CHECK(count == marker && !flags && output[0] == 0x5c && available(s,4));
    end->len = 4;
    CHECK(!WSARecvFrom(s,end,1,&count,&flags,&from,&n,0,0) && count == 4 && !ready(s,1));
    WRITE(&from,16);
    WRITE(output,4);
    static Buffer many[65];
    many[63].len = 4;
    many[63].data = "edge";
    FAILED(WSASend(a,many,65,&count,0,0,0),10022);
    CHECK(!ready(s,1) && !WSASend(a,many,64,&count,0,0,0) && count == 4);
    many[63].data = output;
    FAILED(WSARecv(s,many,65,&count,&flags,0,0),10022);
    CHECK(!WSARecv(s,many,64,&count,&flags,0,0) && count == 4 && !ready(s,1));
    WRITE(output,4);
    CHECK(VirtualFree(pages,0,MEM_RELEASE) && !closesocket(a) && !closesocket(s));
    return 0;
}

// The private transport limits both payload bytes and packet slots. A send
// must fit in full, even if the remaining space could hold its first WSABUF.
static u32 capacity(void) {
    Address server = local(server_port), client = local(a_port), from;
    Socket s = UDP(), a = UDP();
    CHECK(s != BAD && a != BAD && !bind(s,&server,16) && !bind(a,&client,16));
    CHECK(!connect(a,&server,16) && !mode(a,1) && !mode(s,1));
    for (u32 i = 0; i < sizeof source; ++i) source[i] = (u8)(17*i + 29*(i >> 8) + 157);
    Buffer parts[] = {{4095,marker,source},{61412,marker,source + 4095},{1,0,source + 65507}};
    Buffer slots[] = {{1,marker,output},{65506,0,output + 1}};
    u32 count = marker, flags = 0;
    int n = 16;
    FAILED(WSASend(a,parts,3,&count,0,0,0),10040);
    CHECK(!ready(s,1) && !WSASend(a,parts,2,&count,0,0,0) && count == 65507);
    FAILED(send(a,source,30,0),10035);
    CHECK(available(s,65507) && send(a,source + 65507,29,0) == 29);
    CHECK(available(s,65536) && !ready(a,0));
    FAILED(WSASendTo(a,parts,2,&count,0,&server,16,0,0),10035);
    CHECK(!WSARecvFrom(s,slots,2,&count,&flags,&from,&n,0,0) && count == 65507);
    CHECK(ready(a,0) == 1 && available(s,29) && recv(s,output + count,29,0) == 29);
    WRITE(&from,16);
    WRITE(output,sizeof output);
    for (u32 i = 0; i < 256; ++i) CHECK(send(a,0,0,0) == 0);
    CHECK(available(s,0) && ready(s,1) == 1 && !ready(a,0));
    FAILED(send(a,0,0,0),10035);
    CHECK(!recv(s,0,0,0) && ready(a,0) == 1 && send(a,"!",1,0) == 1);
    for (u32 i = 1; i < 256; ++i) CHECK(recv(s,output,1,0) == 0);
    CHECK(recv(s,output,1,0) == 1 && !ready(s,1));
    WRITE(output,1);
    CHECK(!closesocket(a) && !closesocket(s));
    return 0;
}

enum { FROM, VECTOR_FROM, VECTOR_READ, POLL_READ, VECTOR_TO, VECTOR_WRITE };
typedef struct {
    Socket s;
    handle started, thread;
    u32 operation, count, flags, error;
    int result, n;
    Address address;
    u8 data[8];
} Task;

static u32 worker(void* arg) {
    Task* t = arg;
    Buffer slots[] = {{1,marker,t->data},{7,0,t->data + 1}};
    Buffer parts[] = {{1,marker,"!"},{2,0,"??"}};
    Set rd = {1,marker,{t->s,BAD,BAD}};
    t->n = 16;
    t->count = marker;
    t->flags = 0;
    t->address = local(server_port);
    CHECK(SetEvent(t->started));
    WSASetLastError(4242);
    switch (t->operation) {
    case FROM: t->result = recvfrom(t->s,t->data,8,0,&t->address,&t->n); break;
    case VECTOR_FROM:
        t->result = WSARecvFrom(t->s,slots,2,&t->count,&t->flags,&t->address,&t->n,0,0);
        break;
    case VECTOR_READ: t->result = WSARecv(t->s,slots,2,&t->count,&t->flags,0,0); break;
    case POLL_READ: t->result = select(0,&rd,0,0,0); break;
    case VECTOR_TO: t->result = WSASendTo(t->s,parts,2,&t->count,0,&t->address,16,0,0); break;
    case VECTOR_WRITE: t->result = WSASend(t->s,parts,2,&t->count,0,0,0); break;
    default: return __LINE__;
    }
    t->error = WSAGetLastError();
    if (t->operation == POLL_READ && t->result == 1)
        CHECK(rd.count == 1 && rd.items[0] == t->s);
    return 0;
}

static u32 begin(Task* t, u32 operation, Socket s) {
    t->operation = operation;
    t->s = s;
    t->started = CreateEventW(0,0,0,0);
    CHECK(t->started);
    t->thread = CreateThread(0,0,worker,t,0,0);
    CHECK(t->thread && !WaitForSingleObject(t->started,3000));
    CHECK(WaitForSingleObject(t->thread,10) == 258);
    return 0;
}

static u32 finish(Task* t) {
    u32 code;
    CHECK(!WaitForSingleObject(t->thread,3000));
    CHECK(GetExitCodeThread(t->thread,&code) && !code);
    CHECK(CloseHandle(t->started) && CloseHandle(t->thread));
    return 0;
}

static u32 threaded(void) {
    Address server = local(server_port), client = local(a_port);
    Socket s = UDP(), a = UDP();
    Task task;
    CHECK(s != BAD && a != BAD && !bind(s,&server,16) && !bind(a,&client,16));
    CHECK(!connect(a,&server,16));
    TRY(begin(&task,POLL_READ,s));
    CHECK(!send(a,0,0,0));
    TRY(finish(&task));
    CHECK(task.result == 1 && !recv(s,output,4,0));
    TRY(begin(&task,FROM,s));
    CHECK(send(a,"abc",3,0) == 3);
    TRY(finish(&task));
    CHECK(task.result == 3 && task.n == 16);
    WRITE(&task.address,16);
    WRITE(task.data,3);
    TRY(begin(&task,VECTOR_FROM,s));
    CHECK(send(a,"defg",4,0) == 4);
    TRY(finish(&task));
    CHECK(!task.result && task.count == 4 && !task.flags && task.n == 16);
    WRITE(&task.address,16);
    WRITE(task.data,4);
    for (u32 op = VECTOR_TO; op <= VECTOR_WRITE; ++op) {
        CHECK(send(a,source,65507,0) == 65507 && send(a,source,29,0) == 29);
        TRY(begin(&task,op,a));
        CHECK(recv(s,output,65536,0) == 65507);
        TRY(finish(&task));
        CHECK(!task.result && task.count == 3 && recv(s,output,32,0) == 29);
        CHECK(recv(s,output,4,0) == 3);
        WRITE(output,3);
    }
    TRY(begin(&task,VECTOR_READ,s));
    CHECK(!mode(s,1));
    TRY(finish(&task));
    CHECK(task.result == -1 && !mode(s,0));
    WRITE(&task.error,4);
    TRY(begin(&task,FROM,s));
    WSASetLastError(777);
    CHECK(!closesocket(s));
    TRY(finish(&task));
    CHECK(task.result == -1 && WSAGetLastError() == 777 && !closesocket(a));
    WRITE(&task.error,4);
    return 0;
}

static u32 cancel(u32 exiting) {
    Address server = local(server_port), client = local(a_port);
    Socket s = UDP(), a = UDP();
    Task tasks[4];
    CHECK(s != BAD && a != BAD && !bind(s,&server,16) && !bind(a,&client,16));
    CHECK(!connect(a,&server,16) && !WSAStartup(0x202,startup));
    CHECK(send(a,source,65507,0) == 65507 && send(a,source,29,0) == 29);
    TRY(begin(&tasks[0],FROM,a));
    TRY(begin(&tasks[1],VECTOR_FROM,a));
    TRY(begin(&tasks[2],POLL_READ,a));
    TRY(begin(&tasks[3],VECTOR_TO,a));
    CHECK(!WSACleanup());
    for (u32 i = 0; i < 4; ++i) CHECK(WaitForSingleObject(tasks[i].thread,5) == 258);
    if (exiting) {
        WRITE("exit",4);
        ExitProcess(0);
    }
    CHECK(!WSACleanup() && !WSAStartup(0x202,startup));
    FAILED(closesocket(a),10038);
    Socket fresh = UDP();
    CHECK(fresh != BAD && fresh != s && !bind(fresh,&server,16) && !ready(fresh,1));
    for (u32 i = 0; i < 4; ++i) {
        TRY(finish(&tasks[i]));
        CHECK(tasks[i].result == -1);
        WRITE(&tasks[i].error,4);
    }
    CHECK(!closesocket(fresh));
    return 0;
}

u32 entry(u32 tag, u32 phase) {
    CHECK(tag == 0x5a17da7a);
    CHECK(!WSAStartup(0x202,startup));
    const u8* status = (const u8*)startup + 273;
    CHECK(status[0] == 'P' && status[1] == 'r' && status[2] == 'i');
    switch (phase) {
    case 0: TRY(exports()); TRY(malformed()); break;
    case 1: TRY(packets()); break;
    case 2: TRY(peers()); break;
    case 3: TRY(scatter()); break;
    case 4: TRY(page_edges()); break;
    case 5: TRY(capacity()); break;
    case 6: TRY(threaded()); break;
    case 7: case 8: TRY(cancel(phase == 8)); break;
    default: return __LINE__;
    }
    CHECK(!WSACleanup());
    FAILED(socket(2,2,17),10093);
    return 0;
}
