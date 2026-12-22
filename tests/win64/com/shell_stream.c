// Public COM and SHLWAPI ABI. The fixture never receives a host path.
#include "stream.h"

API Stream* SHCreateMemStream(const B*,D);
API D SHCreateStreamOnFileW(const W*,D,Stream**);
API D SHCreateStreamOnFileA(const char*,D,Stream**);
API D SHCreateStreamOnFileEx(const W*,D,D,int,Stream*,Stream**);
API D IStream_Read(Stream*,H,D);
API D IStream_Write(Stream*,const void*,D);
API D IStream_Reset(Stream*);
API D IStream_Size(Stream*,U*);
API D IStream_Copy(Stream*,Stream*,D);
API H GetModuleHandleW(const W*);
API H GetProcAddress(H,const char*);
API H VirtualAlloc(H,U,D,D);
API int VirtualProtect(H,U,D,D*);
API int VirtualFree(H,U,D);
#define READ_ONLY 0u
#define WRITE_ONLY 1u
#define READ_WRITE 2u
#define EXCLUSIVE 0x10u
#define DENY_WRITE 0x20u
#define SHARE 0x40u
#define CREATE 0x1000u
#define ACCESS_DENIED 0x80030005u
#define MISSING 0x80070002u
#define SHARE_VIOLATION 0x80070020u
#define ALREADY_EXISTS 0x80070050u
#define SHORT_TRANSFER 0x80004005u
static const W path[]=L"C:\\work\\δοκιμή-🚋.bin";
static const B pattern[]={0x54,0,0x6f,0x83,0x0d,0x0a,0xff,0x22,0xc0,0x7f,0,0x5e};
static const B patch[]={0x99,0xfe,0x80};
static const B expected[]={0x54,0,0x6f,0x99,0xfe,0x80,0xff,0x22,0xc0,0x7f,0,0x5e,0,0,0,0,0xd3};
static int same(const B* a,const B* b,D bytes) {
    for (D i=0;i<bytes;++i) if (a[i]!=b[i]) return 0;
    return 1;
}
static int same_text(const W* a,const W* b) {
    if (!a || !b) return 0;
    for (D i=0;;++i) if (a[i]!=b[i]) return 0; else if (!b[i]) return 1;
}

static D calls;
static D short_read(H self,void* output,D n,D* done) {
    ++calls;
    if (n) ((B*)output)[0]=0x52;
    if (done) *done=n ? 1 : 0;
    return 0;
}
static D short_write(H self,const void* bytes,D n,D* done) {
    ++calls;
    if (done) *done=n ? n-1 : 0;
    return 0;
}
static D reset(H self,long long where,D from,U* answer) {
    ++calls;
    return !where && !from ? 0 : INVALID_FUNCTION;
}
static D measure(H self,Stat* info,D flags) {
    ++calls;
    if (!(flags&1)) return 0x800300ffu;
    info->size=0x100000008ull;
    return 0;
}
static const StreamTable table={.read=short_read,.write=short_write,.seek=reset,.stat=measure};
static Stream external={&table};

