// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#ifdef ERHAI_IPADOS27
#include "WifiFirmware.h"
#include "WifiHw.h"
#include "WifiSha256.h"

extern "C" int erhai_wifi_odm_firmware(const char *name, const uint8_t **data, uint32_t *size);

namespace sm8750wifi::erhai {
struct Image { const char *name; uint32_t bytes; uint8_t sha[32]; };
constexpr Image images[] = { ERHAI_WIFI_IMAGES };
constexpr unsigned count = sizeof(images)/sizeof(Image);
static_assert(count == 6 && kVotedRails == 6 && kRailCount == 8);
static_assert(kStreamEndpoint == 0x1401 && kMhiSblBytes == 524288);

using OdmFallback = int (*)(const char *name, const uint8_t **data, uint32_t *size);

inline bool equal(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

inline bool isOdmImage(const char *name) {
    return equal(name, "bdwlan.elf") || equal(name, "regdb.bin");
}

// Reject aliases at both dispatch boundaries. A vote is a set of 4-byte
// fields at offsets 0, 4, 8. No missing or colliding command DB entries.
inline bool uniqueRails(const uint32_t *base) {
    if (!equal(kRails[6].cmdDb,"ldof1") || !equal(kRails[7].cmdDb,"ldog3")) return false;
    for (unsigned i=0;i<kRailCount;i++) {
        if (!base[i] || base[i]>UINT32_MAX-8 || (base[i]&3)) return false;
        for (unsigned j=0;j<i;j++)
            if (base[i]<=base[j]+8 && base[j]<=base[i]+8) return false;
    }
    return true;
}
inline bool canVote(const uint32_t *base, const char *resource, uint32_t address) {
    if (!uniqueRails(base)) return false;
    for (unsigned i=0;i<kVotedRails;i++)
        if (base[i]==address && equal(resource,kRails[i].cmdDb)) return true;
    return false;
}
inline bool separateBcm(const uint32_t *base, uint32_t address) {
    if (!address || (address&3) || !uniqueRails(base)) return false;
    for (unsigned i=0;i<kRailCount;i++)
        if (address>=base[i] && address<=base[i]+8) return false;
    return true;
}

inline bool matches(const uint8_t *data, uint32_t length, const uint8_t *expected) {
    Sha256 state;
    sha256Update(state,data,length);
    uint8_t digest[32];
    sha256Final(state,digest);
    return sha256Same(digest,expected);
}

// Stage once in wired host memory. Both BHI and WLFW subsequently read
// exactly these bytes. A partial set is never offered to the device.
struct VerifiedImages {
    uint8_t *data[count]{};
    uint32_t verified=0;
    uint32_t odmUsed=0;
    int load(uint8_t *(*allocate)(uint32_t), OdmFallback fallback = nullptr) {
        int first=0;
        odmUsed=0;
        for (unsigned i=0;i<count;i++) {
            const auto &f=images[i];
            uint32_t size=0;
            int rc=sm8750_wifi_firmware_stat(f.name,&size,nullptr);
            if (!rc && size!=f.bytes) rc=Sm8750WifiFwRange;
            if (!rc && !(data[i]=allocate(size))) return Sm8750WifiFwNoMemory;
            if (!rc) rc=sm8750_wifi_firmware_read(f.name,0,data[i],size);
            if (!rc && !matches(data[i],size,f.sha)) rc=-8;
            if (!rc && !i && (size<kMhiSblBytes ||
                             !matches(data[i],kMhiSblBytes,kAmssStockSblSha256))) rc=-9;
            // Always try modem_a/image/peach first. Only the two ODM-sourced C.34
            // files (bdwlan.elf, regdb.bin) may fall back to the build-time read-only
            // verified buffer, and still undergo exact length + SHA-256 verification.
            if (rc && fallback && isOdmImage(f.name)) {
                const uint8_t *src=nullptr;
                uint32_t srcSize=0;
                if (fallback(f.name,&src,&srcSize) && src && srcSize==f.bytes) {
                    if (!data[i] && !(data[i]=allocate(f.bytes))) return Sm8750WifiFwNoMemory;
                    __builtin_memcpy(data[i],src,f.bytes);
                    if (matches(data[i],f.bytes,f.sha)) {
                        rc=0;
                        odmUsed|=1u<<i;
                    } else {
                        rc=-8;
                    }
                }
            }
            if (!rc) verified|=1u<<i;
            else if (!first) first=rc;
        }
        return first;
    }
    void release(void (*freeData)(uint8_t *,uint32_t)) {
        for (unsigned i=0;i<count;i++) {
            if (data[i]) freeData(data[i],images[i].bytes);
            data[i]=nullptr;
        }
        verified=0;
        odmUsed=0;
    }
    uint32_t size(const char *name) const {
        if (verified!=(1u<<count)-1) return 0;
        for (const auto &image:images) if (equal(name,image.name)) return image.bytes;
        return 0;
    }
    int read(const char *name,uint64_t offset,void *out,size_t length) const {
        if (verified!=(1u<<count)-1 || !out) return Sm8750WifiFwNotReady;
        for (unsigned i=0;i<count;i++) if (equal(name,images[i].name)) {
            if (offset>images[i].bytes || length>images[i].bytes-offset) return Sm8750WifiFwRange;
            __builtin_memcpy(out,data[i]+offset,length);
            return 0;
        }
        return Sm8750WifiFwNotFound;
    }
};
} // namespace sm8750wifi::erhai
#endif
