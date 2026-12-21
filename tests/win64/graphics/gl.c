// Fixed-function OpenGL from a freestanding Win64 PE. Coordinates in
// glReadPixels start at bottom left. The guest DC starts at top left.
#include "api.h"
int _fltused;

typedef struct {
    u16 size,version;
    u32 flags;
    u8 type,bits,red,red_shift,green,green_shift,blue,blue_shift,alpha,alpha_shift;
    u8 accum,r_accum,g_accum,b_accum,a_accum,depth,stencil,aux,layer,reserved;
    u32 layer_mask,visible,damage;
} pixel_format;
_Static_assert(sizeof(pixel_format)==40,"Win64 pixel descriptor");

IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT u32 GetPixel(handle,int,int);
IMPORT int ChoosePixelFormat(handle,const pixel_format*);
IMPORT int DescribePixelFormat(handle,int,u32,pixel_format*);
IMPORT int SetPixelFormat(handle,int,const pixel_format*);
IMPORT int GetPixelFormat(handle);
IMPORT int SwapBuffers(handle);
IMPORT handle wglCreateContext(handle);
IMPORT int wglShareLists(handle,handle);
IMPORT int wglMakeCurrent(handle,handle);
IMPORT handle wglGetCurrentContext(void);
IMPORT handle wglGetCurrentDC(void);
IMPORT int wglDeleteContext(handle);
IMPORT void* wglGetProcAddress(const char*);
IMPORT const char* glGetString(u32);
IMPORT void glGetIntegerv(u32,int*);
IMPORT u32 glGetError(void);
IMPORT void glViewport(int,int,int,int);
IMPORT void glClearColor(float,float,float,float);
IMPORT void glClear(u32);
IMPORT void glEnable(u32);
IMPORT void glDisable(u32);
IMPORT void glBegin(u32);
IMPORT void glColor3f(float,float,float);
IMPORT void glColor3fv(const float*);
IMPORT void glVertex2f(float,float);
IMPORT void glVertex3fv(const float*);
IMPORT void glEnd(void);
IMPORT void glFinish(void);
IMPORT void glPixelStorei(u32,int);
IMPORT void glReadPixels(int,int,int,int,u32,u32,void*);

IMPORT u32 glGenLists(int);
IMPORT u8 glIsList(u32);
IMPORT void glNewList(u32,u32);
IMPORT void glEndList(void);
IMPORT void glCallList(u32);
IMPORT void glDeleteLists(u32,int);
IMPORT void glGetDoublev(u32,double*);
IMPORT void glGetFloatv(u32,float*);
IMPORT void glGetBooleanv(u32,u8*);
IMPORT void glMatrixMode(u32);
IMPORT void glLoadIdentity(void);
IMPORT void glOrtho(double,double,double,double,double,double);
IMPORT void glPushMatrix(void);
IMPORT void glPopMatrix(void);
IMPORT void glTranslatef(float,float,float);
IMPORT void glScalef(float,float,float);
IMPORT void glColor4ub(u8,u8,u8,u8);
IMPORT void glScissor(int,int,int,int);

enum { WIDTH=64, HEIGHT=48, RGBA=0x1908, RGB=0x1907, UBYTE=0x1401 };
static const pixel_format requested={40,1,0x25,0,32};
static const float blue[]={0,0,1}, last[]={-1,1,0};
static u32 pixels[WIDTH*HEIGHT];
static u8 packed[24];

static u32 expected(u32 x,u32 y) {
    // At pixel centers the three weights have the common denominator
    // 384. The diagonal avoids all centers and no component hits a tie.
    u32 g=3*(2*x+1), b=4*(2*y+1);
    if (g+b>384) return 0xff000000;
    u32 r=384-g-b;
    return 0xff000000 | ((255*r+192)/384) | ((255*g+192)/384<<8) | ((255*b+192)/384<<16);
}

