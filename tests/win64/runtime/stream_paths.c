// One freestanding PE32+ caller, linked separately to each guest CRT.
// Only public Win64 signatures are used. The verifier checks the raw results,
// error cells, current directory and file bytes independently of each other.
typedef unsigned short W;
typedef unsigned long long U;
typedef long long I;
typedef struct Stream F;
typedef void *H;
#define API __declspec(dllimport)
_Static_assert(sizeof(W)==2 && sizeof(int)==4 && sizeof(I)==8 && sizeof(F*)==8, "Win64 ABI");

API int *_errno(void);
API unsigned *__doserrno(void);
API int _get_doserrno(unsigned*);
API int _set_doserrno(unsigned);
API int _access(const char*,int);
API int _waccess(const W*,int);
API int _access_s(const char*,int);
API int _waccess_s(const W*,int);
API int _mkdir(const char*);
API int _wmkdir(const W*);
API int _rmdir(const char*);
API int _wrmdir(const W*);
API int _chdir(const char*);
API int _wchdir(const W*);
API int _chmod(const char*,int);
API int _wchmod(const W*,int);
API char *_getcwd(char*,int);
API W *_wgetcwd(W*,int);
API F *fopen(const char*,const char*);
API int fopen_s(F**,const char*,const char*);
API int _wfopen_s(F**,const W*,const W*);
API F *_fsopen(const char*,const char*,int);
API F *_wfsopen(const W*,const W*,int);
API int _open(const char*,int,...);
API int _wopen(const W*,int,...);
API int _sopen(const char*,int,int,...);
API int _wsopen(const W*,int,int,...);
API int _sopen_s(int*,const char*,int,int,int);
API int _wsopen_s(int*,const W*,int,int,int);
API int _write(int,const void*,unsigned);
API int _close(int);
API int _dup(int);
API F *_fdopen(int,const char*);
API int _fileno(F*);
API I _get_osfhandle(int);
API I _telli64(int);
API I _ftelli64(F*);
API int _fseeki64(F*,I,int);
API int fgetpos(F*,I*);
API int fsetpos(F*,const I*);
API int setvbuf(F*,char*,int,U);
API int fclose(F*);
API int fgetc(F*);
API int fputc(int,F*);
API int ungetc(int,F*);
API int feof(F*);
API int ferror(F*);
API U fread(void*,U,U,F*);
API U fwrite(const void*,U,U,F*);

API H GetStdHandle(unsigned);
API int WriteFile(H,const void*,unsigned,unsigned*,void*);
API int ReadFile(H,void*,unsigned,unsigned*,void*);
API H CreateFileW(const W*,unsigned,unsigned,void*,unsigned,unsigned,H);
API int CloseHandle(H);
API unsigned GetLastError(void);
API unsigned GetCurrentDirectoryW(unsigned,W*);
API H GetModuleHandleW(const W*);
API H GetProcAddress(H,const char*);
API void ExitProcess(unsigned);

#define CHECK(test) do { if (!(test)) ExitProcess(__LINE__); } while (0)
enum {
    WR=1, RW=2, APPEND=8, CREATE=0x100, TRUNCATE=0x200, EXCLUSIVE=0x400, BIN=0x8000,
    DENY_RW=0x10, DENY_WR=0x20, DENY_RD=0x30, SHARE=0x40, READ_ONLY=0x100, WRITE_OK=0x80
};
static int *err;
static unsigned *dos;
typedef struct { I result; int error; unsigned dos_error; I detail; } Record;
_Static_assert(sizeof(Record)==24, "result record");
static Record records[160];
static unsigned count;
static char cwd[32];
static W wide_cwd[32], kernel_cwd[32];
static unsigned char tail[8];

static void reset(void) {
    *err=63;
    *dos=0x456789ab;
}

static void record(I result,I detail) {
    CHECK(count < sizeof(records)/sizeof(*records));
    records[count++] = (Record){result,*err,*dos,detail};
}

// Evaluate the call before reading any of its output parameters.
#define RESULT(call,extra) do { reset(); I result_=(I)(call); record(result_,(I)(extra)); } while (0)
#define RUN(call) RESULT(call,0)

