#include "internal.hpp"
#include "main.hpp"

#include <android/log.h>
#include <fmt/format.h>

#include <chrono>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <linux/futex.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace MemoryWatchdog::heap {
namespace {

constexpr size_t kSubheapReserve = 4096ull * 1024 * 1024;            // virtual space per mod
constexpr size_t kSongCoreReserve = 32768ull * 1024 * 1024;          // songcore gets 32 GiB virtual
constexpr size_t kSongCoreSoftLimit = 16384ull * 1024 * 1024;        // 16 GiB
constexpr size_t kSongCoreHardLimit = 28672ull * 1024 * 1024;        // 28 GiB
constexpr size_t kReserveMargin = 64ull * 1024;
constexpr size_t kHeaderSize = 64;
constexpr size_t kRedzoneSize = 32;
constexpr size_t kMinPayload = 32;
constexpr size_t kMinBlockSize = kHeaderSize + kMinPayload + kRedzoneSize;
constexpr uint64_t kBlockMagic = 0x5741544348444241ull;  // "WATCHDBA"
constexpr uint32_t kStateFree = 0;
constexpr uint32_t kStateLive = 1;
constexpr uint32_t kStateQuarantine = 2;
constexpr unsigned char kRedzoneByte = 0x5A;

constexpr size_t kQuarantineMaxBytes = 2ull * 1024 * 1024;

// Small spin lock for per-mod heaps. Critical sections are short and many
// threads (for example SongCore's loader) hit the same mod heap at once, so a
// futex-based mutex costs more in sleep/wakeups than it saves.
// Per-mod heap lock. Use the system mutex: it is well tested and sleeps
// waiting threads, so loader threads do not burn CPU that the UI needs.
using RegionLock = std::mutex;
constexpr size_t kQuarantineMaxBlocks = 8192;
constexpr size_t kDefaultSoftLimit = 1024ull * 1024 * 1024;
constexpr size_t kDefaultHardLimit = 3072ull * 1024 * 1024;
constexpr size_t kMinLimit = 64ull * 1024;
constexpr size_t kMaxLimit = kSubheapReserve - kReserveMargin;
constexpr size_t kDenyLogIntervalMs = 2000;
constexpr size_t kCommitChunk = 16ull * 1024 * 1024;  // commit subheap pages in 16 MiB steps
constexpr uint32_t kBinCount = 32;  // power-of-two size classes, one pointer per bin

inline uint32_t binFor(size_t size) {
    if (size == 0) return 0;
    const uint32_t bit = 63u - static_cast<uint32_t>(__builtin_clzll(static_cast<unsigned long long>(size)));
    return bit < kBinCount ? bit : kBinCount - 1;
}

// Suspicion tuning.
constexpr size_t kGrowthThresholdPerTick = 256ull * 1024;  // bytes in one 1s tick
constexpr size_t kPeerGrowthThreshold = 64ull * 1024;
constexpr uint32_t kGrowthStreakForSuspect = 3;
constexpr uint32_t kCalmTicksToClear = 5;

struct BlockHeader {
    uint64_t magic;
    uint64_t requested;   // requested payload bytes
    uint64_t blockSize;   // header + payload + redzone, 16-byte aligned
    uint32_t owner;
    uint32_t state;
    uint64_t sequence;
    uint64_t reserved[3];  // reserved[0] = corruption already reported
};
static_assert(sizeof(BlockHeader) == kHeaderSize);

struct Region {
    bool active = false;
    uint32_t id = 0;
    char name[64]{};
    void* mapBase = nullptr;
    size_t mapLength = 0;
    uintptr_t usableBase = 0;
    size_t usableSize = 0;
    uintptr_t committedEnd = 0;
    uintptr_t usedEnd = 0;
    BlockHeader* freeBins[kBinCount] = {};
    size_t currentBytes = 0;
    size_t peakBytes = 0;
    size_t softLimit = kDefaultSoftLimit;
    size_t hardLimit = kDefaultHardLimit;
    uint64_t totalAllocs = 0;
    uint64_t totalFrees = 0;
    uint64_t deniedAllocs = 0;
    uint64_t sequence = 0;
    bool suspect = false;
    size_t lastSampleBytes = 0;
    uint32_t growthStreak = 0;
    uint32_t calmTicks = 0;
    int64_t lastDenyLogMs = 0;
};

struct QuarantineEntry {
    BlockHeader* block;
    uint32_t owner;
    uint64_t blockSize;
};

enum class EventKind { Register, Info, Error, Deny, Suspect, Cleared, Corrupt, DoubleFree, InvalidFree, UseAfterFree };

struct Event {
    EventKind kind;
    char name[64];
    uint64_t a, b, c;
};

struct EventSink {
    Event items[8];
    size_t count = 0;

