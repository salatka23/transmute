// A freestanding Win64 guest. gl_texture.py evaluates the sampled colors
// independently from the texture coordinates and checks the raw rows.
#include "api.h"
int _fltused;

IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT int ChoosePixelFormat(handle,const void*);
IMPORT int SetPixelFormat(handle,int,const void*);
IMPORT int SwapBuffers(handle);
IMPORT u32 GetPixel(handle,int,int);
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
IMPORT u8 glIsEnabled(u32);
IMPORT void glEnable(u32);
IMPORT void glDisable(u32);
IMPORT void glPushClientAttrib(u32);
IMPORT void glPopClientAttrib(void);
IMPORT void glPixelStorei(u32,int);
IMPORT void glPixelStoref(u32,float);
IMPORT void glGenTextures(int,u32*);
IMPORT void glDeleteTextures(int,const u32*);
IMPORT void glBindTexture(u32,u32);
IMPORT u8 glIsTexture(u32);
IMPORT void glTexImage2D(u32,int,int,int,int,int,u32,u32,const void*);
IMPORT void glTexSubImage2D(u32,int,int,int,int,int,u32,u32,const void*);
IMPORT void glGetTexImage(u32,int,u32,u32,void*);
IMPORT void glTexParameteri(u32,u32,int);
IMPORT void glTexParameterf(u32,u32,float);
IMPORT void glTexParameteriv(u32,u32,const int*);
IMPORT void glTexParameterfv(u32,u32,const float*);
IMPORT void glGetTexParameteriv(u32,u32,int*);
IMPORT void glGetTexParameterfv(u32,u32,float*);
IMPORT void glGetTexLevelParameteriv(u32,int,u32,int*);
IMPORT void glGetTexLevelParameterfv(u32,int,u32,float*);
IMPORT void glTexEnvi(u32,u32,int);
IMPORT void glTexEnvf(u32,u32,float);
IMPORT void glTexEnviv(u32,u32,const int*);
IMPORT void glTexEnvfv(u32,u32,const float*);
IMPORT void glGetTexEnviv(u32,u32,int*);
IMPORT void glGetTexEnvfv(u32,u32,float*);
IMPORT void glViewport(int,int,int,int);
IMPORT void glClearColor(float,float,float,float);
IMPORT void glClear(u32);
IMPORT void glColor4ub(u8,u8,u8,u8);
IMPORT void glBegin(u32);
IMPORT void glTexCoord2f(float,float);
IMPORT void glTexCoord2fv(const float*);
IMPORT void glVertex2f(float,float);
IMPORT void glEnd(void);
IMPORT void glReadPixels(int,int,int,int,u32,u32,void*);
IMPORT u32 glGenLists(int);
IMPORT void glNewList(u32,u32);
IMPORT void glEndList(void);
IMPORT void glCallList(u32);
IMPORT void glDeleteLists(u32,int);
IMPORT void glInterleavedArrays(u32,int,const void*);
IMPORT void glDrawArrays(u32,int,int);
IMPORT void glFinish(void);

