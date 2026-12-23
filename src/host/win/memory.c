// Virtual memory, heaps, Global/Local memory.
#include "win.h"

#include "../pe.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define GRAN 0x10000u // Windows allocation granularity

// --- VirtualAlloc ---------------------------------------------------------------------------------------------
struct vregion {
    gaddr_t base;
    uint32_t size;
};
static struct vregion regions[4096];
static int nregions;
static pthread_mutex_t vlock = PTHREAD_MUTEX_INITIALIZER;

static struct vregion *region_of(gaddr_t a) {
    for (int i = 0; i < nregions; i++)
        if (a >= regions[i].base && a - regions[i].base < regions[i].size) return &regions[i];
    return NULL;
}

// VirtualAlloc(addr, size, type, protect)
WAPI(kernel32, VirtualAlloc, 4) {
    gaddr_t addr = ARG(0);
    uint32_t size = ARG(1), type = ARG(2);
    if (!size) {
        win_set_last_error(ERROR_INVALID_PARAMETER);
        RET(0);
    }
    pthread_mutex_lock(&vlock);
    if (addr) {
        struct vregion *rg = region_of(addr);
        if (rg) { // commit inside a reservation (memory is mapped already)
            pthread_mutex_unlock(&vlock);
            RET(type & 0x2000 ? rg->base : addr & ~0xfffu);
        }
        if (gmem_is_mapped(addr, size)) { // e.g. inside an image
            pthread_mutex_unlock(&vlock);
            RET(addr & ~0xfffu);
        }
    }
    gaddr_t base = 0;
    uint32_t len = (size + (addr & (GPAGE_SIZE - 1)) + GPAGE_SIZE - 1) & ~(GPAGE_SIZE - 1);
    if (addr) {
        gaddr_t a = addr & ~(GPAGE_SIZE - 1);
        if (gmem_map_fixed(a, len, GPROT_RW)) base = a;
    }
    if (!base) {
        if (addr) LOGD("win: VirtualAlloc at %#x not possible, allocating elsewhere", addr);
        if (addr && (type & 0x2000) == 0) { // commit at a fixed address that is not ours
            pthread_mutex_unlock(&vlock);
            win_set_last_error(ERROR_INVALID_PARAMETER);
            RET(0);
        }
        len = (size + GPAGE_SIZE - 1) & ~(GPAGE_SIZE - 1);
        base = gmem_map_anywhere(len, GPROT_RW, GRAN);
    }
    if (!base) {
        pthread_mutex_unlock(&vlock);
        win_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        RET(0);
    }
    if (nregions < 4096) regions[nregions].base = base, regions[nregions++].size = len;
    pthread_mutex_unlock(&vlock);
    LOGD("win: VirtualAlloc(%#x, %#x, %#x) = %#x", addr, size, type, base);
    RET(addr ? (addr & ~0xfffu) : base);
}

// VirtualFree(addr, size, type)
WAPI(kernel32, VirtualFree, 3) {
    gaddr_t addr = ARG(0);
    uint32_t type = ARG(2);
    pthread_mutex_lock(&vlock);
    struct vregion *rg = region_of(addr);
    if (!rg) {
        pthread_mutex_unlock(&vlock);
        win_set_last_error(ERROR_INVALID_PARAMETER);
        RET(0);
    }
    if (type & 0x8000) { // MEM_RELEASE
        gmem_unmap(rg->base, rg->size);
        *rg = regions[--nregions];
    } else if (type & 0x4000) { // MEM_DECOMMIT: contents are gone
        uint32_t size = ARG(1);
        if (addr + size > rg->base + rg->size || !size) size = rg->base + rg->size - addr;
        memset(g2h(addr), 0, size);
    }
    pthread_mutex_unlock(&vlock);
    RET(1);
}

