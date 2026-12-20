// Owned Win64 ABI declarations. Only memory DCs and guest-owned bitmaps.
#include "api.h"

typedef struct { int x,y; } point;
typedef struct { int l,t,r,b; } rect;
typedef struct {
    u32 size;
    int width,height;
    u16 planes,depth;
    u32 compression,length;
    int xres,yres;
    u32 colors,important;
} header;
_Static_assert(sizeof(point)==8 && sizeof(rect)==16 && sizeof(header)==40, "Win64 GDI layout");

IMPORT handle CreateCompatibleDC(handle);
IMPORT int DeleteDC(handle);
IMPORT handle CreateDIBSection(handle,const header*,u32,void**,handle,u32);
IMPORT handle CreateBitmap(int,int,u32,u32,const void*);
IMPORT handle GetStockObject(int);
IMPORT handle SelectObject(handle,handle);
IMPORT handle CreatePen(int,int,u32);
IMPORT handle CreateSolidBrush(u32);
IMPORT int DeleteObject(handle);
IMPORT int SaveDC(handle);
IMPORT int RestoreDC(handle,int);
IMPORT int GdiFlush(void);
IMPORT u32 GetPixel(handle,int,int);
IMPORT u32 SetPixel(handle,int,int,u32);
IMPORT int PatBlt(handle,int,int,int,int,u32);
IMPORT int BitBlt(handle,int,int,int,int,handle,int,int,u32);
IMPORT int SetROP2(handle,int);
IMPORT int GetROP2(handle);
IMPORT u32 SetBkColor(handle,u32);
IMPORT int SetBkMode(handle,int);
IMPORT int FillRect(handle,const rect*,handle);
IMPORT int FrameRect(handle,const rect*,handle);
IMPORT int TextOutW(handle,int,int,const u16*,int);
IMPORT int ExtTextOutW(handle,int,int,u32,const rect*,const u16*,u32,const int*);
IMPORT int GetTextExtentPoint32W(handle,const u16*,int,point*);
IMPORT u32 SetTextAlign(handle,u32);
IMPORT int DrawTextW(handle,const u16*,int,rect*,u32);
IMPORT int GetClipBox(handle,rect*);
IMPORT int GetClipRgn(handle,handle);
IMPORT int GetRgnBox(handle,rect*);
IMPORT handle CreateRectRgn(int,int,int,int);
IMPORT int SelectClipRgn(handle,handle);
IMPORT int IntersectClipRect(handle,int,int,int,int);
IMPORT int ExcludeClipRect(handle,int,int,int,int);
IMPORT int PtVisible(handle,int,int);
IMPORT int RectVisible(handle,const rect*);
IMPORT int MoveToEx(handle,int,int,point*);
IMPORT int GetCurrentPositionEx(handle,point*);
IMPORT int LineTo(handle,int,int);
IMPORT int Polyline(handle,const point*,int);
IMPORT int PolylineTo(handle,const point*,u32);
IMPORT int Polygon(handle,const point*,int);
IMPORT int Rectangle(handle,int,int,int,int);
IMPORT int RoundRect(handle,int,int,int,int,int,int);
IMPORT int Ellipse(handle,int,int,int,int);
IMPORT int SetWindowOrgEx(handle,int,int,point*);
IMPORT int OffsetWindowOrgEx(handle,int,int,point*);
IMPORT int GetWindowOrgEx(handle,point*);
IMPORT int SetViewportOrgEx(handle,int,int,point*);
IMPORT int OffsetViewportOrgEx(handle,int,int,point*);
IMPORT int GetViewportOrgEx(handle,point*);
IMPORT int DPtoLP(handle,point*,int);
IMPORT int LPtoDP(handle,point*,int);
IMPORT int GetPolyFillMode(handle);
IMPORT int SetPolyFillMode(handle,int);
IMPORT u32 GetDCPenColor(handle);
IMPORT u32 SetDCPenColor(handle,u32);
IMPORT u32 GetDCBrushColor(handle);
IMPORT u32 SetDCBrushColor(handle,u32);

