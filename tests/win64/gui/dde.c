// DDEML inside one process: a server instance registers a service and a
// client instance converses with it through execute, request, poke and
// advise transactions. Services outside the process are not reachable.
#include "api.h"

typedef u64 (__stdcall *dde_callback)(u32, u32, handle, handle, handle, handle, u64, u64);

IMPORT u32 DdeInitializeW(u32*, dde_callback, u32, u32);
IMPORT int DdeUninitialize(u32);
IMPORT handle DdeCreateStringHandleW(u32, const u16*, int);
IMPORT int DdeFreeStringHandle(u32, handle);
IMPORT u32 DdeQueryStringW(u32, handle, u16*, u32, int);
IMPORT int DdeCmpStringHandles(handle, handle);
IMPORT handle DdeCreateDataHandle(u32, const void*, u32, u32, handle, u32, u32);
IMPORT u32 DdeGetData(handle, void*, u32, u32);
IMPORT int DdeFreeDataHandle(handle);
IMPORT u32 DdeGetLastError(u32);
IMPORT handle DdeNameService(u32, handle, handle, u32);
IMPORT handle DdeConnect(u32, handle, handle, void*);
IMPORT int DdeDisconnect(handle);
IMPORT handle DdeClientTransaction(const void*, u32, handle, handle, u32, u32, u32, u32*);
IMPORT int DdePostAdvise(u32, handle, handle);
IMPORT u64 PackDDElParam(u32, u64, u64);
IMPORT int UnpackDDElParam(u32, u64, u64*, u64*);
IMPORT u64 ReuseDDElParam(u64, u32, u32, u64, u64);
IMPORT int FreeDDElParam(u32, u64);

#define CF_TEXT 1
static u32 server, client;
static handle topic, item;
static char executed[32];
static char poked[16];
static int connects, confirms, disconnects, advises, advise_data, registrations;
static int ticks = 7;

static u64 __stdcall serve(u32 type, u32 format, handle conv, handle hsz1, handle hsz2, handle data, u64 one, u64 two) {
    (void)format; (void)conv; (void)hsz2; (void)one; (void)two;
    switch (type) {
    case 0x1062: ++connects; return DdeCmpStringHandles(hsz1, topic) == 0; // XTYP_CONNECT
    case 0x8072: ++confirms; return 0;
    case 0x80c2: ++disconnects; return 0;
    case 0x4050: DdeGetData(data, executed, sizeof(executed), 0); return 0x8000; // XTYP_EXECUTE: DDE_FACK
    case 0x4090: DdeGetData(data, poked, sizeof(poked), 0); return 0x8000; // XTYP_POKE
    case 0x20b0: { // XTYP_REQUEST
        if (DdeCmpStringHandles(hsz2, item)) return 0;
        static const char answer[] = "42";
        return (u64)DdeCreateDataHandle(server, answer, sizeof(answer), 0, item, CF_TEXT, 0);
    }
    case 0x1030: ++advises; return 1; // XTYP_ADVSTART
    case 0x2022: { // XTYP_ADVREQ
        char value[2] = {(char)('0' + ticks), 0};
        return (u64)DdeCreateDataHandle(server, value, 2, 0, item, CF_TEXT, 0);
    }
    }
    return 0;
}
static char advised[4];
static u64 __stdcall listen(u32 type, u32 format, handle conv, handle hsz1, handle hsz2, handle data, u64 one, u64 two) {
    (void)format; (void)conv; (void)hsz1; (void)hsz2; (void)one; (void)two;
    if (type == 0x80a2) ++registrations; // XTYP_REGISTER
    if (type == 0x4010) { ++advise_data; DdeGetData(data, advised, sizeof(advised), 0); return 0x8000; } // XTYP_ADVDATA
    return 0;
}

static const u16 service_name[] = {'S', 'r', 'v', 0};
static const u16 service_upper[] = {'S', 'R', 'V', 0};
static const u16 topic_name[] = {'S', 'y', 's', 't', 'e', 'm', 0};
static const u16 item_name[] = {'V', 'a', 'l', 'u', 'e', 0};
static const u16 nobody[] = {'N', 'o', 'b', 'o', 'd', 'y', 0};

