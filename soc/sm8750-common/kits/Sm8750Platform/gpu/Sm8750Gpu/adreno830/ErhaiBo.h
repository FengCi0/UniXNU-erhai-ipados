// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stddef.h>
#include <stdint.h>

// Internal measurements only. No change to the user-client ABI.
namespace erhai_bo {
constexpr uint64_t MiB=1ULL<<20,LifetimeUs=6000000,MinAvailable=256*1024;
constexpr unsigned MaxSlots=3,Rows=24;
constexpr uint64_t MaxBytes=96*MiB;
enum Role : uint32_t { Other, Compositor, Home, Settings, Icons, Widget };
enum Source : uint32_t { Whole, Split, Fresh };
struct Timing {
    uint32_t role=0,pid=0,lock=0;
    uint32_t descriptor=0,wire=0,walk=0,view=0,cache=0;
    uint32_t source=Whole,parts=1,spans=0;
};
inline uint32_t us(uint64_t a,uint64_t b) {
    return b<=a?0:b-a>UINT32_MAX?UINT32_MAX:uint32_t(b-a);
}
struct Event {
    Timing time;
    uint64_t begin;
    uint32_t total,kib,seq;
};
struct Trace {
    Event ring[Rows];
    uint32_t gate,seq,dropped,under4,over4;
    void append(const Timing &t,size_t bytes,uint64_t begin,uint64_t end) {
        if (!begin || end<begin) return;
        const auto total=us(begin,end);
        if (total<4000) {
            __atomic_fetch_add(&under4,1u,__ATOMIC_RELAXED);
            if (t.source!=Fresh && t.lock<4000) return;
        } else __atomic_fetch_add(&over4,1u,__ATOMIC_RELAXED);
        if (__atomic_exchange_n(&gate,1u,__ATOMIC_ACQUIRE)) {
            __atomic_fetch_add(&dropped,1u,__ATOMIC_RELAXED);
            return;
        }
        ++seq;
        ring[seq%Rows]={t,begin,total,uint32_t(bytes>>10),seq};
        __atomic_store_n(&gate,0u,__ATOMIC_RELEASE);
    }
    bool read(unsigned slot,Event &out) {
        if (slot>=Rows || __atomic_exchange_n(&gate,1u,__ATOMIC_ACQUIRE)) return false;
        out=ring[slot];
        __atomic_store_n(&gate,0u,__ATOMIC_RELEASE);
        return out.seq!=0;
    }
};
extern Trace trace;

// One-shot, untouched pageable VM entries only. Never insert a returned BO.
// All transitions are under the worker's lock, outside allocation and DMA.
enum State : uint32_t { Empty, Queued, Filling, Ready, Releasing, Quarantined };
struct Slot { State state; uint64_t bytes,at; };
struct Reserve {
    Slot slots[MaxSlots];
    uint64_t bytes;
    uint32_t requests,hits,skips,failures,drops;
    static bool eligible(uint32_t role,uint64_t n) {
        return (role==Compositor || role==Home) && n>=4*MiB && n<=64*MiB && !(n&4095);
    }
    static bool room(uint32_t pages,uint32_t pressure) {
        return pressure==0 && pages!=UINT32_MAX && pages>=MinAvailable;
    }
    static bool expired(const Slot &s,uint64_t now) {
        return now<s.at || now-s.at>=LifetimeUs;
    }
    bool requestBlank(uint32_t role,uint64_t n,uint64_t now,bool safe) {
        if (!safe || !now || !eligible(role,n) || bytes>MaxBytes-n) return false;
        unsigned vacant=MaxSlots;
        for (unsigned i=0;i<MaxSlots;++i) {
            auto &s=slots[i];
            if (s.state==Empty) vacant=i;
            else if (s.bytes==n) return false;
        }
        if (vacant==MaxSlots) return false;
        slots[vacant]={Queued,n,now};
        bytes+=n; ++requests;
        return true;
    }
    void clear(unsigned i) {bytes-=slots[i].bytes;slots[i]={};}
    int take(uint32_t role,uint64_t n,uint64_t now,bool safe) {
        if (!safe || !eligible(role,n)) return -1;
        for (unsigned i=0;i<MaxSlots;++i) {
            auto &s=slots[i];
            if (s.state==Ready && s.bytes==n && !expired(s,now)) {
                clear(i);++hits;return int(i);
            }
        }
        ++skips;return -1;
    }
    int next(uint64_t now,bool safe) {
        int job=-1;
        for (unsigned i=0;i<MaxSlots;++i) {
            auto &s=slots[i];
            if (!safe || expired(s,now)) {
                if (s.state==Ready) {s.state=Releasing;return int(i);}
                if (s.state==Queued) clear(i);
            } else if (s.state==Queued) job=int(i);
        }
        if (job>=0) slots[job].state=Filling;
        return job;
    }
    void filled(unsigned i,uint64_t now,bool ok) {
        if (!ok) {++failures;clear(i);return;}
        slots[i].state=Ready;slots[i].at=now;
    }
    void released(unsigned i,bool ok) {
        if (!ok) {slots[i].state=Quarantined;++failures;return;}
        ++drops;clear(i);
    }
    bool pending() const {
        for (const auto &s:slots) if (s.state==Ready || s.state==Queued) return true;
        return false;
    }
};
struct Counters {uint32_t requests,hits,skips,failed,drops,kib;};
#if defined(ERHAI_IPADOS27) && !defined(ADRENO830_HOST_TEST)
void startReserve();
bool snapshot(Counters &c);
void observe(const Timing &t,size_t bytes,uint64_t begin,uint64_t end);
#endif
}
