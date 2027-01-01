// OpenGL 1.1 sections 3.6.1 and 3.8. The guest owns the pixel layout.
// CGL always receives tightly packed host storage, never a guest address.
GLint* pixel_store_field(PixelState& state, GLenum key) {
    switch (key) {
    case GL_PACK_SWAP_BYTES: return &state.pack.swap;
    case GL_PACK_LSB_FIRST: return &state.pack.lsb;
    case GL_PACK_ROW_LENGTH: return &state.pack.length;
    case GL_PACK_SKIP_ROWS: return &state.pack.rows;
    case GL_PACK_SKIP_PIXELS: return &state.pack.pixels;
    case GL_PACK_ALIGNMENT: return &state.pack.alignment;
    case GL_UNPACK_SWAP_BYTES: return &state.unpack.swap;
    case GL_UNPACK_LSB_FIRST: return &state.unpack.lsb;
    case GL_UNPACK_ROW_LENGTH: return &state.unpack.length;
    case GL_UNPACK_SKIP_ROWS: return &state.unpack.rows;
    case GL_UNPACK_SKIP_PIXELS: return &state.unpack.pixels;
    case GL_UNPACK_ALIGNMENT: return &state.unpack.alignment;
    default: return nullptr;
    }
}

Va pixel_store(Context& ctx, Call& c, bool floating) {
    const auto key=GLenum(c.arg(0));
    auto* field=pixel_store_field(ctx.pixels,key);
    if (!field) return ctx.reject(GL_INVALID_ENUM);
    double value=floating ? double(c.fp<GLfloat>(1)) : double(GLint(c.arg(1)));
    if (key==GL_PACK_SWAP_BYTES || key==GL_UNPACK_SWAP_BYTES ||
        key==GL_PACK_LSB_FIRST || key==GL_UNPACK_LSB_FIRST) value=value!=0;
    value=std::round(value);
    if (!(value>=0 && value<=INT32_MAX)) return ctx.reject(GL_INVALID_VALUE);
    if ((key==GL_PACK_ALIGNMENT || key==GL_UNPACK_ALIGNMENT) &&
        value!=1 && value!=2 && value!=4 && value!=8) return ctx.reject(GL_INVALID_VALUE);
    *field=GLint(value);
    return 0;
}

struct PixelFormatInfo {
    unsigned bytes{}, unit{}; // bytes per pixel, bytes per byte-swap unit

    GLenum describe(GLenum format, GLenum type, bool framebuffer) {
        unsigned n{};
        switch (format) {
        case GL_DEPTH_COMPONENT: case GL_STENCIL_INDEX:
            if (!framebuffer) return GL_INVALID_ENUM;
            n=1; break;
        case GL_RED: case GL_GREEN: case GL_BLUE: case GL_ALPHA: case GL_LUMINANCE: n=1; break;
        case GL_LUMINANCE_ALPHA: n=2; break;
        case GL_RGB: case GL_BGR: n=3; break;
        case GL_RGBA: case GL_BGRA: n=4; break;
        default: return GL_INVALID_ENUM;
        }
        switch (type) {
        case GL_UNSIGNED_BYTE: case GL_BYTE: unit=1; break;
        case GL_UNSIGNED_SHORT: case GL_SHORT: unit=2; break;
        case GL_UNSIGNED_INT: case GL_INT: case GL_FLOAT: unit=4; break;
        case GL_UNSIGNED_SHORT_5_6_5: case GL_UNSIGNED_SHORT_5_6_5_REV:
            if (format!=GL_RGB) return GL_INVALID_OPERATION;
            bytes=unit=2;
            return GL_NO_ERROR;
        case GL_UNSIGNED_SHORT_4_4_4_4: case GL_UNSIGNED_SHORT_4_4_4_4_REV:
        case GL_UNSIGNED_SHORT_5_5_5_1: case GL_UNSIGNED_SHORT_1_5_5_5_REV:
            if (n!=4) return GL_INVALID_OPERATION;
            bytes=unit=2;
            return GL_NO_ERROR;
        case GL_UNSIGNED_INT_8_8_8_8: case GL_UNSIGNED_INT_8_8_8_8_REV:
        case GL_UNSIGNED_INT_10_10_10_2: case GL_UNSIGNED_INT_2_10_10_10_REV:
            if (n!=4) return GL_INVALID_OPERATION;
            bytes=unit=4;
            return GL_NO_ERROR;
        default: return GL_INVALID_ENUM;
        }
        bytes=n*unit;
        return GL_NO_ERROR;
    }
};

