#include "internal.hpp"
#include "main.hpp"

#include <android/log.h>
#include <dirent.h>
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <sys/mman.h>
#include <unwind.h>

#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <new>
#include <unistd.h>

// Forced allocation interception.
//
// Real Beat Saber mods allocate through libc++ (malloc/free/new/delete) inside
// libc++_shared.so or libc.so. This file patches the GOT (PLT) entries of every
// loaded mod module and of libc++_shared.so so those calls land in the wrappers
// below. The wrappers walk the stack to find the first mod frame; if one exists,
// the allocation goes to that mod's watchdog subheap. Calls from game code stay
// on the real libc allocator.
//
// Free/realloc check whether the pointer is inside any watchdog subheap first,
// so pointers from both allocators can be passed through the same wrapper.

namespace MemoryWatchdog::intercept {
namespace {

using RealMallocFn = void* (*)(size_t);
using RealCallocFn = void* (*)(size_t, size_t);
using RealReallocFn = void* (*)(void*, size_t);
using RealFreeFn = void (*)(void*);

RealMallocFn g_realMalloc = nullptr;
RealCallocFn g_realCalloc = nullptr;
RealReallocFn g_realRealloc = nullptr;
RealFreeFn g_realFree = nullptr;
bool g_installed = false;

// Recursion guard. Do not use thread_local here: this library is built with
// emulated TLS, and __emutls_get_address lives in libsl2.so and calls malloc
// the first time a thread touches a thread_local.
#include <pthread.h>
pthread_key_t g_tlsKey;
pthread_key_t g_stackKey;
bool g_tlsReady = false;
bool g_stackKeyReady = false;

// Temporary diagnostic counters: shows in the log when the malloc/free hooks
// take a long time in one second. This tells whether a menu freeze happens
// inside the hooks or somewhere else in the game.
std::atomic<uint64_t> g_tickCalls{0};
std::atomic<uint64_t> g_tickNanos{0};
std::atomic<uint64_t> g_tickMaxNanos{0};
std::atomic<uint64_t> g_tickWalks{0};
std::atomic<uint64_t> g_tickSubheap{0};

inline uint64_t nowNs() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

inline void recordOp(uint64_t start) {
    const uint64_t d = nowNs() - start;
    g_tickCalls.fetch_add(1, std::memory_order_relaxed);
    g_tickNanos.fetch_add(d, std::memory_order_relaxed);
    uint64_t old = g_tickMaxNanos.load(std::memory_order_relaxed);
    while (d > old && !g_tickMaxNanos.compare_exchange_weak(old, d, std::memory_order_relaxed)) {
    }
}

struct StackBounds {
    uintptr_t lo;
    uintptr_t hi;
};

bool inHook() {
    return g_tlsReady && pthread_getspecific(g_tlsKey) != nullptr;
}

struct Guard {
    Guard() { pthread_setspecific(g_tlsKey, reinterpret_cast<void*>(1)); }
    ~Guard() { pthread_setspecific(g_tlsKey, nullptr); }
};

constexpr size_t kMaxModules = 768;
constexpr size_t kPathMax = 256;

struct Module {
    uintptr_t base;
    uintptr_t start;
    uintptr_t end;
    char path[kPathMax];
    char name[64];
    watchdog_handle handle;
    bool mod;
    bool hooked;
};

Module g_modules[kMaxModules];
volatile uint32_t g_moduleCount = 0;

bool endsWith(const char* s, const char* suffix) {
    const size_t sl = std::strlen(s);
    const size_t fl = std::strlen(suffix);
    if (fl > sl) return false;
    return std::memcmp(s + sl - fl, suffix, fl) == 0;
}

bool contains(const char* s, const char* needle) {
    return std::strstr(s, needle) != nullptr;
}

void baseName(const char* path, char* out, size_t outSize) {
    const char* base = path;
    for (const char* p = path; *p; ++p) {
        if (*p == '/') base = p + 1;
    }
    size_t i = 0;
    while (base[i] && i + 1 < outSize) {
        out[i] = base[i];
        ++i;
    }
    out[i] = 0;
}

bool isWatchdogModule(const char* name, const char* path) {
    return std::strcmp(name, "libmemorywatchdog.so") == 0 || contains(path, "libmemorywatchdog.so");
}

bool isHelperName(const char* base) {
    return std::strcmp(base, "libc.so") == 0 || std::strcmp(base, "libc++_shared.so") == 0 ||
           std::strcmp(base, "libc++.so") == 0 || std::strcmp(base, "libm.so") == 0 ||
           std::strcmp(base, "libdl.so") == 0 || std::strcmp(base, "liblog.so") == 0 ||
           std::strcmp(base, "libandroid.so") == 0 || std::strcmp(base, "libstdc++.so") == 0 ||
           std::strcmp(base, "linker") == 0 || std::strcmp(base, "linker64") == 0 ||
           std::strcmp(base, "libmemorywatchdog.so") == 0;
}

// Modules in the loader/shared-lib folders are skipped by stack attribution so
// the first caller mod gets the allocation, but they are still hooked so that
// any pointer they free (for example a mod string passed to Scotland2) goes
// through the subheap owner check.
bool isSupportPath(const char* path) {
    return contains(path, "/Modloader/libs/") || contains(path, "/files/libs/") ||
           contains(path, "libsl2.so");
}

bool isSystemPath(const char* path) {
    return std::strncmp(path, "/system/", 8) == 0 || std::strncmp(path, "/apex/", 6) == 0 ||
           std::strncmp(path, "/vendor/", 8) == 0 || std::strncmp(path, "/data/dalvik-cache/", 19) == 0 ||
           std::strcmp(path, "main") == 0;
}

constexpr size_t kMaxModNames = 128;
char g_modFileNames[kMaxModNames][64];
volatile uint32_t g_modFileNameCount = 0;

void refreshModFileNames() {
    static const char* dirs[] = {
        "/sdcard/ModData/com.beatgames.beatsaber/Modloader/mods",
        "/sdcard/ModData/com.beatgames.beatsaber/Modloader/early_mods",
        "/sdcard/Android/data/com.beatgames.beatsaber/files/mods",
        "/storage/emulated/0/ModData/com.beatgames.beatsaber/Modloader/mods",
        "/storage/emulated/0/ModData/com.beatgames.beatsaber/Modloader/early_mods",
    };
    uint32_t count = 0;
    for (const char* dir : dirs) {
        DIR* d = opendir(dir);
        if (!d) continue;
        while (struct dirent* ent = readdir(d)) {
            const char* n = ent->d_name;
            const size_t len = std::strlen(n);
            if (len < 4 || len >= 64 || std::strcmp(n + len - 3, ".so") != 0) continue;
            if (std::strcmp(n, "libmemorywatchdog.so") == 0) continue;
            if (count >= kMaxModNames) break;
            bool dup = false;
            for (uint32_t i = 0; i < count; ++i) {
                if (std::strcmp(g_modFileNames[i], n) == 0) {
                    dup = true;
                    break;
                }
            }
            if (dup) continue;
            std::memcpy(g_modFileNames[count], n, len + 1);
            ++count;
        }
        closedir(d);
    }
    g_modFileNameCount = count;
}

bool isKnownModBase(const char* base) {
    const uint32_t n = g_modFileNameCount;
    for (uint32_t i = 0; i < n; ++i) {
        if (std::strcmp(g_modFileNames[i], base) == 0) return true;
    }
    return false;
}

bool isModPath(const char* path) {
    if (contains(path, "/Modloader/libs/")) return false;
    if (contains(path, "libmemorywatchdog.so")) return false;
    return contains(path, "/Modloader/mods/") || contains(path, "/Modloader/early_mods/") ||
           contains(path, "/files/mods/");
}

const char* baseNameBufDummy(const char* path) {
    static char tmp[64];
    baseName(path, tmp, sizeof(tmp));
    return tmp;
}

void modNameFromBase(const char* base, char* out, size_t outSize) {
    const char* s = base;
    if (std::strncmp(s, "lib", 3) == 0) s += 3;
    size_t len = std::strlen(s);
    if (len > 3 && std::strcmp(s + len - 3, ".so") == 0) len -= 3;
    if (len == 0) {
        s = base;
        len = std::strlen(s);
    }
    if (len >= outSize) len = outSize - 1;
    std::memcpy(out, s, len);
    out[len] = 0;
}

Module* findModuleByAddress(uintptr_t addr) {
    const uint32_t n = g_moduleCount;
    for (uint32_t i = 0; i < n; ++i) {
        if (addr >= g_modules[i].start && addr < g_modules[i].end) return &g_modules[i];
    }
    return nullptr;
}

struct StackBounds* getStackBounds() {
    if (!g_stackKeyReady) return nullptr;
    auto* b = static_cast<StackBounds*>(pthread_getspecific(g_stackKey));
    if (b) return b;
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) != 0) return nullptr;
    void* base = nullptr;
    size_t size = 0;
    pthread_attr_getstack(&attr, &base, &size);
    pthread_attr_destroy(&attr);
    if (!base || size < 8192) return nullptr;
    b = static_cast<StackBounds*>(g_realMalloc(sizeof(StackBounds)));
    if (!b) return nullptr;
    b->lo = reinterpret_cast<uintptr_t>(base);
    b->hi = b->lo + size;
    pthread_setspecific(g_stackKey, b);
    return b;
}

