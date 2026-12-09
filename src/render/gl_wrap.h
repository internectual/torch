#pragma once
// Force-included into every torch engine source (see CMakeLists.txt). It makes
// the OpenGL calls that draw the canvas pass through a recorder, so the Vision
// player page can replay them on WebGL2 (src/vision/gl_stream.cpp). Native GL
// always runs first and unchanged; with no player connected each wrapper costs
// one predictable branch. Queries (glGet*, glIs*, glCheckFramebufferStatus,
// glReadPixels, glGetTexImage...) are not wrapped: they are answered by the real
// driver and never need the browser.
#include <GL/glew.h>

#include <cstddef>
#include <cstdint>

namespace GLS {
extern bool on;  // a player is connected and the GL thread is recording

// Recorders implemented in gl_stream.cpp. Each is called after the native call.
void enable(GLenum cap, bool value);
void blendFunc(GLenum s, GLenum d);
void blendFuncSeparate(GLenum a, GLenum b, GLenum c, GLenum d);
void blendEquationSeparate(GLenum a, GLenum b);
void depthFunc(GLenum f);
void depthMask(GLboolean m);
void colorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a);
void cullFace(GLenum m);
void frontFace(GLenum m);
void viewport(GLint x, GLint y, GLsizei w, GLsizei h);
void scissor(GLint x, GLint y, GLsizei w, GLsizei h);
void clearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a);
void clearDepth(GLdouble d);
void clearStencil(GLint s);
void clear(GLbitfield m);
void stencilFunc(GLenum f, GLint r, GLuint m);
void stencilOp(GLenum a, GLenum b, GLenum c);
void stencilMask(GLuint m);
void polygonOffset(GLfloat f, GLfloat u);
void lineWidth(GLfloat w);
void polygonMode(GLenum f, GLenum m);
void bindFramebuffer(GLenum t, GLuint id);
void bindRenderbuffer(GLenum t, GLuint id);
void useProgram(GLuint p);
void bindVertexArray(GLuint v);
void bindBuffer(GLenum t, GLuint b);
void activeTexture(GLenum u);
void bindTexture(GLenum t, GLuint id);
void bindSampler(GLuint unit, GLuint s);
void bindBufferBase(GLenum t, GLuint i, GLuint b);
void drawArrays(GLenum m, GLint first, GLsizei n);
void drawArraysInstanced(GLenum m, GLint first, GLsizei n, GLsizei count);
void drawElements(GLenum m, GLsizei n, GLenum t, const void* offset);
void multiDrawElements(GLenum m, const GLsizei* counts, GLenum t, const void* const* offsets, GLsizei n);
void blitFramebuffer(GLint a, GLint b, GLint c, GLint d, GLint e, GLint f, GLint g, GLint h, GLbitfield mask, GLenum filter);
void copyTexSubImage2D(GLenum t, GLint l, GLint xo, GLint yo, GLint x, GLint y, GLsizei w, GLsizei h);
void gen(int kind, GLsizei n, const GLuint* ids);        // 0 tex 1 buf 2 vao 3 fbo 4 rbo 5 sampler
void del(int kind, GLsizei n, const GLuint* ids);
void createShader(GLuint id, GLenum type);
void shaderSource(GLuint id, GLsizei count, const GLchar* const* strings, const GLint* lengths);
void compileShader(GLuint id);
void deleteShader(GLuint id);
void createProgram(GLuint id);
void attachShader(GLuint p, GLuint s);
void linkProgram(GLuint p);
void deleteProgram(GLuint p);
void uniformLoc(GLuint prog, GLint loc, const GLchar* name);
void texImage2D(GLenum t, GLint level, GLint internal, GLsizei w, GLsizei h, GLint border, GLenum format, GLenum type, const void* px);
void texSubImage2D(GLenum t, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, const void* px);
void texStorage2D(GLenum t, GLsizei levels, GLenum internal, GLsizei w, GLsizei h);
void texParameteri(GLenum t, GLenum pname, GLint v);
void texParameterf(GLenum t, GLenum pname, GLfloat v);
void samplerParameteri(GLuint s, GLenum pname, GLint v);
void samplerParameterf(GLuint s, GLenum pname, GLfloat v);
void generateMipmap(GLenum t);
void renderbufferStorage(GLenum t, GLenum internal, GLsizei w, GLsizei h);
void framebufferTexture2D(GLenum target, GLenum att, GLenum textarget, GLuint tex, GLint level);
void framebufferRenderbuffer(GLenum target, GLenum att, GLenum rbtarget, GLuint rb);
void drawBuffer(GLenum mode);
void drawBuffers(GLsizei n, const GLenum* bufs);
void readBuffer(GLenum mode);
void bufferData(GLenum t, GLsizeiptr size, const void* data, GLenum usage, bool drawOnly = false);
void bufferSubData(GLenum t, GLintptr off, GLsizeiptr size, const void* data);
void vertexAttribPointer(GLuint idx, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void* ptr);
void enableVertexAttrib(GLuint idx, bool value);
void vertexAttribDivisor(GLuint idx, GLuint divisor);
void uniform(int kind, GLint loc, GLsizei count, const void* data);
void pixelStorei(GLenum pname, GLint v);
}  // namespace GLS

