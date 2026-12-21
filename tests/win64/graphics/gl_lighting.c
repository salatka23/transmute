// Freestanding Win64 OpenGL 1.1 fixture. Send raw offscreen attachments
// to gl_lighting.py, which evaluates the scenes in independent arithmetic.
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
IMPORT void glGetFloatv(u32,float*);
IMPORT void glGetDoublev(u32,double*);
IMPORT void glGetBooleanv(u32,u8*);
IMPORT u8 glIsEnabled(u32);
IMPORT void glEnable(u32);
IMPORT void glDisable(u32);
IMPORT void glLightf(u32,u32,float);
IMPORT void glLighti(u32,u32,int);
IMPORT void glLightfv(u32,u32,const float*);
IMPORT void glLightiv(u32,u32,const int*);
IMPORT void glGetLightfv(u32,u32,float*);
IMPORT void glGetLightiv(u32,u32,int*);
IMPORT void glLightModelf(u32,float);
IMPORT void glLightModeli(u32,int);
IMPORT void glLightModelfv(u32,const float*);
IMPORT void glLightModeliv(u32,const int*);
IMPORT void glMaterialf(u32,u32,float);
IMPORT void glMateriali(u32,u32,int);
IMPORT void glMaterialfv(u32,u32,const float*);
IMPORT void glMaterialiv(u32,u32,const int*);
IMPORT void glGetMaterialfv(u32,u32,float*);
IMPORT void glGetMaterialiv(u32,u32,int*);
IMPORT void glColorMaterial(u32,u32);
IMPORT void glFogf(u32,float);
IMPORT void glFogi(u32,int);
IMPORT void glFogfv(u32,const float*);
IMPORT void glFogiv(u32,const int*);
IMPORT void glHint(u32,u32);
IMPORT void glClipPlane(u32,const double*);
IMPORT void glGetClipPlane(u32,double*);
IMPORT void glDepthRange(double,double);
IMPORT void glAlphaFunc(u32,float);
IMPORT void glPolygonOffset(float,float);
IMPORT void glStencilFunc(u32,int,u32);
IMPORT void glStencilMask(u32);
IMPORT void glStencilOp(u32,u32,u32);
IMPORT void glMatrixMode(u32);
IMPORT void glLoadIdentity(void);
IMPORT void glLoadMatrixd(const double*);
IMPORT void glMultMatrixd(const double*);
IMPORT void glTranslated(double,double,double);
IMPORT void glRotated(double,double,double,double);
IMPORT void glScaled(double,double,double);
IMPORT void glPushMatrix(void);
IMPORT void glPopMatrix(void);
IMPORT void glViewport(int,int,int,int);
IMPORT void glScissor(int,int,int,int);
IMPORT void glClearColor(float,float,float,float);
IMPORT void glClearDepth(double);
IMPORT void glClearStencil(int);
IMPORT void glClear(u32);
IMPORT void glDepthMask(u8);
IMPORT void glDepthFunc(u32);
IMPORT void glShadeModel(u32);
IMPORT void glColor4ub(u8,u8,u8,u8);
IMPORT void glNormal3f(float,float,float);
IMPORT void glVertex3f(float,float,float);
IMPORT void glBegin(u32);
IMPORT void glEnd(void);
IMPORT void glReadPixels(int,int,int,int,u32,u32,void*);
IMPORT u32 glGenLists(int);
IMPORT void glNewList(u32,u32);
IMPORT void glEndList(void);
IMPORT void glCallList(u32);
IMPORT void glDeleteLists(u32,int);

