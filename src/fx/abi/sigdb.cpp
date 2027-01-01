// Signature database lookup (owner: abi). The generated table comes from
// tools/sigdb/sigdb.py; the built-in table holds C++-only declarations the C
// header pass cannot see and corrections. Grammar: src/fx/abi/NOTES.md.

#include "fx/abi/abi_internal.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <iterator>
#include <string_view>
#include <utility>

namespace transmute::fx::abi {
namespace {

struct Entry {
    const char* name;
    const char* sig;
};

// An inline constexpr member keeps MSVC from emitting a second, unpacked
// copy in builds that retain unreferenced data for debugging.
struct Generated {
    static constexpr Entry entries[] = {
#include "fx/abi/generated/sigdb_table.inc"
    };
};

// Pack the generator's literals at compile time. Each record is a name
// length, the name bytes and a NUL-terminated signature. A block needs only
// two relocations, instead of two per function. Small independent blocks
// also keep each constant evaluation within the compiler's step budget.
constexpr std::size_t kBlockSize = 128;
constexpr std::size_t kGeneratedCount = std::size(Generated::entries);

template <std::size_t First>
consteval auto pack_block() {
    constexpr auto count = std::min(kBlockSize, kGeneratedCount - First);
    constexpr auto bytes = [] {
        std::size_t size = 0;
        for (auto i = First; i < First + count; ++i) {
            const auto& e = Generated::entries[i];
            size += 2 + std::string_view(e.name).size() + std::string_view(e.sig).size();
        }
        return size;
    }();
    static_assert(bytes <= UINT16_MAX);
    struct Block {
        std::uint16_t offsets[count];
        char text[bytes];
    } block{};
    std::size_t pos = 0;
    for (auto i = First; i < First + count; ++i) {
        const auto& e = Generated::entries[i];
        const std::string_view name(e.name);
        if (name.size() > 127 || (i && name < Generated::entries[i - 1].name))
            throw "regenerate sigdb_table.inc: invalid name length or sort order";
        block.offsets[i - First] = static_cast<std::uint16_t>(pos);
        block.text[pos++] = static_cast<char>(name.size());
        for (char c : name) block.text[pos++] = c;
        for (const char* s = e.sig; *s; ++s) block.text[pos++] = *s;
        block.text[pos++] = '\0';
    }
    return block;
}

template <std::size_t I>
constexpr auto kBlock = pack_block<I * kBlockSize>();

struct BlockView {
    const std::uint16_t* offsets;
    const char* text;
};
template <std::size_t... I>
constexpr auto block_views(std::index_sequence<I...>) {
    return std::array{BlockView{kBlock<I>.offsets, kBlock<I>.text}...};
}
constexpr auto kBlocks = block_views(std::make_index_sequence<(kGeneratedCount + kBlockSize - 1) / kBlockSize>{});

const char* find_generated(std::string_view name) noexcept {
    std::size_t lo = 0, hi = kGeneratedCount;
    while (lo < hi) {
        const auto mid = (lo + hi) / 2;
        const auto& block = kBlocks[mid / kBlockSize];
        const char* record = block.text + block.offsets[mid % kBlockSize];
        const auto length = static_cast<unsigned char>(*record);
        const int cmp = name.compare(std::string_view(record + 1, length));
        if (!cmp) return record + 1 + length;
        if (cmp < 0) hi = mid;
        else lo = mid + 1;
    }
    return nullptr;
}

// Sorted by name (strcmp order). Consulted before the generated table.
constexpr Entry kBuiltin[] = {
    {"_CxxThrowException", "v(pp)"},
    {"__CxxFrameHandler3", "i(pppp)"},
    {"__CxxFrameHandler4", "i(pppp)"},
    {"__current_exception", "p()"},
    {"__current_exception_context", "p()"},
    {"__std_exception_copy", "v(pp)"},
    {"__std_exception_destroy", "v(p)"},
    {"__std_terminate", "v()"},
    {"__std_type_info_compare", "i(pp)"},
    {"__std_type_info_name", "p(pp)"},
    {"__uncaught_exception", "C()"},
    {"__uncaught_exceptions", "i()"},
    {"_get_terminate", "@v()()"},
    {"_get_unexpected", "@v()()"},
    {"_purecall", "i()"},
    {"_query_new_handler", "@i(l)()"},
    {"_set_new_handler", "@i(l)(@i(l))"},
    {"_set_se_translator", "@v(Ip)(@v(Ip))"},
    {"set_terminate", "@v()(@v())"},
    {"set_unexpected", "@v()(@v())"},
};

// OpenGL/WGL entry points past GL 1.1. The SDK's gl.h stops there; everything
// else reaches the guest through wglGetProcAddress as an unnamed driver
// address, which would otherwise get the positional '?' signature and lose
// mixed integer/FP arguments (glSamplerParameterf, glClearBufferfi, ...).
// Sorted by name. GLenum/GLuint/GLbitfield = I, GLint/GLsizei = i,
// GLboolean = C, GLintptr/GLsizeiptr/GLuint64 = l, GLsync = p.
constexpr Entry kOpenGl[] = {
    {"glActiveTexture", "v(I)"},
    {"glAttachShader", "v(II)"},
    {"glBeginQuery", "v(II)"},
    {"glBindBuffer", "v(II)"},
    {"glBindBufferBase", "v(III)"},
    {"glBindBufferRange", "v(IIIll)"},
    {"glBindFramebuffer", "v(II)"},
    {"glBindImageTexture", "v(IIiCiII)"},
    {"glBindImageTextures", "v(Iip)"},
    {"glBindRenderbuffer", "v(II)"},
    {"glBindSampler", "v(II)"},
    {"glBindSamplers", "v(Iip)"},
    {"glBindTextures", "v(Iip)"},
    {"glBindVertexArray", "v(I)"},
    {"glBindVertexBuffer", "v(IIli)"},
    {"glBlendColor", "v(ffff)"},
    {"glBlendEquation", "v(I)"},
    {"glBlendEquationSeparate", "v(II)"},
    {"glBlendFuncSeparate", "v(IIII)"},
    {"glBlitFramebuffer", "v(iiiiiiiiII)"},
    {"glBufferData", "v(IlpI)"},
    {"glBufferStorage", "v(IlpI)"},
    {"glBufferSubData", "v(Illp)"},
    {"glCheckFramebufferStatus", "I(I)"},
    {"glClearBufferData", "v(IIIIp)"},
    {"glClearBufferfi", "v(Iifi)"},
    {"glClearBufferfv", "v(Iip)"},
    {"glClearBufferiv", "v(Iip)"},
    {"glClearBufferuiv", "v(Iip)"},
    {"glClearDepthf", "v(f)"},
    {"glClearNamedBufferData", "v(IIIIp)"},
    {"glClearNamedFramebufferfi", "v(IIifi)"},
    {"glClientWaitSync", "I(pIl)"},
    {"glClipControl", "v(II)"},
    {"glCompileShader", "v(I)"},
    {"glCompressedTexImage1D", "v(IiIiiip)"},
    {"glCompressedTexImage2D", "v(IiIiiiip)"},
    {"glCompressedTexImage3D", "v(IiIiiiiip)"},
    {"glCompressedTexSubImage1D", "v(IiiiIip)"},
    {"glCompressedTexSubImage2D", "v(IiiiiiIip)"},
    {"glCompressedTexSubImage3D", "v(IiiiiiiiIip)"},
    {"glCompressedTextureSubImage1D", "v(IiiiIip)"},
    {"glCompressedTextureSubImage2D", "v(IiiiiiIip)"},
    {"glCompressedTextureSubImage3D", "v(IiiiiiiiIip)"},
    {"glConvolutionParameterf", "v(IIf)"},
    {"glCopyBufferSubData", "v(IIlll)"},
    {"glCopyImageSubData", "v(IIiiiiIIiiiiiii)"},
    {"glCopyNamedBufferSubData", "v(IIlll)"},
    {"glCreateProgram", "I()"},
    {"glCreateShader", "I(I)"},
    {"glDebugMessageCallback", "v(@v(IIIIipp)p)"},
    {"glDebugMessageCallbackARB", "v(@v(IIIIipp)p)"},
    {"glDebugMessageCallbackKHR", "v(@v(IIIIipp)p)"},
    {"glDebugMessageControl", "v(IIIipC)"},
    {"glDebugMessageInsert", "v(IIIIip)"},
    {"glDeleteBuffers", "v(ip)"},
    {"glDeleteFramebuffers", "v(ip)"},
    {"glDeleteProgram", "v(I)"},
    {"glDeleteQueries", "v(ip)"},
    {"glDeleteRenderbuffers", "v(ip)"},
    {"glDeleteSamplers", "v(ip)"},
    {"glDeleteShader", "v(I)"},
    {"glDeleteSync", "v(p)"},
    {"glDeleteVertexArrays", "v(ip)"},
    {"glDepthRangeIndexed", "v(Idd)"},
    {"glDepthRangef", "v(ff)"},
    {"glDisableVertexAttribArray", "v(I)"},
    {"glDispatchCompute", "v(III)"},
    {"glDispatchComputeIndirect", "v(l)"},
    {"glDrawArraysIndirect", "v(Ip)"},
    {"glDrawArraysInstanced", "v(Iiii)"},
    {"glDrawArraysInstancedBaseInstance", "v(IiiiI)"},
    {"glDrawBuffers", "v(ip)"},
    {"glDrawElementsBaseVertex", "v(IiIpi)"},
    {"glDrawElementsIndirect", "v(IIp)"},
    {"glDrawElementsInstanced", "v(IiIpi)"},
    {"glDrawElementsInstancedBaseVertex", "v(IiIpii)"},
    {"glDrawElementsInstancedBaseVertexBaseInstance", "v(IiIpiiI)"},
    {"glEnableVertexAttribArray", "v(I)"},
    {"glEndQuery", "v(I)"},
    {"glFenceSync", "p(II)"},
    {"glFlushMappedBufferRange", "v(Ill)"},
    {"glFramebufferFetchBarrierEXT", "v()"},
    {"glFramebufferParameteri", "v(IIi)"},
    {"glFramebufferRenderbuffer", "v(IIII)"},
    {"glFramebufferTexture", "v(IIIi)"},
    {"glFramebufferTexture2D", "v(IIIIi)"},
    {"glFramebufferTextureLayer", "v(IIIii)"},
    {"glGenBuffers", "v(ip)"},
    {"glGenFramebuffers", "v(ip)"},
    {"glGenQueries", "v(ip)"},
    {"glGenRenderbuffers", "v(ip)"},
    {"glGenSamplers", "v(ip)"},
    {"glGenVertexArrays", "v(ip)"},
    {"glGenerateMipmap", "v(I)"},
    {"glGenerateTextureMipmap", "v(I)"},
    {"glGetActiveAttrib", "v(IIipppp)"},
    {"glGetActiveUniformBlockName", "v(IIipp)"},
    {"glGetActiveUniformBlockiv", "v(IIIp)"},
    {"glGetActiveUniformName", "v(IIipp)"},
    {"glGetActiveUniformsiv", "v(IipIp)"},
    {"glGetAttribLocation", "i(Ip)"},
    {"glGetBufferParameteriv", "v(IIp)"},
    {"glGetInteger64v", "v(Ip)"},
    {"glGetIntegeri_v", "v(IIp)"},
    {"glGetProgramBinary", "v(Iippp)"},
    {"glGetProgramInfoLog", "v(Iipp)"},
    {"glGetProgramInterfaceiv", "v(IIIp)"},
    {"glGetProgramResourceName", "v(IIIipp)"},
    {"glGetProgramResourceiv", "v(IIIipipp)"},
    {"glGetProgramiv", "v(IIp)"},
    {"glGetQueryObjecti64v", "v(IIp)"},
    {"glGetQueryObjectiv", "v(IIp)"},
    {"glGetQueryObjectui64v", "v(IIp)"},
    {"glGetQueryObjectuiv", "v(IIp)"},
    {"glGetShaderInfoLog", "v(Iipp)"},
    {"glGetShaderiv", "v(IIp)"},
    {"glGetStringi", "p(II)"},
    {"glGetTextureImage", "v(IiIIip)"},
    {"glGetUniformBlockIndex", "I(Ip)"},
    {"glGetUniformLocation", "i(Ip)"},
    {"glGetUnsignedBytei_vEXT", "v(IIp)"},
    {"glGetUnsignedBytevEXT", "v(Ip)"},
    {"glIsBuffer", "C(I)"},
    {"glIsSync", "C(p)"},
    {"glLinkProgram", "v(I)"},
    {"glMapBuffer", "p(II)"},
    {"glMapBufferRange", "p(IllI)"},
    {"glMemoryBarrier", "v(I)"},
    {"glMinSampleShading", "v(f)"},
    {"glMultiDrawArraysIndirect", "v(Ipii)"},
    {"glMultiDrawElementsIndirect", "v(IIpii)"},
    {"glMultiTexCoord1d", "v(Id)"},
    {"glMultiTexCoord1dARB", "v(Id)"},
    {"glMultiTexCoord1f", "v(If)"},
    {"glMultiTexCoord1fARB", "v(If)"},
    {"glMultiTexCoord2d", "v(Idd)"},
    {"glMultiTexCoord2dARB", "v(Idd)"},
    {"glMultiTexCoord2f", "v(Iff)"},
    {"glMultiTexCoord2fARB", "v(Iff)"},
    {"glMultiTexCoord3d", "v(Iddd)"},
    {"glMultiTexCoord3dARB", "v(Iddd)"},
    {"glMultiTexCoord3f", "v(Ifff)"},
    {"glMultiTexCoord3fARB", "v(Ifff)"},
    {"glMultiTexCoord4d", "v(Idddd)"},
    {"glMultiTexCoord4dARB", "v(Idddd)"},
    {"glMultiTexCoord4f", "v(Iffff)"},
    {"glMultiTexCoord4fARB", "v(Iffff)"},
    {"glObjectLabel", "v(IIip)"},
    {"glPatchParameteri", "v(Ii)"},
    {"glPointParameterf", "v(If)"},
    {"glPointParameteri", "v(Ii)"},
    {"glPolygonOffsetClamp", "v(fff)"},
    {"glPopDebugGroup", "v()"},
    {"glPrimitiveRestartIndex", "v(I)"},
    {"glProgramBinary", "v(IIpi)"},
    {"glProgramParameteri", "v(IIi)"},
    {"glProgramUniform1d", "v(Iid)"},
    {"glProgramUniform1f", "v(Iif)"},
    {"glProgramUniform2d", "v(Iidd)"},
    {"glProgramUniform2f", "v(Iiff)"},
    {"glProgramUniform3d", "v(Iiddd)"},
    {"glProgramUniform3f", "v(Iifff)"},
    {"glProgramUniform4d", "v(Iidddd)"},
    {"glProgramUniform4f", "v(Iiffff)"},
    {"glProvokingVertex", "v(I)"},
    {"glPushDebugGroup", "v(IIip)"},
    {"glQueryCounter", "v(II)"},
    {"glSamplerParameterf", "v(IIf)"},
    {"glSamplerParameterfv", "v(IIp)"},
    {"glSamplerParameteri", "v(IIi)"},
    {"glShaderSource", "v(Iipp)"},
    {"glStencilFuncSeparate", "v(IIiI)"},
    {"glStencilMaskSeparate", "v(II)"},
    {"glStencilOpSeparate", "v(IIII)"},
    {"glTexBuffer", "v(III)"},
    {"glTexImage3D", "v(IiiiiiiIIp)"},
    {"glTexStorage1D", "v(IiIi)"},
    {"glTexStorage2D", "v(IiIii)"},
    {"glTexStorage3D", "v(IiIiii)"},
    {"glTexSubImage3D", "v(IiiiiiiiIIp)"},
    {"glTextureBarrier", "v()"},
    {"glTextureBuffer", "v(III)"},
    {"glTextureParameterf", "v(IIf)"},
    {"glTextureParameteri", "v(IIi)"},
    {"glTextureParameteriv", "v(IIp)"},
    {"glTextureSubImage1D", "v(IiiiIIp)"},
    {"glTextureSubImage2D", "v(IiiiiiIIp)"},
    {"glTextureSubImage3D", "v(IiiiiiiiIIp)"},
    {"glTextureView", "v(IIIIIIII)"},
    {"glUniform1d", "v(id)"},
    {"glUniform1f", "v(if)"},
    {"glUniform1fv", "v(iip)"},
    {"glUniform1i", "v(ii)"},
    {"glUniform1iv", "v(iip)"},
    {"glUniform1ui", "v(iI)"},
    {"glUniform2d", "v(idd)"},
    {"glUniform2f", "v(iff)"},
    {"glUniform2fv", "v(iip)"},
    {"glUniform2i", "v(iii)"},
    {"glUniform2iv", "v(iip)"},
    {"glUniform3d", "v(iddd)"},
    {"glUniform3f", "v(ifff)"},
    {"glUniform3fv", "v(iip)"},
    {"glUniform3i", "v(iiii)"},
    {"glUniform3iv", "v(iip)"},
    {"glUniform4d", "v(idddd)"},
    {"glUniform4f", "v(iffff)"},
    {"glUniform4fv", "v(iip)"},
    {"glUniform4i", "v(iiiii)"},
    {"glUniform4iv", "v(iip)"},
    {"glUniformBlockBinding", "v(III)"},
    {"glUniformMatrix3fv", "v(iiCp)"},
    {"glUniformMatrix4fv", "v(iiCp)"},
    {"glUnmapBuffer", "C(I)"},
    {"glUnmapNamedBuffer", "C(I)"},
    {"glUseProgram", "v(I)"},
    {"glValidateProgram", "v(I)"},
    {"glVertexAttrib1d", "v(Id)"},
    {"glVertexAttrib1f", "v(If)"},
    {"glVertexAttrib2d", "v(Idd)"},
    {"glVertexAttrib2f", "v(Iff)"},
    {"glVertexAttrib3d", "v(Iddd)"},
    {"glVertexAttrib3f", "v(Ifff)"},
    {"glVertexAttrib4d", "v(Idddd)"},
    {"glVertexAttrib4f", "v(Iffff)"},
    {"glVertexAttrib4fv", "v(Ip)"},
    {"glVertexAttribBinding", "v(II)"},
    {"glVertexAttribDivisor", "v(II)"},
    {"glVertexAttribFormat", "v(IiICI)"},
    {"glVertexAttribIFormat", "v(IiII)"},
    {"glVertexAttribIPointer", "v(IiIip)"},
    {"glVertexAttribL1d", "v(Id)"},
    {"glVertexAttribL2d", "v(Idd)"},
    {"glVertexAttribL3d", "v(Iddd)"},
    {"glVertexAttribL4d", "v(Idddd)"},
    {"glVertexAttribLFormat", "v(IiII)"},
    {"glVertexAttribPointer", "v(IiICip)"},
    {"glVertexBindingDivisor", "v(II)"},
    {"glViewportArrayv", "v(Iip)"},
    {"glViewportIndexedf", "v(Iffff)"},
    {"glWaitSync", "v(pIl)"},
    {"wglChoosePixelFormatARB", "i(pppIpp)"},
    {"wglCreateContextAttribsARB", "p(ppp)"},
    {"wglGetExtensionsStringARB", "p(p)"},
    {"wglGetExtensionsStringEXT", "p()"},
    {"wglGetPixelFormatAttribivARB", "i(piiIpp)"},
    {"wglGetSwapIntervalEXT", "i()"},
    {"wglSwapIntervalEXT", "i(i)"},
};

constexpr bool entry_less(const Entry& a, const Entry& b) {
    return std::string_view(a.name) < std::string_view(b.name);
}
static_assert(std::is_sorted(std::begin(kBuiltin), std::end(kBuiltin), entry_less), "kBuiltin must be sorted");
static_assert(std::is_sorted(std::begin(kOpenGl), std::end(kOpenGl), entry_less), "kOpenGl must be sorted");

const char* find(const Entry* begin, const Entry* end, std::string_view name) noexcept {
    const auto* it = std::lower_bound(begin, end, name, [](const Entry& e, std::string_view key) {
        return std::string_view(e.name) < key;
    });
    if (it != end && std::string_view(it->name) == name) return it->sig;
    return nullptr;
}

} // namespace

const char* lookup_signature_text(std::string_view name) noexcept {
    if (const char* sig = find(std::begin(kBuiltin), std::end(kBuiltin), name)) return sig;
    if (name.size() > 2 && (name[0] == 'g' || name[0] == 'w'))
        if (const char* sig = find(std::begin(kOpenGl), std::end(kOpenGl), name)) return sig;
    return find_generated(name);
}

const Signature* lookup_signature(std::string_view name) {
    const char* text = lookup_signature_text(name);
    if (text == nullptr) return unknown_signature();
    const Signature* sig = intern_signature(text);
    return sig ? sig : unknown_signature();
}

std::size_t generated_signature_count() noexcept { return kGeneratedCount; }
std::size_t opengl_signature_count() noexcept { return std::size(kOpenGl); }
const char* opengl_signature_name(std::size_t i) noexcept { return i < std::size(kOpenGl) ? kOpenGl[i].name : nullptr; }

} // namespace transmute::fx::abi
