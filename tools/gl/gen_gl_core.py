#!/usr/bin/env python3
"""Generate the OpenGL 2.0-4.1 core-profile guest entry table.

Usage: tools/gl/gen_gl_core.py GL_XML OUT_INC

GL_XML is the Khronos OpenGL API registry (gl.xml, Apache-2.0), see
https://github.com/KhronosGroup/OpenGL-Registry. Only command prototypes and
the registry's parameter metadata (types, `len`, `class`) are used; every
line of the output is produced by this script.

Each entry converts Win64 guest arguments to typed host arguments and calls
the host OpenGL entry point. Pointer parameters go through checked helpers
(see gl_core.cpp): inputs and outputs with a registry length are validated
over their full extent, strings are copied, and buffer-relative pointers
(vertex attributes, indices, indirect commands, pixel transfers) are passed
as offsets when the relevant buffer object is bound. Commands that need
state (mapping, sync objects, the default framebuffer, string queries) are
listed in HANDWRITTEN and implemented in gl_core.cpp.
"""
import re
import sys
import xml.etree.ElementTree as ET

MAX_VERSION = 4.1

# Implemented by hand in gl_core.cpp.
HANDWRITTEN = {
    "glGetString", "glGetStringi", "glMapBuffer", "glMapBufferRange", "glUnmapBuffer",
    "glFlushMappedBufferRange", "glGetBufferPointerv", "glDeleteBuffers", "glBufferData",
    "glFenceSync", "glIsSync", "glDeleteSync", "glClientWaitSync", "glWaitSync", "glGetSynciv",
    "glBindFramebuffer", "glDeleteFramebuffers", "glIsFramebuffer", "glDrawBuffer", "glReadBuffer",
    "glDrawBuffers", "glGetFramebufferAttachmentParameteriv",
    "glGetIntegerv", "glGetBooleanv", "glGetFloatv", "glGetDoublev", "glGetInteger64v",
    "glGetIntegeri_v", "glGetBooleani_v", "glGetFloati_v", "glGetDoublei_v", "glGetInteger64i_v",
    "glShaderSource", "glTransformFeedbackVaryings", "glGetUniformIndices",
    "glGetUniformfv", "glGetUniformiv", "glGetUniformuiv", "glGetUniformdv",
    "glGetActiveUniformBlockiv", "glGetVertexAttribPointerv",
    "glMultiDrawElements", "glMultiDrawElementsBaseVertex",
    "glGetTexImage", "glGetCompressedTexImage", "glViewport", "glScissor", "glGetError",
    "glFinish", "glFlush", "glGetPointerv", "glDrawArraysIndirect", "glDrawElementsIndirect",
    "glReadPixels", "glCreateShaderProgramv",
}

INTEGER = {"GLenum", "GLboolean", "GLbitfield", "GLbyte", "GLshort", "GLint", "GLubyte",
           "GLushort", "GLuint", "GLsizei", "GLint64", "GLuint64", "GLintptr", "GLsizeiptr",
           "GLhalf", "GLfixed", "GLchar"}
FLOAT = {"GLfloat": "float", "GLclampf": "float", "GLdouble": "double", "GLclampd": "double"}

UNPACK = {  # command -> byte-count expression for its client pixel source
    "glTexImage1D": "a.image_bytes(v_format,v_type,v_width,1,1,false)",
    "glTexImage2D": "a.image_bytes(v_format,v_type,v_width,v_height,1,false)",
    "glTexImage3D": "a.image_bytes(v_format,v_type,v_width,v_height,v_depth,false)",
    "glTexSubImage1D": "a.image_bytes(v_format,v_type,v_width,1,1,false)",
    "glTexSubImage2D": "a.image_bytes(v_format,v_type,v_width,v_height,1,false)",
    "glTexSubImage3D": "a.image_bytes(v_format,v_type,v_width,v_height,v_depth,false)",
}


def text(node):
    return "".join(node.itertext()).strip()


def commands_for(root):
    """Core-profile commands up to MAX_VERSION, and the OpenGL 1.0/1.1 subset
    that opengl32.dll exports by name."""
    wanted, legacy = set(), set()
    for feature in root.findall("feature"):
        if feature.get("api") != "gl" or float(feature.get("number")) > MAX_VERSION:
            continue
        for req in feature.findall("require"):
            if req.get("profile") == "compatibility":
                continue
            names = {c.get("name") for c in req.findall("command")}
            wanted.update(names)
            if float(feature.get("number")) <= 1.1:
                legacy.update(names)
        for rem in feature.findall("remove"):
            wanted.difference_update(c.get("name") for c in rem.findall("command"))
    return wanted, legacy & wanted


def length_expr(spec, names):
    """Translate a registry len such as 'count*4', 'n' or '16' to C++."""
    if spec is None:
        return None
    m = re.fullmatch(r"(\w+)(?:\*(\d+))?", spec)
    if not m:
        return None
    base, factor = m.groups()
    if base.isdigit():
        term = base
    elif base in names:
        term = f"std::size_t(std::max<std::int64_t>(0,std::int64_t(v_{base})))"
    else:
        return None
    return f"{term}*{factor}" if factor else term


