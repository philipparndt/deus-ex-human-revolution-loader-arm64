// ARB vertex/fragment program text to Metal Shading Language (see arb2msl.h).
#include "arb2msl.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// --- output buffer ---------------------------------------------------------------------------
struct sb { char *p; size_t n, cap; };

static void sb_vadd(struct sb *b, const char *fmt, va_list ap) {
    va_list ap2;
    va_copy(ap2, ap);
    int k = vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    if (b->n + k + 1 > b->cap) {
        b->cap = (b->n + k + 1) * 2;
        b->p = realloc(b->p, b->cap);
    }
    vsnprintf(b->p + b->n, k + 1, fmt, ap);
    b->n += k;
}
static void sb_add(struct sb *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    sb_vadd(b, fmt, ap);
    va_end(ap);
}

// --- program model ---------------------------------------------------------------------------
enum ent_kind { ENT_LOCAL, ENT_ENV, ENT_CONST };
struct ent { enum ent_kind kind; int idx; float v[4]; };

enum sym_kind { SYM_TEMP, SYM_ADDR, SYM_ALIAS, SYM_PARAM };
struct sym {
    char name[48];
    enum sym_kind kind;
    char bind[48];       // SYM_ALIAS: the binding it names
    struct ent *ents;    // SYM_PARAM
    int nents;
    bool array, relative;
};

struct ctx {
    struct arb_info *info;
    struct sym *syms;
    int nsyms, capsyms;
    struct sb decl, body;
    int indent;
    char *err;
    int errlen;
    bool failed;
    bool has_cc, out_color[2], out_tex_written;
};

static void fail(struct ctx *c, const char *fmt, ...) {
    if (c->failed) return;
    c->failed = true;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->err, c->errlen, fmt, ap);
    va_end(ap);
}

static struct sym *sym_find(struct ctx *c, const char *name, int len) {
    for (int i = 0; i < c->nsyms; i++)
        if ((int)strlen(c->syms[i].name) == len && !memcmp(c->syms[i].name, name, len)) return &c->syms[i];
    return NULL;
}

static struct sym *sym_new(struct ctx *c, const char *name, int len, enum sym_kind kind) {
    if (len >= 48) { fail(c, "name too long"); len = 47; }
    if (c->nsyms == c->capsyms) {
        c->capsyms = c->capsyms ? c->capsyms * 2 : 32;
        c->syms = realloc(c->syms, c->capsyms * sizeof *c->syms);
    }
    struct sym *s = &c->syms[c->nsyms++];
    memset(s, 0, sizeof *s);
    memcpy(s->name, name, len);
    s->kind = kind;
    return s;
}

static void line(struct ctx *c, const char *fmt, ...) {
    for (int i = 0; i < c->indent; i++) sb_add(&c->body, "    ");
    va_list ap;
    va_start(ap, fmt);
    sb_vadd(&c->body, fmt, ap);
    va_end(ap);
    sb_add(&c->body, "\n");
}

// --- lexing helpers --------------------------------------------------------------------------
static const char *skip_ws(const char *p, const char *e) {
    while (p < e && isspace((unsigned char)*p)) p++;
    return p;
}

static bool is_name_char(char ch) { return isalnum((unsigned char)ch) || ch == '_' || ch == '.'; }

// Splits the operand list of an instruction at top-level commas.
static int split_args(const char *p, const char *e, const char **as, const char **ae, int max) {
    int n = 0, depth = 0;
    const char *s = p;
    for (const char *q = p; q <= e; q++) {
        if (q < e && (*q == '[' || *q == '(' || *q == '{')) depth++;
        else if (q < e && (*q == ']' || *q == ')' || *q == '}')) depth--;
        if (q == e || (*q == ',' && depth == 0)) {
            if (n == max) return -1;
            const char *a = skip_ws(s, q), *b = q;
            while (b > a && isspace((unsigned char)b[-1])) b--;
            as[n] = a, ae[n] = b, n++;
            s = q + 1;
        }
    }
    return n;
}

static float parse_float(const char **pp, const char *e) {
    char tmp[64];
    int n = 0;
    const char *p = skip_ws(*pp, e);
    while (p < e && n < 63 && (isdigit((unsigned char)*p) || strchr("+-.eE", *p))) tmp[n++] = *p++;
    tmp[n] = 0;
    *pp = p;
    return strtof(tmp, NULL);
}

static bool starts(const char *p, const char *e, const char *lit) {
    size_t n = strlen(lit);
    return (size_t)(e - p) >= n && !memcmp(p, lit, n);
}

// Parses "[n]" or "[a..b]" at p; returns false if absent.
static bool parse_index(const char **pp, const char *e, int *a, int *b) {
    const char *p = skip_ws(*pp, e);
    if (p >= e || *p != '[') return false;
    p++;
    *a = (int)strtol(p, (char **)&p, 10);
    *b = *a;
    p = skip_ws(p, e);
    if (starts(p, e, "..")) *b = (int)strtol(p + 2, (char **)&p, 10);
    p = skip_ws(p, e);
    if (p < e && *p == ']') p++;
    *pp = p;
    return true;
}

// --- bindings ---------------------------------------------------------------------------------
static int note_local(struct ctx *c, int idx) {
    if (idx + 1 > c->info->locals) c->info->locals = idx + 1;
    return idx;
}

