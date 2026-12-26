/*
* Copyright (C) 2011 The Android Open Source Project
*
* Licensed under the Apache License, Version 2.0 (the "License");
* you may not use this file except in compliance with the License.
* You may obtain a copy of the License at
*
* http://www.apache.org/licenses/LICENSE-2.0
*
* Unless required by applicable law or agreed to in writing, software
* distributed under the License is distributed on an "AS IS" BASIS,
* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
* See the License for the specific language governing permissions and
* limitations under the License.
*/
// MODIFIED for RetroBox, 2026: const-correctness fix for newer compilers.

#include "GL2Encoder.h"
#include <assert.h>
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <unistd.h>
#include <stdint.h>

// First-frame trace: the 2.3 RS wallpapers (Fall/Galaxy) die with
// SIGSEGV before/at their first swap and guest debuggerd cannot
// ptrace, so there is no tombstone. Log the first GL2 ops that can
// dereference guest pointers (draw/attrib/buffer/shader/program) with
// their arguments; the last line in logcat before death localizes the
// fault, and the EGL crash handler adds pc/lr/fault-addr. Capped so
// steady-state rendering (Grass, SF) stays quiet after startup.
static void rbglGl2Trace(const char *fmt, ...)
{
    static volatile int s_count = 0;
    int n = __sync_fetch_and_add(&s_count, 1);
    if (n >= 256)
        return;
    char buf[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    ALOGE("rbgl gl2 #%d pid=%d %s", n, (int)getpid(), buf);
}

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

static GLubyte *gVendorString= (GLubyte *) "Android";
static GLubyte *gRendererString= (GLubyte *) "Android HW-GLES 2.0";
static GLubyte *gVersionString= (GLubyte *) "OpenGL ES 2.0";
static GLubyte *gExtensionsString= (GLubyte *) ""; // no extensions at this point;

#define SET_ERROR_IF(condition,err) if((condition)) {                            \
        ALOGE("%s:%s:%d GL error 0x%x\n", __FILE__, __FUNCTION__, __LINE__, err); \
        ctx->setError(err);                                    \
        return;                                                  \
    }

// m_state/m_shared are NULL when GL2 is called with no current
// context (version mismatch, makeCurrent(NO_CONTEXT) then one more
// RS frame, call on a thread that never made current).  The s_*
// overrides below used to dereference them directly (assert is not
// a guard: it aborts).  Log + GL error instead of guest SIGSEGV.
#define RBGL_REQUIRE_STATE_VOID(ctx) do { \
    if (!(ctx)->m_state || !(ctx)->m_shared) { \
        ALOGE("rbgl gl2 %s with no client state/shared (no current ctx?) pid=%d", \
              __FUNCTION__, (int)getpid()); \
        (ctx)->setError(GL_INVALID_OPERATION); \
        return; \
    } } while (0)
#define RBGL_REQUIRE_STATE(ctx, ret) do { \
    if (!(ctx)->m_state || !(ctx)->m_shared) { \
        ALOGE("rbgl gl2 %s with no client state/shared (no current ctx?) pid=%d", \
              __FUNCTION__, (int)getpid()); \
        (ctx)->setError(GL_INVALID_OPERATION); \
        return ret; \
    } } while (0)



#define RET_AND_SET_ERROR_IF(condition,err,ret) if((condition)) {                \
        ALOGE("%s:%s:%d GL error 0x%x\n", __FILE__, __FUNCTION__, __LINE__, err); \
        ctx->setError(err);                                    \
        return ret;                                              \
    }


GL2Encoder::GL2Encoder(IOStream *stream) : gl2_encoder_context_t(stream)
{
    m_initialized = false;
    m_state = NULL;
    m_error = GL_NO_ERROR;
    m_num_compressedTextureFormats = 0;
    m_compressedTextureFormats = NULL;
    //overrides
    m_glFlush_enc = set_glFlush(s_glFlush);
    m_glPixelStorei_enc = set_glPixelStorei(s_glPixelStorei);
    m_glGetString_enc = set_glGetString(s_glGetString);
    m_glBindBuffer_enc = set_glBindBuffer(s_glBindBuffer);
    m_glBufferData_enc = set_glBufferData(s_glBufferData);
    m_glBufferSubData_enc = set_glBufferSubData(s_glBufferSubData);
    m_glDeleteBuffers_enc = set_glDeleteBuffers(s_glDeleteBuffers);
    m_glDrawArrays_enc = set_glDrawArrays(s_glDrawArrays);
    m_glDrawElements_enc = set_glDrawElements(s_glDrawElements);
    m_glGetIntegerv_enc = set_glGetIntegerv(s_glGetIntegerv);
    m_glGetFloatv_enc = set_glGetFloatv(s_glGetFloatv);
    m_glGetBooleanv_enc = set_glGetBooleanv(s_glGetBooleanv);
    m_glVertexAttribPointer_enc = set_glVertexAttribPointer(s_glVertexAtrribPointer);
    m_glEnableVertexAttribArray_enc = set_glEnableVertexAttribArray(s_glEnableVertexAttribArray);
    m_glDisableVertexAttribArray_enc = set_glDisableVertexAttribArray(s_glDisableVertexAttribArray);
    m_glGetVertexAttribiv_enc = set_glGetVertexAttribiv(s_glGetVertexAttribiv);
    m_glGetVertexAttribfv_enc = set_glGetVertexAttribfv(s_glGetVertexAttribfv);
    m_glGetVertexAttribPointerv = set_glGetVertexAttribPointerv(s_glGetVertexAttribPointerv);
    set_glShaderSource(s_glShaderSource);
    set_glFinish(s_glFinish);
    m_glGetError_enc = set_glGetError(s_glGetError);
    m_glLinkProgram_enc = set_glLinkProgram(s_glLinkProgram);
    m_glDeleteProgram_enc = set_glDeleteProgram(s_glDeleteProgram);
    m_glGetUniformiv_enc = set_glGetUniformiv(s_glGetUniformiv);
    m_glGetUniformfv_enc = set_glGetUniformfv(s_glGetUniformfv);
    m_glCreateProgram_enc = set_glCreateProgram(s_glCreateProgram);
    m_glCreateShader_enc = set_glCreateShader(s_glCreateShader);
    m_glDeleteShader_enc = set_glDeleteShader(s_glDeleteShader);
    m_glAttachShader_enc = set_glAttachShader(s_glAttachShader);
    m_glDetachShader_enc = set_glDetachShader(s_glDetachShader);
    m_glGetUniformLocation_enc = set_glGetUniformLocation(s_glGetUniformLocation);
    m_glUseProgram_enc = set_glUseProgram(s_glUseProgram);

    m_glUniform1f_enc = set_glUniform1f(s_glUniform1f);
    m_glUniform1fv_enc = set_glUniform1fv(s_glUniform1fv);
    m_glUniform1i_enc = set_glUniform1i(s_glUniform1i);
    m_glUniform1iv_enc = set_glUniform1iv(s_glUniform1iv);
    m_glUniform2f_enc = set_glUniform2f(s_glUniform2f);
    m_glUniform2fv_enc = set_glUniform2fv(s_glUniform2fv);
    m_glUniform2i_enc = set_glUniform2i(s_glUniform2i);
    m_glUniform2iv_enc = set_glUniform2iv(s_glUniform2iv);
    m_glUniform3f_enc = set_glUniform3f(s_glUniform3f);
    m_glUniform3fv_enc = set_glUniform3fv(s_glUniform3fv);
    m_glUniform3i_enc = set_glUniform3i(s_glUniform3i);
    m_glUniform3iv_enc = set_glUniform3iv(s_glUniform3iv);
    m_glUniform4f_enc = set_glUniform4f(s_glUniform4f);
    m_glUniform4fv_enc = set_glUniform4fv(s_glUniform4fv);
    m_glUniform4i_enc = set_glUniform4i(s_glUniform4i);
    m_glUniform4iv_enc = set_glUniform4iv(s_glUniform4iv);
    m_glUniformMatrix2fv_enc = set_glUniformMatrix2fv(s_glUniformMatrix2fv);
    m_glUniformMatrix3fv_enc = set_glUniformMatrix3fv(s_glUniformMatrix3fv);
    m_glUniformMatrix4fv_enc = set_glUniformMatrix4fv(s_glUniformMatrix4fv);

    m_glActiveTexture_enc = set_glActiveTexture(s_glActiveTexture);
    m_glBindTexture_enc = set_glBindTexture(s_glBindTexture);
    m_glDeleteTextures_enc = set_glDeleteTextures(s_glDeleteTextures);
    m_glGetTexParameterfv_enc = set_glGetTexParameterfv(s_glGetTexParameterfv);
    m_glGetTexParameteriv_enc = set_glGetTexParameteriv(s_glGetTexParameteriv);
    m_glTexParameterf_enc = set_glTexParameterf(s_glTexParameterf);
    m_glTexParameterfv_enc = set_glTexParameterfv(s_glTexParameterfv);
    m_glTexParameteri_enc = set_glTexParameteri(s_glTexParameteri);
    m_glTexParameteriv_enc = set_glTexParameteriv(s_glTexParameteriv);
    m_glTexImage2D_enc = set_glTexImage2D(s_glTexImage2D);
    m_glTexSubImage2D_enc = set_glTexSubImage2D(s_glTexSubImage2D);
    m_glCompressedTexImage2D_enc =
        set_glCompressedTexImage2D(s_glCompressedTexImage2D);
    m_glCompressedTexSubImage2D_enc =
        set_glCompressedTexSubImage2D(s_glCompressedTexSubImage2D);
    m_glCopyTexImage2D_enc = set_glCopyTexImage2D(s_glCopyTexImage2D);
    m_glCopyTexSubImage2D_enc =
        set_glCopyTexSubImage2D(s_glCopyTexSubImage2D);
    m_glGenerateMipmap_enc = set_glGenerateMipmap(s_glGenerateMipmap);
}

GL2Encoder::~GL2Encoder()
{
    delete m_compressedTextureFormats;
}

