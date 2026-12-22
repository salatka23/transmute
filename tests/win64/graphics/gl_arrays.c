// Feed a hidden guest DC. The independent Python test checks all four raw
// frames, including a cleared frame after the intentionally rejected draws.
#include "api.h"
int _fltused;

IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT int ChoosePixelFormat(handle,const void*);
IMPORT int SetPixelFormat(handle,int,const void*);
IMPORT handle wglCreateContext(handle);
IMPORT int wglShareLists(handle,handle);
IMPORT int wglMakeCurrent(handle,handle);
IMPORT int wglDeleteContext(handle);
IMPORT void* wglGetProcAddress(const char*);
IMPORT u32 glGetError(void);
IMPORT void glGetIntegerv(u32,int*);
IMPORT void glGetBooleanv(u32,u8*);
IMPORT void glGetDoublev(u32,double*);
IMPORT void glGetFloatv(u32,float*);
IMPORT void glGetPointerv(u32,const void**);
IMPORT u8 glIsEnabled(u32);
IMPORT void glEnable(u32);
IMPORT void glDisable(u32);
IMPORT void glEnableClientState(u32);
IMPORT void glDisableClientState(u32);
IMPORT void glPushClientAttrib(u32);
IMPORT void glPopClientAttrib(void);
IMPORT void glVertexPointer(int,u32,int,const void*);
IMPORT void glColorPointer(int,u32,int,const void*);
IMPORT void glNormalPointer(u32,int,const void*);
IMPORT void glTexCoordPointer(int,u32,int,const void*);
IMPORT void glIndexPointer(u32,int,const void*);
IMPORT void glEdgeFlagPointer(int,const void*);
IMPORT void glInterleavedArrays(u32,int,const void*);
IMPORT void glDrawArrays(u32,int,int);
IMPORT void glDrawElements(u32,int,u32,const void*);
IMPORT void glArrayElement(int);
IMPORT void glViewport(int,int,int,int);
IMPORT void glClearColor(float,float,float,float);
IMPORT void glClear(u32);
IMPORT void glOrtho(double,double,double,double,double,double);
IMPORT void glTranslatef(float,float,float);
IMPORT void glPushMatrix(void);
IMPORT void glPopMatrix(void);
IMPORT void glBegin(u32);
IMPORT void glEnd(void);
IMPORT void glColor3usv(const u16*);
IMPORT void glColor3d(double,double,double);
IMPORT void glColor4ub(u8,u8,u8,u8);
IMPORT void glNormal3bv(const signed char*);
IMPORT void glTexCoord4d(double,double,double,double);
IMPORT void glVertex2i(int,int);
IMPORT void glVertex2sv(const short*);
IMPORT void glVertex2d(double,double);
IMPORT void glVertex3iv(const int*);
IMPORT void glReadPixels(int,int,int,int,u32,u32,void*);
IMPORT void glPixelStorei(u32,int);
IMPORT u32 glGenLists(int);
IMPORT void glNewList(u32,u32);
IMPORT void glEndList(void);
IMPORT void glCallList(u32);
IMPORT void glDeleteLists(u32,int);

enum {
    WIDTH=32, HEIGHT=24, TRIANGLES=4, QUADS=7, CLEAR=0x4000,
    BYTE=0x1400, UBYTE, SHORT, USHORT, INT, UINT, FLOAT, DOUBLE=0x140a,
    VERTEX=0x8074, NORMAL, COLOR, INDEX, TEX, EDGE,
    V_SIZE=0x807a, V_TYPE, V_STRIDE, N_TYPE=0x807e, N_STRIDE,
    C_SIZE=0x8081, C_TYPE, C_STRIDE, T_SIZE=0x8088, T_TYPE, T_STRIDE,
    V_PTR=0x808e, N_PTR, C_PTR, I_PTR, T_PTR, E_PTR,
    PACK=0xd05, UNPACK=0xcf5, DEPTH=0xbb1, MAX_DEPTH=0xd3b,
    BAD_ENUM=0x500, BAD_VALUE, BAD_OP, OVERFLOW, UNDERFLOW,
    CURRENT_COLOR=0xb00, CURRENT_NORMAL=0xb02, CURRENT_TEX=0xb03,
    C3F_V3F=0x2a24, T2F_C4UB_V3F=0x2a29
};
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
#define ERROR(code) CHECK(glGetError()==(code) && !glGetError())