enum {
    WIDTH=32, HEIGHT=16, GL_QUADS=7, GL_COMPILE=0x1300,
    GL_LESS=0x201, GL_EQUAL=0x202, GL_GREATER=0x204, GL_ALWAYS=0x207,
    GL_FRONT=0x404, GL_BACK=0x405, GL_FRONT_AND_BACK=0x408,
    GL_INVALID_ENUM=0x500, GL_INVALID_VALUE=0x501, GL_INVALID_OPERATION=0x502,
    GL_EXP=0x800, GL_EXP2=0x801, GL_LINEAR=0x2601,
    GL_LIGHTING=0xb50, GL_LIGHT_MODEL_LOCAL_VIEWER=0xb51, GL_LIGHT_MODEL_TWO_SIDE=0xb52,
    GL_LIGHT_MODEL_AMBIENT=0xb53, GL_SHADE_MODEL=0xb54, GL_COLOR_MATERIAL_FACE=0xb55,
    GL_COLOR_MATERIAL_PARAMETER=0xb56, GL_COLOR_MATERIAL=0xb57,
    GL_FOG=0xb60, GL_FOG_INDEX=0xb61, GL_FOG_DENSITY=0xb62, GL_FOG_START=0xb63,
    GL_FOG_END=0xb64, GL_FOG_MODE=0xb65, GL_FOG_COLOR=0xb66,
    GL_DEPTH_RANGE=0xb70, GL_DEPTH_TEST=0xb71, GL_DEPTH_WRITEMASK=0xb72,
    GL_STENCIL_TEST=0xb90, GL_STENCIL_CLEAR_VALUE=0xb91, GL_STENCIL_FUNC=0xb92,
    GL_STENCIL_VALUE_MASK=0xb93, GL_STENCIL_FAIL=0xb94, GL_STENCIL_PASS_DEPTH_FAIL=0xb95,
    GL_STENCIL_PASS_DEPTH_PASS=0xb96, GL_STENCIL_REF=0xb97, GL_STENCIL_WRITEMASK=0xb98,
    GL_NORMALIZE=0xba1, GL_MODELVIEW_STACK_DEPTH=0xba3, GL_MODELVIEW_MATRIX=0xba6,
    GL_ALPHA_TEST=0xbc0, GL_ALPHA_TEST_FUNC=0xbc1, GL_ALPHA_TEST_REF=0xbc2,
    GL_DITHER=0xbd0, GL_SCISSOR_TEST=0xc11, GL_FOG_HINT=0xc54,
    GL_MAX_LIGHTS=0xd31, GL_MAX_CLIP_PLANES=0xd32, GL_POLYGON_OFFSET_UNITS=0x2a00,
    GL_POLYGON_OFFSET_FILL=0x8037, GL_POLYGON_OFFSET_FACTOR=0x8038,
    GL_NICEST=0x1102, GL_AMBIENT=0x1200, GL_DIFFUSE=0x1201, GL_SPECULAR=0x1202,
    GL_POSITION=0x1203, GL_SPOT_DIRECTION=0x1204, GL_SPOT_EXPONENT=0x1205, GL_SPOT_CUTOFF=0x1206,
    GL_CONSTANT_ATTENUATION=0x1207, GL_LINEAR_ATTENUATION=0x1208, GL_QUADRATIC_ATTENUATION=0x1209,
    GL_UNSIGNED_BYTE=0x1401, GL_FLOAT=0x1406, GL_EMISSION=0x1600, GL_SHININESS=0x1601,
    GL_AMBIENT_AND_DIFFUSE=0x1602, GL_COLOR_INDEXES=0x1603, GL_MODELVIEW=0x1700,
    GL_STENCIL_INDEX=0x1901, GL_DEPTH_COMPONENT=0x1902, GL_RGBA=0x1908, GL_SMOOTH=0x1d01,
    GL_KEEP=0x1e00, GL_REPLACE=0x1e01, GL_INCR=0x1e02,
    GL_CLIP_PLANE0=0x3000, GL_CLIP_PLANE1=0x3001, GL_LIGHT0=0x4000, GL_LIGHT1=0x4001,
    GL_COLOR_BUFFER_BIT=0x4000, GL_DEPTH_BUFFER_BIT=0x100, GL_STENCIL_BUFFER_BIT=0x400
};
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
#define ERROR(code) CHECK(glGetError()==(code) && !glGetError())

static int get(u32 key) {
    int value=-1;
    glGetIntegerv(key,&value);
    return value;
}

static float real(u32 key) {
    float value=-1;
    glGetFloatv(key,&value);
    return value;
}

static int close_to(double a,double b) {
    return a-b<.00001 && b-a<.00001;
}

