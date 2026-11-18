// opengl32 functions that cannot simply forward (see tools/gen_win_gl.py):
// buffer mapping, sync objects, glShaderSource and the GL_ARB_shader_objects
// entry points (GLhandleARB is a pointer on macOS; Apple's handles are the
// same names as the core API's), and the WGL extension strings.
#include "win.h"

#define GL_SILENCE_DEPRECATION
#define GL_GLEXT_PROTOTYPES
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

// --- buffer mapping ---------------------------------------------------------------------------------------------
// The driver's mapping is host memory the guest cannot reach: glMapBuffer
// returns a guest shadow of the whole buffer (filled from the buffer when it
// is mapped for reading), glUnmapBuffer uploads it.
struct shadow {
    GLuint name;
    gaddr_t mem;
    uint32_t size;
    GLenum access;
};
static struct shadow shadows[4096];
static int nshadows;
static pthread_mutex_t shadow_lock = PTHREAD_MUTEX_INITIALIZER;

static GLenum binding_of(GLenum target) {
    switch (target) {
    case GL_ARRAY_BUFFER: return GL_ARRAY_BUFFER_BINDING;
    case GL_ELEMENT_ARRAY_BUFFER: return GL_ELEMENT_ARRAY_BUFFER_BINDING;
    case GL_PIXEL_PACK_BUFFER: return GL_PIXEL_PACK_BUFFER_BINDING;
    case GL_PIXEL_UNPACK_BUFFER: return GL_PIXEL_UNPACK_BUFFER_BINDING;
    default: return 0;
    }
}

static struct shadow *shadow_of(GLuint name, bool create) {
    for (int i = 0; i < nshadows; i++)
        if (shadows[i].name == name) return &shadows[i];
    if (!create || nshadows == 4096) return NULL;
    struct shadow *s = &shadows[nshadows++];
    memset(s, 0, sizeof *s);
    s->name = name;
    return s;
}

static gaddr_t map_buffer(GLenum target, GLenum access) {
    GLenum b = binding_of(target);
    GLint name = 0, size = 0;
    if (b) glGetIntegerv(b, &name);
    if (!name) return 0;
    glGetBufferParameteriv(target, GL_BUFFER_SIZE, &size);
    if (size <= 0) return 0;
    pthread_mutex_lock(&shadow_lock);
    struct shadow *s = shadow_of((GLuint)name, true);
    if (!s) {
        pthread_mutex_unlock(&shadow_lock);
        return 0;
    }
    if (s->size < (uint32_t)size) {
        if (s->mem) gheap_free(s->mem);
        s->mem = gheap_alloc((uint32_t)size);
        s->size = (uint32_t)size;
    }
    s->access = access;
    gaddr_t mem = s->mem;
    pthread_mutex_unlock(&shadow_lock);
    if (access != GL_WRITE_ONLY) glGetBufferSubData(target, 0, size, g2h(mem));
    return mem;
}
static GLboolean unmap_buffer(GLenum target) {
    GLenum b = binding_of(target);
    GLint name = 0, size = 0;
    if (b) glGetIntegerv(b, &name);
    if (!name) return GL_FALSE;
    pthread_mutex_lock(&shadow_lock);
    struct shadow *s = shadow_of((GLuint)name, false);
    gaddr_t mem = s ? s->mem : 0;
    GLenum access = s ? s->access : 0;
    pthread_mutex_unlock(&shadow_lock);
    if (!mem) return GL_FALSE;
    glGetBufferParameteriv(target, GL_BUFFER_SIZE, &size);
    if (access != GL_READ_ONLY && size > 0) glBufferSubData(target, 0, size, g2h(mem));
    return GL_TRUE;
}
WAPI(opengl32, glMapBuffer, 2) { RET(map_buffer(ARG(0), ARG(1))); }
WAPI(opengl32, glMapBufferARB, 2) { RET(map_buffer(ARG(0), ARG(1))); }
WAPI(opengl32, glUnmapBuffer, 1) { RET(unmap_buffer(ARG(0))); }
WAPI(opengl32, glUnmapBufferARB, 1) { RET(unmap_buffer(ARG(0))); }

