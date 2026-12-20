// Public IDataObject/IDropTarget/IDropSource ABI. The input is private to the
// guest message queue, including the two simulated mouse-button transitions.
#include "ole_clipboard.h"

typedef struct { int x,y; } Point;
typedef struct { D offset; Point point; int nonclient,wide; } Drop;
_Static_assert(sizeof(Drop)==20 && sizeof(Point)==8,"Win64 DROPFILES and POINTL");
API D RegisterDragDrop(H,H);
API D RevokeDragDrop(H);
API D DoDragDrop(Data*,H,D,D*);
API D DragQueryFileW(H,D,W*,D);
API D DragQueryFileA(H,D,char*,D);
API int DragQueryPoint(H,Point*);
API void DragFinish(H);
API void DragAcceptFiles(H,int);
API U GetWindowLongPtrW(H,int);
API int PostMessageW(H,D,U,U);
API int SetCursorPos(int,int);
API int PeekMessageW(H,H,D,D,D);
API int SetKeyboardState(const B*);
#define DROP 0x40100u
#define CANCEL 0x40101u
#define DEFAULT_CURSORS 0x40102u
#define NOT_REGISTERED 0x80040100u
#define HWND_ERROR 0x80040102u
#define REVOKE 2u
#define DESTROY 3u
#define DENY 4u

typedef struct {
    D (*query)(H,IdRef,H*);
    D (*retain)(H);
    D (*release)(H);
    D (*enter)(H,Data*,D,Point,D*);
    D (*over)(H,D,Point,D*);
    D (*leave)(H);
    D (*drop)(H,Data*,D,Point,D*);
} TargetV;
typedef struct {
    D (*query)(H,IdRef,H*);
    D (*retain)(H);
    D (*release)(H);
    D (*proceed)(H,int,D);
    D (*feedback)(H,D);
} SourceV;
typedef struct {
    const TargetV* v;
    D refs,enters,overs,leaves,drops;
    H hwnd;
    Data* value;
} Target;
typedef struct { const SourceV* v; D refs,queries,feedbacks,effects; } Source;
static Target a,b;
static D mode,error;
static const Format file_format={15,0,1,-1,1};
static const W names[]=L"C:\\work\\β.txt\0C:\\work\\γ.bin\0";
static const W first[]=L"C:\\work\\β.txt";
static const W second[]=L"C:\\work\\γ.bin";
static const char narrow[]="C:\\work\\simple.txt\0";

static D write(const void* bytes,D n) {
    D count;
    return WriteFile(GetStdHandle(-11),bytes,n,&count,0) && count==n;
}
static D match(const void* bytes,const void* known,D n) {
    for (D i=0;i<n;++i) if (((const B*)bytes)[i]!=((const B*)known)[i]) return 0;
    return 1;
}
static H make_drop(const void* bytes,D size,D offset,int wide) {
    H handle=GlobalAlloc(0x42,20+size);
    Drop* drop=GlobalLock(handle);
    if (!drop) return 0;
    drop->offset=offset; drop->point.x=-25; drop->point.y=53;
    drop->nonclient=!wide; drop->wide=wide;
    for (D i=0;i<size;++i) ((B*)(drop+1))[i]=((const B*)bytes)[i];
    GlobalUnlock(handle);
    return handle;
}