enum {
    WIDTH=32, HEIGHT=16, GL_QUADS=7, GL_COLOR_BUFFER_BIT=0x4000, GL_DITHER=0xbd0,
    GL_TEXTURE_2D=0xde1, GL_TEXTURE_BINDING_2D=0x8069, GL_MAX_TEXTURE_SIZE=0xd33,
    GL_TEXTURE_ENV=0x2300, GL_TEXTURE_ENV_MODE=0x2200, GL_TEXTURE_ENV_COLOR=0x2201,
    GL_TEXTURE_MAG_FILTER=0x2800, GL_TEXTURE_MIN_FILTER=0x2801,
    GL_TEXTURE_WRAP_S=0x2802, GL_TEXTURE_WRAP_T=0x2803, GL_TEXTURE_BORDER_COLOR=0x1004,
    GL_TEXTURE_WIDTH=0x1000, GL_TEXTURE_HEIGHT=0x1001, GL_TEXTURE_INTERNAL_FORMAT=0x1003,
    GL_TEXTURE_RED_SIZE=0x805c, GL_TEXTURE_ALPHA_SIZE=0x805f,
    GL_NEAREST=0x2600, GL_LINEAR=0x2601, GL_REPEAT=0x2901, GL_CLAMP_TO_EDGE=0x812f,
    GL_REPLACE=0x1e01, GL_MODULATE=0x2100, GL_T2F_V3F=0x2a27, GL_COMPILE=0x1300,
    GL_UNSIGNED_BYTE=0x1401, GL_FLOAT=0x1406, GL_UNSIGNED_SHORT_5_6_5=0x8363,
    GL_RGB=0x1907, GL_RGBA=0x1908, GL_BGR=0x80e0, GL_BGRA=0x80e1, GL_RGB8=0x8051, GL_RGBA8=0x8058,
    GL_CLIENT_PIXEL_STORE_BIT=1, GL_CLIENT_VERTEX_ARRAY_BIT=2,
    GL_PACK_SWAP_BYTES=0xd00, GL_PACK_LSB_FIRST=0xd01, GL_PACK_ROW_LENGTH=0xd02,
    GL_PACK_SKIP_ROWS=0xd03, GL_PACK_SKIP_PIXELS=0xd04, GL_PACK_ALIGNMENT=0xd05,
    GL_UNPACK_SWAP_BYTES=0xcf0, GL_UNPACK_LSB_FIRST=0xcf1, GL_UNPACK_ROW_LENGTH=0xcf2,
    GL_UNPACK_SKIP_ROWS=0xcf3, GL_UNPACK_SKIP_PIXELS=0xcf4, GL_UNPACK_ALIGNMENT=0xcf5,
    GL_INVALID_ENUM=0x500, GL_INVALID_VALUE=0x501, GL_INVALID_OPERATION=0x502, GL_OUT_OF_MEMORY=0x505
};
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
#define ERROR(code) CHECK(glGetError()==(code) && !glGetError())

static int get(u32 key) {
    int value=-1;
    glGetIntegerv(key,&value);
    return value;
}

static int parameter(u32 key) {
    int value=-1;
    glGetTexParameteriv(GL_TEXTURE_2D,key,&value);
    return value;
}

static int level(int lod,u32 key) {
    int value=-1;
    glGetTexLevelParameteriv(GL_TEXTURE_2D,lod,key,&value);
    return value;
}

static int frame(void) {
    static u8 image[WIDTH*HEIGHT*4];
    glReadPixels(0,0,WIDTH,HEIGHT,GL_RGBA,GL_UNSIGNED_BYTE,image);
    return !glGetError() && print_text((const char*)image,sizeof(image));
}

static int image(void) {
    static u8 pixels[4*4*4];
    glGetTexImage(GL_TEXTURE_2D,0,GL_RGBA,GL_UNSIGNED_BYTE,pixels);
    return !glGetError() && print_text((const char*)pixels,sizeof(pixels));
}

static void clear(void) {
    glViewport(0,0,WIDTH,HEIGHT);
    glDisable(GL_DITHER);
    glClearColor(0,0,0,1);
    glClear(GL_COLOR_BUFFER_BIT);
}

