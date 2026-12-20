// OpenGL 1.1 sections 2.7 and 2.8. Each legal array element corresponds
// to one immediate command. Send scalar arguments to CGL, including for
// vector entry points, so the driver never sees any client memory.
struct Attribute {
    ArraySlot slot;
    GLint size;
    GLenum type;
    unsigned bytes;
    Name scalar, vector;
    void (*call)(Call&,bool);
    void (*emit)(const Byte*);
};

template<unsigned N, class T, auto Set>
constexpr Attribute attribute(ArraySlot slot, GLenum type, Name scalar, Name vector) {
    using Values = std::array<T,N>;
    static_assert(N>=1 && N<=4 && sizeof(T)<=sizeof(GLdouble));
    return {slot,N,type,N*sizeof(T),scalar,vector,
        [](Call& c, bool indirect) {
            Values values;
            if (indirect) c.memory.read(c.arg(0),values.data(),N*sizeof(T));
            else for (unsigned i=0;i<N;++i) {
                if constexpr (std::is_floating_point_v<T>) values[i]=c.fp<T>(i);
                else values[i]=T(c.arg(i));
            }
            std::apply(Set,values);
        },
        [](const Byte* data) {
            Values values;
            std::memcpy(values.data(),data,N*sizeof(T)); // strided and unaligned
            std::apply(Set,values);
        }};
}

