// Loader for 32-bit Windows PE images (see pe.h).
//
// The whole image (SizeOfImage) is one guest mapping at its preferred base if
// that is free, anywhere else (with base relocations applied) otherwise.
// Section protections are not applied: guest pages are read/write and the CPU
// backend translates code from them.
#include "pe.h"

#include "cpu.h"
#include "log.h"
#include "thunk.h"

#include <ctype.h>
#include <libgen.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// --- on-disk structures (little endian, packed like the Windows SDK's) ----------------------------
#pragma pack(push, 1)
struct dos_header {
    uint16_t e_magic;
    uint16_t pad[29];
    uint32_t e_lfanew;
};
struct file_header {
    uint16_t Machine, NumberOfSections;
    uint32_t TimeDateStamp, PointerToSymbolTable, NumberOfSymbols;
    uint16_t SizeOfOptionalHeader, Characteristics;
};
struct data_dir {
    uint32_t rva, size;
};
struct opt_header32 {
    uint16_t Magic;
    uint8_t MajorLinkerVersion, MinorLinkerVersion;
    uint32_t SizeOfCode, SizeOfInitializedData, SizeOfUninitializedData, AddressOfEntryPoint, BaseOfCode, BaseOfData,
        ImageBase, SectionAlignment, FileAlignment;
    uint16_t MajorOSVersion, MinorOSVersion, MajorImageVersion, MinorImageVersion, MajorSubsystemVersion,
        MinorSubsystemVersion;
    uint32_t Win32VersionValue, SizeOfImage, SizeOfHeaders, CheckSum;
    uint16_t Subsystem, DllCharacteristics;
    uint32_t SizeOfStackReserve, SizeOfStackCommit, SizeOfHeapReserve, SizeOfHeapCommit, LoaderFlags,
        NumberOfRvaAndSizes;
    struct data_dir dir[16];
};
struct section_header {
    char Name[8];
    uint32_t VirtualSize, VirtualAddress, SizeOfRawData, PointerToRawData, PointerToRelocations,
        PointerToLinenumbers;
    uint16_t NumberOfRelocations, NumberOfLinenumbers;
    uint32_t Characteristics;
};
struct import_desc {
    uint32_t OriginalFirstThunk, TimeDateStamp, ForwarderChain, Name, FirstThunk;
};
struct export_dir {
    uint32_t Characteristics, TimeDateStamp;
    uint16_t MajorVersion, MinorVersion;
    uint32_t Name, Base, NumberOfFunctions, NumberOfNames, AddressOfFunctions, AddressOfNames,
        AddressOfNameOrdinals;
};
#pragma pack(pop)

enum { DIR_EXPORT = 0, DIR_IMPORT = 1, DIR_RESOURCE = 2, DIR_RELOC = 5, DIR_TLS = 9, DIR_IAT = 12 };

static char *lower_dup(const char *s) {
    char *d = strdup(s);
    for (char *p = d; *p; p++) *p = (char)tolower((unsigned char)*p);
    return d;
}

static uint8_t *read_file(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc((size_t)n);
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *size = (size_t)n;
    return buf;
}

static void apply_relocs(gaddr_t base, uint32_t rva, uint32_t size, int32_t delta) {
    uint32_t off = 0;
    while (off + 8 <= size) {
        uint32_t page = gread32(base + rva + off), bsize = gread32(base + rva + off + 4);
        if (bsize < 8) break;
        for (uint32_t i = 8; i + 2 <= bsize; i += 2) {
            uint16_t e = gread16(base + rva + off + i);
            uint32_t type = e >> 12, at = base + page + (e & 0xfff);
            switch (type) {
            case 0: break; // IMAGE_REL_BASED_ABSOLUTE (padding)
            case 3: gwrite32(at, gread32(at) + (uint32_t)delta); break; // HIGHLOW
            case 1: gwrite16(at, (uint16_t)(gread16(at) + ((uint32_t)delta >> 16))); break;
            case 2: gwrite16(at, (uint16_t)(gread16(at) + (uint32_t)delta)); break;
            default: LOGE("pe: unsupported relocation type %u", type); break;
            }
        }
        off += bsize;
    }
}

struct pe_image *pe_load(const char *path) {
    size_t fsize;
    uint8_t *file = read_file(path, &fsize);
    if (!file) {
        LOGE("pe: cannot read %s", path);
        return NULL;
    }
    const struct dos_header *dos = (const void *)file;
    if (fsize < sizeof *dos || dos->e_magic != 0x5a4d || dos->e_lfanew + 4 + sizeof(struct file_header) > fsize ||
        memcmp(file + dos->e_lfanew, "PE\0\0", 4) != 0) {
        LOGE("pe: %s is not a PE image", path);
        free(file);
        return NULL;
    }
    const struct file_header *fh = (const void *)(file + dos->e_lfanew + 4);
    const struct opt_header32 *oh = (const void *)(fh + 1);
    if (fh->Machine != 0x14c || oh->Magic != 0x10b) {
        LOGE("pe: %s is not a 32-bit x86 image", path);
        free(file);
        return NULL;
    }
    const struct section_header *sh = (const void *)((const uint8_t *)oh + fh->SizeOfOptionalHeader);

