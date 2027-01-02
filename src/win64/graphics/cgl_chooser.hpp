#pragma once

// Included after the CGL declarations and late-bound OpenGL imports. The
// standalone chooser test supplies the same API without a Darwin SDK.
#include <stdexcept>
#include <string>

namespace transmute::win64::cgl {

struct Selection {
    CGLContextObj context;
    bool core32;
};

inline Selection create(int version, CGLContextObj share = nullptr, bool shared_core32 = false) {
    using A = CGLPixelFormatAttribute;
    CGLError error = kCGLNoError;
    const auto make = [&](CGLPixelFormatObj fmt) -> CGLContextObj {
        CGLContextObj ctx{};
        error = CGLCreateContext(fmt, share, &ctx);
        if (error == kCGLNoError && ctx) return ctx;
        if (ctx) CGLReleaseContext(ctx);
        return nullptr;
    };
    if (share) {
        // Borrow the existing format. Choosing another renderer for a shared
        // context could make the share group incompatible.
        if (shared_core32 && version > 32)
            throw std::runtime_error("Shared OpenGL context does not meet the requested version");
        if (auto fmt = CGLGetPixelFormat(share))
            if (auto ctx = make(fmt)) return {ctx, shared_core32};
    } else {
        enum class Renderer { accelerated, offline_gpu, offline, software };
        // A virtualized or headless Mac may have no online GPU. Try hardware
        // first, preserving the requested profile and the RGBA8 requirement.
        for (auto renderer : {Renderer::accelerated, Renderer::offline_gpu, Renderer::offline, Renderer::software}) {
            for (bool core32 : {false, true}) {
                if (core32 && (version < 30 || version > 32)) continue;
                const auto profile = version < 30 ? kCGLOGLPVersion_Legacy :
                                     core32 ? kCGLOGLPVersion_3_2_Core : kCGLOGLPVersion_GL4_Core;
                A attrs[9]{kCGLPFAOpenGLProfile, A(profile), kCGLPFAColorSize, A(24), kCGLPFAAlphaSize, A(8)};
                if (renderer == Renderer::software) {
                    attrs[6] = kCGLPFARendererID;
                    attrs[7] = A(kCGLRendererGenericFloatID);
                } else {
                    attrs[6] = renderer == Renderer::offline ? kCGLPFAAllowOfflineRenderers : kCGLPFAAccelerated;
                    if (renderer == Renderer::offline_gpu) attrs[7] = kCGLPFAAllowOfflineRenderers;
                }
                CGLPixelFormatObj fmt{};
                GLint count{};
                error = CGLChoosePixelFormat(attrs, &fmt, &count);
                if (!fmt) continue;
                auto ctx = error == kCGLNoError && count > 0 ? make(fmt) : nullptr;
                CGLReleasePixelFormat(fmt);
                if (ctx) return {ctx, core32};
            }
        }
    }
    const char* message = error == kCGLNoError ? nullptr : CGLErrorString(error);
    throw std::runtime_error(std::string(share ? "CGL shared context" : "CGL renderer") +
                             " unavailable for OpenGL " + std::to_string(version / 10) + "." +
                             std::to_string(version % 10) + ": " + (message ? message : "no matching pixel format"));
}

} // namespace transmute::win64::cgl