// --- sync objects: guest handles index a table ----------------------------------------------------------------
static GLsync syncs[1024];
static pthread_mutex_t sync_lock = PTHREAD_MUTEX_INITIALIZER;
static GLsync sync_get(uint32_t h) { return h && h <= 1024 ? syncs[h - 1] : NULL; }
WAPI(opengl32, glFenceSync, 2) {
    GLsync s = glFenceSync(ARG(0), ARG(1));
    if (!s) RET(0);
    pthread_mutex_lock(&sync_lock);
    for (uint32_t i = 0; i < 1024; i++)
        if (!syncs[i]) {
            syncs[i] = s;
            pthread_mutex_unlock(&sync_lock);
            RET(i + 1);
        }
    pthread_mutex_unlock(&sync_lock);
    glDeleteSync(s);
    RET(0);
}
WAPI(opengl32, glDeleteSync, 1) {
    pthread_mutex_lock(&sync_lock);
    GLsync s = sync_get(ARG(0));
    if (s) syncs[ARG(0) - 1] = NULL;
    pthread_mutex_unlock(&sync_lock);
    if (s) glDeleteSync(s);
}
WAPI(opengl32, glIsSync, 1) { RET(sync_get(ARG(0)) != NULL); }
// glClientWaitSync(sync, flags, GLuint64 timeout)
WAPI(opengl32, glClientWaitSync, 4) {
    GLsync s = sync_get(ARG(0));
    RET(s ? glClientWaitSync(s, ARG(1), ARG64(2)) : GL_WAIT_FAILED);
}
WAPI(opengl32, glWaitSync, 4) {
    GLsync s = sync_get(ARG(0));
    if (s) glWaitSync(s, ARG(1), ARG64(2));
}
WAPI(opengl32, glGetSynciv, 5) {
    GLsync s = sync_get(ARG(0));
    if (s) glGetSynciv(s, ARG(1), (GLsizei)ARG(2), ARG(3) ? ARGP(3) : NULL, ARGP(4));
}

// --- shaders --------------------------------------------------------------------------------------------------
// glShaderSource(shader, count, const char **strings, const GLint *lengths): guest pointer array
static void shader_source(GLuint sh, uint32_t count, gaddr_t strs, gaddr_t lens) {
    const GLchar **p = calloc(count ? count : 1, sizeof *p);
    for (uint32_t i = 0; i < count; i++) p[i] = g2h(gread32(strs + 4 * i));
    glShaderSource(sh, (GLsizei)count, p, lens ? g2h(lens) : NULL);
    free(p);
}
WAPI(opengl32, glShaderSource, 4) { shader_source(ARG(0), ARG(1), ARG(2), ARG(3)); }
WAPI(opengl32, glShaderSourceARB, 4) { shader_source(ARG(0), ARG(1), ARG(2), ARG(3)); }