static int state(void) {
    static const double translate[]={1,0,0,0, 0,1,0,0, 0,0,1,0, 2,3,4,1};
    static const double scale[]={2,0,0,0, 0,4,0,0, 0,0,8,0, 0,0,0,1};
    static const int position[]={2,-1,1,1}, color[]={0x7fffffff,0,0x40000000,0x7fffffff};
    static const int indexes[]={2,4,9};
    static const float shininess=16.5f, exponent=12.5f;
    static const double plane[]={1,0,0,-2};
    double m[16],eq[5]={0,0,0,0,11};
    float a[5]={0,0,0,0,19};
    int b[5]={0,0,0,0,23};
    u8 flags[5]={0,0,0,0,17};
    CHECK(get(GL_MAX_LIGHTS)>=8 && get(GL_MAX_CLIP_PLANES)>=6);
    CHECK(!get(GL_LIGHTING) && !get(GL_LIGHT0) && !get(GL_CLIP_PLANE0) && !get(GL_FOG));
    glMatrixMode(GL_MODELVIEW);
    glPushMatrix();
    glLoadMatrixd(translate);
    glMultMatrixd(scale);
    glLightiv(GL_LIGHT1,GL_POSITION,position);
    glClipPlane(GL_CLIP_PLANE0,plane);
    glPopMatrix();
    glGetLightfv(GL_LIGHT1,GL_POSITION,a);
    CHECK(a[0]==6 && a[1]==-1 && a[2]==12 && a[3]==1 && a[4]==19);
    glGetClipPlane(GL_CLIP_PLANE0,eq);
    CHECK(eq[0]==.5 && !eq[1] && !eq[2] && eq[3]==-3 && eq[4]==11);
    glPushMatrix();
    glTranslated(1,2,3);
    glRotated(90,0,0,1);
    glScaled(4,2,1);
    glGetDoublev(GL_MODELVIEW_MATRIX,m);
    CHECK(get(GL_MODELVIEW_STACK_DEPTH)==2 && close_to(m[0],0) && close_to(m[1],4));
    CHECK(close_to(m[4],-2) && close_to(m[5],0) && m[12]==1 && m[13]==2 && m[14]==3);
    glPopMatrix();
    glLighti(GL_LIGHT1,GL_SPOT_CUTOFF,35);
    glLightfv(GL_LIGHT1,GL_SPOT_EXPONENT,&exponent);
    glLightf(GL_LIGHT1,GL_LINEAR_ATTENUATION,.125f);
    glGetLightiv(GL_LIGHT1,GL_SPOT_CUTOFF,b);
    CHECK(b[0]==35 && !b[1]);
    glGetLightfv(GL_LIGHT1,GL_SPOT_EXPONENT,a);
    CHECK(a[0]==exponent && a[1]==-1);
    glGetLightfv(GL_LIGHT1,GL_LINEAR_ATTENUATION,a);
    CHECK(a[0]==.125f);
    glLightiv(GL_LIGHT1,GL_DIFFUSE,color);
    glGetLightfv(GL_LIGHT1,GL_DIFFUSE,a);
    CHECK(a[0]==1 && close_to(a[1],0) && close_to(a[2],.5) && a[3]==1);
    glLightModelf(GL_LIGHT_MODEL_LOCAL_VIEWER,1);
    glLightModeliv(GL_LIGHT_MODEL_AMBIENT,color);
    glGetDoublev(GL_LIGHT_MODEL_AMBIENT,m);
    CHECK(get(GL_LIGHT_MODEL_LOCAL_VIEWER) && m[0]==1 && close_to(m[2],.5) && m[3]==1);
    glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER,0);
    glMateriali(GL_BACK,GL_SHININESS,32);
    glMaterialfv(GL_FRONT,GL_SHININESS,&shininess);
    glGetMaterialiv(GL_BACK,GL_SHININESS,b);
    CHECK(b[0]==32 && !b[1]);
    glGetMaterialfv(GL_FRONT,GL_SHININESS,a);
    CHECK(a[0]==shininess);
    glMaterialiv(GL_FRONT_AND_BACK,GL_COLOR_INDEXES,indexes);
    glGetMaterialiv(GL_FRONT,GL_COLOR_INDEXES,b);
    CHECK(b[0]==2 && b[1]==4 && b[2]==9 && !b[3] && b[4]==23);
    glMaterialiv(GL_BACK,GL_AMBIENT_AND_DIFFUSE,color);
    glGetMaterialfv(GL_BACK,GL_AMBIENT,a);
    CHECK(a[0]==1 && close_to(a[1],0) && close_to(a[2],.5) && a[3]==1);
    glFogiv(GL_FOG_COLOR,color);
    glGetFloatv(GL_FOG_COLOR,a);
    CHECK(a[0]==1 && close_to(a[1],0) && close_to(a[2],.5) && a[3]==1 && a[4]==19);
    glFogf(GL_FOG_INDEX,3.5f);
    CHECK(real(GL_FOG_INDEX)==3.5f);
    glDepthRange(2,-1);
    glGetBooleanv(GL_DEPTH_RANGE,flags);
    CHECK(flags[0]==1 && !flags[1] && flags[4]==17);
    glGetDoublev(GL_DEPTH_RANGE,m);
    CHECK(m[0]==1 && !m[1]);
    glDepthRange(0,1);
    glPolygonOffset(-.5f,2.25f);
    glEnable(GL_POLYGON_OFFSET_FILL);
    CHECK(get(GL_POLYGON_OFFSET_FILL) && real(GL_POLYGON_OFFSET_FACTOR)==-.5f &&
          real(GL_POLYGON_OFFSET_UNITS)==2.25f);
    glDisable(GL_POLYGON_OFFSET_FILL);
    CHECK(!glGetError());
    return 0;
}

