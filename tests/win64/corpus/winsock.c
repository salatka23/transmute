// Version negotiation, startup ownership and byte-order conversion do not
// require any network adapter or connection.
#include "compat.h"
typedef struct {
    unsigned short version, highest, sockets, udp;
    char* vendor;
    char description[257], status[129];
} SocketData;
typedef int (*Startup)(unsigned short, SocketData*);
typedef int (*Cleanup)(void);
typedef int (*Last)(void);
typedef void (*SetLast)(int);
typedef DWORD (*Swap)(DWORD);
_Static_assert(sizeof(SocketData)==408, "Win64 WSADATA layout");

int main(void) {
    HMODULE ws = LoadLibraryA("ws2_32.dll");
    if (!ws) return 21;
    Startup startup = (Startup)GetProcAddress(ws, "WSAStartup");
    Cleanup cleanup = (Cleanup)GetProcAddress(ws, "WSACleanup");
    Last last = (Last)GetProcAddress(ws, "WSAGetLastError");
    SetLast set = (SetLast)GetProcAddress(ws, "WSASetLastError");
    if (!startup || !cleanup || !last || !set) return 22;
    if (cleanup() != -1 || last() != 10093) return 23;
    SocketData info;
    memset(&info, 0xab, sizeof info);
    if (startup(0,&info) != 10092 || info.version != 0xabab) return 24;
    if (startup(0x202,NULL) != 10014 || cleanup() != -1 || last() != 10093) return 25;
    if (startup(0x202,&info) || info.version != 0x202 || info.highest != 0x202 ||
        info.vendor || !info.description[0] || !info.status[0]) return 26;
    Startup by_ordinal = (Startup)GetProcAddress(ws, MAKEINTRESOURCEA(115));
    if (!by_ordinal || by_ordinal(0x101,&info) || info.version != 0x101 || info.highest != 0x202) return 27;
    set(10035);
    if (last() != 10035 || GetLastError() != 10035) return 28;
    Swap hton = (Swap)GetProcAddress(ws, "htonl");
    Swap ntoh = (Swap)GetProcAddress(ws, "ntohl");
    if (!hton || !ntoh || hton(0x1234abcdul) != 0xcdab3412ul || ntoh(0xcdab3412ul) != 0x1234abcdul) return 29;
    if (cleanup() || cleanup() || cleanup() != -1 || last() != 10093) return 30;
    printf("WSA version=%04x highest=%04x last=%d\n",info.version,info.highest,last());
    return 0;
}
