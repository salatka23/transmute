#include "win64/graphics/gl_core.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/vm.hpp"

// Only the core-profile header: this translation unit never calls a
// fixed-function entry point.
#define GL_SILENCE_DEPRECATION
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "win64/graphics/gl_core_imports.hpp"

namespace transmute::win64::glcore {

// Per share group: buffer objects and sync objects are shared names.
struct Mapping {
    Va allocation{}, guest{};   // guest shadow; guest is 64-byte congruent with offset
    std::size_t capacity{};
    void* host{};
    GLintptr offset{};
    GLsizeiptr length{};
    GLbitfield access{};
    bool mapped{};
};
struct Shared {
    std::map<GLuint,Mapping> buffers;
    std::map<Va,GLsync> syncs;
    Va next_sync{0x10};
};

State::State(State* share)
    : shared(share ? share->shared : std::make_shared<Shared>()) {}

namespace {

using Name = std::string_view;

struct Args;
using Thunk = Va(*)(Args&,void*);
struct Entry {
    Name name;
    Thunk thunk;
};

// Guest pointer translation for one call. Inputs and outputs are checked
// over their full extent. With flat guest memory an accessible range is
// handed to the host directly; otherwise it is staged through Memory.
struct Args {
    Call& c;
    State& state;
    Host& host;
    FlatView flat;
    std::deque<std::vector<std::byte>> scratch;
    struct Writeback { Va address; const std::byte* data; std::size_t size; };
    std::vector<Writeback> writebacks;

    Args(Call& c, State& state, Host& host) : c(c), state(state), host(host), flat(c.memory.flat()) {}

    template<class T> T integer(unsigned i) const { return T(c.arg(i)); }
    template<class T> T fp(unsigned i) const { return c.fp<T>(i); }

    bool direct(Va address, std::size_t size, std::uint8_t need) const {
        if (!flat.base || !flat.table || address >= flat_span || size > flat_span - address) return false;
        const auto last = (address + (size ? size : 1) - 1) / page_size;
        for (auto page = address / page_size; page <= last; ++page)
            if ((flat.table[page] & need) != need) return false;
        return true;
    }

    std::byte* stage(std::size_t size) {
        auto& block = scratch.emplace_back(std::max<std::size_t>(size,1));
        return block.data();
    }

    template<class T> const T* input(unsigned i, std::size_t count) {
        const auto address = c.arg(i);
        if (!address) return nullptr;
        const auto size = count * sizeof(std::conditional_t<std::is_void_v<T>,std::uint8_t,T>);
        if (direct(address,size,fast_read)) return reinterpret_cast<const T*>(flat.base + address);
        auto* data = stage(size);
        if (size) c.memory.read(address,data,size);
        return reinterpret_cast<const T*>(data);
    }

    template<class T> T* output(unsigned i, std::size_t count) {
        const auto address = c.arg(i);
        if (!address) return nullptr;
        const auto size = count * sizeof(T);
        if (direct(address,size,fast_read|fast_write)) return reinterpret_cast<T*>(flat.base + address);
        if (size) c.memory.check_write(address,size);
        auto* data = stage(size);
        writebacks.push_back({address,data,size});
        return reinterpret_cast<T*>(data);
    }

    // The host writes into a generously sized zeroed buffer. Only the
    // number of values the parameter defines is copied to the guest.
    template<class T> T* query(unsigned i, GLenum pname) {
        const auto address = c.arg(i);
        if (!address) return nullptr;
        const auto count = parameter_count(pname);
        const auto size = count * sizeof(T);
        c.memory.check_write(address,size);
        auto* data = stage(std::max<std::size_t>(count,64) * sizeof(T));
        writebacks.push_back({address,data,size});
        return reinterpret_cast<T*>(data);
    }

    const GLchar* string(unsigned i) {
        const auto address = c.arg(i);
        if (!address) return nullptr;
        auto text = read_string(address,1u<<20);
        auto* data = stage(text.size()+1);
        std::memcpy(data,text.c_str(),text.size()+1);
        return reinterpret_cast<const GLchar*>(data);
    }

    std::string read_string(Va address, std::size_t limit) const {
        std::string text;
        std::array<char,256> chunk;
        while (text.size() < limit) {
            // Never read past the page that holds the terminator.
            const auto room = std::min<std::size_t>(chunk.size(), page_size - (address % page_size));
            c.memory.read(address,chunk.data(),room);
            const auto end = std::find(chunk.begin(),chunk.begin()+room,'\0');
            text.append(chunk.begin(),end);
            if (end != chunk.begin()+room) return text;
            address += room;
        }
        throw std::runtime_error("unterminated OpenGL string");
    }

    // Core profile: vertex, index and indirect "pointers" are offsets into
    // bound buffer objects. They are never dereferenced on the guest side.
    const void* attribute(unsigned i) const { return reinterpret_cast<const void*>(c.arg(i)); }
    const void* elements(unsigned i, GLsizei, GLenum) const { return reinterpret_cast<const void*>(c.arg(i)); }

    const void* unpack(unsigned i, std::size_t bytes) {
        GLint buffer{};
        glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING,&buffer);
        if (buffer) return reinterpret_cast<const void*>(c.arg(i));
        return input<std::uint8_t>(i,bytes);
    }
    void* pack(unsigned i, std::size_t bytes) {
        GLint buffer{};
        glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING,&buffer);
        if (buffer) return reinterpret_cast<void*>(c.arg(i));
        return output<std::uint8_t>(i,bytes);
    }

    GLsync sync(unsigned i) const {
        const auto handle = c.arg(i);
        const auto it = state.shared->syncs.find(handle);
        return it == state.shared->syncs.end() ? reinterpret_cast<GLsync>(~std::uintptr_t{0}) : it->second;
    }

    static std::size_t parameter_count(GLenum pname);
    static std::size_t image_bytes(GLenum format, GLenum type, GLsizei width, GLsizei height,
                                   GLsizei depth, bool pack);

    void finish() {
        for (const auto& w : writebacks) if (w.size) c.memory.write(w.address,w.data,w.size);
    }
};

