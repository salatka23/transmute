#include "win64/graphics/gl.hpp"

#include "win64/abi/call.hpp"
#include "win64/gui/gui.hpp"
#include "win64/runtime/vm.hpp"

// The host probe tests the installed CGL compatibility profile directly.
// No OpenGL client symbols, host pointers or Darwin contexts reach a guest.
#define GL_SILENCE_DEPRECATION
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
using Word = std::uint32_t;
using Byte = std::uint8_t;
constexpr Name gdi_names[] = {"ChoosePixelFormat", "DescribePixelFormat", "GetPixelFormat", "SetPixelFormat", "SwapBuffers"};
constexpr Name wgl[] = {
    "wglCreateContext", "wglMakeCurrent", "wglDeleteContext", "wglShareLists", "wglGetCurrentContext",
    "wglGetCurrentDC", "wglGetProcAddress"
};
constexpr Name extensions[] = {"wglGetExtensionsStringARB", "wglGetExtensionsStringEXT"};
constexpr Name extension_string = "WGL_ARB_extensions_string WGL_EXT_extensions_string";
constexpr Name core[] = {
    "glBegin", "glEnd", "glClearColor", "glClearDepth", "glClearStencil", "glClear", "glViewport",
    "glGetString", "glGetError", "glGetIntegerv", "glGetDoublev", "glGetFloatv", "glGetBooleanv",
    "glReadPixels", "glPixelStorei", "glPixelStoref", "glFlush", "glFinish", "glGenLists", "glNewList", "glEndList",
    "glGenTextures", "glDeleteTextures", "glBindTexture", "glIsTexture",
    "glTexImage2D", "glTexSubImage2D", "glGetTexImage",
    "glTexParameteri", "glTexParameterf", "glTexParameteriv", "glTexParameterfv",
    "glGetTexParameteriv", "glGetTexParameterfv", "glGetTexLevelParameteriv", "glGetTexLevelParameterfv",
    "glTexEnvi", "glTexEnvf", "glTexEnviv", "glTexEnvfv", "glGetTexEnviv", "glGetTexEnvfv",
    "glIsList", "glCallList", "glCallLists", "glDeleteLists", "glListBase",
    "glEnableClientState", "glDisableClientState", "glGetPointerv", "glPushClientAttrib", "glPopClientAttrib",
    "glVertexPointer", "glNormalPointer", "glColorPointer", "glTexCoordPointer", "glIndexPointer", "glEdgeFlagPointer",
    "glInterleavedArrays", "glDrawArrays", "glDrawElements", "glArrayElement",
    "glEnable", "glDisable", "glIsEnabled", "glDepthFunc", "glDepthMask", "glColorMask", "glShadeModel",
    "glScissor", "glCullFace", "glFrontFace", "glPolygonMode", "glBlendFunc", "glLineWidth", "glPointSize",
    "glLightf", "glLighti", "glLightfv", "glLightiv", "glGetLightfv", "glGetLightiv",
    "glLightModelf", "glLightModeli", "glLightModelfv", "glLightModeliv",
    "glMaterialf", "glMateriali", "glMaterialfv", "glMaterialiv", "glGetMaterialfv", "glGetMaterialiv",
    "glColorMaterial", "glFogf", "glFogi", "glFogfv", "glFogiv", "glHint",
    "glClipPlane", "glGetClipPlane", "glDepthRange", "glPolygonOffset", "glAlphaFunc",
    "glStencilFunc", "glStencilMask", "glStencilOp",
    "glMatrixMode", "glLoadIdentity", "glLoadMatrixf", "glMultMatrixf", "glPushMatrix", "glPopMatrix",
    "glTranslatef", "glRotatef", "glScalef", "glOrtho", "glFrustum",
    "glLoadMatrixd", "glMultMatrixd", "glTranslated", "glRotated", "glScaled"
};
template<std::size_t N>
bool contains(const Name (&set)[N], Name name) { return std::ranges::find(set,name) != std::end(set); }

constexpr Word invalid_handle = 6, invalid_parameter = 87, busy = 170, invalid_format = 2000;
Va fail(Call& c, Word error) { c.error(error); return 0; }

struct PixelFormat {
    std::uint16_t size, version;
    Word flags;
    Byte type, bits, red, r_shift, green, g_shift, blue, b_shift, alpha, a_shift;
    Byte accum, r_accum, g_accum, b_accum, a_accum, depth, stencil, aux, layer, reserved;
    Word layer_mask, visible, damage;
};
static_assert(sizeof(PixelFormat) == 40);
constexpr PixelFormat format{
    40, 1, 0x25, // PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER
    0,32,8,0,8,8,8,16,8,24, 0,0,0,0,0,24,8,0,0,0, 0,0,0
};

