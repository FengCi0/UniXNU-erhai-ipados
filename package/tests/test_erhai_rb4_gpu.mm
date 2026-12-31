// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run the actual inverse and original codes-mode shader on a host GPU.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cassert>
#include <cstdio>
#include <vector>
#include "ErhaiRB4.h"
static id<MTLLibrary> loadLib(id<MTLDevice> device, NSString *path) {
    NSData *d=[NSData dataWithContentsOfFile:path];
    assert(d.length);
    dispatch_data_t dd=dispatch_data_create(d.bytes,d.length,nullptr,DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    NSError *error=nil;
    id<MTLLibrary> lib=[device newLibraryWithData:dd error:&error];
    if (!lib) NSLog(@"%@",error);
    assert(lib);
    return lib;
}
static id<MTLRenderPipelineState> pipeFor(id<MTLDevice> dev,id<MTLLibrary> lib,bool store) {
    auto p=[[MTLRenderPipelineDescriptor alloc] init];
    p.vertexFunction=[lib newFunctionWithName:store?@"erhai_rb4_vs":@"nm_ycbcr_vs"];
    p.fragmentFunction=[lib newFunctionWithName:store?@"erhai_rb4_store":@"nm_ycbcr_fs"];
    p.colorAttachments[0].pixelFormat=store?MTLPixelFormatR8Unorm:MTLPixelFormatRGBA8Unorm;
    if (store) p.colorAttachments[1].pixelFormat=MTLPixelFormatRG8Unorm;
    NSError *err=nil;
    auto state=[dev newRenderPipelineStateWithDescriptor:p error:&err];
    if (!state) NSLog(@"%@",err);
    assert(state);
    return state;
}
int main(int argc,const char **argv) {
    @autoreleasepool {
        assert(argc==3);
        id<MTLDevice> dev=MTLCreateSystemDefaultDevice();
        assert(dev);
        auto writer=pipeFor(dev,loadLib(dev,@(argv[1])),true);
        auto reader=pipeFor(dev,loadLib(dev,@(argv[2])),false);
        auto queue=[dev newCommandQueue];
        // Same-queue render -> view -> compute -> blit, without a CPU
        // completion wait in between. The host has no A830 UBWC hardware.
        NSError *error=nil;
        auto lib=[dev newLibraryWithSource:
            @"#include <metal_stdlib>\nusing namespace metal;\n"
             "kernel void route(texture2d<float,access::read> a [[texture(0)]],"
             "texture2d<float,access::write> b [[texture(1)]],uint2 gid [[thread_position_in_grid]]){"
             "if(gid.x<b.get_width() && gid.y<b.get_height()) b.write(a.read(gid),gid);}"
            options:nil error:&error];
        if (!lib) NSLog(@"%@",error);
        assert(lib);
        auto compute=[dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"route"] error:&error];
        assert(compute);
        auto sd=[[MTLSamplerDescriptor alloc] init];
        sd.minFilter=sd.magFilter=MTLSamplerMinMagFilterLinear;
        sd.sAddressMode=sd.tAddressMode=MTLSamplerAddressModeClampToEdge;
        auto sampler=[dev newSamplerStateWithDescriptor:sd];
        const float params[12]={0,1,0,1,0,0,0,0,1,1,0,0};
        unsigned total=0;
        for (const auto &shape : std::vector<std::pair<unsigned,unsigned>>{
            {1,1},{53,55},{288,288},{608,288},{608,608},{608,928},{1536,1365}}) {
          @autoreleasepool {
            const auto [w,h]=shape;
            const MTLRegion region=MTLRegionMake2D(0,0,w,h);
            auto tex=[&](MTLPixelFormat format) {
                auto d=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                    width:w height:h mipmapped:NO];
                d.storageMode=MTLStorageModeShared; d.allowGPUOptimizedContents=NO;
                d.usage=MTLTextureUsageShaderRead|MTLTextureUsageRenderTarget;
                if (format==MTLPixelFormatRGBA8Unorm)d.usage|=MTLTextureUsagePixelFormatView;
                return [dev newTextureWithDescriptor:d];
            };
            auto a=tex(MTLPixelFormatR8Unorm),b=tex(MTLPixelFormatRG8Unorm);
            auto src=tex(MTLPixelFormatRGBA8Unorm),mid=tex(MTLPixelFormatRGBA8Unorm);
            auto dst=tex(MTLPixelFormatRGBA8Unorm);
            const size_t pitch=w*4+32;
            std::vector<uint8_t> in(pitch*h,0xd3),out(pitch*h,0x99);
            std::vector<uint8_t> g(size_t(w)*h), br(size_t(w)*h*2);
            for (unsigned round=0;round<2;round++) {
                for(unsigned y=0;y<h;y++) for(unsigned x=0;x<w;x++) {
                    auto p=&in[y*pitch+x*4];
                    p[0]=x+13*y+round*49;p[1]=y+11*x;p[2]=x^(y*29);
                    p[3]=round?(x+y)&255:255;
                }
                [src replaceRegion:region mipmapLevel:0 withBytes:in.data() bytesPerRow:pitch];
                auto cb=[queue commandBuffer];
                for(unsigned cycle=0;cycle<2;cycle++) {
                    auto rp=[MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture=a;rp.colorAttachments[1].texture=b;
                    for(unsigned i=0;i<2;i++) {
                        rp.colorAttachments[i].loadAction=MTLLoadActionDontCare;
                        rp.colorAttachments[i].storeAction=MTLStoreActionStore;
                    }
                    auto enc=[cb renderCommandEncoderWithDescriptor:rp];
                    [enc setRenderPipelineState:writer];
                    [enc setFragmentTexture:cycle?mid:src atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [enc endEncoding];
                    auto read=[MTLRenderPassDescriptor renderPassDescriptor];
                    read.colorAttachments[0].texture=cycle?dst:mid;
                    read.colorAttachments[0].loadAction=MTLLoadActionDontCare;
                    read.colorAttachments[0].storeAction=MTLStoreActionStore;
                    enc=[cb renderCommandEncoderWithDescriptor:read];
                    [enc setRenderPipelineState:reader];
                    [enc setFragmentTexture:a atIndex:0];[enc setFragmentTexture:b atIndex:1];
                    [enc setFragmentSamplerState:sampler atIndex:0];
                    [enc setFragmentBytes:params length:sizeof(params) atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [enc endEncoding];
                }
                [cb commit];
                auto view=[dst newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
                auto td=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                    width:w height:h mipmapped:NO];
                td.storageMode=MTLStorageModePrivate;
                td.usage=MTLTextureUsageShaderRead|MTLTextureUsageShaderWrite;
                auto tmp=[dev newTextureWithDescriptor:td];
                auto mip=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                    width:w height:h mipmapped:YES];
                mip.storageMode=MTLStorageModeShared;
                mip.usage=MTLTextureUsageShaderRead;
                auto copied=[dev newTextureWithDescriptor:mip];
                assert(view && tmp && copied);
                auto consumer=[queue commandBuffer];
                auto c=[consumer computeCommandEncoder];
                [c setComputePipelineState:compute];
                [c setTexture:view atIndex:0];[c setTexture:tmp atIndex:1];
                [c dispatchThreadgroups:MTLSizeMake((w+7)/8,(h+7)/8,1)
                   threadsPerThreadgroup:MTLSizeMake(8,8,1)];
                [c endEncoding];
                auto blit=[consumer blitCommandEncoder];
                [blit copyFromTexture:tmp sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                           sourceSize:region.size toTexture:copied destinationSlice:0 destinationLevel:0
                    destinationOrigin:MTLOriginMake(0,0,0)];
                if (copied.mipmapLevelCount>1)[blit generateMipmapsForTexture:copied];
                [blit endEncoding];
                [consumer commit];[consumer waitUntilCompleted];
                assert(consumer.status==MTLCommandBufferStatusCompleted && cb.status==MTLCommandBufferStatusCompleted);
                if (w>=2 && h>=2 && !(w%2) && !(h%2)) {
                    uint8_t down[4]={};
                    [copied getBytes:down bytesPerRow:4 fromRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:1];
                    assert(down[3]==255);
                    for(unsigned channel=0;channel<3;++channel) {
                        int sum=in[channel]+in[4+channel]+in[pitch+channel]+in[pitch+4+channel];
                        assert(abs(sum-4*down[channel])<=4);
                    }
                }
                [copied getBytes:out.data() bytesPerRow:pitch fromRegion:region mipmapLevel:0];
                [a getBytes:g.data() bytesPerRow:w fromRegion:region mipmapLevel:0];
                [b getBytes:br.data() bytesPerRow:2*w fromRegion:region mipmapLevel:0];
                for(unsigned y=0;y<h;y++) for(unsigned x=0;x<w;x++) {
                    size_t i=y*w+x;
                    auto p=&in[y*pitch+x*4], q=&out[y*pitch+x*4];
                    if (g[i]!=p[1] || br[i*2]!=p[2] || br[i*2+1]!=p[0] ||
                        memcmp(p,q,3) || q[3]!=255) {
                        fprintf(stderr,"Mismatch %ux%u at %u,%u RGB %u %u %u -> %u %u %u -> %u %u %u %u\n",
                            w,h,x,y,p[0],p[1],p[2],g[i],br[i*2],br[i*2+1],q[0],q[1],q[2],q[3]);
                        return 2;
                    }
                    total++;
                }
            }
            printf("PASS two GPU cycles %ux%u opaque and varying alpha\n",w,h);
          }
        }
        printf("PASS %u pixels, view/compute/blit/mips, RGB exact, implicit alpha 255\n",total);
    }
}
