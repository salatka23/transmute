// Independent x64 checks of the Win32 notification wire layout and wait behavior.
typedef unsigned D;
typedef unsigned char B;
typedef unsigned short W;
typedef unsigned long long U;
typedef void *H;
typedef struct { U status,bytes,offset; H event; } Overlap;
typedef void (*Callback)(D,D,Overlap*);
_Static_assert(sizeof(Overlap)==32,"Win64 OVERLAPPED");
#define API __declspec(dllimport)
API H CreateFileW(const W*,D,D,H,D,D,H);
API int CreateDirectoryW(const W*,H);
API int RemoveDirectoryW(const W*);
API int WriteFile(H,const void*,D,D*,H);
API int CloseHandle(H);
API int MoveFileW(const W*,const W*);
API int DeleteFileW(const W*);
API D GetLastError(void);
API H CreateEventW(H,int,int,const W*);
API D WaitForSingleObject(H,D);
API D WaitForMultipleObjects(D,const H*,int,D);
API D SleepEx(D,int);
API H FindFirstChangeNotificationW(const W*,int,D);
API H FindFirstChangeNotificationA(const char*,int,D);
API int FindNextChangeNotification(H);
API int FindCloseChangeNotification(H);
API int ReadDirectoryChangesW(H,H,D,int,D,D*,Overlap*,Callback);
API int CancelIo(H);
API int CancelIoEx(H,Overlap*);
API H CreateIoCompletionPort(H,H,U,D);
API int GetQueuedCompletionStatus(H,D*,U*,Overlap**,D);
API int GetOverlappedResult(H,Overlap*,D*,int);
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
#define INVALID ((H)-1)
#define WATCH(access) CreateFileW(L"folder",access,7,0,3,0x42000000,0)
#define NEW(name) CreateFileW(name,0x40000000,7,0,1,0,0)
#define READ(mask) ReadDirectoryChangesW(folder,records,sizeof(records),1,mask,0,&ol,0)
#define TIMEOUT 3000
static D records[512];
static Overlap ol;
static int record(D size,D offset,D action,const W *name) {
    D n=0;
    while(name[n]) ++n;
    if ((offset&3) || offset+12+n*2>size) return 0;
    const D *base=records+offset/4;
    if (base[1]!=action || base[2]!=n*2) return 0;
    const W *text=(const W*)(base+3);
    for (D i=0;i<n;++i) if(text[i]!=name[i]) return 0;
    return 1;
}
static D delivery(H port,H folder,D error) {
    D n=0xdead, got;
    U key=0;
    Overlap *overlap=0;
    if (WaitForSingleObject(ol.event,TIMEOUT)!=0) return 0;
    int success=GetQueuedCompletionStatus(port,&n,&key,&overlap,TIMEOUT);
    if ((error ? (success || GetLastError()!=error) : !success) ||
        key!=0x435441425443ULL || overlap!=&ol || ol.bytes!=n) return 0;
    success=GetOverlappedResult(folder,&ol,&got,0);
    if (error) return !success && GetLastError()==error && ol.status==0xc0000120 && n==0;
    return success && got==n && ol.status==0 ? n : 0;
}
static volatile D notifications;
static void complete(D error,D bytes,Overlap *request) {
    if (!error && request==&ol && request->bytes==bytes &&
        record(bytes,0,1,L"async.txt")) ++notifications;
}
D entry(void) {
    D n;
    CHECK(CreateDirectoryW(L"folder",0));
    CHECK(FindFirstChangeNotificationW(L"folder",0,0)==INVALID && GetLastError()==87);
    CHECK(FindFirstChangeNotificationW(L"not-there",0,1)==INVALID);
    H dirs=FindFirstChangeNotificationW(L"folder",0,2);
    H names=FindFirstChangeNotificationA("folder",1,1);
    CHECK(dirs!=INVALID && names!=INVALID);
    CHECK(CreateDirectoryW(L"folder\\sub",0));
    H watches[]={names,dirs};
    CHECK(WaitForMultipleObjects(2,watches,0,TIMEOUT)==1);
    CHECK(WaitForSingleObject(dirs,0)==0 && FindNextChangeNotification(dirs));
    CHECK(WaitForSingleObject(dirs,0)==258);
    H file=NEW(L"folder\\sub\\雪");
    CHECK(file!=INVALID && CloseHandle(file));
    CHECK(WaitForSingleObject(names,TIMEOUT)==0 && WaitForSingleObject(dirs,0)==258);
    CHECK(FindNextChangeNotification(names));
    CHECK(MoveFileW(L"folder\\sub",L"folder\\moved") && WaitForSingleObject(dirs,TIMEOUT)==0);
    // Renaming a parent does not rename its children's directory entries.
    CHECK(WaitForSingleObject(names,25)==258 && FindNextChangeNotification(dirs));
    CHECK(DeleteFileW(L"folder\\moved\\雪") && WaitForSingleObject(names,TIMEOUT)==0);
    CHECK(RemoveDirectoryW(L"folder\\moved") && WaitForMultipleObjects(2,watches,1,TIMEOUT)==0);
    CHECK(FindCloseChangeNotification(names) && FindCloseChangeNotification(dirs));
    CHECK(!FindNextChangeNotification(names) && GetLastError()==6);
    H denied=WATCH(0);
    CHECK(denied!=INVALID && !ReadDirectoryChangesW(denied,records,48,1,1,0,&ol,0));
    CHECK(GetLastError()==5 && CloseHandle(denied));
    H folder=WATCH(1);
    H port=CreateIoCompletionPort(folder,0,0x435441425443ULL,0);
    CHECK(folder!=INVALID && port!=0);
    ol.event=CreateEventW(0,0,1,0);
    CHECK(ol.event && !READ(0) && GetLastError()==87);
    CHECK(!ReadDirectoryChangesW(folder,(B*)records+1,60,1,1,0,&ol,0) && GetLastError()==998);
    CHECK(ReadDirectoryChangesW(folder,records,sizeof(records),0,1,0,&ol,0));
    CHECK(ol.status==0x103 && WaitForSingleObject(ol.event,0)==258);
    CHECK(!GetOverlappedResult(folder,&ol,&n,0) && GetLastError()==996);
    file=NEW(L"folder\\start-δ");
    CHECK(file!=INVALID && CloseHandle(file));
    n=delivery(port,folder,0);
    CHECK(record(n,0,1,L"start-δ") && !records[0]);
    // The directory keeps its queued rename when the next call widens the
    // scope from this folder to the subtree.
    CHECK(MoveFileW(L"folder\\start-δ",L"folder\\named-Ω"));
    CHECK(READ(1));
    n=delivery(port,folder,0);
    CHECK(record(n,0,4,L"start-δ") && records[0]==28);
    CHECK(record(n,records[0],5,L"named-Ω") && !records[7]);
    CHECK(READ(8|16));
    file=CreateFileW(L"folder\\named-Ω",0x40000000,7,0,3,0,0);
    CHECK(file!=INVALID && WriteFile(file,"hello",5,&n,0) && n==5 && CloseHandle(file));
    n=delivery(port,folder,0);
    CHECK(record(n,0,3,L"named-Ω"));
    CHECK(READ(1) && CancelIoEx(folder,&ol) && delivery(port,folder,995));
    CHECK(!CancelIoEx(folder,&ol) && GetLastError()==1168);
    CHECK(READ(1) && CancelIo(folder) && delivery(port,folder,995));
    U key=0;
    Overlap *request=0;
    H event=ol.event;
    ol.event=(H)((U)event|1);
    CHECK(READ(1) && WaitForSingleObject(folder,0)==258 && CancelIoEx(folder,&ol));
    CHECK(WaitForSingleObject(event,TIMEOUT)==0 && WaitForSingleObject(folder,0)==0);
    CHECK(!GetQueuedCompletionStatus(port,&n,&key,&request,0) && GetLastError()==258 && !request);
    ol.event=event;
    CHECK(READ(1) && CloseHandle(folder));
    CHECK(!GetQueuedCompletionStatus(port,&n,&key,&request,TIMEOUT) && GetLastError()==995);
    CHECK(!n && key==0x435441425443ULL && request==&ol && ol.status==0xc0000120);
    CHECK(CloseHandle(port) && CloseHandle(ol.event));
    folder=WATCH(1);
    ol.event=0;
    records[0]=0xfdeacb;
    CHECK(ReadDirectoryChangesW(folder,records,12,0,1,0,&ol,0));
    file=NEW(L"folder\\overflow");
    CHECK(file!=INVALID && CloseHandle(file));
    CHECK(GetOverlappedResult(folder,&ol,&n,1) && n==0 && records[0]==0xfdeacb);
    CHECK(CloseHandle(folder));
    folder=WATCH(1);
    CHECK(ReadDirectoryChangesW(folder,records,sizeof(records),0,1,0,&ol,complete));
    file=NEW(L"folder\\async.txt");
    CHECK(file!=INVALID && CloseHandle(file) && !notifications);
    CHECK(SleepEx(TIMEOUT,1)==192 && notifications==1);
    CHECK(CloseHandle(folder));
    return 0;
}