void check(CGLError error) {
    if (error != kCGLNoError)
        throw std::runtime_error(std::string("CGL compatibility renderer unavailable: ") + CGLErrorString(error));
}

// No OpenGL calls execute against whatever host context the caller used.
// Per-guest-thread bindings persist independently of this native scope.
struct Bound {
    CGLContextObj old{CGLGetCurrentContext()};
    explicit Bound(CGLContextObj next) { check(CGLSetCurrentContext(next)); }
    ~Bound() { CGLSetCurrentContext(old); }
};

struct Frame {
    unsigned width{}, height{};
    GLuint framebuffer{}, color{}, depth{};
    Va pixels() const { return Va(width) * height; }

    void release() {
        if (color) glDeleteRenderbuffersEXT(1,&color);
        if (depth) glDeleteRenderbuffersEXT(1,&depth);
        if (framebuffer) glDeleteFramebuffersEXT(1,&framebuffer);
        *this = {};
    }

    void resize(unsigned w, unsigned h) {
        if (width==w && height==h) return;
        Frame next{w,h};
        glGenFramebuffersEXT(1,&next.framebuffer);
        glBindFramebufferEXT(GL_FRAMEBUFFER_EXT,next.framebuffer);
        glGenRenderbuffersEXT(1,&next.color);
        glBindRenderbufferEXT(GL_RENDERBUFFER_EXT,next.color);
        glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT,GL_RGBA8,w,h);
        glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT,GL_COLOR_ATTACHMENT0_EXT,GL_RENDERBUFFER_EXT,next.color);
        glGenRenderbuffersEXT(1,&next.depth);
        glBindRenderbufferEXT(GL_RENDERBUFFER_EXT,next.depth);
        glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT,GL_DEPTH24_STENCIL8_EXT,w,h);
        glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT,GL_DEPTH_ATTACHMENT_EXT,GL_RENDERBUFFER_EXT,next.depth);
        glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT,GL_STENCIL_ATTACHMENT_EXT,GL_RENDERBUFFER_EXT,next.depth);
        if (glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) != GL_FRAMEBUFFER_COMPLETE_EXT) {
            next.release();
            glBindFramebufferEXT(GL_FRAMEBUFFER_EXT,framebuffer);
            throw std::runtime_error("CGL could not allocate RGBA8 and D24S8 framebuffer");
        }
        // Never expose previously allocated driver memory to a guest. On
        // resize, clear all attachments regardless of the guest's masks.
        glPushAttrib(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT | GL_SCISSOR_BIT);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
        glDepthMask(GL_TRUE);
        glStencilMask(~GLuint{});
        glClearColor(0,0,0,0);
        glClearDepth(1);
        glClearStencil(0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        glPopAttrib();
        if (!framebuffer) {
            glViewport(0,0,w,h);
            glScissor(0,0,w,h);
            // CGL always sees tightly packed staging buffers, including on
            // SwapBuffers. Guest storage modes never change these strides.
            glPixelStorei(GL_PACK_ALIGNMENT,1);
            glPixelStorei(GL_UNPACK_ALIGNMENT,1);
        }
        release();
        *this = next;
    }
};

// These are guest descriptors. CGL never owns the pointers or client enables.
// Keep vertex last, so every other attribute is set before emitting a vertex.
enum ArraySlot { Edge, TexCoord, Color, Index, Normal, Vertex, NumArrays };
struct Attribute;
struct ClientArray {
    const Attribute* format{};
    Va address{};
    GLsizei stride{};
    bool enabled{};
};
using Arrays = std::array<ClientArray,NumArrays>;
Arrays default_arrays();

struct PixelStore {
    GLint swap{}, lsb{}, length{}, rows{}, pixels{}, alignment{4};
};
struct PixelState {
    PixelStore pack, unpack;
};

struct SavedClientState {
    GLbitfield mask{};
    Arrays arrays{};
    PixelState pixels;
};

// A guest name is reserved before first bind. Its private CGL name is
// allocated only on first use. Losing the guest name need not destroy a
// texture still bound in another context, so charge storage to the object.
struct TextureBudget {
    static constexpr std::size_t max_names=65536, max_bytes=256u<<20;
    std::size_t names{}, bytes{};
};
struct Texture {
    TextureBudget& budget;
    GLuint name{}, native{};
    std::array<std::size_t,13> levels{}; // 4096 down to 1

    Texture(TextureBudget& budget, GLuint name) : budget(budget), name(name) {}
    ~Texture() { for (auto bytes:levels) budget.bytes-=bytes; }
};
struct TextureGroup {
    TextureBudget& budget;
    std::map<GLuint,std::shared_ptr<Texture>> names;
    GLuint next{1};

