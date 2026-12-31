#pragma once

#include "win64/runtime/darwin_framework.hpp"

namespace transmute::win64 {

#define TM_BIND(name) TM_FUNCTION(OpenGL, name);
TM_BIND(glBindBuffer) TM_BIND(glBindFramebuffer) TM_BIND(glBindRenderbuffer) TM_BIND(glBufferData)
TM_BIND(glCheckFramebufferStatus) TM_BIND(glClear) TM_BIND(glClearColor) TM_BIND(glClearDepth)
TM_BIND(glClearStencil) TM_BIND(glClientWaitSync) TM_BIND(glColorMask) TM_BIND(glCreateShaderProgramv)
TM_BIND(glDeleteBuffers) TM_BIND(glDeleteFramebuffers) TM_BIND(glDeleteRenderbuffers) TM_BIND(glDeleteSync)
TM_BIND(glDepthMask) TM_BIND(glDisable) TM_BIND(glDrawArraysIndirect) TM_BIND(glDrawBuffer)
TM_BIND(glDrawBuffers) TM_BIND(glDrawElementsIndirect) TM_BIND(glEnable) TM_BIND(glFenceSync) TM_BIND(glFinish)
TM_BIND(glFlush) TM_BIND(glFlushMappedBufferRange) TM_BIND(glFramebufferRenderbuffer) TM_BIND(glGenFramebuffers)
TM_BIND(glGenRenderbuffers) TM_BIND(glGetActiveUniform) TM_BIND(glGetActiveUniformBlockiv)
TM_BIND(glGetBooleani_v) TM_BIND(glGetBooleanv) TM_BIND(glGetBufferParameteriv) TM_BIND(glGetCompressedTexImage)
TM_BIND(glGetDoublei_v) TM_BIND(glGetDoublev) TM_BIND(glGetError) TM_BIND(glGetFloati_v) TM_BIND(glGetFloatv)
TM_BIND(glGetFramebufferAttachmentParameteriv) TM_BIND(glGetInteger64i_v) TM_BIND(glGetInteger64v)
TM_BIND(glGetIntegeri_v) TM_BIND(glGetIntegerv) TM_BIND(glGetProgramiv) TM_BIND(glGetString)
TM_BIND(glGetStringi) TM_BIND(glGetSynciv) TM_BIND(glGetTexImage) TM_BIND(glGetTexLevelParameteriv)
TM_BIND(glGetUniformIndices) TM_BIND(glGetUniformLocation) TM_BIND(glGetUniformdv) TM_BIND(glGetUniformfv)
TM_BIND(glGetUniformiv) TM_BIND(glGetUniformuiv) TM_BIND(glGetVertexAttribPointerv) TM_BIND(glIsEnabled)
TM_BIND(glIsFramebuffer) TM_BIND(glMapBufferRange) TM_BIND(glMultiDrawElements)
TM_BIND(glMultiDrawElementsBaseVertex) TM_BIND(glPixelStorei) TM_BIND(glReadBuffer) TM_BIND(glReadPixels)
TM_BIND(glRenderbufferStorage) TM_BIND(glScissor) TM_BIND(glShaderSource) TM_BIND(glStencilMask)
TM_BIND(glTransformFeedbackVaryings) TM_BIND(glUnmapBuffer) TM_BIND(glViewport) TM_BIND(glWaitSync)
#undef TM_BIND

} // namespace transmute::win64
