// Restartable conversions, wide streams, strings, environment, temporary
// files, descriptors, child processes and runtime helpers from UCRT and
// MSVCRT. Expected values follow the Microsoft Learn CRT reference.
#include "api.h"

typedef struct { int quot, rem; } div_result;
typedef struct { u32 attrib; long long created, accessed, written, size; char name[260]; } find64;
typedef struct { u32 attrib; long long created, accessed, written; u32 size; u16 name[260]; } wfind64i32;
typedef struct { int sec, min, hour, mday, mon, year, wday, yday, isdst; } tm_fields;

IMPORT int* _errno(void);
IMPORT char* setlocale(int,const char*);
IMPORT u64 mbrtowc(u16*,const char*,u64,u64*);
IMPORT u64 wcrtomb(char*,u16,u64*);
IMPORT u64 mbrlen(const char*,u64,u64*);
IMPORT u16 btowc(int);
IMPORT int wctob(u16);
IMPORT int mbsinit(const u64*);
IMPORT u64 __strncnt(const char*,u64);
IMPORT unsigned char* _mbschr(const unsigned char*,unsigned);
IMPORT void* fopen(const char*,const char*);
IMPORT int fclose(void*);
IMPORT u64 fread(void*,u64,u64,void*);
IMPORT u64 fwrite(const void*,u64,u64,void*);
IMPORT int fseek(void*,long,int);
IMPORT int fputc(int,void*);
IMPORT int fgetc(void*);
IMPORT u16 fputwc(u16,void*);
IMPORT u16 fgetwc(void*);
IMPORT int fputws(const u16*,void*);
IMPORT u16* fgetws(u16*,int,void*);
IMPORT u16 ungetwc(u16,void*);
IMPORT int _putws(const u16*);
IMPORT int fwprintf(void*,const u16*,...);
IMPORT char* strtok(char*,const char*);
IMPORT char* strtok_s(char*,const char*,char**);
IMPORT u16* wcsncat(u16*,const u16*,u64);
IMPORT u16* _wcsrev(u16*);
IMPORT int wcscat_s(u16*,u64,const u16*);
IMPORT int strcoll(const char*,const char*);
IMPORT int wcscoll(const u16*,const u16*);
IMPORT u64 strxfrm(char*,const char*,u64);
IMPORT char* _ultoa(unsigned long,char*,int);
IMPORT int _itow_s(int,u16*,u64,int);
IMPORT div_result div(int,int);
IMPORT unsigned long _byteswap_ulong(unsigned long);
IMPORT u16 _byteswap_ushort(u16);
IMPORT void* _lfind(const void*,const void*,unsigned*,unsigned,int (*)(const void*,const void*));
IMPORT void _swab(char*,char*,int);
IMPORT int _stricmp_l(const char*,const char*,void*);
IMPORT int _atoi_l(const char*,void*);
IMPORT int _putenv_s(const char*,const char*);
IMPORT int getenv_s(u64*,char*,u64,const char*);
IMPORT int _wgetenv_s(u64*,u16*,u64,const u16*);
IMPORT char* _get_narrow_winmain_command_line(void);
IMPORT u16* _get_wide_winmain_command_line(void);
IMPORT int _getdrive(void);
IMPORT char* _getdcwd(int,char*,int);
IMPORT long long _findfirst64(const char*,find64*);
IMPORT int _findnext64(long long,find64*);
IMPORT long long _wfindfirst64i32(const u16*,wfind64i32*);
IMPORT int _findclose(long long);
IMPORT char* _mktemp(char*);
IMPORT char* tmpnam(char*);
IMPORT char* _tempnam(const char*,const char*);
IMPORT void* tmpfile(void);
IMPORT int _eof(int);
IMPORT int _open(const char*,int,...);
IMPORT int _close(int);
IMPORT int _write(int,const void*,unsigned);
IMPORT int _read(int,void*,unsigned);
IMPORT int _chsize(int,long);
IMPORT long _filelength(int);
IMPORT int _umask(int);
IMPORT int _pipe(int*,unsigned,int);
IMPORT void* freopen(const char*,const char*,void*);
IMPORT int freopen_s(void**,const char*,const char*,void*);
IMPORT void setbuf(void*,char*);
IMPORT int _get_stream_buffer_pointers(void*,char***,char***,int**);
IMPORT int _setmaxstdio(int);
IMPORT int _getmaxstdio(void);
IMPORT int system(const char*);
IMPORT void* _popen(const char*,const char*);
IMPORT int _pclose(void*);
IMPORT int _fileno(void*);
IMPORT long long _get_osfhandle(int);
IMPORT void* __acrt_iob_func(unsigned);
IMPORT long long _spawnv(int,const char*,const char* const*);
IMPORT long long _cwait(int*,long long,int);
IMPORT int _callnewh(u64);
IMPORT void* _set_new_handler(int (*)(u64));
IMPORT void* _calloc_base(u64,u64);
IMPORT void _free_base(void*);
IMPORT void* _create_locale(int,const char*);
IMPORT void _free_locale(void*);
IMPORT const u16* __pctype_func(void);
IMPORT unsigned ___lc_collate_cp_func(void);
IMPORT double _j0(double);
IMPORT double _jn(int,double);
IMPORT int _dpcomp(double,double);
IMPORT unsigned _statusfp(void);
IMPORT unsigned _clearfp(void);
IMPORT char* _Getdays(void);
IMPORT char* _Getmonths(void);
IMPORT u64 _Strftime(char*,u64,const char*,const tm_fields*,void*);
IMPORT void free(void*);
IMPORT int fflush(void*);
IMPORT int _kbhit(void);
IMPORT int _ungetch(int);
IMPORT int _getch(void);
IMPORT extern int __mb_cur_max;
IMPORT u32 GetModuleFileNameA(handle,char*,u32);