static int lifecycle(handle dc,handle first,handle independent,u32* id) {
    const u32 high=0xffc00042,zero=0;
    u32 ids[3];
    glGenTextures(0,0);
    glDeleteTextures(0,0);
    glGenTextures(3,ids);
    CHECK(ids[0] && ids[1] && ids[2] && ids[0]!=ids[1] && ids[0]!=ids[2] && ids[1]!=ids[2]);
    CHECK(!glIsTexture(0) && !glIsTexture(ids[0]) && !get(GL_TEXTURE_BINDING_2D));
    glBindTexture(GL_TEXTURE_2D,high);
    CHECK(glIsTexture(high) && (u32)get(GL_TEXTURE_BINDING_2D)==high);
    glDeleteTextures(1,&zero);
    CHECK(glIsTexture(high));
    glDeleteTextures(1,&high);
    glDeleteTextures(1,&high);
    CHECK(!glIsTexture(high) && !get(GL_TEXTURE_BINDING_2D));
    glDeleteTextures(2,ids+1);
    CHECK(!glIsTexture(ids[1]) && !glIsTexture(ids[2]));
    glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,1,1,0,GL_RGBA,GL_UNSIGNED_BYTE,0);
    *id=ids[0];
    glBindTexture(GL_TEXTURE_2D,*id);
    CHECK(glIsTexture(*id) && (u32)get(GL_TEXTURE_BINDING_2D)==*id && !level(0,GL_TEXTURE_WIDTH));
    CHECK(wglMakeCurrent(dc,independent) && !glIsTexture(*id) && !get(GL_TEXTURE_BINDING_2D));
    glBindTexture(GL_TEXTURE_2D,*id);
    glTexImage2D(GL_TEXTURE_2D,0,GL_RGB8,2,2,0,GL_RGB,GL_UNSIGNED_BYTE,0);
    CHECK(glIsTexture(*id) && level(0,GL_TEXTURE_WIDTH)==2 && !glGetError());
    CHECK(wglMakeCurrent(dc,first) && wglDeleteContext(independent));
    CHECK(glIsTexture(*id) && !level(0,GL_TEXTURE_WIDTH) && !glGetError());
    return 0;
}

static int upload(void) {
    // One skipped row and one skipped BGR pixel. Fifteen bytes round up
    // to a 16-byte guest stride. No row starts with a texel of the image.
    static const u8 source[][16]={
        {0},
        {7,8,9,  8,32,16, 24,32,80, 40,32,144, 56,32,208, 0xee},
        {7,8,9, 40,96,16, 56,96,80, 72,96,144, 88,96,208, 0xee},
        {7,8,9, 72,160,16, 88,160,80, 104,160,144, 120,160,208, 0xee},
        {7,8,9, 104,224,16, 120,224,80, 136,224,144, 152,224,208, 0xee}
    };
    glPixelStoref(GL_UNPACK_ALIGNMENT,8);
    glPixelStorei(GL_UNPACK_ROW_LENGTH,5);
    glPixelStorei(GL_UNPACK_SKIP_ROWS,1);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS,1);
    glPixelStorei(GL_UNPACK_LSB_FIRST,-1);
    glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,4,4,0,GL_BGR,GL_UNSIGNED_BYTE,source);
    float h=0;
    glGetTexLevelParameterfv(GL_TEXTURE_2D,0,GL_TEXTURE_HEIGHT,&h);
    CHECK(h==4 && level(0,GL_TEXTURE_WIDTH)==4 && level(0,GL_TEXTURE_INTERNAL_FORMAT)==GL_RGBA8);
    CHECK(level(0,GL_TEXTURE_RED_SIZE)==8 && level(0,GL_TEXTURE_ALPHA_SIZE)==8 && !glGetError());

    static const u8 big_endian[]={0xf8,0, 0x07,0xe0, 0,0x1f, 0xff,0xff};
    u8 copy[8];
    u32 rgba[4];
    glPushClientAttrib(GL_CLIENT_PIXEL_STORE_BIT);
    glPixelStorei(GL_UNPACK_ALIGNMENT,1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH,0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS,0);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS,0);
    glPixelStorei(GL_UNPACK_LSB_FIRST,0);
    glPixelStorei(GL_UNPACK_SWAP_BYTES,1);
    glTexImage2D(GL_TEXTURE_2D,1,GL_RGB8,2,2,0,GL_RGB,GL_UNSIGNED_SHORT_5_6_5,big_endian);
    glGetTexImage(GL_TEXTURE_2D,1,GL_RGBA,GL_UNSIGNED_BYTE,rgba);
    CHECK(rgba[0]==0xff0000ff && rgba[1]==0xff00ff00 && rgba[2]==0xffff0000 && rgba[3]==0xffffffff);
    glPixelStorei(GL_PACK_SWAP_BYTES,1);
    glPixelStorei(GL_PACK_LSB_FIRST,1);
    glGetTexImage(GL_TEXTURE_2D,1,GL_RGB,GL_UNSIGNED_SHORT_5_6_5,copy);
    for (int i=0;i<8;i++) CHECK(copy[i]==big_endian[i]);
    glTexImage2D(GL_TEXTURE_2D,2,GL_RGBA8,1,1,0,GL_RGBA,GL_UNSIGNED_BYTE,0);
    glGetTexImage(GL_TEXTURE_2D,2,GL_RGBA,GL_UNSIGNED_BYTE,rgba);
    CHECK(!rgba[0] && level(2,GL_TEXTURE_HEIGHT)==1 && !glGetError());
    glPopClientAttrib();
    CHECK(get(GL_UNPACK_ALIGNMENT)==8 && get(GL_UNPACK_ROW_LENGTH)==5 && get(GL_UNPACK_LSB_FIRST)==1);
    CHECK(get(GL_UNPACK_SKIP_ROWS)==1 && get(GL_UNPACK_SKIP_PIXELS)==1 && !get(GL_UNPACK_SWAP_BYTES));
    CHECK(!get(GL_PACK_SWAP_BYTES) && !get(GL_PACK_LSB_FIRST) && get(GL_PACK_ALIGNMENT)==4);
    return 0;
}

