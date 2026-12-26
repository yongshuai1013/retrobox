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
#include "GLEncoder.h"
#include "glUtils.h"
#include "FixedBuffer.h"
#include <cutils/log.h>
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <unistd.h>

// First-frame trace, mirroring GL2Encoder: capped so steady-state
// GL1 rendering (SF, Grass) stays quiet after startup.
static void rbglGl1Trace(const char *fmt, ...)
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
    ALOGE("rbgl gl1 #%d pid=%d %s", n, (int)getpid(), buf);
}

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

static GLubyte *gVendorString= (GLubyte *) "Android";
static GLubyte *gRendererString= (GLubyte *) "Android HW-GLES 1.0";
static GLubyte *gVersionString= (GLubyte *) "OpenGL ES-CM 1.0";
static GLubyte *gExtensionsString= (GLubyte *) ""; // no extensions at this point;

#define SET_ERROR_IF(condition,err) if((condition)) {                            \
        ALOGE("%s:%s:%d GL error 0x%x\n", __FILE__, __FUNCTION__, __LINE__, err); \
        ctx->setError(err);                                    \
        return;                                                  \
    }


#define RET_AND_SET_ERROR_IF(condition,err,ret) if((condition)) {                \
        ALOGE("%s:%s:%d GL error 0x%x\n", __FILE__, __FUNCTION__, __LINE__, err); \
        ctx->setError(err);                                    \
        return ret;                                              \
    }

// m_state/m_shared are NULL with no current context; the pointer /
// buffer / draw overrides below used to assert-deref them (abort or
// SIGSEGV in the guest).  Log + GL error instead, as in GL2Encoder.
#define RBGL_REQUIRE_STATE_VOID(ctx) do { \
    if (!(ctx)->m_state || !(ctx)->m_shared) { \
        ALOGE("rbgl gl1 %s with no client state/shared (no current ctx?) pid=%d", \
              __FUNCTION__, (int)getpid()); \
        (ctx)->setError(GL_INVALID_OPERATION); \
        return; \
    } } while (0)

