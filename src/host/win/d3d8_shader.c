// Direct3D 8 shader byte code: listing and translation to Metal Shading Language.
//
// Byte code: a version token (0xfffe01xx vertex, 0xffff01xx pixel), then
// instructions (opcode token, destination token, source tokens; shader model 1
// has no length field, the opcode decides), comments (opcode 0xfffe with a
// length) and the end token 0x0000ffff.
#include "d3d8_shader.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { OP_NOP, OP_MOV, OP_ADD, OP_SUB, OP_MAD, OP_MUL, OP_RCP, OP_RSQ, OP_DP3, OP_DP4, OP_MIN, OP_MAX, OP_SLT, OP_SGE,
       OP_EXP, OP_LOG, OP_LIT, OP_DST, OP_LRP, OP_FRC, OP_M4X4, OP_M4X3, OP_M3X4, OP_M3X3, OP_M3X2,
       OP_TEXCOORD = 0x40, OP_TEXKILL, OP_TEX, OP_TEXBEM, OP_TEXBEML, OP_TEXREG2AR, OP_TEXREG2GB, OP_TEXM3X2PAD,
       OP_TEXM3X2TEX, OP_TEXM3X3PAD, OP_TEXM3X3TEX, OP_TEXM3X3DIFF, OP_TEXM3X3SPEC, OP_TEXM3X3VSPEC, OP_EXPP, OP_LOGP,
       OP_CND, OP_DEF, OP_TEXREG2RGB, OP_TEXDP3TEX, OP_TEXM3X2DEPTH, OP_TEXDP3, OP_TEXM3X3, OP_TEXDEPTH, OP_CMP, OP_BEM,
       OP_COMMENT = 0xfffe, OP_END = 0xffff };
enum { RT_TEMP, RT_INPUT, RT_CONST, RT_ADDR_TEX, RT_RASTOUT, RT_ATTROUT, RT_TEXCRDOUT };

static const struct opinfo {
    uint16_t op;
    const char *name;
    int8_t ndst, nsrc;
} ops[] = {
    {OP_NOP, "nop", 0, 0},          {OP_MOV, "mov", 1, 1},          {OP_ADD, "add", 1, 2},
    {OP_SUB, "sub", 1, 2},          {OP_MAD, "mad", 1, 3},          {OP_MUL, "mul", 1, 2},
    {OP_RCP, "rcp", 1, 1},          {OP_RSQ, "rsq", 1, 1},          {OP_DP3, "dp3", 1, 2},
    {OP_DP4, "dp4", 1, 2},          {OP_MIN, "min", 1, 2},          {OP_MAX, "max", 1, 2},
    {OP_SLT, "slt", 1, 2},          {OP_SGE, "sge", 1, 2},          {OP_EXP, "exp", 1, 1},
    {OP_LOG, "log", 1, 1},          {OP_LIT, "lit", 1, 1},          {OP_DST, "dst", 1, 2},
    {OP_LRP, "lrp", 1, 3},          {OP_FRC, "frc", 1, 1},          {OP_M4X4, "m4x4", 1, 2},
    {OP_M4X3, "m4x3", 1, 2},        {OP_M3X4, "m3x4", 1, 2},        {OP_M3X3, "m3x3", 1, 2},
    {OP_M3X2, "m3x2", 1, 2},        {OP_TEXCOORD, "texcoord", 1, 0}, {OP_TEXKILL, "texkill", 1, 0},
    {OP_TEX, "tex", 1, 0},          {OP_TEXBEM, "texbem", 1, 1},    {OP_TEXBEML, "texbeml", 1, 1},
    {OP_TEXREG2AR, "texreg2ar", 1, 1}, {OP_TEXREG2GB, "texreg2gb", 1, 1}, {OP_TEXM3X2PAD, "texm3x2pad", 1, 1},
    {OP_TEXM3X2TEX, "texm3x2tex", 1, 1}, {OP_TEXM3X3PAD, "texm3x3pad", 1, 1}, {OP_TEXM3X3TEX, "texm3x3tex", 1, 1},
    {OP_TEXM3X3SPEC, "texm3x3spec", 1, 2}, {OP_TEXM3X3VSPEC, "texm3x3vspec", 1, 1}, {OP_EXPP, "expp", 1, 1},
    {OP_LOGP, "logp", 1, 1},        {OP_CND, "cnd", 1, 3},          {OP_DEF, "def", 1, 0},
    {OP_TEXREG2RGB, "texreg2rgb", 1, 1}, {OP_TEXDP3TEX, "texdp3tex", 1, 1}, {OP_TEXM3X2DEPTH, "texm3x2depth", 1, 1},
    {OP_TEXDP3, "texdp3", 1, 1},    {OP_TEXM3X3, "texm3x3", 1, 1},  {OP_TEXDEPTH, "texdepth", 1, 0},
    {OP_CMP, "cmp", 1, 3},          {OP_BEM, "bem", 1, 2},
};
static const struct opinfo *op_find(uint32_t op) {
    for (size_t i = 0; i < sizeof ops / sizeof *ops; i++)
        if (ops[i].op == op) return &ops[i];
    return NULL;
}