    explicit TextureGroup(TextureBudget& budget) : budget(budget) {}
    ~TextureGroup() { budget.names-=names.size(); }
};

struct Context {
    CGLContextObj native{};
    Frame frame;
    Va owner{}, dc{}, window{};
    GLenum error{};
    PixelState pixels;
    std::shared_ptr<TextureGroup> textures;
    Texture default_texture;
    std::shared_ptr<Texture> binding;
    GLint max_texture_size{}, max_lights{}, max_clip_planes{};
    Arrays arrays = default_arrays();
    std::array<SavedClientState,16> client_stack{};
    unsigned client_depth{};
    bool begun{}, compiling{}, used{};

    explicit Context(TextureBudget& budget, Context* share = nullptr)
        : textures(share ? share->textures : std::make_shared<TextureGroup>(budget)),
          default_texture(budget,0) {
        using A = CGLPixelFormatAttribute;
        const A attr[]{kCGLPFAOpenGLProfile, A(kCGLOGLPVersion_Legacy), kCGLPFAAccelerated,
                       kCGLPFAColorSize, A(24), kCGLPFAAlphaSize, A(8), A(0)};
        CGLPixelFormatObj fmt{};
        GLint count{};
        check(CGLChoosePixelFormat(attr,&fmt,&count));
        if (!fmt || !count) {
            if (fmt) CGLReleasePixelFormat(fmt);
            throw std::runtime_error("accelerated CGL compatibility profile unavailable");
        }
        auto status = CGLCreateContext(fmt,share ? share->native : nullptr,&native);
        CGLReleasePixelFormat(fmt);
        check(status);
    }
    ~Context() {
        if (!native) return;
        auto old = CGLGetCurrentContext();
        if (CGLSetCurrentContext(native)==kCGLNoError) {
            if (begun) glEnd();
            if (compiling) glEndList();
            frame.release();
            CGLSetCurrentContext(old == native ? nullptr : old);
        }
        CGLReleaseContext(native);
    }
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;
    Va reject(GLenum value) {
        if (!error) error = value;
        return 0;
    }
};

#include "gl_arrays.inc"
#include "gl_texture.inc"
#include "gl_lighting.inc"