struct PixelBuffer {
    std::vector<Byte> data;
    Va address{}, pitch{}, row{}, height{};
    unsigned swap{};

    // Width and height have already been checked against the framebuffer
    // or texture dimensions. Row length and skips are guest-supplied GLint.
    GLenum prepare(const PixelStore& store, PixelFormatInfo info, Va width, Va h, Va base, bool output) {
        constexpr Va limit=256u<<20;
        row=width*info.bytes;
        height=h;
        auto size=row*h;
        if (size>limit) return GL_OUT_OF_MEMORY;
        if (base) {
            const Va alignment=store.alignment;
            pitch=((store.length ? Va(store.length) : width)*info.bytes+alignment-1)&~(alignment-1);
            const auto skip=Va(store.pixels)*info.bytes;
            if (skip>UINT64_MAX-base || Va(store.rows)>(UINT64_MAX-base-skip)/pitch)
                return GL_INVALID_OPERATION;
            address=base+skip+Va(store.rows)*pitch;
            if (row>UINT64_MAX-address || h-1>(UINT64_MAX-address-row)/pitch)
                return GL_INVALID_OPERATION;
            if (output) size=std::max(size,(h-1)*pitch+row);
            if (size>limit) return GL_OUT_OF_MEMORY;
            if (store.swap) swap=info.unit;
        }
        // A null TexImage2D source gets deterministic zeroes. Never let
        // a driver allocate uninitialized texels that could be read back.
        if (output || !address) data.resize(size);
        return GL_NO_ERROR;
    }

    void swap_bytes() {
        if (swap<=1) return;
        for (Va i=0;i<row*height;i+=swap)
            std::reverse(data.data()+i,data.data()+i+swap);
    }

    const void* unpack(Memory& memory) {
        if (!address) return data.data();
        if (pitch==row && swap<=1)
            if (auto bytes=graphics::flat_bytes(memory,address,row*height); !bytes.empty()) return bytes.data();
        data.resize(row*height);
        if (pitch==row) memory.read(address,data.data(),data.size());
        else for (Va i=0;i<height;++i) memory.read(address+i*pitch,data.data()+i*row,row);
        swap_bytes();
        return data.data();
    }

    void pack(Memory& memory) {
        swap_bytes();
        if (pitch==row || height==1) return memory.write(address,data.data(),row*height);
        // Expand in reverse order or compact forwards for overlapping rows.
        // Validate every destination under one lock before the first store.
        std::vector<Memory::Slice> rows;
        rows.reserve(height);
        for (Va i=0;i<height;++i) {
            const Va y=pitch>row ? height-1-i : i;
            std::memmove(data.data()+y*pitch,data.data()+y*row,row);
            rows.push_back({i*pitch,row});
        }
        memory.write_segments(address,data,rows);
    }
};

// Retain earlier driver errors when a later operation needs a success check.
bool driver_error(Context& ctx) {
    const auto error=glGetError();
    if (error) ctx.reject(error);
    return error!=GL_NO_ERROR;
}

Va read_pixels(Context& ctx, Call& c) {
    const auto x=GLint(c.arg(0)), y=GLint(c.arg(1)), width=GLsizei(c.arg(2)), height=GLsizei(c.arg(3));
    const auto format=GLenum(c.arg(4)), type=GLenum(c.arg(5));
    const auto address=c.arg(6);
    if (x<0 || y<0 || width<0 || height<0 || unsigned(x)>ctx.frame.width || unsigned(y)>ctx.frame.height ||
        unsigned(width)>ctx.frame.width-unsigned(x) || unsigned(height)>ctx.frame.height-unsigned(y))
        return ctx.reject(GL_INVALID_VALUE);
    if (!width || !height) return 0;
    if (!address) return ctx.reject(GL_INVALID_OPERATION);
    PixelFormatInfo info;
    if (auto error=info.describe(format,type,true)) return ctx.reject(error);
    PixelBuffer buffer;
    if (auto error=buffer.prepare(ctx.pixels.pack,info,width,height,address,true)) return ctx.reject(error);
    driver_error(ctx);
    glReadPixels(x,y,width,height,format,type,buffer.data.data());
    if (!driver_error(ctx)) buffer.pack(c.memory);
    return 0;
}

