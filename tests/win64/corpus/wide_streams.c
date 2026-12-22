// Public Windows x64 CRT call signatures only. No target SDK or CRT headers.
typedef unsigned short W;
typedef unsigned long long U;
typedef long long I;
typedef unsigned char byte;
typedef struct { byte data[48]; } Stream;
typedef struct {
    unsigned dev;
    unsigned short ino, mode, nlink, uid, gid;
    unsigned rdev;
    int size;
    I access, write, creation;
} Stat;
_Static_assert(sizeof(Stat)==48, "Win64 _stat64i32 layout");
#define API __declspec(dllimport)
API int *_errno(void);
API int *__sys_nerr(void);
API const char *const *__sys_errlist(void);
API extern int _sys_nerr;
API extern const char *const _sys_errlist[];
API char *strerror(int);
API int strerror_s(char*,U,int);
API W *_wcserror(int);
API int _wcserror_s(W*,U,int);
API U _msize(void*);
API extern byte *__pioinfo[];
API Stream *__iob_func(void);
API Stream *_wfopen(const W*, const W*);
API int _wopen(const W*, int, ...);
API int _wstat64i32(const W*, Stat*);
API int _fstat64i32(int, Stat*);
API int _fileno(Stream*);
API Stream *_fdopen(int, const char*);
API int _close(int);
API int _dup(int);
API int _dup2(int, int);
API int _read(int, void*, unsigned);
API int _write(int, const void*, unsigned);
API I _lseeki64(int, I, int);
API I _telli64(int);
API I _filelengthi64(int);
API int _commit(int);
API int _chsize_s(int, I);
API int _setmode(int,int);
API I _get_osfhandle(int);
API int _open_osfhandle(I,int);
API W *_wgetcwd(W*,int);
API int fclose(Stream*);
API int ferror(Stream*);
API void clearerr(Stream*);
API int feof(Stream*);
API int getc(Stream*);
API int ungetc(int,Stream*);
API int fputc(int,Stream*);
API int fprintf(Stream*,const char*,...);
API U fread(void*,U,U,Stream*);
API U fwrite(const void*,U,U,Stream*);
API int fseek(Stream*,long,int);
API long ftell(Stream*);
API int fflush(Stream*);
API I CreateFileW(const W*,unsigned,unsigned,void*,unsigned,unsigned,I);
API int ReadFile(I,void*,unsigned,unsigned*,void*);
API int WriteFile(I,const void*,unsigned,unsigned*,void*);
API unsigned GetFileType(I);
API unsigned GetLastError(void);

#define errno (*_errno())
#define REQUIRE(cond) do { if (!(cond)) return __LINE__; } while (0)
#define BIN 0x8000
#define TEXT 0x4000
static const W input[] = L"C:\\Temp\\данни-猫.bin", output[] = L"C:\\Temp\\резултат-猫.bin";
static const W report[] = L"C:\\Temp\\γραμμή.txt";
static byte bytes[128];

static int equal(const char *a,const char *b) {
    while (*a && *a==*b) ++a,++b;
    return *a==*b;
}

// Inspect the exported descriptor rows through guest memory, including
// the second group after _dup2. Discover stride from guest allocation size.
static int visible(int fd, I token, int text) {
    byte *group = __pioinfo[fd/32];
    if (!group) return 0;
    U stride = _msize(group)/32;
    if (stride<9 || stride>4096) return 0;
    byte *row = group+(fd%32)*stride;
    return *(I*)row==token && (row[8]&0x81)==(token==-1 ? 0 : (text ? 0x81 : 1));
}