static int rejected(u32 id) {
    u32 old;
    u8* pages=(u8*)VirtualAlloc(0,12288,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
    CHECK(pages && VirtualProtect(pages+4096,4096,1,&old));
    u32* tail=(u32*)(pages+4092);
    *tail=id;
    glGenTextures(-1,tail);
    ERROR(GL_INVALID_VALUE);
    glDeleteTextures(65537,tail);
    ERROR(GL_INVALID_VALUE);
    glGenTextures(2,tail);
    ERROR(GL_INVALID_OPERATION);
    glDeleteTextures(2,tail);
    ERROR(GL_INVALID_OPERATION);
    CHECK(*tail==id && glIsTexture(id));
    glBindTexture(0xffff,id);
    ERROR(GL_INVALID_ENUM);
    glBegin(GL_QUADS);
    glBindTexture(GL_TEXTURE_2D,0);
    glEnd();
    ERROR(GL_INVALID_OPERATION);
    CHECK((u32)get(GL_TEXTURE_BINDING_2D)==id);
    glGetTexLevelParameteriv(GL_TEXTURE_2D,-1,GL_TEXTURE_WIDTH,(int*)tail);
    ERROR(GL_INVALID_VALUE);
    glGetTexParameteriv(GL_TEXTURE_2D,GL_TEXTURE_WIDTH,(int*)tail);
    ERROR(GL_INVALID_ENUM);
    glGetTexParameterfv(GL_TEXTURE_2D,GL_TEXTURE_BORDER_COLOR,(float*)tail);
    ERROR(GL_INVALID_OPERATION);
    glTexEnvfv(GL_TEXTURE_ENV,GL_TEXTURE_ENV_COLOR,(const float*)tail);
    ERROR(GL_INVALID_OPERATION);
    glTexParameterfv(GL_TEXTURE_2D,GL_TEXTURE_BORDER_COLOR,(const float*)tail);
    ERROR(GL_INVALID_OPERATION);
    glTexParameterf(GL_TEXTURE_2D,GL_TEXTURE_BORDER_COLOR,1);
    ERROR(GL_INVALID_ENUM);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,0x2700);
    ERROR(GL_INVALID_ENUM);
    glPixelStorei(GL_PACK_SKIP_PIXELS,-1);
    ERROR(GL_INVALID_VALUE);
    glPixelStoref(GL_UNPACK_ALIGNMENT,3);
    ERROR(GL_INVALID_VALUE);
    glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,get(GL_MAX_TEXTURE_SIZE)+1,1,0,GL_RGBA,GL_UNSIGNED_BYTE,0);
    ERROR(GL_INVALID_VALUE);
    glTexImage2D(GL_TEXTURE_2D,0,-1,4,4,0,GL_RGBA,GL_UNSIGNED_BYTE,0);
    ERROR(GL_INVALID_VALUE);
    glTexImage2D(GL_TEXTURE_2D,0,GL_RGB8,4,4,0,GL_RGBA,GL_UNSIGNED_SHORT_5_6_5,0);
    ERROR(GL_INVALID_OPERATION);
    glTexSubImage2D(GL_TEXTURE_2D,0,3,1,2,1,GL_RGBA,GL_UNSIGNED_BYTE,tail);
    ERROR(GL_INVALID_VALUE);
    glTexSubImage2D(GL_TEXTURE_2D,0,0x7fffffff,0,1,1,GL_RGB,GL_UNSIGNED_BYTE,tail);
    ERROR(GL_INVALID_VALUE);
    glTexSubImage2D(GL_TEXTURE_2D,3,0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,tail);
    ERROR(GL_INVALID_OPERATION);
    glTexSubImage2D(GL_TEXTURE_2D,0,0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,0);
    ERROR(GL_INVALID_OPERATION);
    glGetTexImage(GL_TEXTURE_2D,0,GL_RGBA,GL_UNSIGNED_BYTE,0);
    ERROR(GL_INVALID_OPERATION);
    glGetTexImage(GL_TEXTURE_2D,0,0xffff,GL_UNSIGNED_BYTE,tail);
    ERROR(GL_INVALID_ENUM);

    glPushClientAttrib(GL_CLIENT_PIXEL_STORE_BIT);
    glPixelStorei(GL_UNPACK_ROW_LENGTH,0x7fffffff);
    glPixelStorei(GL_UNPACK_SKIP_ROWS,0x7fffffff);
    glTexSubImage2D(GL_TEXTURE_2D,0,0,0,1,1,GL_RGBA,GL_FLOAT,tail);
    ERROR(GL_INVALID_OPERATION);
    glPixelStorei(GL_PACK_ROW_LENGTH,0x7fffffff);
    glGetTexImage(GL_TEXTURE_2D,0,GL_RGBA,GL_UNSIGNED_BYTE,tail);
    ERROR(GL_OUT_OF_MEMORY);
    glPixelStorei(GL_PACK_ROW_LENGTH,5);
    glPixelStorei(GL_PACK_SKIP_PIXELS,1);
    glGetTexImage(GL_TEXTURE_2D,0,GL_RGBA,GL_UNSIGNED_BYTE,(void*)~(u64)1);
    ERROR(GL_INVALID_OPERATION);
    // First row writable, second row inaccessible. No partial stores.
    glGetTexImage(GL_TEXTURE_2D,0,GL_RGBA,GL_UNSIGNED_BYTE,pages+4096-20);
    ERROR(GL_INVALID_OPERATION);
    glReadPixels(0,0,4,4,GL_RGBA,GL_UNSIGNED_BYTE,pages+4096-20);
    ERROR(GL_INVALID_OPERATION);
    CHECK(*tail==id && !tail[-3]);
    glPixelStorei(GL_UNPACK_ROW_LENGTH,0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS,0);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS,0);
    glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,1,2,0,GL_RGBA,GL_UNSIGNED_BYTE,tail);
    ERROR(GL_INVALID_OPERATION);
    glTexSubImage2D(GL_TEXTURE_2D,0,0,0,1,2,GL_RGBA,GL_UNSIGNED_BYTE,tail);
    ERROR(GL_INVALID_OPERATION);
    glTexSubImage2D(GL_TEXTURE_2D,0,4,4,0,0,GL_RGBA,GL_UNSIGNED_BYTE,0);
    CHECK(!glGetError() && level(0,GL_TEXTURE_WIDTH)==4);

    // Skip an entire inaccessible page between rows. The last row has
    // no readable padding, and the same gap must remain untouched on pack.
    glPixelStorei(GL_UNPACK_ROW_LENGTH,2048);
    glPixelStorei(GL_PACK_ROW_LENGTH,2048);
    glPixelStorei(GL_PACK_SKIP_PIXELS,0);
    tail[0]=0xff12cd34;
    tail[2048]=0xff56ef78;
    glTexImage2D(GL_TEXTURE_2D,1,GL_RGBA8,1,2,0,GL_RGBA,GL_UNSIGNED_BYTE,tail);
    tail[0]=tail[2048]=0;
    glGetTexImage(GL_TEXTURE_2D,1,GL_RGBA,GL_UNSIGNED_BYTE,tail);
    CHECK(tail[0]==0xff12cd34 && tail[2048]==0xff56ef78 && !glGetError());
    glPopClientAttrib();

    u32 list=glGenLists(1);
    CHECK(list);
    glNewList(list,GL_COMPILE);
    glBindTexture(GL_TEXTURE_2D,0);
    glEndList();
    ERROR(GL_INVALID_OPERATION);
    glCallList(list);
    CHECK((u32)get(GL_TEXTURE_BINDING_2D)==id && !glGetError());
    glNewList(list,GL_COMPILE);
    glTexSubImage2D(GL_TEXTURE_2D,0,0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,(const void*)1);
    glEndList();
    ERROR(GL_INVALID_OPERATION);
    CHECK(VirtualFree(pages,0,MEM_RELEASE));
    glCallList(list);
    glDeleteLists(list,1);
    CHECK((u32)get(GL_TEXTURE_BINDING_2D)==id && !glGetError());
    return 0;
}