Va texture_names(Context& ctx, Call& c, bool generate) {
    const auto count=GLsizei(c.arg(0));
    if (count<0 || std::size_t(count)>TextureBudget::max_names) return ctx.reject(GL_INVALID_VALUE);
    if (!count) return 0;
    const auto address=c.arg(1);
    if (!address) return ctx.reject(GL_INVALID_OPERATION);
    auto& group=*ctx.textures;
    auto& budget=group.budget;
    std::vector<GLuint> ids(count);
    if (generate) {
        if (ids.size()>TextureBudget::max_names-budget.names) return ctx.reject(GL_OUT_OF_MEMORY);
        // Allocate the map nodes first. Publish neither the reservations nor
        // the cursor if the output crosses an inaccessible page.
        decltype(group.names) pending;
        auto next=group.next;
        for (auto& id:ids) {
            while (!next || group.names.contains(next)) ++next;
            id=next++;
            pending.try_emplace(id);
        }
        c.memory.write(address,ids.data(),ids.size()*sizeof(GLuint));
        group.names.merge(pending);
        group.next=next;
        budget.names+=ids.size();
    } else {
        c.memory.read(address,ids.data(),ids.size()*sizeof(GLuint));
        for (auto id:ids) {
            auto it=group.names.find(id);
            if (it==group.names.end()) continue;
            if (auto& texture=it->second) {
                glDeleteTextures(1,&texture->native);
                if (ctx.binding==texture) ctx.binding.reset();
            }
            group.names.erase(it);
            --budget.names;
        }
    }
    return 0;
}

Va bind_texture(Context& ctx, GLenum target, GLuint id) {
    if (target!=GL_TEXTURE_2D) return ctx.reject(GL_INVALID_ENUM);
    // A native list would retain a private name after guest deletion and
    // could bypass our binding and storage accounting when replayed.
    if (ctx.compiling) return ctx.reject(GL_INVALID_OPERATION);
    auto& group=*ctx.textures;
    auto it=group.names.find(id);
    const bool create=id && (it==group.names.end() || !it->second);
    std::shared_ptr<Texture> texture;
    driver_error(ctx);
    if (create) {
        if (it==group.names.end() && group.budget.names==TextureBudget::max_names)
            return ctx.reject(GL_OUT_OF_MEMORY);
        texture=std::make_shared<Texture>(group.budget,id);
        auto [slot,inserted]=group.names.try_emplace(id);
        glGenTextures(1,&texture->native);
        if (texture->native) glBindTexture(target,texture->native);
        if (driver_error(ctx) || !texture->native) {
            if (texture->native) glDeleteTextures(1,&texture->native);
            if (inserted) group.names.erase(slot);
            return ctx.reject(GL_OUT_OF_MEMORY);
        }
        slot->second=texture;
        if (inserted) ++group.budget.names;
    } else {
        if (id) texture=it->second;
        glBindTexture(target,texture ? texture->native : 0);
        if (driver_error(ctx)) return 0;
    }
    ctx.binding=std::move(texture);
    return 0;
}

bool texture_format(GLint internal) {
    switch (internal) {
    case 1: case 2: case 3: case 4:
    case GL_ALPHA: case GL_ALPHA4: case GL_ALPHA8: case GL_ALPHA12: case GL_ALPHA16:
    case GL_LUMINANCE: case GL_LUMINANCE4: case GL_LUMINANCE8: case GL_LUMINANCE12: case GL_LUMINANCE16:
    case GL_LUMINANCE_ALPHA: case GL_LUMINANCE4_ALPHA4: case GL_LUMINANCE6_ALPHA2:
    case GL_LUMINANCE8_ALPHA8: case GL_LUMINANCE12_ALPHA4: case GL_LUMINANCE12_ALPHA12: case GL_LUMINANCE16_ALPHA16:
    case GL_INTENSITY: case GL_INTENSITY4: case GL_INTENSITY8: case GL_INTENSITY12: case GL_INTENSITY16:
    case GL_RGB: case GL_R3_G3_B2: case GL_RGB4: case GL_RGB5: case GL_RGB8: case GL_RGB10: case GL_RGB12: case GL_RGB16:
    case GL_RGBA: case GL_RGBA2: case GL_RGBA4: case GL_RGB5_A1: case GL_RGBA8:
    case GL_RGB10_A2: case GL_RGBA12: case GL_RGBA16:
        return true;
    default: return false;
    }
}