def param_expr(cmd, index, p, names):
    ptype = p.find("ptype")
    base = ptype.text if ptype is not None else "void"
    whole = text(p)
    stars = whole.count("*")
    const = whole.startswith("const")
    spec = p.get("len")
    if stars == 0:
        if base in FLOAT:
            return FLOAT[base], f"a.fp<{FLOAT[base]}>({index})"
        if base == "GLsync":
            return "GLsync", f"a.sync({index})"
        if base in INTEGER:
            return base, f"a.integer<{base}>({index})"
        raise KeyError(f"{cmd}: scalar {base}")
    if stars > 1:
        raise KeyError(f"{cmd}: pointer array")
    element = "void" if base == "void" else base
    ctype = ("const " if const else "") + element + "*"
    unit = "std::uint8_t" if element == "void" else element
    if cmd in UNPACK and p.find("name").text == "pixels":
        return ctype, f"a.unpack({index},{UNPACK[cmd]})"
    if cmd.startswith("glCompressedTex") and p.find("name").text == "data":
        return ctype, f"a.unpack({index},std::size_t(std::max(0,v_imageSize)))"
    if spec and spec.startswith("COMPSIZE("):
        args = spec[len("COMPSIZE("):-1]
        if element == "GLchar" and const:
            return ctype, f"a.string({index})"
        if args in ("pname", "target"):
            key = "v_pname" if args == "pname" else "v_target"
            if const:
                return ctype, f"a.input<{unit}>({index},a.parameter_count({key}))"
            return ctype, f"a.query<{unit}>({index},{key})"
        if args == "buffer":
            return ctype, f"a.input<{unit}>({index},v_buffer==GL_COLOR ? 4 : 1)"
        if args == "count" and cmd in ("glViewportArrayv", "glScissorArrayv"):
            return ctype, f"a.input<{unit}>({index},std::size_t(std::max(0,v_count))*4)"
        if args == "count" and cmd == "glDepthRangeArrayv":
            return ctype, f"a.input<{unit}>({index},std::size_t(std::max(0,v_count))*2)"
        if args == "count,type":
            return ctype, f"a.elements({index},v_count,v_type)"
        if args in ("uniformCount", "uniformCount,pname"):
            return ctype, f"a.output<{unit}>({index},std::size_t(std::max(0,v_uniformCount)))"
        raise KeyError(f"{cmd}: COMPSIZE({args})")
    if spec is None:
        if element == "GLchar" and const:
            return ctype, f"a.string({index})"
        if cmd in ("glVertexAttribPointer", "glVertexAttribIPointer", "glVertexAttribLPointer"):
            return ctype, f"a.attribute({index})"
        raise KeyError(f"{cmd}: unsized pointer")
    count = length_expr(spec, names)
    if count is None:
        raise KeyError(f"{cmd}: len {spec}")
    if const:
        return ctype, f"a.input<{unit}>({index},{count})"
    return ctype, f"a.output<{unit}>({index},{count})"


def emit(cmd_node, name):
    proto = cmd_node.find("proto")
    ret = text(proto)[: -len(name)].strip()
    params = cmd_node.findall("param")
    names = {p.find("name").text for p in params}
    types, exprs = [], []
    for i, p in enumerate(params):
        t, e = param_expr(name, i, p, names)
        types.append(t)
        exprs.append((p.find("name").text, t, e))
    # Scalars first so that lengths can refer to any parameter.
    lines = []
    for pname, t, e in exprs:
        if "*" not in t:
            lines.append(f"const {t} v_{pname}={e};")
    call_args = []
    for pname, t, e in exprs:
        call_args.append(f"v_{pname}" if "*" not in t else e)
    signature = f"{ret}(*)({','.join(types)})"
    call = f"reinterpret_cast<{signature}>(p)({','.join(call_args)})"
    if ret == "void":
        body = f"{call}; return 0;"
    elif ret in ("GLboolean", "GLenum", "GLuint", "GLbitfield"):
        body = f"return Va({call});"
    elif ret == "GLint":
        body = f"return Va(std::uint32_t({call}));"
    else:
        raise KeyError(f"{name}: return {ret}")
    pre = " ".join(lines)
    arg = "Args& a" if params else "Args&"
    return f'{{"{name}",[]({arg},void* p)->Va{{ {pre} {body} }}}},'


def main():
    root = ET.parse(sys.argv[1]).getroot()
    commands = {c.find("proto").find("name").text: c for c in root.find("commands")}
    wanted, legacy = commands_for(root)
    out, skipped = [], []
    for name in sorted(wanted):
        if name in HANDWRITTEN:
            continue
        try:
            out.append(emit(commands[name], name))
        except KeyError as error:
            skipped.append(str(error))
    if skipped:
        sys.exit("unhandled commands:\n  " + "\n  ".join(skipped))
    handwritten = sorted(HANDWRITTEN & wanted)
    with open(sys.argv[2], "w") as f:
        f.write("// Generated by tools/gl/gen_gl_core.py from the Khronos gl.xml registry.\n")
        f.write(f"// OpenGL {MAX_VERSION} core profile: {len(out)} generated and "
                f"{len(handwritten)} handwritten commands. Do not edit.\n")
        f.write("#ifdef GL_CORE_ENTRIES\n")
        f.write("\n".join(out))
        f.write("\n#endif\n#ifdef GL_CORE_HANDWRITTEN\n")
        f.write("\n".join(f'"{n}",' for n in handwritten))
        f.write("\n#endif\n#ifdef GL_CORE_EXPORTS\n")
        f.write("\n".join(f'"{n}",' for n in sorted(legacy)))
        f.write("\n#endif\n")
    print(f"{len(out)} generated, {len(handwritten)} handwritten")


if __name__ == "__main__":
    main()
