// Fixed-function light and plane indices refer to the current legacy CGL
// context. Validate them even when the guest only asks for an enable bit.
bool light_index(const Context& ctx, GLenum key) {
    return key>=GL_LIGHT0 && std::cmp_less(key-GL_LIGHT0,ctx.max_lights);
}

bool clip_index(const Context& ctx, GLenum key) {
    return key>=GL_CLIP_PLANE0 && std::cmp_less(key-GL_CLIP_PLANE0,ctx.max_clip_planes);
}

Va clip_plane(Context& ctx, Call& c, bool get) {
    const auto plane=GLenum(c.arg(0));
    if (!clip_index(ctx,plane)) return ctx.reject(GL_INVALID_ENUM);
    const auto address=c.arg(1);
    if (!address) return ctx.reject(GL_INVALID_OPERATION);
    std::array<GLdouble,4> equation{};
    if (get) {
        driver_error(ctx);
        glGetClipPlane(plane,equation.data());
        if (!driver_error(ctx)) c.memory.write(address,equation);
    } else {
        c.memory.read(address,equation.data(),sizeof(equation));
        glClipPlane(plane,equation.data());
    }
    return 0;
}

enum class Lighting { Light, Model, Material, Fog };

// Determine the exact OpenGL 1.1 span before looking at a guest pointer.
// GL_AMBIENT_AND_DIFFUSE sets two properties but cannot query them together.
unsigned lighting_components(Lighting kind, GLenum key, bool get) {
    switch (kind) {
    case Lighting::Light:
        switch (key) {
        case GL_AMBIENT: case GL_DIFFUSE: case GL_SPECULAR: case GL_POSITION: return 4;
        case GL_SPOT_DIRECTION: return 3;
        case GL_SPOT_EXPONENT: case GL_SPOT_CUTOFF: case GL_CONSTANT_ATTENUATION:
        case GL_LINEAR_ATTENUATION: case GL_QUADRATIC_ATTENUATION: return 1;
        default: return 0;
        }
    case Lighting::Model:
        switch (key) {
        case GL_LIGHT_MODEL_AMBIENT: return 4;
        case GL_LIGHT_MODEL_LOCAL_VIEWER: case GL_LIGHT_MODEL_TWO_SIDE: return 1;
        default: return 0;
        }
    case Lighting::Material:
        switch (key) {
        case GL_AMBIENT: case GL_DIFFUSE: case GL_SPECULAR: case GL_EMISSION: return 4;
        case GL_AMBIENT_AND_DIFFUSE: return get ? 0 : 4;
        case GL_COLOR_INDEXES: return 3;
        case GL_SHININESS: return 1;
        default: return 0;
        }
    case Lighting::Fog:
        switch (key) {
        case GL_FOG_COLOR: return 4;
        case GL_FOG_MODE: case GL_FOG_DENSITY: case GL_FOG_START:
        case GL_FOG_END: case GL_FOG_INDEX: return 1;
        default: return 0;
        }
    }
}

GLenum lighting_error(GLenum key, double value) {
    switch (key) {
    case GL_SHININESS: case GL_SPOT_EXPONENT:
        if (!(value>=0 && value<=128)) return GL_INVALID_VALUE;
        break;
    case GL_SPOT_CUTOFF:
        if (!(value>=0 && value<=90) && value!=180) return GL_INVALID_VALUE;
        break;
    case GL_CONSTANT_ATTENUATION: case GL_LINEAR_ATTENUATION:
    case GL_QUADRATIC_ATTENUATION: case GL_FOG_DENSITY:
        if (!(value>=0)) return GL_INVALID_VALUE;
        break;
    case GL_FOG_MODE:
        if (value!=GL_LINEAR && value!=GL_EXP && value!=GL_EXP2) return GL_INVALID_ENUM;
        break;
    }
    return GL_NO_ERROR;
}

template<class T>
Va lighting_values(Context& ctx, Call& c, Name name, Lighting kind) {
    const bool get=name.starts_with("glGet");
    const bool indexed=kind==Lighting::Light || kind==Lighting::Material;
    const auto target=indexed ? GLenum(c.arg(0)) : 0u;
    if (kind==Lighting::Light && !light_index(ctx,target)) return ctx.reject(GL_INVALID_ENUM);
    if (kind==Lighting::Material && target!=GL_FRONT && target!=GL_BACK &&
        (get || target!=GL_FRONT_AND_BACK)) return ctx.reject(GL_INVALID_ENUM);

    const unsigned slot=indexed ? 2 : 1;
    const auto key=GLenum(c.arg(slot-1));
    const auto count=lighting_components(kind,key,get);
    const bool vector=name.ends_with('v');
    if (!count || (!vector && count!=1)) return ctx.reject(GL_INVALID_ENUM);
    const auto address=vector ? c.arg(slot) : 0;
    if (vector && !address) return ctx.reject(GL_INVALID_OPERATION);
    std::array<T,4> values{};
    constexpr bool floating=std::is_same_v<T,GLfloat>;
    if (get) {
        driver_error(ctx);
        if constexpr (floating) {
            if (kind==Lighting::Light) glGetLightfv(target,key,values.data());
            else glGetMaterialfv(target,key,values.data());
        } else {
            if (kind==Lighting::Light) glGetLightiv(target,key,values.data());
            else glGetMaterialiv(target,key,values.data());
        }
        if (!driver_error(ctx)) c.memory.write(address,values.data(),count*sizeof(T));
        return 0;
    }

    if (vector) c.memory.read(address,values.data(),count*sizeof(T));
    else if constexpr (floating) values[0]=c.fp<T>(slot);
    else values[0]=T(c.arg(slot));
    if (auto error=lighting_error(key,values[0])) return ctx.reject(error);

    // Keep the original integer or float domain. CGL normalizes integer
    // colors, transforms positions at execution time and records list data.
    // Material setters are legal during glBegin, so never poll glGetError here.
    if constexpr (floating) {
        switch (kind) {
        case Lighting::Light: glLightfv(target,key,values.data()); break;
        case Lighting::Model: glLightModelfv(key,values.data()); break;
        case Lighting::Material: glMaterialfv(target,key,values.data()); break;
        case Lighting::Fog: glFogfv(key,values.data()); break;
        }
    } else {
        switch (kind) {
        case Lighting::Light: glLightiv(target,key,values.data()); break;
        case Lighting::Model: glLightModeliv(key,values.data()); break;
        case Lighting::Material: glMaterialiv(target,key,values.data()); break;
        case Lighting::Fog: glFogiv(key,values.data()); break;
        }
    }
    return 0;
}

Va lighting_parameter(Context& ctx, Call& c, Name name, Lighting kind) {
    return name.ends_with("fv") || name.ends_with('f')
        ? lighting_values<GLfloat>(ctx,c,name,kind)
        : lighting_values<GLint>(ctx,c,name,kind);
}

bool stencil_operation(GLenum op) {
    switch (op) {
    case GL_ZERO: case GL_KEEP: case GL_REPLACE: case GL_INCR: case GL_DECR: case GL_INVERT: return true;
    default: return false;
    }
}

bool hint_target(GLenum target) {
    switch (target) {
    case GL_PERSPECTIVE_CORRECTION_HINT: case GL_POINT_SMOOTH_HINT:
    case GL_LINE_SMOOTH_HINT: case GL_POLYGON_SMOOTH_HINT: case GL_FOG_HINT: return true;
    default: return false;
    }
}