watchdog_handle handleForModuleLocked(Module& m, const char* base) {
    if (m.handle) return m.handle;
    char name[64];
    modNameFromBase(base, name, sizeof(name));
    m.handle = heap::registerMod(name);
    return m.handle;
}

// Fast frame-pointer walk. Every frame is checked against the thread's stack
// bounds before it is read. If a library was built without frame pointers the
// walk stops and the allocation stays on libc (it is not misattributed).
watchdog_handle walkStack() {
    g_tickWalks.fetch_add(1, std::memory_order_relaxed);
    StackBounds* bounds = getStackBounds();
    if (!bounds) return nullptr;
    uintptr_t fp = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
    bool passedHook = false;
    for (int i = 0; i < 32; ++i) {
        if (fp < bounds->lo + 16 || fp + 16 > bounds->hi || (fp & 7) != 0) break;
        uintptr_t next = 0, ret = 0;
        std::memcpy(&next, reinterpret_cast<const void*>(fp), sizeof(next));
        std::memcpy(&ret, reinterpret_cast<const void*>(fp + 8), sizeof(ret));
        if (ret != 0) {
            Module* m = findModuleByAddress(ret);
            // An address outside the stored module table is game code. Stop
            // there: game allocations must never land in a mod subheap.
            if (!m) return nullptr;
            if (isWatchdogModule(m->name, m->path)) {
                // Leading watchdog frames belong to the hook itself. A watchdog
                // frame above them means our own code called the allocator
                // (listMods, logging, UI). Those allocations must stay on libc,
                // or they could re-lock a mod heap lock the watchdog holds.
                if (!passedHook) {
                    if (next <= fp) break;
                    fp = next;
                    continue;
                }
                return nullptr;
            }
            passedHook = true;
            if (!isHelperName(m->name) && !isSupportPath(m->path)) {
                if (m->mod) return handleForModuleLocked(*m, m->name);
                return nullptr;  // game or other non-mod library
            }
        }
        if (next <= fp) break;
        fp = next;
    }
    return nullptr;
}

