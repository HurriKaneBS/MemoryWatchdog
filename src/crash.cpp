#include "internal.hpp"

#include <android/log.h>
#include <atomic>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <link.h>
#include <signal.h>
#include <sys/stat.h>
#include <ucontext.h>
#include <unistd.h>

namespace MemoryWatchdog::crash {
namespace {

constexpr size_t kMaxModules = 256;
constexpr size_t kPathMax = 256;
constexpr const char* kTag = "MemoryWatchdog";
constexpr size_t kMaxFrames = 24;

struct ModuleEntry {
    uintptr_t start;
    uintptr_t end;
    char path[kPathMax];
};

ModuleEntry g_modules[kMaxModules];
std::atomic<uint32_t> g_moduleCount{0};
std::atomic<uint32_t> g_moduleSeq{0};
std::atomic<bool> g_inHandler{false};

// Crash report files. Opened once at install; the handler only calls write().
// crash_<pid>.txt is the full report of this run; crashes.log keeps every crash.
int g_reportFd = -1;
int g_historyFd = -1;

void appendStr(char* dst, size_t cap, size_t& len, const char* s) {
    while (s && *s && len + 1 < cap) dst[len++] = *s++;
    dst[len] = 0;
}

void appendDec(char* dst, size_t cap, size_t& len, unsigned long long v) {
    char tmp[24];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    while (v != 0) {
        tmp[n++] = static_cast<char>('0' + (v % 10));
        v /= 10;
    }
    while (n > 0 && len + 1 < cap) dst[len++] = tmp[--n];
    dst[len] = 0;
}

void mkdirRecursive(const char* path) {
    char tmp[220];
    size_t n = 0;
    while (path[n] && n + 1 < sizeof(tmp)) {
        tmp[n] = path[n];
        if (path[n] == '/' && n > 0) {
            tmp[n] = 0;
            mkdir(tmp, 0755);
            tmp[n] = '/';
        }
        ++n;
    }
    tmp[n] = 0;
    mkdir(tmp, 0755);
}

void openReportFile() {
    char name[64];
    size_t len = 0;
    appendStr(name, sizeof(name), len, "crash_");
    appendDec(name, sizeof(name), len, static_cast<unsigned long long>(getpid()));
    appendStr(name, sizeof(name), len, ".txt");
    char path[256];
    if (logfile::buildPath(name, path, sizeof(path))) {
        const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        g_reportFd = fd >= 0 ? fd : -1;
    }
    g_historyFd = logfile::openAppend("crashes.log");
}

int collectModule(struct dl_phdr_info* info, size_t, void*) {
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
    const uint32_t idx = g_moduleCount.load(std::memory_order_relaxed);
    if (idx >= kMaxModules) return 0;
    ModuleEntry& m = g_modules[idx];
    m.start = lo;
    m.end = hi;
    const char* name = (info->dlpi_name && info->dlpi_name[0]) ? info->dlpi_name : "main";
    const size_t fullLen = std::strlen(name);
    if (fullLen >= kPathMax) name += fullLen - (kPathMax - 1);
    const size_t len = std::strlen(name);
    std::memcpy(m.path, name, len);
    m.path[len] = 0;
    g_moduleCount.store(idx + 1, std::memory_order_relaxed);
    return 0;
}

// Signal-safe buffer. No heap, no std::string, no printf.
struct Buf {
    char data[512];
    size_t len = 0;