    void add(EventKind kind, const char* name, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0) {
        if (count >= 8) return;
        Event& e = items[count++];
        e.kind = kind;
        std::memset(e.name, 0, sizeof(e.name));
        if (name) {
            size_t i = 0;
            while (name[i] && i + 1 < sizeof(e.name)) {
                e.name[i] = name[i];
                ++i;
            }
        }
        e.a = a;
        e.b = b;
        e.c = c;
    }
};

Region g_regions[kMaxMods];
uint32_t g_regionCount = 0;
std::recursive_mutex g_mutex;
std::mutex g_logMutex;
// Each mod has its own lock, so mods (for example SongCore's 8 loader threads)
// do not serialize on one global lock.
RegionLock g_regionLocks[kMaxMods];
constexpr size_t kQuarantineSlots = kQuarantineMaxBlocks + 1;  // one spare slot so a push never overwrites the head
QuarantineEntry g_quarantine[kMaxMods][kQuarantineSlots];
size_t g_quarantineHead[kMaxMods] = {};
size_t g_quarantineCount[kMaxMods] = {};
size_t g_quarantineBytes[kMaxMods] = {};
int g_eventLogFd = -1;
size_t g_defaultSoftLimit = kDefaultSoftLimit;

size_t g_defaultHardLimit = kDefaultHardLimit;

bool equalsIgnoreCase(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        char ca = *a++;
        char cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return *a == *b;
}

int64_t nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

BlockHeader* payloadToHeader(void* ptr) {
    return reinterpret_cast<BlockHeader*>(static_cast<char*>(ptr) - kHeaderSize);
}

void* headerToPayload(BlockHeader* block) {
    return reinterpret_cast<char*>(block) + kHeaderSize;
}

BlockHeader* nextOf(BlockHeader* block) {
    BlockHeader* next = nullptr;
    std::memcpy(&next, headerToPayload(block), sizeof(next));
    return next;
}

void setNext(BlockHeader* block, BlockHeader* next) {
    std::memcpy(headerToPayload(block), &next, sizeof(next));
}

bool redzoneOk(const BlockHeader* block) {
    const unsigned char* start = reinterpret_cast<const unsigned char*>(block) + kHeaderSize + block->requested;
    const unsigned char* end = reinterpret_cast<const unsigned char*>(block) + block->blockSize;
    for (const unsigned char* p = start; p < end; ++p) {
        if (*p != kRedzoneByte) return false;
    }
    return true;
}

void fillRedzone(BlockHeader* block) {
    std::memset(reinterpret_cast<unsigned char*>(block) + kHeaderSize + block->requested, kRedzoneByte,
                block->blockSize - kHeaderSize - block->requested);
}

Region* resolveLocked(watchdog_handle handle) {
    if (!handle) return nullptr;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(handle);
    const uintptr_t begin = reinterpret_cast<uintptr_t>(&g_regions[0]);
    const uintptr_t end = reinterpret_cast<uintptr_t>(&g_regions[kMaxMods]);
    if (addr < begin || addr >= end) return nullptr;
    Region* region = reinterpret_cast<Region*>(handle);
    if (!region->active) return nullptr;
    return region;
}

BlockHeader* validLiveBlock(Region* region, void* ptr) {
    if (!ptr) return nullptr;
    const uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    if (p < region->usableBase + kHeaderSize || p >= region->usedEnd) return nullptr;
    BlockHeader* block = payloadToHeader(ptr);
    if (block->magic != kBlockMagic || block->owner != region->id || block->state != kStateLive) return nullptr;
    if (block->requested + kHeaderSize > block->blockSize) return nullptr;
    return block;
}

void quarantineRelease(Region* owner, EventSink& ev) {
    const uint32_t rid = owner->id;
    while (g_quarantineCount[rid] > 0 &&
           (g_quarantineBytes[rid] > kQuarantineMaxBytes || g_quarantineCount[rid] > kQuarantineMaxBlocks)) {
        const QuarantineEntry entry = g_quarantine[rid][g_quarantineHead[rid]];
        g_quarantineHead[rid] = (g_quarantineHead[rid] + 1) % kQuarantineSlots;
        --g_quarantineCount[rid];
        g_quarantineBytes[rid] = g_quarantineBytes[rid] > entry.blockSize ? g_quarantineBytes[rid] - entry.blockSize : 0;
        BlockHeader* block = entry.block;
        if (block->magic != kBlockMagic || block->state != kStateQuarantine) {
            ev.add(EventKind::Corrupt, owner->name, reinterpret_cast<uintptr_t>(block), 0, 0);
            continue;
        }
        if (!redzoneOk(block)) {
            if (!block->reserved[0]) {
                block->reserved[0] = 1;
                ev.add(EventKind::UseAfterFree, owner->name, reinterpret_cast<uintptr_t>(block), block->requested,
                       block->blockSize);
            }
            owner->suspect = true;
        }
        block->state = kStateFree;
        block->requested = 0;
        const uint32_t bin = binFor(block->blockSize);
        setNext(block, owner->freeBins[bin]);
        owner->freeBins[bin] = block;
    }
}

void* allocLocked(Region* region, size_t size, EventSink& ev) {
    if (size == 0) return nullptr;
    if (size > region->usableSize) {
        region->deniedAllocs++;
        ev.add(EventKind::Deny, region->name, size, region->currentBytes, region->hardLimit);
        return nullptr;
    }
    if (region->suspect && region->currentBytes + size > region->hardLimit) {
        region->deniedAllocs++;
        const int64_t now = nowMs();
        if (now - region->lastDenyLogMs >= kDenyLogIntervalMs) {
            region->lastDenyLogMs = now;
            ev.add(EventKind::Deny, region->name, size, region->currentBytes, region->hardLimit);
        }
        return nullptr;
    }

    size_t total = (kHeaderSize + size + kRedzoneSize + 15) & ~static_cast<size_t>(15);
    if (total < kMinBlockSize) total = kMinBlockSize;

    // Segregated power-of-two free lists: pick a block from the smallest bin
    // that can hold the request. A block in the first bin can still be smaller
    // than the request, so check its size; any higher bin always fits.
    BlockHeader* chosen = nullptr;
    const uint32_t firstBin = binFor(total);
    for (uint32_t bin = firstBin; bin < kBinCount && !chosen; ++bin) {
        BlockHeader* prev = nullptr;
        BlockHeader* candidate = region->freeBins[bin];
        // Higher bins always hold blocks larger than the request. The first
        // bin can hold smaller blocks; check only a few so a long free list
        // never turns one allocation into a long walk (that stalled the UI
        // while BSML built thousands of objects).
        int checks = 0;
        while (candidate && candidate->blockSize < total) {
            if (bin != firstBin || ++checks > 8) {
                candidate = nullptr;
                break;
            }
            prev = candidate;
            candidate = nextOf(candidate);
        }
        if (candidate) {
            BlockHeader* next = nextOf(candidate);
            if (prev) {
                setNext(prev, next);
            } else {
                region->freeBins[bin] = next;
            }
            chosen = candidate;
        }
    }

    BlockHeader* block = nullptr;
    if (chosen) {
        if (chosen->blockSize - total >= kMinBlockSize) {
            BlockHeader* rest = reinterpret_cast<BlockHeader*>(reinterpret_cast<char*>(chosen) + total);
            rest->magic = kBlockMagic;
            rest->requested = 0;
            rest->blockSize = chosen->blockSize - total;
            rest->owner = region->id;
            rest->state = kStateFree;
            rest->sequence = 0;
            rest->reserved[0] = rest->reserved[1] = rest->reserved[2] = 0;
            const uint32_t restBin = binFor(rest->blockSize);
            setNext(rest, region->freeBins[restBin]);
            region->freeBins[restBin] = rest;
            chosen->blockSize = total;
        }
        block = chosen;
    } else {
        // New blocks are placed right after the last block (usedEnd). Committed
        // pages can run ahead of usedEnd by up to kCommitChunk.
        const uintptr_t start = region->usedEnd;
        const uintptr_t end = start + total;
        const uintptr_t usableEnd = region->usableBase + region->usableSize;
        const uintptr_t neededCommit = (end + kPageSize - 1) & ~static_cast<uintptr_t>(kPageSize - 1);
        if (neededCommit > usableEnd) {
            region->deniedAllocs++;
            const int64_t now = nowMs();
            if (now - region->lastDenyLogMs >= kDenyLogIntervalMs) {
                region->lastDenyLogMs = now;
                ev.add(EventKind::Deny, region->name, size, region->currentBytes, region->hardLimit);
            }
            return nullptr;
        }
        if (neededCommit > region->committedEnd) {
            // Commit in larger steps to avoid one mprotect per page during big loads.
            uintptr_t newCommit = (region->committedEnd + kCommitChunk + kPageSize - 1) & ~static_cast<uintptr_t>(kPageSize - 1);
            if (newCommit > usableEnd) newCommit = usableEnd;
            if (newCommit < neededCommit) newCommit = neededCommit;
            if (mprotect(reinterpret_cast<void*>(region->committedEnd), newCommit - region->committedEnd,
                         PROT_READ | PROT_WRITE) != 0) {
                ev.add(EventKind::Error, region->name, 1, 0, 0);
                return nullptr;
            }
            region->committedEnd = newCommit;
        }
        block = reinterpret_cast<BlockHeader*>(start);
        block->blockSize = total;
        region->usedEnd = end;
    }

    block->magic = kBlockMagic;
    block->requested = size;
    block->owner = region->id;
    block->state = kStateLive;
    block->sequence = ++region->sequence;
    block->reserved[0] = block->reserved[1] = block->reserved[2] = 0;
    fillRedzone(block);

    region->currentBytes += size;
    if (region->currentBytes > region->peakBytes) region->peakBytes = region->currentBytes;
    region->totalAllocs++;
    return headerToPayload(block);
}

void freeLocked(Region* region, void* ptr, EventSink& ev) {
    if (!ptr) return;
    const uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    if (p < region->usableBase + kHeaderSize || p >= region->usedEnd) {
        ev.add(EventKind::InvalidFree, region->name, p, 0, 0);
        return;
    }
    BlockHeader* block = payloadToHeader(ptr);
    if (block->magic != kBlockMagic || block->owner != region->id) {
        ev.add(EventKind::InvalidFree, region->name, p, block->magic, block->owner);
        return;
    }
    if (block->state == kStateFree || block->state == kStateQuarantine) {
        ev.add(EventKind::DoubleFree, region->name, p, block->state, block->requested);
        return;
    }
    if (block->state != kStateLive || block->requested + kHeaderSize > block->blockSize) {
        ev.add(EventKind::InvalidFree, region->name, p, block->magic, block->state);
        return;
    }
    if (!redzoneOk(block)) {
        ev.add(EventKind::Corrupt, region->name, p, block->requested, 0);
        region->suspect = true;
    }

    const size_t requested = block->requested;
    block->state = kStateQuarantine;
    const uint32_t rid = region->id;
    const size_t tail = (g_quarantineHead[rid] + g_quarantineCount[rid]) % kQuarantineSlots;
    g_quarantine[rid][tail] = {block, rid, block->blockSize};
    ++g_quarantineCount[rid];
    g_quarantineBytes[rid] += block->blockSize;
    region->currentBytes = region->currentBytes > requested ? region->currentBytes - requested : 0;
    region->totalFrees++;
    quarantineRelease(region, ev);
}

void scanRegionLocked(Region* region, EventSink& ev) {
    uintptr_t p = region->usableBase;
    while (p + kHeaderSize <= region->usedEnd) {
        BlockHeader* block = reinterpret_cast<BlockHeader*>(p);
        if (block->magic != kBlockMagic) {
            if (!block->reserved[0]) {
                block->reserved[0] = 1;
                ev.add(EventKind::Corrupt, region->name, p, p - region->usableBase, 0);
            }
            return;
        }
        if (block->blockSize < kMinBlockSize || (block->blockSize & 15) != 0 || p + block->blockSize > region->committedEnd) {
            if (!block->reserved[0]) {
                block->reserved[0] = 1;
                ev.add(EventKind::Corrupt, region->name, p, p - region->usableBase, block->blockSize);
            }
            return;
        }
        if ((block->state == kStateLive || block->state == kStateQuarantine) && block->requested + kHeaderSize <= block->blockSize &&
            !redzoneOk(block)) {
            if (!block->reserved[0]) {
                block->reserved[0] = 1;
                ev.add(EventKind::Corrupt, region->name, reinterpret_cast<uintptr_t>(block) + kHeaderSize, block->requested,
                       block->state);
                region->suspect = true;
            }
        }
        p += block->blockSize;
    }
}

void emit(const Event& e) {
    std::string msg;
    int priority = ANDROID_LOG_INFO;
    switch (e.kind) {
    case EventKind::Register:
        msg = fmt::format("registered mod '{}' (subheap reserve {} MiB, soft limit {} MiB, hard limit {} MiB)", e.name,
                          e.c >> 20, e.a >> 20, e.b >> 20);
        break;
    case EventKind::Info:
        msg = fmt::format("[{}] event {}", e.name, e.a);
        break;
    case EventKind::Error:
        msg = fmt::format("[{}] internal heap error code {}", e.name, e.a);
        priority = ANDROID_LOG_ERROR;
        break;
    case EventKind::Deny:
        msg = fmt::format("[{}] allocation denied: requested {} bytes, current {} bytes, hard limit {} bytes (suspect mod)",
                          e.name, e.a, e.b, e.c);
        priority = ANDROID_LOG_WARN;
        break;
    case EventKind::Suspect:
        msg = fmt::format("[{}] marked suspect: grew {} bytes in one tick, current {} bytes, hard limit {} bytes", e.name,
                          e.a, e.b, e.c);
        priority = ANDROID_LOG_WARN;
        break;
    case EventKind::Cleared:
        msg = fmt::format("[{}] suspect flag cleared (current {} bytes)", e.name, e.a);
        break;
    case EventKind::Corrupt:
        msg = fmt::format("[{}] REDZONE CORRUPTION at 0x{:x}: requested {} bytes, state {} (overflow or out-of-bounds write)",
                          e.name, e.a, e.b, e.c);
        priority = ANDROID_LOG_ERROR;
        break;
    case EventKind::DoubleFree:
        msg = fmt::format("[{}] DOUBLE FREE or free of a non-live pointer at 0x{:x} (state {}, requested {} bytes)", e.name,
                          e.a, e.b, e.c);
        priority = ANDROID_LOG_ERROR;
        break;
    case EventKind::InvalidFree:
        msg = fmt::format("[{}] FREE OF A POINTER NOT FROM THIS SUBHEAP: 0x{:x} (block magic 0x{:x}, owner {})", e.name, e.a,
                          e.b, e.c);
        priority = ANDROID_LOG_ERROR;
        break;
    case EventKind::UseAfterFree:
        msg = fmt::format("[{}] WRITE-AFTER-FREE on quarantined block 0x{:x}: {} bytes requested, block {} bytes", e.name,
                          e.a, e.b, e.c);
        priority = ANDROID_LOG_ERROR;
        break;
    }
    if (msg.empty()) return;
    switch (priority) {
    case ANDROID_LOG_ERROR:
        logger.error("{}", msg);
        break;
    case ANDROID_LOG_WARN:
        logger.warn("{}", msg);
        break;
    default:
        logger.info("{}", msg);
        break;
    }
    __android_log_print(priority, "MemoryWatchdog", "%s", msg.c_str());
    {
        std::lock_guard<std::mutex> lock(g_logMutex);
        if (g_eventLogFd >= 0) {
            std::string line = msg;
            line.push_back('\n');
            logfile::writeLine(g_eventLogFd, line.data(), line.size());
        }
    }
}

void emitAll(const EventSink& sink) {
    for (size_t i = 0; i < sink.count; ++i) emit(sink.items[i]);
}

}  // namespace