// The same list defines the exported scalar/vector names and the accepted
// (array, component count, type) combinations. CGL does the GL conversions.
#define ATTRIBUTE(slot, count, type, T, fn) attribute<count,T,fn>(slot,type,#fn,#fn "v")
constexpr Attribute attributes[] = {
    ATTRIBUTE(Edge, 1, GL_UNSIGNED_BYTE, GLboolean, glEdgeFlag),
    ATTRIBUTE(TexCoord, 1, GL_SHORT, GLshort, glTexCoord1s),
    ATTRIBUTE(TexCoord, 1, GL_INT, GLint, glTexCoord1i),
    ATTRIBUTE(TexCoord, 1, GL_FLOAT, GLfloat, glTexCoord1f),
    ATTRIBUTE(TexCoord, 1, GL_DOUBLE, GLdouble, glTexCoord1d),
    ATTRIBUTE(TexCoord, 2, GL_SHORT, GLshort, glTexCoord2s),
    ATTRIBUTE(TexCoord, 2, GL_INT, GLint, glTexCoord2i),
    ATTRIBUTE(TexCoord, 2, GL_FLOAT, GLfloat, glTexCoord2f),
    ATTRIBUTE(TexCoord, 2, GL_DOUBLE, GLdouble, glTexCoord2d),
    ATTRIBUTE(TexCoord, 3, GL_SHORT, GLshort, glTexCoord3s),
    ATTRIBUTE(TexCoord, 3, GL_INT, GLint, glTexCoord3i),
    ATTRIBUTE(TexCoord, 3, GL_FLOAT, GLfloat, glTexCoord3f),
    ATTRIBUTE(TexCoord, 3, GL_DOUBLE, GLdouble, glTexCoord3d),
    ATTRIBUTE(TexCoord, 4, GL_SHORT, GLshort, glTexCoord4s),
    ATTRIBUTE(TexCoord, 4, GL_INT, GLint, glTexCoord4i),
    ATTRIBUTE(TexCoord, 4, GL_FLOAT, GLfloat, glTexCoord4f),
    ATTRIBUTE(TexCoord, 4, GL_DOUBLE, GLdouble, glTexCoord4d),
    ATTRIBUTE(Color, 3, GL_BYTE, GLbyte, glColor3b),
    ATTRIBUTE(Color, 3, GL_UNSIGNED_BYTE, GLubyte, glColor3ub),
    ATTRIBUTE(Color, 3, GL_SHORT, GLshort, glColor3s),
    ATTRIBUTE(Color, 3, GL_UNSIGNED_SHORT, GLushort, glColor3us),
    ATTRIBUTE(Color, 3, GL_INT, GLint, glColor3i),
    ATTRIBUTE(Color, 3, GL_UNSIGNED_INT, GLuint, glColor3ui),
    ATTRIBUTE(Color, 3, GL_FLOAT, GLfloat, glColor3f),
    ATTRIBUTE(Color, 3, GL_DOUBLE, GLdouble, glColor3d),
    ATTRIBUTE(Color, 4, GL_BYTE, GLbyte, glColor4b),
    ATTRIBUTE(Color, 4, GL_UNSIGNED_BYTE, GLubyte, glColor4ub),
    ATTRIBUTE(Color, 4, GL_SHORT, GLshort, glColor4s),
    ATTRIBUTE(Color, 4, GL_UNSIGNED_SHORT, GLushort, glColor4us),
    ATTRIBUTE(Color, 4, GL_INT, GLint, glColor4i),
    ATTRIBUTE(Color, 4, GL_UNSIGNED_INT, GLuint, glColor4ui),
    ATTRIBUTE(Color, 4, GL_FLOAT, GLfloat, glColor4f),
    ATTRIBUTE(Color, 4, GL_DOUBLE, GLdouble, glColor4d),
    ATTRIBUTE(Index, 1, GL_UNSIGNED_BYTE, GLubyte, glIndexub),
    ATTRIBUTE(Index, 1, GL_SHORT, GLshort, glIndexs),
    ATTRIBUTE(Index, 1, GL_INT, GLint, glIndexi),
    ATTRIBUTE(Index, 1, GL_FLOAT, GLfloat, glIndexf),
    ATTRIBUTE(Index, 1, GL_DOUBLE, GLdouble, glIndexd),
    ATTRIBUTE(Normal, 3, GL_BYTE, GLbyte, glNormal3b),
    ATTRIBUTE(Normal, 3, GL_SHORT, GLshort, glNormal3s),
    ATTRIBUTE(Normal, 3, GL_INT, GLint, glNormal3i),
    ATTRIBUTE(Normal, 3, GL_FLOAT, GLfloat, glNormal3f),
    ATTRIBUTE(Normal, 3, GL_DOUBLE, GLdouble, glNormal3d),
    ATTRIBUTE(Vertex, 2, GL_SHORT, GLshort, glVertex2s),
    ATTRIBUTE(Vertex, 2, GL_INT, GLint, glVertex2i),
    ATTRIBUTE(Vertex, 2, GL_FLOAT, GLfloat, glVertex2f),
    ATTRIBUTE(Vertex, 2, GL_DOUBLE, GLdouble, glVertex2d),
    ATTRIBUTE(Vertex, 3, GL_SHORT, GLshort, glVertex3s),
    ATTRIBUTE(Vertex, 3, GL_INT, GLint, glVertex3i),
    ATTRIBUTE(Vertex, 3, GL_FLOAT, GLfloat, glVertex3f),
    ATTRIBUTE(Vertex, 3, GL_DOUBLE, GLdouble, glVertex3d),
    ATTRIBUTE(Vertex, 4, GL_SHORT, GLshort, glVertex4s),
    ATTRIBUTE(Vertex, 4, GL_INT, GLint, glVertex4i),
    ATTRIBUTE(Vertex, 4, GL_FLOAT, GLfloat, glVertex4f),
    ATTRIBUTE(Vertex, 4, GL_DOUBLE, GLdouble, glVertex4d),
};
#undef ATTRIBUTE

const Attribute* immediate(Name name) {
    if (!name.starts_with("glVertex") && !name.starts_with("glColor") &&
        !name.starts_with("glNormal") && !name.starts_with("glTexCoord") &&
        !name.starts_with("glIndex") && !name.starts_with("glEdgeFlag")) return nullptr;
    for (const auto& a:attributes) if (a.scalar==name || a.vector==name) return &a;
    return nullptr;
}

const Attribute* array_format(ArraySlot slot, GLint size, GLenum type) {
    for (const auto& a:attributes)
        if (a.slot==slot && a.size==size && a.type==type) return &a;
    return nullptr;
}

Arrays default_arrays() {
    Arrays arrays{};
    arrays[Edge].format=array_format(Edge,1,GL_UNSIGNED_BYTE);
    arrays[TexCoord].format=array_format(TexCoord,4,GL_FLOAT);
    arrays[Color].format=array_format(Color,4,GL_FLOAT);
    arrays[Index].format=array_format(Index,1,GL_FLOAT);
    arrays[Normal].format=array_format(Normal,3,GL_FLOAT);
    arrays[Vertex].format=array_format(Vertex,4,GL_FLOAT);
    return arrays;
}

