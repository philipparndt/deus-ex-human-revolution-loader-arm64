// Metal renderer: GL state entry points (they only record state).
#include "mgl.h"

#include <OpenGL/gl.h>
#include <OpenGL/glext.h>

static void unsupported_cap(GLenum cap, bool on) {
    static GLenum warned[32];
    for (int i = 0; i < 32; i++) {
        if (warned[i] == cap) return;
        if (!warned[i]) {
            warned[i] = cap;
            LOGE("mgl: gl%sable(%#x) not supported", on ? "En" : "Dis", cap);
            return;
        }
    }
}

static void set_cap(GLenum cap, bool on) {
    struct mgl_ctx *c = mgl_cur();
    switch (cap) {
    case GL_BLEND: c->blend = on; break;
    case GL_DEPTH_TEST: c->depth_test = on; break;
    case GL_STENCIL_TEST: c->stencil_test = on; break;
    case GL_CULL_FACE: c->cull = on; break;
    case GL_SCISSOR_TEST: c->scissor_test = on; break;
    case GL_POLYGON_OFFSET_FILL: c->poly_offset = on; break;
    case GL_ALPHA_TEST: c->alpha_test = on; break;
    case GL_SAMPLE_ALPHA_TO_COVERAGE: c->alpha_to_coverage = on; break;
    case GL_FRAMEBUFFER_SRGB: c->srgb = on; break;
    case GL_VERTEX_PROGRAM_ARB: c->vp_on = on; break;
    case GL_FRAGMENT_PROGRAM_ARB: c->fp_on = on; break;
    case GL_FOG: c->fog = on; break;
    case GL_TEXTURE_2D:
        if (c->active_unit < MGL_FF_UNITS) c->ff_tex2d = (c->ff_tex2d & ~(1u << c->active_unit)) | (uint16_t)on << c->active_unit;
        break;
    case GL_TEXTURE_CUBE_MAP:
        if (c->active_unit < MGL_FF_UNITS)
            c->ff_texcube = (c->ff_texcube & ~(1u << c->active_unit)) | (uint16_t)on << c->active_unit;
        break;
    // no effect with programs / not needed
    case GL_DITHER:
    case GL_MULTISAMPLE:
    case GL_LIGHTING:
    case GL_TEXTURE_3D:
    case GL_NORMALIZE:
    case GL_COLOR_MATERIAL:
    case GL_LINE_SMOOTH:
    case GL_POLYGON_SMOOTH:
    case GL_POINT_SMOOTH:
    case GL_VERTEX_PROGRAM_POINT_SIZE:
    case GL_TEXTURE_CUBE_MAP_SEAMLESS:
    case 0x86A6 /* ? (enabled at start) */:
    case 0x86A7:
    case 0x8DB9 + 1:
        break;
    default:
        if (cap >= GL_CLIP_PLANE0 && cap <= GL_CLIP_PLANE5) {
            if (on) unsupported_cap(cap, on);
            break;
        }
        if (cap >= GL_LIGHT0 && cap <= GL_LIGHT7) break;
        if (cap >= GL_TEXTURE_GEN_S && cap <= GL_TEXTURE_GEN_Q) { // fixed-function texgen: off is the default
            if (on) unsupported_cap(cap, on);
            break;
        }
        unsupported_cap(cap, on);
    }
}
MGL_THUNK(glEnable) { set_cap(ARG(0), true); }
MGL_THUNK(glDisable) { set_cap(ARG(0), false); }
MGL_THUNK(glIsEnabled) {
    struct mgl_ctx *c = mgl_cur();
    switch (ARG(0)) {
    case GL_BLEND: RET(c->blend);
    case GL_DEPTH_TEST: RET(c->depth_test);
    case GL_STENCIL_TEST: RET(c->stencil_test);
    case GL_CULL_FACE: RET(c->cull);
    case GL_SCISSOR_TEST: RET(c->scissor_test);
    case GL_ALPHA_TEST: RET(c->alpha_test);
    default: RET(0);
    }
}
static void set_cap_indexed(GLenum cap, GLuint i, bool on) {
    if (cap == GL_BLEND && i == 0) {
        mgl_cur()->blend = on;
        return;
    }
    LOGE("mgl: indexed enable %#x[%u] not supported", cap, i);
}
MGL_THUNK(glEnableIndexedEXT) { set_cap_indexed(ARG(0), ARG(1), true); }
MGL_THUNK(glDisableIndexedEXT) { set_cap_indexed(ARG(0), ARG(1), false); }
MGL_THUNK(glEnablei) { set_cap_indexed(ARG(0), ARG(1), true); }
MGL_THUNK(glDisablei) { set_cap_indexed(ARG(0), ARG(1), false); }