void init() {
    g_eventLogFd = logfile::openAppend("events.log");
    logger.info("heap ready: per-mod subheaps, redzones, quarantine, leak tracking (opt-in API)");
}

watchdog_handle registerMod(const char* name) {
    if (!name || !name[0]) return nullptr;
    char clean[64];
    size_t len = 0;
    while (name[len] && len + 1 < sizeof(clean)) {
        clean[len] = name[len];
        ++len;
    }
    clean[len] = 0;

    EventSink ev;
    watchdog_handle result = nullptr;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        for (uint32_t i = 0; i < g_regionCount; ++i) {
            if (g_regions[i].active && std::strcmp(g_regions[i].name, clean) == 0) {
                return reinterpret_cast<watchdog_handle>(&g_regions[i]);
            }
        }
        if (g_regionCount >= kMaxMods) {
            ev.add(EventKind::Error, clean, 2, 0, 0);
        } else {
            const bool songCore = equalsIgnoreCase(clean, "songcore");
            const size_t reserve = songCore ? kSongCoreReserve : kSubheapReserve;
            const size_t mapLength = reserve + 2 * kPageSize;
            void* map = mmap(nullptr, mapLength, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (map == MAP_FAILED) {
                ev.add(EventKind::Error, clean, 3, 0, 0);
            } else {
                Region& region = g_regions[g_regionCount];
                std::memset(&region, 0, sizeof(region));
                region.active = true;
                region.id = g_regionCount;
                std::memcpy(region.name, clean, len + 1);
                region.mapBase = map;
                region.mapLength = mapLength;
                region.usableBase = reinterpret_cast<uintptr_t>(map) + kPageSize;
                region.usableSize = reserve;
                region.committedEnd = region.usableBase;
                region.usedEnd = region.usableBase;
                region.softLimit = songCore ? kSongCoreSoftLimit : g_defaultSoftLimit;
                region.hardLimit = songCore ? kSongCoreHardLimit : g_defaultHardLimit;

                SharedModInfo& shared = g_sharedMods[region.id];
                std::memcpy(shared.name, clean, len + 1);
                shared.usableStart.store(region.usableBase, std::memory_order_release);
                shared.usableEnd.store(region.usableBase + region.usableSize, std::memory_order_release);
                shared.mapStart.store(reinterpret_cast<uintptr_t>(map), std::memory_order_release);
                shared.mapEnd.store(reinterpret_cast<uintptr_t>(map) + mapLength, std::memory_order_release);
                g_regionCount++;
                g_sharedModCount.store(g_regionCount, std::memory_order_release);

                ev.add(EventKind::Register, region.name, region.softLimit, region.hardLimit, reserve);
                result = reinterpret_cast<watchdog_handle>(&region);
            }
        }
    }
    emitAll(ev);
    return result;
}