GLenum GL2Encoder::s_glGetError(void * self)
{
    GL2Encoder *ctx = (GL2Encoder *)self;
    GLenum err = ctx->getError();
    if(err != GL_NO_ERROR) {
        ctx->setError(GL_NO_ERROR);
        return err;
    }

    GLenum hostErr = ctx->m_glGetError_enc(self);
    // Sentinel: a value outside the GL error set means the
    // readback stream is desynced or the connection is dead, not
    // a real GL error.  Log capped, with pid, so the next run
    // distinguishes the two instead of flooding logcat.
    switch (hostErr) {
    case GL_NO_ERROR: case GL_INVALID_ENUM: case GL_INVALID_VALUE:
    case GL_INVALID_OPERATION: case GL_OUT_OF_MEMORY:
    case GL_INVALID_FRAMEBUFFER_OPERATION:
        break;
    default: {
        static volatile int s_badErrLog = 0;
        if (__sync_fetch_and_add(&s_badErrLog, 1) < 16)
            ALOGE("rbgl glGetError implausible 0x%x pid=%d "
                  "(readback desync or dead connection)",
                  hostErr, (int)getpid());
        break;
    }
    }
    return hostErr;
}

void GL2Encoder::s_glFlush(void *self)
{
    GL2Encoder *ctx = (GL2Encoder *) self;
    ctx->m_glFlush_enc(self);
    ctx->m_stream->flush();
}

const GLubyte *GL2Encoder::s_glGetString(void *self, GLenum name)
{
    GLubyte *retval =  (GLubyte *) "";
    switch(name) {
    case GL_VENDOR:
        retval = gVendorString;
        break;
    case GL_RENDERER:
        retval = gRendererString;
        break;
    case GL_VERSION:
        retval = gVersionString;
        break;
    case GL_EXTENSIONS:
        retval = gExtensionsString;
        break;
    }
    return retval;
}

void GL2Encoder::s_glPixelStorei(void *self, GLenum param, GLint value)
{
    GL2Encoder *ctx = (GL2Encoder *)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    ctx->m_glPixelStorei_enc(ctx, param, value);
    assert(ctx->m_state != NULL);
    ctx->m_state->setPixelStore(param, value);
}


void GL2Encoder::s_glBindBuffer(void *self, GLenum target, GLuint id)
{
    GL2Encoder *ctx = (GL2Encoder *) self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    rbglGl2Trace("glBindBuffer target=0x%x id=%u", target, id);
    // An invalid target used to be forwarded to the host while the
    // guest state silently kept the old binding: guest and host
    // ARRAY/ELEMENT bindings then diverged for every later draw.
    SET_ERROR_IF(target != GL_ARRAY_BUFFER &&
                 target != GL_ELEMENT_ARRAY_BUFFER, GL_INVALID_ENUM);
    ctx->m_state->bindBuffer(target, id);
    ctx->m_glBindBuffer_enc(self, target, id);
}

void GL2Encoder::s_glBufferData(void * self, GLenum target, GLsizeiptr size, const GLvoid * data, GLenum usage)
{
    GL2Encoder *ctx = (GL2Encoder *) self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    rbglGl2Trace("glBufferData target=0x%x size=%d data=%p usage=0x%x",
            target, (int)size, data, usage);
    SET_ERROR_IF(target != GL_ARRAY_BUFFER &&
                 target != GL_ELEMENT_ARRAY_BUFFER, GL_INVALID_ENUM);
    GLuint bufferId = ctx->m_state->getBuffer(target);
    SET_ERROR_IF(bufferId==0, GL_INVALID_OPERATION);
    SET_ERROR_IF(size<0, GL_INVALID_VALUE);

    ctx->m_shared->updateBufferData(bufferId, size, (void*)data);
    ctx->m_glBufferData_enc(self, target, size, data, usage);
}

void GL2Encoder::s_glBufferSubData(void * self, GLenum target, GLintptr offset, GLsizeiptr size, const GLvoid * data)
{
    GL2Encoder *ctx = (GL2Encoder *) self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    SET_ERROR_IF(target != GL_ARRAY_BUFFER &&
                 target != GL_ELEMENT_ARRAY_BUFFER, GL_INVALID_ENUM);
    GLuint bufferId = ctx->m_state->getBuffer(target);
    SET_ERROR_IF(bufferId==0, GL_INVALID_OPERATION);
    // subUpdateBufferData memcpy's from data: NULL with size>0 is a
    // guest SIGSEGV here, not a GL error the app can see.
    SET_ERROR_IF(size > 0 && data == NULL, GL_INVALID_VALUE);

    GLenum res = ctx->m_shared->subUpdateBufferData(bufferId, offset, size, (void*)data);
    SET_ERROR_IF(res, res);

    ctx->m_glBufferSubData_enc(self, target, offset, size, data);
}

void GL2Encoder::s_glDeleteBuffers(void * self, GLsizei n, const GLuint * buffers)
{
    GL2Encoder *ctx = (GL2Encoder *) self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    SET_ERROR_IF(n<0, GL_INVALID_VALUE);
    SET_ERROR_IF(n>0 && buffers==NULL, GL_INVALID_VALUE);
    for (int i=0; i<n; i++) {
        ctx->m_shared->deleteBufferData(buffers[i]);
        // Real GL unbinds a deleted buffer.  Guest state kept the
        // name bound, so sendVertexAttributes' restore-bind (and the
        // offset rescue) resurrected the freed name on the host as a
        // new empty buffer.  Attrib bufferObject refs are kept, as
        // in real GL; the draw path checks BufferData presence.
        if (buffers[i] != 0 &&
                buffers[i] == ctx->m_state->currentArrayVbo())
            ctx->m_state->bindBuffer(GL_ARRAY_BUFFER, 0);
        if (buffers[i] != 0 &&
                buffers[i] == ctx->m_state->currentIndexVbo())
            ctx->m_state->bindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        ctx->m_glDeleteBuffers_enc(self,1,&buffers[i]);
    }
}

void GL2Encoder::s_glVertexAtrribPointer(void *self, GLuint indx, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const GLvoid * ptr)
{
    GL2Encoder *ctx = (GL2Encoder *)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    rbglGl2Trace("glVertexAttribPointer indx=%u size=%d type=0x%x stride=%d ptr=%p arrayVbo=%u",
            indx, size, type, stride, ptr,
            ctx->m_state ? ctx->m_state->currentArrayVbo() : 0);
    // Recording an invalid attrib (size outside 1..4, negative
    // stride, unknown type) made elementSize garbage and the draw
    // packer memcpy with it.  Real GL errors and keeps old state.
    if (indx >= (GLuint)ctx->m_state->nLocations() ||
            size < 1 || size > 4 || stride < 0) {
        ALOGE("rbgl gl2 glVertexAttribPointer invalid indx=%u size=%d "
              "stride=%d, ignoring", indx, size, stride);
        ctx->setError(GL_INVALID_VALUE);
        return;
    }
    switch (type) {
    case GL_BYTE: case GL_UNSIGNED_BYTE:
    case GL_SHORT: case GL_UNSIGNED_SHORT:
    case GL_FLOAT: case GL_FIXED: case GL_HALF_FLOAT_OES:
        break;
    default:
        ALOGE("rbgl gl2 glVertexAttribPointer invalid type=0x%x, "
              "ignoring", type);
        ctx->setError(GL_INVALID_ENUM);
        return;
    }
    ctx->m_state->setState(indx, size, type, normalized, stride, ptr);
}

void GL2Encoder::s_glGetIntegerv(void *self, GLenum param, GLint *ptr)
{
    GL2Encoder *ctx = (GL2Encoder *) self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    assert(ctx->m_state != NULL);
    GLClientState* state = ctx->m_state;

    switch (param) {
    case GL_NUM_SHADER_BINARY_FORMATS:
        *ptr = 0;
        break;
    case GL_SHADER_BINARY_FORMATS:
        // do nothing
        break;

    case GL_COMPRESSED_TEXTURE_FORMATS: {
        GLint *compressedTextureFormats = ctx->getCompressedTextureFormats();
        if (ctx->m_num_compressedTextureFormats > 0 &&
                compressedTextureFormats != NULL) {
            memcpy(ptr, compressedTextureFormats,
                    ctx->m_num_compressedTextureFormats * sizeof(GLint));
        }
        break;
    }

    case GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS:
    case GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS:
    case GL_MAX_TEXTURE_IMAGE_UNITS:
        ctx->m_glGetIntegerv_enc(self, param, ptr);
        *ptr = MIN(*ptr, GLClientState::MAX_TEXTURE_UNITS);
        break;

    case GL_TEXTURE_BINDING_2D:
        *ptr = state->getBoundTexture(GL_TEXTURE_2D);
        break;
    case GL_TEXTURE_BINDING_EXTERNAL_OES:
        *ptr = state->getBoundTexture(GL_TEXTURE_EXTERNAL_OES);
        break;

    default:
        if (!ctx->m_state->getClientStateParameter<GLint>(param, ptr)) {
            ctx->m_glGetIntegerv_enc(self, param, ptr);
        }
        break;
    }
}


void GL2Encoder::s_glGetFloatv(void *self, GLenum param, GLfloat *ptr)
{
    GL2Encoder *ctx = (GL2Encoder *)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    assert(ctx->m_state != NULL);
    GLClientState* state = ctx->m_state;

    switch (param) {
    case GL_NUM_SHADER_BINARY_FORMATS:
        *ptr = 0;
        break;
    case GL_SHADER_BINARY_FORMATS:
        // do nothing
        break;

    case GL_COMPRESSED_TEXTURE_FORMATS: {
        GLint *compressedTextureFormats = ctx->getCompressedTextureFormats();
        if (ctx->m_num_compressedTextureFormats > 0 &&
                compressedTextureFormats != NULL) {
            for (int i = 0; i < ctx->m_num_compressedTextureFormats; i++) {
                ptr[i] = (GLfloat) compressedTextureFormats[i];
            }
        }
        break;
    }

    case GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS:
    case GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS:
    case GL_MAX_TEXTURE_IMAGE_UNITS:
        ctx->m_glGetFloatv_enc(self, param, ptr);
        *ptr = MIN(*ptr, (GLfloat)GLClientState::MAX_TEXTURE_UNITS);
        break;

    case GL_TEXTURE_BINDING_2D:
        *ptr = (GLfloat)state->getBoundTexture(GL_TEXTURE_2D);
        break;
    case GL_TEXTURE_BINDING_EXTERNAL_OES:
        *ptr = (GLfloat)state->getBoundTexture(GL_TEXTURE_EXTERNAL_OES);
        break;

    default:
        if (!ctx->m_state->getClientStateParameter<GLfloat>(param, ptr)) {
            ctx->m_glGetFloatv_enc(self, param, ptr);
        }
        break;
    }
}


