// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace erhai_rb4 {
enum Result : unsigned { Accepted, Object, Geometry, Usage, PlaneCount, Luma, Chroma, Pitch, Conversion };
struct Request {
    uint64_t width,height,levels,slices,depth,samples;
    bool texture2d;
    uint64_t usage;
    uint32_t id;
    uint64_t planes,yWidth,yHeight,uvWidth,uvHeight,yBytes,uvBytes,yPitch,uvPitch;
    bool widget=false;
};
inline bool candidate(bool supportedRole,uint64_t format,unsigned plane,uint32_t fourcc) {
    return supportedRole && format==542 && plane==0 && fourcc==0x5f524234u;
}
inline bool writable(const Request &r) {return r.widget && r.usage==5;}
inline Result check(const Request &r) {
    if (!r.id || !r.texture2d) return Object;
    if (!r.width || !r.height || r.width>1536 || r.height>1536 || r.width*r.height>2097152 ||
        r.levels>1 || r.depth>1 || r.samples>1 || r.slices>1) return Geometry;
    if ((r.usage & ~uint64_t(0x11)) && !writable(r)) return Usage;
    if (r.planes!=2) return PlaneCount;
    if (r.yWidth!=r.width || r.yHeight!=r.height || r.yBytes!=1) return Luma;
    if (r.uvWidth!=r.width || r.uvHeight!=r.height || r.uvBytes!=2) return Chroma;
    if (r.yPitch<r.width || r.uvPitch<r.width*2 || r.yPitch>16384 || r.uvPitch>16384) return Pitch;
    return Accepted;
}

// Exact row bounds, even for IOSurfaces with no padding after the last row.
// Both shadow BOs and both destination intervals must pass before any store.
struct Rows {
    size_t offset, stride, bytes;
    bool fits(size_t extent,size_t height) const {
        return height && bytes && stride>=bytes && offset<=extent && bytes<=extent-offset &&
               height-1 <= (extent-offset-bytes)/stride;
    }
    size_t end(size_t height) const {return offset+(height-1)*stride+bytes;}
};
struct Transfer {
    size_t width,height;
    Rows g,br;
    bool fits(size_t size) const {
        return width && height && width<=1536 && height<=1536 && width*height<=2097152 &&
               g.bytes==width && br.bytes==width*2 && g.fits(size,height) && br.fits(size,height) &&
               (g.end(height)<=br.offset || br.end(height)<=g.offset);
    }
    bool publish(uint8_t *dst,size_t size,const uint8_t *a,size_t an,size_t ap,
                 const uint8_t *b,size_t bn,size_t bp) const {
        if (!dst || !a || !b || !fits(size) ||
            !Rows{0,ap,width}.fits(an,height) || !Rows{0,bp,2*width}.fits(bn,height)) return false;
        for (size_t i=0;i<height;++i) {
            memcpy(dst+g.offset+i*g.stride,a+i*ap,width);
            memcpy(dst+br.offset+i*br.stride,b+i*bp,2*width);
        }
        return true;
    }
};

// Fixed sampling grid in active pixels, independent of row padding.
// Keep the raw three-byte samples in the process (never in telemetry).
// A high seed alone is not evidence that the second plane is current.
struct Samples {
    uint8_t g[64], br[128];
    unsigned differences(const Samples &previous) const {
        return (memcmp(g,previous.g,sizeof g)!=0 ? 1u : 0u) |
               (memcmp(br,previous.br,sizeof br)!=0 ? 2u : 0u);
    }
};
inline bool samplePlanes(const Transfer &map,const uint8_t *base,size_t size,Samples &out) {
    if (!base || !map.fits(size)) return false;
    for (unsigned y=0;y<8;++y) {
        const size_t row=(2*y+1)*map.height/16;
        for (unsigned x=0;x<8;++x) {
            const size_t col=(2*x+1)*map.width/16;
            const unsigned i=8*y+x;
            out.g[i]=base[map.g.offset+row*map.g.stride+col];
            const size_t q=map.br.offset+row*map.br.stride+col*2;
            out.br[2*i]=base[q];out.br[2*i+1]=base[q+1];
        }
    }
    return true;
}
}
