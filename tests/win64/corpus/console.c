// A headless console must still have distinct key records and screen cells.
typedef void *H;
typedef unsigned D;
typedef unsigned short W;
typedef unsigned long long U;
typedef struct { W type,pad; D down; W repeat,key,scan,ch; D state; } Event;
typedef struct { short width,height,x,y; W attr; short left,top,right,bottom,mx,my; } Screen;
_Static_assert(sizeof(Event)==20 && sizeof(Screen)==22,"public Win64 console layout");
#define API __declspec(dllimport)
API D GetLastError(void);
API H GetCurrentProcess(void);
API int DuplicateHandle(H,H,H,H*,D,int,D);
API D WaitForSingleObject(H,D);
API H CreateFileW(const W*,D,D,H,D,D,H);
API int ReadFile(H,H,D,D*,H);
API int WriteFile(H,const void*,D,D*,H);
API int CloseHandle(H);
API D GetFileType(H);
API H GetStdHandle(D);
API int SetStdHandle(D,H);
API int AllocConsole(void);
API int FreeConsole(void);
API int GetConsoleMode(H,D*);
API int SetConsoleMode(H,D);
API D GetConsoleCP(void);
API D GetConsoleOutputCP(void);
API int SetConsoleCP(D);
API int SetConsoleOutputCP(D);
API int ReadConsoleW(H,W*,D,D*,H);
API int ReadConsoleA(H,char*,D,D*,H);
API int WriteConsoleW(H,const W*,D,D*,H);
API int WriteConsoleA(H,const char*,D,D*,H);
API int GetConsoleScreenBufferInfo(H,Screen*);
API int SetConsoleCursorPosition(H,D);
API int SetConsoleTextAttribute(H,W);
API int ReadConsoleOutputCharacterW(H,W*,D,D,D*);
API int ReadConsoleOutputAttribute(H,W*,D,D,D*);
API int FillConsoleOutputCharacterW(H,W,D,D,D*);
API int FillConsoleOutputAttribute(H,W,D,D,D*);
API int WriteConsoleInputW(H,const Event*,D,D*);
API int ReadConsoleInputW(H,Event*,D,D*);
API int PeekConsoleInputW(H,Event*,D,D*);
API int GetNumberOfConsoleInputEvents(H,D*);
API int FlushConsoleInputBuffer(H);
API char *VirtualAlloc(H,U,D,D);
API int VirtualFree(H,U,D);
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
#define KEY(ch,n) {1,0,1,n,0,0,ch,0}
#define CELL(x,y) ((D)(x)|((D)(y)<<16))
static W text[32],attrs[32];
static char bytes[16];
static D n,mode;
static Screen screen;
static Event events[8];