// Look at the immediate caller first. If it is a mod, use it directly. If it is
// a helper/support library (libc++_shared, libsl2, ...), walk the stack.
// Anything else (game code) is not intercepted.
watchdog_handle handleForIp(uintptr_t ip) {
    Module* m = findModuleByAddress(ip);
    if (!m) return nullptr;  // not a stored module: game code, do not intercept
    if (isWatchdogModule(m->name, m->path)) return nullptr;  // watchdog internals use libc
    if (m->mod) return handleForModuleLocked(*m, m->name);
    if (!isHelperName(m->name) && !isSupportPath(m->path)) return nullptr;
    return walkStack();
}

void* doMalloc(size_t size, uintptr_t callerIp) {
    const uint64_t start = nowNs();
    struct Finish {
        uint64_t s;
        ~Finish() { recordOp(s); }
    } finish{start};
    if (!g_installed || inHook()) return g_realMalloc(size);
    Guard guard;
    if (size == 0) return g_realMalloc(size);
    watchdog_handle h = handleForIp(callerIp);
    if (!h) return g_realMalloc(size);
    g_tickSubheap.fetch_add(1, std::memory_order_relaxed);
    return heap::alloc(h, size);
}

// ---- wrappers -------------------------------------------------------------

extern "C" void* wd_malloc(size_t size) {
    return doMalloc(size, reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
}

extern "C" void wd_free(void* ptr) {
    const uint64_t start = nowNs();
    struct Finish {
        uint64_t s;
        ~Finish() { recordOp(s); }
    } finish{start};
    if (!g_installed || inHook()) {
        g_realFree(ptr);
        return;
    }
    Guard guard;
    if (!ptr) {
        g_realFree(ptr);
        return;
    }
    void* clean = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(ptr) & 0x00FFFFFFFFFFFFFFull);
    watchdog_handle h = heap::ownerHandle(clean);
    if (h) {
        heap::free(h, clean);
    } else {
        // Keep the original pointer (with its tag) for the real allocator.
        g_realFree(ptr);
    }
}