WAPI(opengl32, glCreateProgramObjectARB, 0) { RET(glCreateProgram()); }
WAPI(opengl32, glCreateShaderObjectARB, 1) { RET(glCreateShader(ARG(0))); }
WAPI(opengl32, glCompileShaderARB, 1) { glCompileShader(ARG(0)); }
WAPI(opengl32, glAttachObjectARB, 2) { glAttachShader(ARG(0), ARG(1)); }
WAPI(opengl32, glDetachObjectARB, 2) { glDetachShader(ARG(0), ARG(1)); }
WAPI(opengl32, glLinkProgramARB, 1) { glLinkProgram(ARG(0)); }
WAPI(opengl32, glValidateProgramARB, 1) { glValidateProgram(ARG(0)); }
WAPI(opengl32, glUseProgramObjectARB, 1) { glUseProgram(ARG(0)); }
WAPI(opengl32, glDeleteObjectARB, 1) {
    if (glIsProgram(ARG(0))) glDeleteProgram(ARG(0));
    else if (glIsShader(ARG(0))) glDeleteShader(ARG(0));
}
WAPI(opengl32, glGetHandleARB, 1) {
    GLint p = 0;
    if (ARG(0) == GL_PROGRAM_OBJECT_ARB) glGetIntegerv(GL_CURRENT_PROGRAM, &p);
    RET((uint32_t)p);
}
// glGetInfoLogARB(obj, max, *length, log)
WAPI(opengl32, glGetInfoLogARB, 4) {
    GLsizei *len = ARG(2) ? ARGP(2) : NULL;
    if (glIsProgram(ARG(0))) glGetProgramInfoLog(ARG(0), (GLsizei)ARG(1), len, ARGP(3));
    else glGetShaderInfoLog(ARG(0), (GLsizei)ARG(1), len, ARGP(3));
}
static void object_param(GLuint obj, GLenum pname, GLint *out) {
    bool prog = glIsProgram(obj);
    if (pname == GL_OBJECT_TYPE_ARB) {
        *out = prog ? GL_PROGRAM_OBJECT_ARB : GL_SHADER_OBJECT_ARB;
        return;
    }
    if (pname == GL_OBJECT_SUBTYPE_ARB) {
        if (prog) *out = 0;
        else glGetShaderiv(obj, GL_SHADER_TYPE, out);
        return;
    }
    if (prog) glGetProgramiv(obj, pname, out);
    else glGetShaderiv(obj, pname, out);
}
WAPI(opengl32, glGetObjectParameterivARB, 3) { object_param(ARG(0), ARG(1), ARGP(2)); }
WAPI(opengl32, glGetObjectParameterfvARB, 3) {
    GLint v = 0;
    object_param(ARG(0), ARG(1), &v);
    float f = (float)v;
    memcpy(ARGP(2), &f, 4);
}
WAPI(opengl32, glGetAttachedObjectsARB, 4) {
    glGetAttachedShaders(ARG(0), (GLsizei)ARG(1), ARG(2) ? ARGP(2) : NULL, ARGP(3));
}
WAPI(opengl32, glGetShaderSourceARB, 4) { glGetShaderSource(ARG(0), (GLsizei)ARG(1), ARG(2) ? ARGP(2) : NULL, ARGP(3)); }
WAPI(opengl32, glGetUniformLocationARB, 2) { RET(glGetUniformLocation(ARG(0), ARGS(1))); }
WAPI(opengl32, glGetAttribLocationARB, 2) { RET(glGetAttribLocation(ARG(0), ARGS(1))); }
WAPI(opengl32, glBindAttribLocationARB, 3) { glBindAttribLocation(ARG(0), ARG(1), ARGS(2)); }
// glGetActive{Attrib,Uniform}ARB(prog, index, max, *length, *size, *type, name)
WAPI(opengl32, glGetActiveAttribARB, 7) {
    glGetActiveAttrib(ARG(0), ARG(1), (GLsizei)ARG(2), ARG(3) ? ARGP(3) : NULL, ARGP(4), ARGP(5), ARGP(6));
}
WAPI(opengl32, glGetActiveUniformARB, 7) {
    glGetActiveUniform(ARG(0), ARG(1), (GLsizei)ARG(2), ARG(3) ? ARGP(3) : NULL, ARGP(4), ARGP(5), ARGP(6));
}
WAPI(opengl32, glGetUniformfvARB, 3) { glGetUniformfv(ARG(0), ARGI(1), ARGP(2)); }
WAPI(opengl32, glGetUniformivARB, 3) { glGetUniformiv(ARG(0), ARGI(1), ARGP(2)); }

// --- WGL extensions ---------------------------------------------------------------------------------------------
static gaddr_t wgl_extensions(void) {
    static gaddr_t s;
    if (!s) s = gheap_strdup("WGL_ARB_extensions_string WGL_EXT_extensions_string WGL_EXT_swap_control");
    return s;
}
WAPI(opengl32, wglGetExtensionsStringARB, 1) { RET(wgl_extensions()); }
WAPI(opengl32, wglGetExtensionsStringEXT, 0) { RET(wgl_extensions()); }
