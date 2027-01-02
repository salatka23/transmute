#pragma once

#include "win64/runtime/darwin_framework.hpp"

namespace transmute::win64 {

#define TM_BIND(name) TM_FUNCTION(OpenGL, name);
TM_BIND(CGLChoosePixelFormat) TM_BIND(CGLCreateContext) TM_BIND(CGLErrorString) TM_BIND(CGLGetCurrentContext)
TM_BIND(CGLGetPixelFormat)
TM_BIND(CGLReleaseContext) TM_BIND(CGLReleasePixelFormat) TM_BIND(CGLSetCurrentContext) TM_BIND(glAlphaFunc)
TM_BIND(glBegin) TM_BIND(glBindFramebufferEXT) TM_BIND(glBindRenderbufferEXT) TM_BIND(glBindTexture)
TM_BIND(glBlendFunc) TM_BIND(glCallList) TM_BIND(glCallLists) TM_BIND(glCheckFramebufferStatusEXT)
TM_BIND(glClear) TM_BIND(glClearColor) TM_BIND(glClearDepth) TM_BIND(glClearStencil) TM_BIND(glClipPlane)
TM_BIND(glColor3b) TM_BIND(glColor3d) TM_BIND(glColor3f) TM_BIND(glColor3i) TM_BIND(glColor3s)
TM_BIND(glColor3ub) TM_BIND(glColor3ui) TM_BIND(glColor3us) TM_BIND(glColor4b) TM_BIND(glColor4d)
TM_BIND(glColor4f) TM_BIND(glColor4i) TM_BIND(glColor4s) TM_BIND(glColor4ub) TM_BIND(glColor4ui)
TM_BIND(glColor4us) TM_BIND(glColorMask) TM_BIND(glColorMaterial) TM_BIND(glCullFace)
TM_BIND(glDeleteFramebuffersEXT) TM_BIND(glDeleteLists) TM_BIND(glDeleteRenderbuffersEXT)
TM_BIND(glDeleteTextures) TM_BIND(glDepthFunc) TM_BIND(glDepthMask) TM_BIND(glDepthRange) TM_BIND(glDisable)
TM_BIND(glEdgeFlag) TM_BIND(glEnable) TM_BIND(glEnd) TM_BIND(glEndList) TM_BIND(glFinish) TM_BIND(glFlush)
TM_BIND(glFogfv) TM_BIND(glFogiv) TM_BIND(glFramebufferRenderbufferEXT) TM_BIND(glFrontFace) TM_BIND(glFrustum)
TM_BIND(glGenFramebuffersEXT) TM_BIND(glGenLists) TM_BIND(glGenRenderbuffersEXT) TM_BIND(glGenTextures)
TM_BIND(glGetBooleanv) TM_BIND(glGetClipPlane) TM_BIND(glGetDoublev) TM_BIND(glGetError) TM_BIND(glGetFloatv)
TM_BIND(glGetIntegerv) TM_BIND(glGetLightfv) TM_BIND(glGetLightiv) TM_BIND(glGetMaterialfv)
TM_BIND(glGetMaterialiv) TM_BIND(glGetString) TM_BIND(glGetTexEnvfv) TM_BIND(glGetTexEnviv)
TM_BIND(glGetTexImage) TM_BIND(glGetTexLevelParameterfv) TM_BIND(glGetTexLevelParameteriv)
TM_BIND(glGetTexParameterfv) TM_BIND(glGetTexParameteriv) TM_BIND(glHint) TM_BIND(glIndexd) TM_BIND(glIndexf)
TM_BIND(glIndexi) TM_BIND(glIndexs) TM_BIND(glIndexub) TM_BIND(glIsEnabled) TM_BIND(glIsList)
TM_BIND(glLightModelfv) TM_BIND(glLightModeliv) TM_BIND(glLightfv) TM_BIND(glLightiv) TM_BIND(glLineWidth)
TM_BIND(glListBase) TM_BIND(glLoadIdentity) TM_BIND(glLoadMatrixd) TM_BIND(glLoadMatrixf) TM_BIND(glMaterialfv)
TM_BIND(glMaterialiv) TM_BIND(glMatrixMode) TM_BIND(glMultMatrixd) TM_BIND(glMultMatrixf) TM_BIND(glNewList)
TM_BIND(glNormal3b) TM_BIND(glNormal3d) TM_BIND(glNormal3f) TM_BIND(glNormal3i) TM_BIND(glNormal3s)
TM_BIND(glOrtho) TM_BIND(glPixelStorei) TM_BIND(glPointSize) TM_BIND(glPolygonMode) TM_BIND(glPolygonOffset)
TM_BIND(glPopAttrib) TM_BIND(glPopMatrix) TM_BIND(glPushAttrib) TM_BIND(glPushMatrix) TM_BIND(glReadPixels)
TM_BIND(glRenderbufferStorageEXT) TM_BIND(glRotated) TM_BIND(glRotatef) TM_BIND(glScaled) TM_BIND(glScalef)
TM_BIND(glScissor) TM_BIND(glShadeModel) TM_BIND(glStencilFunc) TM_BIND(glStencilMask) TM_BIND(glStencilOp)
TM_BIND(glTexCoord1d) TM_BIND(glTexCoord1f) TM_BIND(glTexCoord1i) TM_BIND(glTexCoord1s) TM_BIND(glTexCoord2d)
TM_BIND(glTexCoord2f) TM_BIND(glTexCoord2i) TM_BIND(glTexCoord2s) TM_BIND(glTexCoord3d) TM_BIND(glTexCoord3f)
TM_BIND(glTexCoord3i) TM_BIND(glTexCoord3s) TM_BIND(glTexCoord4d) TM_BIND(glTexCoord4f) TM_BIND(glTexCoord4i)
TM_BIND(glTexCoord4s) TM_BIND(glTexEnvfv) TM_BIND(glTexEnviv) TM_BIND(glTexImage2D) TM_BIND(glTexParameterfv)
TM_BIND(glTexParameteriv) TM_BIND(glTexSubImage2D) TM_BIND(glTranslated) TM_BIND(glTranslatef)
TM_BIND(glVertex2d) TM_BIND(glVertex2f) TM_BIND(glVertex2i) TM_BIND(glVertex2s) TM_BIND(glVertex3d)
TM_BIND(glVertex3f) TM_BIND(glVertex3i) TM_BIND(glVertex3s) TM_BIND(glVertex4d) TM_BIND(glVertex4f)
TM_BIND(glVertex4i) TM_BIND(glVertex4s) TM_BIND(glViewport)
#undef TM_BIND

} // namespace transmute::win64