static int repeat_and_record(u32* list) {
    static const float color[]={0,1,0,1},uv[]={1.75f,-.5f};
    const int filter=GL_NEAREST;
    float saved[4];
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
    glTexParameteriv(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,&filter);
    glTexParameterf(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_REPEAT);
    glTexParameterfv(GL_TEXTURE_2D,GL_TEXTURE_BORDER_COLOR,color);
    glGetTexParameterfv(GL_TEXTURE_2D,GL_TEXTURE_BORDER_COLOR,saved);
    CHECK(!saved[0] && saved[1]==1 && !saved[2] && saved[3]==1);
    glTexEnvfv(GL_TEXTURE_ENV,GL_TEXTURE_ENV_COLOR,color);
    glGetTexEnvfv(GL_TEXTURE_ENV,GL_TEXTURE_ENV_COLOR,saved);
    CHECK(!saved[0] && saved[1]==1 && !saved[2] && saved[3]==1);
    glTexEnvf(GL_TEXTURE_ENV,GL_TEXTURE_ENV_MODE,GL_REPLACE);
    glEnable(GL_TEXTURE_2D);
    glColor4ub(0,0,0,0);
    CHECK(glIsEnabled(GL_TEXTURE_2D) && get(GL_TEXTURE_2D)==1);
    glBegin(GL_QUADS);
    glTexCoord2f(-.25f,-.5f); glVertex2f(-1,-1);
    glTexCoord2fv(uv);        glVertex2f(1,-1);
    glTexCoord2f(1.75f,.5f);  glVertex2f(1,1);
    glTexCoord2f(-.25f,.5f);  glVertex2f(-1,1);
    glEnd();
    CHECK(frame());

    static float vertices[][5]={
        {0,0,-1,-1,0}, {1,0,1,-1,0}, {1,1,1,1,0}, {0,1,-1,1,0}
    };
    *list=glGenLists(1);
    CHECK(*list);
    glPushClientAttrib(GL_CLIENT_VERTEX_ARRAY_BIT);
    glNewList(*list,GL_COMPILE);
    glInterleavedArrays(GL_T2F_V3F,0,vertices);
    glDrawArrays(GL_QUADS,0,4);
    glEndList();
    glPopClientAttrib();
    for (int i=0;i<4;i++) vertices[i][0]=vertices[i][1]=0;
    glFinish();
    CHECK(!glGetError());
    return 0;
}

