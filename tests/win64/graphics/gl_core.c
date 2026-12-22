// OpenGL 3.3 core profile from a freestanding Win64 PE: WGL_ARB_create_context,
// WGL_ARB_pixel_format, GLSL, VAOs, buffer mapping, uniform buffers,
// instancing, framebuffer objects, blits, sync objects and SwapBuffers.
// Every color written by a shader is an exact function of the pixel index,
// so the readback comparisons are bit-exact.
#include "api.h"
int _fltused;

typedef struct {
    u16 size,version;
    u32 flags;
    u8 type,bits,red,red_shift,green,green_shift,blue,blue_shift,alpha,alpha_shift;
    u8 accum,r_accum,g_accum,b_accum,a_accum,depth,stencil,aux,layer,reserved;
    u32 layer_mask,visible,damage;
} pixel_format;

IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT u32 GetPixel(handle,int,int);
IMPORT int ChoosePixelFormat(handle,const pixel_format*);
IMPORT int SetPixelFormat(handle,int,const pixel_format*);
IMPORT int SwapBuffers(handle);
IMPORT handle wglCreateContext(handle);
IMPORT int wglMakeCurrent(handle,handle);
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
IMPORT void glReadPixels(int,int,int,int,u32,u32,void*);
IMPORT void glGenTextures(int,u32*);
IMPORT void glBindTexture(u32,u32);
IMPORT void glTexImage2D(u32,int,int,int,int,int,u32,u32,const void*);
IMPORT void glTexParameteri(u32,u32,int);
IMPORT void glDrawArrays(u32,int,int);
IMPORT void glFinish(void);
IMPORT void glReadBuffer(u32);

#define GL(ret,name,args) static ret (*name) args;
#define FUNCTIONS \
    GL(u32,glCreateShader,(u32)) GL(void,glShaderSource,(u32,int,const char* const*,const int*)) \
    GL(void,glCompileShader,(u32)) GL(void,glGetShaderiv,(u32,u32,int*)) \
    GL(u32,glCreateProgram,(void)) GL(void,glAttachShader,(u32,u32)) GL(void,glLinkProgram,(u32)) \
    GL(void,glGetProgramiv,(u32,u32,int*)) GL(void,glUseProgram,(u32)) \
    GL(void,glGetShaderInfoLog,(u32,int,int*,char*)) GL(void,glBindAttribLocation,(u32,u32,const char*)) \
    GL(void,glGenVertexArrays,(int,u32*)) GL(void,glBindVertexArray,(u32)) \
    GL(void,glGenBuffers,(int,u32*)) GL(void,glBindBuffer,(u32,u32)) \
    GL(void,glBufferData,(u32,long long,const void*,u32)) GL(void,glDeleteBuffers,(int,const u32*)) \
    GL(void,glVertexAttribPointer,(u32,int,u32,u8,int,const void*)) GL(void,glEnableVertexAttribArray,(u32)) \
    GL(void,glVertexAttribDivisor,(u32,u32)) GL(int,glGetUniformLocation,(u32,const char*)) \
    GL(void,glUniform4f,(int,float,float,float,float)) GL(void,glGetUniformfv,(u32,int,float*)) \
    GL(u32,glGetUniformBlockIndex,(u32,const char*)) GL(void,glUniformBlockBinding,(u32,u32,u32)) \
    GL(void,glBindBufferBase,(u32,u32,u32)) GL(void,glDrawArraysInstanced,(u32,int,int,int)) \
    GL(void*,glMapBufferRange,(u32,long long,long long,u32)) GL(u8,glUnmapBuffer,(u32)) \
    GL(void,glFlushMappedBufferRange,(u32,long long,long long)) GL(void,glGetBufferPointerv,(u32,u32,void**)) \
    GL(void,glGenFramebuffers,(int,u32*)) GL(void,glBindFramebuffer,(u32,u32)) \
    GL(void,glFramebufferTexture2D,(u32,u32,u32,u32,int)) GL(u32,glCheckFramebufferStatus,(u32)) \
    GL(void,glBlitFramebuffer,(int,int,int,int,int,int,int,int,u32,u32)) \
    GL(void,glGetFramebufferAttachmentParameteriv,(u32,u32,u32,int*)) \
    GL(void*,glFenceSync,(u32,u32)) GL(u32,glClientWaitSync,(void*,u32,u64)) GL(void,glDeleteSync,(void*)) \
    GL(u8,glIsSync,(void*)) GL(const char*,glGetStringi,(u32,u32)) GL(void,glGetBufferSubData,(u32,long long,long long,void*))
