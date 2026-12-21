// crypt32 certificates, names and stores (RFC 5280), DPAPI, an NTLM
// handshake with signing and sealing (MS-NLMP), and Winsock window
// notifications and message calls, as documented on Microsoft Learn.
#include "api.h"

typedef struct { u32 size; u8* data; } Blob;
typedef struct { u32 size, type; void* data; } SecBuffer;
typedef struct { u32 version, count; SecBuffer* buffers; } SecBufferDesc;
typedef struct { u64 lower, upper; } SecHandle;
typedef struct { u16 family, port; u32 address; u8 zero[8]; } SockAddr;
typedef struct { u32 length; char* data; } WsaBuf;
typedef struct { void* name; int name_length; WsaBuf* buffers; u32 count; WsaBuf control; u32 flags; } WsaMsg;
typedef struct { handle window; u32 message; u64 wparam, lparam; u32 time; int x, y; u32 private_data; } Msg;

IMPORT void Sleep(u32);
IMPORT void* LocalFree(void*);
IMPORT int CryptStringToBinaryA(const char*,u32,u32,u8*,u32*,u32*,u32*);
IMPORT const void* CertCreateCertificateContext(u32,const u8*,u32);
IMPORT int CertFreeCertificateContext(const void*);
IMPORT u32 CertGetNameStringW(const void*,u32,u32,void*,u16*,u32);
IMPORT handle CertOpenStore(const char*,u32,void*,u32,const void*);
IMPORT int CertCloseStore(handle,u32);
IMPORT int CertAddCertificateContextToStore(handle,const void*,u32,const void**);
IMPORT const void* CertFindCertificateInStore(handle,u32,u32,u32,const void*,const void*);
IMPORT int CryptVerifyCertificateSignature(void*,u32,const u8*,u32,void*);
IMPORT int CertStrToNameW(u32,const u16*,u32,void*,u8*,u32*,const u16**);
IMPORT u32 CertNameToStrW(u32,Blob*,u32,u16*,u32);
IMPORT int CryptProtectData(Blob*,const u16*,Blob*,void*,void*,u32,Blob*);
IMPORT int CryptUnprotectData(Blob*,u16**,Blob*,void*,void*,u32,Blob*);
IMPORT int AcquireCredentialsHandleW(const u16*,const u16*,u32,void*,void*,void*,void*,SecHandle*,u64*);
IMPORT int InitializeSecurityContextW(SecHandle*,SecHandle*,const u16*,u32,u32,u32,SecBufferDesc*,u32,SecHandle*,SecBufferDesc*,u32*,u64*);
IMPORT int AcceptSecurityContext(SecHandle*,SecHandle*,SecBufferDesc*,u32,u32,SecHandle*,SecBufferDesc*,u32*,u64*);
IMPORT int QueryContextAttributesW(SecHandle*,u32,void*);
IMPORT int MakeSignature(SecHandle*,u32,SecBufferDesc*,u32);
IMPORT int VerifySignature(SecHandle*,SecBufferDesc*,u32,u32*);
IMPORT int EncryptMessage(SecHandle*,u32,SecBufferDesc*,u32);
IMPORT int DecryptMessage(SecHandle*,SecBufferDesc*,u32,u32*);
IMPORT int DeleteSecurityContext(SecHandle*);
IMPORT int FreeCredentialsHandle(SecHandle*);
IMPORT int WSAStartup(u16,void*);
IMPORT int WSACleanup(void);
IMPORT int WSAGetLastError(void);
IMPORT u64 socket(int,int,int);
IMPORT int bind(u64,const SockAddr*,int);
IMPORT int listen(u64,int);
IMPORT int connect(u64,const SockAddr*,int);
IMPORT u64 accept(u64,SockAddr*,int*);
IMPORT int getsockname(u64,SockAddr*,int*);
IMPORT int send(u64,const char*,int,int);
IMPORT int closesocket(u64);
IMPORT int WSAAsyncSelect(u64,handle,u32,long);
IMPORT int WSAIoctl(u64,u32,void*,u32,void*,u32,u32*,void*,void*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,void*);
IMPORT int DestroyWindow(handle);
IMPORT int PeekMessageW(Msg*,handle,u32,u32,u32);

