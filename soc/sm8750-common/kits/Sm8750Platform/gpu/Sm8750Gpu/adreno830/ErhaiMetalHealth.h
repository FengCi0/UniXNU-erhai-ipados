// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared by the private iOS build of the Metal plugin and the Erhai BootLog.
// Method 18 already transports 30 words. These are counters only. Never use
// a note to affect device state, index an allocation or select a process.
#pragma once
#include <stdint.h>
#include <string.h>

namespace erhai_health {
enum Role : unsigned { Other, Compositor, Home, Icons, Widget, Chrono, Settings, Roles };
inline Role role(const char *name) {
    if (!name) return Other;
    if (!strcmp(name,"backboardd")) return Compositor;
    if (!strcmp(name,"SpringBoard")) return Home;
    if (!strcmp(name,"iconservicesagent")) return Icons;
    if (!strcmp(name,"WidgetRenderer_Default")) return Widget;
    if (!strcmp(name,"chronod")) return Chrono;
    if (!strcmp(name,"Preferences")) return Settings;
    return Other;
}
inline bool snapshot(Role r) { return r == Widget || r == Icons || r == Chrono; }
// Keep the GL/Metal compositor and other apps on their normal allocation
// policy. Large surfaces, video planes and partially covered surfaces stay
// on the established path, too.
inline bool publishThroughShadow(Role r, uint64_t width, uint64_t height,
                                 uint64_t pitch, bool fullColor) {
    return (snapshot(r) || (r == Settings && width <= 128 && height <= 128)) &&
           fullColor && width && height && width <= 1536 && height <= 1536 &&
           pitch >= 4 * width && pitch <= 8192 && pitch * height <= 4u * 1024 * 1024;
}
// Only the compositor and home screen keep large animation targets across
// short app switches. No changes to pool caps, eligibility or pressure trim.
inline bool animationTarget(Role role, uint64_t bytes) {
    return (role==Compositor || role==Home) && bytes>=(4ULL<<20) && bytes<=(96ULL<<20);
}
inline uint64_t textureIdleNs(Role role, uint64_t bytes) {
    return animationTarget(role,bytes) ? 6000000000ULL : 1500000000ULL;
}
enum Counter : unsigned {
    Queries, DiskHit, FirstHit, SeedHit, OtherHit, Cold, Compiled, CompileUs,
    MaxCompileUs, Wrote, WriteError, NoCache, Temporary, FailedCompile,
    Reads, ReadFailed, Waited, WaitFailed, BlitSync, Shadow, Published,
    SmallReads, ZeroAlpha, White, LinearColor, Staged, LargeHit, LargeMiss, LargeTrim, Count
};
constexpr uint32_t Tag = 0x45523501;
static_assert(Count + 1 <= 30, "ABI Note");
inline unsigned classifyIcon(const uint8_t *p, uint64_t pitch, uint64_t n) {
    // Only a successful 56 x 56 four-channel copy. Ignore the row padding.
    if (!p || pitch < 224 || pitch > 8192 || n < 55 * pitch + 224) return 0;
    bool transparent=true,white=true;
    for (unsigned y=0; y<56; ++y) {
        for (unsigned x=0; x<56; ++x) {
            const auto *q=p+y*pitch+4*x;
            transparent &= q[3]==0;
            white &= (q[0]&q[1]&q[2]&q[3])==255;
            if (!transparent && !white) return 0;
        }
    }
    return transparent ? 1u : 2u;
}

#ifndef ERHAI_METAL_PLUGIN
struct Snapshot {
    uint32_t pid, value[Count], gate;
    bool accept(uint32_t owner, uint32_t kind, uint32_t count, const uint32_t *words) {
        if (!owner || kind!=2 || count!=Count+1 || !words || words[0]!=Tag) return false;
        if (__atomic_exchange_n(&gate,1u,__ATOMIC_ACQUIRE)) return false;
        for (unsigned i=0;i<Count;++i) value[i]=words[i+1];
        pid=owner;
        __atomic_store_n(&gate,0u,__ATOMIC_RELEASE);
        return true;
    }
    uint32_t copy(uint32_t *dst) {
        if (__atomic_exchange_n(&gate,1u,__ATOMIC_ACQUIRE)) return 0;
        const auto owner=pid;
        if (owner) memcpy(dst,value,sizeof value);
        __atomic_store_n(&gate,0u,__ATOMIC_RELEASE);
        return owner;
    }
};
extern Snapshot reports[Roles];
#else
static inline Role current() {
    static const Role r=role(getprogname());
    return r;
}
static uint32_t counts[Count], changed;
static uint64_t nextReport;
static inline uint64_t now() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static inline void add(Counter c,uint32_t by=1) {
    if (current()==Other) return;
    __atomic_fetch_add(&counts[c],by,__ATOMIC_RELAXED);
    __atomic_store_n(&changed,1u,__ATOMIC_RELEASE);
}
static inline void compileTime(uint64_t start) {
    const uint64_t elapsed=(now()-start)/1000;
    const uint32_t us=elapsed>UINT32_MAX ? UINT32_MAX : uint32_t(elapsed);
    uint32_t prev=__atomic_load_n(&counts[MaxCompileUs],__ATOMIC_RELAXED);
    while (prev<us && !__atomic_compare_exchange_n(&counts[MaxCompileUs],&prev,us,true,
                                                   __ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
    add(CompileUs,us);
    add(Compiled);
}
static inline void icon(const void *dst,uint64_t pitch) {
    if (current()!=Icons && current()!=Settings) return;
    add(SmallReads);
    const unsigned type=classifyIcon(static_cast<const uint8_t *>(dst),pitch,55*pitch+224);
    if (type==1) add(ZeroAlpha);
    if (type==2) add(White);
}
struct Readback {
    bool copied=false;
    Readback() { add(Reads); }
    ~Readback() { if (!copied) add(ReadFailed); }
};
// Piggyback at most ten small snapshots per second on an existing, authenticated
// connection. No allocation, worker, IOServiceOpen, process names or pixel data.
extern "C" int erhai_metal_note(uint32_t *out);
extern "C" int erhai_metal_note(uint32_t *out) {
    if (!__atomic_load_n(&changed,__ATOMIC_ACQUIRE)) return 0;
    uint64_t next=__atomic_load_n(&nextReport,__ATOMIC_RELAXED);
    const auto t=now();
    if (t<next || !__atomic_compare_exchange_n(&nextReport,&next,t+100000000ULL,false,
                                                __ATOMIC_RELAXED,__ATOMIC_RELAXED)) return 0;
    __atomic_store_n(&changed,0u,__ATOMIC_RELEASE);
    out[0]=2;out[1]=Count+1;out[2]=Tag;
    for (unsigned i=0;i<Count;++i) out[i+3]=__atomic_load_n(&counts[i],__ATOMIC_RELAXED);
    return 1;
}
#endif
}