template<class T, class Query>
Va get_parameter(Context& ctx, Call& c, Query query) {
    const auto key=GLenum(c.arg(0));
    const auto addr=c.arg(1);
    if (!addr) return ctx.reject(GL_INVALID_OPERATION);
    std::array<T,16> values{};
    unsigned count=1;
    // Query only enumerants with known output cardinality. A guest cannot
    // request a pointer or a host-sized variable-length array.
    auto value=client_parameter(ctx,key);
    if (!value) {
        if (auto* field=pixel_store_field(ctx.pixels,key)) value=*field;
        else if (key==GL_TEXTURE_BINDING_2D) value=ctx.binding ? GLint(ctx.binding->name) : 0;
        else if (key==GL_MAX_TEXTURE_SIZE) value=ctx.max_texture_size;
    }
    if (value) {
        if constexpr (std::is_same_v<T,GLboolean>) values[0]=*value!=0;
        else values[0]=T(*value);
    } else switch (key) {
    case GL_DOUBLEBUFFER: values[0]=1; break;
    case GL_DRAW_BUFFER: case GL_READ_BUFFER: values[0]=T(GL_BACK); break;
    case GL_MODELVIEW_MATRIX: case GL_PROJECTION_MATRIX: case GL_TEXTURE_MATRIX:
        count=16; query(key,values.data()); break;
    case GL_VIEWPORT: case GL_SCISSOR_BOX: case GL_CURRENT_COLOR: case GL_CURRENT_TEXTURE_COORDS:
    case GL_COLOR_WRITEMASK: case GL_COLOR_CLEAR_VALUE: case GL_LIGHT_MODEL_AMBIENT: case GL_FOG_COLOR:
        count=4; query(key,values.data()); break;
    case GL_CURRENT_NORMAL: count=3; query(key,values.data()); break;
    case GL_MAX_VIEWPORT_DIMS: case GL_DEPTH_RANGE: case GL_ALIASED_LINE_WIDTH_RANGE: case GL_POLYGON_MODE:
        count=2; query(key,values.data()); break;
    case GL_CURRENT_INDEX: case GL_EDGE_FLAG:
    case GL_RED_BITS: case GL_GREEN_BITS: case GL_BLUE_BITS: case GL_ALPHA_BITS:
    case GL_DEPTH_BITS: case GL_STENCIL_BITS: case GL_TEXTURE_2D: case GL_MAX_TEXTURE_UNITS:
    case GL_MAX_TEXTURE_IMAGE_UNITS: case GL_MAX_LIGHTS: case GL_MAX_CLIP_PLANES: case GL_MATRIX_MODE:
    case GL_MODELVIEW_STACK_DEPTH: case GL_PROJECTION_STACK_DEPTH: case GL_TEXTURE_STACK_DEPTH:
    case GL_MAX_MODELVIEW_STACK_DEPTH: case GL_MAX_PROJECTION_STACK_DEPTH: case GL_MAX_TEXTURE_STACK_DEPTH:
    case GL_LIGHTING: case GL_LIGHT_MODEL_LOCAL_VIEWER: case GL_LIGHT_MODEL_TWO_SIDE: case GL_NORMALIZE:
    case GL_COLOR_MATERIAL: case GL_COLOR_MATERIAL_FACE: case GL_COLOR_MATERIAL_PARAMETER: case GL_SHADE_MODEL:
    case GL_FOG: case GL_FOG_MODE: case GL_FOG_DENSITY: case GL_FOG_START: case GL_FOG_END: case GL_FOG_INDEX:
    case GL_ALPHA_TEST: case GL_ALPHA_TEST_FUNC: case GL_ALPHA_TEST_REF:
    case GL_STENCIL_TEST: case GL_STENCIL_CLEAR_VALUE: case GL_STENCIL_FUNC: case GL_STENCIL_VALUE_MASK:
    case GL_STENCIL_FAIL: case GL_STENCIL_PASS_DEPTH_FAIL: case GL_STENCIL_PASS_DEPTH_PASS:
    case GL_STENCIL_REF: case GL_STENCIL_WRITEMASK:
    case GL_POLYGON_OFFSET_FACTOR: case GL_POLYGON_OFFSET_UNITS: case GL_POLYGON_OFFSET_FILL:
    case GL_POLYGON_OFFSET_POINT: case GL_POLYGON_OFFSET_LINE: case GL_FRONT_FACE: case GL_CULL_FACE_MODE:
    case GL_BLEND_SRC: case GL_BLEND_DST:
    case GL_STEREO: case GL_AUX_BUFFERS: case GL_SAMPLES: case GL_SAMPLE_BUFFERS:
    case GL_SCISSOR_TEST: case GL_DEPTH_TEST: case GL_BLEND: case GL_DITHER: case GL_CULL_FACE:
    case GL_LINE_WIDTH: case GL_POINT_SIZE: case GL_LIST_BASE: case GL_LIST_INDEX: case GL_LIST_MODE:
    case GL_MAX_LIST_NESTING: case GL_DEPTH_WRITEMASK: case GL_DEPTH_FUNC: case GL_DEPTH_CLEAR_VALUE:
        query(key,values.data()); break;
    default:
        if (!light_index(ctx,key) && !clip_index(ctx,key) && !hint_target(key))
            return ctx.reject(GL_INVALID_ENUM);
        query(key,values.data()); break;
    }
    if constexpr (std::is_same_v<T,GLboolean>) values[0] = values[0] != 0;
    c.memory.write(addr,values.data(),count*sizeof(T));
    return 0;
}

Va call_lists(Context& ctx, Call& c) {
    const int count=int(c.arg(0));
    const auto type=GLenum(c.arg(1));
    if (count < 0 || count > 65536) return ctx.reject(GL_INVALID_VALUE);
    if (!count) return 0;
    unsigned width{};
    switch (type) {
    case GL_BYTE: case GL_UNSIGNED_BYTE: width=1; break;
    case GL_SHORT: case GL_UNSIGNED_SHORT: case GL_2_BYTES: width=2; break;
    case GL_3_BYTES: width=3; break;
    case GL_FLOAT: case GL_INT: case GL_UNSIGNED_INT: case GL_4_BYTES: width=4; break;
    default: return ctx.reject(GL_INVALID_ENUM);
    }
    const auto size = width * unsigned(count);
    std::vector<Word> ids((size+3)/4);
    c.memory.read(c.arg(2),ids.data(),size);
    glCallLists(count,type,ids.data());
    return 0;
}

} // namespace

struct Gl::Impl {
    Gui& gui;
    VirtualMemory& vm;
    std::mutex mutex;
    TextureBudget texture_budget;
    std::map<Va,std::unique_ptr<Context>> contexts;
    std::map<Va,Va> bindings;
    std::set<Va> formatted;
    std::map<Name,Va> procedures;
    std::map<std::string,Va> strings;
    Va next = 0x780000;

    Impl(Gui& gui, VirtualMemory& vm) : gui(gui), vm(vm) {}
    ~Impl() {
        for (const auto& [text, address] : strings) vm.release(address);
    }

    Va guest_string(Call& c, Name text) {
        auto [it, inserted] = strings.try_emplace(std::string(text),0);
        if (!inserted && it->second) return it->second;
        auto address = vm.allocate(text.size()+1);
        if (!address) return fail(c,8);
        c.memory.write(address,it->first.c_str(),text.size()+1);
        return it->second=address;
    }

