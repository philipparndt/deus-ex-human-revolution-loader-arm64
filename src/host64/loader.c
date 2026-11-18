// x86_64 Mach-O loader: maps guest images into the host address space (guest
// pointer = host pointer), applies rebases and binds (lazy binds eagerly),
// runs initializers. Text stays non-executable for the host: a host call into
// guest code faults and is turned into a guest call (see bridge.c).
#include "x64.h"

#include <errno.h>
#include <fcntl.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach-o/fat.h>
#include <libkern/OSByteOrder.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

struct img64 *g_imgs[64];
int g_nimgs;
char g_exe_path[1024];
char g_app_dir[1024];

static uint8_t *map_file(const char *path, size_t *size) {
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return NULL;
    struct stat sb;
    fstat(fd, &sb);
    uint8_t *p = mmap(NULL, sb.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (p == MAP_FAILED)
        return NULL;
    *size = sb.st_size;
    return p;
}

// Pick the x86_64 slice of a (possibly fat) file.
static const uint8_t *x86_64_slice(const uint8_t *f, size_t size, size_t *slice_size) {
    uint32_t magic = *(const uint32_t *)f;
    if (magic == MH_MAGIC_64) {
        *slice_size = size;
        return f;
    }
    if (magic == FAT_CIGAM || magic == FAT_MAGIC) {
        const struct fat_header *fh = (const void *)f;
        uint32_t n = OSSwapBigToHostInt32(fh->nfat_arch);
        const struct fat_arch *fa = (const void *)(fh + 1);
        for (uint32_t i = 0; i < n; i++)
            if ((cpu_type_t)OSSwapBigToHostInt32(fa[i].cputype) == CPU_TYPE_X86_64) {
                *slice_size = OSSwapBigToHostInt32(fa[i].size);
                return f + OSSwapBigToHostInt32(fa[i].offset);
            }
    }
    return NULL;
}

struct img64 *img_load(const char *path) {
    size_t fsize;
    uint8_t *file = map_file(path, &fsize);
    if (!file) {
        dlog("loader: cannot open %s: %s\n", path, strerror(errno));
        return NULL;
    }
    size_t ssize;
    const uint8_t *f = x86_64_slice(file, fsize, &ssize);
    if (!f) {
        dlog("loader: %s has no x86_64 slice\n", path);
        munmap(file, fsize);
        return NULL;
    }
    const struct mach_header_64 *mh = (const void *)f;
    struct img64 *img = calloc(1, sizeof *img);
    img->path = strdup(path);
    img->file = (uint8_t *)f;
    img->file_size = ssize;
    img->filetype = mh->filetype;
    img->flags = mh->flags;

    // Extent of all segments except __PAGEZERO.
    uint64_t vlo = UINT64_MAX, vhi = 0;
    const uint8_t *lc = (const uint8_t *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++, lc += ((const struct load_command *)lc)->cmdsize) {
        const struct load_command *c = (const void *)lc;
        if (c->cmd != LC_SEGMENT_64)
            continue;
        const struct segment_command_64 *sc = (const void *)c;
        if (!strcmp(sc->segname, "__PAGEZERO"))
            continue;
        if (sc->vmaddr < vlo)
            vlo = sc->vmaddr;
        if (sc->vmaddr + sc->vmsize > vhi)
            vhi = sc->vmaddr + sc->vmsize;
    }
    uint8_t *base = mmap(NULL, vhi - vlo, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (base == MAP_FAILED)
        bridge_fatal("loader: cannot reserve %llu bytes for %s", (unsigned long long)(vhi - vlo), path);
    img->slide = (int64_t)((uint64_t)base - vlo);
    img->lo = (uint64_t)base;
    img->hi = (uint64_t)base + (vhi - vlo);

    int ndylibs = 0;
    lc = (const uint8_t *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++, lc += ((const struct load_command *)lc)->cmdsize) {
        const struct load_command *c = (const void *)lc;
        switch (c->cmd) {
        case LC_SEGMENT_64: {
            const struct segment_command_64 *sc = (const void *)c;
            if (img->nsegs >= 16)
                bridge_fatal("loader: too many segments");
            int k = img->nsegs++;
            memcpy(img->segs[k].name, sc->segname, 16);
            img->segs[k].addr = sc->vmaddr + img->slide;
            img->segs[k].vmsize = sc->vmsize;
            img->segs[k].fileoff = sc->fileoff;
            img->segs[k].filesize = sc->filesize;
            if (strcmp(sc->segname, "__PAGEZERO") && sc->filesize)
                memcpy((void *)(sc->vmaddr + img->slide), f + sc->fileoff, sc->filesize);
            if (!strcmp(sc->segname, "__TEXT")) {
                img->text_lo = sc->vmaddr + img->slide;
                img->text_hi = img->text_lo + sc->vmsize;
                img->base = img->text_lo;
            }
            break;
        }
        case LC_LOAD_DYLIB:
        case LC_LOAD_WEAK_DYLIB:
        case LC_REEXPORT_DYLIB:
        case LC_LOAD_UPWARD_DYLIB:
        case LC_LAZY_LOAD_DYLIB: {
            const struct dylib_command *dc = (const void *)c;
            const char *name = (const char *)c + dc->dylib.name.offset;
            img->dylibs = realloc(img->dylibs, (ndylibs + 1) * sizeof(char *));
            img->dylib_weak = realloc(img->dylib_weak, (ndylibs + 1) * sizeof(bool));
            img->dylibs[ndylibs] = strdup(name);
            img->dylib_weak[ndylibs] = c->cmd == LC_LOAD_WEAK_DYLIB;
            ndylibs++;
            if (c->cmd == LC_REEXPORT_DYLIB) {
                img->reexports = realloc(img->reexports, (img->nreexports + 1) * sizeof(char *));
                img->reexports[img->nreexports++] = strdup(name);
            }
            break;
        }
        case LC_ID_DYLIB: {
            const struct dylib_command *dc = (const void *)c;
            img->install_name = strdup((const char *)c + dc->dylib.name.offset);
            break;
        }
        case LC_DYLD_INFO:
        case LC_DYLD_INFO_ONLY: {
            const struct dyld_info_command *di = (const void *)c;
            img->dyld_info = di;
            img->exports = f + di->export_off;
            img->exports_size = di->export_size;
            break;
        }
        case LC_SYMTAB: {
            const struct symtab_command *st = (const void *)c;
            img->syms = (const struct nlist_64 *)(f + st->symoff);
            img->nsyms = st->nsyms;
            img->strtab = (const char *)(f + st->stroff);
            break;
        }
        case LC_DYSYMTAB:
            img->dysym = (const void *)c;
            break;
        case LC_DYLD_EXPORTS_TRIE: {
            const struct linkedit_data_command *ld = (const void *)c;
            img->exports = f + ld->dataoff;
            img->exports_size = ld->datasize;
            break;
        }
        case LC_DYLD_CHAINED_FIXUPS:
            bridge_fatal("loader: %s uses chained fixups (not supported yet)", path);
        case LC_MAIN: {
            const struct entry_point_command *ep = (const void *)c;
            img->entry = img->text_lo + ep->entryoff;
            break;
        }
        }
    }
    img->ndylibs = ndylibs;
    if (!img->install_name)
        img->install_name = strdup(path);
    if (img->text_hi)
        dxcpu64_add_code(img->text_lo, img->text_hi);
    if (g_nimgs >= 64)
        bridge_fatal("loader: too many images");
    g_imgs[g_nimgs++] = img;
    dlog("loader: %s at %#llx-%#llx (slide %#llx)\n", path, (unsigned long long)img->lo, (unsigned long long)img->hi,
         (unsigned long long)img->slide);
    return img;
}

struct img64 *img_by_addr(uint64_t a) {
    for (int i = 0; i < g_nimgs; i++)
        if (a >= g_imgs[i]->lo && a < g_imgs[i]->hi)
            return g_imgs[i];
    return NULL;
}

struct img64 *img_by_name(const char *name) {
    for (int i = 0; i < g_nimgs; i++)
        if (!strcmp(g_imgs[i]->install_name, name) || !strcmp(g_imgs[i]->path, name))
            return g_imgs[i];
    return NULL;
}

bool img_section(const struct img64 *img, const char *seg, const char *sect, uint64_t *addr, uint64_t *size) {
    const struct mach_header_64 *mh = (const void *)img->file;
    const uint8_t *lc = (const uint8_t *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++, lc += ((const struct load_command *)lc)->cmdsize) {
        const struct load_command *c = (const void *)lc;
        if (c->cmd != LC_SEGMENT_64)
            continue;
        const struct segment_command_64 *sc = (const void *)c;
        const struct section_64 *s = (const void *)(sc + 1);
        for (uint32_t k = 0; k < sc->nsects; k++)
            if (!strncmp(s[k].segname, seg, 16) && !strncmp(s[k].sectname, sect, 16)) {
                *addr = s[k].addr + img->slide;
                *size = s[k].size;
                return true;
            }
    }
    return false;
}

// Iterate sections with a given type (S_MOD_INIT_FUNC_POINTERS, S_THREAD_LOCAL_VARIABLES, ...).
typedef void (*sect_cb)(struct img64 *img, const struct section_64 *s, void *u);
static void for_each_section(struct img64 *img, uint32_t type, sect_cb cb, void *u) {
    const struct mach_header_64 *mh = (const void *)img->file;
    const uint8_t *lc = (const uint8_t *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++, lc += ((const struct load_command *)lc)->cmdsize) {
        const struct load_command *c = (const void *)lc;
        if (c->cmd != LC_SEGMENT_64)
            continue;
        const struct segment_command_64 *sc = (const void *)c;
        const struct section_64 *s = (const void *)(sc + 1);
        for (uint32_t k = 0; k < sc->nsects; k++)
            if ((s[k].flags & SECTION_TYPE) == type)
                cb(img, &s[k], u);
    }
}

const char *img_describe(uint64_t a, char *buf, size_t len) {
    struct img64 *img = img_by_addr(a);
    if (!img) {
        snprintf(buf, len, "%#llx", (unsigned long long)a);
        return buf;
    }
    const char *n = strrchr(img->path, '/');
    snprintf(buf, len, "%s+%#llx", n ? n + 1 : img->path, (unsigned long long)(a - img->base));
    return buf;
}

// --- export trie ---------------------------------------------------------------------------------

static uint64_t uleb(const uint8_t **p, const uint8_t *end) {
    uint64_t r = 0;
    int bit = 0;
    while (*p < end) {
        uint8_t b = *(*p)++;
        r |= (uint64_t)(b & 0x7f) << bit;
        bit += 7;
        if (!(b & 0x80))
            break;
    }
    return r;
}

static int64_t sleb(const uint8_t **p, const uint8_t *end) {
    int64_t r = 0;
    int bit = 0;
    uint8_t b = 0;
    while (*p < end) {
        b = *(*p)++;
        r |= (int64_t)(b & 0x7f) << bit;
        bit += 7;
        if (!(b & 0x80))
            break;
    }
    if (bit < 64 && (b & 0x40))
        r |= -1LL << bit;
    return r;
}

static const uint8_t *trie_find(const uint8_t *start, const uint8_t *end, const char *s) {
    const uint8_t *p = start;
    while (p < end) {
        const uint8_t *q = p;
        uint64_t tsize = uleb(&q, end);
        if (*s == 0)
            return tsize ? q : NULL;
        const uint8_t *children = q + tsize;
        uint8_t n = *children++;
        const uint8_t *next = NULL;
        for (int i = 0; i < n; i++) {
            const char *ss = s;
            const char *edge = (const char *)children;
            while (*edge && *edge == *ss)
                edge++, ss++;
            bool match = *edge == 0;
            while (*children)
                children++;
            children++;
            uint64_t off = uleb(&children, end);
            if (match) {
                s = ss;
                next = start + off;
                break;
            }
        }
        if (!next)
            return NULL;
        p = next;
    }
    return NULL;
}

static uint64_t nlist_export(const struct img64 *img, const char *name) {
    if (!img->syms)
        return 0;
    uint32_t lo = 0, hi = img->nsyms;
    if (img->dysym) {
        lo = img->dysym->iextdefsym;
        hi = lo + img->dysym->nextdefsym;
    }
    for (uint32_t i = lo; i < hi; i++) {
        const struct nlist_64 *n = &img->syms[i];
        if ((n->n_type & N_EXT) && (n->n_type & N_TYPE) == N_SECT && !strcmp(img->strtab + n->n_un.n_strx, name))
            return n->n_value + img->slide;
    }
    return 0;
}

static uint64_t export_depth(const struct img64 *img, const char *name, int depth) {
    if (depth > 8)
        return 0;
    if (!img->exports)
        return nlist_export(img, name);
    const uint8_t *end = img->exports + img->exports_size;
    const uint8_t *p = trie_find(img->exports, end, name);
    if (p) {
        uint64_t flags = uleb(&p, end);
        if (flags & EXPORT_SYMBOL_FLAGS_REEXPORT) {
            uint64_t ord = uleb(&p, end);
            const char *imp = (const char *)p;
            if (!*imp)
                imp = name;
            if (ord >= 1 && (int)ord <= img->ndylibs) {
                struct img64 *t = img_open_guest(img->dylibs[ord - 1]);
                if (t)
                    return export_depth(t, imp, depth + 1);
                return bridge_resolve(imp, img->dylibs[ord - 1], false);
            }
            return 0;
        }
        uint64_t off = uleb(&p, end);
        if ((flags & EXPORT_SYMBOL_FLAGS_KIND_MASK) == EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE)
            return off;
        return img->base + off;
    }
    for (int i = 0; i < img->nreexports; i++) {
        struct img64 *t = img_open_guest(img->reexports[i]);
        if (t) {
            uint64_t v = export_depth(t, name, depth + 1);
            if (v)
                return v;
        }
    }
    return 0;
}

uint64_t img_export(const struct img64 *img, const char *name) {
    return export_depth(img, name, 0);
}

// --- rebase / bind ------------------------------------------------------------------------------

static uint64_t seg_addr(const struct img64 *img, int idx) {
    if (idx < 0 || idx >= img->nsegs)
        bridge_fatal("loader: bad segment index %d in %s", idx, img->path);
    return img->segs[idx].addr;
}

static void do_rebase(struct img64 *img) {
    const struct dyld_info_command *di = img->dyld_info;
    if (!di || !di->rebase_size || !img->slide)
        return;
    const uint8_t *p = img->file + di->rebase_off, *end = p + di->rebase_size;
    uint64_t addr = 0;
    int type = REBASE_TYPE_POINTER;
    while (p < end) {
        uint8_t b = *p++;
        uint8_t op = b & REBASE_OPCODE_MASK, imm = b & REBASE_IMMEDIATE_MASK;
        switch (op) {
        case REBASE_OPCODE_DONE:
            return;
        case REBASE_OPCODE_SET_TYPE_IMM:
            type = imm;
            break;
        case REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
            addr = seg_addr(img, imm) + uleb(&p, end);
            break;
        case REBASE_OPCODE_ADD_ADDR_ULEB:
            addr += uleb(&p, end);
            break;
        case REBASE_OPCODE_ADD_ADDR_IMM_SCALED:
            addr += imm * 8;
            break;
        case REBASE_OPCODE_DO_REBASE_IMM_TIMES:
        case REBASE_OPCODE_DO_REBASE_ULEB_TIMES:
        case REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB:
        case REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB: {
            uint64_t count = 1, skip = 0;
            if (op == REBASE_OPCODE_DO_REBASE_IMM_TIMES)
                count = imm;
            else if (op == REBASE_OPCODE_DO_REBASE_ULEB_TIMES)
                count = uleb(&p, end);
            else if (op == REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB)
                skip = uleb(&p, end);
            else {
                count = uleb(&p, end);
                skip = uleb(&p, end);
            }
            for (uint64_t i = 0; i < count; i++) {
                if (type == REBASE_TYPE_POINTER)
                    *(uint64_t *)addr += img->slide;
                else if (type == REBASE_TYPE_TEXT_ABSOLUTE32)
                    *(uint32_t *)addr += (uint32_t)img->slide;
                addr += 8 + skip;
            }
            break;
        }
        default:
            bridge_fatal("loader: bad rebase opcode %#x in %s", op, img->path);
        }
    }
}

static const char *ordinal_lib(const struct img64 *img, int64_t ord) {
    if (ord > 0 && ord <= img->ndylibs)
        return img->dylibs[ord - 1];
    if (ord == BIND_SPECIAL_DYLIB_SELF)
        return img->install_name;
    return NULL; // main executable / flat / weak lookup
}

static uint64_t resolve_sym(struct img64 *img, const char *name, int64_t ord, bool weak) {
    const char *lib = ordinal_lib(img, ord);
    if (ord == BIND_SPECIAL_DYLIB_SELF)
        return img_export(img, name);
    if (ord == BIND_SPECIAL_DYLIB_MAIN_EXECUTABLE && g_nimgs)
        return img_export(g_imgs[0], name);
    if (lib) {
        struct img64 *t = img_open_guest(lib);
        if (t) {
            uint64_t v = img_export(t, name);
            if (v || weak)
                return v;
        }
    }
    return bridge_resolve(name, lib ? lib : "", weak);
}

static void do_bind(struct img64 *img, uint32_t off, uint32_t size, bool lazy) {
    if (!size)
        return;
    const uint8_t *p = img->file + off, *end = p + size;
    uint64_t addr = 0, addend = 0;
    int64_t ord = 0;
    const char *name = NULL;
    bool weak = false;
    int type = BIND_TYPE_POINTER;
    while (p < end) {
        uint8_t b = *p++;
        uint8_t op = b & BIND_OPCODE_MASK, imm = b & BIND_IMMEDIATE_MASK;
        switch (op) {
        case BIND_OPCODE_DONE:
            if (!lazy)
                return;
            break;
        case BIND_OPCODE_SET_DYLIB_ORDINAL_IMM:
            ord = imm;
            break;
        case BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB:
            ord = (int64_t)uleb(&p, end);
            break;
        case BIND_OPCODE_SET_DYLIB_SPECIAL_IMM:
            ord = imm ? (int8_t)(BIND_OPCODE_MASK | imm) : 0;
            break;
        case BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM:
            name = (const char *)p;
            weak = imm & BIND_SYMBOL_FLAGS_WEAK_IMPORT;
            p += strlen(name) + 1;
            break;
        case BIND_OPCODE_SET_TYPE_IMM:
            type = imm;
            break;
        case BIND_OPCODE_SET_ADDEND_SLEB:
            addend = (uint64_t)sleb(&p, end);
            break;
        case BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
            addr = seg_addr(img, imm) + uleb(&p, end);
            break;
        case BIND_OPCODE_ADD_ADDR_ULEB:
            addr += uleb(&p, end);
            break;
        case BIND_OPCODE_DO_BIND:
        case BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB:
        case BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED:
        case BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB: {
            uint64_t count = 1, skip = 0;
            if (op == BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB) {
                count = uleb(&p, end);
                skip = uleb(&p, end);
            }
            uint64_t v = resolve_sym(img, name, ord, weak || img->dylib_weak[ord > 0 && ord <= img->ndylibs ? ord - 1 : 0]);
            for (uint64_t i = 0; i < count; i++) {
                if (type == BIND_TYPE_POINTER)
                    *(uint64_t *)addr = v ? v + addend : 0;
                else
                    bridge_fatal("loader: bind type %d", type);
                addr += 8 + skip;
            }
            if (op == BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB)
                addr += uleb(&p, end);
            else if (op == BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED)
                addr += imm * 8;
            break;
        }
        case BIND_OPCODE_THREADED:
            bridge_fatal("loader: threaded binds not supported");
        default:
            bridge_fatal("loader: bad bind opcode %#x in %s", op, img->path);
        }
    }
}

// Weak binds: coalesce weak definitions (C++ templates, operator new) over all
// images: the first image defining the symbol (load order) wins.
static void do_weak_bind(struct img64 *img) {
    const struct dyld_info_command *di = img->dyld_info;
    if (!di || !di->weak_bind_size)
        return;
    const uint8_t *p = img->file + di->weak_bind_off, *end = p + di->weak_bind_size;
    uint64_t addr = 0, addend = 0;
    const char *name = NULL;
    uint64_t v = 0;
    bool skip_sym = false;
    while (p < end) {
        uint8_t b = *p++;
        uint8_t op = b & BIND_OPCODE_MASK, imm = b & BIND_IMMEDIATE_MASK;
        switch (op) {
        case BIND_OPCODE_DONE:
            return;
        case BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM:
            name = (const char *)p;
            p += strlen(name) + 1;
            skip_sym = imm & BIND_SYMBOL_FLAGS_NON_WEAK_DEFINITION;
            v = 0;
            if (!skip_sym)
                for (int i = 0; i < g_nimgs && !v; i++)
                    v = img_export(g_imgs[i], name);
            break;
        case BIND_OPCODE_SET_TYPE_IMM:
            break;
        case BIND_OPCODE_SET_ADDEND_SLEB:
            addend = (uint64_t)sleb(&p, end);
            break;
        case BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
            addr = seg_addr(img, imm) + uleb(&p, end);
            break;
        case BIND_OPCODE_ADD_ADDR_ULEB:
            addr += uleb(&p, end);
            break;
        case BIND_OPCODE_DO_BIND:
        case BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB:
        case BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED:
        case BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB: {
            uint64_t count = 1, skip = 0;
            if (op == BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB) {
                count = uleb(&p, end);
                skip = uleb(&p, end);
            }
            for (uint64_t i = 0; i < count; i++) {
                if (v && !skip_sym)
                    *(uint64_t *)addr = v + addend;
                addr += 8 + skip;
            }
            if (op == BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB)
                addr += uleb(&p, end);
            else if (op == BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED)
                addr += imm * 8;
            break;
        }
        default:
            // SET_DYLIB_* do not occur in weak binding info
            if (op == BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB)
                uleb(&p, end);
            break;
        }
    }
}

void img_weak_bind_all(void) {
    for (int i = 0; i < g_nimgs; i++)
        do_weak_bind(g_imgs[i]);
}

// Classic (pre-dyld-info) linking: local/external relocations and the indirect
// symbol table. r_address is relative to the first writable segment (x86_64).
static uint64_t first_writable_seg(const struct img64 *img) {
    const struct mach_header_64 *mh = (const void *)img->file;
    const uint8_t *lc = (const uint8_t *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++, lc += ((const struct load_command *)lc)->cmdsize) {
        const struct load_command *c = (const void *)lc;
        if (c->cmd == LC_SEGMENT_64 && (((const struct segment_command_64 *)c)->initprot & VM_PROT_WRITE))
            return ((const struct segment_command_64 *)c)->vmaddr + img->slide;
    }
    return img->lo;
}

static uint64_t classic_sym(struct img64 *img, uint32_t idx) {
    const struct nlist_64 *n = &img->syms[idx];
    const char *name = img->strtab + n->n_un.n_strx;
    if ((n->n_type & N_TYPE) == N_SECT)
        return n->n_value + img->slide;
    int ord = GET_LIBRARY_ORDINAL(n->n_desc);
    bool weak = (n->n_desc & N_WEAK_REF) != 0;
    if (ord == SELF_LIBRARY_ORDINAL)
        return img_export(img, name);
    if (ord == EXECUTABLE_ORDINAL)
        ord = BIND_SPECIAL_DYLIB_MAIN_EXECUTABLE;
    else if (ord == DYNAMIC_LOOKUP_ORDINAL)
        ord = BIND_SPECIAL_DYLIB_FLAT_LOOKUP;
    return resolve_sym(img, name, ord, weak);
}

#include <mach-o/reloc.h>
#include <mach-o/x86_64/reloc.h>
static void do_classic_link(struct img64 *img) {
    const struct dysymtab_command *ds = img->dysym;
    if (!ds || !img->syms)
        return;
    uint64_t rbase = first_writable_seg(img);
    const struct relocation_info *r = (const void *)(img->file + ds->locreloff);
    for (uint32_t i = 0; i < ds->nlocrel; i++)
        if (!(r[i].r_address & R_SCATTERED) && r[i].r_type == X86_64_RELOC_UNSIGNED && r[i].r_length == 3)
            *(uint64_t *)(rbase + r[i].r_address) += img->slide;
    r = (const void *)(img->file + ds->extreloff);
    for (uint32_t i = 0; i < ds->nextrel; i++)
        if (r[i].r_extern && r[i].r_type == X86_64_RELOC_UNSIGNED && r[i].r_length == 3)
            *(uint64_t *)(rbase + r[i].r_address) += classic_sym(img, r[i].r_symbolnum);
    const uint32_t *indirect = (const uint32_t *)(img->file + ds->indirectsymoff);
    const struct mach_header_64 *mh = (const void *)img->file;
    const uint8_t *lc = (const uint8_t *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++, lc += ((const struct load_command *)lc)->cmdsize) {
        const struct load_command *c = (const void *)lc;
        if (c->cmd != LC_SEGMENT_64)
            continue;
        const struct segment_command_64 *sc = (const void *)c;
        const struct section_64 *s = (const void *)(sc + 1);
        for (uint32_t k = 0; k < sc->nsects; k++) {
            uint32_t type = s[k].flags & SECTION_TYPE;
            if (type != S_NON_LAZY_SYMBOL_POINTERS && type != S_LAZY_SYMBOL_POINTERS)
                continue;
            uint64_t *ptr = (uint64_t *)(s[k].addr + img->slide);
            for (uint64_t j = 0; j < s[k].size / 8; j++) {
                uint32_t si = indirect[s[k].reserved1 + j];
                if (si == INDIRECT_SYMBOL_ABS)
                    continue;
                if (si & INDIRECT_SYMBOL_LOCAL) {
                    ptr[j] += img->slide;
                    continue;
                }
                ptr[j] = classic_sym(img, si);
            }
        }
    }
}

void bridge_setup_tlv(struct img64 *img); // bridge.c

void img_link(struct img64 *img) {
    do_rebase(img);
    const struct dyld_info_command *di = img->dyld_info;
    if (di) {
        do_bind(img, di->bind_off, di->bind_size, false);
        do_bind(img, di->lazy_bind_off, di->lazy_bind_size, true);
    } else
        do_classic_link(img);
    bridge_setup_tlv(img);
}

// --- guest libraries -------------------------------------------------------------------------

// System libraries replaced by guest builds (build/guest64/lib), by install-name prefix.
static const char *const k_guest_system[][2] = {
    {"/usr/lib/libc++.1.dylib", "libc++.1.dylib"},
    {"/usr/lib/libc++abi.dylib", "libc++abi.1.dylib"},
    {"/usr/lib/system/libunwind.dylib", "libunwind.1.dylib"},
};
char g_guest_libdir[1024];

static void link_new(struct img64 *img) {
    img_link(img);
}

struct img64 *img_open_guest(const char *install_name) {
    struct img64 *img = img_by_name(install_name);
    if (img)
        return img;
    char path[2048];
    path[0] = 0;
    const char *bn = strrchr(install_name, '/');
    bn = bn ? bn + 1 : install_name;
    for (size_t i = 0; i < sizeof k_guest_system / sizeof *k_guest_system; i++) {
        const char *want = strrchr(k_guest_system[i][0], '/') + 1;
        if (!strcmp(bn, want) || !strcmp(bn, k_guest_system[i][1]))
            snprintf(path, sizeof path, "%s/%s", g_guest_libdir, k_guest_system[i][1]);
    }
    if (path[0])
        ;
    else if (!strncmp(install_name, "@executable_path/", 17))
        snprintf(path, sizeof path, "%s/MacOS/%s", g_app_dir, install_name + 17);
    else if (!strncmp(install_name, "@rpath/", 7) || !strncmp(install_name, "@loader_path/", 13))
        snprintf(path, sizeof path, "%s/Frameworks/%s", g_app_dir, strchr(install_name, '/') + 1);
    else if (!strncmp(install_name, g_app_dir, strlen(g_app_dir)))
        snprintf(path, sizeof path, "%s", install_name);
    if (!path[0])
        return NULL;
    char real[2048];
    if (!realpath(path, real))
        return NULL;
    img = img_by_name(real);
    if (img)
        return img;
    img = img_load(real);
    if (!img)
        return NULL;
    // Answer to both names from now on.
    if (strcmp(img->install_name, install_name)) {
        free(img->install_name);
        img->install_name = strdup(install_name);
    }
    img->system = strstr(real, g_guest_libdir) == real;
    link_new(img);
    return img;
}

// --- initializers -------------------------------------------------------------------------------

struct init_ctx {
    int n;
};

static void run_mod_init(struct img64 *img, const struct section_64 *s, void *u) {
    (void)u;
    uint64_t *p = (uint64_t *)(s->addr + img->slide);
    size_t n = s->size / 8;
    extern int g_argc;
    extern char **g_argv, **g_envp;
    static const char *apple[] = {"executable_path=", NULL};
    for (size_t i = 0; i < n; i++) {
        uint64_t args[4] = {(uint64_t)g_argc, (uint64_t)g_argv, (uint64_t)g_envp, (uint64_t)apple};
        if (g_trace)
            dlog("init %zu/%zu %#llx\n", i, n, (unsigned long long)p[i]);
        guest_call(p[i], 4, args);
    }
}

static void run_init_offsets(struct img64 *img, const struct section_64 *s, void *u) {
    (void)u;
    uint32_t *p = (uint32_t *)(s->addr + img->slide);
    extern int g_argc;
    extern char **g_argv, **g_envp;
    for (size_t i = 0; i < s->size / 4; i++) {
        uint64_t args[3] = {(uint64_t)g_argc, (uint64_t)g_argv, (uint64_t)g_envp};
        guest_call(img->base + p[i], 3, args);
    }
}

void img_run_initializers(struct img64 *img) {
    if (img->initialized)
        return;
    img->initialized = true;
    // Dependencies first.
    for (int i = 0; i < img->ndylibs; i++) {
        struct img64 *d = img_by_name(img->dylibs[i]);
        if (d)
            img_run_initializers(d);
    }
    objc_register_image(img);
    objc_call_loads(img);
    dlog("loader: initializers of %s\n", img->path);
    for_each_section(img, S_MOD_INIT_FUNC_POINTERS, run_mod_init, NULL);
    for_each_section(img, 0x16 /* S_INIT_FUNC_OFFSETS */, run_init_offsets, NULL);
}