extern "C" void* wd_calloc(size_t count, size_t size) {
    const uint64_t start = nowNs();
    struct Finish {
        uint64_t s;
        ~Finish() { recordOp(s); }
    } finish{start};
    if (!g_installed || inHook()) return g_realCalloc(count, size);
    Guard guard;
    if (count != 0 && size > static_cast<size_t>(-1) / count) return nullptr;
    const size_t total = count * size;
    if (total == 0) return g_realCalloc(count, size);
    watchdog_handle h = handleForIp(reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (!h) return g_realCalloc(count, size);
    void* out = heap::alloc(h, total);
    if (out) std::memset(out, 0, total);
    return out;
}

extern "C" void* wd_realloc(void* ptr, size_t size) {
    const uint64_t start = nowNs();
    struct Finish {
        uint64_t s;
        ~Finish() { recordOp(s); }
    } finish{start};
    if (!g_installed || inHook()) return g_realRealloc(ptr, size);
    Guard guard;
    if (ptr) {
        void* clean = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(ptr) & 0x00FFFFFFFFFFFFFFull);
        watchdog_handle owner = heap::ownerHandle(clean);
        if (owner) return heap::realloc(owner, clean, size);
    }
    if (size == 0) return g_realRealloc(ptr, size);
    watchdog_handle h = handleForIp(reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (!h) return g_realRealloc(ptr, size);
    return heap::alloc(h, size);
}

// C++ operator new/delete ABI entry points (same mangled names are patched in
// mod GOTs; the functions themselves use C linkage internally).
void* wdOpNew(size_t size) {
    void* p = doMalloc(size ? size : 1, reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (!p) throw std::bad_alloc();
    return p;
}

void wdOpDelete(void* ptr) {
    wd_free(ptr);
}

// ---- GOT patching ---------------------------------------------------------

struct SymbolHook {
    const char* name;
    void* fn;
};

SymbolHook g_hooks[] = {
    {"malloc", reinterpret_cast<void*>(&wd_malloc)},
    {"free", reinterpret_cast<void*>(&wd_free)},
    {"calloc", reinterpret_cast<void*>(&wd_calloc)},
    {"realloc", reinterpret_cast<void*>(&wd_realloc)},
    {"_Znwm", reinterpret_cast<void*>(&wdOpNew)},
    {"_Znam", reinterpret_cast<void*>(&wdOpNew)},
    {"_Znwj", reinterpret_cast<void*>(&wdOpNew)},
    {"_Znaj", reinterpret_cast<void*>(&wdOpNew)},
    {"_ZnwmSt11align_val_t", reinterpret_cast<void*>(&wdOpNew)},
    {"_ZnamSt11align_val_t", reinterpret_cast<void*>(&wdOpNew)},
    {"_ZdlPv", reinterpret_cast<void*>(&wdOpDelete)},
    {"_ZdaPv", reinterpret_cast<void*>(&wdOpDelete)},
    {"_ZdlPvm", reinterpret_cast<void*>(&wdOpDelete)},
    {"_ZdaPvm", reinterpret_cast<void*>(&wdOpDelete)},
    {"_ZdlPvSt11align_val_t", reinterpret_cast<void*>(&wdOpDelete)},
    {"_ZdaPvSt11align_val_t", reinterpret_cast<void*>(&wdOpDelete)},
    {"_ZdlPvmSt11align_val_t", reinterpret_cast<void*>(&wdOpDelete)},
    {"_ZdaPvmSt11align_val_t", reinterpret_cast<void*>(&wdOpDelete)},
};

void* lookupHook(const char* name) {
    for (const auto& h : g_hooks) {
        if (std::strcmp(h.name, name) == 0) return h.fn;
    }
    return nullptr;
}

uintptr_t relocatedPtr(uintptr_t value, uintptr_t base) {
    if (value == 0) return 0;
    if (value >= base) return value;
    return value + base;
}

void patchRela(uintptr_t base, uintptr_t relaAddr, size_t relaSize, uintptr_t symtabAddr, uintptr_t strtabAddr,
               uint32_t& patched, uint32_t& hooksFound) {
    if (!relaAddr || !relaSize || !symtabAddr || !strtabAddr) return;
    const size_t count = relaSize / sizeof(ElfW(Rela));
    const auto* relas = reinterpret_cast<const ElfW(Rela)*>(relaAddr);
    const auto* syms = reinterpret_cast<const ElfW(Sym)*>(symtabAddr);
    const char* strs = reinterpret_cast<const char*>(strtabAddr);
    for (size_t i = 0; i < count; ++i) {
        const uint32_t type = static_cast<uint32_t>(ELF64_R_TYPE(relas[i].r_info));
        if (type != R_AARCH64_GLOB_DAT && type != R_AARCH64_JUMP_SLOT && type != R_AARCH64_ABS64) continue;
        const uint32_t symIdx = static_cast<uint32_t>(ELF64_R_SYM(relas[i].r_info));
        if (symIdx == 0) continue;
        const char* name = strs + syms[symIdx].st_name;
        void* fn = lookupHook(name);
        if (!fn) continue;
        ++hooksFound;
        const uintptr_t slotAddr = base + relas[i].r_offset;
        if (reinterpret_cast<uintptr_t>(fn) == 0) continue;
        const uintptr_t page = slotAddr & ~static_cast<uintptr_t>(4095);
        if (mprotect(reinterpret_cast<void*>(page), 4096, PROT_READ | PROT_WRITE) != 0) continue;
        *reinterpret_cast<uintptr_t*>(slotAddr) = reinterpret_cast<uintptr_t>(fn);
        ++patched;
    }
}

void hookAt(uintptr_t base, uintptr_t dynAddr, const char* name) {
    if (!dynAddr) return;

    uintptr_t symtab = 0, strtab = 0, jmprel = 0, rela = 0;
    size_t pltrelsz = 0, relasz = 0;
    for (const auto* d = reinterpret_cast<const ElfW(Dyn)*>(dynAddr); d->d_tag != DT_NULL; ++d) {
        switch (d->d_tag) {
        case DT_SYMTAB:
            symtab = relocatedPtr(d->d_un.d_ptr, base);
            break;
        case DT_STRTAB:
            strtab = relocatedPtr(d->d_un.d_ptr, base);
            break;
        case DT_JMPREL:
            jmprel = relocatedPtr(d->d_un.d_ptr, base);
            break;
        case DT_PLTRELSZ:
            pltrelsz = d->d_un.d_val;
            break;
        case DT_RELA:
            rela = relocatedPtr(d->d_un.d_ptr, base);
            break;
        case DT_RELASZ:
            relasz = d->d_un.d_val;
            break;
        default:
            break;
        }
    }

    uint32_t patched = 0, found = 0;
    patchRela(base, jmprel, pltrelsz, symtab, strtab, patched, found);
    patchRela(base, rela, relasz, symtab, strtab, patched, found);
    if (patched > 0) {
        logger.info("forced alloc: hooked {} GOT slots ({}) in {}", patched, found, name);
    }
}

void hookModule(const struct dl_phdr_info* info, Module& m) {
    if (m.hooked) return;
    m.hooked = true;

    const uintptr_t base = info->dlpi_addr;
    uintptr_t dynAddr = 0;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const auto& ph = info->dlpi_phdr[i];
        if (ph.p_type == PT_DYNAMIC) {
            dynAddr = base + ph.p_vaddr;
            break;
        }
    }
    hookAt(base, dynAddr, m.name);
}

// Late mods (loaded by Scotland2) can live in a linker namespace that
// dl_iterate_phdr does not list. Find them in /proc/self/maps and hook their
// GOT from the mapped ELF headers.
struct MapModule {
    uintptr_t base;
    uintptr_t start;
    uintptr_t end;
    char path[kPathMax];
};

void hookLateModsFromMaps() {
    int fd = open("/proc/self/maps", O_RDONLY);
    if (fd < 0) return;
    static char buf[262144];
    size_t n = 0;
    while (n + 1 < sizeof(buf)) {
        const ssize_t r = read(fd, buf + n, sizeof(buf) - 1 - n);
        if (r <= 0) break;
        n += static_cast<size_t>(r);
    }
    close(fd);
    if (n == 0) return;
    buf[n] = 0;

    static MapModule found[128];
    uint32_t foundCount = 0;

    char* p = buf;
    while (*p) {
        char* lineEnd = p;
        while (*lineEnd && *lineEnd != '\n') ++lineEnd;
        const char saved = *lineEnd;
        *lineEnd = 0;

        // Format: start-end perms offset dev inode path
        char* q = p;
        uintptr_t start = 0, end = 0, off = 0;
        auto parseHex = [&q](uintptr_t& out) -> bool {
            out = 0;
            bool any = false;
            while ((*q >= '0' && *q <= '9') || (*q >= 'a' && *q <= 'f')) {
                const int c = *q;
                out = (out << 4) | static_cast<uintptr_t>(c <= '9' ? c - '0' : c - 'a' + 10);
                ++q;
                any = true;
            }
            return any;
        };
        if (parseHex(start) && *q == '-') {
            ++q;
            if (parseHex(end)) {
                while (*q == ' ') ++q;
                while (*q && *q != ' ') ++q;  // perms
                while (*q == ' ') ++q;
                parseHex(off);
                while (*q == ' ') ++q;
                while (*q && *q != ' ') ++q;  // dev
                while (*q == ' ') ++q;
                while (*q && *q != ' ') ++q;  // inode
                while (*q == ' ') ++q;
                const char* path = q;
                const bool isMod = isModPath(path) || isKnownModBase(baseNameBufDummy(path));
                if (isMod && *path == '/') {
                    uint32_t i = 0;
                    for (; i < foundCount; ++i) {
                        if (std::strcmp(found[i].path, path) == 0) break;
                    }
                    if (i == foundCount && foundCount < 128) {
                        found[foundCount].base = 0;
                        found[foundCount].start = start;
                        found[foundCount].end = end;
                        std::strncpy(found[foundCount].path, path, kPathMax - 1);
                        found[foundCount].path[kPathMax - 1] = 0;
                        foundCount++;
                    }
                    if (i < foundCount) {
                        MapModule& mm = found[i];
                        if (start < mm.start) mm.start = start;
                        if (end > mm.end) mm.end = end;
                        if (off == 0) mm.base = start;
                    }
                }
            }
        }
        *lineEnd = saved;
        p = lineEnd;
        if (*p == '\n') ++p;
    }

    for (uint32_t i = 0; i < foundCount; ++i) {
        MapModule& mm = found[i];
        if (mm.base == 0) mm.base = mm.start;
        bool exists = false;
        const uint32_t count = g_moduleCount;
        for (uint32_t j = 0; j < count; ++j) {
            if (g_modules[j].base == mm.base && std::strcmp(g_modules[j].path, mm.path) == 0) {
                exists = true;
                break;
            }
        }
        if (exists || count >= kMaxModules) continue;
        Module& m = g_modules[count];
        m.base = mm.base;
        m.start = mm.start;
        m.end = mm.end;
        std::strncpy(m.path, mm.path, sizeof(m.path) - 1);
        m.path[sizeof(m.path) - 1] = 0;
        char baseNameBuf[kPathMax];
        baseName(m.path, baseNameBuf, sizeof(baseNameBuf));
        std::strncpy(m.name, baseNameBuf, sizeof(m.name) - 1);
        m.name[sizeof(m.name) - 1] = 0;
        m.handle = nullptr;
        m.mod = true;
        m.hooked = false;
        // Register every mod right away so the settings page lists all mods,
        // even ones that have not allocated yet.
        handleForModuleLocked(m, m.name);
        const uint32_t idx = g_moduleCount;
        g_moduleCount = idx + 1;

        const auto* ehdr = reinterpret_cast<const ElfW(Ehdr)*>(m.base);
        if (reinterpret_cast<uintptr_t>(ehdr) >= 4096 && ehdr->e_ident[0] == ELFMAG0 &&
            ehdr->e_ident[1] == ELFMAG1 && ehdr->e_ident[2] == ELFMAG2 && ehdr->e_ident[3] == ELFMAG3 &&
            ehdr->e_phoff != 0) {
            const auto* ph = reinterpret_cast<const ElfW(Phdr)*>(m.base + ehdr->e_phoff);
            uintptr_t dynAddr = 0;
            for (int k = 0; k < ehdr->e_phnum; ++k) {
                if (ph[k].p_type == PT_DYNAMIC) {
                    dynAddr = m.base + ph[k].p_vaddr;
                    break;
                }
            }
            m.hooked = true;
            logger.info("forced alloc: late mod '{}' found in /proc/self/maps", m.name);
            hookAt(m.base, dynAddr, m.name);
        }
    }
}

int scanCallback(struct dl_phdr_info* info, size_t, void*) {
    uintptr_t lo = UINTPTR_MAX;
    uintptr_t hi = 0;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const auto& ph = info->dlpi_phdr[i];
        if (ph.p_type != PT_LOAD) continue;
        const uintptr_t s = info->dlpi_addr + ph.p_vaddr;
        const uintptr_t e = s + ph.p_memsz;
        if (s < lo) lo = s;
        if (e > hi) hi = e;
    }
    if (hi == 0) return 0;

    const char* path = (info->dlpi_name && info->dlpi_name[0]) ? info->dlpi_name : "main";
    char baseNameBuf[kPathMax];
    baseName(path, baseNameBuf, sizeof(baseNameBuf));

    const uint32_t n = g_moduleCount;
    for (uint32_t i = 0; i < n; ++i) {
        if (g_modules[i].base == info->dlpi_addr && std::strcmp(g_modules[i].path, path) == 0) {
            return 0;  // already scanned and hooked
        }
    }
    if (n >= kMaxModules) return 0;

    const bool mod = isModPath(path) || isKnownModBase(baseNameBuf);
    // Store only modules that matter for attribution or hooking. Keeping every
    // system library in the table fills it up and slows the unwinder.
    const bool store = mod || isSupportPath(path) || std::strcmp(baseNameBuf, "libc++_shared.so") == 0 ||
                       std::strcmp(baseNameBuf, "libmemorywatchdog.so") == 0 ||
                       std::strcmp(baseNameBuf, "libc.so") == 0 || std::strcmp(baseNameBuf, "libm.so") == 0 ||
                       std::strcmp(baseNameBuf, "libdl.so") == 0 || std::strcmp(baseNameBuf, "liblog.so") == 0 ||
                       std::strcmp(baseNameBuf, "libandroid.so") == 0 || std::strcmp(baseNameBuf, "linker") == 0 ||
                       std::strcmp(baseNameBuf, "linker64") == 0 || std::strcmp(path, "main") == 0;
    // Game libraries (libil2cpp, libunity, ...) are not stored. Any address not in
    // the table is treated as game code when walking the stack, which keeps the
    // module table small and makes address lookups fast.
    if (!store) return 0;

    Module& m = g_modules[n];
    m.base = info->dlpi_addr;
    m.start = lo;
    m.end = hi;
    std::strncpy(m.path, path, sizeof(m.path) - 1);
    m.path[sizeof(m.path) - 1] = 0;
    std::strncpy(m.name, baseNameBuf, sizeof(m.name) - 1);
    m.name[sizeof(m.name) - 1] = 0;
    m.handle = nullptr;
    m.mod = mod;
    m.hooked = false;
    if (m.mod) {
        handleForModuleLocked(m, m.name);
    }

    // Only hook mods, mod loader/support libraries and libc++_shared. Hooking
    // game libraries (libil2cpp, libunity) changes their internal allocations
    // and aborts during Unity startup.
    const bool hookIt = std::strcmp(baseNameBuf, "libmemorywatchdog.so") != 0 &&
                        (m.mod || isSupportPath(path) || std::strcmp(baseNameBuf, "libc++_shared.so") == 0);
    const uint32_t idx = g_moduleCount;
    g_moduleCount = idx + 1;
    if (hookIt) {
        hookModule(info, m);
    }
    return 0;
}

}  // namespace

