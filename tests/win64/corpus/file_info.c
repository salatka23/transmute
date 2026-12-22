// Fixed Windows ABI offsets, independent of host headers and host struct packing.
typedef unsigned D;
typedef unsigned char B;
typedef unsigned short W;
typedef unsigned long long U;
typedef void *H;
#define API __declspec(dllimport)
API H CreateFileW(const W*,D,D,H,D,D,H);
API int CreateDirectoryW(const W*,H);
API int MoveFileW(const W*,const W*);
API int GetFileInformationByHandle(H,H);
API int GetFileInformationByHandleEx(H,D,H,D);
API int SetFileInformationByHandle(H,D,H,D);
API int SetFilePointerEx(H,U,U*,D);
API int GetFileSizeEx(H,U*);
API int GetVolumePathNameW(const W*,W*,D);
API int GetVolumePathNameA(const char*,char*,D);
API int CloseHandle(H);
API H GetStdHandle(D);
API int WriteFile(H,const void*,D,D*,H);
API D GetLastError(void);
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
#define INVALID ((H)-1)
#define RW 0xc0000000u
#define GET GetFileInformationByHandleEx
#define SET SetFileInformationByHandle
static const W original[]=L"C:\\Data\\雪.bin", final[]=L"C:\\Data\\Ω.BIN";
static int match(const B *text,D bytes,const W *expected) {
    for (D i=0;i<bytes/2;++i) {
        if (!expected[i] || expected[i]!=((const W*)text)[i]) return 0;
    }
    return !(bytes&1) && !expected[bytes/2];
}
static D word(const B *p) {
    return p[0]|((D)p[1]<<8)|((D)p[2]<<16)|((D)p[3]<<24);
}
static U quad(const B *p) {
    return word(p)|((U)word(p+4)<<32);
}
static int directory(H dir,U id,D kind,D header) {
    _Alignas(8) B buf[512];
    CHECK(!GET(dir,kind,buf,header) && GetLastError()==234);
    CHECK(GET(dir,kind,buf,header+10) && !word(buf) && match(buf+header,word(buf+60),L"."));
    CHECK(GET(dir,kind-1,buf,header+10) && !word(buf) && match(buf+header,word(buf+60),L".."));
    CHECK(GET(dir,kind-1,buf,sizeof buf) && !GET(dir,kind-1,buf,sizeof buf) && GetLastError()==18);
    CHECK(GET(dir,kind,buf,sizeof buf));
    D seen=0,offset=0;
    for (D i=0;i<2;++i) { // the directory itself and its parent
        CHECK(word(buf+offset) && (word(buf+offset+56)&0x10));
        CHECK(match(buf+offset+header,word(buf+offset+60),i ? L".." : L"."));
        offset+=word(buf+offset);
    }
    for (D i=0;i<2;++i) {
        CHECK(offset+header+10<=sizeof buf);
        const B *entry=buf+offset;
        D n=word(entry+60),next=word(entry);
        CHECK(quad(entry+8) && quad(entry+24) && quad(entry+32));
        CHECK(n==10 && !word(entry+64) && !(word(entry+56)&0x10));
        if (match(entry+header,n,L"Ω.BIN")) {
            CHECK(quad(entry+40)==5 && quad(entry+48)>=5);
            CHECK(kind!=11 || (quad(entry+96)==id && !entry[68]));
            CHECK(kind!=20 || (quad(entry+72)==id && !quad(entry+80) && !word(entry+68)));
            seen|=1;
        } else {
            CHECK(match(entry+header,n,L"b.txt") && !quad(entry+40));
            seen|=2;
        }
        CHECK(next==(i ? 0u : (header+10+7)&~7u));
        offset+=next;
    }
    CHECK(seen==3);
    return 0;
}
D entry(void) {
    CHECK(CreateDirectoryW(L"C:\\Data",0));
    H f=CreateFileW(original,RW,7,0,2,0,0);
    CHECK(f!=INVALID);
    D n;
    CHECK(WriteFile(f,"ABCDEF12",8,&n,0) && n==8);
    _Alignas(8) B q[512];
    CHECK(GET(f,18,q,24));
    U id=quad(q+8),volume=quad(q);
    CHECK(id && !quad(q+16) && volume);
    CHECK(GetFileInformationByHandle(f,q) && word(q+28)==volume && word(q+40)==1);
    CHECK((((U)word(q+44)<<32)|word(q+48))==id);
    CHECK(GET(f,1,q,24) && quad(q)>=8 && quad(q+8)==8 && word(q+16)==1 && !q[20] && !q[21]);
    CHECK(GET(f,0,q,40) && quad(q) && quad(q+8) && quad(q+16) && quad(q+24) && (word(q+32)&0x20));
    CHECK(GET(f,9,q,8) && (word(q)&0x20) && !word(q+4));
    CHECK(GET(f,7,q,38) && !word(q) && word(q+4)==14 && quad(q+8)==8 &&
          quad(q+16)>=8 && match(q+24,14,L"::$DATA"));
    CHECK(GET(f,8,q,16) && quad(q)==8 && !quad(q+8));
    CHECK(GET(f,16,q,28) && word(q)==512 && word(q+4)>=512 && word(q+12)>=512);
    CHECK(GET(f,17,q,4) && !word(q));
    CHECK(!GET(f,0,q,39) && GetLastError()==24); // ERROR_BAD_LENGTH
    CHECK(!GET(f,3,q,40) && GetLastError()==87);
    CHECK(!GET(f,10,q,sizeof q) && GetLastError()==267);
    CHECK(!GET(f,2,q,8) && GetLastError()==234 && word(q)==sizeof(original)-6);
    CHECK(GET(f,2,q,sizeof q) && match(q+4,word(q),original+2));
    U size=8192;
    CHECK(SET(f,5,&size,8) && GET(f,1,q,24) && quad(q)>=8192 && quad(q+8)==8);
    size=5;
    CHECK(SET(f,6,&size,8) && GetFileSizeEx(f,&size) && size==5);
    U cursor=0;
    CHECK(SetFilePointerEx(f,0,&cursor,1) && cursor==8);
    CHECK(MoveFileW(original,final));
    CHECK(GET(f,18,q,24) && quad(q+8)==id && quad(q)==volume);
    CHECK(GET(f,2,q,sizeof q) && match(q+4,word(q),final+2));
    CHECK(GET(f,24,q,sizeof q) && match(q+4,word(q),final+2));
    U basic[]={0,133485408000000000ull,133485408000000100ull,133485408000000200ull,0x22};
    CHECK(SET(f,0,basic,40));
    CHECK(GET(f,0,q,40) && quad(q+8)==basic[1] && quad(q+16)==basic[2] &&
          quad(q+24)==basic[3] && word(q+32)==0x22);
    CHECK(GET(f,9,q,8) && word(q)==0x22 && !word(q+4));
    CHECK(CloseHandle(f));
    CHECK(!GET(f,18,q,24) && GetLastError()==6);
    f=CreateFileW(L"data\\ω.bin",0x80000000u,7,0,3,0,0);
    CHECK(f!=INVALID && GET(f,18,q,24) && quad(q+8)==id);
    CHECK(!SET(f,6,&size,8) && GetLastError()==5);
    CHECK(!SET(f,0,basic,40) && GetLastError()==5 && CloseHandle(f));
    H other=CreateFileW(L"Data\\b.txt",RW,7,0,2,0,0);
    CHECK(other!=INVALID && CloseHandle(other));
    H dir=CreateFileW(L"data",1,7,0,3,0x02000000,0);
    CHECK(dir!=INVALID && GET(dir,1,q,24) && q[21] && !q[20]);
    CHECK(GET(dir,23,q,4) && !word(q));
    CHECK(!GET(dir,7,q,sizeof q) && GetLastError()==38);
    D e=directory(dir,id,11,104);
    if (!e) e=directory(dir,id,15,68);
    if (!e) e=directory(dir,id,20,88);
    if (e) return e;
    CHECK(CloseHandle(dir));
    W drive[5];
    char a[4];
    CHECK(GetVolumePathNameW(final,drive,4) && match((B*)drive,6,L"C:\\") && !drive[3]);
    CHECK(GetVolumePathNameA("C:\\Data\\absent",a,3) && a[0]=='C' && a[1]==':' && !a[2]);
    CHECK(WriteFile(GetStdHandle((D)-11),&id,8,&n,0) && n==8);
    return 0;
}