static void paths(void) {
    struct { unsigned value, guard; } out={0,0x76543210};
    CHECK(err && dos && !*err && !*dos && (void*)err!=(void*)dos);
    RUN(_set_doserrno(0xfedcba98u));
    int rc=_get_doserrno(&out.value);
    record(rc,out.value);
    CHECK(out.guard==0x76543210);
    RUN(_get_doserrno(0));
    RUN(_mkdir("Lab"));
    RUN(_wmkdir(L"C:\\LAB"));
    RUN(_chdir("Lab"));
    RUN(_wmkdir(L"猫🌍"));
    RUN(_wchdir(L"猫🌍"));
    RUN(_chdir("absent"));
    RUN(_rmdir("."));
    RUN(_wrmdir(L"C:\\"));
    CHECK(_getcwd(cwd,sizeof(cwd))==cwd && _wgetcwd(wide_cwd,32)==wide_cwd);
    RUN(GetCurrentDirectoryW(32,kernel_cwd));
    RUN(_mkdir("missing/child"));
    RUN(_waccess(L"missing",0));
    RUN(_access_s("missing",4));
    RUN(_waccess_s(L"missing\\child",6));
    RUN(_access("..",1));
    RUN(_waccess_s(L".",8));
    RUN(_access_s(0,0));
    RUN(_wchdir(0));
    RUN(_chmod(".",READ_ONLY));
    RUN(_waccess_s(L".",6));
    RUN(_wchmod(L".",WRITE_OK));
    RUN(_access("C:/LAB/猫🌍",0));
    RUN(_waccess(L"Z:\\absent",0));
    RUN(_access("C:\\..\\seed.bin",0));
    RUN(_wchdir(L"C:\\.transmute"));
    RUN(_access("C:\\jump.bin",4));
    RUN(_chmod("C:\\jump.bin",READ_ONLY));
    RUN(_access_s("\xff",0));
    static const W malformed[]={0xd800,0};
    RUN(_waccess_s(malformed,0));
    RUN(_mkdir("temporary"));
    RUN(_wrmdir(L"TEMPORARY"));
    RUN(_rmdir("temporary"));
}

static void errors(void) {
    // Guard both the 64-bit FILE* and the 32-bit descriptor output slots.
    struct { U left; F *file; U right; } fp={123,(F*)1,456};
    struct { int left, fd, right; } out={123,42,456};
    RESULT(fopen_s(&fp.file,"missing","rb"),fp.file);
    fp.file=(F*)1;
    RESULT(_wfopen_s(&fp.file,L"C:\\jump.bin",L"wb"),fp.file);
    fp.file=(F*)1;
    RESULT(fopen_s(&fp.file,0,"w"),fp.file);
    fp.file=(F*)1;
    RESULT(_wfopen_s(&fp.file,L"unused",0),fp.file);
    fp.file=(F*)1;
    RESULT(fopen_s(&fp.file,"unused","wbt"),fp.file);
    RUN(fopen_s(0,"unused","w"));
    RUN(_fsopen("unused","wb",0x71));
    RUN(_wfsopen(L"",L"rb",SHARE));
    RESULT(_sopen_s(&out.fd,"missing",BIN,SHARE,0),out.fd);
    out.fd=42;
    RESULT(_wsopen_s(&out.fd,L"unused",BIN|CREATE|WR,0,WRITE_OK),out.fd);
    out.fd=42;
    RESULT(_sopen_s(&out.fd,"unused",BIN|CREATE|RW,SHARE,1),out.fd);
    out.fd=42;
    RESULT(_wsopen_s(&out.fd,L"unused",BIN|TRUNCATE,SHARE,0),out.fd);
    out.fd=42;
    RESULT(_sopen_s(&out.fd,0,BIN,SHARE,0),out.fd);
    RUN(_wsopen_s(0,L"unused",BIN|CREATE|WR,SHARE,WRITE_OK));
    RUN(_sopen("unused",BIN|3,SHARE));
    RUN(_wsopen(L"unused",BIN,0x99));
    CHECK(fp.left==123 && fp.right==456 && out.left==123 && out.right==456);
}

static void positions(void) {
    F *f=0;
    RESULT(_wfopen_s(&f,L"曲.bin",L"w+b"),f!=0);
    CHECK(f && _fileno(f)==3 && !setvbuf(f,0,0,16));
    int fd=_fileno(f);
    H h=(H)_get_osfhandle(fd);
    RUN(_open("曲.bin",BIN));
    RUN(fwrite("abc\0\xffZ",1,6,f));
    struct { I before, value, after; } pos={123,-1,456};
    RESULT(fgetpos(f,&pos.value),pos.value);
    RESULT(_ftelli64(f),_telli64(fd));
    I at=1;
    RESULT(fsetpos(f,&at),_telli64(fd));
    RESULT(fgetc(f),_telli64(fd));
    RUN(ungetc('!',f));
    RESULT(fgetpos(f,&pos.value),pos.value);
    RUN(fsetpos(f,&pos.value));
    RUN(fgetc(f));
    RESULT(fread(tail,1,sizeof(tail),f),feof(f)!=0);
    RESULT(fgetpos(f,&pos.value),pos.value);
    RESULT(fsetpos(f,&pos.value),feof(f)!=0);
    RUN(fputc('?',f));
    RUN(_fseeki64(f,0x100000005LL,0));
    RESULT(fgetpos(f,&pos.value),pos.value);
    RUN(fsetpos(f,&at));
    RESULT(fsetpos(f,&pos.value),_telli64(fd));
    at=-1;
    RESULT(fsetpos(f,&at),_ftelli64(f));
    RUN(fgetpos(f,0));
    RUN(fsetpos(f,0));
    RUN(fgetpos(0,&pos.value));
    RUN(fsetpos(0,&pos.value));
    CHECK(pos.before==123 && pos.after==456 && !ferror(f));
    RUN(fclose(f));
    RESULT(fgetpos(f,&pos.value),pos.value);
    RUN(_close(fd));
    unsigned n;
    RESULT(ReadFile(h,tail,1,&n,0),GetLastError());
    f=(F*)1;
    RESULT(fopen_s(&f,"曲.bin","wbx"),f);
    RESULT(fopen_s(&f,"曲.bin","ab"),f!=0);
    CHECK(f && !setvbuf(f,0,0,16));
    at=0;
    CHECK(!fsetpos(f,&at) && fwrite("++",1,2,f)==2);
    RESULT(fgetpos(f,&pos.value),pos.value);
    RUN(fclose(f));

    // CR/LF translation straddles the two-byte input buffer.
    RESULT(fopen_s(&f,"log-☃.txt","wt"),f!=0);
    CHECK(f && fwrite("A\nB\n",1,4,f)==4 && !fclose(f));
    f=_wfsopen(L"log-☃.txt",L"rt",DENY_WR);
    CHECK(f && !setvbuf(f,0,0,2) && fgetc(f)=='A' && fgetc(f)=='\n');
    RESULT(fgetpos(f,&pos.value),pos.value);
    RUN(fgetc(f));
    RESULT(fsetpos(f,&pos.value),_ftelli64(f));
    RUN(fgetc(f));
    RESULT(fputc('!',f),ferror(f)!=0);
    RESULT(fsetpos(f,&pos.value),ferror(f)!=0);
    RUN(fclose(f));
}