void init() {
    if (g_installed) return;
    // Resolve the real allocator from libc.so directly. RTLD_NEXT can find a
    // wrapper exported by libsl2.so, which would call back into this hook.
    void* libc = dlopen("libc.so", RTLD_LAZY | RTLD_LOCAL);
    void* sym = libc ? libc : RTLD_NEXT;
    g_realMalloc = reinterpret_cast<RealMallocFn>(dlsym(sym, "malloc"));
    g_realCalloc = reinterpret_cast<RealCallocFn>(dlsym(sym, "calloc"));
    g_realRealloc = reinterpret_cast<RealReallocFn>(dlsym(sym, "realloc"));
    g_realFree = reinterpret_cast<RealFreeFn>(dlsym(sym, "free"));
    if (!g_realMalloc || !g_realCalloc || !g_realRealloc || !g_realFree) {
        logger.error("forced alloc disabled: could not resolve libc allocator");
        return;
    }
    if (pthread_key_create(&g_tlsKey, nullptr) != 0) {
        logger.error("forced alloc disabled: could not create TLS key");
        return;
    }
    if (pthread_key_create(&g_stackKey, nullptr) != 0) {
        logger.error("forced alloc disabled: could not create stack key");
        return;
    }
    g_tlsReady = true;
    g_stackKeyReady = true;
    g_installed = true;
    scan();
    logger.info("forced alloc ready: mod malloc/free/new/delete are routed to watchdog subheaps");
}

void scan() {
    if (!g_installed) return;
    refreshModFileNames();
    dl_iterate_phdr(scanCallback, nullptr);
    hookLateModsFromMaps();
}

void reportTick() {
    const uint64_t calls = g_tickCalls.exchange(0, std::memory_order_relaxed);
    const uint64_t nanos = g_tickNanos.exchange(0, std::memory_order_relaxed);
    const uint64_t maxNs = g_tickMaxNanos.exchange(0, std::memory_order_relaxed);
    const uint64_t walks = g_tickWalks.exchange(0, std::memory_order_relaxed);
    const uint64_t subheap = g_tickSubheap.exchange(0, std::memory_order_relaxed);
    if (calls > 0 && (nanos >= 20000000ull || maxNs >= 5000000ull)) {
        logger.warn("alloc hooks in last second: {} calls, {} ms total, {} ms max, stack walks {}, subheap allocs {}", calls,
                    nanos / 1000000ull, maxNs / 1000000ull, walks, subheap);
    }
}

}  // namespace MemoryWatchdog::intercept
