// The oracle below computes set membership pixel by pixel. It shares no
// rectangle splitting or clipping implementation with the runtime.
#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style;
    wndproc proc;
    int class_extra, window_extra;
    handle instance, icon, cursor, background;
    const u16 *menu_name, *class_name;
} window_class;
typedef struct { int l,t,r,b; } rect;
typedef struct { handle dc; int erase; rect dirty; int restore,update; u8 reserved[32]; } paint;
IMPORT u16 RegisterClassW(const window_class*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT handle GetDC(handle);
IMPORT handle GetDCEx(handle,handle,u32);
IMPORT int LockWindowUpdate(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT int SaveDC(handle);
IMPORT int RestoreDC(handle,int);
IMPORT handle BeginPaint(handle,paint*);
IMPORT int EndPaint(handle,const paint*);
IMPORT int ValidateRect(handle,const rect*);
IMPORT int GetUpdateRgn(handle,handle,int);
IMPORT int GetUpdateRect(handle,rect*,int);
IMPORT int RedrawWindow(handle,const rect*,handle,u32);
IMPORT int InvalidateRgn(handle,handle,int);
IMPORT int ValidateRgn(handle,handle);
IMPORT int FillRect(handle,const rect*,handle);
IMPORT int FrameRect(handle,const rect*,handle);
IMPORT handle CreateSolidBrush(u32);
IMPORT int DeleteObject(handle);
IMPORT u32 GetPixel(handle,int,int);
IMPORT handle CreateRectRgn(int,int,int,int);
IMPORT handle CreateRectRgnIndirect(const rect*);
IMPORT int CombineRgn(handle,handle,handle,int);
IMPORT int OffsetRgn(handle,int,int);
IMPORT int GetRgnBox(handle,rect*);
IMPORT int PtInRegion(handle,int,int);
IMPORT int RectInRegion(handle,const rect*);
IMPORT int SelectClipRgn(handle,handle);
IMPORT int GetClipRgn(handle,handle);
IMPORT int GetClipBox(handle,rect*);
IMPORT int PtVisible(handle,int,int);
IMPORT int RectVisible(handle,const rect*);
IMPORT int IntersectClipRect(handle,int,int,int,int);
IMPORT int ExcludeClipRect(handle,int,int,int,int);

enum { AND=1, OR, XOR, DIFF, COPY, EMPTY=1, SIMPLE=2, COMPLEX=3, WHITE=0xffffff, RED=0xff };
static const rect a={1,1,6,6}, b={3,2,8,7}, all={0,0,10,8}, gap={3,2,6,6};
static window_class cls;
static handle brush,output;
static int paints,erases,errors;

static int truth(int x,int y,int mode) {
    int left=(x>=1 && x<6 && y>=1 && y<6), right=(x>=3 && x<8 && y>=2 && y<7);
    if (mode==AND) return left&&right;
    if (mode==OR) return left||right;
    if (mode==XOR) return left!=right;
    if (mode==DIFF) return left&&!right;
    return left;
}

static int match(handle region,int mode) {
    for (int y=0;y<8;++y)
        for (int x=0;x<10;++x)
            if (!!PtInRegion(region,x,y)!=truth(x,y,mode)) return 0;
    return 1;
}

static int bounds(rect r) { return r.l==1 && r.t==1 && r.r==8 && r.b==7; }

static u64 proc(handle h,u32 id,u64 w,u64 l) {
    if (id==20) { ++erases; return 1; }
    if (id==15) {
        ++paints;
        paint ps;
        handle dc=BeginPaint(h,&ps);
        rect r;
        // The update region is implicit. Removing a user clip cannot
        // remove the hole in the update region or expand this paint DC.
        if (!dc || ps.erase || !bounds(ps.dirty) || GetClipRgn(dc,output)!=0 ||
            !SelectClipRgn(dc,0) || GetClipBox(dc,&r)!=COMPLEX || !bounds(r) ||
            RectVisible(dc,&gap) || !PtVisible(dc,7,6) || !FillRect(dc,&all,brush) ||
            !EndPaint(h,&ps)) ++errors;
        return 0;
    }
    return DefWindowProcW(h,id,w,l);
}

int entry(void) {
    handle left=CreateRectRgnIndirect(&a), right=CreateRectRgnIndirect(&b);
    output=CreateRectRgn(0,0,0,0);
    rect r;
    if (!left || !right || !output || GetRgnBox(output,&r)!=EMPTY) return 1;
    for (int mode=1;mode<=5;++mode) {
        int kind=mode==AND || mode==COPY ? SIMPLE : COMPLEX;
        if (CombineRgn(output,left,mode==COPY ? 0 : right,mode)!=kind ||
            !match(output,mode) || GetRgnBox(output,&r)!=kind) return 2;
    }
    if (CombineRgn(output,output,right,XOR)!=COMPLEX || !match(output,XOR) ||
        RectInRegion(output,&gap) || !RectInRegion(output,&b)) return 3;
    handle edge=CreateRectRgn(6,1,9,6);
    if (!edge || CombineRgn(edge,left,edge,OR)!=SIMPLE || OffsetRgn(edge,-1,2)!=SIMPLE ||
        GetRgnBox(edge,&r)!=SIMPLE || r.l || r.t!=3 || r.r!=8 || r.b!=8 ||
        CombineRgn(edge,edge,edge,XOR)!=EMPTY || CombineRgn(edge,left,0,AND) ||
        GetRgnBox(edge,&r)!=EMPTY || !DeleteObject(edge)) return 4;
    cls.proc=proc;
    cls.instance=GetModuleHandleW(0);
    cls.class_name=W("RegionTest");
    if (!RegisterClassW(&cls)) return 5;
    handle h=CreateWindowExW(0,cls.class_name,W(""),0x90000000,0,0,10,8,0,0,cls.instance,0);
    if (!h || !ValidateRect(h,0) || GetUpdateRect(h,&r,0)) return 6;
    handle dc=GetDC(h);
    if (!dc || SelectClipRgn(dc,left)!=SIMPLE || !DeleteObject(left) ||
        GetClipRgn(dc,output)!=1 || !match(output,COPY) || !SaveDC(dc) ||
        ExcludeClipRect(dc,2,2,4,4)!=COMPLEX || PtVisible(dc,3,2) ||
        IntersectClipRect(dc,2,2,4,4)!=EMPTY || !RestoreDC(dc,-1) ||
        !PtVisible(dc,3,2) || PtVisible(dc,6,2) || !ReleaseDC(h,dc)) return 7;
    handle owned=CreateRectRgnIndirect(&b);
    dc=GetDCEx(h,owned,0x82);
    if (!dc || DeleteObject(owned) || PtVisible(dc,2,2) || !PtVisible(dc,3,2) ||
        GetClipRgn(dc,output)!=0 || !ReleaseDC(h,dc)) return 8;
    handle mask=CreateRectRgnIndirect(&a);
    brush=CreateSolidBrush(RED);
    if (!mask || !brush || !InvalidateRgn(h,mask,0) || !ValidateRgn(h,mask) ||
        GetUpdateRgn(h,output,0)!=EMPTY || CombineRgn(mask,mask,right,XOR)!=COMPLEX ||
        !RedrawWindow(h,0,mask,5) || !DeleteObject(mask) ||
        GetUpdateRgn(h,output,0)!=COMPLEX || !match(output,XOR) ||
        !GetUpdateRect(h,&r,0) || !bounds(r) || paints || erases) return 9;
    if (!RedrawWindow(h,0,0,0x100) || paints!=1 || erases!=1 || errors ||
        GetUpdateRgn(h,output,0)!=EMPTY || GetUpdateRect(h,&r,0)) return 10;
    dc=GetDC(h);
    for (int y=0;y<8;++y)
        for (int x=0;x<10;++x)
            if (GetPixel(dc,x,y)!=(truth(x,y,XOR) ? RED : WHITE)) return 11;
    // Locking alone causes no damage. A drawing attempt through a locked
    // DC is suppressed and becomes a precise invalidation on unlock.
    if (!ReleaseDC(h,dc) || !LockWindowUpdate(h) || LockWindowUpdate(h) ||
        !LockWindowUpdate(0) || GetUpdateRect(h,&r,0) || !LockWindowUpdate(h)) return 14;
    dc=GetDC(h);
    if (!dc || GetClipBox(dc,&r)!=EMPTY || SelectClipRgn(dc,0)!=EMPTY ||
        !FillRect(dc,&gap,brush) || GetUpdateRect(h,&r,0)) return 15;
    handle bypass=GetDCEx(h,0,0x402);
    if (!bypass || GetPixel(bypass,3,2)!=WHITE || !ReleaseDC(h,bypass) || !LockWindowUpdate(0) ||
        !GetUpdateRect(h,&r,0) || r.l!=3 || r.t!=2 || r.r!=6 || r.b!=6 ||
        GetPixel(dc,3,2)!=WHITE || !ValidateRect(h,0)) return 16;
    // A clip cutting through the frame cannot introduce new boundary
    // pixels on the clip edge. The right and bottom bounds are exclusive.
    handle blue=CreateSolidBrush(0xff0000);
    const rect frame={1,1,7,6}, strip={8,0,9,4}, point={9,7,10,8};
    if (!blue || !FillRect(dc,&all,brush) || !SaveDC(dc) ||
        IntersectClipRect(dc,3,0,10,8)!=SIMPLE || !FrameRect(dc,&frame,blue) ||
        !FrameRect(dc,&strip,blue) || !FrameRect(dc,&point,blue) ||
        FrameRect(dc,&all,0) || !RestoreDC(dc,-1)) return 17;
    for (int y=0;y<8;++y)
        for (int x=0;x<10;++x) {
            int edge=(x>=3 && x<7 && y>=1 && y<6 && (x==6 || y==1 || y==5)) ||
                     (x==8 && y<4) || (x==9 && y==7);
            if (GetPixel(dc,x,y)!=(edge ? 0xff0000 : RED)) return 18;
        }
    if (!DeleteObject(blue)) return 19;
    if (!ReleaseDC(h,dc) || !DestroyWindow(h) || !DeleteObject(output) ||
        !DeleteObject(right) || !DeleteObject(brush)) return 12;
    return PRINT("GUI clipping and redraw OK\n") ? 0 : 13;
}