std::size_t Args::parameter_count(GLenum pname) {
    switch (pname) {
    case GL_VIEWPORT: case GL_SCISSOR_BOX: case GL_COLOR_CLEAR_VALUE: case GL_COLOR_WRITEMASK:
    case GL_BLEND_COLOR: case GL_TEXTURE_BORDER_COLOR: case GL_TEXTURE_SWIZZLE_RGBA:
    case GL_PATCH_DEFAULT_OUTER_LEVEL:
        return 4;
    case GL_DEPTH_RANGE: case GL_MAX_VIEWPORT_DIMS: case GL_ALIASED_LINE_WIDTH_RANGE:
    case GL_SMOOTH_LINE_WIDTH_RANGE: case GL_POINT_SIZE_RANGE: case GL_VIEWPORT_BOUNDS_RANGE:
    case GL_POLYGON_MODE: case GL_PATCH_DEFAULT_INNER_LEVEL: case GL_SAMPLE_POSITION:
        return 2;
    case GL_COMPRESSED_TEXTURE_FORMATS: case GL_PROGRAM_BINARY_FORMATS: case GL_SHADER_BINARY_FORMATS: {
        const auto counter = pname == GL_COMPRESSED_TEXTURE_FORMATS ? GL_NUM_COMPRESSED_TEXTURE_FORMATS :
            pname == GL_PROGRAM_BINARY_FORMATS ? GL_NUM_PROGRAM_BINARY_FORMATS : GL_NUM_SHADER_BINARY_FORMATS;
        GLint n{};
        glGetIntegerv(counter,&n);
        return std::size_t(std::clamp(n,0,4096));
    }
    default:
        return 1;
    }
}

std::size_t Args::image_bytes(GLenum format, GLenum type, GLsizei width, GLsizei height,
                              GLsizei depth, bool pack) {
    if (width <= 0 || height <= 0 || depth <= 0) return 0;
    unsigned components{};
    switch (format) {
    case GL_RED: case GL_GREEN: case GL_BLUE: case GL_RED_INTEGER: case GL_GREEN_INTEGER:
    case GL_BLUE_INTEGER: case GL_DEPTH_COMPONENT: case GL_STENCIL_INDEX: components = 1; break;
    case GL_RG: case GL_RG_INTEGER: case GL_DEPTH_STENCIL: components = 2; break;
    case GL_RGB: case GL_BGR: case GL_RGB_INTEGER: case GL_BGR_INTEGER: components = 3; break;
    case GL_RGBA: case GL_BGRA: case GL_RGBA_INTEGER: case GL_BGRA_INTEGER: components = 4; break;
    default: return 0; // the host rejects the enumerant without reading
    }
    std::size_t unit{}, pixel{};
    switch (type) {
    case GL_UNSIGNED_BYTE: case GL_BYTE: unit = 1; pixel = components; break;
    case GL_UNSIGNED_SHORT: case GL_SHORT: case GL_HALF_FLOAT: unit = 2; pixel = 2*components; break;
    case GL_UNSIGNED_INT: case GL_INT: case GL_FLOAT: unit = 4; pixel = 4*components; break;
    case GL_UNSIGNED_BYTE_3_3_2: case GL_UNSIGNED_BYTE_2_3_3_REV: unit = pixel = 1; break;
    case GL_UNSIGNED_SHORT_5_6_5: case GL_UNSIGNED_SHORT_5_6_5_REV: case GL_UNSIGNED_SHORT_4_4_4_4:
    case GL_UNSIGNED_SHORT_4_4_4_4_REV: case GL_UNSIGNED_SHORT_5_5_5_1: case GL_UNSIGNED_SHORT_1_5_5_5_REV:
        unit = pixel = 2; break;
    case GL_UNSIGNED_INT_8_8_8_8: case GL_UNSIGNED_INT_8_8_8_8_REV: case GL_UNSIGNED_INT_10_10_10_2:
    case GL_UNSIGNED_INT_2_10_10_10_REV: case GL_UNSIGNED_INT_10F_11F_11F_REV:
    case GL_UNSIGNED_INT_5_9_9_9_REV: case GL_UNSIGNED_INT_24_8:
        unit = pixel = 4; break;
    case GL_FLOAT_32_UNSIGNED_INT_24_8_REV: unit = pixel = 8; break;
    default: return 0;
    }
    GLint row{}, rows{}, skip_pixels{}, skip_rows{}, skip_images{}, alignment{4}, image_height{};
    glGetIntegerv(pack ? GL_PACK_ROW_LENGTH : GL_UNPACK_ROW_LENGTH,&row);
    glGetIntegerv(pack ? GL_PACK_SKIP_PIXELS : GL_UNPACK_SKIP_PIXELS,&skip_pixels);
    glGetIntegerv(pack ? GL_PACK_SKIP_ROWS : GL_UNPACK_SKIP_ROWS,&skip_rows);
    glGetIntegerv(pack ? GL_PACK_ALIGNMENT : GL_UNPACK_ALIGNMENT,&alignment);
    glGetIntegerv(pack ? GL_PACK_IMAGE_HEIGHT : GL_UNPACK_IMAGE_HEIGHT,&image_height);
    glGetIntegerv(pack ? GL_PACK_SKIP_IMAGES : GL_UNPACK_SKIP_IMAGES,&skip_images);
    rows = image_height > 0 ? image_height : height;
    const std::size_t length = row > 0 ? std::size_t(row) : std::size_t(width);
    std::size_t stride = length * pixel;
    if (alignment > 0 && unit < std::size_t(alignment))
        stride = (stride + alignment - 1) / alignment * alignment;
    const std::size_t image = stride * std::size_t(rows);
    return image * (std::size_t(std::max(skip_images,0)) + std::size_t(depth) - 1) +
           stride * (std::size_t(std::max(skip_rows,0)) + std::size_t(height) - 1) +
           pixel * (std::size_t(std::max(skip_pixels,0)) + std::size_t(width));
}

