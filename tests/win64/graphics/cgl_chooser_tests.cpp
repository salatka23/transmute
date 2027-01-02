// Exercise renderer selection on hosts without a CGL driver.
#include <algorithm>
#include <array>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

using CGLPixelFormatObj = int*;
using CGLContextObj = int*;
using CGLPixelFormatAttribute = int;
using CGLError = int;
using GLint = int;

enum {
    kCGLNoError, kCGLPFAOpenGLProfile, kCGLPFAColorSize, kCGLPFAAlphaSize, kCGLPFARendererID,
    kCGLPFAAccelerated, kCGLPFAAllowOfflineRenderers, kCGLRendererGenericFloatID,
    kCGLOGLPVersion_Legacy, kCGLOGLPVersion_3_2_Core, kCGLOGLPVersion_GL4_Core
};

namespace {
int format, root, child;
int succeed_at, formats, contexts;
bool fail_create, zero_count;
std::vector<std::array<int, 9>> attempts;
void require(bool ok) {
    if (!ok) throw std::runtime_error("CGL chooser contract failed");
}
void reset(int attempt) {
    require(formats == 0 && contexts == 0);
    succeed_at = attempt;
    zero_count = fail_create = false;
    attempts.clear();
}
} // namespace

CGLError CGLChoosePixelFormat(const int* attrs, int** result, int* count) {
    auto& a = attempts.emplace_back();
    std::copy_n(attrs, a.size(), a.begin());
    require(a[0] == kCGLPFAOpenGLProfile && a[2] == kCGLPFAColorSize && a[3] == 24);
    require(a[4] == kCGLPFAAlphaSize && a[5] == 8 && a[8] == 0);
    *result = &format; // also return a handle on failure to check its lifetime
    ++formats;
    *count = zero_count && attempts.size() == 1 ? 0 : 1;
    return int(attempts.size()) < succeed_at ? 1 : kCGLNoError;
}
CGLError CGLCreateContext(int* fmt, int* share, int** result) {
    require(fmt == &format && (!share || share == &root));
    *result = share ? &child : &root;
    ++contexts;
    return fail_create ? 1 : kCGLNoError;
}
int* CGLGetPixelFormat(int* ctx) { require(ctx == &root); return &format; }
void CGLReleasePixelFormat(int* fmt) { require(fmt == &format); --formats; }
void CGLReleaseContext(int* ctx) { require(ctx == &root || ctx == &child); --contexts; }
const char* CGLErrorString(int) { return "test CGL error"; }

#include "win64/graphics/cgl_chooser.hpp"

int main() {
    using transmute::win64::cgl::create;
    reset(1);
    auto legacy = create(10);
    require(legacy.context == &root && attempts.size() == 1);
    require(attempts[0][1] == kCGLOGLPVersion_Legacy && attempts[0][6] == kCGLPFAAccelerated);
    auto shared = create(10, legacy.context);
    require(shared.context == &child && attempts.size() == 1 && formats == 0);
    CGLReleaseContext(shared.context);
    CGLReleaseContext(legacy.context);

    reset(4);
    CGLReleaseContext(create(21).context);
    require(attempts.size() == 4 && attempts[1][7] == kCGLPFAAllowOfflineRenderers);
    require(attempts[2][6] == kCGLPFAAllowOfflineRenderers && attempts[3][7] == kCGLRendererGenericFloatID);
    for (auto& a : attempts) require(a[1] == kCGLOGLPVersion_Legacy);

    reset(1);
    zero_count = true;
    auto core = create(32);
    require(core.core32 && attempts.size() == 2 && attempts[1][1] == kCGLOGLPVersion_3_2_Core);
    try { create(41, core.context, core.core32); return 1; }
    catch (const std::runtime_error&) {}
    CGLReleaseContext(core.context);

    reset(1);
    fail_create = true;
    try { create(33); return 2; }
    catch (const std::runtime_error& ex) { require(std::string(ex.what()).find("test CGL error") != std::string::npos); }
    require(attempts.size() == 4);
    for (auto& a : attempts) require(a[1] == kCGLOGLPVersion_GL4_Core);
    reset(1);
    std::puts("CGL chooser tests passed");
}
