// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2413 stage-0 EE0 key observer, adapted to the EDK II integer types.
// Use only on the board with the AOSS mapping and SPMIDxe disabled.
// Board facts: board.toml [input], Sm8750SpmiObserver.h, Sm8750Spmi.h.
// Protocol reference: onepluspad-2pro-macos, boot/stage0/stage0.c (v7).
#ifndef ERHAI_UEFI_KEYS_H
#define ERHAI_UEFI_KEYS_H


typedef struct {
    UINT32 count;
    UINT32 pon;
    UINT32 gpio;
} ErKeys;

enum {
    ER_KEYS_CORE = 0x0c400000u,
    ER_KEYS_CNFG = 0x0c42d000u,
    ER_KEYS_OBSV = 0x0c440000u,
    ER_KEYS_PON_PPID = 0x013u,
    ER_KEYS_GPIO_PPID = 0x18du,
    ER_KEYS_APID_LIMIT = 1024u,
    // One byte from the PMIC's INT_RT_STS register. No write opcodes.
    ER_KEYS_READ_STS = (1u << 27) | (0x10u << 4)
};

// The host test provides these four primitives instead of accessing MMIO.
// The only MMIO store in this header submits the constant observer read.
#ifndef ER_KEYS_HOST_MODEL
static inline UINT32 er_keys_load(UINTN addr)
{
    UINT32 value;
    __asm__ volatile("ldr %w0, [%1]\n\tdmb sy" : "=r"(value) : "r"(addr) : "memory");
    return value;
}

static inline void er_keys_request(UINTN channel)
{
    __asm__ volatile("str %w0, [%1]\n\tdsb sy"
                     :: "r"(ER_KEYS_READ_STS), "r"(channel) : "memory");
}

static inline UINT64 er_keys_ticks(void)
{
    UINT64 ticks;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(ticks) :: "memory");
    return ticks;
}

static inline UINT32 er_keys_frequency(void)
{
    UINT64 hz;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    return (UINT32)hz;
}
#endif

static inline UINT32 er_keys_count(void)
{
    if ((er_keys_load(ER_KEYS_CORE) >> 28) != 7u)
        return 0;
    const UINT32 n = er_keys_load(ER_KEYS_CORE + 4u) & 0x7ffu;
    return n <= ER_KEYS_APID_LIMIT ? n : 0;
}

static inline UINT32 er_keys_ppid(UINT32 apid)
{
    UINT32 map = er_keys_load(ER_KEYS_CORE + 0x2000u + 4u * apid);
    return (map >> 8) & 0xfffu;
}

static inline BOOLEAN er_keys_ee0(UINT32 apid)
{
    return (er_keys_load(ER_KEYS_CNFG + 4u * apid) & 7u) == 0;
}

// Like the v7 stage-0 observer, take the first matching EE0 mapping.
// Never fall back to an APID belonging to another execution environment.
static BOOLEAN er_keys_init(ErKeys *k)
{
    if (!k)
        return FALSE;
    k->count = 0;
    const UINT32 n = er_keys_count();
    UINT32 pon = n, gpio = n;
    for (UINT32 i = 0; i < n; ++i) {
        const UINT32 ppid = er_keys_ppid(i);
        if (pon == n && ppid == ER_KEYS_PON_PPID && er_keys_ee0(i))
            pon = i;
        if (gpio == n && ppid == ER_KEYS_GPIO_PPID && er_keys_ee0(i))
            gpio = i;
        if (pon < n && gpio < n) {
            k->pon = pon;
            k->gpio = gpio;
            k->count = n;
            return TRUE;
        }
    }
    return FALSE;
}

// Bound both elapsed time (1 ms) and iteration count, including a stuck
// counter. An invalid or incomplete sample must not count as a key release.
static inline BOOLEAN er_keys_sample(UINT32 apid, UINT32 hz, UINT32 *out)
{
    if (apid >= ER_KEYS_APID_LIMIT)
        return FALSE;
    const UINTN channel = ER_KEYS_OBSV + 0x20u * apid;
    const UINT32 gap = (hz + 999999u) / 1000000u;
    const UINT32 deadline = hz / 1000u;
    const UINT64 start = er_keys_ticks();
    er_keys_request(channel);
    for (unsigned poll = 0; poll < 1000; ++poll) {
        UINT32 status = er_keys_load(channel + 8u);
        UINT64 stamp = er_keys_ticks();
        if (stamp - start > deadline || (status & 0x0eu))
            return FALSE;
        if (status & 1u) {
            *out = er_keys_load(channel + 0x18u) & 0xffu;
            return TRUE;
        }
        unsigned spins = 0;
        while (er_keys_ticks() - stamp < gap)
            if (++spins >= 512u)
                return FALSE;
    }
    return FALSE;
}

// The caller applies release-before-arming, debouncing, and UI policy.
// bit 0 power, bit 1 volume up, bit 2 volume down. On error ignore the mask.
static BOOLEAN er_keys_read(const ErKeys *k, UINT32 *mask)
{
    if (!mask)
        return FALSE;
    *mask = 0;
    if (!k || !k->count || k->count > ER_KEYS_APID_LIMIT ||
        k->pon >= k->count || k->gpio >= k->count || k->pon == k->gpio ||
        k->count != er_keys_count() ||
        er_keys_ppid(k->pon) != ER_KEYS_PON_PPID || !er_keys_ee0(k->pon) ||
        er_keys_ppid(k->gpio) != ER_KEYS_GPIO_PPID || !er_keys_ee0(k->gpio))
        return FALSE;
    const UINT32 hz = er_keys_frequency();
    if (hz < 1000000u || hz > 100000000u)
        return FALSE;
    UINT32 pon, gpio;
    if (!er_keys_sample(k->pon, hz, &pon) || !er_keys_sample(k->gpio, hz, &gpio))
        return FALSE;
    *mask = ((pon & 0x80u) ? 1u : 0u) | ((pon & 0x40u) ? 2u : 0u) |
            ((gpio & 1u) ? 0u : 4u);
    return TRUE;
}
#endif
