// SPDX-License-Identifier: BSD-2-Clause-Patent
// Development builds only. One signed USB request, one finite contact.
#pragma once
#if defined(ERHAI_USB_REMOTE) && ERHAI_USB_REMOTE
#include "ErhaiStage3aLogic.h"
#include "ErhaiBoardConfig.h"

extern "C" {
bool erhai_usb_remote_active(void);
int erhai_usb_touch(unsigned x0, unsigned y0, unsigned x1, unsigned y1, unsigned ms);
int erhai_usb_touch_state(void);
void erhai_usb_touch_cancel(void);
}

namespace erhai_usb_touch_detail {
using Contacts = erhai_stage3a::TouchContacts;

// NativeHidInput maps 30480 x 20320 to 0..32767 on its HID digitizer.
// Input pixels use the landscape origin of the panel, NOT raw sensor axes.
static_assert(ERHAI_PANEL_WIDTH == 3392 && ERHAI_PANEL_HEIGHT == 2400,
              "recheck native touch coordinates for another panel");
static constexpr unsigned kWidth = ERHAI_PANEL_WIDTH;
static constexpr unsigned kHeight = ERHAI_PANEL_HEIGHT;
static constexpr unsigned kFinger = 11; // HID ID range 0..255, real IDs 1..10

inline int axis(unsigned pixel, unsigned dimension, unsigned maximum)
{
    return static_cast<int>(uint64_t(pixel) * maximum / (dimension - 1));
}

inline unsigned position(unsigned from, unsigned to, unsigned elapsed, unsigned span)
{
    return unsigned((uint64_t(from) * (span - elapsed) + uint64_t(to) * elapsed + span / 2) / span);
}

// No dynamically initialized state. The USB owner claims an empty slot,
// stages a whole request, and hands it to the existing touch worker. The
// latter is the sole HID publisher. No USB thread waits for a HID report.
struct Queue {
    enum : int { Failed = -1, Idle = 0, Writing = 1, Published = 2 };
    enum : unsigned { Period = 8, MaximumPause = 96 };
    struct Request {
        unsigned x0, y0, x1, y1, ms;
        uint64_t posted, generation;
    } request;
    int phase;
    unsigned ready;
    uint64_t epoch;
    // Fields below belong to the touch thread exclusively.
    uint64_t start, last;
    bool down, endpoint;

    int state() const
    {
        const int value = __atomic_load_n(&phase, __ATOMIC_ACQUIRE);
        return value > 0 ? 1 : value;
    }

    void cancel() { __atomic_add_fetch(&epoch, uint64_t(1), __ATOMIC_ACQ_REL); }

    // A free sensor can admit one request, independently of session timing.
    // When no request is pending, no clock or session callback is needed.
    bool armIfIdle()
    {
        __atomic_store_n(&ready, 1u, __ATOMIC_RELEASE);
        return __atomic_load_n(&phase, __ATOMIC_ACQUIRE) == Published;
    }

    int submit(unsigned x0, unsigned y0, unsigned x1, unsigned y1, unsigned ms,
               uint64_t now, bool allowed)
    {
        if (x0 >= kWidth || x1 >= kWidth || y0 >= kHeight || y1 >= kHeight ||
            ms < 32 || ms > 1200) return 22;
        if (!allowed) return 6;
        const uint64_t token = __atomic_load_n(&epoch, __ATOMIC_ACQUIRE);
        if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) return 16;
        int prior = __atomic_load_n(&phase, __ATOMIC_ACQUIRE);
        if (prior > 0 || !__atomic_compare_exchange_n(&phase, &prior, Writing, false,
                                                      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return 16;
        request = {x0, y0, x1, y1, ms, now, token};
        __atomic_store_n(&phase, Published, __ATOMIC_RELEASE);
        return 0;
    }

    bool current() const
    {
        return request.generation == __atomic_load_n(&epoch, __ATOMIC_ACQUIRE);
    }

    template <class Send>
    void finish(bool success, Send send)
    {
        if (down && !send(Contacts{})) success = false;
        success = success && current();
        down = endpoint = false;
        start = last = 0;
        request = {};
        __atomic_store_n(&phase, success ? Idle : Failed, __ATOMIC_RELEASE);
    }

    template <class Send>
    void interrupt(Send send)
    {
        // Includes submissions being prepared concurrently. Never publish
        // an extra empty frame when the physical sensor owns the digitizer.
        if (__atomic_exchange_n(&ready, 0u, __ATOMIC_ACQ_REL)) cancel();
        if (__atomic_load_n(&phase, __ATOMIC_ACQUIRE) == Published) finish(false, send);
    }

    template <class Send>
    void tick(uint64_t now, bool allowed, Send send)
    {
        if (!allowed) { interrupt(send); return; }
        if (__atomic_load_n(&phase, __ATOMIC_ACQUIRE) != Published) return;
        if (!current() || now < request.posted ||
            now - request.posted > request.ms + MaximumPause ||
            (!down && now - request.posted > MaximumPause) ||
            (down && (now < last || now - last > MaximumPause))) {
            finish(false, send);
            return;
        }
        if (!down) start = now;
        const uint64_t elapsed = now - start;
        if (elapsed >= request.ms) {
            finish(endpoint, send);
            return;
        }
        // Keep the same contact for the complete tap or swipe. Leave at
        // least one sample period for the final position before lifting.
        const unsigned span = request.ms - Period;
        const unsigned step = elapsed >= span ? span : unsigned(elapsed);
        const bool tap = request.x0 == request.x1 && request.y0 == request.y1;
        if (down && (endpoint || (step < span && now - last < Period))) {
            if (endpoint) last = now;
            return;
        }
        Contacts c{};
        c.count = 1;
        c.ids[0] = kFinger;
        c.xs[0] = axis(position(request.x0, request.x1, step, span), kWidth, erhai_stage3a::kHidAxisMaxX);
        c.ys[0] = axis(position(request.y0, request.y1, step, span), kHeight, erhai_stage3a::kHidAxisMaxY);
        endpoint = tap || step == span;
        down = true;
        last = now;
        if (!current() || !send(c) || !current()) finish(false, send);
    }
};
} // namespace erhai_usb_touch_detail
#endif