void* alloc(watchdog_handle handle, size_t size) {
    EventSink ev;
    void* out = nullptr;
    Region* region = resolveLocked(handle);
    if (region) {
        std::lock_guard<RegionLock> lock(g_regionLocks[region->id]);
        out = allocLocked(region, size, ev);
    }
    emitAll(ev);
    return out;
}

void* realloc(watchdog_handle handle, void* ptr, size_t size) {
    EventSink ev;
    void* out = nullptr;
    Region* region = resolveLocked(handle);
    if (region) {
        std::lock_guard<RegionLock> lock(g_regionLocks[region->id]);
        if (!ptr) {
            out = allocLocked(region, size, ev);
        } else if (size == 0) {
            freeLocked(region, ptr, ev);
            out = nullptr;
        } else {
            BlockHeader* block = validLiveBlock(region, ptr);
            if (!block) {
                ev.add(EventKind::InvalidFree, region->name, reinterpret_cast<uintptr_t>(ptr), 0, 0);
            } else if (size <= block->requested) {
                const size_t oldRequested = block->requested;
                block->requested = size;
                std::memset(reinterpret_cast<unsigned char*>(block) + kHeaderSize + size, kRedzoneByte,
                            oldRequested - size);
                region->currentBytes = region->currentBytes > oldRequested - size
                                           ? region->currentBytes - (oldRequested - size)
                                           : 0;
                out = ptr;
            } else {
                void* next = allocLocked(region, size, ev);
                if (next) {
                    std::memcpy(next, ptr, block->requested);
                    freeLocked(region, ptr, ev);
                }
                out = next;
            }
        }
    }
    emitAll(ev);
    return out;
}