    Va pixel_format(Name name, Call& c) {
        const auto window = gui.window_for_dc(c.arg(0));
        if (!window) return fail(c,invalid_handle);
        if (name=="GetPixelFormat") return formatted.contains(window);
        if (name=="ChoosePixelFormat") {
            if (!c.arg(1)) return fail(c,invalid_parameter);
            const auto request = c.memory.read<PixelFormat>(c.arg(1));
            if (request.size!=sizeof(PixelFormat) || request.version!=1) return fail(c,invalid_parameter);
            if (request.type || request.layer || (request.flags & 0x0au)) return fail(c,invalid_format);
            return 1;
        }
        if (name=="DescribePixelFormat") {
            if (c.arg(3)) {
                if (Word(c.arg(1))!=1) return fail(c,invalid_format);
                if (Word(c.arg(2))<sizeof(PixelFormat)) return fail(c,invalid_parameter);
                c.memory.write(c.arg(3),format);
            }
            return 1;
        }
        if (Word(c.arg(1))!=1 || !formatted.insert(window).second) return fail(c,invalid_format);
        return 1;
    }

    Context* get(Va id) {
        const auto it=contexts.find(id);
        return it==contexts.end() ? nullptr : it->second.get();
    }

    Va bound(Va thread) {
        const auto it=bindings.find(thread);
        return it==bindings.end() ? 0 : it->second;
    }

    void unbind(Va thread) {
        auto* ctx=get(bound(thread));
        if (!ctx) return;
        Bound scope(ctx->native);
        if (!ctx->begun) glFlush();
        ctx->owner=ctx->dc=ctx->window=0;
        bindings.erase(thread);
    }

    bool resize(Context& ctx, Va window) {
        unsigned w{},h{};
        if (!gui.present_window(window,w,h,false,{})) return false;
        // Bound total color + packed depth/stencil storage to 512 MiB.
        Va pixels=Va(w)*h;
        for (const auto& [id,other]:contexts) if (&ctx!=other.get()) pixels+=other->frame.pixels();
        if (pixels > (64u<<20)) return false;
        ctx.frame.resize(w,h);
        return true;
    }

    Va make_current(Call& c, Va thread) {
        // A failed wglMakeCurrent also removes the old thread binding.
        unbind(thread);
        const auto id=c.arg(1);
        if (!id) return 1;
        auto* ctx=get(id);
        if (!ctx) return fail(c,invalid_handle);
        if (ctx->owner) return fail(c,busy);
        const auto dc=c.arg(0), window=gui.window_for_dc(dc);
        if (!window) return fail(c,invalid_handle);
        if (!formatted.contains(window)) return fail(c,invalid_format);
        Bound scope(ctx->native);
        if (ctx->begun || ctx->compiling) return fail(c,busy);
        if (!resize(*ctx,window)) return fail(c,8);
        if (!ctx->used) {
            glGetIntegerv(GL_MAX_TEXTURE_SIZE,&ctx->max_texture_size);
            ctx->max_texture_size=std::min(ctx->max_texture_size,4096);
            glGetIntegerv(GL_MAX_LIGHTS,&ctx->max_lights);
            glGetIntegerv(GL_MAX_CLIP_PLANES,&ctx->max_clip_planes);
        }
        bindings[thread]=id;
        ctx->dc=dc;
        ctx->window=window;
        ctx->owner=thread;
        ctx->used=true;
        return 1;
    }

    Va swap(Call& c, Context* ctx) {
        if (!ctx || c.arg(0)!=ctx->dc || !ctx->window || gui.window_for_dc(ctx->dc)!=ctx->window)
            return fail(c,invalid_handle);
        if (ctx->begun) return fail(c,busy);
        Bound scope(ctx->native);
        auto width=ctx->frame.width,height=ctx->frame.height;
        std::vector<std::byte> data(ctx->frame.pixels()*4);
        glReadPixels(0,0,width,height,GL_RGBA,GL_UNSIGNED_BYTE,data.data());
        const auto stride = std::size_t(width)*4;
        for (unsigned y=0;y<height/2;++y) {
            auto* row=data.data()+y*stride;
            std::swap_ranges(row,row+stride,data.data()+(height-1-y)*stride);
        }
        return gui.present_window(ctx->window,width,height,false,data);
    }