enum { WIDTH=48, HEIGHT=32, RED=0x1020e0, GREEN=0x30b020, BLUE=0xc02a10, GOLD=0x20c0f0 };
#define CHECK(test) do { if (!(test)) ExitProcess(__LINE__); } while (0)
static const header top={40,WIDTH,-HEIGHT,1,32}, bottom={40,11,9,1,24};
static handle dc,bitmap,pen,brush,hollow,null_pen;
static void *bits;

static int at(point p,int x,int y) { return p.x==x && p.y==y; }
static int box(rect r,int l,int t,int right,int b) {
    return r.l==l && r.t==t && r.r==right && r.b==b;
}

static void emit(const void *data,u32 size) {
    u32 written=0;
    CHECK(GdiFlush() && WriteFile(GetStdHandle((u32)-11),data,size,&written,0) && written==size);
}

static void begin(void) {
    CHECK(SaveDC(dc)==1);
    // Distinct B,G,R and reserved bytes expose writes through a clipping hole.
    u32 *pixels=bits;
    for (u32 i=0;i<WIDTH*HEIGHT;++i) pixels[i]=0x80000000u | ((0x112233u+i*0x10307u)&0xffffff);
}

static void finish(void) {
    emit(bits,WIDTH*HEIGHT*4);
    CHECK(RestoreDC(dc,1) && !RestoreDC(dc,-1));
}

static void strokes(void) {
    static const point zig[]={{16,1},{24,9},{32,1},{32,9}};
    static const point tail[]={{3,9},{10,9}};
    static const point elbow[]={{35,1},{45,1},{45,9},{40,9},{40,5},{35,5}};
    point p;
    begin();
    CHECK(MoveToEx(dc,1,1,&p) && at(p,0,0) && LineTo(dc,13,1) && LineTo(dc,13,5));
    CHECK(LineTo(dc,1,5) && LineTo(dc,1,2) && MoveToEx(dc,12,3,&p) && at(p,1,2));
    CHECK(LineTo(dc,3,3) && Polyline(dc,zig,4) && GetCurrentPositionEx(dc,&p) && at(p,3,3));
    CHECK(PolylineTo(dc,tail,2) && Polygon(dc,elbow,6) && Rectangle(dc,1,12,14,24));
    CHECK(SelectObject(dc,hollow)==brush && Rectangle(dc,16,12,29,24));
    CHECK(SelectObject(dc,brush)==hollow && SelectObject(dc,null_pen)==pen && Rectangle(dc,31,12,46,24));
    CHECK(GetCurrentPositionEx(dc,&p) && at(p,10,9) && LineTo(dc,47,31));
    CHECK(SelectObject(dc,pen)==null_pen && MoveToEx(dc,-60000000,27,&p) && at(p,47,31));
    CHECK(LineTo(dc,60000000,27) && MoveToEx(dc,0,30,0) && LineTo(dc,11,28) && LineTo(dc,11,28));
    finish();
}