static D* references(H self) {
    return self==&a || self==&b ? &((Target*)self)->refs : &((Source*)self)->refs;
}
static D unknown(H self,IdRef id,H* out) {
    *out=0;
    if (!same_id(id,&iunknown)) return NO_INTERFACE;
    *out=self;
    ++*references(self);
    return 0;
}
static D retain(H self) { return ++*references(self); }
static D release(H self) { return --*references(self); }
static D enter(H self,Data* data,D keys,Point pt,D* effect) {
    Target* t=self;
    ++t->enters;
    if (t->value || t->refs<2 || !data || data->v->available(data,&file_format)) error=1;
    if (t==&a && (pt.x!=35 || pt.y!=52 || !(keys&1))) error=2;
    if (t==&b && (pt.x!=311 || pt.y!=67)) error=3;
    if (*effect!=3) error=4;
    t->value=data;
    data->v->retain(data);
    if (mode==REVOKE && (RevokeDragDrop(t->hwnd) || t->refs<2)) error=5;
    *effect=mode==DENY ? 4 : 2;
    return 0;
}
static D over(H self,D keys,Point pt,D* effect) {
    Target* t=self;
    ++t->overs;
    if (!t->value || *effect!=3) error=6;
    if (t==&b && (keys&8) && (pt.x!=311 || pt.y!=67)) error=7;
    *effect=mode==DENY ? 4 : (keys&8) ? 1 : 2;
    return 0;
}
static void finish(Target* t) {
    if (!t->value || t->refs<2) error=8;
    else t->value->v->release(t->value);
    t->value=0;
}
static D leave(H self) {
    Target* t=self;
    ++t->leaves;
    finish(t);
    return 0;
}
static D drop(H self,Data* data,D keys,Point pt,D* effect) {
    Target* t=self;
    ++t->drops;
    if (t!=&b || !t->value || data!=t->value || (keys&9)!=8 || pt.x!=312 || pt.y!=69) error=9;
    if (*effect!=3) error=10;
    Medium result={0};
    if (data->v->get(data,&file_format,&result) || !result.handle || result.medium!=1) error=11;
    else {
        H files=result.handle;
        W name[40]; Point p;
        if (!DragQueryPoint(files,&p) || p.x!=-25 || p.y!=53 || DragQueryFileW(files,~0u,0,0)!=2) error=12;
        D n=DragQueryFileW(files,0,0,0);
        if (n+1!=sizeof(first)/2 || DragQueryFileW(files,0,name,40)!=n ||
            !match(name,first,sizeof(first)) || !write(name,sizeof(first))) error=13;
        if (DragQueryFileW(files,1,name,40)+1!=sizeof(second)/2 || !match(name,second,sizeof(second)) ||
            !write(name,sizeof(second))) error=14;
        if (DragQueryFileW(files,2,name,40) || DragQueryFileW(files,1,name,4)!=3 || name[3]) error=15;
        ReleaseStgMedium(&result);
    }
    *effect=1;
    finish(t);
    return 0;
}
static D query(H self,int escape,D keys) {
    ++((Source*)self)->queries;
    if (escape) return CANCEL;
    if (keys&1) return 0;
    if (mode==DESTROY && !DestroyWindow(a.hwnd)) error=16;
    return DROP;
}
static D feedback(H self,D effect) {
    Source* s=self;
    ++s->feedbacks;
    s->effects|=effect;
    if (effect&~3u) error=17;
    return DEFAULT_CURSORS;
}
static const SourceV source_v={unknown,retain,release,query,feedback};
static const TargetV target_v={unknown,retain,release,enter,over,leave,drop};
static Source source={&source_v,1};
static U pack(int x,int y) { return (W)x|((D)(W)y<<16); }
static int begin(void) {
    B keys[256]; U message[6];
    for (D i=0;i<256;++i) keys[i]=0;
    keys[1]=128;
    if (!SetCursorPos(35,52)) return 0;
    while (PeekMessageW(message,0,0x200,0x20e,1)) {}
    return SetKeyboardState(keys);
}