struct ArrayKeys {
    ArraySlot slot;
    GLenum cap, pointer, size, type, stride;
};
constexpr ArrayKeys array_keys[] = {
    {Edge,GL_EDGE_FLAG_ARRAY,GL_EDGE_FLAG_ARRAY_POINTER,0,0,GL_EDGE_FLAG_ARRAY_STRIDE},
    {TexCoord,GL_TEXTURE_COORD_ARRAY,GL_TEXTURE_COORD_ARRAY_POINTER,GL_TEXTURE_COORD_ARRAY_SIZE,
        GL_TEXTURE_COORD_ARRAY_TYPE,GL_TEXTURE_COORD_ARRAY_STRIDE},
    {Color,GL_COLOR_ARRAY,GL_COLOR_ARRAY_POINTER,GL_COLOR_ARRAY_SIZE,GL_COLOR_ARRAY_TYPE,GL_COLOR_ARRAY_STRIDE},
    {Index,GL_INDEX_ARRAY,GL_INDEX_ARRAY_POINTER,0,GL_INDEX_ARRAY_TYPE,GL_INDEX_ARRAY_STRIDE},
    {Normal,GL_NORMAL_ARRAY,GL_NORMAL_ARRAY_POINTER,0,GL_NORMAL_ARRAY_TYPE,GL_NORMAL_ARRAY_STRIDE},
    {Vertex,GL_VERTEX_ARRAY,GL_VERTEX_ARRAY_POINTER,GL_VERTEX_ARRAY_SIZE,GL_VERTEX_ARRAY_TYPE,GL_VERTEX_ARRAY_STRIDE}
};

ClientArray* client_array(Context& ctx, GLenum cap) {
    for (auto k:array_keys) if (k.cap==cap) return &ctx.arrays[k.slot];
    return nullptr;
}

std::optional<GLint> client_parameter(const Context& ctx, GLenum key) {
    if (!key) return std::nullopt;
    if (key==GL_CLIENT_ATTRIB_STACK_DEPTH) return GLint(ctx.client_depth);
    if (key==GL_MAX_CLIENT_ATTRIB_STACK_DEPTH) return GLint(ctx.client_stack.size());
    for (auto k:array_keys) {
        const auto& array=ctx.arrays[k.slot];
        if (key==k.cap) return array.enabled;
        if (key==k.size) return array.format->size;
        if (key==k.type) return GLint(array.format->type);
        if (key==k.stride) return array.stride;
    }
    return std::nullopt;
}

Va get_pointer(Context& ctx, Call& c) {
    const auto key=GLenum(c.arg(0));
    for (auto k:array_keys) if (key==k.pointer) {
        if (!c.arg(1)) return ctx.reject(GL_INVALID_OPERATION);
        c.memory.write(c.arg(1),ctx.arrays[k.slot].address);
        return 0;
    }
    return ctx.reject(GL_INVALID_ENUM);
}

Va client_stack(Context& ctx, Call& c, bool push) {
    if (push) {
        if (ctx.client_depth==ctx.client_stack.size()) return ctx.reject(GL_STACK_OVERFLOW);
        auto& next=ctx.client_stack[ctx.client_depth];
        next.mask=GLbitfield(c.arg(0));
        if (next.mask & GL_CLIENT_VERTEX_ARRAY_BIT) next.arrays=ctx.arrays;
        if (next.mask & GL_CLIENT_PIXEL_STORE_BIT) {
            next.pack=ctx.alignment;
            glGetIntegerv(GL_UNPACK_ALIGNMENT,&next.unpack);
        }
        ++ctx.client_depth;
    } else {
        if (!ctx.client_depth) return ctx.reject(GL_STACK_UNDERFLOW);
        const auto& saved=ctx.client_stack[--ctx.client_depth];
        if (saved.mask & GL_CLIENT_VERTEX_ARRAY_BIT) ctx.arrays=saved.arrays;
        if (saved.mask & GL_CLIENT_PIXEL_STORE_BIT) {
            ctx.alignment=saved.pack;
            glPixelStorei(GL_UNPACK_ALIGNMENT,saved.unpack);
        }
    }
    return 0;
}