const Entry generated[] = {
#define GL_CORE_ENTRIES
#include "gl_core_table.inc"
#undef GL_CORE_ENTRIES
};
constexpr Name handwritten_names[] = {
#define GL_CORE_HANDWRITTEN
#include "gl_core_table.inc"
#undef GL_CORE_HANDWRITTEN
};
constexpr Name export_names[] = {
#define GL_CORE_EXPORTS
#include "gl_core_table.inc"
#undef GL_CORE_EXPORTS
};

void* host_symbol(Name name) {
    static void* library = dlopen("/System/Library/Frameworks/OpenGL.framework/OpenGL", RTLD_LAZY | RTLD_LOCAL);
    if (!library) return nullptr;
    return dlsym(library,std::string(name).c_str());
}

GLenum binding_of(GLenum target) {
    switch (target) {
    case GL_ARRAY_BUFFER: return GL_ARRAY_BUFFER_BINDING;
    case GL_ELEMENT_ARRAY_BUFFER: return GL_ELEMENT_ARRAY_BUFFER_BINDING;
    case GL_PIXEL_PACK_BUFFER: return GL_PIXEL_PACK_BUFFER_BINDING;
    case GL_PIXEL_UNPACK_BUFFER: return GL_PIXEL_UNPACK_BUFFER_BINDING;
    case GL_UNIFORM_BUFFER: return GL_UNIFORM_BUFFER_BINDING;
    case GL_TEXTURE_BUFFER: return GL_TEXTURE_BINDING_BUFFER;
    case GL_TRANSFORM_FEEDBACK_BUFFER: return GL_TRANSFORM_FEEDBACK_BUFFER_BINDING;
    case GL_COPY_READ_BUFFER: return GL_COPY_READ_BUFFER;
    case GL_COPY_WRITE_BUFFER: return GL_COPY_WRITE_BUFFER;
    case GL_DRAW_INDIRECT_BUFFER: return GL_DRAW_INDIRECT_BUFFER_BINDING;
    default: return 0;
    }
}

GLuint bound_buffer(GLenum target) {
    const auto binding = binding_of(target);
    if (!binding) return 0;
    GLint name{};
    glGetIntegerv(binding,&name);
    return GLuint(name);
}

Va reject(State& s, GLenum error) {
    if (!s.error) s.error = error;
    return 0;
}

// Default-framebuffer color buffer names map to the private attachment.
GLenum color_buffer(GLenum buffer) {
    switch (buffer) {
    case GL_BACK: case GL_BACK_LEFT: case GL_FRONT: case GL_FRONT_LEFT: case GL_LEFT:
    case GL_FRONT_AND_BACK:
        return GL_COLOR_ATTACHMENT0;
    case GL_NONE: return GL_NONE;
    default: return GL_INVALID_ENUM;
    }
}

void bind_draw(State& s) {
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s.draw_binding ? s.draw_binding : s.framebuffer);
}
void bind_read(State& s) {
    glBindFramebuffer(GL_READ_FRAMEBUFFER, s.read_binding ? s.read_binding : s.framebuffer);
}

GLuint target_binding(State& s, GLenum target) {
    return target == GL_READ_FRAMEBUFFER ? s.read_binding : s.draw_binding;
}

unsigned uniform_components(GLenum type) {
    switch (type) {
    case GL_FLOAT_VEC2: case GL_INT_VEC2: case GL_UNSIGNED_INT_VEC2: case GL_BOOL_VEC2: case GL_DOUBLE_VEC2: return 2;
    case GL_FLOAT_VEC3: case GL_INT_VEC3: case GL_UNSIGNED_INT_VEC3: case GL_BOOL_VEC3: case GL_DOUBLE_VEC3: return 3;
    case GL_FLOAT_VEC4: case GL_INT_VEC4: case GL_UNSIGNED_INT_VEC4: case GL_BOOL_VEC4: case GL_DOUBLE_VEC4:
    case GL_FLOAT_MAT2: case GL_DOUBLE_MAT2: return 4;
    case GL_FLOAT_MAT2x3: case GL_FLOAT_MAT3x2: case GL_DOUBLE_MAT2x3: case GL_DOUBLE_MAT3x2: return 6;
    case GL_FLOAT_MAT2x4: case GL_FLOAT_MAT4x2: case GL_DOUBLE_MAT2x4: case GL_DOUBLE_MAT4x2: return 8;
    case GL_FLOAT_MAT3: case GL_DOUBLE_MAT3: return 9;
    case GL_FLOAT_MAT3x4: case GL_FLOAT_MAT4x3: case GL_DOUBLE_MAT3x4: case GL_DOUBLE_MAT4x3: return 12;
    case GL_FLOAT_MAT4: case GL_DOUBLE_MAT4: return 16;
    default: return 1;
    }
}

// Components of the active uniform at a location, or 0 if none.
unsigned components_at(GLuint program, GLint location) {
    GLint count{}, longest{};
    glGetProgramiv(program,GL_ACTIVE_UNIFORMS,&count);
    glGetProgramiv(program,GL_ACTIVE_UNIFORM_MAX_LENGTH,&longest);
    std::vector<GLchar> name(std::max(longest,1)+16);
    for (GLint i = 0; i < count; ++i) {
        GLint size{};
        GLenum type{};
        glGetActiveUniform(program,GLuint(i),GLsizei(name.size()),nullptr,&size,&type,name.data());
        const auto base = glGetUniformLocation(program,name.data());
        if (base < 0) continue;
        if (location >= base && location < base + std::max(size,1)) return uniform_components(type);
    }
    return 0;
}

std::vector<std::string> strings_at(Args& a, unsigned index, GLsizei count, const GLint* lengths) {
    std::vector<std::string> result;
    if (count < 0 || count > 65536) return result;
    const auto* pointers = a.input<Va>(index,std::size_t(count));
    for (GLsizei i = 0; i < count; ++i) {
        const auto address = pointers[i];
        if (lengths && lengths[i] >= 0) {
            std::string text(std::size_t(lengths[i]),'\0');
            if (lengths[i]) a.c.memory.read(address,text.data(),text.size());
            result.push_back(std::move(text));
        } else {
            result.push_back(a.read_string(address,64u<<20));
        }
    }
    return result;
}