static const u8 certificate[] = {
0x30, 0x82, 0x02, 0x38, 0x30, 0x82, 0x01, 0xa1, 0xa0, 0x03, 0x02, 0x01, 0x02, 0x02, 0x14, 0x7e,
0xd3, 0xc1, 0x40, 0x6b, 0x47, 0xe4, 0x92, 0x99, 0xaa, 0xd7, 0x23, 0x21, 0xfa, 0xe9, 0x57, 0x2c,
0x32, 0x98, 0x49, 0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0b,
0x05, 0x00, 0x30, 0x2d, 0x31, 0x17, 0x30, 0x15, 0x06, 0x03, 0x55, 0x04, 0x03, 0x0c, 0x0e, 0x54,
0x72, 0x61, 0x6e, 0x73, 0x6d, 0x75, 0x74, 0x65, 0x20, 0x54, 0x65, 0x73, 0x74, 0x31, 0x12, 0x30,
0x10, 0x06, 0x03, 0x55, 0x04, 0x0a, 0x0c, 0x09, 0x54, 0x72, 0x61, 0x6e, 0x73, 0x6d, 0x75, 0x74,
0x65, 0x30, 0x20, 0x17, 0x0d, 0x32, 0x36, 0x31, 0x32, 0x32, 0x31, 0x32, 0x31, 0x30, 0x37, 0x32,
0x33, 0x5a, 0x18, 0x0f, 0x32, 0x31, 0x32, 0x36, 0x31, 0x31, 0x32, 0x37, 0x32, 0x31, 0x30, 0x37,
0x32, 0x33, 0x5a, 0x30, 0x2d, 0x31, 0x17, 0x30, 0x15, 0x06, 0x03, 0x55, 0x04, 0x03, 0x0c, 0x0e,
0x54, 0x72, 0x61, 0x6e, 0x73, 0x6d, 0x75, 0x74, 0x65, 0x20, 0x54, 0x65, 0x73, 0x74, 0x31, 0x12,
0x30, 0x10, 0x06, 0x03, 0x55, 0x04, 0x0a, 0x0c, 0x09, 0x54, 0x72, 0x61, 0x6e, 0x73, 0x6d, 0x75,
0x74, 0x65, 0x30, 0x81, 0x9f, 0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01,
0x01, 0x01, 0x05, 0x00, 0x03, 0x81, 0x8d, 0x00, 0x30, 0x81, 0x89, 0x02, 0x81, 0x81, 0x00, 0xbc,
0xf2, 0xe2, 0xaa, 0x85, 0xe5, 0xe4, 0xfd, 0x87, 0xf2, 0xc5, 0xb8, 0x0f, 0x2d, 0x96, 0xf5, 0x44,
0xeb, 0x31, 0x5e, 0xbd, 0xe3, 0xe4, 0x43, 0xe9, 0x8a, 0xce, 0x27, 0xa3, 0x40, 0xad, 0x2c, 0x84,
0x3c, 0xee, 0xe9, 0xaa, 0x0e, 0xaf, 0x6a, 0xfe, 0x83, 0xb9, 0xf3, 0xd6, 0x88, 0x06, 0xf9, 0x01,
0xd3, 0xee, 0xc9, 0x73, 0xf6, 0x30, 0xfc, 0x69, 0xfa, 0x56, 0x8e, 0x22, 0x94, 0xbb, 0xd8, 0x2e,
0x21, 0xf4, 0xcc, 0x06, 0x08, 0x9a, 0x3f, 0x09, 0x02, 0x01, 0xe0, 0x41, 0x1d, 0x21, 0x36, 0xd3,
0xf9, 0xec, 0xb7, 0x7c, 0x60, 0x99, 0x20, 0xf0, 0x4e, 0x74, 0x4f, 0x62, 0x9a, 0xb3, 0x6c, 0xcf,
0xae, 0x68, 0xac, 0x14, 0xa4, 0xe9, 0xb1, 0xd0, 0x5a, 0x86, 0x1e, 0xbf, 0xbf, 0x0a, 0x92, 0x48,
0xbb, 0xab, 0xd7, 0x59, 0x51, 0x78, 0x9f, 0x50, 0xb3, 0x00, 0xdb, 0x5e, 0x11, 0xba, 0x87, 0x02,
0x03, 0x01, 0x00, 0x01, 0xa3, 0x53, 0x30, 0x51, 0x30, 0x1d, 0x06, 0x03, 0x55, 0x1d, 0x0e, 0x04,
0x16, 0x04, 0x14, 0x40, 0xd6, 0x2b, 0xd5, 0x20, 0xff, 0x73, 0xda, 0x91, 0x9d, 0x1e, 0x05, 0x77,
0x81, 0xcb, 0x2f, 0xb8, 0x82, 0xb2, 0xce, 0x30, 0x1f, 0x06, 0x03, 0x55, 0x1d, 0x23, 0x04, 0x18,
0x30, 0x16, 0x80, 0x14, 0x40, 0xd6, 0x2b, 0xd5, 0x20, 0xff, 0x73, 0xda, 0x91, 0x9d, 0x1e, 0x05,
0x77, 0x81, 0xcb, 0x2f, 0xb8, 0x82, 0xb2, 0xce, 0x30, 0x0f, 0x06, 0x03, 0x55, 0x1d, 0x13, 0x01,
0x01, 0xff, 0x04, 0x05, 0x30, 0x03, 0x01, 0x01, 0xff, 0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48,
0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0b, 0x05, 0x00, 0x03, 0x81, 0x81, 0x00, 0x1b, 0x3c, 0x1c, 0x1f,
0x69, 0x2c, 0xba, 0x34, 0x30, 0xba, 0x96, 0x49, 0x59, 0xa2, 0x0b, 0x8f, 0x2f, 0x21, 0x7f, 0x4d,
0x69, 0x1a, 0x51, 0xaf, 0x9b, 0x35, 0x05, 0xa4, 0x70, 0x46, 0x38, 0xf1, 0xc4, 0x2a, 0xbf, 0x5f,
0x33, 0x80, 0x08, 0x93, 0x69, 0xc8, 0x91, 0xc2, 0x25, 0x78, 0x70, 0xa6, 0x02, 0xac, 0x29, 0xec,
0x38, 0x4e, 0xcd, 0x25, 0x2f, 0xac, 0xc9, 0xa8, 0x50, 0x05, 0x72, 0x9d, 0x2b, 0x26, 0x43, 0x68,
0x4c, 0x87, 0xac, 0xca, 0xf6, 0xdc, 0x7b, 0x4f, 0x1a, 0xbd, 0x06, 0xf4, 0x8e, 0x0d, 0xa6, 0xa7,
0x6c, 0x4c, 0x2c, 0x76, 0x00, 0x49, 0xc6, 0x26, 0x1c, 0x0b, 0x36, 0xca, 0xa0, 0x4d, 0x42, 0x72,
0xe6, 0x43, 0x0b, 0xc4, 0xde, 0xff, 0x68, 0x3a, 0x2b, 0x68, 0xa2, 0xb8, 0xaa, 0x7f, 0x79, 0x64,
0xd6, 0xac, 0x3a, 0xc5, 0x22, 0xe2, 0x18, 0x90, 0x7e, 0x81, 0x9c, 0x38

};
static const char pem_body[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIICODCCAaGgAwIBAgIUftPBQGtH5JKZqtcjIfrpVywymEkwDQYJKoZIhvcNAQEL\n"
    "BQAwLTEXMBUGA1UEAwwOVHJhbnNtdXRlIFRlc3QxEjAQBgNVBAoMCVRyYW5zbXV0\n"
    "ZTAgFw0yNjEyMjEyMTA3MjNaGA8yMTI2MTEyNzIxMDcyM1owLTEXMBUGA1UEAwwO\n"
    "VHJhbnNtdXRlIFRlc3QxEjAQBgNVBAoMCVRyYW5zbXV0ZTCBnzANBgkqhkiG9w0B\n"
    "AQEFAAOBjQAwgYkCgYEAvPLiqoXl5P2H8sW4Dy2W9UTrMV694+RD6YrOJ6NArSyE\n"
    "PO7pqg6vav6DufPWiAb5AdPuyXP2MPxp+laOIpS72C4h9MwGCJo/CQIB4EEdITbT\n"
    "+ey3fGCZIPBOdE9imrNsz65orBSk6bHQWoYev78Kkki7q9dZUXifULMA214RuocC\n"
    "AwEAAaNTMFEwHQYDVR0OBBYEFEDWK9Ug/3PakZ0eBXeByy+4grLOMB8GA1UdIwQY\n"
    "MBaAFEDWK9Ug/3PakZ0eBXeByy+4grLOMA8GA1UdEwEB/wQFMAMBAf8wDQYJKoZI\n"
    "hvcNAQELBQADgYEAGzwcH2ksujQwupZJWaILjy8hf01pGlGvmzUFpHBGOPHEKr9f\n"
    "M4AIk2nIkcIleHCmAqwp7DhOzSUvrMmoUAVynSsmQ2hMh6zK9tx7Txq9BvSODaan\n"
    "bEwsdgBJxiYcCzbKoE1CcuZDC8Te/2g6K2iiuKp/eWTWrDrFIuIYkH6BnDg=\n"
    "-----END CERTIFICATE-----\n";

static int same_bytes(const void* a, const void* b, u32 n) {
    const u8 *x = a, *y = b;
    for (u32 i = 0; i < n; ++i) if (x[i] != y[i]) return 0;
    return 1;
}
static int same_text(const u16* a, const u16* b) {
    for (; *a && *a == *b; ++a, ++b) {}
    return *a == *b;
}

static int certificates(void) {
    static u8 decoded[1024];
    u32 size = sizeof decoded;
    // CRYPT_STRING_BASE64HEADER
    if (!CryptStringToBinaryA(pem_body, 0, 0, decoded, &size, 0, 0)) return 1;
    if (size != sizeof certificate || !same_bytes(decoded, certificate, size)) return 2;
    const u8* context = CertCreateCertificateContext(1, certificate, sizeof certificate);
    if (!context) return 3;
    u16 name[64];
    // CERT_NAME_SIMPLE_DISPLAY_TYPE
    if (CertGetNameStringW(context, 4, 0, 0, name, 64) != 15 || !same_text(name, W("Transmute Test"))) return 4;
    // The self-signed certificate verifies with its own public key.
    const u8* info = *(const u8* const*)(context + 24);
    if (!CryptVerifyCertificateSignature(0, 1, certificate, sizeof certificate, (void*)(info + 96))) return 5;
    handle store = CertOpenStore((const char*)2, 0, 0, 0, 0); // CERT_STORE_PROV_MEMORY
    if (!store) return 6;
    if (!CertAddCertificateContextToStore(store, context, 1, 0)) return 7;
    // CERT_STORE_ADD_NEW refuses the same certificate twice.
    if (CertAddCertificateContextToStore(store, context, 1, 0) || GetLastError() != 0x80092005u) return 8;
    // CERT_FIND_SUBJECT_STR_W
    const void* found = CertFindCertificateInStore(store, 1, 0, 0x80007, W("Transmute"), 0);
    if (!found) return 9;
    CertFreeCertificateContext(found);
    if (CertFindCertificateInStore(store, 1, 0, 0x80007, W("Absent"), 0)) return 10;
    CertFreeCertificateContext(context);
    if (!CertCloseStore(store, 0)) return 11;

    // CERT_X500_NAME_STR round trip through the DER Name encoding.
    u8 encoded[128];
    u32 length = sizeof encoded;
    if (!CertStrToNameW(1, W("CN=Alpha, O=Beta"), 3, 0, encoded, &length, 0)) return 12;
    Blob blob = {length, encoded};
    u16 text[64];
    if (CertNameToStrW(1, &blob, 3, text, 64) != 17 || !same_text(text, W("CN=Alpha, O=Beta"))) return 13;
    const u16* error = 0;
    length = sizeof encoded;
    if (CertStrToNameW(1, W("CN=\"open"), 3, 0, encoded, &length, &error) || !error) return 14;
    return 0;
}

static int protection(void) {
    u8 secret[] = "guest secret";
    Blob in = {sizeof secret, secret}, sealed = {0, 0}, opened = {0, 0};
    u16* description = 0;
    // CRYPTPROTECT_UI_FORBIDDEN
    if (!CryptProtectData(&in, W("note"), 0, 0, 0, 1, &sealed) || sealed.size <= sizeof secret) return 20;
    if (!CryptUnprotectData(&sealed, &description, 0, 0, 0, 1, &opened)) return 21;
    if (opened.size != sizeof secret || !same_bytes(opened.data, secret, sizeof secret)) return 22;
    if (!description || !same_text(description, W("note"))) return 23;
    sealed.data[sealed.size - 1] ^= 1;
    LocalFree(opened.data);
    if (CryptUnprotectData(&sealed, 0, 0, 0, 0, 1, &opened)) return 24;
    LocalFree(sealed.data);
    LocalFree(description);
    return 0;
}

static int handshake(void) {
    SecHandle client_credentials, server_credentials, client = {0, 0}, server = {0, 0};
    u64 expiry;
    // SECPKG_CRED_OUTBOUND and SECPKG_CRED_INBOUND, default logon.
    if (AcquireCredentialsHandleW(0, W("NTLM"), 2, 0, 0, 0, 0, &client_credentials, &expiry)) return 30;
    if (AcquireCredentialsHandleW(0, W("NTLM"), 1, 0, 0, 0, 0, &server_credentials, &expiry)) return 31;
    static u8 negotiate[1024], challenge[1024], authenticate[1024], last[64];
    SecBuffer client_out = {sizeof negotiate, 2, negotiate}, server_in, server_out = {sizeof challenge, 2, challenge};
    SecBuffer client_in;
    SecBufferDesc client_output = {0, 1, &client_out}, server_input = {0, 1, &server_in};
    SecBufferDesc server_output = {0, 1, &server_out}, client_input = {0, 1, &client_in};
    const u32 request = 0x10 | 0x4 | 0x8; // CONFIDENTIALITY, REPLAY_DETECT, SEQUENCE_DETECT
    u32 attributes = 0;
    // NEGOTIATE, CHALLENGE, AUTHENTICATE (SEC_I_CONTINUE_NEEDED until the last).
    if (InitializeSecurityContextW(&client_credentials, 0, W("local"), request, 0, 0x10, 0, 0, &client,
                                   &client_output, &attributes, &expiry) != 0x90312) return 32;
    server_in = (SecBuffer){client_out.size, 2, negotiate};
    if (AcceptSecurityContext(&server_credentials, 0, &server_input, 0x10, 0x10, &server, &server_output,
                              &attributes, &expiry) != 0x90312) return 33;
    client_in = (SecBuffer){server_out.size, 2, challenge};
    client_out = (SecBuffer){sizeof authenticate, 2, authenticate};
    if (InitializeSecurityContextW(&client_credentials, &client, W("local"), request, 0, 0x10, &client_input, 0,
                                   &client, &client_output, &attributes, &expiry)) return 34;
    server_in = (SecBuffer){client_out.size, 2, authenticate};
    server_out = (SecBuffer){sizeof last, 2, last};
    if (AcceptSecurityContext(&server_credentials, &server, &server_input, 0x10, 0x10, &server, &server_output,
                              &attributes, &expiry)) return 35;
    u32 sizes[4];
    if (QueryContextAttributesW(&client, 0, sizes) || sizes[1] != 16 || sizes[3] != 16) return 44;

    char message[] = "sealed payload";
    u8 trailer[16];
    SecBuffer parts[2] = {{sizeof message, 1, message}, {16, 2, trailer}};
    SecBufferDesc desc = {0, 2, parts};
    if (MakeSignature(&client, 0, &desc, 0)) return 36;
    u32 quality = 0xdead;
    if (VerifySignature(&server, &desc, 0, &quality) || quality != 0xdead) return 37;
    if (EncryptMessage(&client, 0, &desc, 0)) return 38;
    if (same_bytes(message, "sealed payload", sizeof message)) return 39;
    if (DecryptMessage(&server, &desc, 0, &quality)) return 40;
    if (!same_bytes(message, "sealed payload", sizeof message)) return 41;
    // A tampered signature is rejected.
    if (MakeSignature(&client, 0, &desc, 0)) return 42;
    trailer[4] ^= 1;
    if (VerifySignature(&server, &desc, 0, &quality) != (int)0x8009030f) return 43; // SEC_E_MESSAGE_ALTERED
    DeleteSecurityContext(&client);
    DeleteSecurityContext(&server);
    FreeCredentialsHandle(&client_credentials);
    FreeCredentialsHandle(&server_credentials);
    return 0;
}

static int notifications(void) {
    u8 data[408];
    if (WSAStartup(0x202, data)) return 50;
    u64 listener = socket(2, 1, 6);
    SockAddr address = {2, 0, 0x0100007f, {0}};
    int length = sizeof address;
    if (bind(listener, &address, sizeof address) || listen(listener, 1)) return 51;
    if (getsockname(listener, &address, &length)) return 52;
    u64 client = socket(2, 1, 6);
    if (connect(client, &address, sizeof address)) return 53;
    u64 server = accept(listener, 0, 0);
    if (server == (u64)-1) return 54;
    handle window = CreateWindowExW(0, W("STATIC"), W("sockets"), 0, 0, 0, 10, 10, 0, 0, 0, 0);
    if (!window) return 55;
    if (WSAAsyncSelect(server, window, 0x8001, 1 | 32)) return 56; // FD_READ | FD_CLOSE
    if (send(client, "x", 1, 0) != 1) return 57;
    Msg msg;
    int seen = 0;
    for (int i = 0; i < 200 && !seen; ++i) {
        if (PeekMessageW(&msg, window, 0x8001, 0x8001, 1)) seen = 1;
        else Sleep(5);
    }
    if (!seen || msg.wparam != server || msg.lparam != 1) return 58; // FD_READ, no error
    // FD_READ stays quiet until a receive re-enables it.
    if (PeekMessageW(&msg, window, 0x8001, 0x8001, 1)) return 59;

    // WSARecvMsg through SIO_GET_EXTENSION_FUNCTION_POINTER.
    static const u8 recvmsg_id[16] = {0xc8,0xd7,0x89,0xf6,0x1f,0x6f,0x6b,0x43,0x8a,0x53,0xe5,0x4f,0xe3,0x51,0xc3,0x22};
    int (*receive_message)(u64, WsaMsg*, u32*, void*, void*) = 0;
    u32 returned = 0;
    if (WSAIoctl(server, 0xc8000006, (void*)recvmsg_id, 16, &receive_message, 8, &returned, 0, 0) ||
        returned != 8 || !receive_message) return 60;
    char byte = 0;
    WsaBuf buffer = {1, &byte};
    WsaMsg message = {0, 0, &buffer, 1, {7, 0}, 0};
    u32 received = 0;
    if (receive_message(server, &message, &received, 0, 0) || received != 1 || byte != 'x') return 61;
    if (message.control.length) return 62;
    closesocket(client);
    seen = 0;
    for (int i = 0; i < 200 && !seen; ++i) {
        if (PeekMessageW(&msg, window, 0x8001, 0x8001, 1)) seen = 1;
        else Sleep(5);
    }
    if (!seen || msg.lparam != 32) return 63; // FD_CLOSE after a graceful close
    // Cancelling stops further messages.
    if (WSAAsyncSelect(server, window, 0, 0)) return 64;
    closesocket(server);
    closesocket(listener);
    DestroyWindow(window);
    WSACleanup();
    return 0;
}

int entry(void) {
    int code = certificates();
    if (!code) code = protection();
    if (!code) code = handshake();
    if (!code) code = notifications();
    if (code) ExitProcess(code);
    PRINT("certificates, DPAPI, NTLM sealing and socket notifications OK\n");
    return 0;
}