int main(void) {
    Stream *fp = _wfopen(input,L"rb");
    REQUIRE(fp && _fileno(fp) >= 3);
    REQUIRE(getc(fp) == 0 && ungetc('Q',fp) == 'Q' && ftell(fp) == 0);
    REQUIRE(fread(bytes,2,4,fp)==3 && bytes[0]=='Q' && bytes[1]==13 && bytes[2]==10 &&
            bytes[3]==26 && bytes[4]==255 && bytes[5]=='Z' && feof(fp) && !ferror(fp));
    REQUIRE(ungetc('!',fp)=='!' && !feof(fp) && getc(fp)=='!' && ungetc(-1,fp)==-1);
    REQUIRE(fseek(fp,-2,2)==0 && getc(fp)==255 && ftell(fp)==5);
    REQUIRE(fputc('X',fp)==-1 && ferror(fp));
    clearerr(fp);
    REQUIRE(!ferror(fp) && !feof(fp) && fclose(fp)==0);
    fp = _wfopen(input,L"rt");
    REQUIRE(fp && getc(fp)==0 && getc(fp)==10 && getc(fp)==-1 && feof(fp) && fclose(fp)==0);
    REQUIRE(!_wfopen(L"C:\\missing.bin",L"rb") && errno==2);
    REQUIRE(__sys_nerr()==&_sys_nerr && _sys_nerr>42 && __sys_errlist()==_sys_errlist);
    REQUIRE(equal(_sys_errlist[errno],"No such file or directory"));
    REQUIRE(equal(strerror(13),"Permission denied") && errno==2);
    REQUIRE(equal(strerror(-1),"Unknown error") && equal(strerror(0x7fffffff),"Unknown error"));
    REQUIRE(_wcserror(9)[0]=='B' && _wcserror(9)[1]=='a');
    char narrow[6]={'#','#','#','#','#','#'};
    W wide[6]={'#','#','#','#','#','#'};
    REQUIRE(!strerror_s(narrow,5,13) && equal(narrow,"Perm") && narrow[5]=='#');
    REQUIRE(!_wcserror_s(wide,5,22) && wide[0]=='I' && wide[3]=='a' && !wide[4] && wide[5]=='#');
    REQUIRE(strerror_s(0,0,9)==22 && errno==22);
    REQUIRE(!_wfopen(L"C:\\..\\none\\outside.bin",L"wb") && errno==2);
    REQUIRE(!_wfopen(L"C:\\Temp\\escape.bin",L"wb") && errno==13);

    struct { Stat s; U guard; } record;
    record.guard=0x789abcde12345678ULL;
    REQUIRE(!_wstat64i32(input,&record.s) && record.s.size==6 && record.s.dev==2 &&
            record.s.rdev==2 && (record.s.mode&0xf000)==0x8000 && record.s.nlink==1 &&
            record.s.write==1700000000 && record.guard==0x789abcde12345678ULL);
    REQUIRE(!_wstat64i32(L"C:\\Temp",&record.s) && (record.s.mode&0xf000)==0x4000);
    W cwd[8];
    REQUIRE(_wgetcwd(cwd,8)==cwd && cwd[0]=='C' && cwd[1]==':' && cwd[2]=='\\' && !cwd[3]);
    REQUIRE(!_wgetcwd(cwd,3) && errno==34);

    int fd = _wopen(output,BIN|0x100|0x200|2,0x180);
    REQUIRE(fd>=3 && _write(fd,"0123456789",10)==10);
    REQUIRE(_lseeki64(fd,0x100000005LL,0)==0x100000005LL);
    REQUIRE(_lseeki64(fd,-0x100000003LL,1)==2 && _telli64(fd)==2);
    REQUIRE(_lseeki64(fd,-3,1)==-1 && errno==22 && _telli64(fd)==2);
    I handle = _get_osfhandle(fd);
    unsigned n;
    REQUIRE(visible(fd,handle,0));
    REQUIRE(handle>0 && GetFileType(handle)==1 && WriteFile(handle,"XY",2,&n,0) && n==2);
    REQUIRE(_telli64(fd)==4 && !_commit(fd) && !_chsize_s(fd,8) && _filelengthi64(fd)==8);
    REQUIRE(!_fstat64i32(fd,&record.s) && record.s.size==8);
    REQUIRE(_chsize_s(fd,-1)==22 && errno==22);
    int copy = _dup(fd);
    REQUIRE(copy>=3 && copy!=fd && _get_osfhandle(copy)!=handle);
    REQUIRE(_read(copy,bytes,2)==2 && bytes[0]=='4' && bytes[1]=='5' && _telli64(fd)==6);
    REQUIRE(!_dup2(copy,41) && !_close(copy) && !_close(fd));
    REQUIRE(!ReadFile(handle,bytes,1,&n,0) && GetLastError()==6);
    REQUIRE(_get_osfhandle(fd)==-1 && errno==9 && _lseeki64(fd,0,0)==-1 && errno==9);
    REQUIRE(visible(fd,-1,0) && visible(41,_get_osfhandle(41),0));
    REQUIRE(_setmode(41,TEXT)==BIN && visible(41,_get_osfhandle(41),1));
    REQUIRE(_setmode(41,BIN)==TEXT && _setmode(41,0)==-1 && errno==22);
    fp=_fdopen(41,"r+b");
    REQUIRE(fp && _fileno(fp)==41 && fwrite("!?",1,2,fp)==2 && !fclose(fp));
    REQUIRE(_close(41)==-1 && errno==9);
    handle=CreateFileW(output,0x80000000u,3,0,3,0,0);
    fd=_open_osfhandle(handle,BIN);
    REQUIRE(fd>=3 && _get_osfhandle(fd)==handle && _read(fd,bytes,8)==8 &&
            bytes[2]=='X' && bytes[7]=='?' && !_close(fd));
    REQUIRE(!ReadFile(handle,bytes,1,&n,0) && GetLastError()==6);

    fp=_wfopen(report,L"wt");
    REQUIRE(fp && fprintf(fp,"line %d\n",-12)==9 && !fflush(fp) && !fclose(fp));
    fp=_wfopen(report,L"at");
    REQUIRE(fp && !fseek(fp,0,0) && fwrite("done\n",1,5,fp)==5 && !fclose(fp));
    Stream *stdio=__iob_func();
    REQUIRE(_fileno(stdio+1)==1 && _get_osfhandle(1)==0x101 && visible(1,0x101,1));
    REQUIRE(fprintf(stdio+1,"stdout:%d ",42)==10 && fwrite("ok\n",1,3,stdio+1)==3);
    REQUIRE(_write(2,"stderr:",7)==7 && fprintf(stdio+2,"%04x\n",0x71)==5);
    return 0;
}