Mapping* mapping(State& s, GLenum target) {
    const auto buffer = bound_buffer(target);
    if (!buffer) return nullptr;
    auto it = s.shared->buffers.find(buffer);
    return it == s.shared->buffers.end() ? nullptr : &it->second;
}

void drop_shadow(Host& host, Mapping& m) {
    if (m.allocation) host.vm.release(m.allocation);
    m = {};
}

Va map_range(Args& a, GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access) {
    auto& s = a.state;
    const auto buffer = bound_buffer(target);
    void* host = glMapBufferRange(target,offset,length,access);
    if (!host) return 0; // the host recorded the GL error
    auto& m = s.shared->buffers[buffer];
    const std::size_t need = std::size_t(length) + 64;
    if (!m.allocation || m.capacity < need) {
        if (m.allocation) a.host.vm.release(m.allocation);
        m.allocation = a.host.vm.allocate(need);
        m.capacity = m.allocation ? need : 0;
        if (!m.allocation) {
            glUnmapBuffer(target);
            return reject(s,GL_OUT_OF_MEMORY);
        }
    }
    // GL_MIN_MAP_BUFFER_ALIGNMENT: pointer - offset is 64-byte aligned.
    m.guest = m.allocation + ((Va(offset) - m.allocation) & 63);
    m.host = host;
    m.offset = offset;
    m.length = length;
    m.access = access;
    m.mapped = true;
    const bool keep = !(access & (GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT));
    if ((access & GL_MAP_READ_BIT) || keep) a.c.memory.write(m.guest,host,std::size_t(length));
    return m.guest;
}

void flush_range(Args& a, Mapping& m, GLintptr offset, GLsizeiptr length) {
    if (!m.mapped || !(m.access & GL_MAP_WRITE_BIT) || length <= 0) return;
    if (offset < 0 || offset > m.length || length > m.length - offset) return;
    a.c.memory.read(m.guest + Va(offset),static_cast<std::byte*>(m.host) + offset,std::size_t(length));
}

template<class T>
Va get_values(Args& a, unsigned out, GLenum pname, void (*query)(GLenum,T*)) {
    auto& s = a.state;
    auto* values = a.query<T>(out,pname);
    if (!values) return reject(s,GL_INVALID_VALUE);
    query(pname,values);
    auto set = [&](GLint value) { values[0] = T(value); };
    switch (pname) {
    case GL_DRAW_FRAMEBUFFER_BINDING: set(GLint(s.draw_binding)); break;
    case GL_READ_FRAMEBUFFER_BINDING: set(GLint(s.read_binding)); break;
    case GL_DOUBLEBUFFER: set(1); break;
    case GL_DRAW_BUFFER: case GL_DRAW_BUFFER0:
        if (!s.draw_binding && GLenum(values[0]) == GL_COLOR_ATTACHMENT0) set(GL_BACK);
        break;
    case GL_READ_BUFFER:
        if (!s.read_binding && GLenum(values[0]) == GL_COLOR_ATTACHMENT0) set(GL_BACK);
        break;
    default: break;
    }
    return 0;
}

template<class T>
Va get_indexed(Args& a, GLenum target, GLuint index, void (*query)(GLenum,GLuint,T*)) {
    auto* values = a.query<T>(2,target);
    if (!values) return reject(a.state,GL_INVALID_VALUE);
    query(target,index,values);
    return 0;
}

Va get_uniform(Args& a, GLuint program, GLint location, std::size_t unit, void (*query)(GLuint,GLint,void*)) {
    const auto components = components_at(program,location);
    if (!components) {
        // Let the host report the error for an invalid program or location.
        std::array<std::byte,128> sink{};
        query(program,location,sink.data());
        return 0;
    }
    auto* values = a.output<std::byte>(2,components*unit);
    if (!values) return reject(a.state,GL_INVALID_VALUE);
    std::array<std::byte,16*8> data{};
    query(program,location,data.data());
    std::memcpy(values,data.data(),components*unit);
    return 0;
}

