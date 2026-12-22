#include "api.h"
int _fltused;
typedef int (*Project)(double,double,double,const double*,const double*,const int*,double*,double*,double*);
typedef handle (*Current)(void);
typedef u32 (*Folder)(handle,int,handle,u32,u16*);
typedef int (*Identity)(void);
typedef void (*Action)(void);
typedef int (*Camera)(u32,char*,int,char*,int);
typedef u32 (*OpenAvi)(handle*,const char*,u32,const void*);
typedef u32 (*Package)(const char*,const char*,u32,void*,void*,void*,void*,void*,void*);
typedef handle (*Capture)(const char*,u32,int,int,int,int,handle,int);
typedef u64 (*Send)(handle,u32,u64,const void*);
static u32 complaint;
static u64 complain(handle window,int id,const char* text) { complaint=window && text && text[0] ? (u32)id : 1; return 0; }
static const double projection[]={2,0,0,0, 0,1,0,0, 0,0,0.5,0, 0,0,0,1};
static const double model[]={1,0,0,0, 0,1,0,0, 0,0,1,0, 0.25,-0.5,0.5,1};
static const double zero[16];
static const int viewport[]={10,20,800,400};
int entry(void) {
    handle gl=LoadLibraryW(W("opengl32")),glu=LoadLibraryW(W("glu32"));
    handle shared=LoadLibraryW(W("shfolder")), parallel=LoadLibraryW(W("vcomp120"));
    handle capture=LoadLibraryW(W("avicap32")),avi=LoadLibraryW(W("avifil32"));
    handle security=LoadLibraryW(W("secur32"));
    if (!gl || !glu || !shared || !parallel || !capture || !avi || !security) return 1;
    Project f=(Project)GetProcAddress(glu,"gluProject"), inv=(Project)GetProcAddress(glu,"gluUnProject");
    Current context=(Current)GetProcAddress(gl,"wglGetCurrentContext");
    Current dc=(Current)GetProcAddress(gl,"wglGetCurrentDC");
    if (!f || !inv || !dc || !context || context() || dc() || GetProcAddress(gl,"gluProject"))return 2;
    double x,y,z;
    if(!f(0.0,0.25,-1.5,model,projection,viewport,&x,&y,&z) || x!=610 || y!=170 || z!=0.25)return 3;
    if(!inv(x,y,z,model,projection,viewport,&x,&y,&z) || x!=0.0 || y!=0.25 || z!=-1.5)return 4;
    if(inv(0,0,0,model,zero,viewport,&x,&y,&z) || f(0,0,0,model,zero,viewport,&x,&y,&z))return 5;
    Identity count=(Identity)GetProcAddress(parallel,"omp_get_num_threads");
    Identity index=(Identity)GetProcAddress(parallel,"omp_get_thread_num");
    if(!count || !index || count()!=1 || index()!=0)return 6;
    Folder folder=(Folder)GetProcAddress(shared,"SHGetFolderPathW");
    u16 path[260];
    if(!folder || folder(0,0x4024,0,0,path) || path[0]!='C' || path[3]!='W')return 7;
    Camera camera=(Camera)GetProcAddress(capture,"capGetDriverDescriptionA");
    if(!camera || camera(0,0,0,0,0))return 8;
    // A capture window without a driver to connect to.
    Capture create=(Capture)GetProcAddress(capture,"capCreateCaptureWindowA");
    Send send=(Send)GetProcAddress(LoadLibraryW(W("user32")),"SendMessageW");
    handle window=create ? create("Capture",0,0,0,160,120,0,0) : 0;
    if(!window || !send(window,0x409,0,&complaint) || send(window,0x408,0,0)!=(u64)&complaint)return 13;
    if(send(window,0x40a,0,0) || complaint || !send(window,0x402,0,(void*)complain))return 14;
    if(send(window,0x40a,0,0) || complaint!=418 || send(window,0x43e,1,0))return 15;
    Action init=(Action)GetProcAddress(avi,"AVIFileInit"), exit=(Action)GetProcAddress(avi,"AVIFileExit");
    OpenAvi open=(OpenAvi)GetProcAddress(avi,"AVIFileOpenA");
    if(!init || !exit || !open)return 9;
    init();init();exit();
    handle result=(handle)42;
    if (!open(&result,"never-created.avi",0,0) || result)return 10;
    exit();
    Package acquire=(Package)GetProcAddress(security,"AcquireCredentialsHandleA");
    u64 token[2]={11,22};
    if(!acquire || acquire(0,"NoSuchProvider",2,0,0,0,0,token,0)!=0x80090305u ||
       token[0]!=11 || token[1]!=22)return 11;
    return PRINT("GLU projection, serial team and offline devices OK\n") ? 0 : 12;
}