D entry(void) {
    H original=GetStdHandle((D)-11);
    CHECK(!WriteConsoleW(original,L"not printed",11,&n,0) && GetLastError()==6);
    CHECK(!GetConsoleMode(original,&mode) && GetLastError()==6);
    CHECK(AllocConsole() && !AllocConsole() && GetLastError()==5);
    H in=GetStdHandle((D)-10),out=GetStdHandle((D)-11),err=GetStdHandle((D)-12);
    CHECK(in!=out && err!=out && GetFileType(in)==2 && GetFileType(out)==2);
    CHECK(GetConsoleMode(in,&mode) && (mode&7)==7 && GetConsoleMode(out,&mode) && (mode&3)==3);
    CHECK(!SetConsoleMode(in,4) && GetLastError()==87);
    CHECK(GetConsoleCP()==65001 && GetConsoleOutputCP()==65001);
    CHECK(!SetConsoleOutputCP(999999) && GetLastError()==87 && GetConsoleOutputCP()==65001);

    H self=GetCurrentProcess(),copy=0;
    CHECK(DuplicateHandle(self,out,self,&copy,0,0,2) && CloseHandle(out));
    CHECK(!GetConsoleMode(out,&mode) && GetLastError()==6 && SetStdHandle((D)-11,copy));
    H reader=CreateFileW(L"ConOut$",0x80000000,3,0,3,0,0);
    CHECK(reader!=(H)-1 && !WriteConsoleW(reader,L"!",1,&n,0) && GetLastError()==5);
    // A console exists, so it can be "created" too, as freopen does it.
    for (D how=1;how<5;++how) {
        H same=CreateFileW(L"CONOUT$",0x40000000,3,0,how,0x80,0);
        CHECK(same!=(H)-1 && CloseHandle(same));
    }
    CHECK(CreateFileW(L"CONIN$",0x80000000,3,0,0,0x80,0)==(H)-1 && GetLastError()==87);
    CHECK(!WriteConsoleW(in,L"!",1,&n,0) && GetLastError()==6);
    CHECK(!ReadConsoleW(copy,text,4,&n,0) && GetLastError()==6);

    CHECK(SetConsoleTextAttribute(copy,0x1e));
    CHECK(WriteConsoleW(copy,L"AΩ\r\nZ",5,&n,0) && n==5);
    CHECK(WriteConsoleA(err,"π",2,&n,0) && n==2);
    CHECK(WriteFile(copy,"!",1,&n,0) && n==1);
    CHECK(GetConsoleScreenBufferInfo(reader,&screen) && screen.width>=8 &&
          screen.height>=3 && screen.x==3 && screen.y==1 && screen.attr==0x1e);
    CHECK(ReadConsoleOutputCharacterW(reader,text,3,0,&n) && n==3 &&
          text[0]=='A' && text[1]==0x3a9 && text[2]==' ');
    CHECK(ReadConsoleOutputCharacterW(reader,text,3,CELL(0,1),&n) && n==3 &&
          text[0]=='Z' && text[1]==0x3c0 && text[2]=='!');
    CHECK(ReadConsoleOutputAttribute(reader,attrs,3,0,&n) && n==3 && attrs[0]==0x1e && attrs[1]==0x1e);
    CHECK(SetConsoleCursorPosition(copy,CELL(screen.width-1,1)));
    CHECK(WriteConsoleW(copy,L"xy",2,&n,0) && n==2);
    CHECK(ReadConsoleOutputCharacterW(reader,text,2,CELL(screen.width-1,1),&n) &&
          n==2 && text[0]=='x' && text[1]=='y');
    CHECK(!SetConsoleCursorPosition(copy,CELL(0xffff,0)) && GetLastError()==87);
    CHECK(FillConsoleOutputCharacterW(copy,'#',7,CELL(screen.width-2,screen.height-1),&n) && n==2);
    CHECK(FillConsoleOutputAttribute(copy,0x41,2,CELL(0,2),&n) && n==2);
    CHECK(ReadConsoleOutputAttribute(reader,attrs,2,CELL(0,2),&n) && attrs[0]==0x41 && attrs[1]==0x41);
    CHECK(SetConsoleOutputCP(1252) && SetConsoleCursorPosition(copy,CELL(0,2)));
    CHECK(WriteConsoleA(copy,"\x80",1,&n,0) && n==1 && GetConsoleOutputCP()==1252);
    CHECK(ReadConsoleOutputCharacterW(reader,text,1,CELL(0,2),&n) && text[0]==0x20ac);

    static const Event line[]={KEY('a',2),KEY('\b',1),KEY(0x3a9,1),KEY('\r',1)};
    CHECK(WaitForSingleObject(in,0)==258);
    CHECK(WriteConsoleInputW(in,line,4,&n) && n==4 && !WaitForSingleObject(in,0));
    CHECK(GetNumberOfConsoleInputEvents(in,&n) && n==4);
    CHECK(PeekConsoleInputW(in,events,8,&n) && n==4 && events[0].repeat==2 && events[2].ch==0x3a9);
    CHECK(GetNumberOfConsoleInputEvents(in,&n) && n==4);
    CHECK(ReadConsoleW(in,text,2,&n,0) && n==2 && text[0]=='a' && text[1]==0x3a9);
    CHECK(ReadConsoleW(in,text,16,&n,0) && n==2 && text[0]=='\r' && text[1]=='\n');
    CHECK(SetConsoleMode(in,0) && GetConsoleMode(in,&mode) && mode==0);
    static const Event raw[]={KEY(0x20ac,1),KEY('q',2)};
    CHECK(SetConsoleCP(1252) && GetConsoleCP()==1252 && WriteConsoleInputW(in,raw,2,&n) && n==2);
    CHECK(ReadConsoleA(in,bytes,1,&n,0) && n==1 && (unsigned char)bytes[0]==0x80);
    CHECK(ReadFile(in,bytes,2,&n,0) && n==2 && bytes[0]=='q' && bytes[1]=='q');
    CHECK(WriteConsoleInputW(in,line,4,&n) && ReadConsoleInputW(in,events,1,&n) && n==1 &&
          events[0].ch=='a' && events[0].repeat==2);
    CHECK(FlushConsoleInputBuffer(in) && GetNumberOfConsoleInputEvents(in,&n) && !n);
    char *page=VirtualAlloc(0,4096,0x3000,4);
    CHECK(page && WriteConsoleInputW(in,raw,2,&n));
    CHECK(!ReadConsoleW(in,(W*)(page+4095),1,&n,0) && GetLastError()==998 &&
          GetNumberOfConsoleInputEvents(in,&n) && n==2);
    CHECK(!WriteConsoleW(copy,(W*)(page+4095),1,&n,0) && GetLastError()==998 && VirtualFree(page,0,0x8000));
    CHECK(SetStdHandle((D)-11,original) && FreeConsole() && GetStdHandle((D)-11)==original);
    CHECK(!GetConsoleMode(copy,&mode) && GetLastError()==6 && !GetConsoleCP());
    CHECK(AllocConsole() && GetConsoleOutputCP()==65001 && FreeConsole());
    static const char message[]="headless console screen, input, handles OK\n";
    CHECK(WriteFile(original,message,sizeof(message)-1,&n,0) && n==sizeof(message)-1);
    return 0;
}
