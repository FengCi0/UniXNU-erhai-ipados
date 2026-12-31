// SPDX-License-Identifier: BSD-2-Clause-Patent
// Staged for the two full-resolution planes of 24A446 _RB4 only.
static bool erRB4Sample(IOSurfaceRef surf,uint32_t &seed,erhai_rb4::Samples &out) {
    if (!surf || IOSurfaceGetPixelFormat(surf)!=0x5f524234u || IOSurfaceGetPlaneCount(surf)!=2 ||
        IOSurfaceGetBytesPerElementOfPlane(surf,0)!=1 || IOSurfaceGetBytesPerElementOfPlane(surf,1)!=2)
        return false;
    const size_t w=IOSurfaceGetWidthOfPlane(surf,0),h=IOSurfaceGetHeightOfPlane(surf,0);
    if (!w || !h || w>1536 || h>1536 || w!=IOSurfaceGetWidthOfPlane(surf,1) ||
        h!=IOSurfaceGetHeightOfPlane(surf,1))return false;
    uint32_t observed=0;
    if (IOSurfaceLock(surf,kIOSurfaceLockReadOnly,&observed)!=kIOReturnSuccess)return false;
    const auto base=(const uint8_t *)IOSurfaceGetBaseAddress(surf);
    const auto g=(uintptr_t)IOSurfaceGetBaseAddressOfPlane(surf,0);
    const auto br=(uintptr_t)IOSurfaceGetBaseAddressOfPlane(surf,1);
    const size_t size=IOSurfaceGetAllocSize(surf);
    bool ok=false;
    if (base && g>=(uintptr_t)base && br>=(uintptr_t)base) {
        const erhai_rb4::Transfer map{w,h,
            {size_t(g-(uintptr_t)base),IOSurfaceGetBytesPerRowOfPlane(surf,0),w},
            {size_t(br-(uintptr_t)base),IOSurfaceGetBytesPerRowOfPlane(surf,1),2*w}};
        ok=erhai_rb4::samplePlanes(map,base,size,out);
    }
    const bool clean=IOSurfaceUnlock(surf,kIOSurfaceLockReadOnly,nullptr)==kIOReturnSuccess;
    if (!ok || !clean)return false;
    seed=observed;
    return true;
}

static void erRB4Refresh(NMV2YCbCrConvBox *conv,NMV2CommandBuffer *cb) {
    using namespace erhai_detail;
    // This lock belongs to this conversion box alone. The internal pass
    // samples raw R8/RG8 textures, never this box. Drop the surface lock
    // before any GPU encoding. A failed conversion must be retried.
    std::lock_guard<std::mutex> guard(conv->_lock);
    if (cb && conv->_erChecked==cb && conv->_erValid &&
        IOSurfaceGetSeed(conv->_source)==conv->_seed)return;
    uint32_t seed=0;
    erhai_rb4::Samples next{};
    if (!erRB4Sample(conv->_source,seed,next)) {
        inc(RB4Checks,SampleFailed);
        conv->_erValid=false;
        return;
    }
    inc(RB4Checks,Checked);
    const unsigned delta=next.differences(conv->_erSamples);
    if (conv->_erValid && seed==conv->_seed && !delta) {
        conv->_erChecked=cb;
        return;
    }
    if (!conv->_erValid)inc(RB4Checks,Retry);
    else if (seed!=conv->_seed)inc(RB4Checks,NewSeed);
    else inc(RB4Checks,delta==2?OnlyBR:delta==1?OnlyG:Both);
    conv->_erValid=false;
    if (!nm_v2_gpu_convert_ycbcr_planes(conv->_device,conv->_yTex,conv->_uvTex,conv->_rawTex,
                                       conv->_bits,conv->_params)) {
        inc(RB4Checks,SubmitFailed);
        return;
    }
    conv->_seed=seed;
    conv->_erSamples=next;
    conv->_erChecked=cb;
    conv->_erValid=true;
    inc(RB4Checks,Refreshed);
}
