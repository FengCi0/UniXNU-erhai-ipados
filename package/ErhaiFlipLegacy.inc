// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included in the private, compiled copy of NativeLegacyDisplay only.
    uint64_t erhaiTicket = 0;
    const OriginalLegacySwapRequest *erhaiPending = nullptr;
    const OriginalLegacySwapRequest *erhaiRetry = nullptr;

    bool erhaiQueue(const OriginalLegacySwapRequest *request, OSObject *surface,
                    IOMemoryDescriptor *memory, uint64_t length, const erhai_flip::Layout &layout={}) {
        if (erhaiRetry == request) {
            erhaiRetry = nullptr;
            return false;
        }
        if (erhaiPending || !getWorkLoop()) return false;
        ++erhaiTicket;
        erhaiPending = request;
        transferred = true;
        gpuLength = length;
        if (erhai_dpu_submit(this, surface, memory, erhaiTicket, erhaiComplete, &layout)) return true;
        transferred = false;
        erhaiPending = nullptr;
        return false;
    }

    static bool erhaiComplete(OSObject *owner, uint64_t ticket, bool ok, IOMemoryDescriptor *memory) {
        struct Result {uint64_t token; bool ok; IOMemoryDescriptor *memory; bool handled;};
        Result result{ticket, ok, memory, false};
        auto *d = static_cast<NativeLegacyDisplay *>(owner);
        auto action = [](OSObject *object, void *arg, void *, void *, void *) -> IOReturn {
            auto *display = static_cast<NativeLegacyDisplay *>(object);
            auto &r = *static_cast<Result *>(arg);
            const auto *req = display->erhaiPending;
            if (!req || display->erhaiTicket != r.token) return kIOReturnAborted;
            display->erhaiPending = nullptr;
            if (display->pendingSwapRequest() != req || !display->isValidated(req)) {
                display->transferred = false;
                display->kickSwapQueue();
                return kIOReturnAborted;
            }
            r.handled = true;
            if (!r.ok) {
                // The boot scanout is back. Re-kick the same request through
                // the standard GPU GOP path once, including its CPU fallback.
                display->erhaiRetry = req;
                display->transferred = false;
                display->kickSwapQueue();
                return kIOReturnSuccess;
            }
            display->noteScanTaken(req, r.memory);
            display->shadowValid = false;
            native_legacy_transfer_observed(kIOReturnSuccess, req, display->gpuLength);
            display->finishTransfer(req, true, mach_absolute_time());
            return kIOReturnSuccess;
        };
        if (IOWorkLoop *loop = d->getWorkLoop()) loop->runAction(action, d, &result);
        return result.handled;
    }