MGL_THUNK(glBlendFunc) {
    struct mgl_ctx *c = mgl_cur();
    c->blend_src_rgb = c->blend_src_a = ARG(0);
    c->blend_dst_rgb = c->blend_dst_a = ARG(1);
}
MGL_THUNK(glBlendFuncSeparate) {
    struct mgl_ctx *c = mgl_cur();
    c->blend_src_rgb = ARG(0), c->blend_dst_rgb = ARG(1), c->blend_src_a = ARG(2), c->blend_dst_a = ARG(3);
}
MGL_THUNK(glBlendEquation) {
    struct mgl_ctx *c = mgl_cur();
    c->blend_eq_rgb = c->blend_eq_a = ARG(0);
}
MGL_THUNK(glBlendEquationSeparate) {
    struct mgl_ctx *c = mgl_cur();
    c->blend_eq_rgb = ARG(0), c->blend_eq_a = ARG(1);
}
MGL_THUNK(glBlendColor) {
    struct mgl_ctx *c = mgl_cur();
    for (int i = 0; i < 4; i++) c->blend_color[i] = ARGF(i);
}

static uint8_t mask4(GLboolean r_, GLboolean g, GLboolean b, GLboolean a) {
    return (r_ ? MTLColorWriteMaskRed : 0) | (g ? MTLColorWriteMaskGreen : 0) | (b ? MTLColorWriteMaskBlue : 0) |
           (a ? MTLColorWriteMaskAlpha : 0);
}
MGL_THUNK(glColorMask) {
    struct mgl_ctx *c = mgl_cur();
    memset(c->color_mask, mask4(ARG(0) & 0xff, ARG(1) & 0xff, ARG(2) & 0xff, ARG(3) & 0xff), sizeof c->color_mask);
}
MGL_THUNK(glColorMaskIndexedEXT) {
    struct mgl_ctx *c = mgl_cur();
    if (ARG(0) < MGL_COLOR_ATTS) c->color_mask[ARG(0)] = mask4(ARG(1) & 0xff, ARG(2) & 0xff, ARG(3) & 0xff, ARG(4) & 0xff);
}
MGL_THUNK(glColorMaski) { mgl_impl_glColorMaskIndexedEXT(r); }

MGL_THUNK(glDepthFunc) { mgl_cur()->depth_func = ARG(0); }
MGL_THUNK(glDepthMask) { mgl_cur()->depth_mask = ARG(0) & 0xff; }
MGL_THUNK(glDepthRange) {
    struct mgl_ctx *c = mgl_cur();
    c->depth_near = ARGD(0), c->depth_far = ARGD(2);
}
MGL_THUNK(glDepthBoundsEXT) {}

static void stencil_func(int face, GLenum f, GLint ref, GLuint mask) {
    struct mgl_ctx *c = mgl_cur();
    for (int i = 0; i < 2; i++)
        if (face == GL_FRONT_AND_BACK || face == (i ? GL_BACK : GL_FRONT))
            c->stencil_func[i] = f, c->stencil_ref[i] = ref, c->stencil_vmask[i] = mask;
}
static void stencil_op(int face, GLenum sf, GLenum zf, GLenum zp) {
    struct mgl_ctx *c = mgl_cur();
    for (int i = 0; i < 2; i++)
        if (face == GL_FRONT_AND_BACK || face == (i ? GL_BACK : GL_FRONT))
            c->stencil_fail[i] = sf, c->stencil_zfail[i] = zf, c->stencil_zpass[i] = zp;
}
MGL_THUNK(glStencilFunc) { stencil_func(GL_FRONT_AND_BACK, ARG(0), ARGI(1), ARG(2)); }
MGL_THUNK(glStencilFuncSeparate) { stencil_func(ARG(0), ARG(1), ARGI(2), ARG(3)); }
MGL_THUNK(glStencilOp) { stencil_op(GL_FRONT_AND_BACK, ARG(0), ARG(1), ARG(2)); }
MGL_THUNK(glStencilOpSeparate) { stencil_op(ARG(0), ARG(1), ARG(2), ARG(3)); }
MGL_THUNK(glStencilMask) {
    struct mgl_ctx *c = mgl_cur();
    c->stencil_wmask[0] = c->stencil_wmask[1] = ARG(0);
}
MGL_THUNK(glStencilMaskSeparate) {
    struct mgl_ctx *c = mgl_cur();
    if (ARG(0) != GL_BACK) c->stencil_wmask[0] = ARG(1);
    if (ARG(0) != GL_FRONT) c->stencil_wmask[1] = ARG(1);
}