static int get(u32 key) {
    int value=-1;
    glGetIntegerv(key,&value);
    return value;
}

static const void* pointer(u32 key) {
    const void* value=(void*)1;
    glGetPointerv(key,&value);
    return value;
}

static int frame(void) {
    static u8 image[WIDTH*HEIGHT*4];
    glReadPixels(0,0,WIDTH,HEIGHT,0x1908,UBYTE,image);
    return !glGetError() && print_text((const char*)image,sizeof(image));
}

typedef struct { short xy[2]; u8 rgba[4]; u32 gap; } corner;
static corner corners[]={
    {{0,0},{255,255,255,255},0}, {{-1,-1},{0,0,0,255},0},
    {{1,-1},{0,255,0,255},0}, {{-1,1},{0,0,255,255},0}
};

static int strided(handle dc,handle first,handle other) {
    CHECK(!glIsEnabled(VERTEX) && !pointer(V_PTR) && get(V_SIZE)==4 && get(V_TYPE)==FLOAT);
    glVertexPointer(2,SHORT,sizeof(corner),corners[0].xy);
    glColorPointer(4,UBYTE,sizeof(corner),corners[0].rgba);
    CHECK(!glIsEnabled(COLOR) && get(C_SIZE)==4 && get(C_TYPE)==UBYTE);
    glEnableClientState(VERTEX);
    glEnableClientState(COLOR);
    glVertexPointer(1,FLOAT,12,0);
    ERROR(BAD_VALUE);
    glVertexPointer(3,UINT,4,0);
    ERROR(BAD_ENUM);
    glColorPointer(4,UBYTE,-1,0);
    ERROR(BAD_VALUE);
    CHECK(get(V_SIZE)==2 && get(V_TYPE)==SHORT && get(V_STRIDE)==12 && get(C_STRIDE)==12);
    CHECK(pointer(V_PTR)==corners[0].xy && pointer(C_PTR)==corners[0].rgba);
    glPushClientAttrib(0xffffffff);
    glPixelStorei(PACK,1);
    glPixelStorei(UNPACK,8);
    glVertexPointer(4,FLOAT,256,0);
    glDisableClientState(COLOR);
    u8 value=0;
    glGetBooleanv(V_STRIDE,&value);
    CHECK(value==1 && get(DEPTH)==1 && get(PACK)==1 && get(UNPACK)==8);
    glEnableClientState(0xdead);
    CHECK(wglMakeCurrent(dc,other));
    CHECK(!glGetError() && !get(DEPTH) && !glIsEnabled(VERTEX) && !pointer(C_PTR));
    glVertexPointer(3,INT,16,(void*)7);
    glEnableClientState(TEX);
    CHECK(wglMakeCurrent(dc,first));
    ERROR(BAD_ENUM);
    CHECK(get(V_STRIDE)==256 && !glIsEnabled(TEX) && !glIsEnabled(COLOR) && get(DEPTH)==1);
    glPopClientAttrib();
    CHECK(glIsEnabled(COLOR) && get(VERTEX) && pointer(V_PTR)==corners[0].xy);
    CHECK(get(PACK)==4 && get(UNPACK)==4 && !get(DEPTH) && !glGetError());
    // Pointer definition captures descriptors. The data are read at draw time.
    corners[1].rgba[0]=255;
    glDrawArrays(TRIANGLES,1,3);
    CHECK(frame());
    return 0;
}

static int indexed(void) {
    static const double rect[][4]={{20,20,0,2},{4,4,0,2},{4,20,0,2},{20,4,0,2}};
    static const u8 bytes[]={1,3,0,0,2,1};
    static const u16 shorts[]={2,1,3,3,0,2};
    static const u32 words[]={3,0,2,2,1,3};
    static const u16 red[]={65535,0,0};
    glDisableClientState(COLOR);
    glColorPointer(3,FLOAT,0,(void*)1); // disabled data must never be accessed
    glVertexPointer(4,DOUBLE,0,rect);
    CHECK(get(V_STRIDE)==0 && pointer(V_PTR)==rect);
    glPushMatrix();
    glColor3usv(red);
    glDrawElements(TRIANGLES,6,UBYTE,bytes);
    glTranslatef(10,0,0);
    glColor3d(0,1,0);
    glDrawElements(TRIANGLES,6,USHORT,shorts);
    glTranslatef(10,0,0);
    glColor4ub(0,0,255,255);
    glDrawElements(TRIANGLES,6,UINT,words);
    glPopMatrix();
    CHECK(!glGetError());
    return 0;
}

