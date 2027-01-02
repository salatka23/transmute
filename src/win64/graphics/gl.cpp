#include "win64/graphics/gl.hpp"
#include "win64/graphics/gl_core.hpp"
#include "win64/graphics/upload.hpp"

#include "win64/abi/call.hpp"
#include "win64/gui/gui.hpp"
#include "win64/runtime/vm.hpp"

// The host probe tests the installed CGL compatibility profile directly.
// No OpenGL client symbols, host pointers or Darwin contexts reach a guest.
#define GL_SILENCE_DEPRECATION
#include <OpenGL/OpenGL.h>
#include <OpenGL/CGLRenderers.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <unordered_map>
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

#include "win64/graphics/gl_imports.hpp"
#include "win64/graphics/cgl_chooser.hpp"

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
constexpr Name extensions[] = {
    "wglGetExtensionsStringARB", "wglGetExtensionsStringEXT", "wglCreateContextAttribsARB",
    "wglChoosePixelFormatARB", "wglGetPixelFormatAttribivARB", "wglGetPixelFormatAttribfvARB",
    "wglSwapIntervalEXT", "wglGetSwapIntervalEXT"
};
constexpr Name extension_string = "WGL_ARB_extensions_string WGL_EXT_extensions_string "
    "WGL_ARB_create_context WGL_ARB_create_context_profile WGL_ARB_pixel_format WGL_EXT_swap_control";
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
    "glPushAttrib", "glPopAttrib",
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
// A guest context stays current on its host thread between calls when no
// other host context was current, so consecutive calls switch nothing.
struct Bound {
    CGLContextObj old{CGLGetCurrentContext()};
    bool changed{};
    explicit Bound(CGLContextObj next) : changed(old != next) { if (changed) check(CGLSetCurrentContext(next)); }
    ~Bound() { if (changed && old) CGLSetCurrentContext(old); }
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
    int interval{1}; // wglSwapIntervalEXT
    double next_present{};
    unsigned presents{};
    PixelState pixels;
    std::shared_ptr<TextureGroup> textures;
    Texture default_texture;
    std::shared_ptr<Texture> binding;
    GLint max_texture_size{}, max_lights{}, max_clip_planes{};
    Arrays arrays = default_arrays();
    static constexpr unsigned stack_limit=16;
    std::vector<SavedClientState> client_stack;
    bool begun{}, compiling{}, used{};
    // Server attributes are driver state, except for virtual texture names.
    struct Attrib { GLbitfield mask; std::shared_ptr<Texture> binding; };
    std::vector<Attrib> attributes;
    int requested_version;
    bool core32{};
    std::unique_ptr<glcore::State> core;