bool valid_level(const Context& ctx, GLint level) {
    return level>=0 && std::size_t(level)<ctx.default_texture.levels.size() && (ctx.max_texture_size>>level)>0;
}

Va texture_image(Context& ctx, Call& c, Name name) {
    const bool get=name=="glGetTexImage", sub=name=="glTexSubImage2D";
    const auto target=GLenum(c.arg(0));
    const auto level=GLint(c.arg(1));
    if (target!=GL_TEXTURE_2D) return ctx.reject(GL_INVALID_ENUM);
    if (!valid_level(ctx,level)) return ctx.reject(GL_INVALID_VALUE);
    // The guest may compile textured draws and parameters. Do not retain
    // unaccounted image commands in native lists or let them redefine levels.
    if (!get && ctx.compiling) return ctx.reject(GL_INVALID_OPERATION);
    const auto format=GLenum(c.arg(get ? 2 : 6)), type=GLenum(c.arg(get ? 3 : 7));
    const auto address=c.arg(get ? 4 : 8);
    PixelFormatInfo info;
    if (auto error=info.describe(format,type,false)) return ctx.reject(error);
    const GLint maximum=ctx.max_texture_size>>level;
    GLint width{},height{},x{},y{},internal{};
    auto& texture=ctx.binding ? *ctx.binding : ctx.default_texture;
    auto& charge=texture.levels[level];
    auto& total=texture.budget.bytes;
    std::size_t bytes{};
    if (get || sub) {
        // Query the actual level in the bound native context before sizing
        // a driver output. All GL dispatch, including sharers, holds one lock.
        driver_error(ctx);
        glGetTexLevelParameteriv(target,level,GL_TEXTURE_WIDTH,&width);
        glGetTexLevelParameteriv(target,level,GL_TEXTURE_HEIGHT,&height);
        if (driver_error(ctx)) return 0;
        if (width<0 || height<0 || width>maximum || height>maximum) return ctx.reject(GL_INVALID_OPERATION);
        if (!width || !height) return get ? 0 : ctx.reject(GL_INVALID_OPERATION);
        if (sub) {
            x=GLint(c.arg(2));
            y=GLint(c.arg(3));
            const auto w=GLsizei(c.arg(4)), h=GLsizei(c.arg(5));
            if (x<0 || y<0 || w<0 || h<0 || w>width-x || h>height-y) return ctx.reject(GL_INVALID_VALUE);
            if (!w || !h) return 0;
            width=w;
            height=h;
        }
        if (!address) return ctx.reject(GL_INVALID_OPERATION);
    } else {
        internal=GLint(c.arg(2));
        width=GLsizei(c.arg(3));
        height=GLsizei(c.arg(4));
        const auto border=GLint(c.arg(5));
        if (!texture_format(internal) || border || width<0 || height<0 || width>maximum || height>maximum)
            return ctx.reject(GL_INVALID_VALUE);
        // Charge even low-precision levels at the largest supported texel
        // size, RGBA16, across all contexts and all share groups.
        bytes=std::size_t(width)*height*8;
        if (bytes>TextureBudget::max_bytes-(total-charge)) return ctx.reject(GL_OUT_OF_MEMORY);
    }
    PixelBuffer buffer;
    const void* source{};
    if (width && height) {
        const auto& store=get ? ctx.pixels.pack : ctx.pixels.unpack;
        if (auto error=buffer.prepare(store,info,width,height,address,get)) return ctx.reject(error);
        if (!get) source=buffer.unpack(c.memory);
    }
    driver_error(ctx);
    if (get) {
        glGetTexImage(target,level,format,type,buffer.data.data());
        if (!driver_error(ctx)) buffer.pack(c.memory);
    } else if (sub) {
        glTexSubImage2D(target,level,x,y,width,height,format,type,source);
    } else {
        glTexImage2D(target,level,internal,width,height,0,format,type,source);
        if (!driver_error(ctx)) {
            total=total-charge+bytes;
            charge=bytes;
        }
    }
    return 0;
}