static int note_env(struct ctx *c, int idx) {
    if (idx + 1 > c->info->envs) c->info->envs = idx + 1;
    return idx;
}

// MSL lvalue/rvalue for a binding like "fragment.texcoord[2]" (whole text, no swizzle).
static bool binding_expr(struct ctx *c, const char *p, const char *e, char *out, int outlen) {
    int a, b;
    const char *q;
    if (starts(p, e, "fragment.texcoord")) {
        q = p + 17;
        if (!parse_index(&q, e, &a, &b)) a = 0;
        c->info->varyings_in |= 1u << a;
        snprintf(out, outlen, "in.t%d", a);
    } else if (starts(p, e, "fragment.color")) {
        int k = starts(p, e, "fragment.color.secondary");
        c->info->varyings_in |= 1u << (8 + k);
        snprintf(out, outlen, "in.c%d", k);
    } else if (starts(p, e, "fragment.position")) {
        snprintf(out, outlen, "in.pos");
    } else if (starts(p, e, "fragment.facing")) {
        snprintf(out, outlen, "float4(front ? 1.0 : -1.0, 0.0, 0.0, 1.0)");
    } else if (starts(p, e, "vertex.attrib")) {
        q = p + 13;
        if (!parse_index(&q, e, &a, &b)) return false;
        c->info->attribs |= 1u << a;
        snprintf(out, outlen, "vin.a%d", a);
    } else if (starts(p, e, "result.texcoord")) {
        q = p + 15;
        if (!parse_index(&q, e, &a, &b)) a = 0;
        snprintf(out, outlen, "out.t%d", a);
    } else if (starts(p, e, "result.color")) {
        int k = starts(p, e, "result.color.secondary");
        snprintf(out, outlen, c->info->vertex ? "out.c%d" : "o_color", k);
    } else if (starts(p, e, "result.position")) {
        snprintf(out, outlen, "out.pos");
    } else if (starts(p, e, "result.depth")) {
        fail(c, "result.depth is not supported");
        return false;
    } else if (starts(p, e, "program.local")) {
        q = p + 13;
        if (!parse_index(&q, e, &a, &b)) return false;
        snprintf(out, outlen, "local[%d]", note_local(c, a));
    } else if (starts(p, e, "program.env")) {
        q = p + 11;
        if (!parse_index(&q, e, &a, &b)) return false;
        snprintf(out, outlen, "env[%d]", note_env(c, a));
    } else {
        return false;
    }
    return true;
}

// MSL literal for a float (inf and nan have no literal syntax)
static const char *lit(float v, char buf[32]) {
    if (isnan(v)) return "NAN";
    if (isinf(v)) return v > 0 ? "INFINITY" : "(-INFINITY)";
    snprintf(buf, 32, "%.9g", v);
    return buf;
}

static void ent_expr(struct ctx *c, const struct ent *en, char *out, int outlen) {
    if (en->kind == ENT_LOCAL) snprintf(out, outlen, "local[%d]", note_local(c, en->idx));
    else if (en->kind == ENT_ENV) snprintf(out, outlen, "env[%d]", note_env(c, en->idx));
    else {
        char a[32], b[32], c2[32], d[32];
        snprintf(out, outlen, "float4(%s, %s, %s, %s)", lit(en->v[0], a), lit(en->v[1], b), lit(en->v[2], c2), lit(en->v[3], d));
    }
}

// --- declarations -----------------------------------------------------------------------------
static void parse_const_vec(struct ctx *c, const char **pp, const char *e, float v[4]) {
    const char *p = skip_ws(*pp, e);
    v[0] = v[1] = v[2] = 0, v[3] = 1;
    if (p < e && *p == '{') {
        p++;
        int n = 0;
        for (;;) {
            p = skip_ws(p, e);
            if (p >= e || *p == '}') break;
            if (n < 4) v[n] = parse_float(&p, e);
            else parse_float(&p, e);
            n++;
            p = skip_ws(p, e);
            if (p < e && *p == ',') p++;
        }
        if (n == 1) v[1] = v[2] = v[3] = v[0];
        if (p < e) p++;
    } else {
        v[0] = v[1] = v[2] = v[3] = parse_float(&p, e);
    }
    *pp = p;
}

static void add_ent(struct sym *s, struct ent en) {
    s->ents = realloc(s->ents, (s->nents + 1) * sizeof en);
    s->ents[s->nents++] = en;
}

// One initializer item: program.local[..], program.env[..] or a constant vector.
static void parse_param_item(struct ctx *c, struct sym *s, const char *p, const char *e) {
    int a, b;
    p = skip_ws(p, e);
    if (starts(p, e, "program.local") || starts(p, e, "program.env")) {
        bool local = starts(p, e, "program.local");
        const char *q = p + (local ? 13 : 11);
        if (!parse_index(&q, e, &a, &b)) { fail(c, "bad parameter binding"); return; }
        for (int i = a; i <= b; i++) add_ent(s, (struct ent){local ? ENT_LOCAL : ENT_ENV, i, {0}});
    } else if (p < e && (*p == '{' || *p == '-' || *p == '.' || isdigit((unsigned char)*p))) {
        struct ent en = {ENT_CONST, 0, {0}};
        parse_const_vec(c, &p, e, en.v);
        add_ent(s, en);
    } else {
        fail(c, "unsupported parameter binding '%.*s'", (int)(e - p), p);
    }
}