static int shared_list(handle dc,handle first,handle second) {
    u32 id=glGenLists(1);
    if (!id || !glIsList(id)) return 0; // glGenLists creates an empty list
    glNewList(id,0x1300); // GL_COMPILE
    glBegin(7);
    glColor4ub(0x20,0x80,0xe0,0xff);
    glVertex2f(0,0); glVertex2f(1,0); glVertex2f(1,1); glVertex2f(0,1);
    glEnd();
    glEndList();
    if (glGetError() || !glIsList(id) || !wglMakeCurrent(dc,second) || !glIsList(id)) return 0;
    glViewport(0,0,WIDTH,HEIGHT);
    glDisable(0xbd0);
    glClearColor(0,0,0,1);
    glClear(0x4000);
    glMatrixMode(0x1701);
    glLoadIdentity();
    // Two stack arguments after the Win64 XMM0..3 arguments.
    glOrtho(0,WIDTH,0,HEIGHT,-1,1);
    glMatrixMode(0x1700);
    glPushMatrix();
    glTranslatef(6,4,0);
    glScalef(8,6,1);
    double model[16];
    float viewport[4];
    u8 enabled=0;
    glGetDoublev(0xba6,model);
    glGetFloatv(0xba2,viewport);
    if (model[0]!=8 || model[5]!=6 || model[12]!=6 || model[13]!=4 || model[15]!=1 ||
        viewport[2]!=WIDTH || viewport[3]!=HEIGHT) return 0;
    glEnable(0xc11); // GL_SCISSOR_TEST
    glScissor(8,6,4,12);
    glGetBooleanv(0xc11,&enabled);
    if (!enabled) return 0;
    glCallList(id);
    glPopMatrix();
    glReadPixels(0,0,WIDTH,HEIGHT,RGBA,UBYTE,pixels);
    if (glGetError()) return 0;
    for (u32 y=0;y<HEIGHT;++y) for (u32 x=0;x<WIDTH;++x) {
        const u32 color=x>=8 && x<12 && y>=6 && y<10 ? 0xffe08020 : 0xff000000;
        if (pixels[y*WIDTH+x]!=color) return 0;
    }
    glDeleteLists(id,1);
    return !glIsList(id) && wglMakeCurrent(dc,first) && !glIsList(id) && !glGetError();
}

typedef struct { handle dc,ctx; } owned_context;
static u32 separate_thread(void* address) {
    const owned_context* active=(const owned_context*)address;
    if (wglGetCurrentContext() || wglGetCurrentDC() || glGetString(0x1f02)) return 1;
    if (wglMakeCurrent(active->dc,active->ctx) || GetLastError()!=170) return 2;
    if (wglDeleteContext(active->ctx) || GetLastError()!=170) return 3;
    return wglGetCurrentContext() ? 4 : 0;
}

