// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

struct ErhaiMetalIdentity {
    bool backboard, platform, match;
    const char *identifier; // borrowed only until lookup copies the label
};

struct ErhaiMetalOpen {
    uint32_t driver, mac, resolver, user, result;
    void verdict(uint32_t state, uint32_t macf, uint32_t policy) {
        __atomic_store_n(&mac, macf, __ATOMIC_RELAXED);
        __atomic_store_n(&resolver, policy, __ATOMIC_RELAXED);
        __atomic_store_n(&driver, state, __ATOMIC_RELEASE);
    }
    void returned(uint32_t state, uint32_t kr) {
        __atomic_store_n(&result, kr, __ATOMIC_RELAXED);
        __atomic_store_n(&user, state, __ATOMIC_RELEASE);
    }
};

// One diagnostic row per process. Never used for authorization or dispatch.
// Keep the first error even if a later method succeeds or the client closes.
struct ErhaiMetalRow {
    uint32_t pid, published, renderer;
    char name[17];
    uint32_t backboard, platform, match, rendererAccess;
    char identifier[33];
    ErhaiMetalOpen gpu, handoff;
    uint32_t stage, opens, closes, calls, selector, pending;
    uint32_t methods, afterMap, cpuMap, statusMap, priorityHint, queueMode;
    uint64_t failure, ioError, handoffError;

    static uint32_t read(const uint32_t &v) { return __atomic_load_n(&v, __ATOMIC_RELAXED); }
    static void increment(uint32_t &v) { __atomic_fetch_add(&v, 1u, __ATOMIC_RELAXED); }
    static void first(uint64_t &target, uint32_t where, uint32_t status) {
        uint64_t empty = 0;
        __atomic_compare_exchange_n(&target, &empty, (uint64_t(where) << 32) | status,
                                    false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    }
    void fail(uint32_t where, uint32_t status) {
        if (where == 0x100) gpu.returned(status ? 3 : 4, status);
        if (where == 0x301) handoff.returned(status ? 3 : 4, status);
        if (where >= 0x300 && where < 0x400) first(handoffError, where, status);
        if (where == 0x501) __atomic_store_n(&statusMap, 2u, __ATOMIC_RELAXED);
        if (where == 0x502) __atomic_store_n(&cpuMap, 2u, __ATOMIC_RELAXED);
        if ((where >= 0x100 && where < 0x200) || where == 0x501 || where == 0x502)
            first(ioError, where, status);
        first(failure, where, status);
    }
    void method(uint32_t number, uint32_t status, uint32_t inputBytes=0) {
        increment(calls);
        if (number < 32) __atomic_fetch_or(&methods, 1u << number, __ATOMIC_RELAXED);
        __atomic_store_n(&selector, number, __ATOMIC_RELAXED);
        // 17 is also the 16-byte DisplayHold call. Only the optional 8-byte
        // SetPriority hint is expected to be unsupported on a single FIFO.
        if (number == 17 && inputBytes == 8 && status == 0xe00002c7u) {
            __atomic_store_n(&priorityHint, status, __ATOMIC_RELAXED);
            return;
        }
        if (status) fail(0x400 | number, status);
    }
    // The staged plugin serializes its three status fragments and commit marker.
    void marker(uint32_t value) {
        const uint32_t part = value & 0xfffu;
        switch (value >> 12) {
        case 0:
            if (part && part <= 32) __atomic_store_n(&stage, part, __ATOMIC_RELAXED);
            if (part == 6) handoff.returned(1, 0);
            if (part == 7) handoff.returned(2, 0);
            if (part == 13) gpu.returned(1, 0);
            if (part == 14) gpu.returned(2, 0);
            break;
        case 1: __atomic_store_n(&pending, (part & 255u) << 24, __ATOMIC_RELAXED); break;
        case 2: __atomic_fetch_or(&pending, part << 12, __ATOMIC_RELAXED); break;
        case 3: __atomic_fetch_or(&pending, part, __ATOMIC_RELAXED); break;
        case 4: if (part) fail(part, read(pending)); break;
        case 5:
            if (part == 0x101) __atomic_store_n(&statusMap, 1u, __ATOMIC_RELAXED);
            else if (part == 0x102) __atomic_store_n(&cpuMap, 1u, __ATOMIC_RELAXED);
            else if (part == 0x103 || part == 0x104)
                __atomic_store_n(&queueMode, part==0x103?2u:1u, __ATOMIC_RELAXED);
            else if (part <= 20) __atomic_store_n(&afterMap, part, __ATOMIC_RELAXED);
            break;
        }
    }
};

// Last 120 successful handoffs. Write one packed sample per completion and
// compute percentiles only on the diagnostic thread. Intervals include idle
// time. The service duration starts when WAIT has returned a mapped frame.
struct ErhaiFrameStats {
    static constexpr unsigned capacity = 120;
    uint32_t count;
    uint64_t samples[capacity];