Va array_pointer(Context& ctx, Call& c, Name name) {
    ArraySlot slot;
    GLint size;
    GLenum type;
    unsigned arg=0;
    if (name=="glEdgeFlagPointer") {
        slot=Edge;
        size=1;
        type=GL_UNSIGNED_BYTE;
    } else {
        if (name=="glIndexPointer") { slot=Index; size=1; }
        else if (name=="glNormalPointer") { slot=Normal; size=3; }
        else {
            slot=name=="glVertexPointer" ? Vertex : name=="glColorPointer" ? Color : TexCoord;
            size=GLint(c.arg(arg++));
            if (size>4 || size<(slot==Color ? 3 : slot==Vertex ? 2 : 1)) return ctx.reject(GL_INVALID_VALUE);
        }
        type=GLenum(c.arg(arg++));
    }
    const auto stride=GLsizei(c.arg(arg++));
    if (stride<0) return ctx.reject(GL_INVALID_VALUE);
    const auto* format=array_format(slot,size,type);
    if (!format) return ctx.reject(GL_INVALID_ENUM);
    auto& array=ctx.arrays[slot];
    array={format,c.arg(arg),stride,array.enabled};
    return 0;
}

Va interleaved(Context& ctx, Call& c) {
    // GL 1.1 table 2.5. Fields are packed in texture, color, normal,
    // position order. A four-byte color already ends on a float boundary.
    struct Layout {
        GLenum code;
        GLint tex, color, normal, vertex;
        GLenum color_type{GL_FLOAT};
    };
    constexpr Layout layouts[] = {
        {GL_V2F,0,0,0,2}, {GL_V3F,0,0,0,3},
        {GL_C4UB_V2F,0,4,0,2,GL_UNSIGNED_BYTE}, {GL_C4UB_V3F,0,4,0,3,GL_UNSIGNED_BYTE},
        {GL_C3F_V3F,0,3,0,3}, {GL_N3F_V3F,0,0,3,3}, {GL_C4F_N3F_V3F,0,4,3,3},
        {GL_T2F_V3F,2,0,0,3}, {GL_T4F_V4F,4,0,0,4},
        {GL_T2F_C4UB_V3F,2,4,0,3,GL_UNSIGNED_BYTE}, {GL_T2F_C3F_V3F,2,3,0,3},
        {GL_T2F_N3F_V3F,2,0,3,3}, {GL_T2F_C4F_N3F_V3F,2,4,3,3}, {GL_T4F_C4F_N3F_V4F,4,4,3,4}
    };
    const auto layout=std::ranges::find(layouts,GLenum(c.arg(0)),&Layout::code);
    if (layout==std::end(layouts)) return ctx.reject(GL_INVALID_ENUM);
    const auto stride=GLsizei(c.arg(1));
    if (stride<0) return ctx.reject(GL_INVALID_VALUE);
    const auto base=c.arg(2);
    auto next=ctx.arrays;
    for (auto& a:next) a.enabled=false;
    unsigned bytes=0;
    auto add=[&](ArraySlot slot, GLint size, GLenum type=GL_FLOAT) {
        if (!size) return;
        const auto* format=array_format(slot,size,type);
        next[slot]={format,bytes,stride,true};
        bytes+=format->bytes;
    };
    add(TexCoord,layout->tex);
    add(Color,layout->color,layout->color_type);
    add(Normal,layout->normal);
    add(Vertex,layout->vertex);
    for (auto& a:next) if (a.enabled) {
        if (a.address>UINT64_MAX-base) return ctx.reject(GL_INVALID_OPERATION);
        a.address+=base;
        if (!stride) a.stride=GLsizei(bytes);
    }
    ctx.arrays=next;
    return 0;
}

// Capture only the requested values, never stride padding or intervening
// vertices. Finish every checked read before changing current attributes,
// beginning a primitive or adding commands to a display list. A memory fault
// therefore cannot strand CGL in glBegin or emit part of a rejected draw.
struct Draw {
    GLuint first{}, count{};
    unsigned index_bytes{};
    std::vector<Byte> indices;