void free(watchdog_handle handle, void* ptr) {
    EventSink ev;
    Region* region = resolveLocked(handle);
    if (region) {
        std::lock_guard<RegionLock> lock(g_regionLocks[region->id]);
        freeLocked(region, ptr, ev);
    } else if (ptr) {
        ev.add(EventKind::InvalidFree, "unknown", reinterpret_cast<uintptr_t>(ptr), 0, 0);
    }
    emitAll(ev);
}

int setLimits(watchdog_handle handle, size_t softBytes, size_t hardBytes) {
    EventSink ev;
    int result = 0;
    {
        Region* region = resolveLocked(handle);
        if (region) {
            std::lock_guard<RegionLock> lock(g_regionLocks[region->id]);
            size_t soft = softBytes ? softBytes : region->softLimit;
            size_t hard = hardBytes ? hardBytes : region->hardLimit;
            const size_t regionMax = region->usableSize > kReserveMargin ? region->usableSize - kReserveMargin : kMinLimit;
            if (soft < kMinLimit) soft = kMinLimit;
            if (soft > regionMax) soft = regionMax;
            if (hard < soft) hard = soft;
            if (hard > regionMax) hard = regionMax;
            region->softLimit = soft;
            region->hardLimit = hard;
            result = 1;
        }
    }
    emitAll(ev);
    return result;
}