FUNCTIONS
#undef GL

enum { WIDTH=96, HEIGHT=64, RGBA=0x1908, UBYTE=0x1401 };
static u32 pixels[WIDTH*HEIGHT];

static int load(void) {
#define GL(ret,name,args) if (!(name=(ret(*)args)wglGetProcAddress(#name))) return 0;
    FUNCTIONS
#undef GL
    return 1;
}

static u32 shader(u32 type,const char* source) {
    u32 id=glCreateShader(type);
    int ok=0;
    glShaderSource(id,1,&source,0);
    glCompileShader(id);
    glGetShaderiv(id,0x8b81,&ok); // GL_COMPILE_STATUS
    if (!ok) {
        static char log[512];
        int length=0;
        glGetShaderInfoLog(id,sizeof(log),&length,log);
        print_text(log,(u32)length);
    }
    return ok ? id : 0;
}

static u32 program(const char* vs,const char* fs) {
    u32 v=shader(0x8b31,vs),f=shader(0x8b30,fs);
    if (!v || !f) return 0;
    u32 p=glCreateProgram();
    glAttachShader(p,v);
    glAttachShader(p,f);
    glBindAttribLocation(p,0,"position");
    glLinkProgram(p);
    int ok=0;
    glGetProgramiv(p,0x8b82,&ok); // GL_LINK_STATUS
    return ok ? p : 0;
}

static const char* gradient_vs =
    "#version 330 core\n"
    "in vec2 position;\n"
    "void main() { gl_Position = vec4(position, 0.0, 1.0); }\n";
static const char* gradient_fs =
    "#version 330 core\n"
    "uniform vec4 tint;\n"
    "out vec4 color;\n"
    "void main() { color = vec4(floor(gl_FragCoord.xy) / 255.0, tint.b, 1.0); }\n";
// Each instance draws an 8x8 pixel square; its color comes from a std140 block.
static const char* instance_vs =
    "#version 330 core\n"
    "in vec2 position;\n"
    "layout(location = 1) in vec2 origin;\n"
    "flat out int which;\n"
    "void main() {\n"
    "  vec2 pixel = origin + position * 8.0;\n"
    "  gl_Position = vec4(pixel / vec2(96.0, 64.0) * 2.0 - 1.0, 0.0, 1.0);\n"
    "  which = gl_InstanceID;\n"
    "}\n";
static const char* instance_fs =
    "#version 330 core\n"
    "layout(std140) uniform Palette { vec4 colors[4]; };\n"
    "flat in int which;\n"
    "out vec4 color;\n"
    "void main() { color = colors[which]; }\n";

static const float quad[]={-1,-1, 1,-1, -1,1, 1,1};
static const float unit[]={0,0, 1,0, 0,1, 1,1};
static const float origins[]={4,4, 20,4, 36,4, 52,4};
static const float palette[16]={1,0,0,1, 0,1,0,1, 0,0,1,1, 1,1,1,1};
static const u32 palette_rgba[4]={0xff0000ff,0xff00ff00,0xffff0000,0xffffffff};

static u32 gradient(u32 x,u32 y,u32 blue) { return 0xff000000 | (blue<<16) | (y<<8) | x; }