int entry(void) {
    if (wglGetCurrentContext() || wglGetCurrentDC() || glGetString(0x1f02) ||
        wglGetProcAddress("wglGetExtensionsStringARB") || !wglMakeCurrent(0,0)) return 1;
    handle window=CreateWindowExW(0,W("STATIC"),W("CGL"),0x10000000,0,0,WIDTH,HEIGHT,0,0,0,0);
    handle dc=GetDC(window);
    if (!window || !dc || GetPixelFormat(dc) || wglCreateContext(dc) || GetLastError()!=2000) return 2;
    pixel_format p;
    int index=ChoosePixelFormat(dc,&requested);
    if (index!=1 || DescribePixelFormat(dc,1,40,&p)!=1 || p.size!=40 || p.version!=1 ||
        (p.flags&0x25)!=0x25 || p.bits!=32 || p.depth!=24 || p.stencil!=8 || p.type) return 3;
    if (SetPixelFormat(dc,2,&p) || !SetPixelFormat(dc,index,&p) || !SetPixelFormat(dc,index,&p) ||
        GetPixelFormat(dc)!=1 || SwapBuffers(dc)) return 4;
    handle previous=dc;
    if (!ReleaseDC(window,dc) || GetPixelFormat(previous)) return 5;
    dc=GetDC(window);
    if (!dc || dc==previous || GetPixelFormat(dc)!=1 || wglCreateContext(previous)) return 6;
    handle ctx=wglCreateContext(dc),other=wglCreateContext(dc);
    if (!ctx || !other || ctx==other || !wglShareLists(ctx,other) || !wglMakeCurrent(dc,ctx) ||
        wglGetCurrentContext()!=ctx || wglGetCurrentDC()!=dc) return 7;
    u32 initial=0xdeadbeef;
    float depth=0;
    glReadPixels(0,0,1,1,RGBA,UBYTE,&initial);
    glReadPixels(WIDTH-1,HEIGHT-1,1,1,0x1902,0x1406,&depth);
    if (initial || depth!=1 || glGetError()) return 31;
    owned_context active={dc,ctx};
    u32 result=0xffffffff;
    handle worker=CreateThread(0,0,separate_thread,&active,0,0);
    if (!worker || WaitForSingleObject(worker,5000) || !GetExitCodeThread(worker,&result) ||
        result || !CloseHandle(worker) || wglGetCurrentContext()!=ctx || wglGetCurrentDC()!=dc) return 28;
    const char* version=glGetString(0x1f02);
    const char* renderer=glGetString(0x1f01);
    if (!version || !renderer || !version[0] || !renderer[0] || glGetString(0x1f02)!=version) return 8;
    if (wglGetProcAddress("notAnOpenGlEntry") || wglGetProcAddress("glGetString")) return 9;
    const char* (*extensions)(handle)=(const char*(*)(handle))wglGetProcAddress("wglGetExtensionsStringARB");
    if (!extensions || !extensions(dc) || extensions(dc)[0]!='W') return 10;
    glViewport(0,0,WIDTH,HEIGHT);
    int viewport[4];
    glGetIntegerv(0xba2,viewport);
    if (viewport[0] || viewport[1] || viewport[2]!=WIDTH || viewport[3]!=HEIGHT) return 11;
    glDisable(0xbd0); // GL_DITHER
    glEnable(0xb71);  // GL_DEPTH_TEST
    glClearColor(0,0,0,1);
    glClear(0x4100);
    glBegin(4);
    glColor3f(1,0,0); glVertex2f(-1,-1);
    glColor3f(0,1,0); glVertex2f(1,-1);
    glColor3fv(blue); glVertex3fv(last);
    glEnd();
    glFinish();
    glReadPixels(0,0,WIDTH,HEIGHT,RGBA,UBYTE,pixels);
    if (glGetError()) return 12;
    for (u32 y=0;y<HEIGHT;++y) for (u32 x=0;x<WIDTH;++x)
        if (pixels[y*WIDTH+x]!=expected(x,y)) return 13;
    glPixelStorei(0xd05,4); // GL_PACK_ALIGNMENT
    for (u32 i=0;i<sizeof(packed);++i) packed[i]=0x5a;
    glReadPixels(5,6,3,2,RGB,UBYTE,packed);
    if (glGetError()) return 14;
    for (u32 i=0;i<24;++i) {
        u32 value=expected(5+(i%12)/3,6+i/12);
        if (packed[i]!=(i%12>=9 ? 0x5a : (u8)(value>>(8*(i%3))))) return 15;
    }
    const u32 first=pixels[0];
    glReadPixels(WIDTH-1,0,2,1,RGBA,UBYTE,pixels);
    if (glGetError()!=0x501 || pixels[0]!=first || glGetError()) return 16;
    glReadPixels(0,0,1,1,RGBA,UBYTE,0);
    if (glGetError()!=0x502) return 17;
    glReadPixels(0,0,1,1,0xffff,UBYTE,pixels);
    if (glGetError()!=0x500 || pixels[0]!=first) return 18;
    if (!SwapBuffers(dc)) return 19;
    for (u32 y=0;y<HEIGHT;++y) for (u32 x=0;x<WIDTH;++x)
        if (GetPixel(dc,x,HEIGHT-1-y)!=(expected(x,y)&0xffffff)) return 20;
    glPixelStorei(0xd05,3);
    if (glGetError()!=0x501) return 29;
    int sentinel=0x5bad5bad;
    glGetIntegerv(0xffffffff,&sentinel);
    if (glGetError()!=0x500 || sentinel!=0x5bad5bad) return 30;
    glGetIntegerv(0xba2,(int*)1);
    if (glGetError()!=0x502) return 26;
    if (!shared_list(dc,ctx,other)) return 27;
    if (wglMakeCurrent(previous,other) || wglGetCurrentContext() || wglGetCurrentDC()) return 21;
    if (!wglMakeCurrent(dc,other) || !wglDeleteContext(other) || wglGetCurrentContext() ||
        wglDeleteContext(other) || wglMakeCurrent(dc,other)) return 22;
    if (!wglMakeCurrent(dc,ctx) || !wglMakeCurrent(dc,0) || wglGetCurrentContext() ||
        !wglDeleteContext(ctx) || wglGetCurrentDC() || SwapBuffers(dc)) return 23;
    if (!ReleaseDC(window,dc) || !DestroyWindow(window)) return 24;
    return PRINT("WGL triangle, swap and lists verified 9216 pixels\n") ? 0 : 25;
}