static void decl_param(struct ctx *c, const char *p, const char *e) {
    const char *n = p;
    while (p < e && (isalnum((unsigned char)*p) || *p == '_')) p++;
    struct sym *s = sym_new(c, n, (int)(p - n), SYM_PARAM);
    p = skip_ws(p, e);
    if (p < e && *p == '[') {
        s->array = true;
        while (p < e && *p != ']') p++;
        p++;
    }
    p = skip_ws(p, e);
    if (p < e && *p == '=') p++;
    p = skip_ws(p, e);
    if (s->array) {
        if (p >= e || *p != '{') { fail(c, "bad parameter array"); return; }
        const char *as[512], *ae[512];
        const char *end = e;
        while (end > p && end[-1] != '}') end--;
        int k = split_args(p + 1, end - 1, as, ae, 512);
        if (k < 0) { fail(c, "parameter array too long"); return; }
        for (int i = 0; i < k; i++)
            if (ae[i] > as[i]) parse_param_item(c, s, as[i], ae[i]);
    } else {
        parse_param_item(c, s, p, e);
    }
}

// --- operands ---------------------------------------------------------------------------------
// Reads an optional ".xyzw"-style suffix into a 4-letter swizzle; false if not a swizzle.
static bool parse_swizzle(const char *p, const char *e, char sw[5]) {
    int n = (int)(e - p);
    if (n < 1 || n > 4) return false;
    for (int i = 0; i < n; i++) {
        char ch = p[i];
        switch (ch) {
        case 'r': ch = 'x'; break;
        case 'g': ch = 'y'; break;
        case 'b': ch = 'z'; break;
        case 'a': ch = 'w'; break;
        }
        if (!strchr("xyzw", ch)) return false;
        sw[i] = ch;
    }
    for (int i = n; i < 4; i++) sw[i] = sw[n - 1];
    sw[4] = 0;
    return true;
}

// Resolves a base reference (no swizzle) to an MSL expression; idx_text is the
// array subscript (may be a relative "a0.x + 1").
static bool base_expr(struct ctx *c, const char *p, const char *e, char *out, int outlen) {
    const char *br = memchr(p, '[', e - p);
    const char *ne = br ? br : e;
    struct sym *s = sym_find(c, p, (int)(ne - p));
    if (!s) return binding_expr(c, p, e, out, outlen);
    switch (s->kind) {
    case SYM_TEMP:
    case SYM_ADDR:
        snprintf(out, outlen, "%s", s->name);
        return true;
    case SYM_ALIAS:
        return binding_expr(c, s->bind, s->bind + strlen(s->bind), out, outlen);
    case SYM_PARAM:
        if (!s->array) {
            ent_expr(c, &s->ents[0], out, outlen);
            return true;
        }
        if (!br) { fail(c, "array %s used without index", s->name); return false; }
        const char *q = br + 1;
        q = skip_ws(q, e);
        if (isdigit((unsigned char)*q)) {
            int i = (int)strtol(q, NULL, 10);
            if (i >= s->nents) { fail(c, "%s[%d] out of range", s->name, i); return false; }
            ent_expr(c, &s->ents[i], out, outlen);
        } else {
            // relative addressing: "a0.x" or "a0.x + 1"
            const char *r = q;
            while (r < e && is_name_char(*r)) r++;
            const char *dot = memchr(q, '.', r - q);
            char comp = dot && dot + 1 < r ? dot[1] : 'x';
            int off = 0;
            const char *t = skip_ws(r, e);
            if (t < e && *t == '+') off = (int)strtol(t + 1, NULL, 10);
            else if (t < e && *t == '-') off = -(int)strtol(t + 1, NULL, 10);
            s->relative = true;
            snprintf(out, outlen, "%s_arr[clamp(%.*s.%c + %d, 0, %d)]", s->name, (int)((dot ? dot : r) - q), q, comp, off,
                     s->nents - 1);
        }
        return true;
    }
    return false;
}

// Source operand -> float4 expression.
static bool src_expr(struct ctx *c, const char *p, const char *e, char *out, int outlen) {
    p = skip_ws(p, e);
    bool neg = false, absv = false;
    if (p < e && *p == '-') neg = true, p = skip_ws(p + 1, e);
    else if (p < e && *p == '+') p = skip_ws(p + 1, e);
    if (p < e && *p == '|') {
        absv = true, p++;
        const char *q = e;
        while (q > p && q[-1] != '|') q--;
        if (q > p) e = q - 1;
    }
    char base[256], sw[5] = "xyzw";
    if (p < e && (isdigit((unsigned char)*p) || *p == '.')) {
        float v = parse_float(&p, e);
        char l[32];
        snprintf(base, sizeof base, "float4(%s)", lit(v, l));
    } else if (p < e && *p == '{') {
        struct ent en = {ENT_CONST, 0, {0}};
        parse_const_vec(c, &p, e, en.v);
        ent_expr(c, &en, base, sizeof base);
    } else {
        // name, optional [..], optional .swizzle
        const char *q = p;
        while (q < e && is_name_char(*q)) q++;
        const char *be = q;
        if (q < e && *q == '[') {
            while (q < e && *q != ']') q++;
            if (q < e) q++;
            be = q;
            if (q < e && *q == '.' && !parse_swizzle(q + 1, e, sw)) { fail(c, "bad swizzle"); return false; }
        } else {
            // the last ".xyzw" part may be a swizzle unless the whole name resolves
            const char *dot = NULL;
            for (const char *t = q - 1; t > p; t--)
                if (*t == '.') { dot = t; break; }
            char tmp[256];
            bool whole = sym_find(c, p, (int)(q - p)) || binding_expr(c, p, q, tmp, sizeof tmp);
            if (!whole && dot && parse_swizzle(dot + 1, q, sw)) be = dot;
        }
        if (!base_expr(c, p, be, base, sizeof base)) {
            fail(c, "unknown operand '%.*s'", (int)(e - p), p);
            return false;
        }
    }
    char tmp[300];
    if (strcmp(sw, "xyzw")) snprintf(tmp, sizeof tmp, "%s.%s", base, sw);
    else snprintf(tmp, sizeof tmp, "%s", base);
    if (absv) snprintf(base, sizeof base, "abs(%s)", tmp), strcpy(tmp, base);
    snprintf(out, outlen, neg ? "(-%s)" : "%s", tmp);
    return true;
}

