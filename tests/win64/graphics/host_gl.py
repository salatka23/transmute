"""Whether the host offers the accelerated legacy CGL renderer the WGL layer needs.

Virtualized macOS (hosted CI runners) has no such pixel format. The OpenGL
tests skip there (exit 77) instead of failing; on any host that has the
renderer they run and must pass.
"""
import ctypes
import sys

SKIP = 77


def accelerated_legacy_gl() -> bool:
    try:
        gl = ctypes.CDLL("/System/Library/Frameworks/OpenGL.framework/OpenGL")
    except OSError:
        return False
    # kCGLPFAOpenGLProfile, kCGLOGLPVersion_Legacy, kCGLPFAAccelerated,
    # kCGLPFAColorSize 24, kCGLPFAAlphaSize 8, terminator.
    attributes = (ctypes.c_int * 8)(99, 0x1000, 73, 8, 24, 11, 8, 0)
    pixel_format = ctypes.c_void_p()
    count = ctypes.c_int()
    error = gl.CGLChoosePixelFormat(attributes, ctypes.byref(pixel_format), ctypes.byref(count))
    if pixel_format.value:
        gl.CGLReleasePixelFormat(pixel_format)
    return error == 0 and bool(pixel_format.value) and count.value > 0


def require_accelerated_gl() -> None:
    if not accelerated_legacy_gl():
        print("skipped: the host has no accelerated legacy OpenGL renderer")
        sys.exit(SKIP)


if __name__ == "__main__":
    sys.exit(0 if accelerated_legacy_gl() else SKIP)