#define CHECK(test) do { if (!(test)) ExitProcess(__LINE__); } while (0)
#define FAIL (u64)-1

static int same(const void* a, const void* b, u64 n) {
    const u8 *x = a, *y = b;
    for (u64 i = 0; i < n; ++i) if (x[i] != y[i]) return 0;
    return 1;
}
static int equal(const char* a, const char* b) {
    while (*a && *a == *b) ++a, ++b;
    return *a == *b;
}
static int wequal(const u16* a, const u16* b) {
    while (*a && *a == *b) ++a, ++b;
    return *a == *b;
}
static int starts(const char* text, const char* prefix) {
    while (*prefix) if (*text++ != *prefix++) return 0;
    return 1;
}
int _fltused = 0;
static int compare_int(const void* a, const void* b) { return *(const int*)a - *(const int*)b; }
static int new_handler_calls;
static int new_handler(u64 size) { new_handler_calls += (int)size; return 1; }

static void conversions(void) {
    u64 state = 0, wstate = 0;
    u16 wc = 0;
    char bytes[8];
    CHECK(setlocale(0,".UTF-8"));
    CHECK(mbrtowc(&wc,"\xc3",1,&state) == (u64)-2 && !mbsinit(&state));
    CHECK(mbrtowc(&wc,"\xa9",1,&state) == 1 && wc == 0xe9 && mbsinit(&state));
    CHECK(mbrtowc(&wc,"\xf0\x9f\x98\x80",4,&state) == 4 && wc == 0xd83d);
    CHECK(mbrtowc(&wc,"",1,&state) == (u64)-3 && wc == 0xde00 && mbsinit(&state));
    CHECK(mbrlen("\xe2\x82\xac",3,0) == 3 && mbrlen("\xe2\x82",2,0) == (u64)-2);
    CHECK(mbrlen("\xac",1,0) == 1);
    *_errno() = 0;
    CHECK(mbrtowc(&wc,"\xff",1,&state) == FAIL && *_errno() == 42);
    CHECK(wcrtomb(bytes,0xd83d,&wstate) == 0 && wcrtomb(bytes,0xde00,&wstate) == 4);
    CHECK(same(bytes,"\xf0\x9f\x98\x80",4));
    CHECK(wcrtomb(bytes,0x20ac,0) == 3 && same(bytes,"\xe2\x82\xac",3));
    CHECK(btowc('A') == 'A' && btowc(0xe9) == 0xffff && wctob('A') == 'A' && wctob(0xe9) == -1);
    CHECK(setlocale(0,"C"));
    CHECK(mbrtowc(&wc,"\xe9",1,0) == 1 && wc == 0xe9 && btowc(0xe9) == 0xe9 && wctob(0xe9) == 0xe9);
    *_errno() = 0;
    CHECK(wcrtomb(bytes,0x263a,0) == FAIL && *_errno() == 42);
    CHECK(__strncnt("abcdef",4) == 4 && __strncnt("ab",9) == 2);
    const unsigned char* path = (const unsigned char*)"a/b";
    CHECK(_mbschr(path,'/') == path+1 && !_mbschr(path,'z'));
}

