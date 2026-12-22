// An owned parent holds keys open across a second x64 process committing
// mutations. A third launch checks the same class, times and original spelling.
typedef unsigned D;
typedef unsigned long long U;
typedef unsigned short W;
typedef void *H;
struct process { H process, thread; D pid, tid; };
#define API __declspec(dllimport)
API int CreateProcessW(const W*,W*,H,H,int,D,H,const W*,D*,struct process*);
API D WaitForSingleObject(H,D);
API int GetExitCodeProcess(H,D*);
API int CloseHandle(H);
API const W *GetCommandLineW(void);
API H GetStdHandle(D);
API int WriteFile(H,const void*,D,D*,H);
API D RegCloseKey(H);
API D RegDeleteKeyW(H,const W*);
API D RegOpenKeyExW(H,const W*,D,D,H*);
#define REGISTRATION(S,T) \
API D RegCreateKeyEx##S(H,const T*,D,const T*,D,D,H,H*,D*); \
API D RegSetValueEx##S(H,const T*,D,D,const void*,D); \
API D RegQueryInfoKey##S(H,T*,D*,D*,D*,D*,D*,D*,D*,D*,D*,U*); \
API D RegEnumKey##S(H,D,T*,D); \
API D RegEnumKeyEx##S(H,D,T*,D*,D*,T*,D*,U*); \
API D RegEnumValue##S(H,D,T*,D*,D*,D*,H,D*)
REGISTRATION(A,char);
REGISTRATION(W,W);

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
#define HKCU ((H)0xffffffff80000001ull)
#define ALL 0xf003f
static const W key_path[]=L"Software\\EnUm-Ω";
static const unsigned char binary[]={0x11,0,0xff};
static const W text[]=L"水雪";
static int wide(const W *a,const W *b) {
    while (*a && *a==*b) ++a,++b;
    return *a==*b;
}
static int narrow(const char *a,const char *b) {
    while (*a && *a==*b) ++a,++b;
    return *a==*b;
}

static D mutate(void) {
    H key,item;
    D created;
    CHECK(!RegOpenKeyExW(HKCU,L"software\\ENUM-ω",0,ALL,&key));
    CHECK(!RegDeleteKeyW(key,L"one"));
    CHECK(!RegCreateKeyExA(key,"One",0,0,0,ALL,0,&item,&created) && created==1);
    CHECK(!RegCloseKey(item));
    CHECK(!RegCreateKeyExA(key,"Été🧪",0,"東京",0,ALL,0,&item,&created) && created==1);
    CHECK(!RegCloseKey(item));
    CHECK(!RegCreateKeyExW(key,L"ÉTÉ🧪\\NestedLeak",0,L"DeepClass",0,ALL,0,&item,0));
    CHECK(!RegCloseKey(item));
    CHECK(!RegSetValueExA(key,"München",0,1,"水雪",sizeof("水雪")));
    CHECK(!RegCloseKey(key));
    return 0;
}

