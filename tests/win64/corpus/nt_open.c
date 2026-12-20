// Win64 native API boundary. All declarations use guest ABI offsets only.
typedef unsigned D;
typedef unsigned short W;
typedef unsigned long long U;
typedef void *H;
typedef struct { W bytes,capacity; const W *data; } String;
typedef struct { D length; H root; String *name; D flags; H descriptor,qos; } Object;
typedef struct { U status,info; } Result;
_Static_assert(sizeof(Object)==48 && __builtin_offsetof(Object,flags)==24,"OBJECT_ATTRIBUTES");
_Static_assert(sizeof(String)==16 && __builtin_offsetof(String,data)==8,"UNICODE_STRING");
_Static_assert(sizeof(Result)==16,"IO_STATUS_BLOCK");
#define API __declspec(dllimport)
API D NtCreateFile(H*,D,Object*,Result*,const U*,D,D,D,D,H,D);
API D NtOpenFile(H*,D,Object*,Result*,D,D);
API D NtWriteFile(H,H,H,H,Result*,const void*,D,const U*,D*);
API D NtReadFile(H,H,H,H,Result*,void*,D,const U*,D*);
API D NtQueryInformationFile(H,Result*,H,D,D);
API D NtClose(H);
API H GetModuleHandleW(const W*);
API H GetProcAddress(H,const char*);
API D GetLastError(void);
API void SetLastError(D);
API H CreateFileW(const W*,D,D,H,D,D,H);
API int CloseHandle(H);
API int WriteFile(H,const void*,D,D*,H);
API int MoveFileW(const W*,const W*);
API int ReadFile(H,H,D,D*,H);

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while(0)
#define STRING(s) (String){sizeof(s)-2,sizeof(s)-2,s}
#define INVALID ((H)-1)
#define RW 0xc0000000u
#define DELETE 0x10000u
#define FILE 0x60u
#define DIR 0x21u
#define MARK 0x01234567u
static int equal(const char *a,const char *b,D n) {
    for (D i=0;i<n;++i) if(a[i]!=b[i]) return 0;
    return 1;
}
D entry(void) {
    Result io;
    H dir,file,other;
    D n;
    char data[20];
    String name=STRING(L"\\??\\C:\\native-Ω");
    Object object={48,0,&name,0x40,0,0};
    SetLastError(MARK);
    CHECK(!NtCreateFile(&dir,0x100001,&object,&io,0,0,7,2,DIR,0,0));
    CHECK(dir && !io.status && io.info==2 && GetLastError()==MARK);
    H library=GetModuleHandleW(L"ntdll.dll");
    CHECK(library && GetProcAddress(library,"NtCreateFile") && GetProcAddress(library,"NtOpenFile"));
    D (*create)(H*,D,Object*,Result*,const U*,D,D,D,D,H,D)=(void*)GetProcAddress(library,"ZwCreateFile");
    D (*open)(H*,D,Object*,Result*,D,D)=(void*)GetProcAddress(library,"ZwOpenFile");
    D (*close)(H)=(void*)GetProcAddress(library,"ZwClose");
    CHECK(create && open && close);
    H kernel=GetModuleHandleW(L"kernel32.dll");
    CHECK(kernel && !GetProcAddress(kernel,"NtOpenFile") && GetLastError()==127);
    CHECK(!GetProcAddress(kernel,"ZwCreateFile") && GetLastError()==127);
    int (*protect)(H,D,D)=(void*)GetProcAddress(kernel,"SetHandleInformation");
    CHECK(protect && protect(dir,2,2));
    SetLastError(MARK);
    CHECK(NtClose(dir)==0xc0000235 && GetLastError()==MARK);
    CHECK(protect(dir,2,0));
    CHECK(MoveFileW(L"native-Ω",L"renamed-Ω"));
    name=STRING(L"child-雪.bin");
    object.root=dir;
    U allocation=16384;
    CHECK(!create(&file,RW,&object,&io,&allocation,0x80,7,3,FILE,0,0));
    CHECK(!io.status && io.info==2 && !NtWriteFile(file,0,0,0,&io,"before",6,0,0) && io.info==6);
    CHECK(create(&other,RW,&object,&io,0,0,7,2,FILE,0,0)==0xc0000035);
    U standard[3];
    CHECK(!NtQueryInformationFile(file,&io,standard,24,5) && io.info==24);
    CHECK(standard[0]>=allocation && standard[1]==6);
    CHECK(!NtClose(file));
    name=STRING(L"CHILD-雪.BIN");
    CHECK(!open(&file,0x80000000,&object,&io,7,FILE) && !io.status && io.info==1);
    CHECK(!NtReadFile(file,0,0,0,&io,data,6,0,0) && io.info==6 && equal(data,"before",6));
    object.root=0;
    name=STRING(L"\\Device\\HarddiskVolume1\\renamed-Ω\\child-雪.bin");
    CHECK(!NtOpenFile(&other,0x80000000,&object,&io,7,FILE) && !io.status && io.info==1);
    CHECK(ReadFile(other,data,6,&n,0) && n==6 && equal(data,"before",6));
    CHECK(CloseHandle(other));
    CHECK(!NtCreateFile(&other,RW|DELETE,&object,&io,0,0,7,0,FILE,0,0) && !io.status && io.info==0);
    CHECK(WriteFile(other,"after",5,&n,0) && n==5);
    U zero=0;
    CHECK(!NtReadFile(file,0,0,0,&io,data,6,&zero,0) && io.info==6 && equal(data,"before",6));
    CHECK(!close(file) && !close(other));
    file=CreateFileW(L"renamed-Ω\\child-雪.bin",0x80000000,1,0,3,0,0);
    CHECK(file!=INVALID);
    SetLastError(MARK);
    CHECK(NtOpenFile(&other,RW,&object,&io,7,FILE)==0xc0000043 && GetLastError()==MARK);
    CHECK(!NtClose(file) && NtClose(file)==0xc0000008 && GetLastError()==MARK);
    CHECK(!NtCreateFile(&file,RW,&object,&io,0,0,7,5,FILE,0,0) && io.info==3);
    CHECK(NtReadFile(file,0,0,0,&io,data,1,0,0)==0xc0000011);
    CHECK(!NtWriteFile(file,0,0,0,&io,"NT\x00" "file",7,0,0) && io.info==7);
    CHECK(!NtClose(file));
    name=STRING(L"\\??\\C:\\renamed-Ω");
    CHECK(NtOpenFile(&file,0x100001,&object,&io,7,FILE)==0xc00000ba);
    CHECK(!NtOpenFile(&file,0x100001,&object,&io,7,DIR) && io.info==1 && !NtClose(file));
    object.root=dir;
    name=STRING(L"child-雪.bin");
    CHECK(NtOpenFile(&file,0x100001,&object,&io,7,DIR)==0xc0000103);
    CHECK(NtOpenFile(&file,1,&object,&io,7,FILE)==0xc000000d);
    name=STRING(L"missing");
    CHECK(NtOpenFile(&file,RW,&object,&io,7,FILE)==0xc0000034);
    name=STRING(L"..\\outside");
    CHECK(NtOpenFile(&file,RW,&object,&io,7,FILE)==0xc0000022);
    name=STRING(L"\\??\\C:\\renamed-Ω");
    CHECK(NtOpenFile(&file,RW,&object,&io,7,FILE)==0xc000003b);
    CHECK(!NtClose(dir));
    object.root=0;
    name=STRING(L"\\??\\C:\\missing\\child");
    CHECK(NtOpenFile(&file,RW,&object,&io,7,FILE)==0xc000003a);
    name=STRING(L"\\??\\C:\\junction\\other");
    CHECK(NtCreateFile(&file,RW,&object,&io,0,0,7,3,FILE,0,0)==0xc0000022);
    name=STRING(L"\\??\\C:\\.transmute\\registry");
    CHECK(NtOpenFile(&file,RW,&object,&io,7,FILE)==0xc0000022);
    name=STRING(L"\\??\\C:\\bad\0hidden");
    CHECK(NtOpenFile(&file,RW,&object,&io,7,FILE)==0xc0000033);
    name=STRING(L"\\??\\C:\\scratch");
    name.bytes--;
    CHECK(NtOpenFile(&file,RW,&object,&io,7,FILE)==0xc0000033);
    name.bytes++;
    CHECK(NtCreateFile((H*)1,RW,&object,&io,0,0,7,2,FILE,0,0)==0xc0000005);
    CHECK(NtCreateFile(&file,RW|DELETE,&object,&io,0,0,7,2,FILE|0x1000,0,0)==0);
    CHECK(!NtClose(file));
    CHECK(NtOpenFile(&file,RW,&object,&io,7,FILE)==0xc0000034);
    return 0;
}