Va handwritten(Name name, Args& a, Host& host) {
    auto& s = a.state;
    auto& c = a.c;
    auto e = [&](unsigned i) { return GLenum(c.arg(i)); };
    auto u = [&](unsigned i) { return GLuint(c.arg(i)); };
    auto n = [&](unsigned i) { return GLint(c.arg(i)); };
    if (name == "glGetError") {
        if (s.error) return std::exchange(s.error,0u);
        return glGetError();
    }
    if (name == "glGetString") {
        const auto key = e(0);
        if (key != GL_VENDOR && key != GL_RENDERER && key != GL_VERSION && key != GL_SHADING_LANGUAGE_VERSION)
            return reject(s,GL_INVALID_ENUM);
        const auto* text = reinterpret_cast<const char*>(glGetString(key));
        return text ? host.string(c,text) : 0;
    }
    if (name == "glGetStringi") {
        const auto* text = reinterpret_cast<const char*>(glGetStringi(e(0),u(1)));
        if (!text) return 0;
        return host.string(c,text);
    }
    if (name == "glGetIntegerv") return get_values<GLint>(a,1,e(0),glGetIntegerv);
    if (name == "glGetFloatv") return get_values<GLfloat>(a,1,e(0),glGetFloatv);
    if (name == "glGetDoublev") return get_values<GLdouble>(a,1,e(0),glGetDoublev);
    if (name == "glGetBooleanv") return get_values<GLboolean>(a,1,e(0),glGetBooleanv);
    if (name == "glGetInteger64v") return get_values<GLint64>(a,1,e(0),glGetInteger64v);
    if (name == "glGetIntegeri_v") return get_indexed<GLint>(a,e(0),u(1),glGetIntegeri_v);
    if (name == "glGetBooleani_v") return get_indexed<GLboolean>(a,e(0),u(1),glGetBooleani_v);
    if (name == "glGetFloati_v") return get_indexed<GLfloat>(a,e(0),u(1),glGetFloati_v);
    if (name == "glGetDoublei_v") return get_indexed<GLdouble>(a,e(0),u(1),glGetDoublei_v);
    if (name == "glGetInteger64i_v") return get_indexed<GLint64>(a,e(0),u(1),glGetInteger64i_v);
    if (name == "glBindFramebuffer") {
        const auto target = e(0), fb = u(1);
        if (target != GL_FRAMEBUFFER && target != GL_DRAW_FRAMEBUFFER && target != GL_READ_FRAMEBUFFER)
            return reject(s,GL_INVALID_ENUM);
        if (fb == s.framebuffer && fb) return reject(s,GL_INVALID_OPERATION);
        // A name that was never generated leaves the binding unchanged and
        // records GL_INVALID_OPERATION in the host context.
        glBindFramebuffer(target,fb ? fb : s.framebuffer);
        GLint now{};
        glGetIntegerv(target == GL_READ_FRAMEBUFFER ? GL_READ_FRAMEBUFFER_BINDING : GL_DRAW_FRAMEBUFFER_BINDING,&now);
        if (GLuint(now) != (fb ? fb : s.framebuffer)) return 0;
        if (target != GL_READ_FRAMEBUFFER) s.draw_binding = fb;
        if (target != GL_DRAW_FRAMEBUFFER) s.read_binding = fb;
        return 0;
    }
    if (name == "glDeleteFramebuffers") {
        const auto count = n(0);
        if (count < 0) return reject(s,GL_INVALID_VALUE);
        const auto* names = a.input<GLuint>(1,std::size_t(count));
        if (!names) return 0;
        std::vector<GLuint> list;
        for (GLsizei i = 0; i < count; ++i) {
            if (!names[i] || names[i] == s.framebuffer) continue;
            list.push_back(names[i]);
            if (s.draw_binding == names[i]) s.draw_binding = 0;
            if (s.read_binding == names[i]) s.read_binding = 0;
        }
        glDeleteFramebuffers(GLsizei(list.size()),list.data());
        bind_draw(s);
        bind_read(s);
        return 0;
    }
    if (name == "glIsFramebuffer") return u(0) != s.framebuffer && glIsFramebuffer(u(0));
    if (name == "glDrawBuffer" || name == "glReadBuffer") {
        const bool read = name == "glReadBuffer";
        auto buffer = e(0);
        if (!(read ? s.read_binding : s.draw_binding)) {
            buffer = color_buffer(buffer);
            if (buffer == GL_INVALID_ENUM) return reject(s,GL_INVALID_OPERATION);
        }
        if (read) glReadBuffer(buffer);
        else glDrawBuffer(buffer);
        return 0;
    }
    if (name == "glDrawBuffers") {
        const auto count = n(0);
        if (count < 0) return reject(s,GL_INVALID_VALUE);
        const auto* buffers = a.input<GLenum>(1,std::size_t(count));
        if (s.draw_binding || !buffers) {
            glDrawBuffers(count,buffers);
            return 0;
        }
        if (count != 1) return reject(s,GL_INVALID_OPERATION);
        const auto buffer = buffers[0] == GL_NONE ? GL_NONE : buffers[0] == GL_BACK_LEFT || buffers[0] == GL_BACK
            ? GLenum(GL_COLOR_ATTACHMENT0) : GLenum(GL_INVALID_ENUM);
        if (buffer == GL_INVALID_ENUM) return reject(s,GL_INVALID_OPERATION);
        glDrawBuffers(1,&buffer);
        return 0;
    }
    if (name == "glGetFramebufferAttachmentParameteriv") {
        const auto target = e(0), pname = e(2);
        auto attachment = e(1);
        auto* values = a.output<GLint>(3,1);
        if (!values) return reject(s,GL_INVALID_VALUE);
        const auto fbo_target = target == GL_FRAMEBUFFER ? GL_DRAW_FRAMEBUFFER : target;
        if (target_binding(s,fbo_target)) {
            glGetFramebufferAttachmentParameteriv(target,attachment,pname,values);
            return 0;
        }
        switch (attachment) {
        case GL_FRONT_LEFT: case GL_BACK_LEFT: case GL_FRONT: case GL_BACK: case GL_LEFT:
            attachment = GL_COLOR_ATTACHMENT0; break;
        case GL_DEPTH: attachment = GL_DEPTH_ATTACHMENT; break;
        case GL_STENCIL: attachment = GL_STENCIL_ATTACHMENT; break;
        default: return reject(s,GL_INVALID_OPERATION);
        }
        if (pname == GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE) { *values = GL_FRAMEBUFFER_DEFAULT; return 0; }
        if (pname == GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME) return reject(s,GL_INVALID_ENUM);
        glGetFramebufferAttachmentParameteriv(target,attachment,pname,values);
        return 0;
    }
    if (name == "glMapBufferRange") return map_range(a,e(0),GLintptr(c.arg(1)),GLsizeiptr(c.arg(2)),GLbitfield(c.arg(3)));
    if (name == "glMapBuffer") {
        const auto target = e(0), access = e(1);
        GLint size{};
        if (!bound_buffer(target)) return reject(s,GL_INVALID_OPERATION);
        glGetBufferParameteriv(target,GL_BUFFER_SIZE,&size);
        GLbitfield bits{};
        if (access == GL_READ_ONLY) bits = GL_MAP_READ_BIT;
        else if (access == GL_WRITE_ONLY) bits = GL_MAP_WRITE_BIT;
        else if (access == GL_READ_WRITE) bits = GL_MAP_READ_BIT | GL_MAP_WRITE_BIT;
        else return reject(s,GL_INVALID_ENUM);
        if (!size) return reject(s,GL_INVALID_OPERATION);
        return map_range(a,target,0,size,bits);
    }
    if (name == "glFlushMappedBufferRange") {
        auto* m = mapping(s,e(0));
        if (m && m->mapped && (m->access & GL_MAP_FLUSH_EXPLICIT_BIT))
            flush_range(a,*m,GLintptr(c.arg(1)),GLsizeiptr(c.arg(2)));
        glFlushMappedBufferRange(e(0),GLintptr(c.arg(1)),GLsizeiptr(c.arg(2)));
        return 0;
    }
    if (name == "glUnmapBuffer") {
        auto* m = mapping(s,e(0));
        if (m && m->mapped && !(m->access & GL_MAP_FLUSH_EXPLICIT_BIT)) flush_range(a,*m,0,m->length);
        if (m) { m->mapped = false; m->host = nullptr; }
        return glUnmapBuffer(e(0));
    }
    if (name == "glGetBufferPointerv") {
        auto* out = a.output<Va>(2,1);
        if (!out) return reject(s,GL_INVALID_VALUE);
        if (e(1) != GL_BUFFER_MAP_POINTER) return reject(s,GL_INVALID_ENUM);
        if (!bound_buffer(e(0))) return reject(s,GL_INVALID_OPERATION);
        auto* m = mapping(s,e(0));
        *out = m && m->mapped ? m->guest : 0;
        return 0;
    }
    if (name == "glBufferData") {
        const auto size = GLsizeiptr(c.arg(1));
        if (auto* m = mapping(s,e(0))) { m->mapped = false; m->host = nullptr; }
        glBufferData(e(0),size,a.input<std::uint8_t>(2,size > 0 ? std::size_t(size) : 0),e(3));
        return 0;
    }
    if (name == "glDeleteBuffers") {
        const auto count = n(0);
        if (count < 0) return reject(s,GL_INVALID_VALUE);
        const auto* names = a.input<GLuint>(1,std::size_t(count));
        if (!names) return 0;
        for (GLsizei i = 0; i < count; ++i) {
            auto it = s.shared->buffers.find(names[i]);
            if (it == s.shared->buffers.end()) continue;
            drop_shadow(host,it->second);
            s.shared->buffers.erase(it);
        }
        glDeleteBuffers(count,names);
        return 0;
    }
    if (name == "glFenceSync") {
        auto* sync = glFenceSync(e(0),GLbitfield(c.arg(1)));
        if (!sync) return 0;
        const auto handle = s.shared->next_sync;
        s.shared->next_sync += 0x10;
        s.shared->syncs[handle] = sync;
        return handle;
    }
    if (name == "glIsSync") return s.shared->syncs.contains(c.arg(0));
    if (name == "glDeleteSync") {
        if (!c.arg(0)) return 0;
        auto it = s.shared->syncs.find(c.arg(0));
        if (it == s.shared->syncs.end()) return reject(s,GL_INVALID_VALUE);
        glDeleteSync(it->second);
        s.shared->syncs.erase(it);
        return 0;
    }
    if (name == "glClientWaitSync" || name == "glWaitSync" || name == "glGetSynciv") {
        auto it = s.shared->syncs.find(c.arg(0));
        if (it == s.shared->syncs.end()) return reject(s,GL_INVALID_VALUE);
        if (name == "glClientWaitSync") return glClientWaitSync(it->second,GLbitfield(c.arg(1)),GLuint64(c.arg(2)));
        if (name == "glWaitSync") { glWaitSync(it->second,GLbitfield(c.arg(1)),GLuint64(c.arg(2))); return 0; }
        const auto size = n(2);
        if (size < 0) return reject(s,GL_INVALID_VALUE);
        glGetSynciv(it->second,e(1),size,a.output<GLsizei>(3,1),a.output<GLint>(4,std::size_t(size)));
        return 0;
    }
    if (name == "glShaderSource") {
        const auto count = n(1);
        if (count < 0) return reject(s,GL_INVALID_VALUE);
        const auto* lengths = a.input<GLint>(3,std::size_t(count));
        const auto sources = strings_at(a,2,count,lengths);
        std::vector<const GLchar*> pointers;
        std::vector<GLint> sizes;
        for (const auto& text : sources) {
            pointers.push_back(text.data());
            sizes.push_back(GLint(text.size()));
        }
        glShaderSource(u(0),count,pointers.data(),sizes.data());
        return 0;
    }
    if (name == "glCreateShaderProgramv") {
        const auto count = n(1);
        if (count < 0) return reject(s,GL_INVALID_VALUE);
        const auto sources = strings_at(a,2,count,nullptr);
        std::vector<const GLchar*> pointers;
        for (const auto& text : sources) pointers.push_back(text.c_str());
        return glCreateShaderProgramv(e(0),count,pointers.data());
    }
    if (name == "glTransformFeedbackVaryings") {
        const auto count = n(1);
        if (count < 0) return reject(s,GL_INVALID_VALUE);
        const auto names = strings_at(a,2,count,nullptr);
        std::vector<const GLchar*> pointers;
        for (const auto& text : names) pointers.push_back(text.c_str());
        glTransformFeedbackVaryings(u(0),count,pointers.data(),e(3));
        return 0;
    }
    if (name == "glGetUniformIndices") {
        const auto count = n(1);
        if (count < 0) return reject(s,GL_INVALID_VALUE);
        const auto names = strings_at(a,2,count,nullptr);
        std::vector<const GLchar*> pointers;
        for (const auto& text : names) pointers.push_back(text.c_str());
        glGetUniformIndices(u(0),count,pointers.data(),a.output<GLuint>(3,std::size_t(count)));
        return 0;
    }
    if (name == "glGetActiveUniformBlockiv") {
        GLint count = 1;
        if (e(2) == GL_UNIFORM_BLOCK_ACTIVE_UNIFORM_INDICES)
            glGetActiveUniformBlockiv(u(0),u(1),GL_UNIFORM_BLOCK_ACTIVE_UNIFORMS,&count);
        std::vector<GLint> values(std::size_t(std::max(count,1)) + 16);
        glGetActiveUniformBlockiv(u(0),u(1),e(2),values.data());
        auto* out = a.output<GLint>(3,std::size_t(std::max(count,0)));
        if (out && count > 0) std::memcpy(out,values.data(),std::size_t(count)*sizeof(GLint));
        return 0;
    }
    if (name == "glGetUniformfv")
        return get_uniform(a,u(0),n(1),4,[](GLuint p,GLint l,void* v) { glGetUniformfv(p,l,static_cast<GLfloat*>(v)); });
    if (name == "glGetUniformiv")
        return get_uniform(a,u(0),n(1),4,[](GLuint p,GLint l,void* v) { glGetUniformiv(p,l,static_cast<GLint*>(v)); });
    if (name == "glGetUniformuiv")
        return get_uniform(a,u(0),n(1),4,[](GLuint p,GLint l,void* v) { glGetUniformuiv(p,l,static_cast<GLuint*>(v)); });
    if (name == "glGetUniformdv")
        return get_uniform(a,u(0),n(1),8,[](GLuint p,GLint l,void* v) { glGetUniformdv(p,l,static_cast<GLdouble*>(v)); });
    if (name == "glGetVertexAttribPointerv") {
        auto* out = a.output<Va>(2,1);
        if (!out) return reject(s,GL_INVALID_VALUE);
        void* value{};
        glGetVertexAttribPointerv(u(0),e(1),&value);
        *out = Va(reinterpret_cast<std::uintptr_t>(value));
        return 0;
    }
    if (name == "glMultiDrawElements" || name == "glMultiDrawElementsBaseVertex") {
        const bool base = name == "glMultiDrawElementsBaseVertex";
        const auto draws = n(4);
        if (draws < 0) return reject(s,GL_INVALID_VALUE);
        const auto* counts = a.input<GLsizei>(1,std::size_t(draws));
        const auto* offsets = a.input<Va>(3,std::size_t(draws));
        std::vector<const void*> indices;
        for (GLsizei i = 0; i < draws && offsets; ++i) indices.push_back(reinterpret_cast<const void*>(offsets[i]));
        if (base) glMultiDrawElementsBaseVertex(e(0),counts,e(2),indices.data(),draws,a.input<GLint>(5,std::size_t(draws)));
        else glMultiDrawElements(e(0),counts,e(2),indices.data(),draws);
        return 0;
    }
    if (name == "glDrawArraysIndirect") { glDrawArraysIndirect(e(0),reinterpret_cast<const void*>(c.arg(1))); return 0; }
    if (name == "glDrawElementsIndirect") {
        glDrawElementsIndirect(e(0),e(1),reinterpret_cast<const void*>(c.arg(2)));
        return 0;
    }
    if (name == "glReadPixels") {
        const auto w = GLsizei(c.arg(2)), h = GLsizei(c.arg(3));
        glReadPixels(GLint(c.arg(0)),GLint(c.arg(1)),w,h,e(4),e(5),a.pack(6,Args::image_bytes(e(4),e(5),w,h,1,true)));
        return 0;
    }
    if (name == "glGetTexImage") {
        const auto target = e(0);
        const auto level = n(1);
        GLint w{}, h{}, d{};
        glGetTexLevelParameteriv(target,level,GL_TEXTURE_WIDTH,&w);
        glGetTexLevelParameteriv(target,level,GL_TEXTURE_HEIGHT,&h);
        glGetTexLevelParameteriv(target,level,GL_TEXTURE_DEPTH,&d);
        glGetTexImage(target,level,e(2),e(3),a.pack(4,Args::image_bytes(e(2),e(3),w,h,d,true)));
        return 0;
    }
    if (name == "glGetCompressedTexImage") {
        GLint size{};
        glGetTexLevelParameteriv(e(0),n(1),GL_TEXTURE_COMPRESSED_IMAGE_SIZE,&size);
        glGetCompressedTexImage(e(0),n(1),a.pack(2,std::size_t(std::max(size,0))));
        return 0;
    }
    if (name == "glViewport") { glViewport(n(0),n(1),GLsizei(c.arg(2)),GLsizei(c.arg(3))); return 0; }
    if (name == "glScissor") { glScissor(n(0),n(1),GLsizei(c.arg(2)),GLsizei(c.arg(3))); return 0; }
    if (name == "glFinish") { glFinish(); return 0; }
    if (name == "glFlush") { glFlush(); return 0; }
    throw std::logic_error("unhandled core OpenGL command");
}