static void mapping(void) {
    static point pts[]={{8,-3},{-5,-4},{42,27}};
    static const rect patch={3,21,8,23}, frame={20,2,28,6};
    point p;
    rect r, hole={12,6,18,14};
    begin();
    CHECK(SetWindowOrgEx(dc,10,-6,&p) && at(p,0,0) && OffsetWindowOrgEx(dc,-2,3,&p) && at(p,10,-6));
    CHECK(SetViewportOrgEx(dc,11,2,&p) && at(p,0,0) && OffsetViewportOrgEx(dc,2,-1,&p) && at(p,11,2));
    CHECK(LPtoDP(dc,pts,3) && at(pts[0],13,1) && at(pts[1],0,0) && at(pts[2],47,31));
    CHECK(DPtoLP(dc,pts,3) && at(pts[0],8,-3) && at(pts[1],-5,-4) && at(pts[2],42,27));
    CHECK(GetClipBox(dc,&r)==2 && box(r,-5,-4,43,28));
    handle region=CreateRectRgn(4,3,44,28);
    CHECK(region && SelectClipRgn(dc,region)==2 && IntersectClipRect(dc,2,1,39,23)==2);
    CHECK(ExcludeClipRect(dc,12,6,18,14)==3 && GetClipBox(dc,&r)==3 && box(r,2,1,39,23));
    CHECK(!RectVisible(dc,&hole) && !PtVisible(dc,14,7) && PtVisible(dc,2,1));
    CHECK(GetClipRgn(dc,region)==1 && GetRgnBox(region,&r)==3 && box(r,7,5,44,27));
    CHECK(DeleteObject(region) && GetPixel(dc,14,7)==~0u && SetPixel(dc,14,7,BLUE)==~0u);
    CHECK(SetDCPenColor(dc,BLUE)==0 && SetDCBrushColor(dc,GOLD)==0xffffff);
    handle second=CreateCompatibleDC(dc);
    CHECK(second && GetDCPenColor(second)==0 && GetDCBrushColor(second)==0xffffff && DeleteDC(second));
    CHECK(Rectangle(dc,0,-2,32,20)); // Ordinary objects ignore the DC colors.
    CHECK(SelectObject(dc,GetStockObject(19))==pen && SelectObject(dc,GetStockObject(18))==brush);
    CHECK(MoveToEx(dc,2,3,0) && SaveDC(dc)==2 && OffsetViewportOrgEx(dc,3,2,0));
    CHECK(GetClipBox(dc,&r)==3 && box(r,-1,-1,36,21));
    CHECK(MoveToEx(dc,-1,5,0) && LineTo(dc,36,5) && Rectangle(dc,18,8,26,15));
    CHECK(SetPolyFillMode(dc,2)==1 && SetDCPenColor(dc,RED)==BLUE && SetDCBrushColor(dc,GREEN)==GOLD);
    CHECK(SelectClipRgn(dc,0)==2 && SetWindowOrgEx(dc,0,0,0) && RestoreDC(dc,-1));
    CHECK(GetCurrentPositionEx(dc,&p) && at(p,2,3) && GetWindowOrgEx(dc,&p) && at(p,8,-3));
    CHECK(GetViewportOrgEx(dc,&p) && at(p,13,1) && GetPolyFillMode(dc)==1 && !PtVisible(dc,14,7));
    CHECK(GetDCPenColor(dc)==BLUE && GetDCBrushColor(dc)==GOLD && SetPixel(dc,35,21,RED)==RED);
    CHECK(PatBlt(dc,21,21,5,2,0xf00021) && GetPixel(dc,21,21)==GOLD);
    CHECK(BitBlt(dc,32,16,5,2,dc,21,21,0xcc0020) && GetPixel(dc,36,17)==GOLD);
    CHECK(FillRect(dc,&patch,brush) && FrameRect(dc,&frame,GetStockObject(18)));
    CHECK(SelectObject(dc,hollow)==GetStockObject(18) && PatBlt(dc,3,21,5,2,0xf00021));
    finish();
}

static void curves(void) {
    point p;
    handle inside=CreatePen(6,3,BLUE);
    begin();
    CHECK(inside && MoveToEx(dc,3,7,0) && Ellipse(dc,1,1,12,10));
    CHECK(SelectObject(dc,hollow)==brush && Ellipse(dc,14,1,25,10));
    CHECK(SelectObject(dc,brush)==hollow && RoundRect(dc,27,1,46,10,8,6));
    CHECK(RoundRect(dc,1,12,12,21,40,40) && SelectObject(dc,inside)==pen);
    CHECK(Rectangle(dc,14,12,25,21) && RoundRect(dc,27,12,46,21,0,6));
    CHECK(SelectObject(dc,pen)==inside && DeleteObject(inside));
    CHECK(IntersectClipRect(dc,7,22,18,31)==2 && Ellipse(dc,1,22,12,31));
    CHECK(GetCurrentPositionEx(dc,&p) && at(p,3,7));
    finish();
}