// A whitelist fixes each parameter's cardinality before accessing either
// the guest or driver. Scalar setters cannot supply a four-component color.
template<class T>
Va texture_parameter_values(Context& ctx, Call& c, Name name) {
    const bool get=name.starts_with("glGet"), level=name.starts_with("glGetTexLevel");
    const bool environment=name.find("TexEnv")!=Name::npos;
    const auto target=GLenum(c.arg(0)), key=GLenum(c.arg(level ? 2 : 1));
    if (target!=GLenum(environment ? GL_TEXTURE_ENV : GL_TEXTURE_2D)) return ctx.reject(GL_INVALID_ENUM);
    const auto lod=level ? GLint(c.arg(1)) : 0;
    unsigned count=1;
    if (level) {
        if (!valid_level(ctx,lod)) return ctx.reject(GL_INVALID_VALUE);
        switch (key) {
        case GL_TEXTURE_WIDTH: case GL_TEXTURE_HEIGHT: case GL_TEXTURE_BORDER: case GL_TEXTURE_INTERNAL_FORMAT:
        case GL_TEXTURE_RED_SIZE: case GL_TEXTURE_GREEN_SIZE: case GL_TEXTURE_BLUE_SIZE: case GL_TEXTURE_ALPHA_SIZE:
        case GL_TEXTURE_LUMINANCE_SIZE: case GL_TEXTURE_INTENSITY_SIZE: break;
        default: return ctx.reject(GL_INVALID_ENUM);
        }
    } else if (environment) {
        if (key==GL_TEXTURE_ENV_COLOR) count=4;
        else if (key!=GL_TEXTURE_ENV_MODE) return ctx.reject(GL_INVALID_ENUM);
    } else switch (key) {
    case GL_TEXTURE_BORDER_COLOR: count=4; break;
    case GL_TEXTURE_MIN_FILTER: case GL_TEXTURE_MAG_FILTER: case GL_TEXTURE_WRAP_S: case GL_TEXTURE_WRAP_T:
    case GL_TEXTURE_PRIORITY: break;
    case GL_TEXTURE_RESIDENT:
        if (!get) return ctx.reject(GL_INVALID_ENUM);
        break;
    default: return ctx.reject(GL_INVALID_ENUM);
    }
    std::array<T,4> values{};
    constexpr bool floating=std::is_same_v<T,GLfloat>;
    if (get) {
        const auto address=c.arg(level ? 3 : 2);
        if (!address) return ctx.reject(GL_INVALID_OPERATION);
        driver_error(ctx);
        if constexpr (floating) {
            if (level) glGetTexLevelParameterfv(target,lod,key,values.data());
            else if (environment) glGetTexEnvfv(target,key,values.data());
            else glGetTexParameterfv(target,key,values.data());
        } else {
            if (level) glGetTexLevelParameteriv(target,lod,key,values.data());
            else if (environment) glGetTexEnviv(target,key,values.data());
            else glGetTexParameteriv(target,key,values.data());
        }
        if (!driver_error(ctx)) c.memory.write(address,values.data(),count*sizeof(T));
        return 0;
    }
    if (name.ends_with('v')) {
        if (!c.arg(2)) return ctx.reject(GL_INVALID_OPERATION);
        c.memory.read(c.arg(2),values.data(),count*sizeof(T));
    } else {
        if (count!=1) return ctx.reject(GL_INVALID_ENUM);
        if constexpr (floating) values[0]=c.fp<T>(2);
        else values[0]=T(c.arg(2));
    }
    if constexpr (floating) {
        if (environment) glTexEnvfv(target,key,values.data());
        else glTexParameterfv(target,key,values.data());
    } else {
        if (environment) glTexEnviv(target,key,values.data());
        else glTexParameteriv(target,key,values.data());
    }
    return 0;
}

Va texture_parameter(Context& ctx, Call& c, Name name) {
    return name.ends_with("fv") || name.ends_with('f')
        ? texture_parameter_values<GLfloat>(ctx,c,name)
        : texture_parameter_values<GLint>(ctx,c,name);
}