static void wide_streams(void) {
    char raw[32];
    u16 line[8];
    CHECK(setlocale(0,".UTF-8"));
    void* f = fopen("wide.txt","w");
    CHECK(f && fputws(W("A\u00e9\n"),f) >= 0);
    CHECK(fputwc(0xd83d,f) == 0xd83d && fputwc(0xde00,f) == 0xde00);
    CHECK(fwprintf(f,W("%d|%s"),42,W("x")) == 4);
    CHECK(!fclose(f));
    CHECK((f = fopen("wide.txt","rb")) != 0);
    CHECK(fread(raw,1,sizeof(raw),f) == 13 && same(raw,"A\xc3\xa9\r\n\xf0\x9f\x98\x80" "42|x",13));
    fclose(f);
    CHECK((f = fopen("wide.txt","r")) != 0);
    CHECK(fgetwc(f) == 'A' && fgetwc(f) == 0xe9);
    CHECK(ungetwc(0xe9,f) == 0xe9 && fgetwc(f) == 0xe9 && fgetwc(f) == '\n');
    CHECK(fgetwc(f) == 0xd83d && fgetwc(f) == 0xde00);
    CHECK(fgetws(line,8,f) == line && wequal(line,W("42|x")) && fgetwc(f) == 0xffff);
    fclose(f);
    CHECK((f = fopen("binary.dat","wb")) != 0 && fputwc(0x263a,f) == 0x263a);
    fclose(f);
    CHECK((f = fopen("binary.dat","rb")) != 0 && fread(raw,1,8,f) == 2 && same(raw,"\x3a\x26",2));
    fclose(f);
    CHECK(setlocale(0,"C"));
}

static void strings(void) {
    char text[] = "  one, two,,three ";
    CHECK(equal(strtok(text," ,"),"one") && equal(strtok(0," ,"),"two"));
    CHECK(equal(strtok(0," ,"),"three") && !strtok(0," ,"));
    char list[] = "a;b", *context;
    CHECK(equal(strtok_s(list,";",&context),"a") && equal(strtok_s(0,";",&context),"b"));
    u16 w[16] = {'a','b',0};
    CHECK(wcsncat(w,W("cdef"),2) == w && wequal(w,W("abcd")));
    CHECK(_wcsrev(w) == w && wequal(w,W("dcba")) && !wcscat_s(w,16,W("!")) && wequal(w,W("dcba!")));
    CHECK(strcoll("abc","abd") < 0 && wcscoll(W("b"),W("a")) > 0 && !strcoll("x","x"));
    char x[8];
    CHECK(strxfrm(x,"hello",8) == 5 && equal(x,"hello") && strxfrm(0,"hello",0) == 5);
    char number[40];
    CHECK(_ultoa(255,number,16) == number && equal(number,"ff"));
    u16 wide[4];
    CHECK(!_itow_s(-12,wide,4,10) && wequal(wide,W("-12")));
    CHECK(_itow_s(12345,wide,4,10) == 34 && !wide[0]);
    div_result d = div(17,-5);
    CHECK(d.quot == -3 && d.rem == 2);
    CHECK(_byteswap_ulong(0x11223344) == 0x44332211 && _byteswap_ushort(0x1122) == 0x2211);
    int values[] = {5,9,2}, key = 9;
    unsigned count = 3;
    CHECK(_lfind(&key,values,&count,4,compare_int) == &values[1]);
    key = 4;
    CHECK(!_lfind(&key,values,&count,4,compare_int));
    char source[4] = {'a','b','c','d'}, swapped[4];
    _swab(source,swapped,4);
    CHECK(same(swapped,"badc",4));
    CHECK(!_stricmp_l("HeLLo","hello",0) && _atoi_l("42",0) == 42 && __mb_cur_max == 1);
}