void GL2Encoder::s_glGetBooleanv(void *self, GLenum param, GLboolean *ptr)
{
    GL2Encoder *ctx = (GL2Encoder *)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    assert(ctx->m_state != NULL);
    GLClientState* state = ctx->m_state;

    switch (param) {
    case GL_NUM_SHADER_BINARY_FORMATS:
        *ptr = GL_FALSE;
        break;
    case GL_SHADER_BINARY_FORMATS:
        // do nothing
        break;

    case GL_COMPRESSED_TEXTURE_FORMATS: {
        GLint *compressedTextureFormats = ctx->getCompressedTextureFormats();
        if (ctx->m_num_compressedTextureFormats > 0 &&
                compressedTextureFormats != NULL) {
            for (int i = 0; i < ctx->m_num_compressedTextureFormats; i++) {
                ptr[i] = compressedTextureFormats[i] != 0 ? GL_TRUE : GL_FALSE;
            }
        }
        break;
    }

    case GL_TEXTURE_BINDING_2D:
        *ptr = state->getBoundTexture(GL_TEXTURE_2D) != 0 ? GL_TRUE : GL_FALSE;
        break;
    case GL_TEXTURE_BINDING_EXTERNAL_OES:
        *ptr = state->getBoundTexture(GL_TEXTURE_EXTERNAL_OES) != 0
                ? GL_TRUE : GL_FALSE;
        break;

    default:
        if (!ctx->m_state->getClientStateParameter<GLboolean>(param, ptr)) {
            ctx->m_glGetBooleanv_enc(self, param, ptr);
        }
        break;
    }
}


void GL2Encoder::s_glEnableVertexAttribArray(void *self, GLuint index)
{
    GL2Encoder *ctx = (GL2Encoder *)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    rbglGl2Trace("glEnableVertexAttribArray index=%u", index);
    if (index >= (GLuint)ctx->m_state->nLocations()) {
        ALOGE("rbgl gl2 glEnableVertexAttribArray index=%u out of "
              "range, ignoring", index);
        ctx->setError(GL_INVALID_VALUE);
        return;
    }
    ctx->m_state->enable(index, 1);
}

void GL2Encoder::s_glDisableVertexAttribArray(void *self, GLuint index)
{
    GL2Encoder *ctx = (GL2Encoder *)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    rbglGl2Trace("glDisableVertexAttribArray index=%u", index);
    if (index >= (GLuint)ctx->m_state->nLocations()) {
        ALOGE("rbgl gl2 glDisableVertexAttribArray index=%u out of "
              "range, ignoring", index);
        ctx->setError(GL_INVALID_VALUE);
        return;
    }
    ctx->m_state->enable(index, 0);
}


void GL2Encoder::s_glGetVertexAttribiv(void *self, GLuint index, GLenum pname, GLint *params)
{
    GL2Encoder *ctx = (GL2Encoder *)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    assert(ctx->m_state);

    if (!ctx->m_state->getVertexAttribParameter<GLint>(index, pname, params)) {
        ctx->m_glGetVertexAttribiv_enc(self, index, pname, params);
    }
}

void GL2Encoder::s_glGetVertexAttribfv(void *self, GLuint index, GLenum pname, GLfloat *params)
{
    GL2Encoder *ctx = (GL2Encoder *)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    assert(ctx->m_state);

    if (!ctx->m_state->getVertexAttribParameter<GLfloat>(index, pname, params)) {
        ctx->m_glGetVertexAttribfv_enc(self, index, pname, params);
    }
}

void GL2Encoder::s_glGetVertexAttribPointerv(void *self, GLuint index, GLenum pname, GLvoid **pointer)
{
    GL2Encoder *ctx = (GL2Encoder *)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    if (ctx->m_state == NULL) return;

    const GLClientState::VertexAttribState *va_state = ctx->m_state->getState(index);
    if (va_state != NULL) {
        *pointer = va_state->data;
    }
}


// An enabled attrib whose recorded bufferObject is 0 but whose data
// pointer is a small integer (0, 4, ...) is not a client array: the
// pointer is a VBO offset.  This happens when glVertexAttribPointer
// was recorded before the array buffer was bound (or the capture was
// lost across a context/state switch), while the draw itself has the
// VBO bound (Galaxy: attribs at offsets 0/4, arrayVbo=1, a 192000-byte
// BufferData for 12000 points at stride 16).  The old code took the
// client-array branch and glUtilsPackPointerData memcpy'd from
// address 0/4 -- a page-aligned SIGSEGV with pc in the encoder.  The
// previous guard only caught data==NULL, so offset 4 slipped through,
// and skipping offset 0 left the host attrib enabled with a stale
// pointer.  Resolve the effective buffer instead: a small-integer
// pointer with an array buffer bound at draw time is an offset into
// that buffer; with nothing bound it is invalid and the attrib is
// disabled on the host rather than dereferenced.  Hardening below
// also rescues offsets >= 4096 that fit the bound buffer for the
// drawn range, and refuses buffers with no BufferData copy (never
// filled / deleted) or a range that overruns the buffer.
static bool rbglIsOffsetPointer(const void *data)
{
    return (uintptr_t)data < 4096;
}

// Classification only (drawElements immediate/indirect split): the
// <4096 rescue.  The >=4096 offset rescue below needs the touched
// vertex range, which drawElements classification does not have yet;
// such attribs classify as immediate there, which routes them through
// the adjustIndices path where the range is known.
static GLuint rbglEffectiveBufferObject(GLClientState *clientState,
        const GLClientState::VertexAttribState *state)
{
    if (state->bufferObject != 0)
        return state->bufferObject;
    if (rbglIsOffsetPointer(state->data))
        return clientState->currentArrayVbo();
    return 0;
}

// Size of the guest-side BufferData copy, or -1 when there is none
// (buffer never filled via glBufferData, or deleted: deleteBufferData
// drops the copy).  Binding such a name on the host would resurrect
// a deleted name as a new empty buffer / offset into nothing.
static GLsizeiptr rbglBufferSize(GLSharedGroup *shared, GLuint id)
{
    if (!shared || id == 0)
        return -1;
    BufferData *buf = shared->getBufferData(id);
    return buf ? buf->m_size : -1;
}

static bool rbglAttribRangeFits(
        const GLClientState::VertexAttribState *state,
        GLint first, GLsizei count, GLsizeiptr bufSize)
{
    if (count <= 0)
        return true;
    uint64_t stride = state->stride == 0
        ? state->elementSize : (uint64_t)state->stride;
    uint64_t lastVertex = (uint64_t)(uint32_t)first + (uint64_t)count - 1;
    uint64_t end = (uint64_t)(uintptr_t)state->data
        + stride * lastVertex + state->elementSize;
    return end <= (uint64_t)bufSize;
}