int getStats(watchdog_handle handle, watchdog_stats* out) {
    if (!out) return 0;
    Region* region = resolveLocked(handle);
    if (!region) return 0;
    std::lock_guard<RegionLock> lock(g_regionLocks[region->id]);
    out->current_bytes = region->currentBytes;
    out->peak_bytes = region->peakBytes;
    out->soft_limit_bytes = region->softLimit;
    out->hard_limit_bytes = region->hardLimit;
    out->total_allocs = region->totalAllocs;
    out->total_frees = region->totalFrees;
    out->denied_allocs = region->deniedAllocs;
    out->suspect = region->suspect ? 1 : 0;
    return 1;
}

watchdog_handle ownerHandle(const void* ptr) {
    if (!ptr) return nullptr;
    // Android heap pointers carry a top-byte tag; subheap addresses do not.
    const uintptr_t p = reinterpret_cast<uintptr_t>(ptr) & 0x00FFFFFFFFFFFFFFull;
    // Lock-free range check: subheap ranges are published with release/acquire
    // ordering before g_sharedModCount is increased. This runs on every free,
    // so it must not take the global heap lock.
    const uint32_t count = g_sharedModCount.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < count && i < kMaxMods; ++i) {
        const uintptr_t start = g_sharedMods[i].usableStart.load(std::memory_order_relaxed);
        const uintptr_t end = g_sharedMods[i].usableEnd.load(std::memory_order_relaxed);
        if (start && p >= start && p < end) {
            return reinterpret_cast<watchdog_handle>(&g_regions[i]);
        }
    }
    return nullptr;
}