// Destination: lvalue and write mask.
static bool dst_expr(struct ctx *c, const char *p, const char *e, char *out, int outlen, char mask[5]) {
    p = skip_ws(p, e);
    if (memchr(p, '(', e - p)) { fail(c, "conditional writes are not supported"); return false; }
    strcpy(mask, "xyzw");
    const char *q = p;
    while (q < e && is_name_char(*q)) q++;
    const char *be = q;
    if (q < e && *q == '[') {
        while (q < e && *q != ']') q++;
        be = ++q;
        if (q < e && *q == '.') {
            int n = (int)(e - q - 1);
            memcpy(mask, q + 1, n), mask[n] = 0;
        }
    } else {
        char tmp[256];
        bool whole = sym_find(c, p, (int)(q - p)) || binding_expr(c, p, q, tmp, sizeof tmp);
        const char *dot = NULL;
        for (const char *t = q - 1; t > p; t--)
            if (*t == '.') { dot = t; break; }
        if (!whole && dot) {
            int n = (int)(q - dot - 1);
            if (n > 4) { fail(c, "bad write mask"); return false; }
            memcpy(mask, dot + 1, n), mask[n] = 0;
            be = dot;
        }
    }
    for (char *m = mask; *m; m++) {
        if (*m == 'r') *m = 'x';
        else if (*m == 'g') *m = 'y';
        else if (*m == 'b') *m = 'z';
        else if (*m == 'a') *m = 'w';
        if (!strchr("xyzw", *m)) { fail(c, "bad write mask"); return false; }
    }
    if (!base_expr(c, p, be, out, outlen)) {
        fail(c, "unknown destination '%.*s'", (int)(e - p), p);
        return false;
    }
    if (!strcmp(out, "out.t0") || !strncmp(out, "out.t", 5)) c->out_tex_written = true;
    return true;
}

// --- instructions -----------------------------------------------------------------------------
struct op { const char *name; int nsrc; const char *fmt; };
// fmt: a, b, c are the float4 sources; scalar ops use .x
static const struct op ops[] = {
    {"MOV", 1, "%1$s"},
    {"ABS", 1, "abs(%1$s)"},
    {"FLR", 1, "floor(%1$s)"},
    {"FRC", 1, "fract(%1$s)"},
    {"ADD", 2, "(%1$s + %2$s)"},
    {"SUB", 2, "(%1$s - %2$s)"},
    {"MUL", 2, "(%1$s * %2$s)"},
    {"MAD", 3, "fma(%1$s, %2$s, %3$s)"},
    {"MIN", 2, "min(%1$s, %2$s)"},
    {"MAX", 2, "max(%1$s, %2$s)"},
    {"SGE", 2, "float4(%1$s >= %2$s)"},
    {"SLT", 2, "float4(%1$s < %2$s)"},
    {"SGT", 2, "float4(%1$s > %2$s)"},
    {"SLE", 2, "float4(%1$s <= %2$s)"},
    {"SEQ", 2, "float4(%1$s == %2$s)"},
    {"SNE", 2, "float4(%1$s != %2$s)"},
    {"CMP", 3, "select(%3$s, %2$s, %1$s < 0.0)"},
    {"LRP", 3, "mix(%3$s, %2$s, %1$s)"},
    {"DP3", 2, "float4(dot((%1$s).xyz, (%2$s).xyz))"},
    {"DP4", 2, "float4(dot(%1$s, %2$s))"},
    {"DPH", 2, "float4(dot((%1$s).xyz, (%2$s).xyz) + (%2$s).w)"},
    {"XPD", 2, "float4(cross((%1$s).xyz, (%2$s).xyz), 1.0)"},
    {"RCP", 1, "float4(1.0 / (%1$s).x)"},
    {"RSQ", 1, "float4(rsqrt(abs((%1$s).x)))"},
    {"EX2", 1, "float4(exp2((%1$s).x))"},
    {"LG2", 1, "float4(log2((%1$s).x))"},
    {"POW", 2, "float4(dx_pow((%1$s).x, (%2$s).x))"},
    {"SIN", 1, "float4(sin((%1$s).x))"},
    {"COS", 1, "float4(cos((%1$s).x))"},
    {"SCS", 1, "float4(cos((%1$s).x), sin((%1$s).x), 0.0, 0.0)"},
    {"DDX", 1, "dfdx(%1$s)"},
    {"DDY", 1, "dfdy(%1$s)"},
    {"EXP", 1, "float4(exp2(floor((%1$s).x)), fract((%1$s).x), exp2((%1$s).x), 1.0)"},
    {"LOG", 1, "float4(floor(log2(abs((%1$s).x))), abs((%1$s).x) / exp2(floor(log2(abs((%1$s).x)))), log2(abs((%1$s).x)), 1.0)"},
    {"LIT", 1, "dx_lit(%1$s)"},
    {"DST", 2, "float4(1.0, (%1$s).y * (%2$s).y, (%1$s).z, (%2$s).w)"},
};