void GL2Encoder::sendVertexAttributes(GLint first, GLsizei count,
        bool vertexRangeKnown)
{
    if (!m_state || first < 0 || count < 0)
        return;

    // Only attribs the current program actually consumes may be
    // packed.  An enabled array left over from a previous program
    // (Galaxy: quad program's attrib4 client array, stride 8) is
    // never read by the host for the new program, but packing it
    // with the new draw's count reads count*stride bytes from a
    // buffer sized for the old draw -- straight through the guest
    // heap/stack into an unmapped page.  Real GL ignores enabled
    // non-active arrays; mirror that: skip the pack and disable the
    // array on the host (a later program that uses it re-enables
    // below, every draw).  Generic attrib values are untouched and
    // still apply, as in real GL.
    unsigned long long activeMask = 0;
    bool activeKnown = activeAttribMask(&activeMask);

    for (int i = 0; i < m_state->nLocations(); i++) {
        bool enableDirty;
        const GLClientState::VertexAttribState *state = m_state->getStateAndEnableDirty(i, &enableDirty);

        if (!state) {
            continue;
        }
        if (!enableDirty && !state->enabled) {
            continue;
        }

        if (state->enabled && activeKnown &&
                i < 64 && !(activeMask & (1ULL << i))) {
            static volatile int s_skipLog = 0;
            if (__sync_fetch_and_add(&s_skipLog, 1) < 16)
                ALOGE("rbgl gl2 sendVertexAttributes: attrib %d "
                      "enabled but not active in program %d "
                      "(mask=0x%llx), skipping pack count=%d",
                      i, m_state->currentProgram(), activeMask,
                      count);
            m_glDisableVertexAttribArray_enc(this, i);
            continue;
        }

        if (state->enabled) {
            GLuint recorded = state->bufferObject;
            GLuint bufferObject = rbglEffectiveBufferObject(m_state, state);
            bool rescued = (recorded == 0 && bufferObject != 0);
            if (bufferObject == 0 && vertexRangeKnown &&
                    !rbglIsOffsetPointer(state->data)) {
                // Offset >= 4096 with the capture lost (non-interleaved
                // attribs: e.g. colours at offset 144000): the <4096
                // rule alone packs from address 144000.  Rescue when
                // the value fits inside the currently bound buffer
                // for exactly this vertex range; a real client array
                // pointer (heap/stack/lib .rodata) is far above the
                // buffer size and stays client.
                GLuint cur = m_state->currentArrayVbo();
                GLsizeiptr curSize = rbglBufferSize(m_shared.Ptr(), cur);
                if (cur != 0 && curSize > 0 &&
                        (uint64_t)(uintptr_t)state->data < (uint64_t)curSize &&
                        rbglAttribRangeFits(state, first, count, curSize)) {
                    bufferObject = cur;
                    rescued = true;
                }
            }
            if (bufferObject == 0 && rbglIsOffsetPointer(state->data)) {
                ALOGE("rbgl gl2 sendVertexAttributes: attrib %d enabled "
                      "with offset-like data %p and no array buffer, "
                      "disabling", i, state->data);
                m_glDisableVertexAttribArray_enc(this, i);
                continue;
            }
            if (bufferObject != 0) {
                GLsizeiptr bufSize = rbglBufferSize(m_shared.Ptr(),
                        bufferObject);
                if (bufSize <= 0 || (vertexRangeKnown &&
                        !rbglAttribRangeFits(state, first, count, bufSize))) {
                    ALOGE("rbgl gl2 sendVertexAttributes: attrib %d buf=%u "
                          "recorded=%u data=%p bufSize=%d first=%d "
                          "count=%d does not fit, disabling",
                          i, bufferObject, recorded, state->data,
                          (int)bufSize, first, count);
                    m_glDisableVertexAttribArray_enc(this, i);
                    continue;
                }
            }
            uint64_t datalen = (uint64_t)state->elementSize * (uint64_t)count;
            if (bufferObject == 0 && datalen > 0xffffffffULL) {
                ALOGE("rbgl gl2 sendVertexAttributes: attrib %d client "
                      "datalen overflow elem=%u count=%d, disabling",
                      i, state->elementSize, count);
                m_glDisableVertexAttribArray_enc(this, i);
                continue;
            }
            // Enabled attribs are re-enabled on the host every draw:
            // a previous draw may have guard-disabled this attrib
            // while the guest enable state never toggled.
            m_glEnableVertexAttribArray_enc(this, i);

            int stride = state->stride == 0 ? state->elementSize : state->stride;
            int64_t firstIndex = (int64_t)stride * (int64_t)first;

            rbglGl2Trace("sendVertexAttributes attrib=%d buf=%u recorded=%u "
                    "rescued=%d data=%p stride=%d elem=%u first=%d count=%d",
                    i, bufferObject, recorded, rescued ? 1 : 0, state->data,
                    state->stride, state->elementSize, first, count);

            if (bufferObject == 0) {
                // Client array: unbind ARRAY_BUFFER on the host first
                // (restore guest binding after) or the decoder's
                // glVertexAttribPointer captures the guest VBO and
                // reads the stored copy's address as an offset.
                this->m_glBindBuffer_enc(this, GL_ARRAY_BUFFER, 0);
                this->glVertexAttribPointerData(this, i, state->size, state->type, state->normalized, state->stride,
                                                (unsigned char *)state->data + firstIndex, (GLuint)datalen);
                this->m_glBindBuffer_enc(this, GL_ARRAY_BUFFER, m_state->currentArrayVbo());
            } else {
                this->m_glBindBuffer_enc(this, GL_ARRAY_BUFFER, bufferObject);
                this->glVertexAttribPointerOffset(this, i, state->size, state->type, state->normalized, state->stride,
                                                  (GLuint)((uintptr_t)state->data + (uintptr_t)firstIndex));
                this->m_glBindBuffer_enc(this, GL_ARRAY_BUFFER, m_state->currentArrayVbo());
            }
        } else {
            this->m_glDisableVertexAttribArray_enc(this, i);
        }
    }
}

void GL2Encoder::s_glDrawArrays(void *self, GLenum mode, GLint first, GLsizei count)
{
    GL2Encoder *ctx = (GL2Encoder *)self;
    rbglGl2Trace("glDrawArrays mode=0x%x first=%d count=%d", mode, first, count);
    RBGL_REQUIRE_STATE_VOID(ctx);
    SET_ERROR_IF(count < 0 || first < 0, GL_INVALID_VALUE);
    if (count == 0) return;
    ctx->sendVertexAttributes(first, count);
    ctx->m_glDrawArrays_enc(ctx, mode, 0, count);
    // Completion line: distinguishes "died packing/drawing" from
    // "died in the following swap" in the first-frame trace.
    rbglGl2Trace("glDrawArrays done count=%d", count);
}


void GL2Encoder::s_glDrawElements(void *self, GLenum mode, GLsizei count, GLenum type, const void *indices)
{
    GL2Encoder *ctx = (GL2Encoder *)self;
    rbglGl2Trace("glDrawElements mode=0x%x count=%d type=0x%x indices=%p idxVbo=%u",
            mode, count, type, indices,
            ctx->m_state ? ctx->m_state->currentIndexVbo() : 0);
    RBGL_REQUIRE_STATE_VOID(ctx);
    SET_ERROR_IF(count<0, GL_INVALID_VALUE);
    if (count == 0) return;
    // Validate the index type before any host binding side effect:
    // the old code unbound ELEMENT_ARRAY_BUFFER first and only hit
    // "unsupported type" in the minmax switch, leaving guest/host
    // index bindings diverged on the error exit.
    switch (type) {
    case GL_BYTE: case GL_UNSIGNED_BYTE:
    case GL_SHORT: case GL_UNSIGNED_SHORT:
        break;
    default:
        ALOGE("rbgl gl2 glDrawElements unsupported index type=0x%x, "
              "ignoring draw", type);
        ctx->setError(GL_INVALID_ENUM);
        return;
    }

    bool has_immediate_arrays = false;
    bool has_indirect_arrays = false;
    int nLocations = ctx->m_state->nLocations();
    // Residual enabled arrays the program does not consume must not
    // force the client-array path (or be packed) either.
    unsigned long long activeMask = 0;
    bool activeKnown = ctx->activeAttribMask(&activeMask);

    for (int i = 0; i < nLocations; i++) {
        const GLClientState::VertexAttribState *state = ctx->m_state->getState(i);
        if (state && state->enabled &&
                !(activeKnown && i < 64 &&
                  !(activeMask & (1ULL << i)))) {
            if (rbglEffectiveBufferObject(ctx->m_state, state) != 0) {
                has_indirect_arrays = true;
            } else if (!rbglIsOffsetPointer(state->data)) {
                // Includes >=4096 offsets with lost capture: they
                // route through adjustIndices, where sendVertex-
                // Attributes can rescue them with the true range.
                has_immediate_arrays = true;
            }
        }
    }

    if (!has_immediate_arrays && !has_indirect_arrays) {
        // Nothing enabled that the program consumes: a draw fed
        // purely by generic attrib values is legal ES2, and residual
        // / offset-like arrays are swept disabled by
        // sendVertexAttributes.  Draw anyway instead of erroring;
        // the index path below still validates its own range.
        rbglGl2Trace("glDrawElements generic-only count=%d", count);
    }

    GLuint guestIndexVbo = ctx->m_state->currentIndexVbo();
    bool adjustIndices = true;
    if (guestIndexVbo != 0) {
        BufferData *buf = ctx->m_shared->getBufferData(guestIndexVbo);
        if (!buf || buf->m_size <= 0) {
            ALOGE("rbgl gl2 glDrawElements: index VBO %u has no "
                  "BufferData, ignoring draw", guestIndexVbo);
            ctx->setError(GL_INVALID_OPERATION);
            return;
        }
        if ((GLintptr)indices < 0 ||
                (uint64_t)(uintptr_t)indices +
                    (uint64_t)count * glSizeof(type) > (uint64_t)buf->m_size) {
            ALOGE("rbgl gl2 glDrawElements: index VBO range off=%p "
                  "count=%d type=0x%x exceeds BufferData size=%d, "
                  "ignoring draw", indices, count, type, (int)buf->m_size);
            ctx->setError(GL_INVALID_OPERATION);
            return;
        }
        if (!has_immediate_arrays) {
            // count is the index count, not the vertex span.
            ctx->sendVertexAttributes(0, count, false);
            ctx->m_glBindBuffer_enc(self, GL_ELEMENT_ARRAY_BUFFER, guestIndexVbo);
            ctx->glDrawElementsOffset(ctx, mode, count, type,
                    (GLuint)(uintptr_t)indices);
            rbglGl2Trace("glDrawElements done offset count=%d", count);
            adjustIndices = false;
        } else {
            if (!buf->m_fixedBuffer.ptr()) {
                ALOGE("rbgl gl2 glDrawElements: index VBO %u copy is "
                      "empty, ignoring draw", guestIndexVbo);
                ctx->setError(GL_INVALID_OPERATION);
                return;
            }
            indices = (void*)((GLintptr)buf->m_fixedBuffer.ptr() +
                    (GLintptr)indices);
        }
    }
    if (adjustIndices) {
        if (rbglIsOffsetPointer(indices)) {
            ALOGE("rbgl gl2 glDrawElements: offset-like client indices "
                  "%p count=%d, ignoring draw", indices, count);
            ctx->setError(GL_INVALID_OPERATION);
            return;
        }
        void *adjustedIndices = (void*)indices;
        int minIndex = 0, maxIndex = 0;

        switch(type) {
        case GL_BYTE:
        case GL_UNSIGNED_BYTE:
            GLUtils::minmax<unsigned char>((unsigned char *)indices, count, &minIndex, &maxIndex);
            if (minIndex != 0) {
                adjustedIndices =  ctx->m_fixedBuffer.alloc(glSizeof(type) * count);
                GLUtils::shiftIndices<unsigned char>((unsigned char *)indices,
                                                 (unsigned char *)adjustedIndices,
                                                 count, -minIndex);
            }
            break;
        case GL_SHORT:
        case GL_UNSIGNED_SHORT:
            GLUtils::minmax<unsigned short>((unsigned short *)indices, count, &minIndex, &maxIndex);
            if (minIndex != 0) {
                adjustedIndices = ctx->m_fixedBuffer.alloc(glSizeof(type) * count);
                GLUtils::shiftIndices<unsigned short>((unsigned short *)indices,
                                                  (unsigned short *)adjustedIndices,
                                                  count, -minIndex);
            }
            break;
        default:
            break;  // validated above
        }
        ctx->sendVertexAttributes(minIndex, maxIndex - minIndex + 1);
        // glDrawElementsData's decoder passes a host pointer: with an
        // ELEMENT buffer bound on the host it would be read as an
        // offset.  Unbind for the draw, then restore the guest
        // binding -- the old code left the host unbound while guest
        // state still had the index VBO, so a later glBufferData on
        // ELEMENT_ARRAY_BUFFER went to no buffer on the host.
        ctx->m_glBindBuffer_enc(self, GL_ELEMENT_ARRAY_BUFFER, 0);
        ctx->glDrawElementsData(ctx, mode, count, type, adjustedIndices,
                                count * glSizeof(type));
        if (guestIndexVbo != 0)
            ctx->m_glBindBuffer_enc(self, GL_ELEMENT_ARRAY_BUFFER,
                    guestIndexVbo);
        rbglGl2Trace("glDrawElements done data count=%d min=%d max=%d",
                count, minIndex, maxIndex);
    }
}