static void winding(void) {
    // The bridge between the two loops is traversed in both directions.
    static const point loops[]={{1,1},{22,1},{22,14},{1,14},{1,1},
                                {5,4},{18,4},{18,11},{5,11},{5,4}};
    static const point triangle[]={{1,17},{14,17},{1,30}};
    static const point outline[]={{18,17},{29,17},{29,29},{18,29}};
    static const point segment[]={{33,23},{45,23}};
    begin();
    CHECK(SelectObject(dc,null_pen)==pen && GetPolyFillMode(dc)==1 && Polygon(dc,loops,10));
    CHECK(SetPolyFillMode(dc,2)==1 && SetViewportOrgEx(dc,24,0,0) && Polygon(dc,loops,10));
    CHECK(SetViewportOrgEx(dc,0,0,0) && SetPolyFillMode(dc,1)==2 && Polygon(dc,triangle,3));
    CHECK(SelectObject(dc,pen)==null_pen && SelectObject(dc,hollow)==brush);
    CHECK(Polygon(dc,outline,4) && Polygon(dc,segment,2));
    finish();
}

static void mixing(void) {
    begin();
    for (int i=0;i<16;++i) {
        int x=3*i;
        CHECK(SetROP2(dc,i+1)==(i ? i : 13) && GetROP2(dc)==i+1);
        CHECK(MoveToEx(dc,x,1,0) && LineTo(dc,x+3,1) && Rectangle(dc,x,3,x+3,9));
    }
    CHECK(SetROP2(dc,7)==16 && MoveToEx(dc,3,12,0) && LineTo(dc,39,12));
    CHECK(MoveToEx(dc,3,12,0) && LineTo(dc,39,12)); // XOR cancels RGB, touched alpha is cleared.
    CHECK(SetROP2(dc,13)==7 && Rectangle(dc,8,15,8,28) && Ellipse(dc,3,18,30,18));
    handle wide=CreatePen(0,5,BLUE);
    CHECK(wide && SelectObject(dc,wide)==pen && ExcludeClipRect(dc,20,20,23,23)==3);
    CHECK(MoveToEx(dc,10,21,0) && LineTo(dc,34,21) && SelectObject(dc,pen)==wide && DeleteObject(wide));
    point p;
    CHECK(IntersectClipRect(dc,20,20,23,23)==1 && LineTo(dc,40,25));
    CHECK(GetCurrentPositionEx(dc,&p) && at(p,40,25));
    finish();
}