static void environment(void) {
    u64 need;
    char value[8];
    u16 wide[8];
    CHECK(!_putenv_s("CRTX","value"));
    CHECK(!getenv_s(&need,value,8,"CRTX") && need == 6 && equal(value,"value"));
    CHECK(getenv_s(&need,value,3,"CRTX") == 34 && need == 6);
    CHECK(!getenv_s(&need,0,0,"CRTX") && need == 6);
    CHECK(!getenv_s(&need,value,8,"CRTX_MISSING") && !need && !value[0]);
    CHECK(!_wgetenv_s(&need,wide,8,W("CRTX")) && need == 6 && wequal(wide,W("value")));
    CHECK(!*_get_narrow_winmain_command_line() && !*_get_wide_winmain_command_line());
}

static void files(void) {
    char cwd[260], name[260];
    CHECK(_getdrive() == 3);
    CHECK(_getdcwd(0,cwd,260) == cwd && cwd[0] == 'C' && cwd[1] == ':');
    CHECK(!_getdcwd(4,cwd,260) && *_errno() == 13);
    fclose(fopen("find_a.txt","w"));
    void* f = fopen("find_b.txt","w");
    fputc('x',f);
    fclose(f);
    find64 found;
    long long search = _findfirst64("find_*.txt",&found);
    CHECK(search != -1);
    int a = 0, b = 0;
    for (int i = 0; i < 2; ++i) {
        if (equal(found.name,"find_a.txt")) a = !found.size;
        if (equal(found.name,"find_b.txt")) b = found.size == 1;
        if (!i) CHECK(!_findnext64(search,&found));
    }
    CHECK(a && b && _findnext64(search,&found) == -1 && *_errno() == 2 && !_findclose(search));
    CHECK(_findfirst64("nothing_*.zzz",&found) == -1 && *_errno() == 2);
    wfind64i32 wfound;
    search = _wfindfirst64i32(W("find_b.txt"),&wfound);
    CHECK(search != -1 && wfound.size == 1 && wequal(wfound.name,W("find_b.txt")) && !_findclose(search));
    char pattern[] = "tmpXXXXXX";
    CHECK(_mktemp(pattern) == pattern && pattern[3] == 'a' && !equal(pattern,"tmpXXXXXX"));
    CHECK(tmpnam(name) == name && starts(name,"C:\\Temp\\s"));
    char* temp = _tempnam(0,"pre");
    CHECK(temp && starts(temp,"C:\\Temp\\pre"));
    free(temp);
    CHECK((f = tmpfile()) != 0 && fputc('Q',f) == 'Q' && !fseek(f,0,0) && fgetc(f) == 'Q');
    fclose(f);
    int fd = _open("eof.bin",0x8302,0x180);
    CHECK(fd >= 0 && _write(fd,"xyz",3) == 3 && _eof(fd) == 1);
    CHECK(!_chsize(fd,10) && _filelength(fd) == 10 && !_eof(fd) && !_close(fd));
    CHECK(_eof(fd) == -1 && *_errno() == 9);
    CHECK(_umask(0x80) == 0 && _umask(0) == 0x80);
    int pipe[2];
    char data[4];
    CHECK(!_pipe(pipe,256,0x8000) && _write(pipe[1],"pipe",4) == 4 && _read(pipe[0],data,4) == 4);
    CHECK(same(data,"pipe",4) && !_close(pipe[0]) && !_close(pipe[1]));
    void* first = fopen("reopen1.txt","w");
    void* second = freopen("reopen2.txt","w",first);
    CHECK(second && fputc('Z',second) == 'Z' && !fclose(second));
    void* third;
    CHECK(!freopen_s(&third,"reopen2.txt","r",fopen("reopen1.txt","r")) && fgetc(third) == 'Z');
    fclose(third);
    CHECK((f = fopen("unbuffered.txt","w")) != 0);
    setbuf(f,0);
    char **base, **next;
    int* count;
    CHECK(!_get_stream_buffer_pointers(f,&base,&next,&count));
    CHECK((char*)base == (char*)f+8 && (char*)next == (char*)f && !*base && !*next && !*count);
    CHECK(fputc('u',f) == 'u' && !fclose(f));
    CHECK(_setmaxstdio(1024) == 1024 && _getmaxstdio() == 1024 && _setmaxstdio(5) == -1);
}