static int individual(void) {
    typedef struct { float uv[2]; u8 rgba[4]; float xyz[3]; } item;
    static const item quad[]={
        {{0,0},{255,255,0,128},{2,14,0}}, {{1,0},{255,255,0,128},{10,14,0}},
        {{1,1},{255,255,0,128},{10,22,0}}, {{0,1},{255,255,0,128},{2,22,0}}
    };
    static const u8 edge[]={1,1,1,1}, index[]={2,3,4,5};
    static const signed char n[]={-128,127,127};
    static const short uv[]={-3,7}, v[]={20,14};
    static const int last[]={12,22,0};
    static const u8 magenta[]={255,0,255};
    glIndexPointer(UBYTE,0,index);
    glEdgeFlagPointer(0,edge);
    glEnableClientState(INDEX);
    glEnableClientState(EDGE);
    glInterleavedArrays(T2F_C4UB_V3F,0,quad);
    CHECK(!glIsEnabled(INDEX) && !glIsEnabled(EDGE) && !glIsEnabled(NORMAL));
    CHECK(glIsEnabled(TEX) && glIsEnabled(COLOR) && glIsEnabled(VERTEX));
    CHECK(get(T_SIZE)==2 && get(T_TYPE)==FLOAT && get(T_STRIDE)==24 && get(C_STRIDE)==24);
    CHECK(pointer(T_PTR)==quad && pointer(C_PTR)==quad[0].rgba && pointer(V_PTR)==quad[0].xyz);
    CHECK(pointer(I_PTR)==index && pointer(E_PTR)==edge);
    glEnableClientState(INDEX);
    glEnableClientState(EDGE);
    glBegin(QUADS);
    for (int i=0;i<4;i++) glArrayElement(i);
    glEnd();
    CHECK(!glGetError());
    glDisableClientState(VERTEX);
    glNormalPointer(BYTE,0,n);
    glEnableClientState(NORMAL);
    glTexCoordPointer(2,SHORT,0,uv);
    glColorPointer(3,UBYTE,0,magenta);
    CHECK(pointer(N_PTR)==n && get(N_TYPE)==BYTE && !get(N_STRIDE));
    glArrayElement(0); // update current attributes without issuing a vertex
    float normal[3], color[4];
    double coords[4];
    glGetFloatv(CURRENT_NORMAL,normal);
    glGetFloatv(CURRENT_COLOR,color);
    glGetDoublev(CURRENT_TEX,coords);
    CHECK(normal[0]==-1 && normal[1]==1 && normal[2]==1);
    CHECK(coords[0]==-3 && coords[1]==7 && !coords[2] && coords[3]==1);
    CHECK(color[0]==1 && !color[1] && color[2]==1 && color[3]==1 && !glGetError());
    glBegin(QUADS);
    glTexCoord4d(1,2,3,4);
    glNormal3bv(n);
    glVertex2i(12,14);
    glVertex2sv(v);
    glVertex2d(20,22);
    glVertex3iv(last);
    glEnd();
    glGetDoublev(CURRENT_TEX,coords);
    CHECK(coords[0]==1 && coords[1]==2 && coords[2]==3 && coords[3]==4 && !glGetError());
    return 0;
}