    void ch(char c) {
        if (len + 2 < sizeof(data)) data[len++] = c;
    }
    void str(const char* s) {
        if (!s) return;
        while (*s && len + 2 < sizeof(data)) data[len++] = *s++;
    }
    void hex(uint64_t v) {
        str("0x");
        char tmp[16];
        int n = 0;
        if (v == 0) tmp[n++] = '0';
        while (v != 0) {
            const int d = static_cast<int>(v & 15);
            tmp[n++] = static_cast<char>(d < 10 ? '0' + d : 'a' + (d - 10));
            v >>= 4;
        }
        while (n > 0) ch(tmp[--n]);
    }
    void dec(uint64_t v) {
        char tmp[20];
        int n = 0;
        if (v == 0) tmp[n++] = '0';
        while (v != 0) {
            tmp[n++] = static_cast<char>('0' + (v % 10));
            v /= 10;
        }
        while (n > 0) ch(tmp[--n]);
    }
    void flush() {
        data[len++] = '\n';
        data[len] = 0;
        logfile::writeLine(g_reportFd, data, len);
        logfile::writeLine(g_historyFd, data, len);
        __android_log_write(ANDROID_LOG_FATAL, kTag, data);
        len = 0;
    }
};

const char* signalName(int sig) {
    switch (sig) {
    case SIGSEGV:
        return "SIGSEGV";
    case SIGBUS:
        return "SIGBUS";
    case SIGFPE:
        return "SIGFPE";
    case SIGILL:
        return "SIGILL";
    default:
        return "signal";
    }
}

void copyBaseName(const char* path, char* out, size_t outSize) {
    if (!out || outSize == 0) return;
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

bool findModule(uintptr_t addr, char* outPath, size_t outSize, uintptr_t* outBase) {
    for (int attempt = 0; attempt < 8; ++attempt) {
        const uint32_t s1 = g_moduleSeq.load(std::memory_order_acquire);
        if ((s1 & 1) != 0) continue;
        uint32_t n = g_moduleCount.load(std::memory_order_relaxed);
        if (n > kMaxModules) n = kMaxModules;
        const ModuleEntry* hit = nullptr;
        for (uint32_t i = 0; i < n; ++i) {
            if (addr >= g_modules[i].start && addr < g_modules[i].end) {
                hit = &g_modules[i];
                break;
            }
        }
        uintptr_t base = 0;
        char path[kPathMax];
        if (hit) {
            base = hit->start;
            std::memcpy(path, hit->path, kPathMax);
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        if (g_moduleSeq.load(std::memory_order_acquire) != s1) continue;
        if (!hit) return false;
        copyBaseName(path, outPath, outSize);
        if (outBase) *outBase = base;
        return true;
    }
    return false;
}

// Writes a line the symbolizer script understands:
//   pc 0x... in libmod.so +0x123
//   lr 0x... in libmod.so +0x456
//   frame 0: 0x... in libmod.so +0x789
void logAddressLine(const char* label, uintptr_t addr) {
    char name[kPathMax];
    uintptr_t base = 0;
    Buf b;
    b.str(label);
    if (label[0] == 'f') b.ch(':');
    b.ch(' ');
    b.hex(addr);
    if (findModule(addr, name, sizeof(name), &base)) {
        b.str(" in ");
        b.str(name);
        b.str(" +");
        b.hex(addr - base);
    } else {
        b.str(" (no loaded module contains this address)");
    }
    b.flush();
}

void logAddressOwner(uintptr_t fault) {
    const uint32_t count = g_sharedModCount.load(std::memory_order_acquire);
    const uint32_t limit = count < kMaxMods ? count : kMaxMods;
    for (uint32_t i = 0; i < limit; ++i) {
        const SharedModInfo& info = g_sharedMods[i];
        const uintptr_t usableStart = info.usableStart.load(std::memory_order_acquire);
        const uintptr_t usableEnd = info.usableEnd.load(std::memory_order_acquire);
        if (usableStart != 0 && fault >= usableStart && fault < usableEnd) {
            Buf b;
            b.str("FAULT ADDRESS IS INSIDE THE SUBHEAP OF MOD '");
            b.str(info.name);
            b.str("' at offset ");
            b.hex(fault - usableStart);
            b.flush();
            return;
        }
        const uintptr_t mapStart = info.mapStart.load(std::memory_order_acquire);
        const uintptr_t mapEnd = info.mapEnd.load(std::memory_order_acquire);
        if (mapStart != 0 && fault >= mapStart && fault < mapEnd) {
            Buf b;
            b.str("FAULT ADDRESS IS IN A GUARD PAGE OF MOD '");
            b.str(info.name);
            b.str("' (write past the end of its subheap)");
            b.flush();
            return;
        }
    }
}

// Walks the arm64 frame-pointer chain from the faulting context.
// Frames compiled without a frame pointer are skipped; every address is
// still resolved to a module offset so the symbolizer can name the line.
void logBacktrace(uint64_t framePointer, uintptr_t stackPointer) {
#if defined(__aarch64__)
    const uintptr_t stackLow = stackPointer;
    uintptr_t fp = static_cast<uintptr_t>(framePointer);
    for (int i = 0; i < static_cast<int>(kMaxFrames); ++i) {
        if (fp == 0 || (fp & 7) != 0) break;
        if (fp < stackLow || fp > stackLow + (8ull << 20)) break;
        uintptr_t words[2] = {0, 0};
        const unsigned char* src = reinterpret_cast<const unsigned char*>(fp);
        unsigned char* dst = reinterpret_cast<unsigned char*>(words);
        for (size_t k = 0; k < 16; ++k) dst[k] = src[k];
        const uintptr_t nextFp = words[0];
        const uintptr_t ret = words[1];
        if (ret == 0) break;
        Buf b;
        b.str("frame ");
        b.dec(static_cast<uint64_t>(i));
        b.str(": ");
        b.hex(ret >= 4 ? ret - 4 : 0);
        char name[kPathMax];
        uintptr_t base = 0;
        if (findModule(ret >= 4 ? ret - 4 : 0, name, sizeof(name), &base)) {
            b.str(" in ");
            b.str(name);
            b.str(" +");
            b.hex((ret >= 4 ? ret - 4 : 0) - base);
        } else {
            b.str(" (not in a loaded module)");
        }
        b.flush();
        if (nextFp <= fp) break;
        fp = nextFp;
    }
#else
    (void)framePointer;
    (void)stackPointer;
#endif
}

void signalHandler(int sig, siginfo_t* si, void* uctx) {
    if (g_inHandler.exchange(true, std::memory_order_relaxed)) {
        // Fault inside the handler itself. Let the default action end the process.
        signal(sig, SIG_DFL);
        return;
    }

    auto* uc = static_cast<ucontext_t*>(uctx);
    const uintptr_t fault = reinterpret_cast<uintptr_t>(si ? si->si_addr : nullptr);
    uintptr_t pc = 0;
    uintptr_t sp = 0;
    uintptr_t lr = 0;
    uint64_t regs[31] = {};
#if defined(__aarch64__)
    if (uc) {
        pc = static_cast<uintptr_t>(uc->uc_mcontext.pc);
        sp = static_cast<uintptr_t>(uc->uc_mcontext.sp);
        for (int i = 0; i < 31; ++i) regs[i] = static_cast<uint64_t>(uc->uc_mcontext.regs[i]);
        lr = static_cast<uintptr_t>(regs[30]);
    }
#endif

    {
        Buf b;
        b.str("==== MemoryWatchdog crash ==== signal ");
        b.str(signalName(sig));
        b.str(" (");
        b.dec(static_cast<uint64_t>(sig));
        b.str(")");
        b.flush();
    }
    {
        Buf b;
        b.str("fault address: ");
        b.hex(fault);
        if (fault < 4096) {
            b.str("  NEAR-NULL DEREFERENCE (offset ");
            b.hex(fault);
            b.str(")");
        }
        b.flush();
    }
    logAddressOwner(fault);
    logAddressLine("pc", pc);
    logAddressLine("lr", lr);
    {
        Buf b;
        b.str("sp=");
        b.hex(sp);
        b.str(" pc=");
        b.hex(pc);
        b.str(" lr=");
        b.hex(lr);
        b.flush();
    }
    logBacktrace(regs[29], sp);
#if defined(__aarch64__)
    for (int row = 0; row < 4; ++row) {
        Buf b;
        for (int col = 0; col < 8; ++col) {
            const int idx = row * 8 + col;
            if (idx > 30) break;
            if (col != 0) b.ch(' ');
            b.str("x");
            b.dec(static_cast<uint64_t>(idx));
            b.ch('=');
            b.hex(regs[idx]);
        }
        if (b.len > 0) b.flush();
    }
#endif
    {
        Buf b;
        b.str("==== end MemoryWatchdog crash report ====");
        b.flush();
    }

    // Re-raise with the default action so the process still ends with the
    // right signal and the tombstone is generated normally.
    struct sigaction sa{};
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    sigaction(sig, &sa, nullptr);
    raise(sig);
}

}  // namespace

void refreshModuleTable() {
    const uint32_t seq = g_moduleSeq.load(std::memory_order_relaxed);
    g_moduleSeq.store(seq + 1, std::memory_order_release);  // odd: writer active
    g_moduleCount.store(0, std::memory_order_relaxed);
    dl_iterate_phdr(collectModule, nullptr);
    g_moduleSeq.store(seq + 2, std::memory_order_release);  // even: stable
}

void install() {
    openReportFile();

    static char altStack[64 * 1024];
    stack_t ss{};
    ss.ss_sp = altStack;
    ss.ss_size = sizeof(altStack);
    ss.ss_flags = 0;
    sigaltstack(&ss, nullptr);

    struct sigaction sa{};
    sa.sa_sigaction = signalHandler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGFPE, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);
}

}  // namespace MemoryWatchdog::crash