// ---- the wrappers (real calls first, then the recorder) ---------------------
// glew defines most of these as macros that expand to function pointers, so the
// real call is spelled once here, before the names are redirected below.
inline void GLS_glEnable(GLenum c) { glEnable(c); if (GLS::on) GLS::enable(c, true); }
inline void GLS_glDisable(GLenum c) { glDisable(c); if (GLS::on) GLS::enable(c, false); }
inline void GLS_glBlendFunc(GLenum s, GLenum d) { glBlendFunc(s, d); if (GLS::on) GLS::blendFunc(s, d); }
inline void GLS_glBlendFuncSeparate(GLenum a, GLenum b, GLenum c, GLenum d) { glBlendFuncSeparate(a, b, c, d); if (GLS::on) GLS::blendFuncSeparate(a, b, c, d); }
inline void GLS_glBlendEquationSeparate(GLenum a, GLenum b) { glBlendEquationSeparate(a, b); if (GLS::on) GLS::blendEquationSeparate(a, b); }
inline void GLS_glDepthFunc(GLenum f) { glDepthFunc(f); if (GLS::on) GLS::depthFunc(f); }
inline void GLS_glDepthMask(GLboolean m) { glDepthMask(m); if (GLS::on) GLS::depthMask(m); }
inline void GLS_glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) { glColorMask(r, g, b, a); if (GLS::on) GLS::colorMask(r, g, b, a); }
inline void GLS_glCullFace(GLenum m) { glCullFace(m); if (GLS::on) GLS::cullFace(m); }
inline void GLS_glFrontFace(GLenum m) { glFrontFace(m); if (GLS::on) GLS::frontFace(m); }
inline void GLS_glViewport(GLint x, GLint y, GLsizei w, GLsizei h) { glViewport(x, y, w, h); if (GLS::on) GLS::viewport(x, y, w, h); }
inline void GLS_glScissor(GLint x, GLint y, GLsizei w, GLsizei h) { glScissor(x, y, w, h); if (GLS::on) GLS::scissor(x, y, w, h); }
inline void GLS_glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { glClearColor(r, g, b, a); if (GLS::on) GLS::clearColor(r, g, b, a); }
inline void GLS_glClearDepth(GLdouble d) { glClearDepth(d); if (GLS::on) GLS::clearDepth(d); }
inline void GLS_glClearStencil(GLint s) { glClearStencil(s); if (GLS::on) GLS::clearStencil(s); }
inline void GLS_glClear(GLbitfield m) { glClear(m); if (GLS::on) GLS::clear(m); }
inline void GLS_glStencilFunc(GLenum f, GLint r, GLuint m) { glStencilFunc(f, r, m); if (GLS::on) GLS::stencilFunc(f, r, m); }
inline void GLS_glStencilOp(GLenum a, GLenum b, GLenum c) { glStencilOp(a, b, c); if (GLS::on) GLS::stencilOp(a, b, c); }
inline void GLS_glStencilMask(GLuint m) { glStencilMask(m); if (GLS::on) GLS::stencilMask(m); }
inline void GLS_glPolygonOffset(GLfloat f, GLfloat u) { glPolygonOffset(f, u); if (GLS::on) GLS::polygonOffset(f, u); }
inline void GLS_glLineWidth(GLfloat w) { glLineWidth(w); if (GLS::on) GLS::lineWidth(w); }
inline void GLS_glPolygonMode(GLenum f, GLenum m) { glPolygonMode(f, m); if (GLS::on) GLS::polygonMode(f, m); }
inline void GLS_glBindFramebuffer(GLenum t, GLuint id) { glBindFramebuffer(t, id); if (GLS::on) GLS::bindFramebuffer(t, id); }
inline void GLS_glBindRenderbuffer(GLenum t, GLuint id) { glBindRenderbuffer(t, id); if (GLS::on) GLS::bindRenderbuffer(t, id); }
inline void GLS_glUseProgram(GLuint p) { glUseProgram(p); if (GLS::on) GLS::useProgram(p); }
inline void GLS_glBindVertexArray(GLuint v) { glBindVertexArray(v); if (GLS::on) GLS::bindVertexArray(v); }
inline void GLS_glBindBuffer(GLenum t, GLuint b) { glBindBuffer(t, b); if (GLS::on) GLS::bindBuffer(t, b); }
inline void GLS_glActiveTexture(GLenum u) { glActiveTexture(u); if (GLS::on) GLS::activeTexture(u); }
inline void GLS_glBindTexture(GLenum t, GLuint id) { glBindTexture(t, id); if (GLS::on) GLS::bindTexture(t, id); }
inline void GLS_glBindSampler(GLuint unit, GLuint s) { glBindSampler(unit, s); if (GLS::on) GLS::bindSampler(unit, s); }
inline void GLS_glBindBufferBase(GLenum t, GLuint i, GLuint b) { glBindBufferBase(t, i, b); if (GLS::on) GLS::bindBufferBase(t, i, b); }
inline void GLS_glDrawArraysInstanced(GLenum m, GLint first, GLsizei n, GLsizei count) {
    glDrawArraysInstanced(m, first, n, count);
    if (GLS::on) GLS::drawArraysInstanced(m, first, n, count);
}
inline void GLS_glDrawArrays(GLenum m, GLint first, GLsizei n) { glDrawArrays(m, first, n); if (GLS::on) GLS::drawArrays(m, first, n); }
inline void GLS_glDrawElements(GLenum m, GLsizei n, GLenum t, const void* o) { glDrawElements(m, n, t, o); if (GLS::on) GLS::drawElements(m, n, t, o); }
inline void GLS_glMultiDrawElements(GLenum m, const GLsizei* c, GLenum t, const void* const* o, GLsizei n) { glMultiDrawElements(m, c, t, o, n); if (GLS::on) GLS::multiDrawElements(m, c, t, o, n); }
inline void GLS_glBlitFramebuffer(GLint a, GLint b, GLint c, GLint d, GLint e, GLint f, GLint g, GLint h, GLbitfield mask, GLenum filter) { glBlitFramebuffer(a, b, c, d, e, f, g, h, mask, filter); if (GLS::on) GLS::blitFramebuffer(a, b, c, d, e, f, g, h, mask, filter); }
inline void GLS_glCopyTexSubImage2D(GLenum t, GLint l, GLint xo, GLint yo, GLint x, GLint y, GLsizei w, GLsizei h) { glCopyTexSubImage2D(t, l, xo, yo, x, y, w, h); if (GLS::on) GLS::copyTexSubImage2D(t, l, xo, yo, x, y, w, h); }
inline void GLS_glGenTextures(GLsizei n, GLuint* ids) { glGenTextures(n, ids); if (GLS::on) GLS::gen(0, n, ids); }
inline void GLS_glGenBuffers(GLsizei n, GLuint* ids) { glGenBuffers(n, ids); if (GLS::on) GLS::gen(1, n, ids); }
inline void GLS_glGenVertexArrays(GLsizei n, GLuint* ids) { glGenVertexArrays(n, ids); if (GLS::on) GLS::gen(2, n, ids); }
inline void GLS_glGenFramebuffers(GLsizei n, GLuint* ids) { glGenFramebuffers(n, ids); if (GLS::on) GLS::gen(3, n, ids); }
inline void GLS_glGenRenderbuffers(GLsizei n, GLuint* ids) { glGenRenderbuffers(n, ids); if (GLS::on) GLS::gen(4, n, ids); }
inline void GLS_glGenSamplers(GLsizei n, GLuint* ids) { glGenSamplers(n, ids); if (GLS::on) GLS::gen(5, n, ids); }
inline void GLS_glDeleteTextures(GLsizei n, const GLuint* ids) { if (GLS::on) GLS::del(0, n, ids); glDeleteTextures(n, ids); }
inline void GLS_glDeleteBuffers(GLsizei n, const GLuint* ids) { if (GLS::on) GLS::del(1, n, ids); glDeleteBuffers(n, ids); }
inline void GLS_glDeleteVertexArrays(GLsizei n, const GLuint* ids) { if (GLS::on) GLS::del(2, n, ids); glDeleteVertexArrays(n, ids); }
inline void GLS_glDeleteFramebuffers(GLsizei n, const GLuint* ids) { if (GLS::on) GLS::del(3, n, ids); glDeleteFramebuffers(n, ids); }
inline void GLS_glDeleteRenderbuffers(GLsizei n, const GLuint* ids) { if (GLS::on) GLS::del(4, n, ids); glDeleteRenderbuffers(n, ids); }
inline void GLS_glDeleteSamplers(GLsizei n, const GLuint* ids) { if (GLS::on) GLS::del(5, n, ids); glDeleteSamplers(n, ids); }
inline GLuint GLS_glCreateShader(GLenum t) { GLuint id = glCreateShader(t); if (GLS::on) GLS::createShader(id, t); return id; }
inline void GLS_glShaderSource(GLuint s, GLsizei c, const GLchar* const* str, const GLint* len) { glShaderSource(s, c, str, len); if (GLS::on) GLS::shaderSource(s, c, str, len); }
inline void GLS_glCompileShader(GLuint s) { glCompileShader(s); if (GLS::on) GLS::compileShader(s); }
inline void GLS_glDeleteShader(GLuint s) { if (GLS::on) GLS::deleteShader(s); glDeleteShader(s); }
inline GLuint GLS_glCreateProgram() { GLuint id = glCreateProgram(); if (GLS::on) GLS::createProgram(id); return id; }
inline void GLS_glAttachShader(GLuint p, GLuint s) { glAttachShader(p, s); if (GLS::on) GLS::attachShader(p, s); }
inline void GLS_glLinkProgram(GLuint p) { glLinkProgram(p); if (GLS::on) GLS::linkProgram(p); }
inline void GLS_glDeleteProgram(GLuint p) { if (GLS::on) GLS::deleteProgram(p); glDeleteProgram(p); }
inline GLint GLS_glGetUniformLocation(GLuint p, const GLchar* name) { GLint l = glGetUniformLocation(p, name); if (GLS::on && l >= 0) GLS::uniformLoc(p, l, name); return l; }
inline void GLS_glTexImage2D(GLenum t, GLint lv, GLint in, GLsizei w, GLsizei h, GLint b, GLenum f, GLenum ty, const void* px) { glTexImage2D(t, lv, in, w, h, b, f, ty, px); if (GLS::on) GLS::texImage2D(t, lv, in, w, h, b, f, ty, px); }
inline void GLS_glTexSubImage2D(GLenum t, GLint lv, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty, const void* px) { glTexSubImage2D(t, lv, x, y, w, h, f, ty, px); if (GLS::on) GLS::texSubImage2D(t, lv, x, y, w, h, f, ty, px); }
inline void GLS_glTexStorage2D(GLenum t, GLsizei l, GLenum in, GLsizei w, GLsizei h) { glTexStorage2D(t, l, in, w, h); if (GLS::on) GLS::texStorage2D(t, l, in, w, h); }
inline void GLS_glTexParameteri(GLenum t, GLenum p, GLint v) { glTexParameteri(t, p, v); if (GLS::on) GLS::texParameteri(t, p, v); }
inline void GLS_glTexParameterf(GLenum t, GLenum p, GLfloat v) { glTexParameterf(t, p, v); if (GLS::on) GLS::texParameterf(t, p, v); }
inline void GLS_glSamplerParameteri(GLuint s, GLenum p, GLint v) { glSamplerParameteri(s, p, v); if (GLS::on) GLS::samplerParameteri(s, p, v); }
inline void GLS_glSamplerParameterf(GLuint s, GLenum p, GLfloat v) { glSamplerParameterf(s, p, v); if (GLS::on) GLS::samplerParameterf(s, p, v); }
inline void GLS_glGenerateMipmap(GLenum t) { glGenerateMipmap(t); if (GLS::on) GLS::generateMipmap(t); }
inline void GLS_glRenderbufferStorage(GLenum t, GLenum in, GLsizei w, GLsizei h) { glRenderbufferStorage(t, in, w, h); if (GLS::on) GLS::renderbufferStorage(t, in, w, h); }
inline void GLS_glFramebufferTexture2D(GLenum t, GLenum a, GLenum tt, GLuint tex, GLint l) { glFramebufferTexture2D(t, a, tt, tex, l); if (GLS::on) GLS::framebufferTexture2D(t, a, tt, tex, l); }
inline void GLS_glFramebufferRenderbuffer(GLenum t, GLenum a, GLenum rt, GLuint rb) { glFramebufferRenderbuffer(t, a, rt, rb); if (GLS::on) GLS::framebufferRenderbuffer(t, a, rt, rb); }
inline void GLS_glDrawBuffer(GLenum m) { glDrawBuffer(m); if (GLS::on) GLS::drawBuffer(m); }
inline void GLS_glDrawBuffers(GLsizei n, const GLenum* b) { glDrawBuffers(n, b); if (GLS::on) GLS::drawBuffers(n, b); }
inline void GLS_glReadBuffer(GLenum m) { glReadBuffer(m); if (GLS::on) GLS::readBuffer(m); }
inline void GLS_glBufferData(GLenum t, GLsizeiptr s, const void* d, GLenum u) { glBufferData(t, s, d, u); if (GLS::on) GLS::bufferData(t, s, d, u); }
// A dedicated scratch VBO whose contents are replaced in full before every
// draw. Keep the upload with the draw, not in the skipped-frame resources.
inline void GLS_uploadDrawVertices(GLsizeiptr size, const void* data) {
    glBufferData(GL_ARRAY_BUFFER, size, data, GL_DYNAMIC_DRAW);
    if (GLS::on) GLS::bufferData(GL_ARRAY_BUFFER, size, data, GL_DYNAMIC_DRAW, true);
}
inline void GLS_glBufferSubData(GLenum t, GLintptr o, GLsizeiptr s, const void* d) { glBufferSubData(t, o, s, d); if (GLS::on) GLS::bufferSubData(t, o, s, d); }
inline void GLS_glVertexAttribPointer(GLuint i, GLint s, GLenum t, GLboolean n, GLsizei st, const void* p) { glVertexAttribPointer(i, s, t, n, st, p); if (GLS::on) GLS::vertexAttribPointer(i, s, t, n, st, p); }
inline void GLS_glVertexAttribDivisor(GLuint i, GLuint divisor) {
    glVertexAttribDivisor(i, divisor);
    if (GLS::on) GLS::vertexAttribDivisor(i, divisor);
}
inline void GLS_glEnableVertexAttribArray(GLuint i) { glEnableVertexAttribArray(i); if (GLS::on) GLS::enableVertexAttrib(i, true); }
inline void GLS_glDisableVertexAttribArray(GLuint i) { glDisableVertexAttribArray(i); if (GLS::on) GLS::enableVertexAttrib(i, false); }
inline void GLS_glUniform1i(GLint l, GLint v) { glUniform1i(l, v); if (GLS::on) GLS::uniform(5, l, 1, &v); }
inline void GLS_glUniform1f(GLint l, GLfloat v) { glUniform1f(l, v); if (GLS::on) GLS::uniform(1, l, 1, &v); }
inline void GLS_glUniform2f(GLint l, GLfloat a, GLfloat b) { glUniform2f(l, a, b); if (GLS::on) { GLfloat v[2] = {a, b}; GLS::uniform(2, l, 1, v); } }
inline void GLS_glUniform3f(GLint l, GLfloat a, GLfloat b, GLfloat c) { glUniform3f(l, a, b, c); if (GLS::on) { GLfloat v[3] = {a, b, c}; GLS::uniform(3, l, 1, v); } }
inline void GLS_glUniform4f(GLint l, GLfloat a, GLfloat b, GLfloat c, GLfloat d) { glUniform4f(l, a, b, c, d); if (GLS::on) { GLfloat v[4] = {a, b, c, d}; GLS::uniform(4, l, 1, v); } }
inline void GLS_glUniformMatrix4fv(GLint l, GLsizei n, GLboolean tr, const GLfloat* v) { glUniformMatrix4fv(l, n, tr, v); if (GLS::on) GLS::uniform(tr ? 7 : 6, l, n, v); }
inline void GLS_glPixelStorei(GLenum p, GLint v) { glPixelStorei(p, v); if (GLS::on) GLS::pixelStorei(p, v); }