D entry(void) {
    CHECK(!OleInitialize(0));
    H ole=GetModuleHandleW(L"ole32.dll"),shell=GetModuleHandleW(L"shell32.dll");
    CHECK(ole && shell && GetProcAddress(ole,"DoDragDrop") && !GetProcAddress(shell,"DoDragDrop"));
    CHECK(GetProcAddress(shell,"DragQueryFileW") && !GetProcAddress(ole,"DragQueryFileW"));
    H module=GetModuleHandleW(0);
    a.v=b.v=&target_v; a.refs=b.refs=1;
    a.hwnd=CreateWindowExW(0,L"Static",0,0x90000000,20,30,200,100,0,0,module,0);
    b.hwnd=CreateWindowExW(0,L"Static",0,0x90000000,300,50,180,90,0,0,module,0);
    CHECK(a.hwnd && b.hwnd && CreateWindowExW(0,L"Static",0,0x50000000,2,2,90,50,b.hwnd,0,module,0));
    DragAcceptFiles(a.hwnd,1);
    CHECK(GetWindowLongPtrW(a.hwnd,-20)&0x10);
    DragAcceptFiles(a.hwnd,0);
    CHECK(!(GetWindowLongPtrW(a.hwnd,-20)&0x10));
    H raw=make_drop(narrow,sizeof(narrow),20,0);
    Point pos;
    CHECK(raw && !DragQueryPoint(raw,&pos) && pos.x==-25 && pos.y==53);
    char path[40]; W wide[40];
    CHECK(DragQueryFileA(raw,~0u,0,0)==1 && DragQueryFileA(raw,0,path,40)==sizeof(narrow)-2);
    CHECK(match(path,narrow,sizeof(narrow)-1) && DragQueryFileW(raw,0,wide,40)==sizeof(narrow)-2);
    for (D i=0;i<sizeof(narrow)-1;++i) CHECK(wide[i]==(B)narrow[i]);
    DragFinish(raw);
    CHECK(!GlobalLock(raw));
    raw=make_drop(narrow,sizeof(narrow),~0u,0);
    CHECK(!DragQueryFileA(raw,~0u,0,0));
    DragFinish(raw);
    raw=make_drop(names,sizeof(names)-2,20,1);
    CHECK(!DragQueryFileW(raw,~0u,0,0));
    DragFinish(raw);

    raw=make_drop(names,sizeof(names),20,1);
    CHECK(raw && OpenClipboard(a.hwnd) && EmptyClipboard() && SetClipboardData(15,raw)==raw && CloseClipboard());
    Data* value=0;
    CHECK(!OleGetClipboard(&value) && value);
    CHECK(!RegisterDragDrop(a.hwnd,&a) && !RegisterDragDrop(b.hwnd,&b) && a.refs==2 && b.refs==2);
    CHECK(begin());
    CHECK(PostMessageW(a.hwnd,0x200,1,pack(20,18)));
    CHECK(PostMessageW(a.hwnd,0x200,1,pack(291,37)));
    CHECK(PostMessageW(b.hwnd,0x100,17,0));
    CHECK(PostMessageW(b.hwnd,0x202,8,pack(12,19)));
    D effect=~0u;
    CHECK(DoDragDrop(value,&source,3,&effect)==DROP && effect==1);
    CHECK(!error && source.refs==1 && source.queries>=2 && source.feedbacks>=3 && source.effects==3);
    CHECK(a.enters==1 && a.overs && a.leaves==1 && !a.drops && !a.value && a.refs==2);
    CHECK(b.enters==1 && b.overs && !b.leaves && b.drops==1 && !b.value && b.refs==2);

    // The documented effect out parameter is only set for a completed
    // gesture. Cancellation must preserve the caller's prior storage.
    const D sentinel=0x456789ab;
    effect=sentinel;
    CHECK(begin() && PostMessageW(a.hwnd,0x100,27,0));
    CHECK(DoDragDrop(value,&source,3,&effect)==CANCEL && effect==sentinel && !error);
    CHECK(a.enters==2 && a.leaves==2 && !a.value && source.refs==1);
    mode=REVOKE;
    CHECK(begin() && PostMessageW(a.hwnd,0x100,27,0));
    CHECK(DoDragDrop(value,&source,3,&effect)==CANCEL && effect==sentinel && !error);
    CHECK(a.enters==3 && a.leaves==3 && !a.value && a.refs==1 && RevokeDragDrop(a.hwnd)==NOT_REGISTERED);
    CHECK(!RegisterDragDrop(a.hwnd,&a));
    mode=DENY;
    CHECK(begin() && PostMessageW(a.hwnd,0x202,0,pack(17,21)));
    D hr=DoDragDrop(value,&source,3,&effect);
    CHECK(((hr==CANCEL && effect==sentinel) || (hr==DROP && !effect)) && !error && !a.drops && !a.value && a.refs==2);
    effect=sentinel;
    mode=DESTROY;
    CHECK(begin() && PostMessageW(a.hwnd,0x202,0,pack(17,21)));
    hr=DoDragDrop(value,&source,3,&effect);
    CHECK(((hr==CANCEL && effect==sentinel) || (hr==DROP && !effect)) && !error && !a.drops && !a.value);
    CHECK(RevokeDragDrop(a.hwnd)==HWND_ERROR && a.refs==1);
    CHECK(!value->v->release(value) && !OleSetClipboard(0));
    CHECK(DestroyWindow(b.hwnd));
    OleUninitialize();
    CHECK(a.refs==1 && b.refs==1 && source.refs==1 && !error);
    return 0;
}