static const struct op *find_op(const char *name) {
    for (size_t i = 0; i < sizeof ops / sizeof *ops; i++)
        if (!strcmp(ops[i].name, name)) return &ops[i];
    return NULL;
}

static bool is_tex_op(const char *n) {
    return !strcmp(n, "TEX") || !strcmp(n, "TXP") || !strcmp(n, "TXB") || !strcmp(n, "TXL") || !strcmp(n, "TXD");
}

// Splits "MADH_SAT" into base "MAD", sat, cc. Returns false if unknown.
static bool decode_opcode(const char *w, char base[16], bool *sat, bool *cc) {
    char t[32];
    snprintf(t, sizeof t, "%s", w);
    *sat = *cc = false;
    size_t n = strlen(t);
    if (n > 4 && !strcmp(t + n - 4, "_SAT")) *sat = true, t[n -= 4] = 0;
    if (find_op(t) || is_tex_op(t)) return snprintf(base, 16, "%s", t), true;
    if (n > 1 && t[n - 1] == 'C') {
        t[n - 1] = 0;
        if (find_op(t) || is_tex_op(t)) return *cc = true, snprintf(base, 16, "%s", t), true;
        t[n - 1] = 'C';
    }
    if (n > 1 && strchr("HRX", t[n - 1])) {
        t[--n] = 0;
        if (find_op(t) || is_tex_op(t)) return snprintf(base, 16, "%s", t), true;
        if (n > 1 && t[n - 1] == 'C') t[--n] = 0, *cc = true;
        if (find_op(t) || is_tex_op(t)) return snprintf(base, 16, "%s", t), true;
    }
    return false;
}

static void emit_write(struct ctx *c, const char *dst, const char *mask, const char *val, bool sat, bool cc) {
    const char *v = val;
    char tmp[2048];
    if (sat) snprintf(tmp, sizeof tmp, "saturate(%s)", val), v = tmp;
    if (!cc) {
        if (!strcmp(mask, "xyzw")) line(c, "%s = %s;", dst, v);
        else if (strlen(mask) == 1 && strncmp(v, "float4(", 7) == 0 && !sat)
            line(c, "%s.%s = (%s).%s;", dst, mask, v, mask);
        else line(c, "%s.%s = (%s).%s;", dst, mask, v, mask);
    } else {
        c->has_cc = true;
        line(c, "{ float4 t_ = %s; %s.%s = t_.%s; cc.%s = t_.%s; }", v, dst, mask, mask, mask, mask);
    }
}

static bool cond_expr(struct ctx *c, const char *p, const char *e, char *out, int outlen) {
    // "NE.x" / "(NE.x)"
    p = skip_ws(p, e);
    if (p < e && *p == '(') p++;
    while (e > p && (e[-1] == ')' || isspace((unsigned char)e[-1]))) e--;
    static const struct { const char *n, *op; } conds[] = {
        {"NE", "!="}, {"EQ", "=="}, {"LT", "<"}, {"LE", "<="}, {"GT", ">"}, {"GE", ">="}, {"TR", NULL}, {"FL", NULL}};
    for (size_t i = 0; i < sizeof conds / sizeof *conds; i++) {
        if (!starts(p, e, conds[i].n)) continue;
        const char *q = p + 2;
        char sw[5] = "xyzw";
        if (q < e && *q == '.' && !parse_swizzle(q + 1, e, sw)) break;
        c->has_cc = true;
        if (!conds[i].op) { snprintf(out, outlen, i == 6 ? "true" : "false"); return true; }
        // all-same swizzle tests one component, otherwise any()
        if (sw[0] == sw[1] && sw[1] == sw[2] && sw[2] == sw[3])
            snprintf(out, outlen, "(cc.%c %s 0.0)", sw[0], conds[i].op);
        else snprintf(out, outlen, "any(cc.%s %s 0.0)", sw, conds[i].op);
        return true;
    }
    fail(c, "unsupported condition '%.*s'", (int)(e - p), p);
    return false;
}

