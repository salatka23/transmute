// Connect each native pipe endpoint to the ordinary Win32 API. Every record
// here is the guest wire layout, without a platform SDK or import header.
typedef unsigned D;
typedef unsigned short W;
typedef unsigned long long U;
typedef long long I;
typedef void *H;
typedef struct { W bytes,capacity; const W *data; } String;
typedef struct { D length; H root; String *name; D flags; H descriptor,qos; } Object;
typedef struct { U status,info; } Result;
_Static_assert(sizeof(Object)==48 && __builtin_offsetof(Object,flags)==24,"OBJECT_ATTRIBUTES");
_Static_assert(sizeof(String)==16 && __builtin_offsetof(String,data)==8,"UNICODE_STRING");
_Static_assert(sizeof(Result)==16,"IO_STATUS_BLOCK");
#define API __declspec(dllimport)
API D NtCreateNamedPipeFile(H*,D,Object*,Result*,D,D,D,D,D,D,D,D,D,const I*);
API D NtCreateFile(H*,D,Object*,Result*,const U*,D,D,D,D,H,D);
API D NtOpenFile(H*,D,Object*,Result*,D,D);
API D NtReadFile(H,H,H,H,Result*,H,D,const U*,D*);
API D NtWriteFile(H,H,H,H,Result*,const void*,D,const U*,D*);
API D NtQueryInformationFile(H,Result*,H,D,D);
API D NtClose(H);
API int CreatePipe(H*,H*,H,D);
API H CreateNamedPipeW(const W*,D,D,D,D,D,D,H);
API H CreateFileW(const W*,D,D,H,D,D,H);
API int ConnectNamedPipe(H,H);
API int DisconnectNamedPipe(H);
API int SetNamedPipeHandleState(H,D*,H,H);
API int WaitNamedPipeW(const W*,D);
API int GetOverlappedResult(H,H,D*,int);
API int CancelIoEx(H,H);
API int GetHandleInformation(H,D*);
API int GetNamedPipeInfo(H,D*,D*,D*,D*);
API int ReadFile(H,H,D,D*,H);
API int WriteFile(H,const void*,D,D*,H);
API int CloseHandle(H);
API H GetModuleHandleW(const W*);
API H GetProcAddress(H,const char*);
API D GetLastError(void);
API void SetLastError(D);

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while(0)
#define STRING(s) (String){sizeof(s)-2,sizeof(s)-2,s}
#define INVALID ((H)-1)
#define R 0x80000000u
#define WR 0x40000000u
#define RW 0xc0000000u
#define MARK 0x11223344
#define SYNC 0x20
#define LOCAL(h,len) NtQueryInformationFile(h,&io,local,len,24)
D entry(void) {
    Result io;
    H server=0,client=0,other=0;
    D local[11],count,value;
    // CreatePipe exposes a one-way inbound byte pipe. Quotas are always
    // server-relative. Reading the metadata must never consume a message.
    D flags,out,in,max,client_in;
    CHECK(CreatePipe(&server,&client,0,16384));
    CHECK(GetNamedPipeInfo(server,&flags,&out,&in,&max));
    CHECK(flags==1 && out==16384 && in==16384 && max==1);
    CHECK(GetNamedPipeInfo(client,&flags,0,&client_in,0) && !flags && client_in==in);
    flags=MARK;
    CHECK(!GetNamedPipeInfo(server,&flags,0,0,(D*)1) && GetLastError()==998 && flags==MARK);
    CHECK(LOCAL(client,39)==0xc0000004 && !io.info);
    CHECK(!LOCAL(client,40) && io.info==40 && local[7]==in && local[8]==3 && !local[9]);
    CHECK(WriteFile(client,"wait",4,&count,0) && count==4);
    local[10]=MARK;
    CHECK(!LOCAL(server,44) && io.info==40 && local[10]==MARK);
    CHECK(!local[0] && !local[1] && local[2]==1 && local[3]==1);
    CHECK(local[4]==in && local[5]==4 && !local[6] && !local[7] && local[8]==3 && local[9]==1);
    CHECK(ReadFile(server,&value,4,&count,0) && count==4 && value==0x74696177);
    CHECK(!LOCAL(server,40) && !local[5]);
    CHECK(CloseHandle(client));
    CHECK(!LOCAL(server,40) && local[8]==4);
    CHECK(CloseHandle(server));
    CHECK(!GetNamedPipeInfo(server,0,0,0,0) && GetLastError()==6);
    server=client=0;
    I timeout=-3000000;
    String name=STRING(L"\\Device\\NamedPipe\\tests\\Ω");
    Object object={48,0,&name,0x42,0,0};
    SetLastError(MARK);
    CHECK(!NtCreateNamedPipeFile(&server,RW,&object,&io,3,2,SYNC,0,0,0,1,4096,8192,&timeout));
    CHECK(server && server!=INVALID && !io.status && io.info==2 && GetLastError()==MARK);
    CHECK(GetHandleInformation(server,&value) && (value&1));
    CHECK(LOCAL(server,39)==0xc0000004 && !io.info);
    local[10]=MARK;
    CHECK(!LOCAL(server,44) && io.info==40 && local[10]==MARK);
    // MS-FSCC FilePipeLocalInformation contains ten ULONGs in wire order.
    CHECK(!local[0] && local[1]==2 && local[2]==1 && local[3]==1);
    CHECK(local[4]>=4096 && !local[5] && local[6]>=8192 && local[7]==local[6]);
    CHECK(local[8]==2 && local[9]==1);
    D pipeFlags,outbound,inbound,instances;
    CHECK(GetNamedPipeInfo(server,&pipeFlags,&outbound,&inbound,&instances));
    CHECK(pipeFlags==1 && outbound==local[6] && inbound==local[4] && instances==1);
    CHECK(GetNamedPipeInfo(server,0,0,0,0));
    CHECK(WaitNamedPipeW(L"\\\\.\\pipe\\TESTS\\ω",5));
    client=CreateFileW(L"\\\\?\\pipe\\tests\\ω",RW,0,0,3,0,0);
    CHECK(client!=INVALID);
    CHECK(!ConnectNamedPipe(server,0) && GetLastError()==535);
    CHECK(!LOCAL(client,40) && local[8]==3 && local[9]==0 && local[7]==local[4]);
    CHECK(GetNamedPipeInfo(client,&pipeFlags,0,0,0) && !pipeFlags);
    name=STRING(L"\\??\\PIPE\\tests\\Ω");
    SetLastError(MARK);
    CHECK(NtOpenFile(&other,RW,&object,&io,3,SYNC)==0xc00000ac && !other && !io.info);
    CHECK(NtCreateNamedPipeFile(&other,RW,&object,&io,3,3,SYNC,0,0,0,1,4096,8192,&timeout)==0xc00000ab);
    CHECK(!other && GetLastError()==MARK);
    value=0xaabbccdd;
    CHECK(!NtWriteFile(client,0,0,0,&io,&value,4,0,0) && io.info==4);
    CHECK(!LOCAL(server,40) && local[5]==4 && local[8]==3);
    value=0;
    CHECK(ReadFile(server,&value,4,&count,0) && count==4 && value==0xaabbccdd);
    value=0xdeadbeef;
    CHECK(WriteFile(server,&value,4,&count,0) && count==4);
    value=0;
    CHECK(!NtReadFile(client,0,0,0,&io,&value,4,0,0) && io.info==4 && value==0xdeadbeef);
    CHECK(!NtClose(client) && DisconnectNamedPipe(server));
    // No client can open the instance before the server listens again.
    CHECK(NtOpenFile(&client,RW,&object,&io,3,SYNC)==0xc00000ac);
    pipeFlags=1; // PIPE_NOWAIT
    CHECK(SetNamedPipeHandleState(server,&pipeFlags,0,0));
    CHECK(!ConnectNamedPipe(server,0) && GetLastError()==536);
    pipeFlags=0;
    CHECK(SetNamedPipeHandleState(server,&pipeFlags,0,0));
    CHECK(!NtOpenFile(&client,RW,&object,&io,3,SYNC) && io.info==1);
    CHECK(CloseHandle(client) && !NtClose(server));

    // A native client must obey a Win32 inbound server's direction.
    server=CreateNamedPipeW(L"\\\\.\\pipe\\one-way",1,0,1,4096,4096,0,0);
    CHECK(server!=INVALID);
    name=STRING(L"\\DosDevices\\pipe\\ONE-WAY");
    CHECK(NtCreateFile(&client,R,&object,&io,0,0,0,1,SYNC,0,0)==0xc0000022);
    CHECK(!NtCreateFile(&client,WR,&object,&io,0,0,0,1,SYNC,0,0) && io.info==1);
    CHECK(!ReadFile(client,&value,4,&count,0) && GetLastError()==5);
    CHECK(!WriteFile(server,&value,4,&count,0) && GetLastError()==5);
    value=0x002211aa;
    CHECK(WriteFile(client,&value,4,&count,0) && count==4);
    CHECK(ReadFile(server,&value,4,&count,0) && count==4 && value==0x002211aa);
    CHECK(CloseHandle(server) && !NtClose(client));

    H ntdll=GetModuleHandleW(L"ntdll.dll"),kernel=GetModuleHandleW(L"kernel32.dll");
    D (*create)(H*,D,Object*,Result*,D,D,D,D,D,D,D,D,D,const I*)=(void*)GetProcAddress(ntdll,"ZwCreateNamedPipeFile");
    D (*open)(H*,D,Object*,Result*,D,D)=(void*)GetProcAddress(ntdll,"ZwOpenFile");
    CHECK(create && open && !GetProcAddress(kernel,"NtCreateNamedPipeFile") && GetLastError()==127);
    CHECK(!GetProcAddress(kernel,"ZwCreateNamedPipeFile") && GetLastError()==127);
    name=STRING(L"\\??\\pipe\\overlapped");
    CHECK(!create(&server,RW,&object,&io,3,3,0,0,0,0,1,0,0,0));
    U pending[4]={0};
    CHECK(!ConnectNamedPipe(server,pending) && GetLastError()==997);
    CHECK(!open(&client,RW,&object,&io,3,SYNC));
    CHECK(GetOverlappedResult(server,pending,&count,1) && count==0);
    CHECK(!ReadFile(server,&value,4,&count,pending) && GetLastError()==997);
    CHECK(CancelIoEx(server,pending) && !GetOverlappedResult(server,pending,&count,1) && GetLastError()==995);
    CHECK(!NtClose(client) && !NtClose(server));
    name=STRING(L"\\??\\C:\\not-a-pipe");
    CHECK(create(&server,RW,&object,&io,3,2,SYNC,0,0,0,1,0,0,0)!=0);
    name=STRING(L"\\Device\\NamedPipe\\..\\forbidden");
    CHECK(create(&server,RW,&object,&io,3,2,SYNC,0,0,0,1,0,0,0)!=0);
    name=STRING(L"\\??\\UNC\\outside\\pipe\\remote");
    CHECK(create(&server,RW,&object,&io,3,2,SYNC,0,0,0,1,0,0,0)!=0);
    return 0;
}