void debugPointerInfo(const void* ptr, char* out, size_t outCap) {
    if (!out || outCap == 0) return;
    const uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    int n = snprintf(out, outCap, "ptr=0x%llx count=%u:", (unsigned long long)p, g_regionCount);
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    for (uint32_t i = 0; i < g_regionCount && n > 0 && static_cast<size_t>(n) < outCap; ++i) {
        Region& r = g_regions[i];
        if (!r.active) continue;
        n += snprintf(out + n, outCap - n, " %s[0x%llx-0x%llx map%llx-%llx]", r.name,
                      (unsigned long long)r.usableBase, (unsigned long long)(r.usableBase + r.usableSize),
                      (unsigned long long)reinterpret_cast<uintptr_t>(r.mapBase),
                      (unsigned long long)(reinterpret_cast<uintptr_t>(r.mapBase) + r.mapLength));
    }
}

int ownerOf(const void* ptr, char* outName, size_t outSize) {
    if (!ptr) return 0;
    const uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    for (uint32_t i = 0; i < g_regionCount; ++i) {
        Region& region = g_regions[i];
        if (!region.active) continue;
        if (p >= region.usableBase && p < region.usableBase + region.usableSize) {
            if (outName && outSize > 0) {
                size_t i2 = 0;
                while (region.name[i2] && i2 + 1 < outSize) {
                    outName[i2] = region.name[i2];
                    ++i2;
                }
                outName[i2] = 0;
            }
            return 1;
        }
    }
    return 0;
}

size_t getDefaultSoftLimit() {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    return g_defaultSoftLimit;
}

size_t getDefaultHardLimit() {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    return g_defaultHardLimit;
}