    Va context_api(Name name, Call& c, Va thread) {
        const auto id=bound(thread);
        auto* ctx=get(id);
        if (name=="wglGetCurrentContext") return id;
        if (name=="wglGetCurrentDC") return ctx ? ctx->dc : 0;
        if (name=="wglMakeCurrent") return make_current(c,thread);
        if (name=="SwapBuffers") return swap(c,ctx);
        if (name=="wglCreateContext") {
            const auto window=gui.window_for_dc(c.arg(0));
            if (!window) return fail(c,invalid_handle);
            if (!formatted.contains(window)) return fail(c,invalid_format);
            if (contexts.size()>=64) return fail(c,8);
            contexts.emplace(next,std::make_unique<Context>(texture_budget));
            return next++;
        }
        if (name=="wglDeleteContext") {
            auto* discard=get(c.arg(0));
            if (!discard) return fail(c,invalid_handle);
            if (discard->owner && discard->owner!=thread) return fail(c,busy);
            if (discard==ctx) unbind(thread);
            contexts.erase(c.arg(0));
            return 1;
        }
        if (name=="wglShareLists") {
            auto* from=get(c.arg(0));
            auto* to=get(c.arg(1));
            if (!from || !to || from==to) return fail(c,invalid_handle);
            // CGL share groups are chosen during creation. Recreate only a
            // pristine destination so this cannot discard live GL state.
            if (to->used || to->owner) return fail(c,busy);
            contexts.at(c.arg(1))=std::make_unique<Context>(texture_budget,from);
            return 1;
        }
        if (!ctx) return 0;
        if (name=="wglGetProcAddress") {
            if (!c.arg(0)) return 0;
            const auto proc=c.narrow(c.arg(0),256);
            auto it=procedures.find(proc);
            return it==procedures.end() ? 0 : it->second;
        }
        if (name=="wglGetExtensionsStringARB" && !gui.window_for_dc(c.arg(0))) return fail(c,invalid_handle);
        return guest_string(c,extension_string);
    }