static int shared(u32 id,u32 list) {
    int mode=0;
    glGetTexEnviv(GL_TEXTURE_ENV,GL_TEXTURE_ENV_MODE,&mode);
    CHECK(mode==GL_MODULATE && !glIsEnabled(GL_TEXTURE_2D) && !get(GL_TEXTURE_BINDING_2D));
    CHECK(!level(0,GL_TEXTURE_WIDTH) && glIsTexture(id));
    CHECK(get(GL_UNPACK_ALIGNMENT)==4 && !get(GL_UNPACK_ROW_LENGTH) && !get(GL_UNPACK_SKIP_ROWS));
    glBindTexture(GL_TEXTURE_2D,id);
    CHECK(level(0,GL_TEXTURE_WIDTH)==4 && parameter(GL_TEXTURE_MAG_FILTER)==GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
    mode=GL_REPLACE;
    glTexEnviv(GL_TEXTURE_ENV,GL_TEXTURE_ENV_MODE,&mode);
    glEnable(GL_TEXTURE_2D);
    clear();
    glCallList(list);
    CHECK(frame());

    static const u8 patch[][16]={
        {0},
        {0,0,0,0, 0,0,255,64, 0,255,0,128},
        {0,0,0,0, 255,0,0,192, 0,255,255,0}
    };
    glPixelStorei(GL_UNPACK_ROW_LENGTH,3);
    glPixelStorei(GL_UNPACK_SKIP_ROWS,1);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS,1);
    glPixelStorei(GL_UNPACK_ALIGNMENT,8);
    glTexSubImage2D(GL_TEXTURE_2D,0,1,1,2,2,GL_BGRA,GL_UNSIGNED_BYTE,patch);
    u8 packed[88];
    for (u32 i=0;i<sizeof(packed);i++) packed[i]=0xa5;
    glPushClientAttrib(GL_CLIENT_PIXEL_STORE_BIT);
    glPixelStorei(GL_PACK_ROW_LENGTH,5);
    glPixelStorei(GL_PACK_SKIP_ROWS,1);
    glPixelStorei(GL_PACK_SKIP_PIXELS,1);
    glPixelStorei(GL_PACK_ALIGNMENT,8);
    glGetTexImage(GL_TEXTURE_2D,0,GL_BGR,GL_UNSIGNED_BYTE,packed);
    CHECK(!glGetError() && print_text((const char*)packed,sizeof(packed)));
    glPopClientAttrib();
    CHECK(image());
    glFinish();
    return 0;
}