struct Table {
    std::unordered_map<Name,const Entry*> generated_entries;
    std::unordered_set<Name> handwritten_set, exports;
    std::unordered_map<Name,void*> symbols;
    Table() {
        for (const auto& entry : generated) generated_entries.emplace(entry.name,&entry);
        handwritten_set.insert(std::begin(handwritten_names),std::end(handwritten_names));
        exports.insert(std::begin(export_names),std::end(export_names));
        for (const auto& entry : generated) symbols.emplace(entry.name,host_symbol(entry.name));
        for (auto name : handwritten_names) symbols.emplace(name,host_symbol(name));
    }
};

const Table& table() {
    static const Table instance;
    return instance;
}

void attachments(State& s, unsigned width, unsigned height) {
    glGenRenderbuffers(1,&s.color);
    glBindRenderbuffer(GL_RENDERBUFFER,s.color);
    glRenderbufferStorage(GL_RENDERBUFFER,GL_RGBA8,GLsizei(width),GLsizei(height));
    glGenRenderbuffers(1,&s.depth);
    glBindRenderbuffer(GL_RENDERBUFFER,s.depth);
    glRenderbufferStorage(GL_RENDERBUFFER,GL_DEPTH24_STENCIL8,GLsizei(width),GLsizei(height));
    glBindFramebuffer(GL_FRAMEBUFFER,s.framebuffer);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_RENDERBUFFER,s.color);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_DEPTH_STENCIL_ATTACHMENT,GL_RENDERBUFFER,s.depth);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        throw std::runtime_error("CGL core profile could not allocate RGBA8 and D24S8 framebuffer");
    s.width = width;
    s.height = height;
    // Never expose previously allocated driver memory to a guest.
    GLboolean mask[4]{}, depth_mask{};
    GLint stencil_mask{};
    GLfloat clear[4]{};
    GLfloat depth_clear{};
    GLint stencil_clear{};
    const auto scissor = glIsEnabled(GL_SCISSOR_TEST);
    glGetBooleanv(GL_COLOR_WRITEMASK,mask);
    glGetBooleanv(GL_DEPTH_WRITEMASK,&depth_mask);
    glGetIntegerv(GL_STENCIL_WRITEMASK,&stencil_mask);
    glGetFloatv(GL_COLOR_CLEAR_VALUE,clear);
    glGetFloatv(GL_DEPTH_CLEAR_VALUE,&depth_clear);
    glGetIntegerv(GL_STENCIL_CLEAR_VALUE,&stencil_clear);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
    glDepthMask(GL_TRUE);
    glStencilMask(~GLuint{});
    glClearColor(0,0,0,0);
    glClearDepth(1);
    glClearStencil(0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    if (scissor) glEnable(GL_SCISSOR_TEST);
    glColorMask(mask[0],mask[1],mask[2],mask[3]);
    glDepthMask(depth_mask);
    glStencilMask(GLuint(stencil_mask));
    glClearColor(clear[0],clear[1],clear[2],clear[3]);
    glClearDepth(depth_clear);
    glClearStencil(stencil_clear);
}

} // namespace

