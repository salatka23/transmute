// A child changes the prefix while its parent has three distinct watches.
typedef unsigned D;
typedef unsigned long long U;
typedef unsigned short W;
typedef void *H;
struct process { H process, thread; D pid, tid; };
#define API __declspec(dllimport)
API int CreateProcessW(const W*,W*,H,H,int,D,H,const W*,D*,struct process*);
API const W *GetCommandLineW(void);
API D WaitForSingleObject(H,D);
API H CreateEventW(H,int,int,const W*);
API H CreateThread(H,U,D(*)(H),H,D,D*);
API int GetExitCodeThread(H,D*);
API int GetExitCodeProcess(H,D*);
API int CloseHandle(H);
API H GetStdHandle(D);
API int WriteFile(H,const void*,D,D*,H);
API D RegCreateKeyExW(H,const W*,D,const W*,D,D,H,H*,D*);
API D RegOpenKeyExW(H,const W*,D,D,H*);
API D RegSetValueExW(H,const W*,D,D,const void*,D);
API D RegDeleteValueW(H,const W*);
API D RegNotifyChangeKeyValue(H,int,D,H,int);
API D RegCloseKey(H);
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
#define HKCU ((H)0xffffffff80000001ull)
enum { ALL=0xf003f, NOTIFY=16, NAME=1, LAST_SET=4, AGNOSTIC=0x10000000, TIMEOUT=258 };
static const W path[]=L"Software\\Notify-雪";
static const D data=0x9b421145;
static H watch,event;
static D observe(H flags) {
    return RegNotifyChangeKeyValue(watch,0,(D)(U)flags,event,1);
}
static D worker(D flags) {
    H thread=CreateThread(0,0,observe,(H)(U)flags,0,0);
    D result;
    CHECK(thread && !WaitForSingleObject(thread,5000));
    CHECK(GetExitCodeThread(thread,&result) && CloseHandle(thread));
    return result;
}
static D child(void) {
    H key,item;
    CHECK(!RegOpenKeyExW(HKCU,path,0,ALL,&key));
    CHECK(!RegCreateKeyExW(key,L"Child",0,0,0,ALL,0,&item,0));
    CHECK(!RegSetValueExW(item,L"Volatile",0,4,&data,4));
    // A watcher must observe the changes even if the data is removed
    // before its process gets a chance to inspect the new state.
    CHECK(!RegDeleteValueW(item,L"Volatile") && !RegCloseKey(item) && !RegCloseKey(key));
    return 0;
}
D entry(void) {
    const W *cmd=GetCommandLineW(),*end=cmd;
    while (*end) ++end;
    if (end>cmd && end[-1]=='d') return child();
    H key,recursive,names,query;
    CHECK(!RegCreateKeyExW(HKCU,path,0,0,0,ALL,0,&key,0));
    CHECK(!RegOpenKeyExW(HKCU,path,0,NOTIFY,&recursive));
    CHECK(!RegOpenKeyExW(HKCU,path,0,NOTIFY,&names));
    CHECK(!RegOpenKeyExW(HKCU,path,0,1,&query));
    H changed=CreateEventW(0,0,0,0),created=CreateEventW(0,0,0,0),direct=CreateEventW(0,0,0,0);
    CHECK(changed && created && direct);
    CHECK(RegNotifyChangeKeyValue(query,1,LAST_SET,changed,1)==5);
    CHECK(RegNotifyChangeKeyValue(key,1,0x100,changed,1)==87);
    CHECK(RegNotifyChangeKeyValue(key,1,LAST_SET,(H)0x1234,1)==6);
    CHECK(!RegNotifyChangeKeyValue(recursive,1,LAST_SET,changed,1));
    CHECK(!RegNotifyChangeKeyValue(names,0,NAME,created,1));
    CHECK(!RegNotifyChangeKeyValue(key,0,LAST_SET,direct,1));
    CHECK(WaitForSingleObject(created,0)==TIMEOUT && WaitForSingleObject(changed,0)==TIMEOUT);
    W command[]=L"notify.exe child";
    struct process p;
    D startup[26]={104},code;
    CHECK(CreateProcessW(0,command,0,0,0,0,0,0,startup,&p));
    CHECK(!WaitForSingleObject(p.process,8000) && GetExitCodeProcess(p.process,&code));
    CHECK(CloseHandle(p.process) && CloseHandle(p.thread));
    if (code) return code;
    CHECK(!WaitForSingleObject(created,3000) && !WaitForSingleObject(changed,3000));
    CHECK(WaitForSingleObject(direct,10)==TIMEOUT);
    CHECK(!RegSetValueExW(key,L"Here",0,4,&data,4));
    CHECK(!WaitForSingleObject(direct,0) && WaitForSingleObject(changed,10)==TIMEOUT);
    CHECK(!RegNotifyChangeKeyValue(key,0,LAST_SET,direct,1));
    CHECK(!RegSetValueExW(key,L"Here",0,4,&data,4) && !WaitForSingleObject(direct,0));
    // Reusing the same key handle cannot change the first watch's
    // subtree/filter. The new registration must still observe direct values.
    CHECK(!RegNotifyChangeKeyValue(key,1,NAME,direct,1));
    CHECK(!RegSetValueExW(key,L"Here",0,4,&data,4) && !WaitForSingleObject(direct,0));
    CHECK(!RegNotifyChangeKeyValue(key,0,LAST_SET,created,1));
    CHECK(!RegCloseKey(key) && !WaitForSingleObject(created,0));
    CHECK(!RegCloseKey(query) && !RegCloseKey(names) && !RegCloseKey(recursive));
    CHECK(CloseHandle(direct) && CloseHandle(created) && CloseHandle(changed));

    // Thread-owned watches complete on thread teardown, except when the
    // caller explicitly asks for a thread-agnostic registration.
    event=CreateEventW(0,0,0,0);
    CHECK(event && !RegOpenKeyExW(HKCU,path,0,NOTIFY,&watch));
    CHECK(!worker(LAST_SET) && !WaitForSingleObject(event,0));
    CHECK(!RegCloseKey(watch) && !RegOpenKeyExW(HKCU,path,0,NOTIFY,&watch));
    CHECK(!worker(AGNOSTIC|LAST_SET) && WaitForSingleObject(event,10)==TIMEOUT);
    CHECK(!RegCloseKey(watch) && !WaitForSingleObject(event,0) && CloseHandle(event));
    static const char ok[]="name subtree direct rearm close thread agnostic\n";
    D n;
    CHECK(WriteFile(GetStdHandle((D)-11),ok,sizeof(ok)-1,&n,0) && n==sizeof(ok)-1);
    return 0;
}