GLint * GL2Encoder::getCompressedTextureFormats()
{
    if (m_compressedTextureFormats == NULL) {
        this->glGetIntegerv(this, GL_NUM_COMPRESSED_TEXTURE_FORMATS,
                            &m_num_compressedTextureFormats);
        if (m_num_compressedTextureFormats > 0) {
            // get number of texture formats;
            m_compressedTextureFormats = new GLint[m_num_compressedTextureFormats];
            this->glGetCompressedTextureFormats(this, m_num_compressedTextureFormats, m_compressedTextureFormats);
        }
    }
    return m_compressedTextureFormats;
}

// Replace uses of samplerExternalOES with sampler2D, recording the names of
// modified shaders in data. Also remove
//   #extension GL_OES_EGL_image_external : require
// statements.
//
// This implementation assumes the input has already been pre-processed. If not,
// a few cases will be mishandled:
//
// 1. "mySampler" will be incorrectly recorded as being a samplerExternalOES in
//    the following code:
//      #if 1
//      uniform sampler2D mySampler;
//      #else
//      uniform samplerExternalOES mySampler;
//      #endif
//
// 2. Comments that look like sampler declarations will be incorrectly modified
//    and recorded:
//      // samplerExternalOES hahaFooledYou
//
// 3. However, GLSL ES does not have a concatentation operator, so things like
//    this (valid in C) are invalid and not a problem:
//      #define SAMPLER(TYPE, NAME) uniform sampler#TYPE NAME
//      SAMPLER(ExternalOES, mySampler);
//
static bool replaceSamplerExternalWith2D(char* const str, ShaderData* const data)
{
    static const char STR_HASH_EXTENSION[] = "#extension";
    static const char STR_GL_OES_EGL_IMAGE_EXTERNAL[] = "GL_OES_EGL_image_external";
    static const char STR_SAMPLER_EXTERNAL_OES[] = "samplerExternalOES";
    static const char STR_SAMPLER2D_SPACE[]      = "sampler2D         ";

    // -- overwrite all "#extension GL_OES_EGL_image_external : xxx" statements
    char* c = str;
    while ((c = strstr(c, STR_HASH_EXTENSION))) {
        char* start = c;
        c += sizeof(STR_HASH_EXTENSION)-1;
        while (isspace(*c) && *c != '\0') {
            c++;
        }
        if (strncmp(c, STR_GL_OES_EGL_IMAGE_EXTERNAL,
                sizeof(STR_GL_OES_EGL_IMAGE_EXTERNAL)-1) == 0)
        {
            // #extension statements are terminated by end of line
            c = start;
            while (*c != '\0' && *c != '\r' && *c != '\n') {
                *c++ = ' ';
            }
        }
    }

    // -- replace "samplerExternalOES" with "sampler2D" and record name
    c = str;
    while ((c = strstr(c, STR_SAMPLER_EXTERNAL_OES))) {
        // Make sure "samplerExternalOES" isn't a substring of a larger token
        if (c == str || !isspace(*(c-1))) {
            c++;
            continue;
        }
        char* sampler_start = c;
        c += sizeof(STR_SAMPLER_EXTERNAL_OES)-1;
        if (!isspace(*c) && *c != '\0') {
            continue;
        }

        // capture sampler name
        while (isspace(*c) && *c != '\0') {
            c++;
        }
        if (!isalpha(*c) && *c != '_') {
            // not an identifier
            return false;
        }
        char* name_start = c;
        do {
            c++;
        } while (isalnum(*c) || *c == '_');
        data->samplerExternalNames.push_back(
                android::String8(name_start, c - name_start));

        // memcpy instead of strcpy since we don't want the NUL terminator
        memcpy(sampler_start, STR_SAMPLER2D_SPACE, sizeof(STR_SAMPLER2D_SPACE)-1);
    }

    return true;
}

void GL2Encoder::s_glShaderSource(void *self, GLuint shader, GLsizei count, const GLchar **string, const GLint *length)
{
    GL2Encoder* ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    rbglGl2Trace("glShaderSource shader=%u count=%d", shader, count);
    ShaderData* shaderData = ctx->m_shared->getShaderData(shader);
    SET_ERROR_IF(!shaderData, GL_INVALID_VALUE);

    int len = glUtilsCalcShaderSourceLen((char**)string, (GLint*)length, count);
    char *str = new char[len + 1];
    glUtilsPackStrings(str, (char**)string, (GLint*)length, count);

    // TODO: pre-process str before calling replaceSamplerExternalWith2D().
    // Perhaps we can borrow Mesa's pre-processor?

    if (!replaceSamplerExternalWith2D(str, shaderData)) {
        delete[] str;
        ctx->setError(GL_OUT_OF_MEMORY);
        return;
    }

    ctx->glShaderString(ctx, shader, str, len + 1);
    delete[] str;
}

void GL2Encoder::s_glFinish(void *self)
{
    GL2Encoder *ctx = (GL2Encoder *)self;
    ctx->glFinishRoundTrip(self);
}

void GL2Encoder::s_glLinkProgram(void * self, GLuint program)
{
    GL2Encoder *ctx = (GL2Encoder *)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    rbglGl2Trace("glLinkProgram program=%u", program);
    ctx->m_glLinkProgram_enc(self, program);

    GLint linkStatus = 0;
    ctx->glGetProgramiv(self,program,GL_LINK_STATUS,&linkStatus);
    if (!linkStatus) {
        // Failed (re)link: the program consumes nothing until a
        // successful relink refreshes the cache below.
        ctx->m_shared->setProgramActiveAttribs(program, 0);
        return;
    }

    //get number of active uniforms in the program
    GLint numUniforms=0;
    ctx->glGetProgramiv(self, program, GL_ACTIVE_UNIFORMS, &numUniforms);
    ctx->m_shared->initProgramData(program,numUniforms);

    //get the length of the longest uniform name
    GLint maxLength=0;
    ctx->glGetProgramiv(self, program, GL_ACTIVE_UNIFORM_MAX_LENGTH, &maxLength);

    GLint size;
    GLenum type;
    GLchar *name = new GLchar[maxLength+1];
    name[0] = '\0';
    GLint location;
    //for each active uniform, get its size and starting location.
    for (GLint i=0 ; i<numUniforms ; ++i) 
    {
        ctx->glGetActiveUniform(self, program, i, maxLength, NULL, &size, &type, name);
        location = ctx->m_glGetUniformLocation_enc(self, program, name);
        ctx->m_shared->setProgramIndexInfo(program, i, location, size, type, name);
    }
    ctx->m_shared->setupLocationShiftWAR(program);

    delete[] name;

    // Refresh the active-attrib cache for this link (also covers
    // glBindAttribLocation assignments, which apply at link time).
    unsigned long long activeMask = 0;
    ctx->queryActiveAttribs(program, &activeMask);
}

void GL2Encoder::s_glDeleteProgram(void *self, GLuint program)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    ctx->m_glDeleteProgram_enc(self, program);

    ctx->m_shared->deleteProgramData(program);
}

void GL2Encoder::s_glGetUniformiv(void *self, GLuint program, GLint location, GLint* params)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    SET_ERROR_IF(!ctx->m_shared->isProgram(program), GL_INVALID_VALUE);
    SET_ERROR_IF(!ctx->m_shared->isProgramInitialized(program), GL_INVALID_OPERATION);
    GLint hostLoc = ctx->m_shared->locationWARAppToHost(program, location);
    SET_ERROR_IF(ctx->m_shared->getProgramUniformType(program,hostLoc)==0, GL_INVALID_OPERATION);
    ctx->m_glGetUniformiv_enc(self, program, hostLoc, params);
}
void GL2Encoder::s_glGetUniformfv(void *self, GLuint program, GLint location, GLfloat* params)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    SET_ERROR_IF(!ctx->m_shared->isProgram(program), GL_INVALID_VALUE);
    SET_ERROR_IF(!ctx->m_shared->isProgramInitialized(program), GL_INVALID_OPERATION);
    GLint hostLoc = ctx->m_shared->locationWARAppToHost(program,location);
    SET_ERROR_IF(ctx->m_shared->getProgramUniformType(program,hostLoc)==0, GL_INVALID_OPERATION);
    ctx->m_glGetUniformfv_enc(self, program, hostLoc, params);
}

GLuint GL2Encoder::s_glCreateProgram(void * self)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE(ctx, 0);
    GLuint program = ctx->m_glCreateProgram_enc(self);
    if (program!=0)
        ctx->m_shared->addProgramData(program);
    return program;
}

GLuint GL2Encoder::s_glCreateShader(void *self, GLenum shaderType)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE(ctx, 0);
    GLuint shader = ctx->m_glCreateShader_enc(self, shaderType);
    if (shader != 0) {
        if (!ctx->m_shared->addShaderData(shader)) {
            ctx->m_glDeleteShader_enc(self, shader);
            return 0;
        }
    }
    return shader;
}