bool known(Name name) {
    const auto& t = table();
    const auto it = t.symbols.find(name);
    return it != t.symbols.end() && it->second;
}

bool exported(Name name) { return table().exports.contains(name); }

void names(const std::function<void(Name)>& visit) {
    for (const auto& [name, symbol] : table().symbols) if (symbol) visit(name);
}

void create_default(State& s, unsigned width, unsigned height) {
    glGenFramebuffers(1,&s.framebuffer);
    attachments(s,std::max(width,1u),std::max(height,1u));
    glBindFramebuffer(GL_FRAMEBUFFER,s.framebuffer);
    glDrawBuffer(GL_COLOR_ATTACHMENT0);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glViewport(0,0,GLsizei(s.width),GLsizei(s.height));
    glScissor(0,0,GLsizei(s.width),GLsizei(s.height));
}

void resize(State& s, unsigned width, unsigned height) {
    width = std::max(width,1u);
    height = std::max(height,1u);
    if (!s.framebuffer || (width == s.width && height == s.height)) return;
    GLint renderbuffer{};
    glGetIntegerv(GL_RENDERBUFFER_BINDING,&renderbuffer);
    const GLuint old[]{s.color,s.depth};
    attachments(s,width,height);
    glDeleteRenderbuffers(2,old);
    glBindRenderbuffer(GL_RENDERBUFFER,GLuint(renderbuffer));
    bind_draw(s);
    bind_read(s);
}