static void tex_instr(struct ctx *c, const char *opn, const char **as, const char **ae, int na, bool sat, bool cc) {
    int need = !strcmp(opn, "TXD") ? 5 : 3;
    if (na != need + 1) { fail(c, "%s needs %d operands", opn, need + 1); return; }
    char dst[256], mask[5], co[300], dx[300] = "", dy[300] = "";
    if (!dst_expr(c, as[0], ae[0], dst, sizeof dst, mask)) return;
    if (!src_expr(c, as[1], ae[1], co, sizeof co)) return;
    if (need == 5 && (!src_expr(c, as[2], ae[2], dx, sizeof dx) || !src_expr(c, as[3], ae[3], dy, sizeof dy))) return;
    const char *tu = skip_ws(as[need - 1], ae[need - 1]);
    int unit, b;
    if (!starts(tu, ae[need - 1], "texture") || !(tu += 7, parse_index(&tu, ae[need - 1], &unit, &b))) {
        unit = 0;
        if (!starts(skip_ws(as[need - 1], ae[need - 1]), ae[need - 1], "texture")) { fail(c, "bad texture unit"); return; }
    }
    if (unit < 0 || unit > 15) { fail(c, "texture unit %d out of range", unit); return; }
    const char *tg = skip_ws(as[need], ae[need]);
    int tglen = (int)(ae[need] - tg);
    enum arb_tex_kind kind;
    if (tglen == 2 && !memcmp(tg, "2D", 2)) kind = ARB_TEX_2D;
    else if (tglen == 4 && !memcmp(tg, "CUBE", 4)) kind = ARB_TEX_CUBE;
    else if (tglen == 8 && !memcmp(tg, "SHADOW2D", 8)) kind = ARB_TEX_SHADOW2D;
    else if (tglen == 2 && !memcmp(tg, "3D", 2)) kind = ARB_TEX_3D;
    else if (tglen == 4 && !memcmp(tg, "RECT", 4)) { fail(c, "RECT textures are not supported"); return; }
    else { fail(c, "unsupported texture target '%.*s'", tglen, tg); return; }
    // a unit sampled as both 2D and SHADOW2D is a depth texture
    uint8_t *k = &c->info->tex[unit];
    if (*k == ARB_TEX_NONE) *k = kind;
    else if (*k != kind) {
        if ((*k == ARB_TEX_2D && kind == ARB_TEX_SHADOW2D) || (*k == ARB_TEX_SHADOW2D && kind == ARB_TEX_2D)) *k = ARB_TEX_SHADOW2D;
        else { fail(c, "texture unit %d used with different targets", unit); return; }
    }
    char crd[340], lod[360] = "";
    if (!strcmp(opn, "TXP")) snprintf(crd, sizeof crd, "(%s / (%s).w)", co, co);
    else snprintf(crd, sizeof crd, "%s", co);
    if (!strcmp(opn, "TXL")) snprintf(lod, sizeof lod, ", level((%s).w)", co);
    else if (!strcmp(opn, "TXB")) snprintf(lod, sizeof lod, ", bias((%s).w)", co);
    char val[1200];
    // the unit's declared type is fixed at the end; reference it through macros
    switch (kind) {
    case ARB_TEX_2D:
        if (!strcmp(opn, "TXD"))
            snprintf(val, sizeof val, "DX_TEX2D_GRAD(%d, (%s).xy, (%s).xy, (%s).xy)", unit, crd, dx, dy);
        else snprintf(val, sizeof val, "DX_TEX2D_%d((%s).xy%s)", unit, crd, lod);
        break;
    case ARB_TEX_SHADOW2D:
        snprintf(val, sizeof val, "float4(float3(t%d.sample_compare(s%d, (%s).xy, (%s).z%s)), 1.0)", unit, unit, crd, crd,
                 !strcmp(opn, "TXL") ? ", level(0)" : "");
        break;
    case ARB_TEX_CUBE:
        snprintf(val, sizeof val, "t%d.sample(s%d, (%s).xyz%s)", unit, unit, crd, lod);
        break;
    case ARB_TEX_3D:
        snprintf(val, sizeof val, "t%d.sample(s%d, (%s).xyz%s)", unit, unit, crd, lod);
        break;
    default:
        return;
    }
    emit_write(c, dst, mask, val, sat, cc);
}

static void instr(struct ctx *c, const char *w, const char *p, const char *e) {
    const char *as[8], *ae[8];
    int na = split_args(p, e, as, ae, 8);
    if (na == 1 && as[0] == ae[0]) na = 0;
    char cond[64];
    if (!strcmp(w, "IF")) {
        if (na != 1 || !cond_expr(c, as[0], ae[0], cond, sizeof cond)) return;
        line(c, "if %s {", cond), c->indent++;
        return;
    }
    if (!strcmp(w, "ELSE")) { c->indent--, line(c, "} else {"), c->indent++; return; }
    if (!strcmp(w, "ENDIF") || !strcmp(w, "ENDREP") || !strcmp(w, "ENDLOOP")) { c->indent--, line(c, "}"); return; }
    if (!strcmp(w, "REP")) {
        char n[256];
        if (na == 0) { line(c, "for (;;) {"), c->indent++; return; }
        if (!src_expr(c, as[0], ae[0], n, sizeof n)) return;
        line(c, "for (int rep_%d = 0; rep_%d < int((%s).x); rep_%d++) {", c->indent, c->indent, n, c->indent);
        c->indent++;
        return;
    }
    if (!strcmp(w, "BRK")) {
        if (na == 0) { line(c, "break;"); return; }
        if (!cond_expr(c, as[0], ae[0], cond, sizeof cond)) return;
        line(c, "if %s break;", cond);
        return;
    }
    if (!strcmp(w, "KIL")) {
        char s[300];
        if (na != 1) { fail(c, "KIL needs one operand"); return; }
        const char *q = skip_ws(as[0], ae[0]);
        if (starts(q, ae[0], "NE") || starts(q, ae[0], "EQ") || starts(q, ae[0], "LT") || starts(q, ae[0], "GT") ||
            starts(q, ae[0], "LE") || starts(q, ae[0], "GE") || starts(q, ae[0], "TR") || starts(q, ae[0], "FL")) {
            if (!cond_expr(c, as[0], ae[0], cond, sizeof cond)) return;
            line(c, "if %s discard_fragment();", cond);
            return;
        }
        if (!src_expr(c, as[0], ae[0], s, sizeof s)) return;
        line(c, "if (any(%s < 0.0)) discard_fragment();", s);
        return;
    }
    if (!strcmp(w, "ARL") || !strcmp(w, "ARR") || !strcmp(w, "ARA")) {
        char d[256], mask[5], s[300];
        if (na != 2 || !dst_expr(c, as[0], ae[0], d, sizeof d, mask) || !src_expr(c, as[1], ae[1], s, sizeof s)) {
            fail(c, "bad %s", w);
            return;
        }
        line(c, "%s.%s = int4(%s(%s)).%s;", d, mask, !strcmp(w, "ARR") ? "rint" : "floor", s, mask);
        return;
    }
    char base[16];
    bool sat, cc;
    if (!decode_opcode(w, base, &sat, &cc)) { fail(c, "unsupported instruction '%s'", w); return; }
    if (is_tex_op(base)) { tex_instr(c, base, as, ae, na, sat, cc); return; }
    const struct op *o = find_op(base);
    if (na != o->nsrc + 1) { fail(c, "%s needs %d operands", w, o->nsrc + 1); return; }
    char d[256], mask[5], s[3][320];
    if (!dst_expr(c, as[0], ae[0], d, sizeof d, mask)) return;
    for (int i = 0; i < o->nsrc; i++)
        if (!src_expr(c, as[i + 1], ae[i + 1], s[i], sizeof s[i])) return;
    char val[2048];
    snprintf(val, sizeof val, o->fmt, s[0], s[1], s[2]);
    emit_write(c, d, mask, val, sat, cc);
}