static void sharing(void) {
    int fd=-1, other=42;
    RESULT(_wsopen_s(&fd,L"shared.bin",BIN|WR|CREATE|EXCLUSIVE,DENY_RW,READ_ONLY),fd);
    CHECK(fd>=3 && _write(fd,"lock",4)==4);
    int copy=_dup(fd);
    CHECK(copy>=3 && copy!=fd && !_close(fd));
    RESULT(_sopen_s(&other,"shared.bin",BIN,SHARE,0),other);
    RUN(_close(copy));
    RUN(_waccess(L"shared.bin",4));
    RUN(_access_s("SHARED.bin",2));
    RUN(_open("shared.bin",BIN|WR));
    RUN(_wchmod(L"shared.bin",WRITE_OK));
    RUN(_access("shared.bin",6));
    RUN(_chmod("shared.bin",READ_ONLY));
    RUN(_waccess_s(L"shared.bin",6));
    RUN(_chmod("shared.bin",READ_ONLY|WRITE_OK));
    RESULT(_sopen_s(&fd,"shared.bin",BIN|CREATE|EXCLUSIVE|RW,SHARE,WRITE_OK),fd);
    RESULT(_sopen_s(&fd,"shared.bin",BIN,DENY_WR,0),fd);
    CHECK(fd>=3);
    other=_wsopen(L"shared.bin",BIN,SHARE);
    CHECK(other>=3 && other!=fd && !_close(other));
    RUN(_wopen(L"shared.bin",BIN|WR|TRUNCATE));
    RUN(_fsopen("shared.bin","wb",SHARE));
    RESULT(CreateFileW(L"shared.bin",0x40000000u,3,0,2,0,0),GetLastError());
    F *f=_fdopen(fd,"rb");
    CHECK(f && _fileno(f)==fd && fgetc(f)=='l' && !fclose(f));
    RUN(_close(fd));
    fd=_sopen("shared.bin",BIN|WR|APPEND,DENY_RD);
    CHECK(fd>=3);
    RUN(fopen("shared.bin","rb"));
    RESULT(_wsopen_s(&other,L"shared.bin",BIN|WR|APPEND,SHARE,0),other);
    CHECK(other>=3 && other!=fd && _write(other,"!",1)==1 && !_close(other) && !_close(fd));
    H h=CreateFileW(L"shared.bin",0x80000000u,1,0,3,0,0);
    CHECK(h!=(H)-1);
    RESULT(_sopen_s(&fd,"shared.bin",BIN|WR|TRUNCATE,SHARE,0),fd);
    RUN(_wfsopen(L"shared.bin",L"rb",DENY_RW));
    CHECK(CloseHandle(h));
    f=_fsopen("shared.bin","rb",SHARE);
    CHECK(f && fgetc(f)=='l' && !fclose(f));
    RUN(_rmdir("shared.bin"));
    RUN(_chdir(".."));
    RUN(_wrmdir(L"猫🌍"));
    RUN(_wchdir(L"\\"));
    RUN(_access("Lab/猫🌍/shared.bin",6));
}

static void send(const void *p,unsigned size) {
    unsigned written;
    CHECK(WriteFile(GetStdHandle((unsigned)-11),p,size,&written,0) && written==size);
}

int entry(void) {
    H kernel=GetModuleHandleW(L"kernel32.dll");
    CHECK(kernel && !GetProcAddress(kernel,"fgetpos") && !GetProcAddress(kernel,"_waccess"));
    err=_errno();
    dos=__doserrno();
    paths();
    errors();
    positions();
    sharing();
    send(records,count*sizeof(*records));
    send(cwd,sizeof(cwd));
    send(wide_cwd,sizeof(wide_cwd));
    send(kernel_cwd,sizeof(kernel_cwd));
    send(tail,sizeof(tail));
    return 0;
}