// Redirect the names: from here on every call in torch goes through the wrappers.
#undef glEnable
#define glEnable GLS_glEnable
#undef glDisable
#define glDisable GLS_glDisable
#undef glBlendFunc
#define glBlendFunc GLS_glBlendFunc
#undef glBlendFuncSeparate
#define glBlendFuncSeparate GLS_glBlendFuncSeparate
#undef glBlendEquationSeparate
#define glBlendEquationSeparate GLS_glBlendEquationSeparate
#undef glDepthFunc
#define glDepthFunc GLS_glDepthFunc
#undef glDepthMask
#define glDepthMask GLS_glDepthMask
#undef glColorMask
#define glColorMask GLS_glColorMask
#undef glCullFace
#define glCullFace GLS_glCullFace
#undef glFrontFace
#define glFrontFace GLS_glFrontFace
#undef glViewport
#define glViewport GLS_glViewport
#undef glScissor
#define glScissor GLS_glScissor
#undef glClearColor
#define glClearColor GLS_glClearColor
#undef glClearDepth
#define glClearDepth GLS_glClearDepth
#undef glClearStencil
#define glClearStencil GLS_glClearStencil
#undef glClear
#define glClear GLS_glClear
#undef glStencilFunc
#define glStencilFunc GLS_glStencilFunc
#undef glStencilOp
#define glStencilOp GLS_glStencilOp
#undef glStencilMask
#define glStencilMask GLS_glStencilMask
#undef glPolygonOffset
#define glPolygonOffset GLS_glPolygonOffset
#undef glLineWidth
#define glLineWidth GLS_glLineWidth
#undef glPolygonMode
#define glPolygonMode GLS_glPolygonMode
#undef glBindFramebuffer
#define glBindFramebuffer GLS_glBindFramebuffer
#undef glBindRenderbuffer
#define glBindRenderbuffer GLS_glBindRenderbuffer
#undef glUseProgram
#define glUseProgram GLS_glUseProgram
#undef glBindVertexArray
#define glBindVertexArray GLS_glBindVertexArray
#undef glBindBuffer
#define glBindBuffer GLS_glBindBuffer
#undef glActiveTexture
#define glActiveTexture GLS_glActiveTexture
#undef glBindTexture
#define glBindTexture GLS_glBindTexture
#undef glBindSampler
#define glBindSampler GLS_glBindSampler
#undef glBindBufferBase
#define glBindBufferBase GLS_glBindBufferBase
#undef glDrawArraysInstanced
#define glDrawArraysInstanced GLS_glDrawArraysInstanced
#undef glDrawArrays
#define glDrawArrays GLS_glDrawArrays
#undef glDrawElements
#define glDrawElements GLS_glDrawElements
#undef glMultiDrawElements
#define glMultiDrawElements GLS_glMultiDrawElements
#undef glBlitFramebuffer
#define glBlitFramebuffer GLS_glBlitFramebuffer
#undef glCopyTexSubImage2D
#define glCopyTexSubImage2D GLS_glCopyTexSubImage2D
#undef glGenTextures
#define glGenTextures GLS_glGenTextures
#undef glGenBuffers
#define glGenBuffers GLS_glGenBuffers
#undef glGenVertexArrays
#define glGenVertexArrays GLS_glGenVertexArrays
#undef glGenFramebuffers
#define glGenFramebuffers GLS_glGenFramebuffers
#undef glGenRenderbuffers
#define glGenRenderbuffers GLS_glGenRenderbuffers
#undef glGenSamplers
#define glGenSamplers GLS_glGenSamplers
#undef glDeleteTextures
#define glDeleteTextures GLS_glDeleteTextures
#undef glDeleteBuffers
#define glDeleteBuffers GLS_glDeleteBuffers
#undef glDeleteVertexArrays
#define glDeleteVertexArrays GLS_glDeleteVertexArrays
#undef glDeleteFramebuffers
#define glDeleteFramebuffers GLS_glDeleteFramebuffers
#undef glDeleteRenderbuffers
#define glDeleteRenderbuffers GLS_glDeleteRenderbuffers
#undef glDeleteSamplers
#define glDeleteSamplers GLS_glDeleteSamplers
#undef glCreateShader
#define glCreateShader GLS_glCreateShader
#undef glShaderSource
#define glShaderSource GLS_glShaderSource
#undef glCompileShader
#define glCompileShader GLS_glCompileShader
#undef glDeleteShader
#define glDeleteShader GLS_glDeleteShader
#undef glCreateProgram
#define glCreateProgram GLS_glCreateProgram
#undef glAttachShader
#define glAttachShader GLS_glAttachShader
#undef glLinkProgram
#define glLinkProgram GLS_glLinkProgram
#undef glDeleteProgram
#define glDeleteProgram GLS_glDeleteProgram
#undef glGetUniformLocation
#define glGetUniformLocation GLS_glGetUniformLocation
#undef glTexImage2D
#define glTexImage2D GLS_glTexImage2D
#undef glTexSubImage2D
#define glTexSubImage2D GLS_glTexSubImage2D
#undef glTexStorage2D
#define glTexStorage2D GLS_glTexStorage2D
#undef glTexParameteri
#define glTexParameteri GLS_glTexParameteri
#undef glTexParameterf
#define glTexParameterf GLS_glTexParameterf
#undef glSamplerParameteri
#define glSamplerParameteri GLS_glSamplerParameteri
#undef glSamplerParameterf
#define glSamplerParameterf GLS_glSamplerParameterf
#undef glGenerateMipmap
#define glGenerateMipmap GLS_glGenerateMipmap
#undef glRenderbufferStorage
#define glRenderbufferStorage GLS_glRenderbufferStorage
#undef glFramebufferTexture2D
#define glFramebufferTexture2D GLS_glFramebufferTexture2D
#undef glFramebufferRenderbuffer
#define glFramebufferRenderbuffer GLS_glFramebufferRenderbuffer
#undef glDrawBuffer
#define glDrawBuffer GLS_glDrawBuffer
#undef glDrawBuffers
#define glDrawBuffers GLS_glDrawBuffers
#undef glReadBuffer
#define glReadBuffer GLS_glReadBuffer
#undef glBufferData
#define glBufferData GLS_glBufferData
#undef glBufferSubData
#define glBufferSubData GLS_glBufferSubData
#undef glVertexAttribPointer
#define glVertexAttribPointer GLS_glVertexAttribPointer
#undef glVertexAttribDivisor
#define glVertexAttribDivisor GLS_glVertexAttribDivisor
#undef glEnableVertexAttribArray
#define glEnableVertexAttribArray GLS_glEnableVertexAttribArray
#undef glDisableVertexAttribArray
#define glDisableVertexAttribArray GLS_glDisableVertexAttribArray
#undef glUniform1i
#define glUniform1i GLS_glUniform1i
#undef glUniform1f
#define glUniform1f GLS_glUniform1f
#undef glUniform2f
#define glUniform2f GLS_glUniform2f
#undef glUniform3f
#define glUniform3f GLS_glUniform3f
#undef glUniform4f
#define glUniform4f GLS_glUniform4f
#undef glUniformMatrix4fv
#define glUniformMatrix4fv GLS_glUniformMatrix4fv
#undef glPixelStorei
#define glPixelStorei GLS_glPixelStorei