int entry(void) {
    if (DdeInitializeW(&server, serve, 0, 0) || !server) return 1;
    if (DdeInitializeW(&client, listen, 0, 0) || !client || client == server) return 2;
    handle service = DdeCreateStringHandleW(server, service_name, 1200);
    topic = DdeCreateStringHandleW(server, topic_name, 1200);
    item = DdeCreateStringHandleW(server, item_name, 1200);
    if (!service || !topic || !item || DdeCreateStringHandleW(client, service_upper, 1200) != service) return 3;
    DdeFreeStringHandle(client, service); // the duplicate reference
    u16 text[8];
    if (DdeQueryStringW(server, topic, 0, 0, 1200) != 6 || DdeQueryStringW(server, topic, text, 4, 1200) != 3 ||
        text[0] != 'S' || text[3]) return 4;

    // No process offers this service.
    handle missing = DdeCreateStringHandleW(client, nobody, 1200);
    if (DdeConnect(client, missing, topic, 0) || DdeGetLastError(client) != 0x400a || DdeGetLastError(client)) return 5;
    if (!DdeNameService(server, service, 0, 1) || registrations != 1) return 6;

    handle conv = DdeConnect(client, service, topic, 0);
    if (!conv || connects != 1 || confirms != 1) return 7;
    if (DdeConnect(client, service, item, 0) || connects != 2) return 8; // wrong topic refused

    static const char command[] = "[open(\"a.txt\")]";
    u32 status = 0;
    if (!DdeClientTransaction(command, sizeof(command), conv, 0, 0, 0x4050, 1000, &status) || status != 0x8000 ||
        executed[0] != '[' || executed[14] != ']') return 9;
    handle reply = DdeClientTransaction(0, 0, conv, item, CF_TEXT, 0x20b0, 1000, 0);
    char value[4] = {0};
    if (!reply || DdeGetData(reply, 0, 0, 0) != 3 || DdeGetData(reply, value, sizeof(value), 0) != 3 || value[0] != '4' ||
        !DdeFreeDataHandle(reply)) return 10;
    if (DdeClientTransaction(0, 0, conv, topic, CF_TEXT, 0x20b0, 1000, 0) || DdeGetLastError(client) != 0x4009) return 11;
    handle poke = DdeCreateDataHandle(client, "hi", 3, 0, item, CF_TEXT, 0);
    if (!DdeClientTransaction(poke, 0xffffffff, conv, item, CF_TEXT, 0x4090, 1000, 0) || poked[0] != 'h') return 12;
    if (DdeFreeDataHandle(poke)) return 13; // the system released it after the transaction

    // Advise links carry the server's data to the client.
    if (!DdeClientTransaction(0, 0, conv, item, CF_TEXT, 0x1030, 1000, 0) || advises != 1) return 14;
    ticks = 9;
    if (!DdePostAdvise(server, topic, item) || advise_data != 1 || advised[0] != '9') return 15;
    if (!DdeClientTransaction(0, 0, conv, item, CF_TEXT, 0x8040, 1000, 0)) return 16;
    if (!DdePostAdvise(server, topic, item) || advise_data != 1) return 17;
    if (DdeClientTransaction(command, sizeof(command), conv, 0, 0, 0x4050, 0xffffffff, 0)) return 18; // no async

    if (!DdeDisconnect(conv) || disconnects != 1 || DdeDisconnect(conv)) return 19;

    // lParam packing for raw DDE messages.
    u64 low = 0, high = 0;
    u64 packed = PackDDElParam(0x3e4, 0x8000, 0x1234); // WM_DDE_ACK
    if (!packed || !UnpackDDElParam(0x3e4, packed, &low, &high) || low != 0x8000 || high != 0x1234) return 20;
    u64 reused = ReuseDDElParam(packed, 0x3e4, 0x3e5, 7, 8);
    if (!UnpackDDElParam(0x3e5, reused, &low, &high) || low != 7 || high != 8 || !FreeDDElParam(0x3e5, reused)) return 21;
    if (UnpackDDElParam(0x3e5, reused, &low, &high)) return 22;
    if (!UnpackDDElParam(0x3e0, 0x00050003, &low, &high) || low != 3 || high != 5) return 23; // WM_DDE_INITIATE

    if (!DdeNameService(server, service, 0, 2) || !DdeFreeStringHandle(server, service)) return 24;
    if (!DdeUninitialize(client) || !DdeUninitialize(server) || DdeUninitialize(server)) return 25;
    return PRINT("GUI DDE OK\n") ? 0 : 26;
}
