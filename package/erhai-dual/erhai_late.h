/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * OPD2413 only, after a 4 KiB Erhai loader has retained the ordinary 8 GiB
 * bootstrap aperture. These are bounds, never a grant. Only the intersection
 * with the final loader map enters the page-by-page adoption path.
 */
#ifndef ERHAI_LATE_H
#define ERHAI_LATE_H
#include <stdint.h>
#define ER_LBASE 0x80000000ULL
#define ER_LEND  0x100000000ULL
#define ER_HBASE 0x880000000ULL
#define ER_MAIN  0x8c1004000ULL
#define ER_LIMIT 0xac1004000ULL
#define ER_END   0xc00000000ULL
#define ER_LO_BYTES (ER_LEND - ER_LBASE)
#define ER_MID_BYTES (ER_MAIN - ER_HBASE)
#define ER_EXT_BYTES (ER_LO_BYTES + ER_MID_BYTES + ER_END - ER_LIMIT)
#define ER_OUT_NONE 0xffffffffU
#define ER_PP_LIMIT ((unsigned int)(ER_END >> 12))

static inline int
erhai_ext_mode(uint64_t first, uint64_t last)
{
    return first == ER_LBASE && last == ER_END;
}

static inline uint64_t
erhai_ext_bytes(uint64_t first, uint64_t last)
{
    return erhai_ext_mode(first,last) ? ER_EXT_BYTES : last - first;
}

/* Keep one dense index space for metadata, without creating an alias for the
 * gap between banks. Only mapped pages have their valid bit published. */
static inline uint32_t
erhai_ext_page(uint64_t first, uint64_t last, uint64_t pa)
{
    if (pa < first || pa >= last) return ER_OUT_NONE;
    if (!erhai_ext_mode(first,last) || pa < ER_LEND) return (uint32_t)((pa-first) >> 12);
    if (pa < ER_HBASE) return ER_OUT_NONE;
    if (pa < ER_MAIN) return (uint32_t)((ER_LO_BYTES + pa - ER_HBASE) >> 12);
    if (pa < ER_LIMIT) return ER_OUT_NONE;
    return (uint32_t)((ER_LO_BYTES + ER_MID_BYTES + pa - ER_LIMIT) >> 12);
}

static inline uint64_t
erhai_ext_pa(uint64_t first, uint64_t last, uint32_t page)
{
    const uint64_t pos = (uint64_t)page << 12;
    if (pos >= erhai_ext_bytes(first,last)) return ~(uint64_t)0;
    if (!erhai_ext_mode(first,last) || pos < ER_LO_BYTES) return first + pos;
    if (pos < ER_LO_BYTES + ER_MID_BYTES) return ER_HBASE + pos - ER_LO_BYTES;
    return ER_LIMIT + pos - ER_LO_BYTES - ER_MID_BYTES;
}

typedef struct { uint64_t lo, hi; } erhai_bank;

/* Static ceilings for the three matched ROM maps. Deny security and DSP
 * reservations, scheduled firmware/service heaps, display and ramoops. */
static inline const erhai_bank *erhai_ext_allowed(unsigned *count)
{
    static const erhai_bank limits[] = {
        {0x81960000ULL,0x81a00000ULL}, {0x81a40000ULL,0x81c00000ULL},
        {0x81cf4000ULL,0x81d00000ULL}, {0x82460000ULL,0x824a0000ULL},
        {0x84800000ULL,0x84a00000ULL}, {0x89d80000ULL,0x8ba00000ULL},
        {0xa3e80000ULL,0xa7000000ULL}, {0xa8000000ULL,0xb8000000ULL},
        {0xb81c0000ULL,0xbd930000ULL}, {0xbe360000ULL,0xd4e23000ULL},
        {0xd5100000ULL,0xd8000000ULL}, {0xe3720000ULL,0xf3800000ULL},
        {0xff300000ULL,0xff800000ULL},
        {ER_HBASE,0x8af6fd000ULL}, {0x8b0000000ULL,0x8b5500000ULL},
        {0x8c0000000ULL,ER_MAIN}, {ER_LIMIT,0xafff00000ULL},
        {0xb00000000ULL,ER_END}
    };
    *count = (unsigned)(sizeof(limits)/sizeof(limits[0]));
    return limits;
}

static inline int
erhai_ext_permitted(uint64_t pa)
{
    unsigned count;
    const erhai_bank *limits=erhai_ext_allowed(&count);
    if (pa & 4095) return 0;
    for (unsigned i=0;i<count && limits[i].lo<=pa;++i)
        if (pa<limits[i].hi) return 1;
    return 0;
}

#endif