    Va gl_api(Name name, Call& c, Context& ctx) {
        Bound scope(ctx.native);
        auto e = [&](unsigned i) { return GLenum(c.arg(i)); };
        auto f = [&](unsigned i) { return c.fp<float>(i); };
        auto d = [&](unsigned i) { return c.fp<double>(i); };
        auto b = [&](unsigned i) { return GLboolean(c.arg(i)); };
        if (name=="glBegin") {
            if (ctx.begun) return ctx.reject(GL_INVALID_OPERATION);
            if (e(0)>GL_POLYGON) return ctx.reject(GL_INVALID_ENUM);
            glBegin(e(0));
            ctx.begun=true;
            return 0;
        }
        if (name=="glEnd") {
            if (!ctx.begun) return ctx.reject(GL_INVALID_OPERATION);
            glEnd();
            ctx.begun=false;
            return 0;
        }
        if (name=="glArrayElement") return array_element(ctx,c);
        if (const auto* attribute=immediate(name)) {
            if (attribute->slot==Vertex && !ctx.begun && !ctx.compiling) return ctx.reject(GL_INVALID_OPERATION);
            attribute->call(c,name==attribute->vector);
            return 0;
        }
        if (name=="glCallList") { glCallList(e(0)); return 0; }
        if (name=="glCallLists") return call_lists(ctx,c);
        if (name.starts_with("glMaterial")) return lighting_parameter(ctx,c,name,Lighting::Material);
        if (ctx.begun) return ctx.reject(GL_INVALID_OPERATION);
        if (name.starts_with("glGetMaterial")) return lighting_parameter(ctx,c,name,Lighting::Material);
        if (name.starts_with("glLightModel")) return lighting_parameter(ctx,c,name,Lighting::Model);
        if (name.starts_with("glLight") || name.starts_with("glGetLight"))
            return lighting_parameter(ctx,c,name,Lighting::Light);
        if (name.starts_with("glFog")) return lighting_parameter(ctx,c,name,Lighting::Fog);
        if (name=="glClipPlane" || name=="glGetClipPlane") return clip_plane(ctx,c,name=="glGetClipPlane");
        if (name=="glDrawArrays" || name=="glDrawElements") return draw_arrays(ctx,c,name=="glDrawElements");
        if (name.ends_with("Pointer")) return array_pointer(ctx,c,name);
        if (name=="glInterleavedArrays") return interleaved(ctx,c);
        if (name=="glGetPointerv") return get_pointer(ctx,c);
        if (name=="glPushClientAttrib" || name=="glPopClientAttrib")
            return client_stack(ctx,c,name=="glPushClientAttrib");
        if (name=="glEnableClientState" || name=="glDisableClientState") {
            auto* array=client_array(ctx,e(0));
            if (!array) return ctx.reject(GL_INVALID_ENUM);
            array->enabled=name=="glEnableClientState";
            return 0;
        }
        if (name=="glGenLists") {
            if (e(0)>4096) return ctx.reject(GL_INVALID_VALUE);
            return glGenLists(GLsizei(e(0)));
        }
        if (name=="glIsList") return glIsList(e(0));
        if (name=="glListBase") { glListBase(e(0)); return 0; }
        if (name=="glNewList") {
            if (ctx.compiling) return ctx.reject(GL_INVALID_OPERATION);
            if (!e(0)) return ctx.reject(GL_INVALID_VALUE);
            if (e(1)!=GL_COMPILE && e(1)!=GL_COMPILE_AND_EXECUTE) return ctx.reject(GL_INVALID_ENUM);
            glNewList(e(0),e(1));
            ctx.compiling=true;
            return 0;
        }
        if (name=="glEndList") {
            if (!ctx.compiling) return ctx.reject(GL_INVALID_OPERATION);
            glEndList();
            ctx.compiling=false;
            return 0;
        }
        if (name=="glDeleteLists") {
            if (e(1)>65536) return ctx.reject(GL_INVALID_VALUE);
            glDeleteLists(e(0),GLsizei(e(1)));
            return 0;
        }
        if (name=="glGetError") return ctx.error ? std::exchange(ctx.error,0u) : glGetError();
        if (name=="glGetString") {
            if (e(0)==GL_EXTENSIONS) return guest_string(c,"");
            if (e(0)!=GL_VERSION && e(0)!=GL_VENDOR && e(0)!=GL_RENDERER) return ctx.reject(GL_INVALID_ENUM);
            const auto* text=reinterpret_cast<const char*>(glGetString(e(0)));
            return text ? guest_string(c,text) : 0;
        }
        if (name=="glGetIntegerv") return get_parameter<GLint>(ctx,c,glGetIntegerv);
        if (name=="glGetFloatv") return get_parameter<GLfloat>(ctx,c,glGetFloatv);
        if (name=="glGetDoublev") return get_parameter<GLdouble>(ctx,c,glGetDoublev);
        if (name=="glGetBooleanv") return get_parameter<GLboolean>(ctx,c,glGetBooleanv);
        if (name=="glReadPixels") return read_pixels(ctx,c);
        if (name=="glPixelStorei" || name=="glPixelStoref") return pixel_store(ctx,c,name=="glPixelStoref");
        if (name=="glGenTextures" || name=="glDeleteTextures") return texture_names(ctx,c,name=="glGenTextures");
        if (name=="glIsTexture") {
            const auto& names=ctx.textures->names;
            auto it=names.find(e(0));
            return it!=names.end() && it->second;
        }
        if (name=="glBindTexture") return bind_texture(ctx,e(0),e(1));
        if (name=="glTexImage2D" || name=="glTexSubImage2D" || name=="glGetTexImage")
            return texture_image(ctx,c,name);
        if (name.starts_with("glTex") || name.starts_with("glGetTex"))
            return texture_parameter(ctx,c,name);
        if (name=="glIsEnabled" || name=="glEnable" || name=="glDisable") {
            if (auto* array=client_array(ctx,e(0)))
                return name=="glIsEnabled" ? Va(array->enabled) : ctx.reject(GL_INVALID_ENUM);
            if (name=="glIsEnabled") return glIsEnabled(e(0));
            if (name=="glEnable") glEnable(e(0));
            else glDisable(e(0));
            return 0;
        }
        if (name=="glViewport") {
            if (!ctx.compiling && (gui.window_for_dc(ctx.dc)!=ctx.window || !resize(ctx,ctx.window)))
                return ctx.reject(GL_INVALID_OPERATION);
            glViewport(GLint(e(0)),GLint(e(1)),GLsizei(e(2)),GLsizei(e(3)));
        } else if (name=="glClearColor") glClearColor(f(0),f(1),f(2),f(3));
        else if (name=="glClearDepth") glClearDepth(d(0));
        else if (name=="glClearStencil") glClearStencil(GLint(e(0)));
        else if (name=="glClear") glClear(e(0));
        else if (name=="glDepthRange") glDepthRange(d(0),d(1));
        else if (name=="glDepthFunc" || name=="glAlphaFunc" || name=="glStencilFunc") {
            if (e(0)<GL_NEVER || e(0)>GL_ALWAYS) return ctx.reject(GL_INVALID_ENUM);
            if (name=="glDepthFunc") glDepthFunc(e(0));
            else if (name=="glAlphaFunc") glAlphaFunc(e(0),f(1));
            else glStencilFunc(e(0),GLint(e(1)),e(2));
        } else if (name=="glStencilOp") {
            if (!stencil_operation(e(0)) || !stencil_operation(e(1)) || !stencil_operation(e(2)))
                return ctx.reject(GL_INVALID_ENUM);
            glStencilOp(e(0),e(1),e(2));
        } else if (name=="glHint") {
            if (!hint_target(e(0)) || (e(1)!=GL_DONT_CARE && e(1)!=GL_FASTEST && e(1)!=GL_NICEST))
                return ctx.reject(GL_INVALID_ENUM);
            glHint(e(0),e(1));
        } else if (name=="glColorMaterial") {
            if ((e(0)!=GL_FRONT && e(0)!=GL_BACK && e(0)!=GL_FRONT_AND_BACK) ||
                lighting_components(Lighting::Material,e(1),false)!=4) return ctx.reject(GL_INVALID_ENUM);
            glColorMaterial(e(0),e(1));
        } else if (name=="glStencilMask") glStencilMask(e(0));
        else if (name=="glDepthMask") glDepthMask(b(0));
        else if (name=="glColorMask") glColorMask(b(0),b(1),b(2),b(3));
        else if (name=="glShadeModel") glShadeModel(e(0));
        else if (name=="glScissor") glScissor(GLint(e(0)),GLint(e(1)),GLsizei(e(2)),GLsizei(e(3)));
        else if (name=="glCullFace") glCullFace(e(0));
        else if (name=="glFrontFace") glFrontFace(e(0));
        else if (name=="glPolygonMode") glPolygonMode(e(0),e(1));
        else if (name=="glPolygonOffset") glPolygonOffset(f(0),f(1));
        else if (name=="glBlendFunc") glBlendFunc(e(0),e(1));
        else if (name=="glLineWidth") glLineWidth(f(0));
        else if (name=="glPointSize") glPointSize(f(0));
        else if (name=="glMatrixMode") glMatrixMode(e(0));
        else if (name=="glLoadIdentity") glLoadIdentity();
        else if (name=="glLoadMatrixf") glLoadMatrixf(c.memory.read<std::array<float,16>>(c.arg(0)).data());
        else if (name=="glMultMatrixf") glMultMatrixf(c.memory.read<std::array<float,16>>(c.arg(0)).data());
        else if (name=="glLoadMatrixd") glLoadMatrixd(c.memory.read<std::array<double,16>>(c.arg(0)).data());
        else if (name=="glMultMatrixd") glMultMatrixd(c.memory.read<std::array<double,16>>(c.arg(0)).data());
        else if (name=="glPushMatrix") glPushMatrix();
        else if (name=="glPopMatrix") glPopMatrix();
        else if (name=="glTranslatef") glTranslatef(f(0),f(1),f(2));
        else if (name=="glRotatef") glRotatef(f(0),f(1),f(2),f(3));
        else if (name=="glScalef") glScalef(f(0),f(1),f(2));
        else if (name=="glTranslated") glTranslated(d(0),d(1),d(2));
        else if (name=="glRotated") glRotated(d(0),d(1),d(2),d(3));
        else if (name=="glScaled") glScaled(d(0),d(1),d(2));
        else if (name=="glOrtho") glOrtho(d(0),d(1),d(2),d(3),d(4),d(5));
        else if (name=="glFrustum") glFrustum(d(0),d(1),d(2),d(3),d(4),d(5));
        else if (name=="glFlush") glFlush();
        else if (name=="glFinish") glFinish();
        else throw std::logic_error("unhandled OpenGL operation");
        return 0;
    }
};

