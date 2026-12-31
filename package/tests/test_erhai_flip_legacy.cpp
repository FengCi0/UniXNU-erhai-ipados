// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host fixture for the exact IOMFB queue adapter compiled into the image.
#include <cassert>
#include "ErhaiFlipPolicy.h"
#include <cstdint>
struct OriginalLegacySwapRequest {};
struct OSObject {};
struct IOMemoryDescriptor {};
using IOReturn = int;
constexpr int kIOReturnSuccess = 0, kIOReturnAborted = -1;
static uint64_t mach_absolute_time() { return 1234; }
static int transfers;
static void native_legacy_transfer_observed(int status,const OriginalLegacySwapRequest *,uint64_t length) {
    assert(!status && length == 32563200);
    ++transfers;
}
struct IOWorkLoop {
    template<class Action>
    void runAction(Action action, OSObject *obj, void *r) { action(obj,r,nullptr,nullptr,nullptr); }
};
using Done = bool (*)(OSObject *,uint64_t,bool,IOMemoryDescriptor *);
static uint64_t ticket;
static bool accepting;
static Done complete;
static bool erhai_dpu_submit(OSObject *,OSObject *,IOMemoryDescriptor *,uint64_t t,Done fn,const erhai_flip::Layout *layout) {
    assert(layout);
    if (!accepting) return false;
    ticket=t;
    complete=fn;
    return true;
}
struct NativeLegacyDisplay : OSObject {
    OriginalLegacySwapRequest *head = nullptr;
    bool transferred = false, shadowValid = true;
    uint64_t gpuLength=0;
    unsigned retired=0, retries=0, feedback=0;
    IOWorkLoop loop;
    IOWorkLoop *getWorkLoop() {return &loop;}
    OriginalLegacySwapRequest *pendingSwapRequest() {return head;}
    bool isValidated(const OriginalLegacySwapRequest *req) {return head==req;}
    void kickSwapQueue() {assert(!transferred); ++retries;}
    void finishTransfer(const OriginalLegacySwapRequest *r,bool forced,uint64_t when) {
        assert(transferred && head==r && forced && when==1234);
        transferred=false;
        ++retired;
    }
    void noteScanTaken(const OriginalLegacySwapRequest *r,IOMemoryDescriptor *mem) {
        assert(head==r && mem);
        ++feedback;
    }
#include "ErhaiFlipLegacy.inc"
};
int main() {
    NativeLegacyDisplay d;
    OriginalLegacySwapRequest a,b;
    d.head=&a;
    OSObject surface;
    IOMemoryDescriptor mem;
    auto enqueue=[&] {return d.erhaiQueue(d.head,&surface,&mem,32563200);};
    assert(!enqueue() && !d.transferred);
    accepting=true;
    assert(enqueue() && d.transferred && !enqueue() && !d.retired);
    const uint64_t old=ticket;
    assert(complete(&d,ticket,true,&mem));
    assert(!d.shadowValid && !d.transferred && d.retired==1 && d.feedback==1);
    assert(!complete(&d,ticket,true,&mem));
    d.head=&b;
    assert(enqueue());
    assert(!complete(&d,old,true,&mem) && d.transferred);
    assert(complete(&d,ticket,false,&mem));
    assert(d.retries==1 && !d.transferred && d.retired==1);
    assert(!enqueue()); // Same request now goes to GOP instead of looping.
    d.head=&a;
    assert(enqueue());
    d.head=&b; // Lost ownership. Must never retire the next queue head.
    assert(!complete(&d,ticket,true,&mem));
    assert(!d.transferred && d.retries==2 && d.retired==1 && transfers==1);
    assert(d.erhaiQueue(d.head,nullptr,nullptr,0));
    assert(complete(&d,ticket,false,nullptr));
    assert(d.retries==3 && !d.erhaiQueue(d.head,nullptr,nullptr,0));
}