static D inspect(H key,U previous) {
    W name[40],cls[40],data[40];
    char a[40],b[40],bytes[40];
    D keys,maxkey,maxcls,values,maxname,maxdata,security,cn=40,n,kind,size;
    U time,when;
    CHECK(!RegQueryInfoKeyW(key,cls,&cn,0,&keys,&maxkey,&maxcls,&values,&maxname,&maxdata,&security,&time));
    CHECK(cn==4 && wide(cls,L"Δemo") && keys==2 && maxkey==5 && maxcls==2);
    CHECK(values==2 && maxname==7 && maxdata==sizeof(text) && time>previous && security>=20);
    cn=40;
    CHECK(!RegQueryInfoKeyA(key,b,&cn,0,&keys,&maxkey,&maxcls,&values,&maxname,&maxdata,0,&when));
    CHECK(cn==5 && narrow(b,"Δemo") && keys==2 && maxkey==9 && maxcls==6);
    CHECK(values==2 && maxname==8 && maxdata==sizeof(text) && when==time);
    cn=4;
    cls[0]='?';
    CHECK(RegQueryInfoKeyW(key,cls,&cn,0,0,0,0,0,0,0,0,0)==122 && cn==4 && cls[0]=='?');
    D mask=0;
    for (D i=0;i<2;++i) {
        n=cn=40;
        CHECK(!RegEnumKeyExW(key,i,name,&n,0,cls,&cn,&when) && when);
        int multi=wide(name,L"Été🧪");
        CHECK((multi && n==5 && cn==2 && wide(cls,L"東京")) ||
              (wide(name,L"One") && n==3 && !cn && !*cls));
        mask|=1u<<multi;
        CHECK(RegEnumKeyW(key,i,name,n)==234 && !RegEnumKeyW(key,i,name,n+1));
        n=cn=40;
        U same;
        CHECK(!RegEnumKeyExA(key,i,a,&n,0,b,&cn,&same) && same==when);
        CHECK(multi ? n==9 && cn==6 && narrow(a,"Été🧪") && narrow(b,"東京")
                    : n==3 && !cn && narrow(a,"One") && !*b);
        CHECK(RegEnumKeyA(key,i,a,n)==234 && !RegEnumKeyA(key,i,a,n+1));
    }
    CHECK(mask==3 && RegEnumKeyW(key,2,name,40)==259 && RegEnumKeyA(key,~0u,a,40)==259);
    mask=0;
    for (D i=0;i<2;++i) {
        n=40;
        CHECK(!RegEnumValueW(key,i,name,&n,0,&kind,0,&size));
        int multi=kind==1;
        CHECK(multi ? n==7 && size==sizeof(text) && wide(name,L"München")
                    : !n && !*name && size==sizeof(binary) && kind==3);
        mask|=1u<<multi;
        n=40;
        D need=size;
        --size;
        CHECK(RegEnumValueW(key,i,name,&n,0,&kind,data,&size)==234 && size==need);
        n=40;
        CHECK(!RegEnumValueW(key,i,name,&n,0,&kind,data,&size));
        CHECK(multi ? wide(data,text) : data[0]==0x11 && ((unsigned char*)data)[2]==0xff);
        n=size=40;
        CHECK(!RegEnumValueA(key,i,a,&n,0,&kind,bytes,&size));
        CHECK(multi ? n==8 && narrow(a,"München") && size==sizeof("水雪") && narrow(bytes,"水雪")
                    : !n && !*a && kind==3 && size==3 && (unsigned char)bytes[2]==0xff);
    }
    n=40;
    CHECK(mask==3 && RegEnumValueW(key,2,name,&n,0,0,0,0)==259);
    D written;
    CHECK(WriteFile(GetStdHandle((D)-11),&time,sizeof(time),&written,0) && written==sizeof(time));
    return 0;
}

D entry(void) {
    const W *cmd=GetCommandLineW(),*end=cmd;
    while (*end) ++end;
    if (end-cmd>=6 && wide(end-6,L" child")) return mutate();
    H key;
    U then=0;
    if (end-cmd>=6 && wide(end-6,L" check")) {
        CHECK(!RegOpenKeyExW(HKCU,key_path,0,0x20019,&key));
    } else {
        H old;
        D created;
        CHECK(!RegCreateKeyExW(HKCU,key_path,0,L"Δemo",0,ALL,0,&key,&created) && created==1);
        CHECK(!RegCreateKeyExW(key,L"One",0,L"Old",0,ALL,0,&old,0));
        CHECK(!RegSetValueExW(key,0,0,3,binary,sizeof(binary)));
        CHECK(!RegQueryInfoKeyW(key,0,0,0,0,0,0,0,0,0,0,&then) && then);
        struct process p;
        D startup[26]={104},exit;
        W command[]=L"enum.exe child";
        CHECK(CreateProcessW(0,command,0,0,0,0,0,0,startup,&p));
        CHECK(WaitForSingleObject(p.process,8000)==0 && GetExitCodeProcess(p.process,&exit));
        CHECK(CloseHandle(p.process) && CloseHandle(p.thread));
        if (exit) return exit;
        CHECK(RegEnumKeyW(old,0,command,10)==1018 && !RegCloseKey(old));
    }
    D error=inspect(key,then);
    CHECK(!RegCloseKey(key));
    return error;
}
