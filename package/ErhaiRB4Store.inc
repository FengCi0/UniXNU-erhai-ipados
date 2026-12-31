// SPDX-License-Identifier: BSD-2-Clause-Patent
// Private staging only. The embedded library comes from ErhaiRB4.metal.
#include "ErhaiRB4Store.h"
static std::mutex erRB4Import;
static id<MTLRenderPipelineState> erRB4Pipeline(id<MTLDevice> device) {
    // Only called with the widget import lock held. Never publish a failed PSO.
    static id<MTLRenderPipelineState> pipeline;
    if (pipeline && pipeline.device==device) return pipeline;
    dispatch_data_t data=dispatch_data_create(kErhaiStore,sizeof kErhaiStore,
                                               nullptr,DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    NSError *err=nil;
    id<MTLLibrary> lib=data?[device newLibraryWithData:data error:&err]:nil;
    MTLRenderPipelineDescriptor *p=[[MTLRenderPipelineDescriptor alloc] init];
    p.vertexFunction=[lib newFunctionWithName:@"erhai_rb4_vs"];
    p.fragmentFunction=[lib newFunctionWithName:@"erhai_rb4_store"];
    if (!p.vertexFunction || !p.fragmentFunction) return nil;
    p.colorAttachments[0].pixelFormat=MTLPixelFormatR8Unorm;
    p.colorAttachments[1].pixelFormat=MTLPixelFormatRG8Unorm;
    pipeline=[device newRenderPipelineStateWithDescriptor:p error:&err];
    return pipeline;
}

// Cache one shared RGBA backing per live device/surface. Grant writes only
// to the 0x05 caller. Aliases keep the parent and conversion state alive.
static id<MTLTexture> erRB4Result(id<MTLTexture> raw,bool widget,bool write) {
    NMV2Texture *t=nm_v2_as_texture(raw);
    if (widget && !write && t) {
        NMV2Texture *v=nm_v2_as_texture([raw newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm]);
        if (!v || v==t) return nil;
        v->_gpuReadOnly=YES;
        v->_isImmutableGpuRo=YES;
        v->_desc.usage=MTLTextureUsageShaderRead;
        v->_ycbcrConv=t->_ycbcrConv;
        return v;
    }
    return raw;
}

// This pass is in the original command buffer. Store data in the two
// shadow views, then let the existing fence/lease coordinator publish both
// before events, completion callbacks or a cross-process surface handoff.
static bool erRB4EncodeStore(NMV2CommandBuffer *cb,NMV2YCbCrConvBox *conv) {
    NMV2Texture *raw=nm_v2_as_texture(conv->_rawTex);
    if (!cb || !raw || !conv->_erPipeline || !conv->_yTex || !conv->_uvTex) return false;
    if (!cb->_erWritten) cb->_erWritten=[NSMutableSet set];
    [cb->_erWritten addObject:conv];
    MTLRenderPassDescriptor *rp=[MTLRenderPassDescriptor renderPassDescriptor];
    for (unsigned i=0;i<2;i++) {
        rp.colorAttachments[i].texture=i?conv->_uvTex:conv->_yTex;
        rp.colorAttachments[i].loadAction=MTLLoadActionDontCare;
        rp.colorAttachments[i].storeAction=MTLStoreActionStore;
    }
    id<MTLRenderCommandEncoder> enc=[cb renderCommandEncoderWithDescriptor:rp];
    if (!enc) return false;
    [enc setRenderPipelineState:conv->_erPipeline];
    [enc setFragmentTexture:raw atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    return cb->_error==nil;
}