// One decoded instruction.
struct param {
    uint32_t type, num;
    uint32_t mask, shift;  // destination: write mask (xyzw bits), shift (0, 1: x2, 2: x4, 15: d2)
    bool sat;
    uint32_t swz, mod;     // source: swizzle (2 bits per component), modifier
    bool rel;              // source: c[a0.x + num]
};
struct ins {
    const struct opinfo *info;
    uint32_t op;
    bool coissue;
    struct param dst, src[3];
    float def[4];
};

static void decode_dst(uint32_t t, struct param *p) {
    memset(p, 0, sizeof *p);
    p->type = t >> 28 & 7, p->num = t & 0x1fff;
    p->mask = t >> 16 & 15, p->sat = (t >> 20 & 15) & 1, p->shift = t >> 24 & 15;
}
static void decode_src(uint32_t t, struct param *p) {
    memset(p, 0, sizeof *p);
    p->type = t >> 28 & 7, p->num = t & 0x1fff;
    p->swz = t >> 16 & 0xff, p->mod = t >> 24 & 15, p->rel = (t & 0x2000) != 0;
}
// Decodes the instruction at code; returns the number of tokens, 0 at the end, -1 for an unknown opcode.
static int decode(const uint32_t *code, struct ins *in) {
    uint32_t t = code[0];
    memset(in, 0, sizeof *in);
    in->op = t & 0xffff;
    if (in->op == OP_END) return 0;
    if (in->op == OP_COMMENT) return 1 + (int)(t >> 16 & 0x7fff);
    in->coissue = (t & 0x40000000) != 0;
    in->info = op_find(in->op);
    if (!in->info) return -1;
    int n = 1;
    if (in->info->ndst) decode_dst(code[n++], &in->dst);
    for (int i = 0; i < in->info->nsrc; i++) decode_src(code[n++], &in->src[i]);
    if (in->op == OP_DEF) {
        memcpy(in->def, code + n, 16);
        n += 4;
    }
    return n;
}

uint32_t d3d8_shader_length(const uint32_t *code, uint32_t max) {
    uint32_t n = 1;
    struct ins in;
    while (n < max) {
        int k = decode(code + n, &in);
        if (k == 0) return n + 1;
        if (k < 0) return 0;
        n += (uint32_t)k;
    }
    return 0;
}