WAPI(kernel32, VirtualProtect, 4) {
    if (ARG(3)) gwrite32(ARG(3), 0x40); // PAGE_EXECUTE_READWRITE
    cpu_code_changed(ARG(0), ARG(1));
    // Packed images (PECompact: code sections are writable) rewrite their code
    // without changing its protection; the unpacker's VirtualProtect calls for
    // the headers are the sign that the code is new. The original entry point
    // can be the packed one, so its old translation must go.
    struct pe_image *img = pe_find_by_addr(ARG(0));
    if (img)
        for (int i = 0; i < img->nsects; i++)
            if ((img->sects[i].characteristics & 0xa0000000u) == 0xa0000000u) // writable code
                cpu_code_changed(img->sects[i].addr, img->sects[i].vsize);
    RET(1);
}

// VirtualQuery(addr, MEMORY_BASIC_INFORMATION*, len)
WAPI(kernel32, VirtualQuery, 3) {
    gaddr_t a = ARG(0) & ~0xfffu, p = ARG(1);
    if (ARG(2) < 28) RET(0);
    bool mapped = gmem_is_mapped(a, 1);
    // The region reaches to the next change between mapped and free (at most
    // 16 MB: callers walking memory page by page stay cheap).
    gaddr_t end = a;
    while (end < 0xfffff000u && gmem_is_mapped(end, 1) == mapped && end - a < 0x1000000u) end += 0x1000;
    struct vregion *rg = region_of(a);
    struct pe_image *img = mapped ? pe_find_by_addr(a) : NULL;
    if (img && end > img->base + img->size) end = (img->base + img->size + 0xfff) & ~0xfffu;
    gaddr_t alloc_base = rg ? rg->base : img ? img->base : a;
    // Images are PAGE_EXECUTE_READWRITE / MEM_IMAGE, other memory PAGE_READWRITE /
    // MEM_PRIVATE (Boehm GC finds a thread's stack bottom by walking down
    // while pages are PAGE_READWRITE, and its static roots in MEM_IMAGE).
    uint32_t prot = !mapped ? 1 : img ? 0x40 : 0x04;
    gwrite32(p, a);
    gwrite32(p + 4, mapped ? alloc_base : 0);
    gwrite32(p + 8, mapped ? prot : 0);
    gwrite32(p + 12, end - a);
    gwrite32(p + 16, mapped ? 0x1000 : 0x10000); // MEM_COMMIT / MEM_FREE
    gwrite32(p + 20, prot);
    gwrite32(p + 24, !mapped ? 0 : img ? 0x1000000 : 0x20000); // MEM_IMAGE / MEM_PRIVATE
    LOGT("win: VirtualQuery(%#x) = %s %#x+%#x", ARG(0), mapped ? "mapped" : "free", a, end - a);
    RET(28);
}

WAPI(kernel32, IsBadReadPtr, 2) { RET(ARG(1) && (!ARG(0) || !gmem_is_mapped(ARG(0), ARG(1)))); }
WAPI(kernel32, IsBadWritePtr, 2) { RET(ARG(1) && (!ARG(0) || !gmem_is_mapped(ARG(0), ARG(1)))); }
WAPI(kernel32, IsBadCodePtr, 1) { RET(!ARG(0) || !gmem_is_mapped(ARG(0), 1)); }
WAPI(kernel32, IsBadStringPtrA, 2) { RET(!ARG(0) || !gmem_is_mapped(ARG(0), 1)); }
WAPI(kernel32, IsBadStringPtrW, 2) { RET(!ARG(0) || !gmem_is_mapped(ARG(0), 2)); }

// --- heaps: every heap is the guest heap ------------------------------------------------------------------------
static gaddr_t process_heap = 0x00150000; // a plausible handle value (never dereferenced)
WAPI(kernel32, GetProcessHeap, 0) { RET(process_heap); }
WAPI(kernel32, HeapCreate, 3) {
    static uint32_t next = 0x00160000;
    RET(__atomic_add_fetch(&next, 0x10000, __ATOMIC_RELAXED));
}
WAPI(kernel32, HeapDestroy, 1) { RET(1); }

#define HEAP_ZERO_MEMORY 8u
#define HEAP_REALLOC_IN_PLACE_ONLY 0x10u