static int updated(handle dc,u32 id,u32 list) {
    u8 binding=0;
    float alignment=0;
    double length=0;
    glGetBooleanv(GL_TEXTURE_BINDING_2D,&binding);
    glGetFloatv(GL_UNPACK_ALIGNMENT,&alignment);
    glGetDoublev(GL_UNPACK_ROW_LENGTH,&length);
    CHECK(binding && alignment==8 && length==5 && (u32)get(GL_TEXTURE_BINDING_2D)==id);
    glBindTexture(GL_TEXTURE_2D,0);
    CHECK(!get(GL_TEXTURE_BINDING_2D) && level(0,GL_TEXTURE_WIDTH)==1 && glIsEnabled(GL_TEXTURE_2D));
    glBindTexture(GL_TEXTURE_2D,id);
    CHECK(parameter(GL_TEXTURE_WRAP_S)==GL_CLAMP_TO_EDGE && parameter(GL_TEXTURE_MAG_FILTER)==GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
    glTexEnvi(GL_TEXTURE_ENV,GL_TEXTURE_ENV_MODE,GL_MODULATE);
    glColor4ub(255,255,255,255);
    clear();
    glCallList(list);
    glDeleteLists(list,1);
    CHECK(frame());

    u8 packed[48];
    for (u32 i=0;i<sizeof(packed);i++) packed[i]=0x5c;
    glPixelStorei(GL_PACK_ROW_LENGTH,5);
    glPixelStorei(GL_PACK_SKIP_ROWS,1);
    glPixelStorei(GL_PACK_SKIP_PIXELS,1);
    glPixelStorei(GL_PACK_ALIGNMENT,8);
    glReadPixels(8,4,2,2,GL_RGB,GL_UNSIGNED_BYTE,packed);
    for (u32 i=0;i<sizeof(packed);i++) {
        u32 j=i%16;
        u8 expected=i>=16 && j>=3 && j<9 ? (j%3 ? 0 : 255) : 0x5c;
        CHECK(packed[i]==expected);
    }
    CHECK(!glGetError() && SwapBuffers(dc) && GetPixel(dc,8,HEIGHT-1-4)==255);
    glDisable(GL_TEXTURE_2D);
    glDeleteTextures(1,&id);
    CHECK(!glIsTexture(id) && !get(GL_TEXTURE_BINDING_2D) && level(0,GL_TEXTURE_WIDTH)==1 && !glGetError());
    return 0;
}

int entry(void) {
    static const u8 format[40]={40,0,1,0,0x25,0,0,0,0,32};
    handle window=CreateWindowExW(0,W("STATIC"),W("textures"),0x80000000,0,0,WIDTH,HEIGHT,0,0,0,0);
    handle dc=GetDC(window);
    CHECK(window && dc && ChoosePixelFormat(dc,format)==1 && SetPixelFormat(dc,1,format));
    handle first=wglCreateContext(dc),other=wglCreateContext(dc),independent=wglCreateContext(dc);
    CHECK(first && other && independent && wglShareLists(first,other) && wglMakeCurrent(dc,first));
    handle gl=GetModuleHandleW(W("opengl32.dll"));
    CHECK(gl && GetProcAddress(gl,"glTexImage2D") && GetProcAddress(gl,"glGetTexParameterfv"));
    CHECK(!GetProcAddress(gl,"glBindBuffer") && !wglGetProcAddress("glTexImage2D"));
    clear();
    u32 id,list;
    int failure;
    if ((failure=lifecycle(dc,first,independent,&id)) || (failure=upload()) ||
        (failure=rejected(id)) || (failure=repeat_and_record(&list))) return failure;
    CHECK(wglMakeCurrent(dc,other));
    if ((failure=shared(id,list))) return failure;
    CHECK(wglMakeCurrent(dc,first));
    if ((failure=updated(dc,id,list))) return failure;
    CHECK(wglMakeCurrent(dc,other) && wglDeleteContext(first));
    // Deletion removed the name but this context still holds the old object.
    CHECK(!glIsTexture(id) && (u32)get(GL_TEXTURE_BINDING_2D)==id && glIsEnabled(GL_TEXTURE_2D));
    CHECK(image());
    glBindTexture(GL_TEXTURE_2D,id);
    CHECK(glIsTexture(id) && !level(0,GL_TEXTURE_WIDTH) && parameter(GL_TEXTURE_WRAP_S)==GL_REPEAT);
    glDeleteTextures(1,&id);
    CHECK(!glGetError() && wglMakeCurrent(0,0) && wglDeleteContext(other));
    CHECK(ReleaseDC(window,dc) && DestroyWindow(window));
    return 0;
}