static void processes(void) {
    *_errno() = 0;
    CHECK(!system(0) && *_errno() == 2);
    CHECK(system("echo hi") == -1 && *_errno() == 2);
    CHECK(!_popen("dir","r") && *_errno() == 2);
    char self[260];
    CHECK(GetModuleFileNameA(0,self,260) > 0);
    const char* wait[] = {self,"child","7",0};
    CHECK(_spawnv(0,self,wait) == 47);
    const char* later[] = {self,"child","5",0};
    long long child = _spawnv(1,self,later);
    int status = 0;
    CHECK(child > 0 && _cwait(&status,child,0) == child && status == 45);
    // The child of _popen sees the end of its input as soon as _pclose is
    // called, and it does not get the descriptor of an open file.
    void* open = fopen("C:\\held.txt","w");
    CHECK(open && _fileno(open) > 2 && _fileno(open) < 10);
    char command[300];
    int n = 0;
    command[n++] = '"';
    for (int i = 0; self[i]; ++i) command[n++] = self[i];
    for (const char* rest = "\" reader "; *rest; ++rest) command[n++] = *rest;
    command[n++] = (char)('0' + _fileno(open));
    command[n] = 0;
    void* pipe = _popen(command,"w");
    CHECK(pipe && fwrite("hello\n",1,6,pipe) == 6);
    status = _pclose(pipe);
    CHECK(status == 60);
    CHECK(!fclose(open));
    const char* missing[] = {"nothing",0};
    CHECK(_spawnv(0,"C:\\nothing\\here",missing) == -1 && *_errno() == 2);
}

static void runtime(void) {
    CHECK(!_callnewh(8));
    CHECK(!_set_new_handler(new_handler) && _callnewh(8) == 1 && new_handler_calls == 8);
    unsigned char* zero = _calloc_base(4,4);
    CHECK(zero);
    for (int i = 0; i < 16; ++i) CHECK(!zero[i]);
    _free_base(zero);
    void* locale = _create_locale(0,"C");
    CHECK(locale);
    const u16* table = **(const u16***)locale;
    CHECK((table['A'] & 0x101) == 0x101 && (table['5'] & 4) && !(table['z'] & 1));
    _free_locale(locale);
    CHECK(!_create_locale(0,"Klingon_Empire.1234"));
    const u16* ctype = __pctype_func();
    CHECK((ctype['a'] & 0x102) == 0x102 && (ctype[' '] & 8) && (ctype['!'] & 0x10) && !ctype[200]);
    CHECK(___lc_collate_cp_func() == 0);
    CHECK(_j0(0.0) == 1.0 && _jn(1,0.0) == 0.0);
    CHECK(_dpcomp(1.0,2.0) == 1 && _dpcomp(2.0,2.0) == 2 && _dpcomp(3.0,2.0) == 4);
    _clearfp();
    CHECK(!_statusfp());
    char* days = _Getdays();
    CHECK(days && starts(days,":Sun:Sunday:Mon:Monday:") && starts(days+70,""));
    free(days);
    char* months = _Getmonths();
    CHECK(months && starts(months,":Jan:January:Feb:February:"));
    free(months);
    tm_fields when = {0,30,12,25,11,124,3,359,0};
    char date[32];
    CHECK(_Strftime(date,32,"%Y-%m-%d",&when,0) == 10 && equal(date,"2024-12-25"));
    CHECK(!_kbhit() && _ungetch('x') == 'x' && _kbhit() && _getch() == 'x');
}

int entry(void) {
    const char* line = _get_narrow_winmain_command_line();
    if (starts(line,"child ")) ExitProcess(40 + (line[6]-'0'));
    if (starts(line,"reader ")) {
        char text[32];
        const u64 got = fread(text,1,32,__acrt_iob_func(0));
        ExitProcess(_get_osfhandle(line[7]-'0') != -1 ? 1 : got == 6 && starts(text,"hello") ? 60 : 2);
    }
    conversions();
    wide_streams();
    strings();
    environment();
    files();
    processes();
    runtime();
    CHECK(_putws(W("CRT extras OK")) == 0 && !fflush(0));
    ExitProcess(0);
}
