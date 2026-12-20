// The guest volume describes its virtual filesystem, never the host boot disk.
typedef unsigned D;
typedef unsigned char B;
typedef unsigned short W;
typedef unsigned long long U;
typedef void *H;
typedef struct { U status,bytes; } Result;
#define API __declspec(dllimport)
API int GetVolumeInformationW(const W*,W*,D,D*,D*,D*,W*,D);
API int GetVolumeInformationA(const char*,char*,D,D*,D*,D*,char*,D);
API int GetVolumeInformationByHandleW(H,W*,D,D*,D*,D*,W*,D);
API D GetCompressedFileSizeW(const W*,D*);
API D GetCompressedFileSizeA(const char*,D*);
API int GetFileInformationByHandle(H,H);
API int GetFileInformationByHandleEx(H,D,H,D);
API H CreateFileW(const W*,D,D,H,D,D,H);
API int CloseHandle(H);
API D GetLastError(void);
API void SetLastError(D);
API D NtQueryVolumeInformationFile(H,Result*,H,D,D);
#define CHECK(condition) do { if (!(condition)) return __LINE__; } while(0)
#define ID 0x54524e53
#define TAG 0xabcdef98
#define QUERY(kind,n) NtQueryVolumeInformationFile(file,&io,b,n,kind)
static int same(const W *text,const W *expected,D count) {
    for (D i=0;i<count;++i) if(text[i]!=expected[i]) return 0;
    return 1;
}
D entry(void) {
    W label[12],fs[12];
    D serial=0,limit=0,flags=0;
    label[10]=0x1234; fs[10]=0xabcd;
    CHECK(GetVolumeInformationW(L"C:\\",label,10,&serial,&limit,&flags,fs,10));
    CHECK(same(label,L"Transmute",10) && same(fs,L"Transmute",10));
    CHECK(label[10]==0x1234 && fs[10]==0xabcd);
    // MS-FSCC FileFsAttributeInformation: case preservation and Unicode.
    CHECK(serial==ID && limit==255 && flags==(0x02|0x04));
    char a[11],v[11];
    serial=0;
    CHECK(GetVolumeInformationA("c:\\",a,10,&serial,0,0,v,10) && serial==ID);
    for (D i=0;i<10;++i) CHECK(a[i]=="Transmute"[i] && a[i]==v[i]);
    CHECK(GetVolumeInformationW(0,0,0,&serial,&limit,&flags,0,0) && serial==ID);
    CHECK(GetVolumeInformationW(L"\\\\?\\C:\\",0,0,0,0,0,0,0));
    serial=TAG; label[0]=0x9988;
    CHECK(!GetVolumeInformationW(L"C:\\",label,9,&serial,0,0,fs,10));
    CHECK(GetLastError()!=0 && serial==TAG && label[0]==0x9988);
    CHECK(!GetVolumeInformationW(L"C:\\",label,10,&serial,0,0,fs,9) && serial==TAG && label[0]==0x9988);
    CHECK(!GetVolumeInformationA("Z:\\",0,0,0,0,0,0,0) && GetLastError()==15);
    CHECK(!GetVolumeInformationW(L"C:\\Temp\\",0,0,0,0,0,0,0) && GetLastError()==144);
    CHECK(!GetVolumeInformationByHandleW((H)-1,0,0,0,0,0,0,0) && GetLastError()==6);
    H file=CreateFileW(L"C:\\Temp\\case-Ω.bin",0x80000000,7,0,3,0,0);
    CHECK(file!=(H)-1);
    CHECK(GetVolumeInformationByHandleW(file,label,10,&serial,&limit,&flags,fs,10));
    CHECK(serial==ID && limit==255 && flags==6 && same(label,L"Transmute",10));
    U id[3];
    D legacy[13];
    CHECK(GetFileInformationByHandle(file,legacy) && legacy[7]==serial);
    CHECK(GetFileInformationByHandleEx(file,18,id,24) && id[0]==serial);
    Result io;
    _Alignas(8) B b[80];
    SetLastError(TAG);
    CHECK(!QUERY(1,36) && io.status==0 && io.bytes==36 && *(D*)(b+8)==serial);
    CHECK(*(D*)(b+12)==18 && b[16]==0 && same((W*)(b+18),label,9));
    CHECK(!QUERY(5,30) && io.status==0 && io.bytes==30 && *(D*)b==flags);
    CHECK(*(D*)(b+4)==255 && *(D*)(b+8)==18 && same((W*)(b+12),fs,9));
    b[16]=0xf1;
    CHECK(QUERY(5,16)==0x80000005 && io.status==0x80000005 && io.bytes==16);
    CHECK(*(D*)(b+8)==18 && same((W*)(b+12),fs,2) && b[16]==0xf1);
    CHECK(QUERY(5,15)==0xc0000004 && !io.bytes);
    CHECK(QUERY(1,23)==0xc0000004 && !io.bytes);
    CHECK(QUERY(0xffff,80)==0xc0000003 && !io.bytes && GetLastError()==TAG);
    CHECK(CloseHandle(file));
    D high=TAG;
    CHECK(GetCompressedFileSizeW(L"Temp\\CASE-Ω.bin",&high)==7 && high==0);
    CHECK(GetCompressedFileSizeA("Temp\\large",&high)==37 && high==1);
    SetLastError(TAG);
    CHECK(GetCompressedFileSizeW(L"Temp\\sentinel",&high)==~0u && high==0 && GetLastError()==0);
    high=TAG;
    CHECK(GetCompressedFileSizeW(L"missing",&high)==~0u && GetLastError()==2 && high==TAG);
    CHECK(GetCompressedFileSizeA("Temp\\link",0)==~0u && GetLastError()==5);
    return 0;
}