static int rejected(void) {
    u32 old;
    u8* pages=(u8*)VirtualAlloc(0,8192,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
    CHECK(pages && VirtualProtect(pages+4096,4096,1,&old));
    float* last=(float*)(pages+4096)-1;
    double* plane=(double*)(pages+4096)-4;
    int sentinel=0x5bad5bad;

    // Reject invalid selectors before following their bogus data pointers.
    glLightfv(GL_LIGHT0+get(GL_MAX_LIGHTS),GL_DIFFUSE,(const float*)1);
    ERROR(GL_INVALID_ENUM);
    glLightf(GL_LIGHT0,GL_POSITION,1);
    ERROR(GL_INVALID_ENUM);
    glLightiv(GL_LIGHT0,GL_SHININESS,0);
    ERROR(GL_INVALID_ENUM);
    glGetLightiv(GL_LIGHT0,GL_EMISSION,&sentinel);
    ERROR(GL_INVALID_ENUM);
    glLighti(GL_LIGHT1,GL_SPOT_CUTOFF,91);
    ERROR(GL_INVALID_VALUE);
    glLightf(GL_LIGHT1,GL_SPOT_EXPONENT,129);
    ERROR(GL_INVALID_VALUE);
    glLightf(GL_LIGHT1,GL_QUADRATIC_ATTENUATION,-.5f);
    ERROR(GL_INVALID_VALUE);
    glLightModeli(GL_LIGHT_MODEL_AMBIENT,1);
    ERROR(GL_INVALID_ENUM);
    glLightModelfv(GL_AMBIENT,0);
    ERROR(GL_INVALID_ENUM);
    glMaterialf(GL_FRONT,GL_DIFFUSE,1);
    ERROR(GL_INVALID_ENUM);
    glMateriali(GL_FRONT_AND_BACK,GL_SHININESS,-1);
    ERROR(GL_INVALID_VALUE);
    glGetMaterialiv(GL_FRONT_AND_BACK,GL_SHININESS,&sentinel);
    ERROR(GL_INVALID_ENUM);
    glGetMaterialiv(GL_FRONT,GL_AMBIENT_AND_DIFFUSE,&sentinel);
    ERROR(GL_INVALID_ENUM);
    glMaterialfv(0,GL_AMBIENT,0);
    ERROR(GL_INVALID_ENUM);
    glColorMaterial(GL_FRONT,GL_SHININESS);
    ERROR(GL_INVALID_ENUM);
    glFogi(GL_FOG_COLOR,0);
    ERROR(GL_INVALID_ENUM);
    glFogf(GL_FOG_DENSITY,-1);
    ERROR(GL_INVALID_VALUE);
    glFogi(GL_FOG_MODE,GL_NICEST);
    ERROR(GL_INVALID_ENUM);
    glHint(GL_FOG_HINT,GL_LINEAR);
    ERROR(GL_INVALID_ENUM);
    glClipPlane(GL_CLIP_PLANE0+get(GL_MAX_CLIP_PLANES),0);
    ERROR(GL_INVALID_ENUM);
    glGetClipPlane(0xffff,0);
    ERROR(GL_INVALID_ENUM);
    glGetIntegerv(0xffff,&sentinel);
    ERROR(GL_INVALID_ENUM);
    glAlphaFunc(GL_KEEP,.5f);
    ERROR(GL_INVALID_ENUM);
    glStencilFunc(GL_INCR,0,1);
    ERROR(GL_INVALID_ENUM);
    glStencilOp(GL_KEEP,GL_LESS,GL_REPLACE);
    ERROR(GL_INVALID_ENUM);
    CHECK(sentinel==0x5bad5bad);

    // One- and three-component vectors end exactly on the page boundary.
    // In particular a spot direction must never require a fourth float.
    *last=7;
    glLightfv(GL_LIGHT1,GL_SPOT_EXPONENT,last);
    *last=0;
    glGetLightfv(GL_LIGHT1,GL_SPOT_EXPONENT,last);
    CHECK(*last==7);
    last[-2]=1;
    last[-1]=0;
    *last=0;
    glLightfv(GL_LIGHT1,GL_SPOT_DIRECTION,last-2);
    last[-2]=0;
    glGetLightfv(GL_LIGHT1,GL_SPOT_DIRECTION,last-2);
    CHECK(last[-2]==1 && !last[-1] && !*last && !glGetError());
    glGetClipPlane(GL_CLIP_PLANE0,plane);
    CHECK(plane[0]==.5 && plane[3]==-3 && !glGetError());
    glClipPlane(GL_CLIP_PLANE0,plane);
    CHECK(!glGetError());

    *last=13;
    glLightfv(GL_LIGHT1,GL_POSITION,last);
    ERROR(GL_INVALID_OPERATION);
    glGetLightfv(GL_LIGHT1,GL_SPOT_DIRECTION,last);
    ERROR(GL_INVALID_OPERATION);
    glMaterialfv(GL_FRONT,GL_EMISSION,last);
    ERROR(GL_INVALID_OPERATION);
    glGetMaterialiv(GL_FRONT,GL_COLOR_INDEXES,(int*)last);
    ERROR(GL_INVALID_OPERATION);
    glLightModeliv(GL_LIGHT_MODEL_AMBIENT,(int*)last);
    ERROR(GL_INVALID_OPERATION);
    glFogfv(GL_FOG_COLOR,last);
    ERROR(GL_INVALID_OPERATION);
    glGetFloatv(GL_FOG_COLOR,last);
    ERROR(GL_INVALID_OPERATION);
    glGetDoublev(GL_DEPTH_RANGE,plane+3);
    ERROR(GL_INVALID_OPERATION);
    glClipPlane(GL_CLIP_PLANE0,plane+1);
    ERROR(GL_INVALID_OPERATION);
    glGetClipPlane(GL_CLIP_PLANE0,plane+1);
    ERROR(GL_INVALID_OPERATION);
    glLoadMatrixd(plane);
    ERROR(GL_INVALID_OPERATION);
    glMultMatrixd(0);
    ERROR(GL_INVALID_OPERATION);
    glLightfv(GL_LIGHT0,GL_DIFFUSE,(const float*)~(u64)3);
    ERROR(GL_INVALID_OPERATION);
    glGetMaterialfv(GL_FRONT,GL_SPECULAR,0);
    ERROR(GL_INVALID_OPERATION);
    CHECK(*last==13 && plane[1]==0);
    glBegin(GL_QUADS);
    glGetLightfv(GL_LIGHT1,GL_SPOT_EXPONENT,last);
    glEnd();
    ERROR(GL_INVALID_OPERATION);
    CHECK(*last==13);
    glBegin(GL_QUADS);
    glLighti(GL_LIGHT1,GL_SPOT_EXPONENT,9);
    glEnd();
    ERROR(GL_INVALID_OPERATION);
    glGetLightfv(GL_LIGHT1,GL_SPOT_EXPONENT,last);
    CHECK(*last==7 && !glGetError());
    return VirtualFree(pages,0,MEM_RELEASE) ? 0 : __LINE__;
}

static int shared_list(handle dc,handle first,handle other) {
    float a[4];
    float* source=(float*)VirtualAlloc(0,4096,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
    u32 list=glGenLists(1);
    CHECK(source && list);
    source[0]=.25f; source[1]=.5f; source[2]=.75f; source[3]=1;
    glNewList(list,GL_COMPILE);
    glMaterialfv(GL_FRONT,GL_EMISSION,source);
    glLightfv(GL_LIGHT1,GL_AMBIENT,source);
    glFogfv(GL_FOG_COLOR,source);
    glEndList();
    CHECK(VirtualFree(source,0,MEM_RELEASE) && !glGetError());
    glGetMaterialfv(GL_FRONT,GL_EMISSION,a);
    CHECK(!a[0] && !a[1] && !a[2] && a[3]==1);
    CHECK(wglMakeCurrent(dc,other));
    glGetLightfv(GL_LIGHT1,GL_SPOT_EXPONENT,a);
    CHECK(!a[0] && !get(GL_LIGHT_MODEL_LOCAL_VIEWER) && !get(GL_CLIP_PLANE0));
    glCallList(list);
    glGetMaterialfv(GL_FRONT,GL_EMISSION,a);
    CHECK(a[0]==.25f && a[1]==.5f && a[2]==.75f && a[3]==1);
    glGetLightfv(GL_LIGHT1,GL_AMBIENT,a);
    CHECK(a[0]==.25f && a[1]==.5f && a[2]==.75f && a[3]==1);
    glGetFloatv(GL_FOG_COLOR,a);
    CHECK(a[0]==.25f && a[1]==.5f && a[2]==.75f && a[3]==1);
    glDeleteLists(list,1);
    CHECK(!glGetError() && wglMakeCurrent(dc,first) && wglDeleteContext(other));
    glGetLightfv(GL_LIGHT1,GL_SPOT_EXPONENT,a);
    CHECK(a[0]==7);
    glGetMaterialfv(GL_FRONT,GL_EMISSION,a);
    CHECK(!a[0] && !a[1] && !a[2] && a[3]==1 && !glGetError());
    return 0;
}

static void quad(float left,float bottom,float right,float top,float z) {
    glVertex3f(left,bottom,z); glVertex3f(right,bottom,z);
    glVertex3f(right,top,z); glVertex3f(left,top,z);
}

static int frame(void) {
    static u8 pixels[WIDTH*HEIGHT*4];
    glReadPixels(0,0,WIDTH,HEIGHT,GL_RGBA,GL_UNSIGNED_BYTE,pixels);
    return !glGetError() && print_text((const char*)pixels,sizeof(pixels));
}

static int directional(void) {
    static const float scene[]={.125f,.25f,.5f,1},ambient[]={.125f,.125f,.125f,1};
    static const float sunlight[]={.75f,.5f,.25f,1},direction[]={0,0,1,0};
    static const float base[]={.25f,.25f,.25f,1},emission[]={.0625f,.03125f,.0625f,1};
    static const float front[]={.75f,.5f,.25f,.75f},back[]={.25f,.75f,.75f,1};
    glClear(GL_COLOR_BUFFER_BIT);
    glShadeModel(GL_SMOOTH);
    glLightModelfv(GL_LIGHT_MODEL_AMBIENT,scene);
    glLightModeli(GL_LIGHT_MODEL_TWO_SIDE,1);
    glLightfv(GL_LIGHT0,GL_POSITION,direction);
    glLightfv(GL_LIGHT0,GL_AMBIENT,ambient);
    glLightfv(GL_LIGHT0,GL_DIFFUSE,sunlight);
    glMaterialfv(GL_FRONT_AND_BACK,GL_AMBIENT,base);
    glMaterialfv(GL_FRONT_AND_BACK,GL_EMISSION,emission);
    glMaterialfv(GL_BACK,GL_DIFFUSE,back);
    glEnable(GL_LIGHTING);
    glEnable(GL_LIGHT0);
    glEnable(GL_NORMALIZE);
    CHECK(glIsEnabled(GL_LIGHTING) && get(GL_LIGHT0) && get(GL_NORMALIZE) &&
          get(GL_LIGHT_MODEL_TWO_SIDE) && get(GL_SHADE_MODEL)==GL_SMOOTH);
    glBegin(GL_QUADS);
    // Material commands, unlike light commands, are legal inside glBegin.
    glMaterialfv(GL_FRONT,GL_DIFFUSE,front);
    glNormal3f(0,0,2);
    quad(-1,-1,0,0,0);
    glNormal3f(1,0,0);
    quad(-1,0,0,1,0);
    glNormal3f(0,0,-2);
    quad(1,0,0,1,0); // clockwise, lit on the back
    glEnd();
    glColorMaterial(GL_FRONT,GL_DIFFUSE);
    glEnable(GL_COLOR_MATERIAL);
    glColor4ub(64,160,224,192);
    CHECK(get(GL_COLOR_MATERIAL) && get(GL_COLOR_MATERIAL_FACE)==GL_FRONT &&
          get(GL_COLOR_MATERIAL_PARAMETER)==GL_DIFFUSE);
    glBegin(GL_QUADS);
    glNormal3f(0,0,1);
    quad(0,-1,1,0,0);
    glEnd();
    CHECK(frame());
    glDisable(GL_COLOR_MATERIAL);
    glDisable(GL_NORMALIZE);
    glDisable(GL_LIGHT0);
    glLightModeli(GL_LIGHT_MODEL_TWO_SIDE,0);
    return 0;
}

static int spotlight(void) {
    static const float black[]={0,0,0,1},white[]={1,1,1,1};
    static const float pos[]={0,0,1,1},dir[]={0,0,-1},diffuse[]={.75f,.5f,.25f,.875f};
    static const float emission[]={.03125f,.0625f,.125f,1},specular[]={.25f,.125f,.5f,1};
    glClear(GL_COLOR_BUFFER_BIT);
    glLightModelfv(GL_LIGHT_MODEL_AMBIENT,black);
    glLightfv(GL_LIGHT1,GL_POSITION,pos);
    glLightfv(GL_LIGHT1,GL_SPOT_DIRECTION,dir);
    glLighti(GL_LIGHT1,GL_SPOT_EXPONENT,2);
    glLightf(GL_LIGHT1,GL_CONSTANT_ATTENUATION,.25f);
    glLightf(GL_LIGHT1,GL_LINEAR_ATTENUATION,.25f);
    glLightf(GL_LIGHT1,GL_QUADRATIC_ATTENUATION,.125f);
    glLightfv(GL_LIGHT1,GL_DIFFUSE,white);
    glLightfv(GL_LIGHT1,GL_SPECULAR,white);
    glMaterialfv(GL_FRONT,GL_DIFFUSE,diffuse);
    glMaterialfv(GL_FRONT,GL_SPECULAR,specular);
    glMaterialf(GL_FRONT,GL_SHININESS,4);
    glMaterialfv(GL_FRONT,GL_EMISSION,emission);
    glEnable(GL_LIGHT1);
    glEnable(GL_SCISSOR_TEST);
    // All four corners are sqrt(3) from the light at an angle of 54.74 degrees.
    for (int i=0;i<2;i++) {
        glScissor(i*WIDTH/2,0,WIDTH/2,HEIGHT);
        glLighti(GL_LIGHT1,GL_SPOT_CUTOFF,i ? 45 : 65);
        glBegin(GL_QUADS);
        glNormal3f(0,0,1);
        quad(-1,-1,1,1,0);
        glEnd();
    }
    glDisable(GL_SCISSOR_TEST);
    CHECK(frame());
    glDisable(GL_LIGHT1);
    glDisable(GL_LIGHTING);
    return 0;
}

static int fog(void) {
    static const float z[]={0,-.3125f,-.6875f,-.9375f};
    static const float color[]={.125f,.75f,.375f,0},end=.875f;
    static const int modes[]={GL_LINEAR,GL_EXP,GL_EXP2};
    static const float edges[]={-1,0,.5f,1};
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_FOG);
    glHint(GL_FOG_HINT,GL_NICEST);
    glFogfv(GL_FOG_COLOR,color);
    glFogf(GL_FOG_START,.125f);
    glFogfv(GL_FOG_END,&end);
    glFogf(GL_FOG_DENSITY,1.25f);
    CHECK(get(GL_FOG) && get(GL_FOG_HINT)==GL_NICEST && real(GL_FOG_START)==.125f &&
          real(GL_FOG_END)==.875f && real(GL_FOG_DENSITY)==1.25f);
    glColor4ub(224,32,144,208);
    for (int i=0;i<3;i++) {
        glFogi(GL_FOG_MODE,modes[i]);
        CHECK(get(GL_FOG_MODE)==modes[i]);
        glBegin(GL_QUADS);
        for (int j=0;j<4;j++) quad(-1+j*.5f,edges[i],-.5f+j*.5f,edges[i+1],z[j]);
        glEnd();
    }
    CHECK(frame());
    glDisable(GL_FOG);
    return 0;
}

static int clipped(void) {
    static const double px[]={1,0,0,0},py[]={0,1,0,0};
    static float depth[WIDTH*HEIGHT];
    static u8 stencil[WIDTH*HEIGHT];
    double range[2],eq[4];
    glClearDepth(1);
    glClearStencil(0x20);
    glClear(GL_COLOR_BUFFER_BIT|GL_DEPTH_BUFFER_BIT|GL_STENCIL_BUFFER_BIT);
    glTranslated(-.5,-.25,0);
    glClipPlane(GL_CLIP_PLANE0,px);
    glClipPlane(GL_CLIP_PLANE1,py);
    glLoadIdentity();
    glGetClipPlane(GL_CLIP_PLANE1,eq);
    CHECK(!eq[0] && eq[1]==1 && !eq[2] && eq[3]==.25);
    glEnable(GL_CLIP_PLANE0);
    glEnable(GL_CLIP_PLANE1);
    glEnable(GL_DEPTH_TEST);
    glDepthRange(.75,.25);
    glDepthFunc(GL_LESS);
    glGetDoublev(GL_DEPTH_RANGE,range);
    CHECK(range[0]==.75 && range[1]==.25 && get(GL_CLIP_PLANE0) && get(GL_CLIP_PLANE1));
    glEnable(GL_ALPHA_TEST);
    glAlphaFunc(GL_GREATER,.5f);
    CHECK(get(GL_ALPHA_TEST) && get(GL_ALPHA_TEST_FUNC)==GL_GREATER && close_to(real(GL_ALPHA_TEST_REF),.5));
    glEnable(GL_STENCIL_TEST);
    glStencilFunc(GL_ALWAYS,0x53,0xff);
    glStencilMask(0xf);
    glStencilOp(GL_KEEP,GL_INCR,GL_REPLACE);
    CHECK(get(GL_STENCIL_TEST) && get(GL_STENCIL_CLEAR_VALUE)==0x20 && get(GL_STENCIL_FUNC)==GL_ALWAYS);
    CHECK(get(GL_STENCIL_REF)==0x53 && get(GL_STENCIL_VALUE_MASK)==0xff && get(GL_STENCIL_WRITEMASK)==0xf);
    CHECK(get(GL_STENCIL_FAIL)==GL_KEEP && get(GL_STENCIL_PASS_DEPTH_FAIL)==GL_INCR &&
          get(GL_STENCIL_PASS_DEPTH_PASS)==GL_REPLACE && !glGetError());
    glColor4ub(32,192,64,255);
    glBegin(GL_QUADS); quad(-1,-1,1,1,.5f); glEnd();
    glDisable(GL_CLIP_PLANE0);
    glDisable(GL_CLIP_PLANE1);
    glColor4ub(255,0,0,64); // alpha test rejects even the nearest geometry
    glBegin(GL_QUADS); quad(-1,-1,1,1,.875f); glEnd();
    glStencilMask(0xff);
    glStencilFunc(GL_ALWAYS,0x15,0xff);
    glColor4ub(16,80,224,255);
    glBegin(GL_QUADS); quad(-1,-1,.5f,1,-.5f); glEnd();
    glStencilFunc(GL_EQUAL,0x24,0xff);
    glStencilOp(0,GL_KEEP,GL_KEEP);
    glDepthMask(0);
    CHECK(!get(GL_DEPTH_WRITEMASK));
    glColor4ub(240,160,32,255);
    glBegin(GL_QUADS); quad(-1,0,1,1,.75f); glEnd();
    CHECK(frame());
    glReadPixels(0,0,WIDTH,HEIGHT,GL_DEPTH_COMPONENT,GL_FLOAT,depth);
    glReadPixels(0,0,WIDTH,HEIGHT,GL_STENCIL_INDEX,GL_UNSIGNED_BYTE,stencil);
    CHECK(!glGetError() && print_text((const char*)depth,sizeof(depth)) &&
          print_text((const char*)stencil,sizeof(stencil)));
    return 0;
}

int entry(void) {
    static const u8 format[40]={40,0,1,0,0x25,0,0,0,0,32};
    handle window=CreateWindowExW(0,W("STATIC"),W("lighting"),0x80000000,0,0,WIDTH,HEIGHT,0,0,0,0);
    handle dc=GetDC(window);
    CHECK(window && dc && ChoosePixelFormat(dc,format)==1 && SetPixelFormat(dc,1,format));
    handle first=wglCreateContext(dc),other=wglCreateContext(dc);
    CHECK(first && other && wglShareLists(first,other) && wglMakeCurrent(dc,first));
    handle gl=GetModuleHandleW(W("opengl32.dll"));
    CHECK(gl && GetProcAddress(gl,"glLightfv") && GetProcAddress(gl,"glGetClipPlane") &&
          !wglGetProcAddress("glLightfv") && !GetProcAddress(gl,"glLightdv"));
    glViewport(0,0,WIDTH,HEIGHT);
    glClearColor(0,0,0,1);
    glDisable(GL_DITHER);
    int failure;
    if ((failure=state()) || (failure=rejected()) || (failure=shared_list(dc,first,other)) ||
        (failure=directional()) || (failure=spotlight()) || (failure=fog()) || (failure=clipped()))
        return failure;
    CHECK(wglMakeCurrent(0,0) && wglDeleteContext(first) && ReleaseDC(window,dc) && DestroyWindow(window));
    return 0;
}