// --- statements -------------------------------------------------------------------------------
static void statement(struct ctx *c, const char *p, const char *e) {
    p = skip_ws(p, e);
    while (e > p && isspace((unsigned char)e[-1])) e--;
    if (p == e) return;
    char w[32];
    int n = 0;
    while (p < e && n < 31 && (isalnum((unsigned char)*p) || *p == '_')) w[n++] = *p++;
    w[n] = 0;
    p = skip_ws(p, e);
    if (!strcmp(w, "OPTION")) return;
    if (!strcmp(w, "END")) return;
    if (!strcmp(w, "TEMP") || !strcmp(w, "ADDRESS") || !strcmp(w, "LONG") || !strcmp(w, "SHORT")) {
        bool addr = !strcmp(w, "ADDRESS");
        const char *as[128], *ae[128];
        int k = split_args(p, e, as, ae, 128);
        for (int i = 0; i < k; i++) {
            if (ae[i] == as[i]) continue;
            if (sym_find(c, as[i], (int)(ae[i] - as[i]))) continue;
            struct sym *s = sym_new(c, as[i], (int)(ae[i] - as[i]), addr ? SYM_ADDR : SYM_TEMP);
            sb_add(&c->decl, addr ? "    int4 %s = 0;\n" : "    float4 %s = 0.0;\n", s->name);
        }
        return;
    }
    if (!strcmp(w, "ATTRIB") || !strcmp(w, "OUTPUT") || !strcmp(w, "ALIAS")) {
        const char *nm = p;
        while (p < e && (isalnum((unsigned char)*p) || *p == '_')) p++;
        int nl = (int)(p - nm);
        p = skip_ws(p, e);
        if (p < e && *p == '=') p++;
        p = skip_ws(p, e);
        struct sym *s = sym_new(c, nm, nl, SYM_ALIAS);
        if (e - p >= 48) { fail(c, "binding too long"); return; }
        memcpy(s->bind, p, e - p);
        char tmp[256];
        if (!binding_expr(c, s->bind, s->bind + strlen(s->bind), tmp, sizeof tmp)) {
            struct sym *t = sym_find(c, s->bind, (int)strlen(s->bind));
            if (t && t != s) *s = *t, memcpy(s->name, nm, nl), s->name[nl] = 0;
            else fail(c, "unsupported binding '%s'", s->bind);
        }
        return;
    }
    if (!strcmp(w, "PARAM")) { decl_param(c, p, e); return; }
    instr(c, w, p, e);
}

static const char *prelude =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "#pragma clang diagnostic ignored \"-Wunused-variable\"\n"
    // Apple's GL: exp2(y * log2(x)), but 0 for x == 0 (also for y <= 0); NaN for x < 0
    "static inline float dx_pow(float x, float y) { return x == 0.0 ? 0.0 : exp2(y * log2(x)); }\n"
    "static inline float4 dx_lit(float4 s) {\n"
    "    float d = max(s.x, 0.0), sp = s.x > 0.0 ? powr(max(s.y, 0.0), clamp(s.w, -128.0, 128.0)) : 0.0;\n"
    "    return float4(1.0, d, sp, 1.0);\n"
    "}\n";