D entry(void) {
    H lib=GetModuleHandleW(L"shlwapi.dll");
    CHECK(lib && GetProcAddress(lib,"SHCreateMemStream") && GetProcAddress(lib,"SHCreateStreamOnFileEx"));
    CHECK(GetProcAddress(lib,"SHCreateMemStream")==GetProcAddress(lib,(const char*)12));
    H ole=GetModuleHandleW(L"ole32.dll");
    CHECK(ole && !GetProcAddress(ole,"SHCreateMemStream") && !GetProcAddress(ole,"SHCreateStreamOnFileEx"));
    B data[32];
    U external_size=0;
    CHECK(!IStream_Reset(&external) && !IStream_Size(&external,&external_size) && external_size==0x100000008ull);
    CHECK(IStream_Read(&external,data,2)==SHORT_TRANSFER && data[0]==0x52);
    CHECK(IStream_Write(&external,pattern,2)==SHORT_TRANSFER && calls==4);
    for (D i=0;i<sizeof(pattern);++i) data[i]=pattern[i];
    Stream *mem=SHCreateMemStream(data,sizeof(pattern)),*a=0,*b=0,*other=0;
    CHECK(mem);
    data[0]=0;
    H handle=(H)1;
    CHECK(FAILED(GetHGlobalFromStream(mem,&handle)) && !handle);
    U size=0,pos=99;
    CHECK(!IStream_Size(mem,&size) && size==sizeof(pattern));
    CHECK(!IStream_Read(mem,data,sizeof(pattern)) && same(data,pattern,sizeof(pattern)));
    D eof=99;
    CHECK(mem->v->read(mem,data,1,&eof)==1 && !eof);
    CHECK(!CreateStreamOnHGlobal(0,1,&other) && other);
    CHECK(!other->v->read(other,data,1,&eof) && !eof);
    CHECK(!IStream_Reset(mem) && !IStream_Copy(mem,other,sizeof(pattern)));
    CHECK(!IStream_Reset(other) && !IStream_Read(other,data,sizeof(pattern)) && same(data,pattern,sizeof(pattern)));
    CHECK(!other->v->release(other));
    CHECK(!IStream_Reset(mem) && !mem->v->clone(mem,&other));
    CHECK(!mem->v->seek(mem,3,0,&pos) && pos==3 && !IStream_Write(mem,patch,sizeof(patch)));
    CHECK(!IStream_Read(other,data,6) && same(data,expected,6));
    CHECK(!other->v->release(other));
    CHECK(!mem->v->release(mem));
    CHECK(!SHCreateMemStream((B*)1,4));
    mem=SHCreateMemStream(0,0);
    CHECK(mem && !IStream_Size(mem,&size) && !size);
    CHECK(!IStream_Write(mem,pattern,sizeof(pattern)) && !IStream_Reset(mem));

    CHECK(SHCreateStreamOnFileW(path,READ_ONLY|SHARE,&a)==MISSING && !a);
    CHECK(SHCreateStreamOnFileW(path,3|CREATE|SHARE,&a)==0x800300ffu && !a);
    CHECK(FAILED(SHCreateStreamOnFileEx(path,READ_WRITE|SHARE,0,1,mem,&a)) && !a);
    CHECK(FAILED(SHCreateStreamOnFileW(L"C:\\link\\escape.bin",CREATE|READ_WRITE|SHARE,&a)) && !a);
    CHECK(FAILED(SHCreateStreamOnFileW(L"C:\\..\\none\\escape.bin",CREATE|READ_WRITE|SHARE,&a)) && !a);
    CHECK(!SHCreateStreamOnFileEx(path,READ_WRITE|EXCLUSIVE,0x80,1,0,&a) && a);
    CHECK(SHCreateStreamOnFileW(path,READ_ONLY|SHARE,&other)==SHARE_VIOLATION && !other);
    U read=0,written=0;
    CHECK(!mem->v->copy(mem,a,sizeof(pattern),&read,&written) && read==sizeof(pattern) && written==read);
    CHECK(!mem->v->release(mem));
    CHECK(!a->v->seek(a,-9,1,&pos) && pos==3);
    // A file stream has no clones and reads a file it writes.
    CHECK(a->v->clone(a,&b)==0x80004001u && !b);
    b=a;
    CHECK(!b->v->lock(b,0,4,2) && !b->v->unlock(b,0,4,2) && b->v->unlock(b,0,4,2)==0x80030021u);
    CHECK(!IStream_Write(b,patch,sizeof(patch)));
    CHECK(!a->v->seek(a,-3,1,&pos) && pos==3 && !IStream_Read(a,data,3) && same(data,patch,3));
    CHECK(SHCreateStreamOnFileW(path,READ_ONLY|SHARE,&other)==SHARE_VIOLATION && !other);
    CHECK(!b->v->seek(b,0x100000080ll,0,&pos) && pos==0x100000080ull);
    CHECK(!b->v->seek(b,4,2,&pos) && pos==16);
    const B last=0xd3;
    CHECK(!IStream_Write(b,&last,1) && !b->v->commit(b,0));
    CHECK(!b->v->size(b,24) && !IStream_Size(b,&size) && size==24);
    CHECK(!b->v->size(b,sizeof(expected)) && !b->v->commit(b,0));
    Stat stat;
    CHECK(!b->v->stat(b,&stat,0) && stat.type==2 && stat.size==sizeof(expected));
    CHECK(stat.mode==(READ_WRITE|EXCLUSIVE) && stat.ctime && stat.mtime && same_text(stat.name,path));
    CoTaskMemFree(stat.name);
    CHECK(!b->v->stat(b,&stat,1) && !stat.name);
    CHECK(!b->v->release(b));
    CHECK(FAILED(SHCreateStreamOnFileW(path,READ_WRITE|CREATE|SHARE,(Stream**)1)));
    CHECK(SHCreateStreamOnFileEx(path,READ_WRITE|SHARE,0,1,0,&a)==ALREADY_EXISTS && !a);
    CHECK(!SHCreateStreamOnFileW(path,READ_ONLY|DENY_WRITE,&a) && a);
    CHECK(SHCreateStreamOnFileW(path,WRITE_ONLY|SHARE,&other)==SHARE_VIOLATION && !other);
    CHECK(!SHCreateStreamOnFileW(path,READ_ONLY|SHARE,&other) && !other->v->release(other));
    CHECK(a->v->size(a,0)==ACCESS_DENIED && IStream_Write(a,&last,1)==ACCESS_DENIED);
    CHECK(a->v->seek(a,-1,1,&pos)==INVALID_FUNCTION);
    D count=0;
    CHECK(a->v->read(a,data,sizeof(data),&count)==1 && count==sizeof(expected) && same(data,expected,count));
    CHECK(IStream_Read(a,data,1)==SHORT_TRANSFER);
    CHECK(!IStream_Reset(a));
    B* page=VirtualAlloc(0,8192,0x3000,4);
    D previous;
    CHECK(page && VirtualProtect(page+4096,4096,1,&previous));
    page[4095]=0xaa;
    CHECK(a->v->read(a,page+4095,4,&count)==STG_INVALID_POINTER && !count && page[4095]==0xaa);
    CHECK(!a->v->seek(a,0,1,&pos) && !pos && VirtualFree(page,0,0x8000));
    CHECK(!IStream_Read(a,data,sizeof(expected)) && same(data,expected,sizeof(expected)));
    CHECK(WriteFile(GetStdHandle(-11),data,sizeof(expected),&count,0) && count==sizeof(expected));
    CHECK(!a->v->release(a));

    CHECK(!SHCreateStreamOnFileA("C:\\work\\other.bin",WRITE_ONLY|CREATE|EXCLUSIVE,&a));
    CHECK(!IStream_Write(a,pattern,sizeof(pattern)) && !IStream_Reset(a));
    CHECK(!a->v->read(a,data,1,&count) && count==1 && data[0]==pattern[0]);
    page=VirtualAlloc(0,8192,0x3000,4);
    CHECK(page && VirtualProtect(page+4096,4096,1,&previous));
    CHECK(!a->v->seek(a,4,2,&pos) && pos==sizeof(pattern)+4);
    CHECK(a->v->write(a,page+4095,4,&count)==STG_INVALID_POINTER && !count);
    CHECK(!IStream_Size(a,&size) && size==sizeof(pattern) && VirtualFree(page,0,0x8000));
    CHECK(!a->v->release(a));
    CHECK(!SHCreateStreamOnFileA("C:\\work\\other.bin",READ_WRITE|CREATE|SHARE,&a));
    CHECK(!IStream_Size(a,&size) && !size && !IStream_Write(a,patch,sizeof(patch)));
    CHECK(!a->v->release(a));
    return 0;
}