void setDefaultLimits(size_t softBytes, size_t hardBytes) {
    size_t soft = softBytes ? softBytes : 0;
    size_t hard = hardBytes ? hardBytes : 0;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        soft = soft ? soft : g_defaultSoftLimit;
        hard = hard ? hard : g_defaultHardLimit;
        if (soft < kMinLimit) soft = kMinLimit;
        if (soft > kMaxLimit) soft = kMaxLimit;
        if (hard < soft) hard = soft;
        if (hard > kMaxLimit) hard = kMaxLimit;
        g_defaultSoftLimit = soft;
        g_defaultHardLimit = hard;
        // Apply the new limits to mods that are already registered. SongCore
        // keeps its own large limits.
        for (uint32_t i = 0; i < g_regionCount; ++i) {
            Region& region = g_regions[i];
            if (!region.active) continue;
            if (equalsIgnoreCase(region.name, "songcore")) continue;
            std::lock_guard<RegionLock> lock(g_regionLocks[region.id]);
            region.softLimit = soft;
            region.hardLimit = hard;
        }
    }
    logger.info("limits set: soft {} MiB, hard {} MiB", soft >> 20, hard >> 20);
}

void listMods(std::vector<ModSnapshot>& out) {
    out.clear();
    // Copy the stats to the stack while holding the locks, then build the
    // vector after unlocking. No allocation happens under a heap lock.
    ModSnapshot local[kMaxMods];
    uint32_t count = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        for (uint32_t i = 0; i < g_regionCount && count < kMaxMods; ++i) {
            Region& region = g_regions[i];
            if (!region.active) continue;
            std::lock_guard<RegionLock> regionLock(g_regionLocks[region.id]);
            ModSnapshot& snap = local[count++];
            std::memset(&snap, 0, sizeof(snap));
            std::memcpy(snap.name, region.name, sizeof(snap.name));
            snap.name[sizeof(snap.name) - 1] = 0;
            snap.stats.current_bytes = region.currentBytes;
            snap.stats.peak_bytes = region.peakBytes;
            snap.stats.soft_limit_bytes = region.softLimit;
            snap.stats.hard_limit_bytes = region.hardLimit;
            snap.stats.total_allocs = region.totalAllocs;
            snap.stats.total_frees = region.totalFrees;
            snap.stats.denied_allocs = region.deniedAllocs;
            snap.stats.suspect = region.suspect ? 1 : 0;
        }
    }
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) out.push_back(local[i]);
}

void tick() {
    EventSink ev;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        size_t delta[kMaxMods] = {};
        for (uint32_t i = 0; i < g_regionCount; ++i) {
            Region& region = g_regions[i];
            if (!region.active) continue;
            std::lock_guard<RegionLock> regionLock(g_regionLocks[region.id]);
            delta[i] = region.currentBytes >= region.lastSampleBytes ? region.currentBytes - region.lastSampleBytes : 0;
        }
        for (uint32_t i = 0; i < g_regionCount; ++i) {
            Region& region = g_regions[i];
            if (!region.active) continue;
            const size_t own = delta[i];
            size_t peerMax = 0;
            for (uint32_t j = 0; j < g_regionCount; ++j) {
                if (j == i || !g_regions[j].active) continue;
                if (delta[j] > peerMax) peerMax = delta[j];
            }
            std::lock_guard<RegionLock> regionLock(g_regionLocks[region.id]);
            const bool abnormal = own >= kGrowthThresholdPerTick && own > 4 * peerMax;
            if (abnormal) {
                region.growthStreak++;
            } else {
                region.growthStreak = 0;
            }
            if (own < kPeerGrowthThreshold) {
                region.calmTicks++;
            } else {
                region.calmTicks = 0;
            }
            if (!region.suspect) {
                if (region.growthStreak >= kGrowthStreakForSuspect || region.currentBytes > region.softLimit) {
                    region.suspect = true;
                    ev.add(EventKind::Suspect, region.name, own, region.currentBytes, region.hardLimit);
                }
            } else if (region.currentBytes <= region.softLimit * 3 / 4 && region.growthStreak == 0 &&
                       region.calmTicks >= kCalmTicksToClear) {
                region.suspect = false;
                ev.add(EventKind::Cleared, region.name, region.currentBytes, 0, 0);
            }
            region.lastSampleBytes = region.currentBytes;
        }
    }
    emitAll(ev);
}

}  // namespace MemoryWatchdog::heap