char *arb2msl(const char *src, int len, struct arb_info *info, char *err, int errlen) {
    struct ctx c = {0};
    memset(info, 0, sizeof *info);
    c.info = info;
    c.err = err, c.errlen = errlen;
    if (err && errlen) err[0] = 0;
    const char *p = src, *e = src + len;
    p = skip_ws(p, e);
    if (starts(p, e, "!!ARBvp1.0")) info->vertex = true;
    else if (!starts(p, e, "!!ARBfp1.0")) { fail(&c, "not an ARB program"); return NULL; }
    p += 10;
    c.indent = 1;

    // statements end at ';' (comments run to the end of the line)
    char *clean = malloc(e - p + 1);
    int cn = 0;
    for (const char *q = p; q < e; q++) {
        if (*q == '#') { while (q < e && *q != '\n') q++; }
        if (q < e) clean[cn++] = *q;
    }
    const char *s = clean, *ce = clean + cn;
    for (const char *q = clean; q < ce && !c.failed; q++) {
        if (*q == ';') statement(&c, s, q), s = q + 1;
    }
    if (!c.failed) {
        const char *t = skip_ws(s, ce);
        if (!starts(t, ce, "END")) fail(&c, "missing END");
    }
    free(clean);
    if (c.indent != 1) fail(&c, "unbalanced control flow");

    char *res = NULL;
    if (!c.failed) {
        struct sb o = {0};
        sb_add(&o, "%s", prelude);
        if (info->vertex) {
            sb_add(&o, "struct VIn {\n");
            for (int i = 0; i < 32; i++)
                if (info->attribs >> i & 1) sb_add(&o, "    float4 a%d [[attribute(%d)]];\n", i, i);
            if (!info->attribs) sb_add(&o, "    float4 unused_ [[attribute(15)]];\n");
            sb_add(&o, "};\n");
        }
        sb_add(&o, "struct VOut {\n    float4 pos [[position]];\n");
        for (int i = 0; i < 10; i++) {
            if (!info->vertex && !(info->varyings_in >> i & 1)) continue;
            if (i < 8) sb_add(&o, "    float4 t%d [[user(t%d)]];\n", i, i);
            else sb_add(&o, "    float4 c%d [[user(c%d)]];\n", i - 8, i - 8);
        }
        sb_add(&o, "};\n");
        if (info->vertex) {
            sb_add(&o, "vertex VOut dx_vp(VIn vin [[stage_in]], constant float4 *local [[buffer(20)]],\n"
                       "                  constant float4 *env [[buffer(21)]]) {\n"
                       "    VOut out = {};\n    out.c0 = 1.0;\n");
        } else {
            for (int i = 0; i < 16; i++) {
                if (info->tex[i] == ARB_TEX_2D) sb_add(&o, "#define DX_TEX2D_%d(...) t%d.sample(s%d, __VA_ARGS__)\n", i, i, i);
                else if (info->tex[i] == ARB_TEX_SHADOW2D)
                    sb_add(&o, "#define DX_TEX2D_%d(...) float4(float3(t%d.sample(s%d, __VA_ARGS__)), 1.0)\n", i, i, i);
            }
            sb_add(&o, "#define DX_TEX2D_GRAD(u, c, x, y) DX_TEX2D_##u(c, gradient2d(x, y))\n");
            sb_add(&o, "constant int dx_alpha_func [[function_constant(0)]];\n");
            sb_add(&o, "fragment float4 dx_fp(VOut in [[stage_in]], bool front [[front_facing]],\n"
                       "                      constant float4 *local [[buffer(0)]], constant float4 *env [[buffer(1)]],\n"
                       "                      constant float4 &dx_state [[buffer(2)]]");
            static const char *types[] = {"", "texture2d<float>", "texturecube<float>", "depth2d<float>", "texture3d<float>"};
            for (int i = 0; i < 16; i++)
                if (info->tex[i])
                    sb_add(&o, ",\n                      %s t%d [[texture(%d)]], sampler s%d [[sampler(%d)]]", types[info->tex[i]], i, i, i, i);
            sb_add(&o, ") {\n    float4 o_color = 0.0;\n");
        }
        if (c.has_cc) sb_add(&o, "    float4 cc = 0.0;\n");
        sb_add(&o, "%s", c.decl.p ? c.decl.p : "");
        for (int i = 0; i < c.nsyms; i++) {
            struct sym *y = &c.syms[i];
            if (y->kind != SYM_PARAM || !y->relative) continue;
            sb_add(&o, "    const float4 %s_arr[%d] = {\n", y->name, y->nents);
            for (int k = 0; k < y->nents; k++) {
                char ex[160];
                ent_expr(&c, &y->ents[k], ex, sizeof ex);
                sb_add(&o, "        %s,\n", ex);
            }
            sb_add(&o, "    };\n");
        }
        sb_add(&o, "%s", c.body.p ? c.body.p : "");
        if (info->vertex) sb_add(&o, "    out.pos.y = -out.pos.y;\n    out.pos.z = (out.pos.z + out.pos.w) * 0.5;\n    return out;\n}\n");
        else
            sb_add(&o, "    if (dx_alpha_func != 7) {\n"
                       "        float a = o_color.w, ref = dx_state.x;\n"
                       "        bool pass = dx_alpha_func == 1 ? a < ref : dx_alpha_func == 2 ? a == ref : dx_alpha_func == 3 ? a <= ref :\n"
                       "                    dx_alpha_func == 4 ? a > ref : dx_alpha_func == 5 ? a != ref : dx_alpha_func == 6 ? a >= ref : false;\n"
                       "        if (!pass) discard_fragment();\n"
                       "    }\n"
                       "    return o_color;\n}\n");
        res = o.p;
    }
    for (int i = 0; i < c.nsyms; i++) free(c.syms[i].ents);
    free(c.syms);
    free(c.decl.p);
    free(c.body.p);
    return res;
}