void release(State& s, Host& host) {
    for (auto& [buffer, m] : s.shared->buffers)
        if (s.shared.use_count() == 1) drop_shadow(host,m);
    if (s.shared.use_count() == 1)
        for (auto& [handle, sync] : s.shared->syncs) glDeleteSync(sync);
    const GLuint renderbuffers[]{s.color,s.depth};
    if (s.color) glDeleteRenderbuffers(2,renderbuffers);
    if (s.framebuffer) glDeleteFramebuffers(1,&s.framebuffer);
    s.framebuffer = s.color = s.depth = 0;
}

std::vector<std::byte> read_default(State& s) {
    GLint read{}, pack{}, row{}, skip_rows{}, skip_pixels{}, alignment{}, buffer{};
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING,&read);
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING,&pack);
    glGetIntegerv(GL_PACK_ROW_LENGTH,&row);
    glGetIntegerv(GL_PACK_SKIP_ROWS,&skip_rows);
    glGetIntegerv(GL_PACK_SKIP_PIXELS,&skip_pixels);
    glGetIntegerv(GL_PACK_ALIGNMENT,&alignment);
    glBindFramebuffer(GL_READ_FRAMEBUFFER,s.framebuffer);
    glGetIntegerv(GL_READ_BUFFER,&buffer);
    glBindBuffer(GL_PIXEL_PACK_BUFFER,0);
    glPixelStorei(GL_PACK_ROW_LENGTH,0);
    glPixelStorei(GL_PACK_SKIP_ROWS,0);
    glPixelStorei(GL_PACK_SKIP_PIXELS,0);
    glPixelStorei(GL_PACK_ALIGNMENT,1);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    std::vector<std::byte> data(std::size_t(s.width) * s.height * 4);
    glReadPixels(0,0,GLsizei(s.width),GLsizei(s.height),GL_RGBA,GL_UNSIGNED_BYTE,data.data());
    glReadBuffer(GLenum(buffer));
    glPixelStorei(GL_PACK_ROW_LENGTH,row);
    glPixelStorei(GL_PACK_SKIP_ROWS,skip_rows);
    glPixelStorei(GL_PACK_SKIP_PIXELS,skip_pixels);
    glPixelStorei(GL_PACK_ALIGNMENT,alignment);
    glBindBuffer(GL_PIXEL_PACK_BUFFER,GLuint(pack));
    glBindFramebuffer(GL_READ_FRAMEBUFFER,GLuint(read));
    const auto stride = std::size_t(s.width) * 4;
    for (unsigned y = 0; y < s.height / 2; ++y) {
        auto* top = data.data() + y * stride;
        std::swap_ranges(top,top + stride,data.data() + (s.height - 1 - y) * stride);
    }
    return data;
}

Va call(Name name, Call& c, State& state, Host& host) {
    const auto& t = table();
    Args args(c,state,host);
    Va result{};
    if (auto it = t.generated_entries.find(name); it != t.generated_entries.end()) {
        auto* symbol = t.symbols.at(name);
        if (!symbol) return reject(state,GL_INVALID_OPERATION);
        result = it->second->thunk(args,symbol);
    } else if (t.handwritten_set.contains(name)) {
        result = handwritten(name,args,host);
    } else {
        // A removed fixed-function command called in a core context.
        return reject(state,GL_INVALID_OPERATION);
    }
    args.finish();
    return result;
}

} // namespace transmute::win64::glcore