    explicit Context(TextureBudget& budget, Context* share = nullptr, int version = 10)
        : textures(share ? share->textures : std::make_shared<TextureGroup>(budget)),
          default_texture(budget,0), requested_version(version),
          core(version >= 30 ? std::make_unique<glcore::State>(share ? share->core.get() : nullptr) : nullptr) {
        const auto choice = cgl::create(version, share ? share->native : nullptr, share && share->core32);
        native = choice.context;
        core32 = choice.core32;
    }
    ~Context() {
        if (!native) return;
        auto old = CGLGetCurrentContext();
        if (CGLSetCurrentContext(native)==kCGLNoError) {
            if (begun) glEnd();
            if (compiling) glEndList();
            if (!core) frame.release();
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
    std::atomic<Va>& swaps; // frames presented to guest windows
    Gui& gui;
    VirtualMemory& vm;
    TextureBudget texture_budget;
    std::map<Va,std::unique_ptr<Context>> contexts;
    std::map<Va,Va> bindings;
    std::set<Va> formatted;
    std::map<std::string,Va,std::less<>> procedures;
    std::map<std::string,Va,std::less<>> strings;
    std::function<Va(Name)>& register_service;
    glcore::Host host{vm,[this](Call& c, Name text) { return guest_string(c,text); }};
    Va next = 0x780000;

    explicit Impl(Gl& gl) : swaps(gl.swaps_), gui(gl.gui_), vm(gl.vm_), register_service(gl.register_service_) {}
    ~Impl() {
        while (!contexts.empty()) destroy(contexts.begin()->first);
        for (const auto& [text, address] : strings) vm.release(address);
    }

    void destroy(Va id) {
        auto it = contexts.find(id);
        if (it == contexts.end()) return;
        if (auto& ctx = *it->second; ctx.core && ctx.native) {
            Bound scope(ctx.native);
            glcore::release(*ctx.core,host);
        }
        contexts.erase(it);
    }

    Va procedure(Name name) {
        auto it = procedures.find(name);
        if (it != procedures.end()) return it->second;
        if (!register_service) return 0;
        return procedures.emplace(std::string(name),register_service(name)).first->second;
    }

    Va guest_string(Call& c, Name text) {
        auto it = strings.lower_bound(text);
        if (it == strings.end() || it->first != text) it = strings.emplace_hint(it,std::string(text),0);
        if (it->second) return it->second;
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
        // A window's pixel format is set once. Repeating the same format is
        // accepted (Godot does this); there is no other format to change to.
        if (Word(c.arg(1))!=1) return fail(c,invalid_format);
        formatted.insert(window);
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
        if (ctx->core) {
            unsigned w{}, h{};
            if (!gui.present_window(window,w,h,false,{})) return fail(c,8);
            if (Va(w)*h > (64u<<20)) return fail(c,8);
            if (!ctx->used) glcore::create_default(*ctx->core,w,h);
            else glcore::resize(*ctx->core,w,h);
        } else if (!resize(*ctx,window)) return fail(c,8);
        if (!ctx->used && !ctx->core) {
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
        if (ctx->core) {
            const auto result=swap_core(c,*ctx);
            if (result) ++swaps;
            return result;
        }
        auto width=ctx->frame.width,height=ctx->frame.height;
        std::vector<std::byte> data(ctx->frame.pixels()*4);
        glReadPixels(0,0,width,height,GL_RGBA,GL_UNSIGNED_BYTE,data.data());
        const auto stride = std::size_t(width)*4;
        for (unsigned y=0;y<height/2;++y) {
            auto* row=data.data()+y*stride;
            std::swap_ranges(row,row+stride,data.data()+(height-1-y)*stride);
        }
        const bool shown=gui.present_window(ctx->window,width,height,false,data);
        if (shown) ++swaps;
        return shown;
    }

    // Present the private default framebuffer, then follow the window size.
    Va swap_core(Call& c, Context& ctx) {
        auto& state=*ctx.core;
        auto data=glcore::read_default(state);
        unsigned width=state.width, height=state.height;
        unsigned w{}, h{};
        const bool sized=gui.present_window(ctx.window,w,h,false,{}) && w && h && Va(w)*h <= (64u<<20);
        if (sized && (w!=width || h!=height)) {
            // The window changed size while this frame was drawn. The client
            // area shows the buffer's lower-left corner (the GL origin), so a
            // frame drawn for the new size by a WM_SIZE-driven viewport fits.
            std::vector<std::byte> fitted(std::size_t(w)*h*4);
            const unsigned cols=std::min(w,width), rows=std::min(h,height);
            for (unsigned y=0;y<rows;++y)
                std::copy_n(data.data()+(std::size_t(height-rows+y)*width)*4,std::size_t(cols)*4,
                            fitted.data()+(std::size_t(h-rows+y)*w)*4);
            data=std::move(fitted);
            width=w;
            height=h;
        }
        const auto id=bound_id(ctx);
        const auto frame=++ctx.presents;
        capture(id,frame,width,height,data);
        if (!gui.present_window(ctx.window,width,height,false,data)) return fail(c,invalid_handle);
        if (sized && (w!=state.width || h!=state.height)) glcore::resize(state,w,h);
        pace(ctx);
        return 1;
    }

    Va bound_id(const Context& ctx) const {
        for (const auto& [id,other] : contexts) if (other.get()==&ctx) return id;
        return 0;
    }

    // wglSwapIntervalEXT(n): one presentation per n 60 Hz refresh periods.
    static void pace(Context& ctx) {
        const int interval=ctx.interval;
        if (interval<=0) return;
        using clock=std::chrono::steady_clock;
        const double now=std::chrono::duration<double>(clock::now().time_since_epoch()).count();
        auto& next=ctx.next_present;
        if (next>now) std::this_thread::sleep_for(std::chrono::duration<double>(next-now));
        next=std::max(next,now)+interval/60.0;
    }

    // Diagnostics: TRANSMUTE_CAPTURE_DIR receives frames 1, 2, 4, 8, ... as PPM.
    static void capture(Va id, unsigned frame, unsigned width, unsigned height, const std::vector<std::byte>& rgba) {
        static const char* dir=std::getenv("TRANSMUTE_CAPTURE_DIR");
        if (!dir || !*dir || (frame & (frame-1))) return;
        char path[1024];
        std::snprintf(path,sizeof path,"%s/gl-%llx-%06u.ppm",dir,static_cast<unsigned long long>(id),frame);
        if (auto* f=std::fopen(path,"wb")) {
            std::fprintf(f,"P6\n%u %u\n255\n",width,height);
            for (std::size_t i=0;i<rgba.size();i+=4) std::fwrite(rgba.data()+i,1,3,f);
            std::fclose(f);
        }
    }

    // WGL_ARB_pixel_format: the single format is RGBA8, D24S8, double buffered.
    static std::optional<int> format_attribute(int key) {
        switch (key) {
        case 0x2000: return 1;            // NUMBER_PIXEL_FORMATS
        case 0x2001: return 1;            // DRAW_TO_WINDOW
        case 0x2002: return 0;            // DRAW_TO_BITMAP
        case 0x2003: return 0x2027;       // ACCELERATION: FULL
        case 0x2004: case 0x2005: case 0x2006: case 0x2008: case 0x2009: case 0x200a:
        case 0x200c: case 0x200d: case 0x200e: case 0x200f: return 0;
        case 0x2007: return 0x2028;       // SWAP_METHOD: EXCHANGE
        case 0x2010: return 1;            // SUPPORT_OPENGL
        case 0x2011: return 1;            // DOUBLE_BUFFER
        case 0x2012: return 0;            // STEREO
        case 0x2013: return 0x202b;       // PIXEL_TYPE: RGBA
        case 0x2014: return 32;           // COLOR_BITS
        case 0x2015: case 0x2017: case 0x2019: case 0x201b: return 8;
        case 0x2016: return 0;
        case 0x2018: return 8;
        case 0x201a: return 16;
        case 0x201c: return 24;
        case 0x201d: case 0x201e: case 0x201f: case 0x2020: case 0x2021: return 0; // ACCUM
        case 0x2022: return 24;           // DEPTH_BITS
        case 0x2023: return 8;            // STENCIL_BITS
        case 0x2024: return 0;            // AUX_BUFFERS
        case 0x2041: case 0x2042: return 0; // SAMPLE_BUFFERS, SAMPLES
        case 0x20a9: return 0;            // FRAMEBUFFER_SRGB_CAPABLE
        default: return std::nullopt;
        }
    }

    static bool format_matches(int key, double value) {
        const auto ours=format_attribute(key);
        if (!ours) return true; // not a selection criterion for this format
        switch (key) {
        case 0x2014: case 0x2015: case 0x2017: case 0x2019: case 0x201b: case 0x201d: case 0x201e:
        case 0x201f: case 0x2020: case 0x2021: case 0x2022: case 0x2023: case 0x2024: case 0x2041: case 0x2042:
            return value <= *ours;   // minimum criteria
        case 0x2007: return value==0x2028 || value==0x202a;
        case 0x2000: case 0x2016: case 0x2018: case 0x201a: case 0x201c: return true;
        default: return value==*ours; // exact criteria
        }
    }

    Va pixel_format_arb(Name name, Call& c) {
        if (!gui.window_for_dc(c.arg(0))) return fail(c,invalid_handle);
        if (name=="wglChoosePixelFormatARB") {
            bool match=true;
            if (auto list=c.arg(1)) for (unsigned i=0;i<256;++i) {
                const auto pair=c.memory.read<std::array<std::int32_t,2>>(list+8*i);
                if (!pair[0]) break;
                match = match && format_matches(pair[0],pair[1]);
            }
            if (auto list=c.arg(2)) for (unsigned i=0;i<256;++i) {
                const auto pair=c.memory.read<std::array<float,2>>(list+8*i);
                if (pair[0]==0) break;
                match = match && format_matches(int(pair[0]),pair[1]);
            }
            const auto max=Word(c.arg(3));
            if (!c.arg(5)) return fail(c,invalid_parameter);
            const Word count = match && max ? 1 : 0;
            if (count) c.memory.write<std::int32_t>(c.arg(4),1);
            c.memory.write<Word>(c.arg(5),count);
            return 1;
        }
        const auto format_id=int(Word(c.arg(1)));
        const auto count=Word(c.arg(3));
        if (count>256 || !c.arg(4) || !c.arg(5)) return fail(c,invalid_parameter);
        const bool floating = name=="wglGetPixelFormatAttribfvARB";
        for (Word i=0;i<count;++i) {
            const auto key=c.memory.read<std::int32_t>(c.arg(4)+4*i);
            if (key!=0x2000 && format_id!=1) return fail(c,invalid_format);
            const auto value=format_attribute(key);
            if (!value) return fail(c,invalid_parameter);
            if (floating) c.memory.write<float>(c.arg(5)+4*i,float(*value));
            else c.memory.write<std::int32_t>(c.arg(5)+4*i,*value);
        }
        return 1;
    }

    // WGL_ARB_create_context and WGL_ARB_create_context_profile.
    Va create_context_attribs(Call& c) {
        constexpr Word invalid_version=0x2095, invalid_profile=0x2096;
        const auto window=gui.window_for_dc(c.arg(0));
        if (!window) return fail(c,invalid_handle);
        if (!formatted.contains(window)) return fail(c,invalid_format);
        int major=1, minor=0, flags=0, profile=1; // WGL_CONTEXT_CORE_PROFILE_BIT_ARB
        if (auto list=c.arg(2)) for (unsigned i=0;i<64;++i) {
            const auto pair=c.memory.read<std::array<std::int32_t,2>>(list+8*i);
            if (!pair[0]) break;
            switch (pair[0]) {
            case 0x2091: major=pair[1]; break;
            case 0x2092: minor=pair[1]; break;
            case 0x2093: if (pair[1]) return fail(c,invalid_parameter); break; // LAYER_PLANE
            case 0x2094: flags=pair[1]; break;
            case 0x9126: profile=pair[1]; break;
            default: return fail(c,invalid_parameter);
            }
        }
        if (major<1 || minor<0 || (major==1 && minor>5) || (major==2 && minor>1) || (major==3 && minor>3) ||
            major>4 || (major==4 && minor>1)) return fail(c,invalid_version);
        if (flags & ~3) return fail(c,invalid_parameter); // DEBUG and FORWARD_COMPATIBLE only
        const bool modern=major>=3;
        if (modern && (major>3 || minor>=2)) {
            // Exactly one profile bit. macOS offers no 3.2+ compatibility profile.
            if (profile!=1) return fail(c,invalid_profile);
        } else if (profile & ~3) return fail(c,invalid_profile);
        Context* share=nullptr;
        if (c.arg(1)) {
            share=get(c.arg(1));
            if (!share) return fail(c,invalid_handle);
            if (bool(share->core)!=modern) return fail(c,invalid_parameter);
            if (share->core32 && major*10+minor>32) return fail(c,invalid_version);
        }
        if (contexts.size()>=64) return fail(c,8);
        contexts.emplace(next,std::make_unique<Context>(texture_budget,share,major*10+minor));
        return next++;
    }

    Va context_api(Name name, Call& c, Va thread) {
        const auto id=bound(thread);
        auto* ctx=get(id);
        if (name=="wglCreateContextAttribsARB") return create_context_attribs(c);
        if (name=="wglChoosePixelFormatARB" || name=="wglGetPixelFormatAttribivARB" ||
            name=="wglGetPixelFormatAttribfvARB") return pixel_format_arb(name,c);
        if (name=="wglSwapIntervalEXT") {
            if (!ctx) return fail(c,2000);
            const auto interval=std::int32_t(c.arg(0));
            if (interval<0) return fail(c,13);
            ctx->interval=interval;
            return 1;
        }
        if (name=="wglGetSwapIntervalEXT") return ctx ? Va(Word(ctx->interval)) : 1;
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
            destroy(c.arg(0));
            return 1;
        }
        if (name=="wglShareLists") {
            auto* from=get(c.arg(0));
            auto* to=get(c.arg(1));
            if (!from || !to || from==to) return fail(c,invalid_handle);
            // CGL share groups are chosen during creation. Recreate only a
            // pristine destination so this cannot discard live GL state.
            if (to->used || to->owner) return fail(c,busy);
            if (bool(from->core)!=bool(to->core)) return fail(c,invalid_parameter);
            if (from->core32 && to->requested_version>32) return fail(c,invalid_parameter);
            contexts.at(c.arg(1))=std::make_unique<Context>(texture_budget,from,to->requested_version);
            return 1;
        }
        if (!ctx) return 0;
        if (name=="wglGetProcAddress") {
            if (!c.arg(0)) return 0;
            const auto proc=c.narrow(c.arg(0),256);
            if (contains(extensions,proc)) return procedure(proc);
            // A core context resolves every OpenGL 1.0-4.1 core command. The
            // legacy context keeps its fixed-function front end.
            if (ctx->core && glcore::known(proc)) return procedure(proc);
            return 0;
        }
        if (name=="wglGetExtensionsStringARB" && !gui.window_for_dc(c.arg(0))) return fail(c,invalid_handle);
        return guest_string(c,extension_string);
    }

    Va gl_api(Name name, Call& c, Context& ctx, const Attribute* attribute) {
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
        if (attribute) {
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
        if (name=="glPushAttrib" || name=="glPopAttrib") {
            if (ctx.compiling) return ctx.reject(GL_INVALID_OPERATION);
            driver_error(ctx); // preserve an earlier error separately from this operation
            if (name=="glPushAttrib") {
                if (ctx.attributes.size()>=Context::stack_limit) return ctx.reject(GL_STACK_OVERFLOW);
                const auto mask=e(0);
                ctx.attributes.push_back({mask, (mask & GL_TEXTURE_BIT) ? ctx.binding : nullptr});
                glPushAttrib(mask);
                if (driver_error(ctx)) ctx.attributes.pop_back();
            } else {
                if (ctx.attributes.empty()) return ctx.reject(GL_STACK_UNDERFLOW);
                glPopAttrib();
                if (!driver_error(ctx)) {
                    const auto& top=ctx.attributes.back();
                    if (top.mask & GL_TEXTURE_BIT) ctx.binding=top.binding;
                    ctx.attributes.pop_back();
                }
            }
            return 0;
        }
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

Gl::Gl(Gui& gui,VirtualMemory& vm) : gui_(gui), vm_(vm) {}
Gl::~Gl() = default;
Va Gl::presents() const { return swaps_.load(std::memory_order_relaxed); }

namespace {
// Name -> library for every routed WGL/GDI/OpenGL service. Built once; a
// service lookup is a single hash probe.
struct Route {
    Name library;
    bool exported{}, compatibility{};
    const Attribute* attribute{};
};

Route route(Name name) {
    if (!name.starts_with("gl") && !name.starts_with("wgl") && name!="SwapBuffers" &&
        !name.ends_with("PixelFormat")) return {};
    static const auto owners = [] {
        std::unordered_map<Name,Route> routes;
        for (auto n : gdi_names) routes.emplace(n,Route{"gdi32.dll",true});
        for (auto n : wgl) routes.emplace(n,Route{"opengl32.dll",true});
        for (auto n : extensions) routes.emplace(n,Route{"opengl32.dll",false});
        for (auto n : core) routes.emplace(n,Route{"opengl32.dll",true,true});
        glcore::names([&](Name name) {
            routes.emplace(name,Route{"opengl32.dll",glcore::exported(name)});
        });
        for (const auto& a : attributes) {
            for (Name n : {a.scalar,a.vector}) {
                if (n.empty()) continue;
                auto& entry = routes.try_emplace(n,Route{"opengl32.dll",true,true}).first->second;
                entry.compatibility = true;
                entry.attribute = immediate(n);
            }
        }
        return routes;
    }();
    if (auto it=owners.find(name); it!=owners.end()) return it->second;
    return {};
}
} // namespace

std::string_view Gl::owner(Name name) {
    return route(name).library;
}

bool Gl::exported(Name library, Name name) {
    const auto entry = route(name);
    return entry.exported && entry.library == library;
}

void Gl::bind(std::function<Va(Name)> register_service) {
    std::lock_guard lock(mutex_);
    register_service_=std::move(register_service);
}

std::optional<Va> Gl::dispatch(Name name, Call& c, Va teb) {
    const auto entry = route(name);
    if (entry.library.empty()) return std::nullopt;
    std::lock_guard lock(mutex_);
    if (!impl_) impl_=std::make_unique<Impl>(*this);
    try {
        if (name=="SwapBuffers" || name.starts_with("wgl")) return impl_->context_api(name,c,teb);
        if (entry.library=="gdi32.dll") return impl_->pixel_format(name,c);
        auto* ctx=impl_->get(impl_->bound(teb));
        if (!ctx) return 0;
        if (ctx->core) {
            Bound scope(ctx->native);
            return glcore::call(name,c,*ctx->core,impl_->host);
        }
        if (!entry.compatibility) return ctx->reject(GL_INVALID_OPERATION);
        return impl_->gl_api(name,c,*ctx,entry.attribute);
    } catch (const MemoryFault&) {
        if (auto* ctx=impl_->get(impl_->bound(teb)); ctx && name.starts_with("gl"))
            return ctx->core ? (ctx->core->error ? 0 : (ctx->core->error=GL_INVALID_OPERATION, 0))
                             : ctx->reject(GL_INVALID_OPERATION);
        return fail(c,998);
    } catch (const std::bad_alloc&) {
        if (auto* ctx=impl_->get(impl_->bound(teb)); ctx && name.starts_with("gl"))
            return ctx->core ? (ctx->core->error ? 0 : (ctx->core->error=GL_OUT_OF_MEMORY, 0))
                             : ctx->reject(GL_OUT_OF_MEMORY);
        return fail(c,8);
    }
}

} // namespace transmute::win64