MGL_THUNK(glCullFace) { mgl_cur()->cull_mode = ARG(0); }
MGL_THUNK(glFrontFace) { mgl_cur()->front_face = ARG(0); }
MGL_THUNK(glViewport) {
    struct mgl_ctx *c = mgl_cur();
    for (int i = 0; i < 4; i++) c->viewport[i] = ARGI(i);
}
MGL_THUNK(glScissor) {
    struct mgl_ctx *c = mgl_cur();
    for (int i = 0; i < 4; i++) c->scissor[i] = ARGI(i);
}
MGL_THUNK(glPolygonOffset) {
    struct mgl_ctx *c = mgl_cur();
    c->poly_factor = ARGF(0), c->poly_units = ARGF(1);
}
MGL_THUNK(glAlphaFunc) {
    struct mgl_ctx *c = mgl_cur();
    c->alpha_func = ARG(0), c->alpha_ref = ARGF(1);
}
MGL_THUNK(glClearColor) {
    struct mgl_ctx *c = mgl_cur();
    for (int i = 0; i < 4; i++) c->clear_color[i] = ARGF(i);
}
MGL_THUNK(glClearDepth) { mgl_cur()->clear_depth = ARGD(0); }
MGL_THUNK(glClearStencil) { mgl_cur()->clear_stencil = ARGI(0); }

MGL_THUNK(glPixelStorei) {
    struct mgl_ctx *c = mgl_cur();
    GLint v = ARGI(1);
    switch (ARG(0)) {
    case GL_UNPACK_ALIGNMENT: c->unpack_align = v > 0 ? v : 1; break;
    case GL_UNPACK_ROW_LENGTH: c->unpack_row_len = v; break;
    case GL_UNPACK_SKIP_ROWS: c->unpack_skip_rows = v; break;
    case GL_UNPACK_SKIP_PIXELS: c->unpack_skip_pixels = v; break;
    case GL_UNPACK_IMAGE_HEIGHT: c->unpack_image_height = v; break;
    case GL_PACK_ALIGNMENT: c->pack_align = v > 0 ? v : 1; break;
    case GL_PACK_ROW_LENGTH: c->pack_row_len = v; break;
    case GL_UNPACK_CLIENT_STORAGE_APPLE:
    case GL_UNPACK_SWAP_BYTES:
    case GL_UNPACK_LSB_FIRST: break;
    default: LOGE("mgl: glPixelStorei(%#x, %d) not supported", ARG(0), v);
    }
}

// --- vertex attributes -----------------------------------------------------------------------
MGL_THUNK(glVertexAttribPointer) {
    struct mgl_ctx *c = mgl_cur();
    GLuint i = ARG(0);
    if (i >= MGL_ATTRIBS) return;
    struct mgl_attrib *a = &c->attr[i];
    a->size = ARGI(1), a->type = ARG(2), a->norm = ARG(3) & 0xff, a->stride = ARGI(4), a->ptr = ARG(5);
    a->buf = c->array_buf;
}
MGL_THUNK(glVertexAttribPointerARB) { mgl_impl_glVertexAttribPointer(r); }
MGL_THUNK(glEnableVertexAttribArray) {
    if (ARG(0) < MGL_ATTRIBS) mgl_cur()->attr[ARG(0)].enabled = true;
}
MGL_THUNK(glDisableVertexAttribArray) {
    if (ARG(0) < MGL_ATTRIBS) mgl_cur()->attr[ARG(0)].enabled = false;
}
MGL_THUNK(glEnableVertexAttribArrayARB) { mgl_impl_glEnableVertexAttribArray(r); }
MGL_THUNK(glDisableVertexAttribArrayARB) { mgl_impl_glDisableVertexAttribArray(r); }
MGL_THUNK(glVertexAttribDivisorARB) {
    if (ARG(0) < MGL_ATTRIBS) mgl_cur()->attr[ARG(0)].divisor = ARG(1);
}
MGL_THUNK(glVertexAttribDivisor) { mgl_impl_glVertexAttribDivisorARB(r); }
MGL_THUNK(glVertexAttrib4f) {
    if (ARG(0) < MGL_ATTRIBS)
        for (int k = 0; k < 4; k++) mgl_cur()->cur_attr[ARG(0)][k] = ARGF(1 + k);
}
MGL_THUNK(glVertexAttrib4fv) {
    if (ARG(0) < MGL_ATTRIBS) memcpy(mgl_cur()->cur_attr[ARG(0)], ARGP(1), 16);
}

// --- misc ------------------------------------------------------------------------------------
MGL_THUNK(glHint) {}
MGL_THUNK(glClampColorARB) {}
MGL_THUNK(glProvokingVertexEXT) {}
MGL_THUNK(glGetError) { RET(0); }
// GL guarantees that glFlush hands the context's commands to the GPU: they
// complete in finite time, and only then are its changes to shared objects
// (uploads, mipmaps, render-to-texture) visible to another context of the
// share group. A command buffer that stays open here would also keep one of
// the three in-flight slots (mgl_cmdbuf) until the context presents or
// finishes. So the open command buffer is committed, without waiting.
MGL_THUNK(glFlush) {
    struct mgl_ctx *c = mgl_cur();
    if (c->cb) mgl_submit(c, false);
}
MGL_THUNK(glFinish) { mgl_submit(mgl_cur(), true); }
MGL_THUNK(glPolygonMode) {}
MGL_THUNK(glPixelStoref) {}