    uint32_t size = (oh->SizeOfImage + GPAGE_SIZE - 1) & ~(GPAGE_SIZE - 1);
    gaddr_t base = 0;
    bool fixed = (oh->ImageBase & (GPAGE_SIZE - 1)) == 0 && gmem_map_fixed(oh->ImageBase, size, GPROT_RWX);
    if (fixed) base = oh->ImageBase;
    else {
        if (oh->NumberOfRvaAndSizes <= DIR_RELOC || !oh->dir[DIR_RELOC].size || (fh->Characteristics & 1)) {
            LOGE("pe: %s cannot be loaded at %#x and has no relocations", path, oh->ImageBase);
            free(file);
            return NULL;
        }
        base = gmem_map_anywhere(size, GPROT_RWX, 0x10000);
        if (!base) {
            LOGE("pe: no memory for %s", path);
            free(file);
            return NULL;
        }
    }
    memcpy(g2h(base), file, oh->SizeOfHeaders < fsize ? oh->SizeOfHeaders : fsize);

    struct pe_image *img = calloc(1, sizeof *img);
    img->path = strdup(path);
    char tmp[1024];
    strlcpy(tmp, path, sizeof tmp);
    img->name = lower_dup(basename(tmp));
    img->base = base;
    img->size = oh->SizeOfImage;
    img->pref_base = oh->ImageBase;
    img->is_dll = (fh->Characteristics & 0x2000) != 0;
    img->subsystem = oh->Subsystem;
    img->entry = oh->AddressOfEntryPoint ? base + oh->AddressOfEntryPoint : 0;
    img->nsects = fh->NumberOfSections;
    img->sects = calloc((size_t)img->nsects, sizeof *img->sects);
    for (int i = 0; i < fh->NumberOfSections; i++) {
        const struct section_header *s = &sh[i];
        uint32_t raw = s->SizeOfRawData;
        if (s->VirtualSize && raw > s->VirtualSize) raw = s->VirtualSize;
        if (s->PointerToRawData + raw > fsize) raw = s->PointerToRawData < fsize ? (uint32_t)fsize - s->PointerToRawData : 0;
        if (raw) memcpy(g2h(base + s->VirtualAddress), file + s->PointerToRawData, raw);
        memcpy(img->sects[i].name, s->Name, 8);
        img->sects[i].addr = base + s->VirtualAddress;
        img->sects[i].vsize = s->VirtualSize ? s->VirtualSize : s->SizeOfRawData;
        img->sects[i].characteristics = s->Characteristics;
        // Writable sections may hold code that patches itself (Unreal's Fire.dll
        // runs its effects from .data): never cached as translations.
        if ((s->Characteristics & 0xa0000000u) == 0x80000000u && img->sects[i].vsize) // writable, not code
            cpu_fresh_code_range(img->sects[i].addr, img->sects[i].addr + img->sects[i].vsize);
    }
    if (oh->NumberOfRvaAndSizes > DIR_EXPORT) img->exp_rva = oh->dir[DIR_EXPORT].rva, img->exp_size = oh->dir[DIR_EXPORT].size;
    if (oh->NumberOfRvaAndSizes > DIR_TLS) img->tls_rva = oh->dir[DIR_TLS].rva;
    if (base != oh->ImageBase && oh->dir[DIR_RELOC].size)
        apply_relocs(base, oh->dir[DIR_RELOC].rva, oh->dir[DIR_RELOC].size, (int32_t)(base - oh->ImageBase));
    LOGI("pe: loaded %s at %#x-%#x%s", img->name, base, base + img->size, fixed ? "" : " (relocated)");
    free(file);
    return img;
}

static uint32_t import_dir(const struct pe_image *img, uint32_t *size) {
    const struct dos_header *dos = g2h(img->base);
    const struct opt_header32 *oh = g2h(img->base + dos->e_lfanew + 4 + sizeof(struct file_header));
    if (oh->NumberOfRvaAndSizes <= DIR_IMPORT) return 0;
    *size = oh->dir[DIR_IMPORT].size;
    return oh->dir[DIR_IMPORT].rva;
}