void GL2Encoder::s_glDeleteShader(void *self, GLenum shader)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    ctx->m_glDeleteShader_enc(self,shader);
    ctx->m_shared->unrefShaderData(shader);
}

void GL2Encoder::s_glAttachShader(void *self, GLuint program, GLuint shader)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    ctx->m_glAttachShader_enc(self, program, shader);
    ctx->m_shared->attachShader(program, shader);
}

void GL2Encoder::s_glDetachShader(void *self, GLuint program, GLuint shader)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    ctx->m_glDetachShader_enc(self, program, shader);
    ctx->m_shared->detachShader(program, shader);
}

int GL2Encoder::s_glGetUniformLocation(void *self, GLuint program, const GLchar *name)
{
    if (!name) return -1;

    GL2Encoder *ctx = (GL2Encoder*)self;

    // if we need the uniform location WAR
    // parse array index from the end of the name string
    int arrIndex = 0;
    bool needLocationWAR = ctx->m_shared->needUniformLocationWAR(program);
    if (needLocationWAR) {
        int namelen = strlen(name);
        if (namelen > 0 && name[namelen-1] == ']') {
            const char *brace = strrchr(name,'[');
            if (!brace || sscanf(brace+1,"%d",&arrIndex) != 1) {
                return -1;
            }
        
        }
    }

    int hostLoc = ctx->m_glGetUniformLocation_enc(self, program, name);
    if (hostLoc >= 0 && needLocationWAR) {
        return ctx->m_shared->locationWARHostToApp(program, hostLoc, arrIndex);
    }
    return hostLoc;
}

bool GL2Encoder::updateHostTexture2DBinding(GLenum texUnit, GLenum newTarget)
{
    if (newTarget != GL_TEXTURE_2D && newTarget != GL_TEXTURE_EXTERNAL_OES)
        return false;

    m_state->setActiveTextureUnit(texUnit);

    GLenum oldTarget = m_state->getPriorityEnabledTarget(GL_TEXTURE_2D);
    if (newTarget != oldTarget) {
        if (newTarget == GL_TEXTURE_EXTERNAL_OES) {
            m_state->disableTextureTarget(GL_TEXTURE_2D);
            m_state->enableTextureTarget(GL_TEXTURE_EXTERNAL_OES);
        } else {
            m_state->disableTextureTarget(GL_TEXTURE_EXTERNAL_OES);
            m_state->enableTextureTarget(GL_TEXTURE_2D);
        }
        m_glActiveTexture_enc(this, texUnit);
        m_glBindTexture_enc(this, GL_TEXTURE_2D,
                m_state->getBoundTexture(newTarget));
        return true;
    }

    return false;
}

void GL2Encoder::s_glUseProgram(void *self, GLuint program)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    rbglGl2Trace("glUseProgram program=%u", program);
    GLClientState* state = ctx->m_state;
    GLSharedGroupPtr shared = ctx->m_shared;

    ctx->m_glUseProgram_enc(self, program);
    ctx->m_state->setCurrentProgram(program);

    GLenum origActiveTexture = state->getActiveTextureUnit();
    GLenum hostActiveTexture = origActiveTexture;
    GLint samplerIdx = -1;
    GLint samplerVal;
    GLenum samplerTarget;
    while ((samplerIdx = shared->getNextSamplerUniform(program, samplerIdx, &samplerVal, &samplerTarget)) != -1) {
        if (samplerVal < 0 || samplerVal >= GLClientState::MAX_TEXTURE_UNITS)
            continue;
        if (ctx->updateHostTexture2DBinding(GL_TEXTURE0 + samplerVal,
                samplerTarget))
        {
            hostActiveTexture = GL_TEXTURE0 + samplerVal;
        }
    }
    state->setActiveTextureUnit(origActiveTexture);
    if (hostActiveTexture != origActiveTexture) {
        ctx->m_glActiveTexture_enc(self, origActiveTexture);
    }
}

void GL2Encoder::s_glUniform1f(void *self , GLint location, GLfloat x)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    GLint hostLoc = ctx->m_shared->locationWARAppToHost(ctx->m_state->currentProgram(),location);
    ctx->m_glUniform1f_enc(self, hostLoc, x);
}

void GL2Encoder::s_glUniform1fv(void *self , GLint location, GLsizei count, const GLfloat* v)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    GLint hostLoc = ctx->m_shared->locationWARAppToHost(ctx->m_state->currentProgram(),location);
    ctx->m_glUniform1fv_enc(self, hostLoc, count, v);
}

void GL2Encoder::s_glUniform1i(void *self , GLint location, GLint x)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    GLClientState* state = ctx->m_state;
    GLSharedGroupPtr shared = ctx->m_shared;

    GLint hostLoc = ctx->m_shared->locationWARAppToHost(ctx->m_state->currentProgram(),location);
    ctx->m_glUniform1i_enc(self, hostLoc, x);

    GLenum target;
    if (x >= 0 && x < GLClientState::MAX_TEXTURE_UNITS &&
            shared->setSamplerUniform(state->currentProgram(), location, x, &target)) {
        GLenum origActiveTexture = state->getActiveTextureUnit();
        if (ctx->updateHostTexture2DBinding(GL_TEXTURE0 + x, target)) {
            ctx->m_glActiveTexture_enc(self, origActiveTexture);
        }
        state->setActiveTextureUnit(origActiveTexture);
    }
}

void GL2Encoder::s_glUniform1iv(void *self , GLint location, GLsizei count, const GLint* v)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    GLint hostLoc = ctx->m_shared->locationWARAppToHost(ctx->m_state->currentProgram(),location);
    ctx->m_glUniform1iv_enc(self, hostLoc, count, v);
}

void GL2Encoder::s_glUniform2f(void *self , GLint location, GLfloat x, GLfloat y)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    GLint hostLoc = ctx->m_shared->locationWARAppToHost(ctx->m_state->currentProgram(),location);
    ctx->m_glUniform2f_enc(self, hostLoc, x, y);
}

void GL2Encoder::s_glUniform2fv(void *self , GLint location, GLsizei count, const GLfloat* v)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    GLint hostLoc = ctx->m_shared->locationWARAppToHost(ctx->m_state->currentProgram(),location);
    ctx->m_glUniform2fv_enc(self, hostLoc, count, v);
}

void GL2Encoder::s_glUniform2i(void *self , GLint location, GLint x, GLint y)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    GLint hostLoc = ctx->m_shared->locationWARAppToHost(ctx->m_state->currentProgram(),location);
    ctx->m_glUniform2i_enc(self, hostLoc, x, y);
}

void GL2Encoder::s_glUniform2iv(void *self , GLint location, GLsizei count, const GLint* v)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    GLint hostLoc = ctx->m_shared->locationWARAppToHost(ctx->m_state->currentProgram(),location);
    ctx->m_glUniform2iv_enc(self, hostLoc, count, v);
}

void GL2Encoder::s_glUniform3f(void *self , GLint location, GLfloat x, GLfloat y, GLfloat z)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    GLint hostLoc = ctx->m_shared->locationWARAppToHost(ctx->m_state->currentProgram(),location);
    ctx->m_glUniform3f_enc(self, hostLoc, x, y, z);
}

void GL2Encoder::s_glUniform3fv(void *self , GLint location, GLsizei count, const GLfloat* v)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    GLint hostLoc = ctx->m_shared->locationWARAppToHost(ctx->m_state->currentProgram(),location);
    ctx->m_glUniform3fv_enc(self, hostLoc, count, v);
}

void GL2Encoder::s_glUniform3i(void *self , GLint location, GLint x, GLint y, GLint z)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    GLint hostLoc = ctx->m_shared->locationWARAppToHost(ctx->m_state->currentProgram(),location);
    ctx->m_glUniform3i_enc(self, hostLoc, x, y, z);
}

void GL2Encoder::s_glUniform3iv(void *self , GLint location, GLsizei count, const GLint* v)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    GLint hostLoc = ctx->m_shared->locationWARAppToHost(ctx->m_state->currentProgram(),location);
    ctx->m_glUniform3iv_enc(self, hostLoc, count, v);
}

void GL2Encoder::s_glUniform4f(void *self , GLint location, GLfloat x, GLfloat y, GLfloat z, GLfloat w)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    GLint hostLoc = ctx->m_shared->locationWARAppToHost(ctx->m_state->currentProgram(),location);
    ctx->m_glUniform4f_enc(self, hostLoc, x, y, z, w);
}

void GL2Encoder::s_glUniform4fv(void *self , GLint location, GLsizei count, const GLfloat* v)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    GLint hostLoc = ctx->m_shared->locationWARAppToHost(ctx->m_state->currentProgram(),location);
    ctx->m_glUniform4fv_enc(self, hostLoc, count, v);
}

void GL2Encoder::s_glUniform4i(void *self , GLint location, GLint x, GLint y, GLint z, GLint w)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    GLint hostLoc = ctx->m_shared->locationWARAppToHost(ctx->m_state->currentProgram(),location);
    ctx->m_glUniform4i_enc(self, hostLoc, x, y, z, w);
}

void GL2Encoder::s_glUniform4iv(void *self , GLint location, GLsizei count, const GLint* v)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    GLint hostLoc = ctx->m_shared->locationWARAppToHost(ctx->m_state->currentProgram(),location);
    ctx->m_glUniform4iv_enc(self, hostLoc, count, v);
}

void GL2Encoder::s_glUniformMatrix2fv(void *self , GLint location, GLsizei count, GLboolean transpose, const GLfloat* value)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    GLint hostLoc = ctx->m_shared->locationWARAppToHost(ctx->m_state->currentProgram(),location);
    ctx->m_glUniformMatrix2fv_enc(self, hostLoc, count, transpose, value);
}

void GL2Encoder::s_glUniformMatrix3fv(void *self , GLint location, GLsizei count, GLboolean transpose, const GLfloat* value)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    GLint hostLoc = ctx->m_shared->locationWARAppToHost(ctx->m_state->currentProgram(),location);
    ctx->m_glUniformMatrix3fv_enc(self, hostLoc, count, transpose, value);
}

