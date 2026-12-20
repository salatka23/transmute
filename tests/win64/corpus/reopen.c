// File objects keep independent cursors after ReOpenFile.
typedef unsigned D;
typedef unsigned char B;
typedef unsigned short W;
typedef unsigned long long U;
typedef void *H;
#define API __declspec(dllimport)
API H CreateFileW(const W*,D,D,H,D,D,H);
API H ReOpenFile(H,D,D,D);
API int ReadFile(H,H,D,D*,H);
API int WriteFile(H,const void*,D,D*,H);
API D GetLastError(void);
API D GetFileAttributesW(const W*);
API int CloseHandle(H);
API int MoveFileW(const W*,const W*);
API int DeleteFileW(const W*);
API int GetFileInformationByHandleEx(H,D,H,D);
API D GetTempFileNameW(const W*,const W*,D,W*);
API D GetTempFileNameA(const char*,const char*,D,char*);
API int SetFileCompletionNotificationModes(H,B);
#define CHECK(condition) do { if (!(condition)) return __LINE__; } while(0)
#define R 0x80000000u
#define RW 0xc0000000u
#define WRT 0x40000000u
#define INVALID ((H)-1)
static int same(const W* a,const W* b) {
    for (;*a && *a==*b;++a,++b) {}
    return *a==*b;
}
D entry(void) {
    H source=CreateFileW(L"C:\\Temp\\sample",R,7,0,3,0,0);
    CHECK(source!=INVALID);
    B b[4]; D count;
    CHECK(ReadFile(source,b,2,&count,0) && count==2 && b[0]=='A' && b[1]=='B');
    CHECK(MoveFileW(L"Temp\\sample",L"Temp\\renamed-Ω"));
    H other=ReOpenFile(source,RW,7,0);
    CHECK(other!=INVALID && other!=source);
    U id[3],new_id[3];
    CHECK(GetFileInformationByHandleEx(source,18,id,24));
    CHECK(GetFileInformationByHandleEx(other,18,new_id,24) && id[1]==new_id[1] && id[0]==new_id[0]);
    CHECK(ReadFile(other,b,1,&count,0) && count==1 && b[0]=='A');
    CHECK(WriteFile(other,"!",1,&count,0) && count==1);
    CHECK(ReadFile(source,b,1,&count,0) && count==1 && b[0]=='C');
    CHECK(ReadFile(other,b,1,&count,0) && count==1 && b[0]=='C');
    CHECK(ReOpenFile(source,R,1,0)==INVALID && GetLastError()==32);
    CHECK(ReOpenFile(source,R,7,0x80)==INVALID && GetLastError()==87);
    CHECK(ReOpenFile(source,R,8,0)==INVALID && GetLastError()==87);
    H async=ReOpenFile(source,R,7,0x40000000);
    CHECK(async!=INVALID && SetFileCompletionNotificationModes(async,1));
    CHECK(!SetFileCompletionNotificationModes(source,1) && GetLastError()==87);
    CHECK(CloseHandle(async) && CloseHandle(other) && CloseHandle(source));
    CHECK(ReOpenFile(source,R,7,0)==INVALID && GetLastError()==6);
    source=CreateFileW(L"Temp\\renamed-Ω",R,1,0,3,0,0);
    CHECK(source!=INVALID);
    CHECK(ReOpenFile(source,WRT,7,0)==INVALID && GetLastError()==32);
    CHECK(CloseHandle(source));

    W temp[260],unique[260];
    CHECK(GetTempFileNameW(L"C:\\Temp",L"ΩXzlong",0xABCD1234,temp)==0xABCD1234);
    CHECK(same(temp,L"C:\\Temp\\ΩXz1234.TMP") && GetFileAttributesW(temp)==~0u);
    char ascii[260];
    CHECK(GetTempFileNameA("C:\\Temp\\","pre-long",0x1234,ascii)==0x1234);
    for (D i=0;i<sizeof("C:\\Temp\\pre1234.TMP");++i) CHECK(ascii[i]=="C:\\Temp\\pre1234.TMP"[i]);
    CHECK(GetFileAttributesW(L"C:\\Temp\\pre1234.TMP")!=~0u);
    D number=GetTempFileNameW(L"C:\\Temp",L"ΩXzlong",0,temp);
    CHECK(number && number<=0xffff && GetFileAttributesW(temp)!=~0u);
    CHECK(GetTempFileNameW(L"C:\\Temp",L"ΩXz",number,unique)==number && same(temp,unique));
    CHECK(GetTempFileNameW(L"C:\\Temp",L"ΩXz",0,unique) && !same(temp,unique));
    source=CreateFileW(temp,R,7,0,3,0,0);
    CHECK(source!=INVALID);
    CHECK(ReadFile(source,b,1,&count,0) && !count);
    H remove=ReOpenFile(source,R,7,0x04000000);
    CHECK(remove!=INVALID);
    CHECK(CloseHandle(remove) && CloseHandle(source));
    CHECK(GetFileAttributesW(temp)==~0u && GetLastError()==2);
    CHECK(DeleteFileW(unique));
    CHECK(!GetTempFileNameW(L"missing",L"x",0,temp));
    CHECK(!GetTempFileNameW(L"C:\\Temp",L"..\\",0,temp));
    CHECK(!GetTempFileNameW(L"C:\\Temp\\foreign",L"x",0,temp) && GetLastError()==5);
    for (D i=0;i<247;++i) unique[i]='Q';
    unique[247]=0;
    CHECK(!GetTempFileNameW(unique,L"k",0,temp) && GetLastError()==111);
    return 0;
}