// The guest's view of glReadPixels rows: bottom-up.
static int check_frame(void) {
    glReadPixels(0,0,WIDTH,HEIGHT,RGBA,UBYTE,pixels);
    if (glGetError()) return 0;
    for (u32 y=0;y<HEIGHT;++y) for (u32 x=0;x<WIDTH;++x) {
        u32 want=gradient(x,y,0x80);
        for (u32 i=0;i<4;++i)
            if (x>=4+16*i && x<12+16*i && y>=4 && y<12) want=palette_rgba[i];
        if (x>=64 && x<80 && y>=32 && y<48) want=gradient(x-64,y-32,0x40);
        if (pixels[y*WIDTH+x]!=want) return 0;
    }
    return 1;
}

int entry(void) {
    handle window=CreateWindowExW(0,W("STATIC"),W("Core"),0x90000000,0,0,WIDTH,HEIGHT,0,0,0,0);
    handle dc=GetDC(window);
    static const pixel_format requested={40,1,0x25,0,32};
    if (!window || !dc || !SetPixelFormat(dc,ChoosePixelFormat(dc,&requested),&requested)) return 1;
    handle legacy=wglCreateContext(dc);
    if (!legacy || !wglMakeCurrent(dc,legacy)) return 2;
    const char* (*extensions)(handle)=(const char*(*)(handle))wglGetProcAddress("wglGetExtensionsStringARB");
    handle (*create)(handle,handle,const int*)=(handle(*)(handle,handle,const int*))wglGetProcAddress("wglCreateContextAttribsARB");
    int (*choose)(handle,const int*,const float*,u32,int*,u32*)=
        (int(*)(handle,const int*,const float*,u32,int*,u32*))wglGetProcAddress("wglChoosePixelFormatARB");
    int (*attribs)(handle,int,int,u32,const int*,int*)=
        (int(*)(handle,int,int,u32,const int*,int*))wglGetProcAddress("wglGetPixelFormatAttribivARB");
    int (*interval)(int)=(int(*)(int))wglGetProcAddress("wglSwapIntervalEXT");
    if (!extensions || !create || !choose || !attribs || !interval) return 3;
    const char* list=extensions(dc);
    int found=0;
    for (const char* p=list;*p;++p) {
        const char* want="WGL_ARB_create_context_profile";
        u32 i=0;
        while (want[i] && p[i]==want[i]) ++i;
        if (!want[i]) found=1;
    }
    if (!found) return 4;
    // WGL_ARB_pixel_format: one RGBA8/D24S8 format; multisampling is unavailable.
    const int want_format[]={0x2001,1, 0x2010,1, 0x2011,1, 0x2013,0x202b, 0x2014,32, 0x2022,24, 0x2023,8, 0};
    const int want_msaa[]={0x2010,1, 0x2041,1, 0x2042,4, 0};
    int format=0;
    u32 count=7;
    if (!choose(dc,want_format,0,1,&format,&count) || count!=1 || format!=1) return 5;
    if (!choose(dc,want_msaa,0,1,&format,&count) || count!=0) return 6;
    const int keys[]={0x2000,0x2022,0x2023,0x2013,0x2011};
    int values[5]={0};
    if (!attribs(dc,1,0,5,keys,values) || values[0]!=1 || values[1]!=24 || values[2]!=8 ||
        values[3]!=0x202b || values[4]!=1) return 7;
    // WGL_ARB_create_context: 4.5 is not available, nor a 3.2+ compatibility profile.
    const int too_new[]={0x2091,4, 0x2092,5, 0x9126,1, 0};
    const int compat[]={0x2091,3, 0x2092,3, 0x9126,2, 0};
    const int core[]={0x2091,3, 0x2092,3, 0x2094,2, 0x9126,1, 0};
    if (create(dc,0,too_new) || GetLastError()!=0x2095) return 8;
    if (create(dc,0,compat) || GetLastError()!=0x2096) return 9;
    handle ctx=create(dc,0,core);
    if (!ctx || !wglMakeCurrent(dc,ctx) || !wglDeleteContext(legacy) || !interval(0)) return 10;
    if (!load()) return 11;
    int major=0,minor=0,extension_count=0;
    glGetIntegerv(0x821b,&major);
    glGetIntegerv(0x821c,&minor);
    glGetIntegerv(0x821d,&extension_count);
    if (major*10+minor<33 || extension_count<=0 || !glGetStringi(0x1f03,0) || glGetError()) return 12;
    if (glGetString(0x1f03) || glGetError()!=0x500 || !glGetString(0x8b8c)) return 13; // core: no GL_EXTENSIONS
    // Default framebuffer: name 0, a back color buffer of the window size.
    int binding=-1,type=0,viewport[4]={0};
    glGetIntegerv(0x8ca6,&binding);
    glGetIntegerv(0xba2,viewport);
    glGetFramebufferAttachmentParameteriv(0x8d40,0x0405,0x8cd0,&type); // BACK, OBJECT_TYPE
    if (binding || viewport[2]!=WIDTH || viewport[3]!=HEIGHT || type!=0x8218 || glGetError()) return 14;

    u32 gradient_program=program(gradient_vs,gradient_fs);
    u32 instance_program=program(instance_vs,instance_fs);
    if (!gradient_program || !instance_program) return 15;
    u32 vao[2],buffers[4];
    glGenVertexArrays(2,vao);
    glGenBuffers(4,buffers);
    glBindVertexArray(vao[0]);
    glBindBuffer(0x8892,buffers[0]); // GL_ARRAY_BUFFER
    glBufferData(0x8892,sizeof(quad),quad,0x88e4);
    glVertexAttribPointer(0,2,0x1406,0,0,0);
    glEnableVertexAttribArray(0);
    // Instance data is written through a mapped range with explicit flushes.
    glBindVertexArray(vao[1]);
    glBindBuffer(0x8892,buffers[1]);
    glBufferData(0x8892,sizeof(unit),unit,0x88e4);
    glVertexAttribPointer(0,2,0x1406,0,0,0);
    glEnableVertexAttribArray(0);
    glBindBuffer(0x8892,buffers[2]);
    glBufferData(0x8892,256,0,0x88e8); // GL_DYNAMIC_DRAW
    float* mapped=(float*)glMapBufferRange(0x8892,64,sizeof(origins),0x0002|0x0010|0x0004); // WRITE|FLUSH_EXPLICIT|INVALIDATE_RANGE
    void* pointer=0;
    glGetBufferPointerv(0x8892,0x88bd,&pointer);
    if (!mapped || pointer!=mapped || ((u64)mapped&63)) return 16;
    for (u32 i=0;i<8;++i) mapped[i]=origins[i];
    glFlushMappedBufferRange(0x8892,0,sizeof(origins));
    if (!glUnmapBuffer(0x8892) || glGetError()) return 17;
    glVertexAttribPointer(1,2,0x1406,0,0,(const void*)64);
    glVertexAttribDivisor(1,1);
    glEnableVertexAttribArray(1);
    // Read mapping returns the bytes just flushed.
    float* readback=(float*)glMapBufferRange(0x8892,64,sizeof(origins),0x0001);
    if (!readback) return 18;
    for (u32 i=0;i<8;++i) if (readback[i]!=origins[i]) return 18;
    glUnmapBuffer(0x8892);
    float copy[8]={0};
    glGetBufferSubData(0x8892,64,sizeof(copy),copy);
    for (u32 i=0;i<8;++i) if (copy[i]!=origins[i]) return 19;
    glBindBuffer(0x8a11,buffers[3]); // GL_UNIFORM_BUFFER
    glBufferData(0x8a11,sizeof(palette),palette,0x88e4);
    u32 block=glGetUniformBlockIndex(instance_program,"Palette");
    if (block==0xffffffff) return 20;
    glUniformBlockBinding(instance_program,block,3);
    glBindBufferBase(0x8a11,3,buffers[3]);

    // Pass 1: gradient over the default framebuffer.
    glDisable(0xbd0);
    glClearColor(0,0,0,0);
    glClear(0x4000);
    glUseProgram(gradient_program);
    int tint=glGetUniformLocation(gradient_program,"tint");
    glUniform4f(tint,0,0,128.0f/255.0f,1);
    float tint_back[4]={0};
    glGetUniformfv(gradient_program,tint,tint_back);
    if (tint<0 || tint_back[2]!=128.0f/255.0f || tint_back[3]!=1) return 21;
    glBindVertexArray(vao[0]);
    glDrawArrays(5,0,4); // GL_TRIANGLE_STRIP
    // Pass 2: four instanced squares.
    glUseProgram(instance_program);
    glBindVertexArray(vao[1]);
    glDrawArraysInstanced(5,0,4,4);
    // Pass 3: gradient into a 16x16 texture, blitted into the default framebuffer.
    u32 texture=0,fbo=0;
    glGenTextures(1,&texture);
    glBindTexture(0xde1,texture);
    glTexImage2D(0xde1,0,0x8058,16,16,0,RGBA,UBYTE,0); // GL_RGBA8
    glTexParameteri(0xde1,0x2801,0x2600);
    glGenFramebuffers(1,&fbo);
    glBindFramebuffer(0x8d40,fbo);
    glFramebufferTexture2D(0x8d40,0x8ce0,0xde1,texture,0);
    if (glCheckFramebufferStatus(0x8d40)!=0x8cd5) return 22;
    glGetIntegerv(0x8ca6,&binding);
    if (binding!=(int)fbo) return 23;
    glViewport(0,0,16,16);
    glUseProgram(gradient_program);
    glUniform4f(tint,0,0,64.0f/255.0f,1);
    glBindVertexArray(vao[0]);
    glDrawArrays(5,0,4);
    glBindFramebuffer(0x8ca8,fbo); // READ
    glBindFramebuffer(0x8ca9,0);   // DRAW: default
    glBlitFramebuffer(0,0,16,16,64,32,80,48,0x4000,0x2600);
    glBindFramebuffer(0x8d40,0);
    glViewport(0,0,WIDTH,HEIGHT);
    glGetIntegerv(0x8ca6,&binding);
    if (binding || glGetError()) return 24;
    void* fence=glFenceSync(0x9117,0); // GL_SYNC_GPU_COMMANDS_COMPLETE
    u32 wait=glClientWaitSync(fence,1,1000000000ull);
    if (!fence || !glIsSync(fence) || (wait!=0x911a && wait!=0x911c)) return 25;
    glDeleteSync(fence);
    if (glIsSync(fence) || glGetError()) return 26;
    if (!check_frame()) return 27;
    // A removed fixed-function command is an invalid operation in core.
    void (*begin)(u32)=(void(*)(u32))GetProcAddress(GetModuleHandleW(W("opengl32.dll")),"glBegin");
    if (!begin) return 28;
    begin(4);
    if (glGetError()!=0x502) return 29;
    glGetIntegerv(0xba2,(int*)1);
    if (glGetError()!=0x502) return 30;
    // SwapBuffers presents the default framebuffer, top row first.
    if (!SwapBuffers(dc)) return 31;
    for (u32 y=0;y<HEIGHT;++y) for (u32 x=0;x<WIDTH;++x)
        if (GetPixel(dc,x,HEIGHT-1-y)!=(pixels[y*WIDTH+x]&0xffffff)) return 32;
    glDeleteBuffers(4,buffers);
    if (!wglMakeCurrent(dc,0) || !wglDeleteContext(ctx) || !ReleaseDC(window,dc) || !DestroyWindow(window)) return 33;
    return PRINT("core profile shaders, instancing, mapping, FBO blit and swap verified 6144 pixels\n") ? 0 : 34;
}
