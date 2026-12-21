// Probe the installed compatibility-profile CGL implementation with an
// owned framebuffer. No window server drawable or NSApplication is needed.
#define GL_SILENCE_DEPRECATION
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string_view>

namespace {
void require(bool ok, const char* text) {
    if (!ok) throw std::runtime_error(text);
}
void checked(CGLError error) {
    if (error != kCGLNoError) throw std::runtime_error(CGLErrorString(error));
}
struct Context {
    CGLPixelFormatObj format{};
    CGLContextObj current{}, previous{CGLGetCurrentContext()};
    ~Context() {
        CGLSetCurrentContext(previous);
        if (current) CGLReleaseContext(current);
        if (format) CGLReleasePixelFormat(format);
    }
};
}

int main() try {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    Context context;
    using A = CGLPixelFormatAttribute;
    const A attributes[]{kCGLPFAOpenGLProfile, A(kCGLOGLPVersion_Legacy), kCGLPFAAccelerated,
                         kCGLPFAColorSize, A(24), kCGLPFAAlphaSize, A(8), A(0)};
    GLint count{};
    if (CGLChoosePixelFormat(attributes, &context.format, &count) != kCGLNoError ||
        !context.format || !count) {
        // Virtualized macOS (hosted CI runners) has no accelerated legacy renderer.
        std::printf("skipped: the host has no accelerated legacy OpenGL renderer\n");
        return 77;
    }
    checked(CGLCreateContext(context.format, nullptr, &context.current));
    checked(CGLSetCurrentContext(context.current));
    const auto* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    const auto* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
    const auto* extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    require(renderer && version && extensions, "missing GL strings");
    require(std::string_view(extensions).find("GL_EXT_framebuffer_object")!=std::string_view::npos,
            "no CGL framebuffer objects");
    constexpr unsigned width=16, height=12;
    GLuint frame{}, color{}, depth{};
    glGenFramebuffersEXT(1,&frame);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT,frame);
    glGenRenderbuffersEXT(1,&color);
    glBindRenderbufferEXT(GL_RENDERBUFFER_EXT,color);
    glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT,GL_RGBA8,width,height);
    glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT,GL_COLOR_ATTACHMENT0_EXT,GL_RENDERBUFFER_EXT,color);
    glGenRenderbuffersEXT(1,&depth);
    glBindRenderbufferEXT(GL_RENDERBUFFER_EXT,depth);
    glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT,GL_DEPTH24_STENCIL8_EXT,width,height);
    glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT,GL_DEPTH_ATTACHMENT_EXT,GL_RENDERBUFFER_EXT,depth);
    glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT,GL_STENCIL_ATTACHMENT_EXT,GL_RENDERBUFFER_EXT,depth);
    require(glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT)==GL_FRAMEBUFFER_COMPLETE_EXT,"incomplete CGL framebuffer");
    const auto ready = Clock::now();
    glViewport(0,0,width,height);
    glDisable(GL_DITHER);
    glEnable(GL_DEPTH_TEST);
    glClearColor(.25f,.5f,.75f,1);
    glClear(GL_COLOR_BUFFER_BIT|GL_DEPTH_BUFFER_BIT|GL_STENCIL_BUFFER_BIT);
    glBegin(GL_TRIANGLES);
    glColor3f(1,0,0);
    glVertex2f(-1,-1);
    glVertex2f(1,-1);
    glVertex2f(-1,1);
    glEnd();
    std::array<std::uint32_t,width*height> pixels{};
    glReadPixels(0,0,width,height,GL_RGBA,GL_UNSIGNED_BYTE,pixels.data());
    require(glGetError()==GL_NO_ERROR,"CGL drawing or readback failed");
    const auto done = Clock::now();
    for (unsigned y=0;y<height;++y) for (unsigned x=0;x<width;++x) {
        const auto inside = (2*x+1)*height+(2*y+1)*width < 2*width*height;
        const auto expected = inside ? 0xff0000ffu : 0xffbf8040u;
        require(pixels[y*width+x]==expected,"CGL triangle pixel mismatch");
    }
    glDeleteRenderbuffersEXT(1,&color);
    glDeleteRenderbuffersEXT(1,&depth);
    glDeleteFramebuffersEXT(1,&frame);
    std::printf("renderer=%s version=%s checked_pixels=%zu init_ms=%.3f draw_read_ms=%.3f\n",
                renderer,version,pixels.size(),std::chrono::duration<double,std::milli>(ready-start).count(),
                std::chrono::duration<double,std::milli>(done-ready).count());
} catch (const std::exception& e) {
    std::fprintf(stderr,"CGL probe needs an accelerated legacy OpenGL context and an offscreen "
                         "RGBA8 + D24S8 framebuffer. Failure: %s\n",e.what());
    return 1;
}
