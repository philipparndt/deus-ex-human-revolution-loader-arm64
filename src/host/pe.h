// Loader for 32-bit Windows PE images (executables and DLLs).
#pragma once
#include "gmem.h"

#include <stdbool.h>
#include <stddef.h>

struct pe_section {
    char name[9];
    gaddr_t addr;
    uint32_t vsize;
    uint32_t characteristics;
};

struct pe_image {
    char *path;      // host path
    char *name;      // file name as loaded, lower case ("core.dll")
    gaddr_t base;    // where the image is mapped (HMODULE)
    uint32_t size;   // SizeOfImage
    uint32_t pref_base;
    gaddr_t entry;   // 0 if none
    bool is_dll;
    uint16_t subsystem;
    struct pe_section *sects;
    int nsects;
    // export directory (guest addresses inside the image)
    uint32_t exp_rva, exp_size;
    // TLS directory
    uint32_t tls_rva;
    bool initialized; // DllMain(PROCESS_ATTACH) done
    int refcount;
};

// Resolves an import. dll: lower-case DLL name as written in the importer
// ("kernel32.dll"); name: function name, or NULL with ordinal set. Returns 0 if
// unresolved.
typedef gaddr_t (*pe_import_resolver)(const char *dll, const char *name, uint32_t ordinal);

// Map an image (headers + sections) and apply base relocations. Imports are
// not bound yet (pe_bind_imports), so dependent DLLs can be loaded first.
struct pe_image *pe_load(const char *path);
// The DLL names the image imports (lower case); returns the count.
int pe_import_dlls(const struct pe_image *img, const char **names, int max);
// Fill the import address tables. Unresolved imports get a stub that aborts
// with the name when called.
void pe_bind_imports(struct pe_image *img, pe_import_resolver resolve);
// Exported symbol by name or (name == NULL) ordinal. Follows no forwarders
// (returns 0 for them, with *forward set to "dll.name" if non-NULL).
gaddr_t pe_export(const struct pe_image *img, const char *name, uint32_t ordinal, const char **forward);

// Registry of loaded images, for diagnostics (pe_describe_addr).
void pe_register(struct pe_image *img);
const char *pe_describe_addr(gaddr_t addr, char *buf, size_t len);
struct pe_image *pe_find_by_addr(gaddr_t addr);