WAPI(kernel32, HeapAlloc, 3) {
    uint32_t size = ARG(2) ? ARG(2) : 1;
    gaddr_t p = (ARG(1) & HEAP_ZERO_MEMORY) ? gheap_calloc(1, size) : gheap_alloc(size);
    if (!p) win_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
    RET(p);
}

WAPI(kernel32, HeapReAlloc, 4) {
    gaddr_t p = ARG(2);
    uint32_t size = ARG(3) ? ARG(3) : 1, old = gheap_size(p);
    if (ARG(1) & HEAP_REALLOC_IN_PLACE_ONLY) RET(size <= old ? p : 0);
    gaddr_t n = gheap_realloc(p, size);
    if (n && (ARG(1) & HEAP_ZERO_MEMORY) && size > old) memset((uint8_t *)g2h(n) + old, 0, size - old);
    RET(n);
}

WAPI(kernel32, HeapFree, 3) {
    if (ARG(2)) gheap_free(ARG(2));
    RET(1);
}
WAPI(kernel32, HeapSize, 3) { RET(gheap_size(ARG(2))); }
WAPI(kernel32, HeapValidate, 3) { RET(1); }
WAPI(kernel32, HeapCompact, 2) { RET(0x100000); }
WAPI(kernel32, HeapWalk, 2) {
    win_set_last_error(ERROR_NO_MORE_ITEMS);
    RET(0);
}
WAPI(kernel32, HeapLock, 1) { RET(1); }
WAPI(kernel32, HeapUnlock, 1) { RET(1); }

// --- Global / Local: handles are the pointers --------------------------------------------------------------------
static uint32_t galloc(uint32_t flags, uint32_t size) { return (flags & 0x40) ? gheap_calloc(1, size ? size : 1) : gheap_alloc(size ? size : 1); }
WAPI(kernel32, GlobalAlloc, 2) { RET(galloc(ARG(0), ARG(1))); }
WAPI(kernel32, LocalAlloc, 2) { RET(galloc(ARG(0), ARG(1))); }
WAPI(kernel32, GlobalFree, 1) {
    if (ARG(0)) gheap_free(ARG(0));
    RET(0);
}
WAPI(kernel32, LocalFree, 1) {
    if (ARG(0)) gheap_free(ARG(0));
    RET(0);
}
WAPI(kernel32, GlobalLock, 1) { RET(ARG(0)); }
WAPI(kernel32, GlobalUnlock, 1) { RET(1); }
WAPI(kernel32, LocalLock, 1) { RET(ARG(0)); }
WAPI(kernel32, LocalUnlock, 1) { RET(1); }
WAPI(kernel32, GlobalSize, 1) { RET(gheap_size(ARG(0))); }
WAPI(kernel32, LocalSize, 1) { RET(gheap_size(ARG(0))); }
WAPI(kernel32, GlobalHandle, 1) { RET(ARG(0)); }
WAPI(kernel32, GlobalReAlloc, 3) { RET(gheap_realloc(ARG(0), ARG(1))); }
WAPI(kernel32, LocalReAlloc, 3) { RET(gheap_realloc(ARG(0), ARG(1))); }

// GlobalMemoryStatus(MEMORYSTATUS*): numbers a 2001 game is happy with
WAPI(kernel32, GlobalMemoryStatus, 1) {
    gaddr_t p = ARG(0);
    gwrite32(p, 32);
    gwrite32(p + 4, 20);            // memory load %
    gwrite32(p + 8, 0x7fff0000);    // total physical (2 GB)
    gwrite32(p + 12, 0x60000000);   // available physical
    gwrite32(p + 16, 0x7fff0000);   // total page file
    gwrite32(p + 20, 0x60000000);
    gwrite32(p + 24, 0x7ffe0000);   // total virtual
    gwrite32(p + 28, 0x60000000);
}

WAPI(kernel32, GetProcessWorkingSetSize, 3) {
    if (ARG(1)) gwrite32(ARG(1), 0x100000);
    if (ARG(2)) gwrite32(ARG(2), 0x10000000);
    RET(1);
}
WAPI(kernel32, SetProcessWorkingSetSize, 3) { RET(1); }