    GLuint element(unsigned i) const {
        if (!index_bytes) return first+i;
        GLuint index=0;
        // The guest and ARM64 macOS are both little endian. Do not assume
        // natural alignment of a guest-supplied index stream.
        std::memcpy(&index,indices.data()+i*index_bytes,index_bytes);
        return index;
    }

    Va submit(Context& ctx, Memory& memory, std::optional<GLenum> mode) const {
        struct Stream {
            const Attribute* format;
            const Byte* next;
        };
        std::array<Stream,NumArrays> streams;
        unsigned active=0, bytes=0;
        for (const auto& a:ctx.arrays) if (a.enabled) bytes+=a.format->bytes;
        if (!bytes) return 0;

        // A single ArrayElement needs no allocation. The multi-vertex path
        // is bounded by the count limit below, independently of index values.
        std::array<Byte,NumArrays*4*sizeof(GLdouble)> local;
        std::vector<Byte> packed;
        if (count>1) packed.resize(std::size_t(bytes)*count);
        auto* out=count>1 ? packed.data() : local.data();
        for (const auto& a:ctx.arrays) if (a.enabled) {
            if (!a.address) return ctx.reject(GL_INVALID_OPERATION);
            streams[active++]={a.format,out};
            const auto width=a.format->bytes;
            const auto stride=a.stride ? unsigned(a.stride) : width;
            // A 32-bit index times a nonnegative GLsizei fits in a Va.
            auto copy=[&](GLuint index, std::size_t length) {
                const auto offset=Va(index)*stride;
                if (offset>UINT64_MAX-a.address) throw MemoryFault(a.address,Read);
                memory.read(a.address+offset,out,length);
                out+=length;
            };
            if (!index_bytes && stride==width) copy(first,std::size_t(count)*width);
            else for (unsigned i=0;i<count;++i) copy(element(i),width);
        }

        if (mode) glBegin(*mode);
        for (unsigned i=0;i<count;++i) for (unsigned j=0;j<active;++j) {
            auto& stream=streams[j];
            stream.format->emit(stream.next);
            stream.next+=stream.format->bytes;
        }
        if (mode) glEnd();
        return 0;
    }
};

Va array_element(Context& ctx, Call& c) {
    const auto index=GLint(c.arg(0));
    if (index<0) return ctx.reject(GL_INVALID_VALUE);
    if (ctx.arrays[Vertex].enabled && !ctx.begun && !ctx.compiling) return ctx.reject(GL_INVALID_OPERATION);
    Draw draw;
    draw.first=GLuint(index);
    draw.count=1;
    return draw.submit(ctx,c.memory,std::nullopt);
}

Va draw_arrays(Context& ctx, Call& c, bool indexed) {
    const auto mode=GLenum(c.arg(0));
    if (mode>GL_POLYGON) return ctx.reject(GL_INVALID_ENUM);
    const auto first=indexed ? 0 : GLint(c.arg(1));
    const auto count=GLsizei(c.arg(indexed ? 1 : 2));
    // At most 129 bytes of attributes and four bytes of index per vertex,
    // or 33.25 MiB per draw. Never allocate up to the largest element index.
    constexpr GLsizei max_count=1<<18;
    if (count<0 || count>max_count || first<0 || (count && first>INT32_MAX-(count-1)))
        return ctx.reject(GL_INVALID_VALUE);
    Draw draw;
    draw.first=GLuint(first);
    draw.count=GLuint(count);
    if (indexed) {
        switch (GLenum(c.arg(2))) {
        case GL_UNSIGNED_BYTE: draw.index_bytes=1; break;
        case GL_UNSIGNED_SHORT: draw.index_bytes=2; break;
        case GL_UNSIGNED_INT: draw.index_bytes=4; break;
        default: return ctx.reject(GL_INVALID_ENUM);
        }
        if (count) {
            if (!c.arg(3)) return ctx.reject(GL_INVALID_OPERATION);
            draw.indices.resize(draw.index_bytes*draw.count);
            c.memory.read(c.arg(3),draw.indices.data(),draw.indices.size());
        }
    }
    return count ? draw.submit(ctx,c.memory,mode) : 0;
}