int pe_import_dlls(const struct pe_image *img, const char **names, int max) {
    uint32_t dsize, rva = import_dir(img, &dsize);
    int n = 0;
    if (!rva) return 0;
    for (const struct import_desc *d = g2h(img->base + rva); d->Name && n < max; d++)
        names[n++] = (const char *)g2h(img->base + d->Name);
    return n;
}

void pe_bind_imports(struct pe_image *img, pe_import_resolver resolve) {
    uint32_t dsize, rva = import_dir(img, &dsize);
    if (!rva) return;
    int missing = 0;
    for (const struct import_desc *d = g2h(img->base + rva); d->Name; d++) {
        char *dll = lower_dup((const char *)g2h(img->base + d->Name));
        uint32_t lookup = d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk;
        for (uint32_t i = 0;; i++) {
            uint32_t ent = gread32(img->base + lookup + 4 * i);
            if (!ent) break;
            const char *name = NULL;
            uint32_t ordinal = 0;
            if (ent & 0x80000000u) ordinal = ent & 0xffff;
            else name = (const char *)g2h(img->base + ent + 2);
            gaddr_t a = resolve(dll, name, ordinal);
            if (!a) {
                char full[512];
                if (name) snprintf(full, sizeof full, "%s!%s", dll, name);
                else snprintf(full, sizeof full, "%s!#%u", dll, ordinal);
                LOGD("pe: %s imports unresolved %s", img->name, full);
                a = hostsym_missing_stub(full);
                missing++;
            }
            gwrite32(img->base + d->FirstThunk + 4 * i, a);
        }
        free(dll);
    }
    if (missing) LOGI("pe: %s: %d imports without implementation (abort when called)", img->name, missing);
}

gaddr_t pe_export(const struct pe_image *img, const char *name, uint32_t ordinal, const char **forward) {
    if (forward) *forward = NULL;
    if (!img->exp_rva) return 0;
    const struct export_dir *ed = g2h(img->base + img->exp_rva);
    uint32_t idx;
    if (name) {
        // binary search over the sorted name table
        uint32_t lo = 0, hi = ed->NumberOfNames;
        bool found = false;
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2;
            const char *n = g2h(img->base + gread32(img->base + ed->AddressOfNames + 4 * mid));
            int c = strcmp(name, n);
            if (!c) {
                idx = gread16(img->base + ed->AddressOfNameOrdinals + 2 * mid);
                found = true;
                break;
            }
            if (c < 0) hi = mid;
            else lo = mid + 1;
        }
        if (!found) return 0;
    } else {
        if (ordinal < ed->Base) return 0;
        idx = ordinal - ed->Base;
    }
    if (idx >= ed->NumberOfFunctions) return 0;
    uint32_t rva = gread32(img->base + ed->AddressOfFunctions + 4 * idx);
    if (!rva) return 0;
    if (rva >= img->exp_rva && rva < img->exp_rva + img->exp_size) {
        if (forward) *forward = g2h(img->base + rva);
        return 0;
    }
    return img->base + rva;
}

// --- registry / diagnostics -------------------------------------------------------------------------
static struct pe_image *images[256];
static int nimages;
static pthread_mutex_t reg_lock = PTHREAD_MUTEX_INITIALIZER;

void pe_register(struct pe_image *img) {
    pthread_mutex_lock(&reg_lock);
    if (nimages < 256) images[nimages++] = img;
    pthread_mutex_unlock(&reg_lock);
}

struct pe_image *pe_find_by_addr(gaddr_t addr) {
    for (int i = 0; i < nimages; i++)
        if (addr >= images[i]->base && addr < images[i]->base + images[i]->size) return images[i];
    return NULL;
}

const char *pe_describe_addr(gaddr_t addr, char *buf, size_t len) {
    struct pe_image *img = pe_find_by_addr(addr);
    if (!img) {
        snprintf(buf, len, "%#x", addr);
        return buf;
    }
    // nearest preceding export
    const char *best = NULL;
    uint32_t best_addr = 0;
    if (img->exp_rva) {
        const struct export_dir *ed = g2h(img->base + img->exp_rva);
        for (uint32_t i = 0; i < ed->NumberOfNames; i++) {
            uint32_t ord = gread16(img->base + ed->AddressOfNameOrdinals + 2 * i);
            if (ord >= ed->NumberOfFunctions) continue;
            uint32_t a = img->base + gread32(img->base + ed->AddressOfFunctions + 4 * ord);
            if (a <= addr && a > best_addr) best_addr = a, best = g2h(img->base + gread32(img->base + ed->AddressOfNames + 4 * i));
        }
    }
    if (best && addr - best_addr < 0x10000)
        snprintf(buf, len, "%#x %s+%#x (%s)", addr, best, addr - best_addr, img->name);
    else
        snprintf(buf, len, "%#x %s+%#x", addr, img->name, addr - img->base);
    return buf;
}