static int captured_list(handle dc,handle first,handle other) {
    static float records[][7]={
        {0,1,1,22,14,0,97}, {0,1,1,30,14,0,97},
        {0,1,1,30,22,0,97}, {0,1,1,22,22,0,97}
    };
    CHECK(wglMakeCurrent(dc,other) && glIsEnabled(TEX) && pointer(V_PTR)==(void*)7);
    u32 list=glGenLists(1);
    CHECK(list);
    glNewList(list,0x1300); // GL_COMPILE
    glInterleavedArrays(C3F_V3F,sizeof(records[0]),records);
    glDrawArrays(QUADS,0,4);
    glEndList();
    CHECK(get(V_STRIDE)==28 && !glIsEnabled(TEX) && !glIsEnabled(NORMAL) && !glGetError());
    for (int i=0;i<4;i++) records[i][1]=0;
    glDisableClientState(VERTEX);
    CHECK(wglMakeCurrent(dc,first) && !glIsEnabled(VERTEX) && glIsEnabled(TEX));
    glCallList(list);
    glDeleteLists(list,1);
    CHECK(frame());
    return 0;
}

static int rejected_and_sparse(void) {
    for (u32 cap=VERTEX;cap<=EDGE;cap++) glDisableClientState(cap);
    glEnableClientState(VERTEX);
    glEnable(VERTEX);
    ERROR(BAD_ENUM);
    glDisableClientState(0xdead);
    ERROR(BAD_ENUM);
    glNormalPointer(USHORT,0,0);
    ERROR(BAD_ENUM);
    glTexCoordPointer(5,FLOAT,0,0);
    ERROR(BAD_VALUE);
    glIndexPointer(UINT,0,0);
    ERROR(BAD_ENUM);
    glEdgeFlagPointer(-1,0);
    ERROR(BAD_VALUE);
    glInterleavedArrays(0xffff,0,0);
    ERROR(BAD_ENUM);
    glInterleavedArrays(C3F_V3F,-1,0);
    ERROR(BAD_VALUE);
    glGetPointerv(V_PTR,0);
    ERROR(BAD_OP);
    const void* sentinel=(void*)17;
    glGetPointerv(VERTEX,&sentinel);
    ERROR(BAD_ENUM);
    CHECK(sentinel==(void*)17);
    glPopClientAttrib();
    ERROR(UNDERFLOW);
    int limit=get(MAX_DEPTH);
    CHECK(limit>=16 && limit<=1024);
    for (int i=0;i<limit;i++) glPushClientAttrib(2);
    CHECK(get(DEPTH)==limit && !glGetError());
    glPushClientAttrib(2);
    ERROR(OVERFLOW);
    for (int i=0;i<limit;i++) glPopClientAttrib();
    CHECK(!get(DEPTH) && !glGetError());
    glVertexPointer(2,INT,0,0);
    glDrawArrays(TRIANGLES,0,0);
    glDrawElements(TRIANGLES,0,UINT,0);
    CHECK(!glGetError());
    glDrawArrays(0xffff,0,0);
    ERROR(BAD_ENUM);
    glDrawElements(TRIANGLES,0,SHORT,0);
    ERROR(BAD_ENUM);
    glDrawArrays(TRIANGLES,-1,1);
    ERROR(BAD_VALUE);
    glDrawArrays(TRIANGLES,0,-1);
    ERROR(BAD_VALUE);
    glDrawElements(TRIANGLES,-1,UBYTE,0);
    ERROR(BAD_VALUE);
    glDrawArrays(TRIANGLES,0,0x7fffffff);
    ERROR(BAD_VALUE);
    glDrawElements(TRIANGLES,0x7fffffff,UINT,0);
    ERROR(BAD_VALUE);
    glDrawArrays(TRIANGLES,0x7fffffff,3);
    ERROR(BAD_VALUE);
    glArrayElement(-1);
    ERROR(BAD_VALUE);
    glDrawArrays(TRIANGLES,0,3);
    ERROR(BAD_OP);
    glDrawElements(TRIANGLES,3,UINT,0);
    ERROR(BAD_OP);
    glBegin(TRIANGLES);
    glVertexPointer(4,DOUBLE,0,(void*)1);
    glEnd();
    ERROR(BAD_OP);
    CHECK(!pointer(V_PTR) && get(V_SIZE)==2);
    glBegin(TRIANGLES);
    glDrawArrays(TRIANGLES,0,3);
    glEnd();
    ERROR(BAD_OP);
    glBegin(TRIANGLES);
    glArrayElement(0);
    glEnd();
    ERROR(BAD_OP);
    glVertexPointer(2,INT,0,(const void*)~(u64)3);
    glDrawArrays(TRIANGLES,1,1);
    ERROR(BAD_OP);
    glVertex3iv((const int*)1);
    ERROR(BAD_OP);

    u8* pages=(u8*)VirtualAlloc(0,12288,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
    u32 old;
    CHECK(pages && VirtualProtect(pages+4096,4096,1,&old));
    int* tail=(int*)(pages+4096-24);
    tail[0]=0; tail[1]=0; tail[2]=WIDTH; tail[3]=0; tail[4]=0; tail[5]=HEIGHT;
    glVertexPointer(2,INT,0,tail);
    glColor4ub(255,255,255,255);
    // The first complete triangle must not be emitted if the fourth fetch
    // faults. Both a vertex and an index can cross a protection boundary.
    glDrawArrays(TRIANGLES,0,4);
    ERROR(BAD_OP);
    static const u32 bad[]={0,1,2,0xffffffff};
    glDrawElements(TRIANGLES,4,UINT,bad);
    ERROR(BAD_OP);
    glDrawElements(TRIANGLES,3,USHORT,pages+4092);
    ERROR(BAD_OP);
    glColorPointer(4,UBYTE,0,pages+4096-11);
    glEnableClientState(COLOR);
    glDrawArrays(TRIANGLES,0,3);
    ERROR(BAD_OP);
    glDisableClientState(COLOR);
    glGetPointerv(V_PTR,(const void**)(pages+4092));
    ERROR(BAD_OP);
    CHECK(tail[5]==HEIGHT && frame());

    // Only the referenced records are readable. The indices are deliberately
    // unaligned and the skipped records lie inside the protected page.
    int* upper=(int*)(pages+8192);
    upper[0]=WIDTH; upper[1]=0; upper[512]=0; upper[513]=HEIGHT;
    static const u8 sparse[]={99,0,0,4,0,5,0};
    glVertexPointer(2,INT,2048,pages);
    glColor4ub(255,128,64,32);
    glDrawElements(TRIANGLES,3,USHORT,sparse+1);
    CHECK(frame() && VirtualFree(pages,0,MEM_RELEASE));
    glDrawArrays(TRIANGLES,0,1);
    ERROR(BAD_OP);
    return 0;
}

int entry(void) {
    // PIXELFORMATDESCRIPTOR (40 bytes), version 1, RGBA, double-buffered.
    static const u8 format[40]={40,0,1,0,0x25,0,0,0,0,32};
    handle window=CreateWindowExW(0,W("STATIC"),W("arrays"),0x80000000,0,0,WIDTH,HEIGHT,0,0,0,0);
    handle dc=GetDC(window);
    CHECK(window && dc && ChoosePixelFormat(dc,format)==1 && SetPixelFormat(dc,1,format));
    handle first=wglCreateContext(dc),other=wglCreateContext(dc);
    CHECK(first && other && wglShareLists(first,other) && wglMakeCurrent(dc,first));
    handle gl=GetModuleHandleW(W("opengl32.dll"));
    CHECK(gl && GetProcAddress(gl,"glDrawElements") && GetProcAddress(gl,"glNormal3iv"));
    CHECK(!GetProcAddress(gl,"glVertex2ub") && !GetProcAddress(gl,"glColor2f") &&
          !GetProcAddress(gl,"glNormal3ui") && !wglGetProcAddress("glDrawArrays"));
    glViewport(0,0,WIDTH,HEIGHT);
    glDisable(0xbd0); // GL_DITHER
    glClearColor(0,0,0,1);
    glClear(CLEAR);
    int result=strided(dc,first,other);
    if (result) return result;
    glClear(CLEAR);
    glOrtho(0,WIDTH,0,HEIGHT,-1,1);
    if ((result=indexed()) || (result=individual()) || (result=captured_list(dc,first,other))) return result;
    glClear(CLEAR);
    if ((result=rejected_and_sparse())) return result;
    CHECK(wglMakeCurrent(0,0) && wglDeleteContext(other) && wglDeleteContext(first));
    CHECK(ReleaseDC(window,dc) && DestroyWindow(window));
    return 0;
}