// --- text buffer ------------------------------------------------------------------------------------------
struct buf {
    char *s;
    size_t len, cap;
};
static void put(struct buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void put(struct buf *b, const char *fmt, ...) {
    for (;;) {
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(b->s + b->len, b->cap - b->len, fmt, ap);
        va_end(ap);
        if ((size_t)n < b->cap - b->len) {
            b->len += (size_t)n;
            return;
        }
        b->cap = b->cap * 2 + (size_t)n + 256;
        b->s = realloc(b->s, b->cap);
    }
}

// --- listing ----------------------------------------------------------------------------------------------
static void reg_name(char *out, size_t len, bool pixel, const struct param *p) {
    static const char *rast[] = {"oPos", "oFog", "oPts"};
    switch (p->type) {
    case RT_TEMP: snprintf(out, len, "r%u", p->num); break;
    case RT_INPUT: snprintf(out, len, "v%u", p->num); break;
    case RT_CONST: snprintf(out, len, p->rel ? "c[a0.x + %u]" : "c%u", p->num); break;
    case RT_ADDR_TEX: snprintf(out, len, pixel ? "t%u" : "a%u", p->num); break;
    case RT_RASTOUT: snprintf(out, len, "%s", p->num < 3 ? rast[p->num] : "oRast?"); break;
    case RT_ATTROUT: snprintf(out, len, "oD%u", p->num); break;
    case RT_TEXCRDOUT: snprintf(out, len, "oT%u", p->num); break;
    default: snprintf(out, len, "reg%u_%u", p->type, p->num);
    }
}

char *d3d8_shader_disasm(const uint32_t *code) {
    struct buf b = {0};
    bool pixel = (code[0] >> 16) == 0xffff;
    put(&b, "%s.%u.%u\n", pixel ? "ps" : "vs", code[0] >> 8 & 255, code[0] & 255);
    const uint32_t *p = code + 1;
    struct ins in;
    for (;;) {
        int k = decode(p, &in);
        if (k == 0) break;
        if (k < 0) {
            put(&b, "; unknown opcode %#x\n", in.op);
            break;
        }
        p += k;
        if (in.op == OP_COMMENT) continue;
        char name[32];
        put(&b, "%s%s", in.coissue ? "+ " : "", in.info->name);
        if (in.info->ndst) {
            static const char *shift[16] = {"", "_x2", "_x4", "_x8", "", "", "", "", "", "", "", "", "", "_d8", "_d4", "_d2"};
            put(&b, "%s%s", shift[in.dst.shift], in.dst.sat ? "_sat" : "");
            reg_name(name, sizeof name, pixel, &in.dst);
            put(&b, " %s", name);
            if (in.dst.mask != 15) {
                put(&b, ".");
                for (int i = 0; i < 4; i++)
                    if (in.dst.mask >> i & 1) put(&b, "%c", "xyzw"[i]);
            }
        }
        for (int i = 0; i < in.info->nsrc; i++) {
            static const char *pre[16] = {"", "-", "", "-", "", "-", "1-", "", "-", "", "", "", "", "", "", ""};
            static const char *post[16] = {"", "", "_bias", "_bias", "_bx2", "_bx2", "", "_x2", "_x2", "_dz", "_dw", "", "", "", "", ""};
            reg_name(name, sizeof name, pixel, &in.src[i]);
            put(&b, ", %s%s%s", pre[in.src[i].mod], name, post[in.src[i].mod]);
            uint32_t s = in.src[i].swz;
            if (s != 0xe4) {
                put(&b, ".");
                if (s == 0 || s == 0x55 || s == 0xaa || s == 0xff) put(&b, "%c", "xyzw"[s & 3]);
                else
                    for (int k2 = 0; k2 < 4; k2++) put(&b, "%c", "xyzw"[s >> (2 * k2) & 3]);
            }
        }
        if (in.op == OP_DEF) put(&b, ", %g, %g, %g, %g", in.def[0], in.def[1], in.def[2], in.def[3]);
        put(&b, "\n");
    }
    return b.s;
}

// --- vertex declarations ----------------------------------------------------------------------------------
static const uint8_t vdt_size[8] = {4, 8, 12, 16, 4, 4, 4, 8};

uint32_t d3d8_vdecl_length(const uint32_t *decl, uint32_t max) {
    for (uint32_t n = 0; n < max; n++) {
        if (decl[n] == 0xffffffff) return n + 1;
        if (decl[n] >> 29 == 5) n += 4 * (decl[n] >> 25 & 15); // constants follow
    }
    return 0;
}

bool d3d8_vdecl_parse(const uint32_t *decl, struct d3d8_vdecl *out) {
    memset(out, 0, sizeof *out);
    uint32_t stream = 0, off = 0;
    for (const uint32_t *p = decl; *p != 0xffffffff; p++) {
        uint32_t t = *p;
        switch (t >> 29) {
        case 0: break;
        case 1: // stream
            if (t & 0x10000000) return false; // tessellator
            stream = t & 15, off = 0;
            break;
        case 2: // stream data
            if (t & 0x10000000) {
                off += 4 * (t >> 16 & 15); // skip
            } else {
                uint32_t type = t >> 16 & 15, reg = t & 31;
                if (type > 7 || out->n == 17) return false;
                out->e[out->n++] = (struct d3d8_velem){(uint8_t)stream, (uint8_t)reg, (uint8_t)type, (uint16_t)off};
                off += vdt_size[type];
            }
            out->stream_size[stream] = (uint16_t)off;
            break;
        case 5: { // constants: count, register, 4 floats each
            uint32_t count = t >> 25 & 15, reg = t & 127;
            for (uint32_t i = 0; i < count; i++) {
                if (out->nconst < 32) {
                    out->consts[out->nconst].reg = reg + i;
                    memcpy(out->consts[out->nconst++].v, p + 1 + 4 * i, 16);
                }
            }
            p += 4 * count;
            break;
        }
        default: return false;
        }
    }
    return true;
}

void d3d8_vdecl_from_fvf(uint32_t fvf, struct d3d8_vdecl *out) {
    memset(out, 0, sizeof *out);
    uint32_t pos = fvf & 0xe, off;
    out->pretransformed = pos == 4;
#define ELEM(reg_, type_, size_) (out->e[out->n++] = (struct d3d8_velem){0, reg_, type_, (uint16_t)off}, off += (size_))
    off = 0;
    ELEM(VREG_POSITION, pos == 4 ? VDT_FLOAT4 : VDT_FLOAT3, pos == 4 ? 16 : 12);
    if (pos >= 6) {
        uint32_t n = (pos - 4) / 2; // blend weights (the last one may be indices: not told apart here)
        ELEM(VREG_BLENDWEIGHT, (uint8_t)(n - 1 > 3 ? 3 : n - 1), 4 * n);
    }
    if (fvf & 0x10) ELEM(VREG_NORMAL, VDT_FLOAT3, 12);
    if (fvf & 0x20) ELEM(VREG_PSIZE, VDT_FLOAT1, 4);
    if (fvf & 0x40) ELEM(VREG_DIFFUSE, VDT_D3DCOLOR, 4);
    if (fvf & 0x80) ELEM(VREG_SPECULAR, VDT_D3DCOLOR, 4);
    uint32_t ntex = fvf >> 8 & 15;
    for (uint32_t i = 0; i < ntex && i < 8; i++) {
        static const uint8_t types[4] = {VDT_FLOAT2, VDT_FLOAT3, VDT_FLOAT4, VDT_FLOAT1};
        uint8_t type = types[fvf >> (16 + 2 * i) & 3];
        ELEM((uint8_t)(VREG_TEXCOORD0 + i), type, vdt_size[type]);
    }
#undef ELEM
    out->stream_size[0] = (uint16_t)off;
}

char *d3d8_vdecl_describe(const struct d3d8_vdecl *d) {
    static const char *types[8] = {"float1", "float2", "float3", "float4", "color", "ubyte4", "short2", "short4"};
    struct buf b = {0};
    put(&b, "%s", d->pretransformed ? "pretransformed " : "");
    for (int i = 0; i < d->n; i++)
        put(&b, "%sv%u=%u:%u:%s", i ? " " : "", d->e[i].reg, d->e[i].stream, d->e[i].offset, types[d->e[i].type]);
    if (d->nconst) put(&b, " +%d constants", d->nconst);
    return b.s;
}

// --- translation ------------------------------------------------------------------------------------------
struct tr {
    struct buf b;
    bool pixel;
    char *err;
    size_t errlen;
    bool failed;
    uint32_t inputs, stages;
};
static void fail(struct tr *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void fail(struct tr *t, const char *fmt, ...) {
    if (t->failed) return;
    t->failed = true;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t->err, t->errlen, fmt, ap);
    va_end(ap);
}

// Register as an MSL float4 expression (no swizzle, no modifier). add: register number offset (matrix rows).
static void reg_expr(struct tr *t, char *out, size_t len, const struct param *p, uint32_t add) {
    uint32_t n = p->num + add;
    switch (p->type) {
    case RT_TEMP: snprintf(out, len, "r%u", n); break;
    case RT_INPUT:
        if (t->pixel) snprintf(out, len, "v%u", n);
        else snprintf(out, len, "in.v%u", n), t->inputs |= 1u << (n & 31);
        break;
    case RT_CONST:
        if (t->pixel) snprintf(out, len, "c%u", n);
        else if (p->rel) snprintf(out, len, "u.c[clamp(a0 + %u, 0, 95)]", n);
        else snprintf(out, len, "u.c[%u]", n);
        break;
    case RT_ADDR_TEX:
        if (t->pixel) snprintf(out, len, "t%u", n);
        else snprintf(out, len, "float4(a0)");
        break;
    case RT_RASTOUT: snprintf(out, len, "%s", n == 0 ? "oPos" : n == 1 ? "oFog" : "oPts"); break;
    case RT_ATTROUT: snprintf(out, len, "oD%u", n); break;
    case RT_TEXCRDOUT: snprintf(out, len, "oT%u", n); break;
    default:
        fail(t, "register type %u", p->type);
        snprintf(out, len, "float4(0.0)");
    }
    if (p->type == RT_TEMP && n > (t->pixel ? 1u : 11u)) fail(t, "register r%u", n);
    if (p->type == RT_CONST && n > (t->pixel ? 7u : 95u)) fail(t, "constant c%u", n);
    if (t->pixel && p->type == RT_ADDR_TEX && n > 3) fail(t, "register t%u", n);
    if (!t->pixel && p->type == RT_INPUT && n > 15) fail(t, "input v%u", n);
    if (p->type == RT_TEXCRDOUT && n > 7) fail(t, "output oT%u", n);
    if (p->type == RT_ATTROUT && n > 1) fail(t, "output oD%u", n);
}

// Source operand as a float4 expression: modifier, then swizzle.
static const char *src_row(struct tr *t, const struct param *p, uint32_t add, char *out, size_t len) {
    char reg[64], mod[96];
    reg_expr(t, reg, sizeof reg, p, add);
    switch (p->mod) {
    case 0: snprintf(mod, sizeof mod, "%s", reg); break;
    case 1: snprintf(mod, sizeof mod, "(-%s)", reg); break;
    case 2: snprintf(mod, sizeof mod, "(%s - 0.5)", reg); break;
    case 3: snprintf(mod, sizeof mod, "(0.5 - %s)", reg); break;
    case 4: snprintf(mod, sizeof mod, "(%s * 2.0 - 1.0)", reg); break;
    case 5: snprintf(mod, sizeof mod, "(1.0 - %s * 2.0)", reg); break;
    case 6: snprintf(mod, sizeof mod, "(1.0 - %s)", reg); break;
    case 7: snprintf(mod, sizeof mod, "(%s * 2.0)", reg); break;
    case 8: snprintf(mod, sizeof mod, "(%s * -2.0)", reg); break;
    default:
        fail(t, "source modifier %u", p->mod);
        snprintf(mod, sizeof mod, "%s", reg);
    }
    if (p->swz == 0xe4) snprintf(out, len, "%s", mod);
    else
        snprintf(out, len, "%s.%c%c%c%c", mod, "xyzw"[p->swz & 3], "xyzw"[p->swz >> 2 & 3], "xyzw"[p->swz >> 4 & 3],
                 "xyzw"[p->swz >> 6 & 3]);
    return out;
}
#define SRC(i) src_row(t, &in->src[i], 0, s[i], sizeof s[i])

static void mask_str(uint32_t mask, char *out) {
    int n = 0;
    for (int i = 0; i < 4; i++)
        if (mask >> i & 1) out[n++] = "xyzw"[i];
    out[n] = 0;
}

// The value of an arithmetic instruction as a float4 expression; false: not an arithmetic instruction.
static bool arith_expr(struct tr *t, const struct ins *in, char *e, size_t len) {
    char s[3][192];
    switch (in->op) {
    case OP_MOV: snprintf(e, len, "%s", SRC(0)); break;
    case OP_ADD: snprintf(e, len, "%s + %s", SRC(0), SRC(1)); break;
    case OP_SUB: snprintf(e, len, "%s - %s", SRC(0), SRC(1)); break;
    case OP_MUL: snprintf(e, len, "%s * %s", SRC(0), SRC(1)); break;
    case OP_MAD: snprintf(e, len, "%s * %s + %s", SRC(0), SRC(1), SRC(2)); break;
    case OP_LRP: snprintf(e, len, "mix(%s, %s, %s)", SRC(2), SRC(1), SRC(0)); break;
    case OP_DP3: snprintf(e, len, "float4(dot((%s).xyz, (%s).xyz))", SRC(0), SRC(1)); break;
    case OP_DP4: snprintf(e, len, "float4(dot(%s, %s))", SRC(0), SRC(1)); break;
    case OP_MIN: snprintf(e, len, "min(%s, %s)", SRC(0), SRC(1)); break;
    case OP_MAX: snprintf(e, len, "max(%s, %s)", SRC(0), SRC(1)); break;
    case OP_SLT: snprintf(e, len, "select(float4(0.0), float4(1.0), %s < %s)", SRC(0), SRC(1)); break;
    case OP_SGE: snprintf(e, len, "select(float4(0.0), float4(1.0), %s >= %s)", SRC(0), SRC(1)); break;
    // Scalar instructions read the component the swizzle puts last (w without a swizzle).
    case OP_RCP: snprintf(e, len, "float4(1.0 / (%s).w)", SRC(0)); break;
    case OP_RSQ: snprintf(e, len, "float4(rsqrt(abs((%s).w)))", SRC(0)); break;
    case OP_EXP: snprintf(e, len, "float4(exp2((%s).w))", SRC(0)); break;
    case OP_LOG: case OP_LOGP: snprintf(e, len, "float4(log2(abs((%s).w)))", SRC(0)); break;
    case OP_EXPP: snprintf(e, len, "d3d_expp((%s).w)", SRC(0)); break;
    case OP_LIT: snprintf(e, len, "d3d_lit(%s)", SRC(0)); break;
    case OP_DST: snprintf(e, len, "float4(1.0, (%s).y * (%s).y, (%s).z, (%s).w)", SRC(0), SRC(1), s[0], s[1]); break;
    case OP_FRC: snprintf(e, len, "fract(%s)", SRC(0)); break;
    case OP_CND: snprintf(e, len, "select(%s, %s, %s > 0.5)", SRC(2), SRC(1), SRC(0)); break;
    case OP_CMP: snprintf(e, len, "select(%s, %s, %s >= 0.0)", SRC(2), SRC(1), SRC(0)); break;
    case OP_M4X4: case OP_M4X3: case OP_M3X4: case OP_M3X3: case OP_M3X2: {
        int rows = in->op == OP_M4X4 || in->op == OP_M3X4 ? 4 : in->op == OP_M3X2 ? 2 : 3;
        bool four = in->op == OP_M4X4 || in->op == OP_M4X3;
        char row[192];
        int n = snprintf(e, len, "float4(");
        for (int i = 0; i < 4; i++) {
            if (i >= rows) n += snprintf(e + n, len - (size_t)n, "%s0.0", i ? ", " : "");
            else {
                src_row(t, &in->src[1], (uint32_t)i, row, sizeof row);
                n += snprintf(e + n, len - (size_t)n, four ? "%sdot(%s, %s)" : "%sdot((%s).xyz, (%s).xyz)", i ? ", " : "",
                              SRC(0), row);
            }
        }
        snprintf(e + n, len - (size_t)n, ")");
        break;
    }
    default: return false;
    }
    return true;
}

// "dst.mask = value.mask" with the destination's shift and clamp applied to value (a float4 variable).
static void assign(struct tr *t, const struct ins *in, const char *var) {
    char reg[64], m[5];
    const struct param *d = &in->dst;
    if (!t->pixel && d->type == RT_ADDR_TEX) { // mov a0.x: the index register
        put(&t->b, "    a0 = int(floor(%s.x));\n", var);
        return;
    }
    if (d->type == RT_INPUT || d->type == RT_CONST) fail(t, "write to a read-only register");
    reg_expr(t, reg, sizeof reg, d, 0);
    mask_str(d->mask ? d->mask : 15, m);
    static const char *shift[16] = {"", " * 2.0", " * 4.0", " * 8.0", "", "", "", "", "", "", "", "", "", " * 0.125", " * 0.25", " * 0.5"};
    if (t->pixel) {
        // Pixel shader 1.x registers hold -1..1 (MaxPixelShaderValue 1).
        put(&t->b, "    %s.%s = %s(%s%s%s).%s;\n", reg, m, d->sat ? "saturate" : "clamp", var, shift[d->shift],
            d->sat ? "" : ", -1.0, 1.0", m);
    } else
        put(&t->b, "    %s.%s = %s(%s).%s;\n", reg, m, d->sat ? "saturate" : "", var, m);
}

char *d3d8_vs_to_msl(const uint32_t *code, uint32_t *inputs, char *err, size_t errlen) {
    struct tr tr = {.pixel = false, .err = err, .errlen = errlen}, *t = &tr;
    if (code[0] >> 16 != 0xfffe || (code[0] >> 8 & 255) != 1) {
        snprintf(err, errlen, "not a vertex shader 1.x (version %#x)", code[0]);
        return NULL;
    }
    const uint32_t *p = code + 1;
    struct ins in;
    int n = 0;
    for (;;) {
        int k = decode(p, &in);
        if (k == 0) break;
        if (k < 0) {
            fail(t, "opcode %#x", in.op);
            break;
        }
        p += k;
        if (in.op == OP_COMMENT || in.op == OP_NOP) continue;
        char e[1024];
        if (!arith_expr(t, &in, e, sizeof e) || in.op == OP_CND || in.op == OP_CMP || in.op == OP_LRP) {
            fail(t, "instruction %s in a vertex shader", in.info->name);
            break;
        }
        char var[16];
        snprintf(var, sizeof var, "x%d", n++);
        put(&t->b, "    float4 %s = %s;\n", var, e);
        assign(t, &in, var);
    }
    if (t->failed) {
        free(t->b.s);
        return NULL;
    }
    *inputs = t->inputs;
    if (!t->b.s) put(&t->b, "\n");
    return t->b.s;
}

char *d3d8_ps_to_msl(const uint32_t *code, uint32_t *stages, char *err, size_t errlen) {
    struct tr tr = {.pixel = true, .err = err, .errlen = errlen}, *t = &tr;
    if (code[0] >> 16 != 0xffff || (code[0] >> 8 & 255) != 1 || (code[0] & 255) > 3) {
        snprintf(err, errlen, "not a pixel shader 1.0-1.3 (version %#x)", code[0]);
        return NULL;
    }
    const uint32_t *p = code + 1;
    struct ins in_, *in = &in_;
    int n = 0;
    char pending[16] = ""; // value of the previous instruction if its assignment waits for a co-issued one
    struct ins pending_in;
    for (;;) {
        int k = decode(p, in);
        if (k < 0) fail(t, "opcode %#x", in->op);
        if (k <= 0) break;
        p += k;
        if (in->op == OP_COMMENT || in->op == OP_NOP) continue;
        uint32_t d = in->dst.num;
        char s[3][192], e[1024], var[16];
        snprintf(var, sizeof var, "x%d", n++);
        if (in->op == OP_DEF) {
            if (in->dst.type != RT_CONST || d > 7) fail(t, "def of register type %u", in->dst.type);
            put(&t->b, "    c%u = float4(%.9g, %.9g, %.9g, %.9g);\n", d, in->def[0], in->def[1], in->def[2], in->def[3]);
            continue;
        }
        if (arith_expr(t, in, e, sizeof e)) {
            // Co-issued instructions (color and alpha in one step) both read the registers as
            // they were before: all values are computed before any is assigned.
            put(&t->b, "    float4 %s = %s;\n", var, e);
            struct ins next;
            bool next_co = decode(p, &next) > 0 && next.coissue && next.op != OP_COMMENT;
            if (pending[0]) {
                assign(t, &pending_in, pending);
                pending[0] = 0;
            }
            if (next_co) {
                snprintf(pending, sizeof pending, "%s", var);
                pending_in = *in;
            } else
                assign(t, in, var);
            continue;
        }
        // Texture instructions: the destination t<N> also names the texture and the coordinate set.
        if (in->dst.type != RT_ADDR_TEX || d > 3) {
            fail(t, "%s with a destination that is no t register", in->info->name);
            break;
        }
        switch (in->op) {
        case OP_TEX:
            put(&t->b, "    t%u = TEX%u(d3d_proj(in.t%u, u.proj[%u]));\n", d, d, d, d);
            t->stages |= 1u << d;
            break;
        case OP_TEXCOORD: put(&t->b, "    t%u = float4(saturate(in.t%u.xyz), 1.0);\n", d, d); break;
        case OP_TEXKILL: put(&t->b, "    if (any(in.t%u.xyz < 0.0)) discard_fragment();\n", d); break;
        case OP_TEXBEM: case OP_TEXBEML:
            put(&t->b, "    float4 %s = %s;\n", var, SRC(0));
            put(&t->b, "    t%u = TEX%u(float4(in.t%u.xy + float2(dot(u.bem[%u].xz, %s.xy), dot(u.bem[%u].yw, %s.xy)), 0.0, 1.0));\n",
                d, d, d, d, var, d, var);
            if (in->op == OP_TEXBEML) put(&t->b, "    t%u.xyz *= saturate(%s.z * u.lum[%u].x + u.lum[%u].y);\n", d, var, d, d);
            t->stages |= 1u << d;
            break;
        case OP_TEXREG2AR: put(&t->b, "    t%u = TEX%u(float4((%s).wx, 0.0, 1.0));\n", d, d, SRC(0)), t->stages |= 1u << d; break;
        case OP_TEXREG2GB: put(&t->b, "    t%u = TEX%u(float4((%s).yz, 0.0, 1.0));\n", d, d, SRC(0)), t->stages |= 1u << d; break;
        case OP_TEXREG2RGB: put(&t->b, "    t%u = TEX%u(float4((%s).xyz, 1.0));\n", d, d, SRC(0)), t->stages |= 1u << d; break;
        case OP_TEXDP3: put(&t->b, "    t%u = float4(dot(in.t%u.xyz, (%s).xyz));\n", d, d, SRC(0)); break;
        case OP_TEXDP3TEX:
            put(&t->b, "    t%u = TEX%u(float4(dot(in.t%u.xyz, (%s).xyz), 0.0, 0.0, 1.0));\n", d, d, d, SRC(0));
            t->stages |= 1u << d;
            break;
        case OP_TEXM3X2PAD: case OP_TEXM3X3PAD:
            // Rows of a matrix product; the instruction that ends the matrix uses them.
            put(&t->b, "    float %s = dot(in.t%u.xyz, (%s).xyz);\n", var, d, SRC(0));
            break;
        case OP_TEXM3X2TEX:
            if (n < 2) fail(t, "texm3x2tex without texm3x2pad");
            put(&t->b, "    t%u = TEX%u(float4(x%d, dot(in.t%u.xyz, (%s).xyz), 0.0, 1.0));\n", d, d, n - 2, d, SRC(0));
            t->stages |= 1u << d;
            break;
        case OP_TEXM3X3TEX: case OP_TEXM3X3: case OP_TEXM3X3SPEC: case OP_TEXM3X3VSPEC:
            if (n < 3 || d < 2) {
                fail(t, "%s without two texm3x3pad", in->info->name);
                break;
            }
            put(&t->b, "    float3 %s = float3(x%d, x%d, dot(in.t%u.xyz, (%s).xyz));\n", var, n - 3, n - 2, d, SRC(0));
            if (in->op == OP_TEXM3X3) put(&t->b, "    t%u = float4(%s, 1.0);\n", d, var);
            else if (in->op == OP_TEXM3X3TEX) put(&t->b, "    t%u = TEX%u(float4(%s, 1.0));\n", d, d, var);
            else {
                // Reflection of the eye vector (a constant, or the w of the three coordinate sets) at the normal.
                if (in->op == OP_TEXM3X3SPEC) put(&t->b, "    float3 %se = (%s).xyz;\n", var, SRC(1));
                else put(&t->b, "    float3 %se = float3(in.t%u.w, in.t%u.w, in.t%u.w);\n", var, d - 2, d - 1, d);
                put(&t->b, "    t%u = TEX%u(float4(2.0 * dot(%s, %se) / dot(%s, %s) * %s - %se, 1.0));\n", d, d, var, var, var,
                    var, var, var);
            }
            if (in->op != OP_TEXM3X3) t->stages |= 1u << d;
            break;
        default: fail(t, "instruction %s", in->info->name);
        }
        if (t->failed) break;
    }
    if (pending[0]) assign(t, &pending_in, pending);
    if (t->failed) {
        free(t->b.s);
        return NULL;
    }
    *stages = t->stages;
    if (!t->b.s) put(&t->b, "\n");
    return t->b.s;
}
