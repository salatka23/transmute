// Distinguish CRT termination, immediate termination and Win32 termination.
typedef struct { unsigned char data[48]; } Stream;
typedef unsigned short W;
#define API __declspec(dllimport)
API int printf(const char*,...);
API int puts(const char*);
API int fprintf(Stream*,const char*,...);
API int setvbuf(Stream*,char*,int,unsigned long long);
API Stream *__iob_func(void);
API int _wopen(const W*,int,...);
API int _close(int);
API int _dup2(int,int);
API int _setmode(int,int);
API void exit(int);
API void _exit(int);
API void ExitProcess(unsigned);
static char buffer[128];

int entry(unsigned mode) {
    if (printf("hello %u\n",mode)!=8 || puts("line")<0) return 1;
    if (_setmode(1,0x8000)!=0x4000 || printf("binary\n")!=7) return 2;
    int fd=_wopen(L"C:\\output-Ω.txt",0x4000|0x100|0x200|1,0x180);
    if (fd<3 || _dup2(fd,1) || _close(fd)) return 3;
    Stream *stdio=__iob_func();
    if (setvbuf(stdio+1,buffer,0,sizeof(buffer)) || setvbuf(stdio+2,0,0x40,128)) return 4;
    if (printf("value %d\n",71)!=9 || puts("two")<0 || fprintf(stdio+2,"tail\n")!=5) return 5;
    if (mode==0) exit(17);
    else if (mode==1) _exit(17);
    else ExitProcess(17);
    return 6;
}