static void failures(void) {
    begin();
    handle stale=CreateCompatibleDC(0);
    point p={17,19}, limits[]={{-67108864,67108863},{0,67108864}};
    CHECK(stale && DeleteDC(stale) && !LineTo(stale,1,1) && GetLastError()==6);
    CHECK(PtVisible(stale,0,0)==-1 && !GetClipBox(stale,0));
    CHECK(!Polyline(0,&p,2) && !PolylineTo(bitmap,&p,1) && !Polygon(brush,&p,2));
    CHECK(!Rectangle(stale,0,0,1,1) && !RoundRect(0,0,0,1,1,2,2) && !Ellipse(bitmap,0,0,1,1));
    CHECK(!SetWindowOrgEx(stale,1,2,&p) && !GetViewportOrgEx(0,&p) && !LPtoDP(stale,&p,1));
    CHECK(!DPtoLP(0,&p,1) && at(p,17,19) && !GetPolyFillMode(brush) && !SetPolyFillMode(dc,3));
    CHECK(GetDCPenColor(stale)==~0u && SetDCPenColor(0,1)==~0u);
    CHECK(GetDCBrushColor(brush)==~0u && SetDCBrushColor(stale,1)==~0u);
    CHECK(!Polygon(dc,&p,1) && !Polyline(dc,&p,-1) && !PolylineTo(dc,&p,0) && !Polygon(dc,0,3));
    CHECK(!PolylineTo(dc,&p,~0u) && !LPtoDP(dc,&p,-1) && !DPtoLP(dc,0,1));
    CHECK(LPtoDP(dc,limits,1) && !DPtoLP(dc,limits+1,1) && !LPtoDP(dc,limits,2));
    CHECK(SetWindowOrgEx(dc,0x7fffffff,0,0) && !OffsetWindowOrgEx(dc,1,0,0));
    CHECK(!DPtoLP(dc,&p,1) && at(p,17,19) && SetWindowOrgEx(dc,0,0,&p) && at(p,0x7fffffff,0));

    u8 *pages=VirtualAlloc(0,8192,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
    CHECK(pages);
    point *edge=(point*)(pages+4088), *split=(point*)(pages+4092);
    edge[0]=(point){3,4};
    edge[1]=(point){7,8};
    CHECK(SetViewportOrgEx(dc,2,1,0) && LPtoDP(dc,edge,2) && at(edge[0],5,5) && at(edge[1],9,9));
    CHECK(DPtoLP(dc,edge,2) && at(edge[0],3,4) && at(edge[1],7,8));
    u32 old;
    CHECK(VirtualProtect(pages+4096,4096,PAGE_READONLY,&old));
    CHECK(!LPtoDP(dc,edge,2) && GetLastError()==998 && at(edge[0],3,4) && at(edge[1],7,8));
    CHECK(VirtualProtect(pages+4096,4096,1,&old) && MoveToEx(dc,15,20,0));
    CHECK(!SetWindowOrgEx(dc,10,11,split) && !OffsetViewportOrgEx(dc,5,6,split));
    CHECK(!MoveToEx(dc,0,0,split) && !GetCurrentPositionEx(dc,split) && !GetWindowOrgEx(dc,split));
    CHECK(!GetClipBox(dc,(rect*)edge) && !Polygon(dc,edge,2) && !Polyline(dc,edge,2));
    CHECK(!PolylineTo(dc,edge,2) && !DPtoLP(dc,edge,2) && at(edge[0],3,4));
    CHECK(GetViewportOrgEx(dc,&p) && at(p,2,1) && GetWindowOrgEx(dc,&p) && at(p,0,0));
    CHECK(VirtualFree(pages,0,MEM_RELEASE) && SetViewportOrgEx(dc,0,0,0));

    // The path starts in one writable row and ends on the read-only page.
    CHECK(VirtualProtect((u8*)bits+4096,4096,PAGE_READONLY,&old));
    CHECK(!LineTo(dc,15,24) && GetLastError()==998 && GetCurrentPositionEx(dc,&p) && at(p,15,20));
    CHECK(VirtualProtect((u8*)bits+4096,4096,old,&old));
    finish();
}

static void storage(void) {
    void *rows=0;
    handle padded=CreateDIBSection(dc,&bottom,0,&rows,0,0);
    CHECK(padded && rows && SelectObject(dc,padded)==bitmap);
    for (int i=0;i<9*36;++i) ((u8*)rows)[i]=0x55;
    CHECK(Rectangle(dc,0,0,8,5) && MoveToEx(dc,10,8,0) && LineTo(dc,5,8));
    emit(rows,9*36);
    handle ddb=CreateBitmap(40,4,1,32,0), dots=CreatePen(2,0,RED);
    CHECK(ddb && dots && SelectObject(dc,ddb)==padded && DeleteObject(padded));
    CHECK(SelectObject(dc,dots)==pen && SetBkColor(dc,GOLD)==0xffffff && SetBkMode(dc,1)==2);
    CHECK(MoveToEx(dc,0,1,0) && LineTo(dc,40,1) && SetBkMode(dc,2)==1);
    CHECK(MoveToEx(dc,0,2,0) && LineTo(dc,40,2));
    int gaps=0;
    for (int i=0;i<40;++i) {
        u32 a=GetPixel(dc,i,1),b=GetPixel(dc,i,2);
        CHECK((a==RED && b==RED) || (a==0 && b==GOLD));
        if (!a) ++gaps;
    }
    CHECK(gaps && gaps<40 && SelectObject(dc,pen)==dots && DeleteObject(dots));
    CHECK(SelectObject(dc,bitmap)==ddb && DeleteObject(ddb));
}

static void translated_text(void) {
    // Compare the same two glyphs side by side. Keep the font metrics
    // independent of the host font selection and OS rasterizer version.
    point p,extent;
    rect left={12,4,23,23}, right={12,2,23,21}, calc=right;
    static const rect first={1,25,11,30}, second={1,23,11,28};
    CHECK(SaveDC(dc)==1 && PatBlt(dc,0,0,WIDTH,HEIGHT,0xff0062));
    CHECK(SetBkMode(dc,1)==2 && SetBkColor(dc,BLUE)==0xffffff);
    CHECK(TextOutW(dc,4,4,W("A"),1) && DrawTextW(dc,W("B"),1,&left,0x20));
    CHECK(ExtTextOutW(dc,0,0,6,&first,0,0,0));
    CHECK(SetWindowOrgEx(dc,2,1,0) && SetViewportOrgEx(dc,26,3,0));
    CHECK(SetTextAlign(dc,1)==0 && MoveToEx(dc,4,2,0));
    CHECK(GetTextExtentPoint32W(dc,W("A"),1,&extent) && TextOutW(dc,999,999,W("A"),1));
    CHECK(GetCurrentPositionEx(dc,&p) && at(p,4+extent.x,2) && SetTextAlign(dc,0)==1);
    CHECK(DrawTextW(dc,W("B"),1,&calc,0x420) && calc.l==12 && calc.t==2);
    CHECK(DrawTextW(dc,W("B"),1,&right,0x20) && ExtTextOutW(dc,0,0,6,&second,0,0,0));
    CHECK(RestoreDC(dc,-1) && GdiFlush());
    u32 *pixels=bits;
    int a=0,b=0;
    for (int y=0;y<HEIGHT;++y) {
        for (int x=0;x<WIDTH/2;++x) {
            u32 value=pixels[y*WIDTH+x];
            CHECK(value==pixels[y*WIDTH+x+WIDTH/2]);
            if (y<23 && value!=0xffffff) {
                if (x<12) ++a;
                else ++b;
            }
        }
    }
    CHECK(a && b && GetPixel(dc,1,25)==BLUE && GetPixel(dc,34,29)==BLUE && GetPixel(dc,35,29)==0xffffff);
}

int entry(void) {
    handle gdi=GetModuleHandleW(W("gdi32.dll")), kernel=GetModuleHandleW(W("kernel32.dll"));
    CHECK(gdi && kernel && GetProcAddress(gdi,"LineTo") && !GetProcAddress(kernel,"LineTo"));
    dc=CreateCompatibleDC(0);
    bitmap=CreateDIBSection(dc,&top,0,&bits,0,0);
    pen=CreatePen(0,0,RED);
    brush=CreateSolidBrush(GREEN);
    hollow=GetStockObject(5);
    null_pen=GetStockObject(8);
    CHECK(dc && bitmap && bits && pen && brush && hollow && null_pen);
    handle original=SelectObject(dc,bitmap), black=SelectObject(dc,pen), white=SelectObject(dc,brush);
    CHECK(original && black==GetStockObject(7) && white==GetStockObject(0));
    strokes();
    mapping();
    curves();
    winding();
    mixing();
    failures();
    translated_text();
    storage();
    CHECK(SelectObject(dc,original)==bitmap && SelectObject(dc,black)==pen && SelectObject(dc,white)==brush);
    CHECK(DeleteObject(bitmap) && DeleteObject(pen) && DeleteObject(brush) && DeleteDC(dc));
    return 0;
}