    static uint32_t milliseconds(uint64_t us) {
        return us > 65535000u ? 65535u : uint32_t((us+999)/1000);
    }
    void record(uint64_t previous, uint64_t start, uint64_t finish) {
        if (!start || finish < start) return;
        const uint32_t gap = previous && previous < finish ? milliseconds(finish-previous) : 0;
        const uint32_t index = __atomic_fetch_add(&count, 1u, __ATOMIC_RELAXED);
        const uint64_t packed = (uint64_t(index+1) << 32) | (uint64_t(gap) << 16) | milliseconds(finish-start);
        __atomic_store_n(&samples[index%capacity], packed, __ATOMIC_RELEASE);
    }
    struct Summary {
        unsigned n, gaps, gap95, service95, over33, maxGap;
    };
    static void insert(uint16_t *values, unsigned n, uint16_t value) {
        while (n && values[n-1] > value) { values[n] = values[n-1]; --n; }
        values[n] = value;
    }
    Summary summary() const {
        uint16_t gaps[capacity], service[capacity];
        Summary result{};
        const uint32_t end = __atomic_load_n(&count, __ATOMIC_RELAXED);
        for (unsigned i=0; i<end && i<capacity; ++i) {
            const uint32_t ticket = end-i;
            const uint64_t sample = __atomic_load_n(&samples[(ticket-1)%capacity], __ATOMIC_ACQUIRE);
            if (uint32_t(sample >> 32) != ticket) continue;
            insert(service, result.n++, uint16_t(sample));
            const uint16_t gap = uint16_t(sample >> 16);
            if (!gap) continue;
            if (gap > 33) ++result.over33;
            insert(gaps, result.gaps++, gap);
        }
        if (result.n) result.service95 = service[(result.n*95-1)/100];
        if (result.gaps) {
            result.gap95 = gaps[(result.gaps*95-1)/100];
            result.maxGap = gaps[result.gaps-1];
        }
        return result;
    }
};

struct ErhaiMetalTrace {
    static constexpr unsigned count = 6;
    uint32_t enabled;
    ErhaiFrameStats frames;
    ErhaiMetalRow rows[count];

    // Reserve the first two rows for the renderer and SpringBoard. The owner
    // publishes the immutable label once. No allocation or process references.
    ErhaiMetalRow *lookup(uint32_t pid, const char *name, bool renderer, bool springboard,
                          ErhaiMetalIdentity identity = {}) {
        if (!pid || !__atomic_load_n(&enabled, __ATOMIC_ACQUIRE)) return nullptr;
        const bool watch = renderer || identity.backboard;
        for (unsigned i = watch ? 0 : springboard ? 1 : 2; i < count; ++i) {
            if (i == 1 && watch) continue;
            auto &r = rows[i];
            uint32_t owner = 0;
            if (__atomic_compare_exchange_n(&r.pid, &owner, pid, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                for (unsigned j = 0; j < sizeof(r.name)-1 && name[j]; ++j) r.name[j] = name[j];
                r.renderer = renderer;
                r.backboard = identity.backboard;
                r.platform = identity.platform;
                r.match = identity.match;
                if (watch && identity.identifier)
                    for (unsigned j = 0; j < sizeof(r.identifier)-1 && identity.identifier[j]; ++j)
                        r.identifier[j] = identity.identifier[j];
                __atomic_store_n(&r.published, 1u, __ATOMIC_RELEASE);
                return &r;
            }
            if (owner == pid) return &r;
        }
        return nullptr;
    }
};
extern ErhaiMetalTrace erhaiMetalTrace;