Gl::Gl(Gui& gui,VirtualMemory& vm) : impl_(std::make_unique<Impl>(gui,vm)) {}
Gl::~Gl() = default;

std::string_view Gl::owner(Name name) {
    if (contains(gdi_names,name)) return "gdi32.dll";
    if (contains(wgl,name) || contains(extensions,name) ||
        (name.starts_with("gl") && (contains(core,name) || immediate(name)))) return "opengl32.dll";
    return {};
}

void Gl::bind(std::function<Va(Name)> register_service) {
    for (auto name : extensions) impl_->procedures.emplace(name,register_service(name));
}

std::optional<Va> Gl::dispatch(Name name, Call& c, Va teb) {
    if (owner(name).empty()) return std::nullopt;
    std::lock_guard lock(impl_->mutex);
    try {
        if (name=="SwapBuffers" || name.starts_with("wgl")) return impl_->context_api(name,c,teb);
        if (contains(gdi_names,name)) return impl_->pixel_format(name,c);
        auto* ctx=impl_->get(impl_->bound(teb));
        return ctx ? impl_->gl_api(name,c,*ctx) : 0;
    } catch (const MemoryFault&) {
        if (auto* ctx=impl_->get(impl_->bound(teb)); ctx && name.starts_with("gl"))
            return ctx->reject(GL_INVALID_OPERATION);
        return fail(c,998);
    } catch (const std::bad_alloc&) {
        if (auto* ctx=impl_->get(impl_->bound(teb)); ctx && name.starts_with("gl"))
            return ctx->reject(GL_OUT_OF_MEMORY);
        return fail(c,8);
    }
}

} // namespace transmute::win64