void GL2Encoder::s_glUniformMatrix4fv(void *self , GLint location, GLsizei count, GLboolean transpose, const GLfloat* value)
{
    GL2Encoder *ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    GLint hostLoc = ctx->m_shared->locationWARAppToHost(ctx->m_state->currentProgram(),location);
    ctx->m_glUniformMatrix4fv_enc(self, hostLoc, count, transpose, value);
}

void GL2Encoder::s_glActiveTexture(void* self, GLenum texture)
{
    GL2Encoder* ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    GLClientState* state = ctx->m_state;
    GLenum err;

    SET_ERROR_IF((err = state->setActiveTextureUnit(texture)) != GL_NO_ERROR, err);

    ctx->m_glActiveTexture_enc(ctx, texture);
}

void GL2Encoder::s_glBindTexture(void* self, GLenum target, GLuint texture)
{
    GL2Encoder* ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    rbglGl2Trace("glBindTexture target=0x%x texture=%u", target, texture);
    GLClientState* state = ctx->m_state;
    GLenum err;
    GLboolean firstUse;

    SET_ERROR_IF((err = state->bindTexture(target, texture, &firstUse)) != GL_NO_ERROR, err);

    if (target != GL_TEXTURE_2D && target != GL_TEXTURE_EXTERNAL_OES) {
        ctx->m_glBindTexture_enc(ctx, target, texture);
        return;
    }

    GLenum priorityTarget = state->getPriorityEnabledTarget(GL_TEXTURE_2D);

    if (target == GL_TEXTURE_EXTERNAL_OES && firstUse) {
        ctx->m_glBindTexture_enc(ctx, GL_TEXTURE_2D, texture);
        ctx->m_glTexParameteri_enc(ctx, GL_TEXTURE_2D,
                GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        ctx->m_glTexParameteri_enc(ctx, GL_TEXTURE_2D,
                GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        ctx->m_glTexParameteri_enc(ctx, GL_TEXTURE_2D,
                GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

        if (target != priorityTarget) {
            ctx->m_glBindTexture_enc(ctx, GL_TEXTURE_2D,
                    state->getBoundTexture(GL_TEXTURE_2D));
        }
    }

    if (target == priorityTarget) {
        ctx->m_glBindTexture_enc(ctx, GL_TEXTURE_2D, texture);
    }
}

void GL2Encoder::s_glDeleteTextures(void* self, GLsizei n, const GLuint* textures)
{
    GL2Encoder* ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    GLClientState* state = ctx->m_state;

    state->deleteTextures(n, textures);
    ctx->m_glDeleteTextures_enc(ctx, n, textures);
}

void GL2Encoder::s_glGetTexParameterfv(void* self,
        GLenum target, GLenum pname, GLfloat* params)
{
    GL2Encoder* ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    const GLClientState* state = ctx->m_state;

    if (target == GL_TEXTURE_2D || target == GL_TEXTURE_EXTERNAL_OES) {
        ctx->override2DTextureTarget(target);
        ctx->m_glGetTexParameterfv_enc(ctx, GL_TEXTURE_2D, pname, params);
        ctx->restore2DTextureTarget();
    } else {
        ctx->m_glGetTexParameterfv_enc(ctx, target, pname, params);
    }
}

void GL2Encoder::s_glGetTexParameteriv(void* self,
        GLenum target, GLenum pname, GLint* params)
{
    GL2Encoder* ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    const GLClientState* state = ctx->m_state;

    switch (pname) {
    case GL_REQUIRED_TEXTURE_IMAGE_UNITS_OES:
        *params = 1;
        break;

    default:
        if (target == GL_TEXTURE_2D || target == GL_TEXTURE_EXTERNAL_OES) {
            ctx->override2DTextureTarget(target);
            ctx->m_glGetTexParameteriv_enc(ctx, GL_TEXTURE_2D, pname, params);
            ctx->restore2DTextureTarget();
        } else {
            ctx->m_glGetTexParameteriv_enc(ctx, target, pname, params);
        }
        break;
    }
}

static bool isValidTextureExternalParam(GLenum pname, GLenum param)
{
    switch (pname) {
    case GL_TEXTURE_MIN_FILTER:
    case GL_TEXTURE_MAG_FILTER:
        return param == GL_NEAREST || param == GL_LINEAR;

    case GL_TEXTURE_WRAP_S:
    case GL_TEXTURE_WRAP_T:
        return param == GL_CLAMP_TO_EDGE;

    default:
        return true;
    }
}

void GL2Encoder::s_glTexParameterf(void* self,
        GLenum target, GLenum pname, GLfloat param)
{
    GL2Encoder* ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    const GLClientState* state = ctx->m_state;

    SET_ERROR_IF((target == GL_TEXTURE_EXTERNAL_OES &&
            !isValidTextureExternalParam(pname, (GLenum)param)),
            GL_INVALID_ENUM);

    if (target == GL_TEXTURE_2D || target == GL_TEXTURE_EXTERNAL_OES) {
        ctx->override2DTextureTarget(target);
        ctx->m_glTexParameterf_enc(ctx, GL_TEXTURE_2D, pname, param);
        ctx->restore2DTextureTarget();
    } else {
        ctx->m_glTexParameterf_enc(ctx, target, pname, param);
    }
}

void GL2Encoder::s_glTexParameterfv(void* self,
        GLenum target, GLenum pname, const GLfloat* params)
{
    GL2Encoder* ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    const GLClientState* state = ctx->m_state;

    SET_ERROR_IF((target == GL_TEXTURE_EXTERNAL_OES &&
            !isValidTextureExternalParam(pname, (GLenum)params[0])),
            GL_INVALID_ENUM);

    if (target == GL_TEXTURE_2D || target == GL_TEXTURE_EXTERNAL_OES) {
        ctx->override2DTextureTarget(target);
        ctx->m_glTexParameterfv_enc(ctx, GL_TEXTURE_2D, pname, params);
        ctx->restore2DTextureTarget();
    } else {
        ctx->m_glTexParameterfv_enc(ctx, target, pname, params);
    }
}

void GL2Encoder::s_glTexParameteri(void* self,
        GLenum target, GLenum pname, GLint param)
{
    GL2Encoder* ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    const GLClientState* state = ctx->m_state;

    SET_ERROR_IF((target == GL_TEXTURE_EXTERNAL_OES &&
            !isValidTextureExternalParam(pname, (GLenum)param)),
            GL_INVALID_ENUM);

    if (target == GL_TEXTURE_2D || target == GL_TEXTURE_EXTERNAL_OES) {
        ctx->override2DTextureTarget(target);
        ctx->m_glTexParameteri_enc(ctx, GL_TEXTURE_2D, pname, param);
        ctx->restore2DTextureTarget();
    } else {
        ctx->m_glTexParameteri_enc(ctx, target, pname, param);
    }
}

void GL2Encoder::s_glTexParameteriv(void* self,
        GLenum target, GLenum pname, const GLint* params)
{
    GL2Encoder* ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    const GLClientState* state = ctx->m_state;

    SET_ERROR_IF((target == GL_TEXTURE_EXTERNAL_OES &&
            !isValidTextureExternalParam(pname, (GLenum)params[0])),
            GL_INVALID_ENUM);

    if (target == GL_TEXTURE_2D || target == GL_TEXTURE_EXTERNAL_OES) {
        ctx->override2DTextureTarget(target);
        ctx->m_glTexParameteriv_enc(ctx, GL_TEXTURE_2D, pname, params);
        ctx->restore2DTextureTarget();
    } else {
        ctx->m_glTexParameteriv_enc(ctx, target, pname, params);
    }
}

void GL2Encoder::override2DTextureTarget(GLenum target)
{
    if ((target == GL_TEXTURE_2D || target == GL_TEXTURE_EXTERNAL_OES) &&
        target != m_state->getPriorityEnabledTarget(GL_TEXTURE_2D)) {
            m_glBindTexture_enc(this, GL_TEXTURE_2D,
                    m_state->getBoundTexture(target));
    }
}

void GL2Encoder::restore2DTextureTarget()
{
    GLenum priorityTarget = m_state->getPriorityEnabledTarget(GL_TEXTURE_2D);
    m_glBindTexture_enc(this, GL_TEXTURE_2D,
            m_state->getBoundTexture(priorityTarget));
}

// Texture uploads used to bypass override2DTextureTarget entirely
// (only glTexParameter* was wrapped).  When the active unit's
// priority target is GL_TEXTURE_EXTERNAL_OES (a samplerExternalOES
// program was used last on that unit), s_glBindTexture(GL_TEXTURE_2D,
// atlas) is not forwarded to the host, so a following
// glTexSubImage2D(GL_TEXTURE_2D, ...) uploaded into whatever the
// host still had bound as 2D -- the external/EGLImage texture --
// and the atlas texture stayed zero-filled: black icon/label
// rectangles with correct geometry, no error the app checks.  Wrap
// every 2D upload/copy/mipmap entry the same way TexParameter is
// wrapped: bind the guest 2D texture on the host for the call, then
// restore the priority binding.  EXTERNAL uploads stay invalid,
// exactly as in real GL, so only GL_TEXTURE_2D is remapped.
//
// The sampled log line (guest side) pairs with the host renderer's
// tex-upload line by pid+dims+checksum: equal checksum means the
// bytes crossed intact and any remaining fault is binding /
// completeness / sampling; a bound=0, priority=EXTERNAL, alignment
// or byte-count mismatch names the desync directly.
static void rbglGl2TexLog(GL2Encoder* ctx, const char* what,
        GLenum target, GLint level, GLint xoff, GLint yoff,
        GLsizei width, GLsizei height, GLenum format, GLenum type,
        const void* pixels, size_t bytes)
{
    static volatile int s_count = 0;
    static volatile int s_mismatch = 0;
    int n = __sync_fetch_and_add(&s_count, 1);
    GLenum priority = ctx->state()
        ? const_cast<GLClientState*>(ctx->state())
              ->getPriorityEnabledTarget(GL_TEXTURE_2D)
        : 0;
    bool mismatch = (target == GL_TEXTURE_2D &&
                     priority != GL_TEXTURE_2D);
    int m = mismatch ? __sync_fetch_and_add(&s_mismatch, 1) : 0;
    if (!(n < 96 || (n % 1024) == 0 || (mismatch && m < 32)))
        return;
    unsigned int sum = 2166136261u;
    size_t hashed = bytes < (8u << 20) ? bytes : (8u << 20);
    const unsigned char* p = (const unsigned char*)pixels;
    size_t nz = 0;
    if (p) {
        for (size_t i = 0; i < hashed; i++) {
            sum = (sum ^ p[i]) * 16777619u;
            if (i < 4096 && p[i])
                nz++;
        }
    }
    GLClientState* state = const_cast<GLClientState*>(ctx->state());
    ALOGE("rbgl gl2 tex #%d pid=%d %s target=0x%x level=%d off=%d,%d "
          "%dx%d fmt=0x%x type=0x%x align=%d unit=0x%x bound2d=%u "
          "boundExt=%u priority=0x%x bytes=%u sum=%08x nz4k=%u "
          "head=%02x%02x%02x%02x",
          n, (int)getpid(), what, target, level, xoff, yoff,
          width, height, format, type,
          state ? state->pixelStoreState()->unpack_alignment : -1,
          state ? state->getActiveTextureUnit() : 0,
          state ? state->getBoundTexture(GL_TEXTURE_2D) : 0,
          state ? state->getBoundTexture(GL_TEXTURE_EXTERNAL_OES) : 0,
          priority, (unsigned)bytes, pixels ? sum : 0,
          (unsigned)nz,
          p && bytes > 0 ? p[0] : 0, p && bytes > 1 ? p[1] : 0,
          p && bytes > 2 ? p[2] : 0, p && bytes > 3 ? p[3] : 0);
}

void GL2Encoder::s_glTexImage2D(void* self, GLenum target, GLint level,
        GLint internalformat, GLsizei width, GLsizei height,
        GLint border, GLenum format, GLenum type, const GLvoid* pixels)
{
    GL2Encoder* ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    size_t bytes = pixels
        ? ctx->m_state->pixelDataSize(width, height, format, type, 0)
        : 0;
    rbglGl2TexLog(ctx, "glTexImage2D", target, level, 0, 0, width,
            height, format, type, pixels, bytes);
    (void)internalformat;
    if (target == GL_TEXTURE_2D) {
        ctx->override2DTextureTarget(target);
        ctx->m_glTexImage2D_enc(ctx, GL_TEXTURE_2D, level,
                internalformat, width, height, border, format, type,
                pixels);
        ctx->restore2DTextureTarget();
    } else {
        ctx->m_glTexImage2D_enc(ctx, target, level, internalformat,
                width, height, border, format, type, pixels);
    }
}

void GL2Encoder::s_glTexSubImage2D(void* self, GLenum target,
        GLint level, GLint xoffset, GLint yoffset, GLsizei width,
        GLsizei height, GLenum format, GLenum type,
        const GLvoid* pixels)
{
    GL2Encoder* ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    size_t bytes = pixels
        ? ctx->m_state->pixelDataSize(width, height, format, type, 0)
        : 0;
    rbglGl2TexLog(ctx, "glTexSubImage2D", target, level, xoffset,
            yoffset, width, height, format, type, pixels, bytes);
    if (target == GL_TEXTURE_2D) {
        ctx->override2DTextureTarget(target);
        ctx->m_glTexSubImage2D_enc(ctx, GL_TEXTURE_2D, level, xoffset,
                yoffset, width, height, format, type, pixels);
        ctx->restore2DTextureTarget();
    } else {
        ctx->m_glTexSubImage2D_enc(ctx, target, level, xoffset,
                yoffset, width, height, format, type, pixels);
    }
}

void GL2Encoder::s_glCompressedTexImage2D(void* self, GLenum target,
        GLint level, GLenum internalformat, GLsizei width,
        GLsizei height, GLint border, GLsizei imageSize,
        const GLvoid* data)
{
    GL2Encoder* ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    rbglGl2TexLog(ctx, "glCompressedTexImage2D", target, level, 0, 0,
            width, height, internalformat, 0, data,
            imageSize > 0 ? (size_t)imageSize : 0);
    if (target == GL_TEXTURE_2D) {
        ctx->override2DTextureTarget(target);
        ctx->m_glCompressedTexImage2D_enc(ctx, GL_TEXTURE_2D, level,
                internalformat, width, height, border, imageSize, data);
        ctx->restore2DTextureTarget();
    } else {
        ctx->m_glCompressedTexImage2D_enc(ctx, target, level,
                internalformat, width, height, border, imageSize, data);
    }
}

void GL2Encoder::s_glCompressedTexSubImage2D(void* self, GLenum target,
        GLint level, GLint xoffset, GLint yoffset, GLsizei width,
        GLsizei height, GLenum format, GLsizei imageSize,
        const GLvoid* data)
{
    GL2Encoder* ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    rbglGl2TexLog(ctx, "glCompressedTexSubImage2D", target, level,
            xoffset, yoffset, width, height, format, 0, data,
            imageSize > 0 ? (size_t)imageSize : 0);
    if (target == GL_TEXTURE_2D) {
        ctx->override2DTextureTarget(target);
        ctx->m_glCompressedTexSubImage2D_enc(ctx, GL_TEXTURE_2D, level,
                xoffset, yoffset, width, height, format, imageSize,
                data);
        ctx->restore2DTextureTarget();
    } else {
        ctx->m_glCompressedTexSubImage2D_enc(ctx, target, level,
                xoffset, yoffset, width, height, format, imageSize,
                data);
    }
}

void GL2Encoder::s_glCopyTexImage2D(void* self, GLenum target,
        GLint level, GLenum internalformat, GLint x, GLint y,
        GLsizei width, GLsizei height, GLint border)
{
    GL2Encoder* ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    rbglGl2TexLog(ctx, "glCopyTexImage2D", target, level, x, y, width,
            height, internalformat, 0, NULL, 0);
    if (target == GL_TEXTURE_2D) {
        ctx->override2DTextureTarget(target);
        ctx->m_glCopyTexImage2D_enc(ctx, GL_TEXTURE_2D, level,
                internalformat, x, y, width, height, border);
        ctx->restore2DTextureTarget();
    } else {
        ctx->m_glCopyTexImage2D_enc(ctx, target, level, internalformat,
                x, y, width, height, border);
    }
}

void GL2Encoder::s_glCopyTexSubImage2D(void* self, GLenum target,
        GLint level, GLint xoffset, GLint yoffset, GLint x, GLint y,
        GLsizei width, GLsizei height)
{
    GL2Encoder* ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    if (target == GL_TEXTURE_2D) {
        ctx->override2DTextureTarget(target);
        ctx->m_glCopyTexSubImage2D_enc(ctx, GL_TEXTURE_2D, level,
                xoffset, yoffset, x, y, width, height);
        ctx->restore2DTextureTarget();
    } else {
        ctx->m_glCopyTexSubImage2D_enc(ctx, target, level, xoffset,
                yoffset, x, y, width, height);
    }
}

void GL2Encoder::s_glGenerateMipmap(void* self, GLenum target)
{
    GL2Encoder* ctx = (GL2Encoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    if (target == GL_TEXTURE_2D) {
        ctx->override2DTextureTarget(target);
        ctx->m_glGenerateMipmap_enc(ctx, GL_TEXTURE_2D);
        ctx->restore2DTextureTarget();
    } else {
        ctx->m_glGenerateMipmap_enc(ctx, target);
    }
}

// Query the program's active attrib locations from the host and
// cache them in the shared group.  Called at link time and lazily
// at draw time for programs whose link we did not see (linked in a
// context sharing the group before this cache existed, etc.).
// Matrix attribs occupy one location per column.
bool GL2Encoder::queryActiveAttribs(GLuint program,
        unsigned long long* mask)
{
    if (!program || !m_shared.Ptr())
        return false;
    GLint count = 0, maxLength = 0;
    glGetProgramiv(this, program, GL_ACTIVE_ATTRIBUTES, &count);
    glGetProgramiv(this, program, GL_ACTIVE_ATTRIBUTE_MAX_LENGTH,
            &maxLength);
    if (count < 0)
        return false;
    if (maxLength < 64)
        maxLength = 64;
    char* name = new char[maxLength + 1];
    unsigned long long result = 0;
    for (GLint i = 0; i < count; i++) {
        GLsizei length = 0;
        GLint size = 0;
        GLenum type = 0;
        name[0] = '\0';
        glGetActiveAttrib(this, program, i, maxLength, &length,
                &size, &type, name);
        if (!name[0])
            continue;
        GLint loc = glGetAttribLocation(this, program, name);
        if (loc < 0)
            continue;
        int columns = 1;
        if (type == GL_FLOAT_MAT2)
            columns = 2;
        else if (type == GL_FLOAT_MAT3)
            columns = 3;
        else if (type == GL_FLOAT_MAT4)
            columns = 4;
        int span = columns * (size > 0 ? size : 1);
        for (int k = 0; k < span && loc + k < 64; k++)
            result |= 1ULL << (loc + k);
    }
    delete[] name;
    m_shared->setProgramActiveAttribs(program, result);
    if (mask)
        *mask = result;
    rbglGl2Trace("activeAttribs program=%u count=%d mask=0x%llx",
            program, count, result);
    return true;
}

bool GL2Encoder::activeAttribMask(unsigned long long* mask)
{
    if (!m_state || !mask)
        return false;
    GLuint program = (GLuint)m_state->currentProgram();
    if (program == 0) {
        *mask = 0;
        return true;
    }
    if (m_shared.Ptr() &&
            m_shared->getProgramActiveAttribs(program, mask))
        return true;
    return queryActiveAttribs(program, mask);
}
