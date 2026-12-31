// SPDX-License-Identifier: BSD-2-Clause-Patent
// Deterministically step the board's real fill loop until it would sleep.
// The VM fixture allocates and zeroes new backing and counts all prepares.
#include <cassert>
#include <chrono>
#include <mutex>
#include "XnuMemoryFixture.h"
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoPoolBypass.h"
using IOLock=std::mutex;
static IOLock lockFixture;
static bool failStart;
using wait_result_t=int;
using thread_t=void *;
static void (*worker)(void *,wait_result_t);
static void *context;
static int kernel_thread_start(void (*f)(void *,wait_result_t),void *p,thread_t *out) {
    if(failStart)return 1;
    worker=f;context=p;*out=p;return 0;
}
static void thread_deallocate(thread_t){}
static IOLock *IOLockAlloc(){return &lockFixture;}
static void IOLockFree(IOLock *l){assert(l==&lockFixture);}
static void IOLockLock(IOLock *l){l->lock();}
static bool IOLockTryLock(IOLock *l){return l->try_lock();}
static void IOLockUnlock(IOLock *l){l->unlock();}
static void IOLockWakeup(IOLock *,void *,bool){}
static constexpr int THREAD_UNINT=0,KERN_SUCCESS=0,kMillisecondScale=1;
static void clock_interval_to_deadline(int,int,uint64_t *end){*end=1;}
struct Slept{};
static void IOLockSleep(IOLock *l,void *,int){l->unlock();throw Slept{};}
static void IOLockSleepDeadline(IOLock *l,void *,uint64_t,int){l->unlock();throw Slept{};}
static void IOSleep(unsigned delay){assert(delay==60);}
extern "C" {
uint32_t memorystatus_available_pages=600000;
int memorystatus_vm_pressure_level=0;
}
