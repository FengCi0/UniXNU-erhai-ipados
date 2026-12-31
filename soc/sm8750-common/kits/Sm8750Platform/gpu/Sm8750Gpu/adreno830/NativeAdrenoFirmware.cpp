/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoFirmware.h"
#include "NativeAdrenoSha256.h"
#include <string.h>

#include "../../erhai/StockFirmware.h"

namespace {
// Erhai C.34 has a different ZAP image from PKX110. Keep one source of truth
// for the board, S0 and the driver's independent validation of each image.
constexpr NativeAdrenoFirmwarePin makePin(const FirmwareFile &file, uint32_t header)
{
    NativeAdrenoFirmwarePin result{file.name,file.length,{},header};
    for (unsigned i=0;i<32;++i) result.sha256[i]=file.digest[i];
    return result;
}
static_assert(sizeof(kFiles)/sizeof(kFiles[0])==NativeAdrenoFirmwareCount);
constexpr NativeAdrenoFirmwarePin pins[]={
    makePin(kFiles[0],0), makePin(kFiles[1],4), makePin(kFiles[2],4), makePin(kFiles[3],0)
};
}

IOReturn NativeAdrenoFirmware::validate(const uint8_t *image,uint64_t length,
    const NativeAdrenoFirmwareRules *rules,NativeAdrenoFirmwareView *view)
{
    if(!view)return kIOReturnBadArgument;
    *view={};
    if(!rules || !image || !length || length!=rules->bytes ||
        length>uint64_t(SIZE_MAX))return kIOReturnBadArgument;
    uint8_t digest[32];
    NativeAdrenoSha256::hash(image,size_t(length),digest);
    if(memcmp(digest,rules->sha256,32))return kIOReturnIOError;
    view->bytes=image;view->length=size_t(length);
    memcpy(view->sha256,digest,32);
    return kIOReturnSuccess;
}
const NativeAdrenoFirmwarePin *NativeAdrenoFirmware::pin(unsigned image)
{
    return image<NativeAdrenoFirmwareCount?&pins[image]:nullptr;
}
IOReturn NativeAdrenoFirmware::pinnedRules(unsigned image,NativeAdrenoFirmwareRules *rules)
{
    const NativeAdrenoFirmwarePin *pinned=pin(image);
    if(!pinned || !rules)return kIOReturnBadArgument;
    rules->bytes=pinned->bytes;
    memcpy(rules->sha256,pinned->sha256,32);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoFirmware::validatePinned(unsigned image,const uint8_t *bytes,uint64_t length,NativeAdrenoFirmwareView *view)
{
    NativeAdrenoFirmwareRules rules;
    if(view)*view={};
    if(pinnedRules(image,&rules))return kIOReturnBadArgument;
    return validate(bytes,length,&rules,view);
}
bool NativeAdrenoFirmware::matchesPin(unsigned image,const NativeAdrenoFirmwareRules &rules)
{
    const NativeAdrenoFirmwarePin *pinned=pin(image);
    return pinned && rules.bytes==pinned->bytes && !memcmp(rules.sha256,pinned->sha256,32);
}