GLenum GLEncoder::s_glGetError(void * self)
{
    GLEncoder *ctx = (GLEncoder *)self;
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

GLint * GLEncoder::getCompressedTextureFormats()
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

void GLEncoder::s_glGetIntegerv(void *self, GLenum param, GLint *ptr)
{
    GLEncoder *ctx = (GLEncoder *)self;
    assert(ctx->m_state != NULL);
    GLClientState* state = ctx->m_state;

    switch (param) {
    case GL_COMPRESSED_TEXTURE_FORMATS: {
        GLint * compressedTextureFormats = ctx->getCompressedTextureFormats();
        if (ctx->m_num_compressedTextureFormats > 0 &&
                compressedTextureFormats != NULL) {
            memcpy(ptr, compressedTextureFormats,
                   ctx->m_num_compressedTextureFormats * sizeof(GLint));
        }
        break;
    }

    case GL_MAX_TEXTURE_UNITS:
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
        if (!state->getClientStateParameter<GLint>(param,ptr)) {
            ctx->m_glGetIntegerv_enc(self, param, ptr);
        }
        break;
    }
}

void GLEncoder::s_glGetFloatv(void *self, GLenum param, GLfloat *ptr)
{
    GLEncoder *ctx = (GLEncoder *)self;
    assert(ctx->m_state != NULL);
    GLClientState* state = ctx->m_state;

    switch (param) {
    case GL_COMPRESSED_TEXTURE_FORMATS: {
        GLint * compressedTextureFormats = ctx->getCompressedTextureFormats();
        if (ctx->m_num_compressedTextureFormats > 0 &&
                compressedTextureFormats != NULL) {
            for (int i = 0; i < ctx->m_num_compressedTextureFormats; i++) {
                ptr[i] = (GLfloat) compressedTextureFormats[i];
            }
        }
        break;
    }

    case GL_MAX_TEXTURE_UNITS:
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
        if (!state->getClientStateParameter<GLfloat>(param,ptr)) {
            ctx->m_glGetFloatv_enc(self, param, ptr);
        }
        break;
    }
}

void GLEncoder::s_glGetFixedv(void *self, GLenum param, GLfixed *ptr)
{
    GLEncoder *ctx = (GLEncoder *)self;
    assert(ctx->m_state != NULL);
    GLClientState* state = ctx->m_state;

    switch (param) {
    case GL_COMPRESSED_TEXTURE_FORMATS: {
        GLint * compressedTextureFormats = ctx->getCompressedTextureFormats();
        if (ctx->m_num_compressedTextureFormats > 0 &&
                compressedTextureFormats != NULL) {
            for (int i = 0; i < ctx->m_num_compressedTextureFormats; i++) {
                ptr[i] =  compressedTextureFormats[i] << 16;
            }
        }
        break;
    }

    case GL_MAX_TEXTURE_UNITS:
        ctx->m_glGetFixedv_enc(self, param, ptr);
        *ptr = MIN(*ptr, GLClientState::MAX_TEXTURE_UNITS << 16);
        break;

    case GL_TEXTURE_BINDING_2D:
        *ptr = state->getBoundTexture(GL_TEXTURE_2D) << 16;
        break;

    case GL_TEXTURE_BINDING_EXTERNAL_OES:
        *ptr = state->getBoundTexture(GL_TEXTURE_EXTERNAL_OES) << 16;
        break;

    default:
        if (!state->getClientStateParameter<GLfixed>(param,ptr)) {
            ctx->m_glGetFixedv_enc(self, param, ptr);
        }
        break;
    }
}

void GLEncoder::s_glGetBooleanv(void *self, GLenum param, GLboolean *ptr)
{
    GLEncoder *ctx = (GLEncoder *)self;
    assert(ctx->m_state != NULL);
    GLClientState* state = ctx->m_state;

    switch (param) {
    case GL_COMPRESSED_TEXTURE_FORMATS: {
        GLint* compressedTextureFormats = ctx->getCompressedTextureFormats();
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
        if (!state->getClientStateParameter<GLboolean>(param,ptr)) {
            ctx->m_glGetBooleanv_enc(self, param, ptr);
        }
        break;
    }
}

void GLEncoder::s_glGetPointerv(void * self, GLenum param, GLvoid **params)
{
    GLEncoder * ctx = (GLEncoder *) self;
    assert(ctx->m_state != NULL);
    ctx->m_state->getClientStatePointer(param,params);
}

void GLEncoder::s_glFlush(void *self)
{
    GLEncoder *ctx = (GLEncoder *)self;
    ctx->m_glFlush_enc(self);
    ctx->m_stream->flush();
}

const GLubyte *GLEncoder::s_glGetString(void *self, GLenum name)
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

void GLEncoder::s_glPixelStorei(void *self, GLenum param, GLint value)
{
    GLEncoder *ctx = (GLEncoder *)self;
    ctx->m_glPixelStorei_enc(ctx, param, value);
    ALOG_ASSERT(ctx->m_state, "GLEncoder::s_glPixelStorei");
    ctx->m_state->setPixelStore(param, value);
}

// Recording an invalid array (size outside 1..4, negative stride,
// unknown type) made elementSize garbage and the draw packer memcpy
// with it.  Real GL errors and keeps the old state.
static bool rbglGl1ValidArray(GLEncoder *ctx, const char *what,
        int size, GLenum type, GLsizei stride, const void *data,
        GLuint arrayVbo)
{
    rbglGl1Trace("%s size=%d type=0x%x stride=%d ptr=%p arrayVbo=%u",
            what, size, type, stride, data, arrayVbo);
    if (size < 1 || size > 4 || stride < 0) {
        ALOGE("rbgl gl1 %s invalid size=%d stride=%d, ignoring",
                what, size, stride);
        ctx->setError(GL_INVALID_VALUE);
        return false;
    }
    switch (type) {
    case GL_BYTE: case GL_UNSIGNED_BYTE:
    case GL_SHORT: case GL_UNSIGNED_SHORT:
    case GL_FLOAT: case GL_FIXED:
        return true;
    default:
        ALOGE("rbgl gl1 %s invalid type=0x%x, ignoring", what, type);
        ctx->setError(GL_INVALID_ENUM);
        return false;
    }
}

void GLEncoder::s_glVertexPointer(void *self, int size, GLenum type, GLsizei stride, const void *data)
{
    GLEncoder *ctx = (GLEncoder *)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    if (!rbglGl1ValidArray(ctx, "glVertexPointer", size, type, stride, data, ctx->m_state->currentArrayVbo()))
        return;
    ctx->m_state->setState(GLClientState::VERTEX_LOCATION, size, type, false, stride, data);
}

void GLEncoder::s_glNormalPointer(void *self, GLenum type, GLsizei stride, const void *data)
{
    GLEncoder *ctx = (GLEncoder *)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    if (!rbglGl1ValidArray(ctx, "glNormalPointer", 3, type, stride, data, ctx->m_state->currentArrayVbo()))
        return;
    ctx->m_state->setState(GLClientState::NORMAL_LOCATION, 3, type, false, stride, data);
}

void GLEncoder::s_glColorPointer(void *self, int size, GLenum type, GLsizei stride, const void *data)
{
    GLEncoder *ctx = (GLEncoder *)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    if (!rbglGl1ValidArray(ctx, "glColorPointer", size, type, stride, data, ctx->m_state->currentArrayVbo()))
        return;
    ctx->m_state->setState(GLClientState::COLOR_LOCATION, size, type, false, stride, data);
}

void GLEncoder::s_glPointsizePointer(void *self, GLenum type, GLsizei stride, const void *data)
{
    GLEncoder *ctx = (GLEncoder *)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    if (!rbglGl1ValidArray(ctx, "glPointSizePointer", 1, type, stride, data, ctx->m_state->currentArrayVbo()))
        return;
    ctx->m_state->setState(GLClientState::POINTSIZE_LOCATION, 1, type, false, stride, data);
}

void GLEncoder::s_glClientActiveTexture(void *self, GLenum texture)
{
    GLEncoder *ctx = (GLEncoder *)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    if (texture < GL_TEXTURE0 ||
            texture >= GL_TEXTURE0 + 8  /* TEXCOORD0..7 locations */) {
        ALOGE("rbgl gl1 glClientActiveTexture invalid texture=0x%x, "
              "ignoring", texture);
        ctx->setError(GL_INVALID_ENUM);
        return;
    }
    ctx->m_state->setActiveTexture(texture - GL_TEXTURE0);
}

void GLEncoder::s_glTexcoordPointer(void *self, int size, GLenum type, GLsizei stride, const void *data)
{
    GLEncoder *ctx = (GLEncoder *)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    if (!rbglGl1ValidArray(ctx, "glTexCoordPointer", size, type, stride, data, ctx->m_state->currentArrayVbo()))
        return;
    int loc = ctx->m_state->getLocation(GL_TEXTURE_COORD_ARRAY);
    ctx->m_state->setState(loc, size, type, false, stride, data);
}

void GLEncoder::s_glMatrixIndexPointerOES(void *self, int size, GLenum type, GLsizei stride, const void * data)
{
    GLEncoder *ctx = (GLEncoder *)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    if (!rbglGl1ValidArray(ctx, "glMatrixIndexPointer", size, type, stride, data, ctx->m_state->currentArrayVbo()))
        return;
    int loc = ctx->m_state->getLocation(GL_MATRIX_INDEX_ARRAY_OES);
    ctx->m_state->setState(loc, size, type, false, stride, data);
}

void GLEncoder::s_glWeightPointerOES(void * self, int size, GLenum type, GLsizei stride, const void * data)
{
    GLEncoder *ctx = (GLEncoder *)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    if (!rbglGl1ValidArray(ctx, "glWeightPointer", size, type, stride, data, ctx->m_state->currentArrayVbo()))
        return;
    int loc = ctx->m_state->getLocation(GL_WEIGHT_ARRAY_OES);
    ctx->m_state->setState(loc, size, type, false, stride, data);
}

static bool rbglGl1ValidClientState(GLEncoder *ctx,
        GLClientState *clientState, const char *what,
        GLenum state, int *loc)
{
    rbglGl1Trace("%s state=0x%x", what, state);
    switch (state) {
    case GL_VERTEX_ARRAY: case GL_NORMAL_ARRAY: case GL_COLOR_ARRAY:
    case GL_TEXTURE_COORD_ARRAY: case GL_POINT_SIZE_ARRAY_OES:
    case GL_MATRIX_INDEX_ARRAY_OES: case GL_WEIGHT_ARRAY_OES:
        *loc = clientState->getLocation(state);
        return true;
    default:
        ALOGE("rbgl gl1 %s invalid state=0x%x, ignoring", what, state);
        ctx->setError(GL_INVALID_ENUM);
        return false;
    }
}

void GLEncoder::s_glEnableClientState(void *self, GLenum state)
{
    GLEncoder *ctx = (GLEncoder *) self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    int loc;
    if (rbglGl1ValidClientState(ctx, ctx->m_state, "glEnableClientState", state, &loc))
        ctx->m_state->enable(loc, 1);
}

void GLEncoder::s_glDisableClientState(void *self, GLenum state)
{
    GLEncoder *ctx = (GLEncoder *) self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    int loc;
    if (rbglGl1ValidClientState(ctx, ctx->m_state, "glDisableClientState", state, &loc))
        ctx->m_state->enable(loc, 0);
}

GLboolean GLEncoder::s_glIsEnabled(void *self, GLenum cap)
{
    GLEncoder *ctx = (GLEncoder *) self;
    if (!ctx->m_state || !ctx->m_shared) {
        ctx->setError(GL_INVALID_OPERATION);
        return GL_FALSE;
    }
    int loc = ctx->m_state->getLocation(cap);
    const GLClientState::VertexAttribState *state = ctx->m_state->getState(loc);

    if (state!=NULL)
      return state->enabled;

    return ctx->m_glIsEnabled_enc(self,cap);
}

void GLEncoder::s_glBindBuffer(void *self, GLenum target, GLuint id)
{
    GLEncoder *ctx = (GLEncoder *) self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    rbglGl1Trace("glBindBuffer target=0x%x id=%u", target, id);
    SET_ERROR_IF(target != GL_ARRAY_BUFFER &&
                 target != GL_ELEMENT_ARRAY_BUFFER, GL_INVALID_ENUM);
    ctx->m_state->bindBuffer(target, id);
    ctx->m_glBindBuffer_enc(self, target, id);
}

void GLEncoder::s_glBufferData(void * self, GLenum target, GLsizeiptr size, const GLvoid * data, GLenum usage)
{
    GLEncoder *ctx = (GLEncoder *) self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    rbglGl1Trace("glBufferData target=0x%x size=%d data=%p usage=0x%x",
            target, (int)size, data, usage);
    SET_ERROR_IF(target != GL_ARRAY_BUFFER &&
                 target != GL_ELEMENT_ARRAY_BUFFER, GL_INVALID_ENUM);
    GLuint bufferId = ctx->m_state->getBuffer(target);
    SET_ERROR_IF(bufferId==0, GL_INVALID_OPERATION);
    SET_ERROR_IF(size<0, GL_INVALID_VALUE);

    ctx->m_shared->updateBufferData(bufferId, size, (void*)data);
    ctx->m_glBufferData_enc(self, target, size, data, usage);
}

void GLEncoder::s_glBufferSubData(void * self, GLenum target, GLintptr offset, GLsizeiptr size, const GLvoid * data)
{
    GLEncoder *ctx = (GLEncoder *) self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    SET_ERROR_IF(target != GL_ARRAY_BUFFER &&
                 target != GL_ELEMENT_ARRAY_BUFFER, GL_INVALID_ENUM);
    GLuint bufferId = ctx->m_state->getBuffer(target);
    SET_ERROR_IF(bufferId==0, GL_INVALID_OPERATION);
    SET_ERROR_IF(size > 0 && data == NULL, GL_INVALID_VALUE);

    GLenum res = ctx->m_shared->subUpdateBufferData(bufferId, offset, size, (void*)data);
    SET_ERROR_IF(res, res);

    ctx->m_glBufferSubData_enc(self, target, offset, size, data);
}

void GLEncoder::s_glDeleteBuffers(void * self, GLsizei n, const GLuint * buffers)
{
    GLEncoder *ctx = (GLEncoder *) self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    SET_ERROR_IF(n<0, GL_INVALID_VALUE);
    SET_ERROR_IF(n>0 && buffers==NULL, GL_INVALID_VALUE);
    for (int i=0; i<n; i++) {
        ctx->m_shared->deleteBufferData(buffers[i]);
        // Real GL unbinds a deleted buffer; keeping the name bound
        // in guest state resurrects it on the host at restore-bind.
        if (buffers[i] != 0 &&
                buffers[i] == ctx->m_state->currentArrayVbo())
            ctx->m_state->bindBuffer(GL_ARRAY_BUFFER, 0);
        if (buffers[i] != 0 &&
                buffers[i] == ctx->m_state->currentIndexVbo())
            ctx->m_state->bindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        ctx->m_glDeleteBuffers_enc(self,1,&buffers[i]);
    }
}

// VBO-offset handling mirrors GL2Encoder (Build24 Galaxy fix): an
// enabled array whose recorded bufferObject is 0 but whose pointer
// is a small integer is a VBO offset whose capture was lost, not a
// client array to memcpy from address 0/4.  GL1 had no guard at
// all here.  See GL2Encoder.cpp for the full rationale.
static bool rbglIsOffsetPointer(const void *data)
{
    return (uintptr_t)data < 4096;
}

static GLuint rbglEffectiveBufferObject(GLClientState *clientState,
        const GLClientState::VertexAttribState *state)
{
    if (state->bufferObject != 0)
        return state->bufferObject;
    if (rbglIsOffsetPointer(state->data))
        return clientState->currentArrayVbo();
    return 0;
}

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

void GLEncoder::sendVertexData(GLint first, GLsizei count,
        bool vertexRangeKnown)
{
    if (!m_state || first < 0 || count < 0)
        return;
    for (int i = 0; i < GLClientState::LAST_LOCATION; i++) {
        bool enableDirty;
        const GLClientState::VertexAttribState *state = m_state->getStateAndEnableDirty(i, &enableDirty);
        if (!state) continue;
        if (!enableDirty && !state->enabled) continue;

        if ( i >= GLClientState::TEXCOORD0_LOCATION &&
            i <= GLClientState::TEXCOORD7_LOCATION ) {
            m_glClientActiveTexture_enc(this, GL_TEXTURE0 + i - GLClientState::TEXCOORD0_LOCATION);
        }

        if (!state->enabled) {
            m_glDisableClientState_enc(this, state->glConst);
            continue;
        }

        // GL1 analogue of the GL2 non-active attrib residual: a
        // texcoord array left enabled for a texture unit that is
        // not sampling (TEXTURE_2D/EXTERNAL disabled) is never read
        // by the host, but packing it with this draw's count can
        // read far past a buffer sized for an earlier draw.  Skip
        // and disable on the host; re-enabled every draw below when
        // the unit samples again.  Vertex/color arrays are always
        // consumed when enabled, so they are not filtered.
        if (i >= GLClientState::TEXCOORD0_LOCATION &&
                i <= GLClientState::TEXCOORD7_LOCATION &&
                !m_state->isTextureUnitEnabled(
                        i - GLClientState::TEXCOORD0_LOCATION)) {
            static volatile int s_skipLog = 0;
            if (__sync_fetch_and_add(&s_skipLog, 1) < 16)
                ALOGE("rbgl gl1 sendVertexData: texcoord loc %d "
                      "enabled but texture unit %d not sampling, "
                      "skipping pack count=%d",
                      i, i - GLClientState::TEXCOORD0_LOCATION, count);
            m_glDisableClientState_enc(this, state->glConst);
            continue;
        }

        GLuint recorded = state->bufferObject;
        GLuint bufferObject = rbglEffectiveBufferObject(m_state, state);
        bool rescued = (recorded == 0 && bufferObject != 0);
        if (bufferObject == 0 && vertexRangeKnown &&
                !rbglIsOffsetPointer(state->data)) {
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
            ALOGE("rbgl gl1 sendVertexData: loc %d enabled with "
                  "offset-like data %p and no array buffer, disabling",
                  i, state->data);
            m_glDisableClientState_enc(this, state->glConst);
            continue;
        }
        if (bufferObject != 0) {
            GLsizeiptr bufSize = rbglBufferSize(m_shared.Ptr(), bufferObject);
            if (bufSize <= 0 || (vertexRangeKnown &&
                    !rbglAttribRangeFits(state, first, count, bufSize))) {
                ALOGE("rbgl gl1 sendVertexData: loc %d buf=%u recorded=%u "
                      "data=%p bufSize=%d first=%d count=%d does not "
                      "fit, disabling", i, bufferObject, recorded,
                      state->data, (int)bufSize, first, count);
                m_glDisableClientState_enc(this, state->glConst);
                continue;
            }
        }
        uint64_t datalen = (uint64_t)state->elementSize * (uint64_t)count;
        if (bufferObject == 0 && datalen > 0xffffffffULL) {
            ALOGE("rbgl gl1 sendVertexData: loc %d client datalen "
                  "overflow elem=%u count=%d, disabling",
                  i, state->elementSize, count);
            m_glDisableClientState_enc(this, state->glConst);
            continue;
        }
        // Re-enable every draw: a previous draw may have
        // guard-disabled this array while guest state never toggled
        // (the old enableDirty-only send left it disabled on host).
        m_glEnableClientState_enc(this, state->glConst);

        int stride = state->stride == 0 ? state->elementSize : state->stride;
        int64_t firstIndex = (int64_t)stride * (int64_t)first;
        rbglGl1Trace("sendVertexData loc=%d buf=%u recorded=%u rescued=%d "
                "data=%p stride=%d elem=%u first=%d count=%d",
                i, bufferObject, recorded, rescued ? 1 : 0, state->data,
                state->stride, state->elementSize, first, count);

        if (bufferObject == 0) {
            // Client array: decoder pointer calls capture the host
            // ARRAY_BUFFER binding; unbind first, restore after.
            this->m_glBindBuffer_enc(this, GL_ARRAY_BUFFER, 0);
            unsigned char *src = (unsigned char *)state->data + firstIndex;
            switch(i) {
            case GLClientState::VERTEX_LOCATION:
                this->glVertexPointerData(this, state->size, state->type, state->stride, src, (GLuint)datalen);
                break;
            case GLClientState::NORMAL_LOCATION:
                this->glNormalPointerData(this, state->type, state->stride, src, (GLuint)datalen);
                break;
            case GLClientState::COLOR_LOCATION:
                this->glColorPointerData(this, state->size, state->type, state->stride, src, (GLuint)datalen);
                break;
            case GLClientState::TEXCOORD0_LOCATION:
            case GLClientState::TEXCOORD1_LOCATION:
            case GLClientState::TEXCOORD2_LOCATION:
            case GLClientState::TEXCOORD3_LOCATION:
            case GLClientState::TEXCOORD4_LOCATION:
            case GLClientState::TEXCOORD5_LOCATION:
            case GLClientState::TEXCOORD6_LOCATION:
            case GLClientState::TEXCOORD7_LOCATION:
                this->glTexCoordPointerData(this, i - GLClientState::TEXCOORD0_LOCATION, state->size, state->type, state->stride, src, (GLuint)datalen);
                break;
            case GLClientState::POINTSIZE_LOCATION:
                this->glPointSizePointerData(this, state->type, state->stride, src, (GLuint)datalen);
                break;
            case GLClientState::WEIGHT_LOCATION:
                this->glWeightPointerData(this, state->size, state->type, state->stride, src, (GLuint)datalen);
                break;
            case GLClientState::MATRIXINDEX_LOCATION:
                this->glMatrixIndexPointerData(this, state->size, state->type, state->stride, src, (GLuint)datalen);
                break;
            }
            this->m_glBindBuffer_enc(this, GL_ARRAY_BUFFER, m_state->currentArrayVbo());
        } else {
            this->m_glBindBuffer_enc(this, GL_ARRAY_BUFFER, bufferObject);
            GLuint offset = (GLuint)((uintptr_t)state->data +
                    (uintptr_t)firstIndex);
            switch(i) {
            case GLClientState::VERTEX_LOCATION:
                this->glVertexPointerOffset(this, state->size, state->type, state->stride, offset);
                break;
            case GLClientState::NORMAL_LOCATION:
                this->glNormalPointerOffset(this, state->type, state->stride, offset);
                break;
            case GLClientState::POINTSIZE_LOCATION:
                this->glPointSizePointerOffset(this, state->type, state->stride, offset);
                break;
            case GLClientState::COLOR_LOCATION:
                this->glColorPointerOffset(this, state->size, state->type, state->stride, offset);
                break;
            case GLClientState::TEXCOORD0_LOCATION:
            case GLClientState::TEXCOORD1_LOCATION:
            case GLClientState::TEXCOORD2_LOCATION:
            case GLClientState::TEXCOORD3_LOCATION:
            case GLClientState::TEXCOORD4_LOCATION:
            case GLClientState::TEXCOORD5_LOCATION:
            case GLClientState::TEXCOORD6_LOCATION:
            case GLClientState::TEXCOORD7_LOCATION:
                // No unit in the Offset entry: it applies to the
                // host client-active texture set at the loop top.
                this->glTexCoordPointerOffset(this, state->size, state->type, state->stride, offset);
                break;
            case GLClientState::WEIGHT_LOCATION:
                this->glWeightPointerOffset(this, state->size, state->type, state->stride, offset);
                break;
            case GLClientState::MATRIXINDEX_LOCATION:
                this->glMatrixIndexPointerOffset(this, state->size, state->type, state->stride, offset);
                break;
            }
            this->m_glBindBuffer_enc(this, GL_ARRAY_BUFFER, m_state->currentArrayVbo());
        }
    }
}

void GLEncoder::s_glDrawArrays(void *self, GLenum mode, GLint first, GLsizei count)
{
    GLEncoder *ctx = (GLEncoder *)self;
    rbglGl1Trace("glDrawArrays mode=0x%x first=%d count=%d", mode, first, count);
    RBGL_REQUIRE_STATE_VOID(ctx);
    SET_ERROR_IF(count < 0 || first < 0, GL_INVALID_VALUE);
    if (count == 0) return;
    ctx->sendVertexData(first, count);
    ctx->m_glDrawArrays_enc(ctx, mode, /*first*/ 0, count);
    rbglGl1Trace("glDrawArrays done count=%d", count);
}

void GLEncoder::s_glDrawElements(void *self, GLenum mode, GLsizei count, GLenum type, const void *indices)
{
    GLEncoder *ctx = (GLEncoder *)self;
    rbglGl1Trace("glDrawElements mode=0x%x count=%d type=0x%x indices=%p idxVbo=%u",
            mode, count, type, indices,
            ctx->m_state ? ctx->m_state->currentIndexVbo() : 0);
    RBGL_REQUIRE_STATE_VOID(ctx);
    SET_ERROR_IF(count<0, GL_INVALID_VALUE);
    if (count == 0) return;
    // Validate before any host binding side effect; the old code
    // only logged an unsupported type and drew anyway with
    // min/max still 0.
    switch (type) {
    case GL_BYTE: case GL_UNSIGNED_BYTE:
    case GL_SHORT: case GL_UNSIGNED_SHORT:
        break;
    default:
        ALOGE("rbgl gl1 glDrawElements unsupported index type=0x%x, "
              "ignoring draw", type);
        ctx->setError(GL_INVALID_ENUM);
        return;
    }

    bool has_immediate_arrays = false;
    bool has_indirect_arrays = false;
    for (int i = 0; i < GLClientState::LAST_LOCATION; i++) {
        const GLClientState::VertexAttribState *state = ctx->m_state->getState(i);
        // Residual texcoord arrays for non-sampling units do not
        // count as usable (sendVertexData skips them too).
        bool residualTexcoord =
            i >= GLClientState::TEXCOORD0_LOCATION &&
            i <= GLClientState::TEXCOORD7_LOCATION &&
            !ctx->m_state->isTextureUnitEnabled(
                    i - GLClientState::TEXCOORD0_LOCATION);
        if (state && state->enabled && !residualTexcoord) {
            if (rbglEffectiveBufferObject(ctx->m_state, state) != 0) {
                has_indirect_arrays = true;
            } else if (!rbglIsOffsetPointer(state->data)) {
                has_immediate_arrays = true;
            }
        }
    }
    if (!has_immediate_arrays && !has_indirect_arrays) {
        ALOGE("rbgl gl1 glDrawElements: no usable arrays, ignoring draw");
        ctx->sendVertexData(0, 1, false);
        ctx->setError(GL_INVALID_OPERATION);
        return;
    }

    GLuint guestIndexVbo = ctx->m_state->currentIndexVbo();
    bool adjustIndices = true;
    if (guestIndexVbo != 0) {
        BufferData *buf = ctx->m_shared->getBufferData(guestIndexVbo);
        if (!buf || buf->m_size <= 0) {
            ALOGE("rbgl gl1 glDrawElements: index VBO %u has no "
                  "BufferData, ignoring draw", guestIndexVbo);
            ctx->setError(GL_INVALID_OPERATION);
            return;
        }
        if ((GLintptr)indices < 0 ||
                (uint64_t)(uintptr_t)indices +
                    (uint64_t)count * glSizeof(type) > (uint64_t)buf->m_size) {
            ALOGE("rbgl gl1 glDrawElements: index VBO range off=%p "
                  "count=%d type=0x%x exceeds BufferData size=%d, "
                  "ignoring draw", indices, count, type, (int)buf->m_size);
            ctx->setError(GL_INVALID_OPERATION);
            return;
        }
        if (!has_immediate_arrays) {
            ctx->sendVertexData(0, count, false);
            ctx->m_glBindBuffer_enc(self, GL_ELEMENT_ARRAY_BUFFER, guestIndexVbo);
            ctx->glDrawElementsOffset(ctx, mode, count, type,
                    (GLuint)(uintptr_t)indices);
            rbglGl1Trace("glDrawElements done offset count=%d", count);
            adjustIndices = false;
        } else {
            if (!buf->m_fixedBuffer.ptr()) {
                ALOGE("rbgl gl1 glDrawElements: index VBO %u copy is "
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
            ALOGE("rbgl gl1 glDrawElements: offset-like client indices "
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
        ctx->sendVertexData(minIndex, maxIndex - minIndex + 1);
        // Host-pointer indices: unbind ELEMENT for the draw, then
        // restore the guest binding (old code left host unbound).
        ctx->m_glBindBuffer_enc(self, GL_ELEMENT_ARRAY_BUFFER, 0);
        ctx->glDrawElementsData(ctx, mode, count, type, adjustedIndices,
                                count * glSizeof(type));
        if (guestIndexVbo != 0)
            ctx->m_glBindBuffer_enc(self, GL_ELEMENT_ARRAY_BUFFER,
                    guestIndexVbo);
        rbglGl1Trace("glDrawElements done data count=%d min=%d max=%d",
                count, minIndex, maxIndex);
    }
}

void GLEncoder::s_glActiveTexture(void* self, GLenum texture)
{
    GLEncoder* ctx = (GLEncoder*)self;
    GLClientState* state = ctx->m_state;
    GLenum err;

    if ((err = state->setActiveTextureUnit(texture)) != GL_NO_ERROR) {
        ALOGE("%s:%s:%d GL error %#x\n", __FILE__, __FUNCTION__, __LINE__, err);
        ctx->setError(err);
        return;
    }

    ctx->m_glActiveTexture_enc(ctx, texture);
}

void GLEncoder::s_glBindTexture(void* self, GLenum target, GLuint texture)
{
    GLEncoder* ctx = (GLEncoder*)self;
    GLClientState* state = ctx->m_state;
    GLenum err;

    GLboolean firstUse;
    if ((err = state->bindTexture(target, texture, &firstUse)) != GL_NO_ERROR) {
        ALOGE("%s:%s:%d GL error %#x\n", __FILE__, __FUNCTION__, __LINE__, err);
        ctx->setError(err);
        return;
    }

    if (target != GL_TEXTURE_2D && target != GL_TEXTURE_EXTERNAL_OES) {
        ctx->m_glBindTexture_enc(ctx, target, texture);
        return;
    }

    GLenum priorityTarget = state->getPriorityEnabledTarget(GL_TEXTURE_2D);

    if (target == GL_TEXTURE_EXTERNAL_OES && firstUse) {
        // set TEXTURE_EXTERNAL_OES default states which differ from TEXTURE_2D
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

void GLEncoder::s_glDeleteTextures(void* self, GLsizei n, const GLuint* textures)
{
    GLEncoder* ctx = (GLEncoder*)self;
    GLClientState* state = ctx->m_state;

    state->deleteTextures(n, textures);
    ctx->m_glDeleteTextures_enc(ctx, n, textures);
}

void GLEncoder::s_glDisable(void* self, GLenum cap)
{
    GLEncoder* ctx = (GLEncoder*)self;
    GLClientState* state = ctx->m_state;

    if (cap == GL_TEXTURE_2D || cap == GL_TEXTURE_EXTERNAL_OES) {
        GLenum prevTarget = state->getPriorityEnabledTarget(GL_INVALID_ENUM);
        state->disableTextureTarget(cap);
        GLenum currTarget = state->getPriorityEnabledTarget(GL_INVALID_ENUM);

        if (prevTarget != currTarget) {
            if (currTarget == GL_INVALID_ENUM) {
                ctx->m_glDisable_enc(ctx, GL_TEXTURE_2D);
                currTarget = GL_TEXTURE_2D;
            }
            // maintain the invariant that when TEXTURE_EXTERNAL_OES is
            // disabled, the TEXTURE_2D binding is active, even if
            // TEXTURE_2D is also disabled.
            ctx->m_glBindTexture_enc(ctx, GL_TEXTURE_2D,
                    state->getBoundTexture(currTarget));
        }

    } else {
        ctx->m_glDisable_enc(ctx, cap);
    }
}

void GLEncoder::s_glEnable(void* self, GLenum cap)
{
    GLEncoder* ctx = (GLEncoder*)self;
    GLClientState* state = ctx->m_state;

    if (cap == GL_TEXTURE_2D || cap == GL_TEXTURE_EXTERNAL_OES) {
        GLenum prevTarget = state->getPriorityEnabledTarget(GL_INVALID_ENUM);
        state->enableTextureTarget(cap);
        GLenum currTarget = state->getPriorityEnabledTarget(GL_INVALID_ENUM);

        if (prevTarget != currTarget) {
            if (prevTarget == GL_INVALID_ENUM) {
                ctx->m_glEnable_enc(ctx, GL_TEXTURE_2D);
            }
            if (currTarget == GL_TEXTURE_EXTERNAL_OES) {
                ctx->m_glBindTexture_enc(ctx, GL_TEXTURE_2D,
                        state->getBoundTexture(currTarget));
            }
        }

    } else {
        ctx->m_glEnable_enc(ctx, cap);
    }
}

void GLEncoder::s_glGetTexParameterfv(void* self,
        GLenum target, GLenum pname, GLfloat* params)
{
    GLEncoder* ctx = (GLEncoder*)self;
    const GLClientState* state = ctx->m_state;

    if (target == GL_TEXTURE_2D || target == GL_TEXTURE_EXTERNAL_OES) {
        ctx->override2DTextureTarget(target);
        ctx->m_glGetTexParameterfv_enc(ctx, GL_TEXTURE_2D, pname, params);
        ctx->restore2DTextureTarget();
    } else {
        ctx->m_glGetTexParameterfv_enc(ctx, target, pname, params);
    }
}

void GLEncoder::s_glGetTexParameteriv(void* self,
        GLenum target, GLenum pname, GLint* params)
{
    GLEncoder* ctx = (GLEncoder*)self;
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

void GLEncoder::s_glGetTexParameterxv(void* self,
        GLenum target, GLenum pname, GLfixed* params)
{
    GLEncoder* ctx = (GLEncoder*)self;
    const GLClientState* state = ctx->m_state;

    if (target == GL_TEXTURE_2D || target == GL_TEXTURE_EXTERNAL_OES) {
        ctx->override2DTextureTarget(target);
        ctx->m_glGetTexParameterxv_enc(ctx, GL_TEXTURE_2D, pname, params);
        ctx->restore2DTextureTarget();
    } else {
        ctx->m_glGetTexParameterxv_enc(ctx, target, pname, params);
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

    case GL_GENERATE_MIPMAP:
        return param == GL_FALSE;

    default:
        return true;
    }
}

void GLEncoder::s_glTexParameterf(void* self,
        GLenum target, GLenum pname, GLfloat param)
{
    GLEncoder* ctx = (GLEncoder*)self;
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

void GLEncoder::s_glTexParameterfv(void* self,
        GLenum target, GLenum pname, const GLfloat* params)
{
    GLEncoder* ctx = (GLEncoder*)self;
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

void GLEncoder::s_glTexParameteri(void* self,
        GLenum target, GLenum pname, GLint param)
{
    GLEncoder* ctx = (GLEncoder*)self;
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

void GLEncoder::s_glTexParameterx(void* self,
        GLenum target, GLenum pname, GLfixed param)
{
    GLEncoder* ctx = (GLEncoder*)self;
    const GLClientState* state = ctx->m_state;

    SET_ERROR_IF((target == GL_TEXTURE_EXTERNAL_OES &&
            !isValidTextureExternalParam(pname, (GLenum)param)),
            GL_INVALID_ENUM);

    if (target == GL_TEXTURE_2D || target == GL_TEXTURE_EXTERNAL_OES) {
        ctx->override2DTextureTarget(target);
        ctx->m_glTexParameterx_enc(ctx, GL_TEXTURE_2D, pname, param);
        ctx->restore2DTextureTarget();
    } else {
        ctx->m_glTexParameterx_enc(ctx, target, pname, param);
    }
}

void GLEncoder::s_glTexParameteriv(void* self,
        GLenum target, GLenum pname, const GLint* params)
{
    GLEncoder* ctx = (GLEncoder*)self;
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

void GLEncoder::s_glTexParameterxv(void* self,
        GLenum target, GLenum pname, const GLfixed* params)
{
    GLEncoder* ctx = (GLEncoder*)self;
    const GLClientState* state = ctx->m_state;

    SET_ERROR_IF((target == GL_TEXTURE_EXTERNAL_OES &&
            !isValidTextureExternalParam(pname, (GLenum)params[0])),
            GL_INVALID_ENUM);

    if (target == GL_TEXTURE_2D || target == GL_TEXTURE_EXTERNAL_OES) {
        ctx->override2DTextureTarget(target);
        ctx->m_glTexParameterxv_enc(ctx, GL_TEXTURE_2D, pname, params);
        ctx->restore2DTextureTarget();
    } else {
        ctx->m_glTexParameterxv_enc(ctx, target, pname, params);
    }
}

void GLEncoder::override2DTextureTarget(GLenum target)
{
    if ((target == GL_TEXTURE_2D || target == GL_TEXTURE_EXTERNAL_OES) &&
        target != m_state->getPriorityEnabledTarget(GL_TEXTURE_2D)) {
            m_glBindTexture_enc(this, GL_TEXTURE_2D,
                    m_state->getBoundTexture(target));
    }
}

void GLEncoder::restore2DTextureTarget()
{
    GLenum priorityTarget = m_state->getPriorityEnabledTarget(GL_TEXTURE_2D);
    m_glBindTexture_enc(this, GL_TEXTURE_2D,
            m_state->getBoundTexture(priorityTarget));
}

GLEncoder::GLEncoder(IOStream *stream) : gl_encoder_context_t(stream)
{
    m_initialized = false;
    m_state = NULL;
    m_error = GL_NO_ERROR;
    m_num_compressedTextureFormats = 0;
    m_compressedTextureFormats = NULL;
    // overrides;
    m_glFlush_enc = set_glFlush(s_glFlush);
    m_glPixelStorei_enc = set_glPixelStorei(s_glPixelStorei);
    m_glVertexPointer_enc = set_glVertexPointer(s_glVertexPointer);
    m_glNormalPointer_enc = set_glNormalPointer(s_glNormalPointer);
    m_glColorPointer_enc = set_glColorPointer(s_glColorPointer);
    m_glPointSizePointerOES_enc = set_glPointSizePointerOES(s_glPointsizePointer);
    m_glClientActiveTexture_enc = set_glClientActiveTexture(s_glClientActiveTexture);
    m_glTexCoordPointer_enc = set_glTexCoordPointer(s_glTexcoordPointer);
    m_glMatrixIndexPointerOES_enc = set_glMatrixIndexPointerOES(s_glMatrixIndexPointerOES);
    m_glWeightPointerOES_enc = set_glWeightPointerOES(s_glWeightPointerOES);

    m_glGetIntegerv_enc = set_glGetIntegerv(s_glGetIntegerv);
    m_glGetFloatv_enc = set_glGetFloatv(s_glGetFloatv);
    m_glGetBooleanv_enc = set_glGetBooleanv(s_glGetBooleanv);
    m_glGetFixedv_enc = set_glGetFixedv(s_glGetFixedv);
    m_glGetPointerv_enc = set_glGetPointerv(s_glGetPointerv);

    m_glBindBuffer_enc = set_glBindBuffer(s_glBindBuffer);
    m_glBufferData_enc = set_glBufferData(s_glBufferData);
    m_glBufferSubData_enc = set_glBufferSubData(s_glBufferSubData);
    m_glDeleteBuffers_enc = set_glDeleteBuffers(s_glDeleteBuffers);

    m_glEnableClientState_enc = set_glEnableClientState(s_glEnableClientState);
    m_glDisableClientState_enc = set_glDisableClientState(s_glDisableClientState);
    m_glIsEnabled_enc = set_glIsEnabled(s_glIsEnabled);
    m_glDrawArrays_enc = set_glDrawArrays(s_glDrawArrays);
    m_glDrawElements_enc = set_glDrawElements(s_glDrawElements);
    set_glGetString(s_glGetString);
    set_glFinish(s_glFinish);
    m_glGetError_enc = set_glGetError(s_glGetError);

    m_glActiveTexture_enc = set_glActiveTexture(s_glActiveTexture);
    m_glBindTexture_enc = set_glBindTexture(s_glBindTexture);
    m_glDeleteTextures_enc = set_glDeleteTextures(s_glDeleteTextures);
    m_glDisable_enc = set_glDisable(s_glDisable);
    m_glEnable_enc = set_glEnable(s_glEnable);
    m_glGetTexParameterfv_enc = set_glGetTexParameterfv(s_glGetTexParameterfv);
    m_glGetTexParameteriv_enc = set_glGetTexParameteriv(s_glGetTexParameteriv);
    m_glGetTexParameterxv_enc = set_glGetTexParameterxv(s_glGetTexParameterxv);
    m_glTexParameterf_enc = set_glTexParameterf(s_glTexParameterf);
    m_glTexParameterfv_enc = set_glTexParameterfv(s_glTexParameterfv);
    m_glTexParameteri_enc = set_glTexParameteri(s_glTexParameteri);
    m_glTexParameterx_enc = set_glTexParameterx(s_glTexParameterx);
    m_glTexParameteriv_enc = set_glTexParameteriv(s_glTexParameteriv);
    m_glTexParameterxv_enc = set_glTexParameterxv(s_glTexParameterxv);
    m_glTexImage2D_enc = set_glTexImage2D(s_glTexImage2D);
    m_glTexSubImage2D_enc = set_glTexSubImage2D(s_glTexSubImage2D);
    m_glCompressedTexImage2D_enc =
        set_glCompressedTexImage2D(s_glCompressedTexImage2D);
    m_glCompressedTexSubImage2D_enc =
        set_glCompressedTexSubImage2D(s_glCompressedTexSubImage2D);
    m_glCopyTexImage2D_enc = set_glCopyTexImage2D(s_glCopyTexImage2D);
    m_glCopyTexSubImage2D_enc =
        set_glCopyTexSubImage2D(s_glCopyTexSubImage2D);
    m_glGenerateMipmapOES_enc =
        set_glGenerateMipmapOES(s_glGenerateMipmapOES);
}

GLEncoder::~GLEncoder()
{
    delete [] m_compressedTextureFormats;
}

size_t GLEncoder::pixelDataSize(GLsizei width, GLsizei height, GLenum format, GLenum type, int pack)
{
    assert(m_state != NULL);
    return m_state->pixelDataSize(width, height, format, type, pack);
}

void GLEncoder::s_glFinish(void *self)
{
    GLEncoder *ctx = (GLEncoder *)self;
    ctx->glFinishRoundTrip(self);
}

// Same shape as GL2Encoder: uploads bypassed override2DTextureTarget,
// so with GL_TEXTURE_EXTERNAL_OES enabled on the active unit a
// glBindTexture(GL_TEXTURE_2D, tex) never reached the host and the
// upload landed in the external texture, leaving tex zero-filled.
// Wrap the 2D upload/copy/mipmap entries; sampled log pairs with
// the host tex-upload line by pid+dims+checksum.
static void rbglGl1TexLog(GLEncoder* ctx, const char* what,
        GLenum target, GLint level, GLint xoff, GLint yoff,
        GLsizei width, GLsizei height, GLenum format, GLenum type,
        const void* pixels, size_t bytes)
{
    static volatile int s_count = 0;
    static volatile int s_mismatch = 0;
    int n = __sync_fetch_and_add(&s_count, 1);
    GLClientState* state =
        const_cast<GLClientState*>(ctx->state());
    GLenum priority = state
        ? state->getPriorityEnabledTarget(GL_TEXTURE_2D) : 0;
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
    ALOGE("rbgl gl1 tex #%d pid=%d %s target=0x%x level=%d off=%d,%d "
          "%dx%d fmt=0x%x type=0x%x align=%d unit=0x%x bound2d=%u "
          "boundExt=%u priority=0x%x bytes=%u sum=%08x nz4k=%u",
          n, (int)getpid(), what, target, level, xoff, yoff,
          width, height, format, type,
          state ? state->pixelStoreState()->unpack_alignment : -1,
          state ? state->getActiveTextureUnit() : 0,
          state ? state->getBoundTexture(GL_TEXTURE_2D) : 0,
          state ? state->getBoundTexture(GL_TEXTURE_EXTERNAL_OES) : 0,
          priority, (unsigned)bytes, pixels ? sum : 0,
          (unsigned)nz);
}

void GLEncoder::s_glTexImage2D(void* self, GLenum target, GLint level,
        GLint internalformat, GLsizei width, GLsizei height,
        GLint border, GLenum format, GLenum type, const GLvoid* pixels)
{
    GLEncoder* ctx = (GLEncoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    size_t bytes = pixels
        ? ctx->m_state->pixelDataSize(width, height, format, type, 0)
        : 0;
    rbglGl1TexLog(ctx, "glTexImage2D", target, level, 0, 0, width,
            height, format, type, pixels, bytes);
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

void GLEncoder::s_glTexSubImage2D(void* self, GLenum target,
        GLint level, GLint xoffset, GLint yoffset, GLsizei width,
        GLsizei height, GLenum format, GLenum type,
        const GLvoid* pixels)
{
    GLEncoder* ctx = (GLEncoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    size_t bytes = pixels
        ? ctx->m_state->pixelDataSize(width, height, format, type, 0)
        : 0;
    rbglGl1TexLog(ctx, "glTexSubImage2D", target, level, xoffset,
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

void GLEncoder::s_glCompressedTexImage2D(void* self, GLenum target,
        GLint level, GLenum internalformat, GLsizei width,
        GLsizei height, GLint border, GLsizei imageSize,
        const GLvoid* data)
{
    GLEncoder* ctx = (GLEncoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    rbglGl1TexLog(ctx, "glCompressedTexImage2D", target, level, 0, 0,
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

void GLEncoder::s_glCompressedTexSubImage2D(void* self, GLenum target,
        GLint level, GLint xoffset, GLint yoffset, GLsizei width,
        GLsizei height, GLenum format, GLsizei imageSize,
        const GLvoid* data)
{
    GLEncoder* ctx = (GLEncoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    rbglGl1TexLog(ctx, "glCompressedTexSubImage2D", target, level,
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

void GLEncoder::s_glCopyTexImage2D(void* self, GLenum target,
        GLint level, GLenum internalformat, GLint x, GLint y,
        GLsizei width, GLsizei height, GLint border)
{
    GLEncoder* ctx = (GLEncoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    rbglGl1TexLog(ctx, "glCopyTexImage2D", target, level, x, y, width,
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

void GLEncoder::s_glCopyTexSubImage2D(void* self, GLenum target,
        GLint level, GLint xoffset, GLint yoffset, GLint x, GLint y,
        GLsizei width, GLsizei height)
{
    GLEncoder* ctx = (GLEncoder*)self;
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

void GLEncoder::s_glGenerateMipmapOES(void* self, GLenum target)
{
    GLEncoder* ctx = (GLEncoder*)self;
    RBGL_REQUIRE_STATE_VOID(ctx);
    if (target == GL_TEXTURE_2D) {
        ctx->override2DTextureTarget(target);
        ctx->m_glGenerateMipmapOES_enc(ctx, GL_TEXTURE_2D);
        ctx->restore2DTextureTarget();
    } else {
        ctx->m_glGenerateMipmapOES_enc(ctx, target);
    }
}
