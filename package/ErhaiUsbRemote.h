// SPDX-License-Identifier: BSD-2-Clause-Patent
// Developer-only tethered display. No address, file name or arbitrary HID
// report crosses this protocol. Arguments are included in the signature.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace erhai_usb {
struct Gesture {
    uint32_t token, x0, y0, x1, y1, ms;
};
struct RemoteRequest {
    unsigned scale;
    Gesture gesture;
};
constexpr unsigned panelW=3392, panelH=2400, headerBytes=16;
constexpr uint64_t frameLifetimeMs=10000;
constexpr uint32_t bodyBytes(unsigned factor) {
    return factor==2 || factor==4 || factor==8 ?
        headerBytes+2u*(panelW/factor)*(panelH/factor) : 0;
}
constexpr unsigned maxBody=bodyBytes(2);
inline bool number(const uint8_t *p,unsigned n,unsigned &i,uint32_t &value) {
    if (i>=n || p[i]<'0' || p[i]>'9') return false;
    const unsigned begin=i;
    uint32_t a=0;
    while (i<n && p[i]>='0' && p[i]<='9') {
        unsigned digit=p[i++]-'0';
        if (a>(UINT32_MAX-digit)/10u) return false;
        a=a*10u+digit;
    }
    if (p[begin]=='0' && i-begin!=1) return false;
    value=a;
    return true;
}
inline bool decodeRequest(const uint8_t *p,unsigned n,RemoteRequest &req) {
    req={};
    if (n<7 || n>48 || p[5]!=' ') return false;
    unsigned at=6;
    if (!__builtin_memcmp(p,"FRAME",5))
        return number(p,n,at,req.scale) && at==n && bodyBytes(req.scale);
    if (__builtin_memcmp(p,"TOUCH",5)) return false;
    auto &g=req.gesture;
    return number(p,n,at,g.token) && g.token &&
           at<n && p[at++]==' ' && number(p,n,at,g.x0) && g.x0<panelW &&
           at<n && p[at++]==' ' && number(p,n,at,g.y0) && g.y0<panelH &&
           at<n && p[at++]==' ' && number(p,n,at,g.x1) && g.x1<panelW &&
           at<n && p[at++]==' ' && number(p,n,at,g.y1) && g.y1<panelH &&
           at<n && p[at++]==' ' && number(p,n,at,g.ms) && g.ms>=32 && g.ms<=1200 && at==n;
}

struct FramePermit {
    uint32_t value, inputGeneration;
    uint64_t when;
    void revoke() { value=0;inputGeneration=0;when=0; }
    void issue(uint32_t token,uint64_t now,uint32_t reports) {
        value=token;when=now;inputGeneration=reports;
    }
    bool consume(uint32_t token,uint64_t now,uint32_t reports) {
        const bool valid=value && value==token && now>=when &&
                         now-when<frameLifetimeMs && inputGeneration==reports;
        revoke();
        return valid;
    }
};
inline void put16(uint8_t *p,uint32_t x) {p[0]=uint8_t(x);p[1]=uint8_t(x>>8);}
inline void put32(uint8_t *p,uint32_t x) {put16(p,x);put16(p+2,x>>16);}
inline uint32_t adler(const uint8_t *p,uint32_t len) {
    uint32_t a=1,b=0;
    while (len) {
        uint32_t n=len>4096?4096:len;
        len-=n;
        while(n--) {a+=*p++;b+=a;}
        a%=65521u;b%=65521u;
    }
    return (b<<16)|a;
}
// Only sample the visible opaque colour channels of an exact native
// single-plane BGRA frame. Never copy row padding or the alpha byte.
inline bool sample(uint8_t *out,uint32_t capacity,unsigned factor,const uint8_t *src,
                   uint64_t bytes,uint64_t offset,uint32_t stride,uint32_t width,uint32_t height) {
    const unsigned need=bodyBytes(factor);
    if (!out || !src || !need || capacity<need || width!=panelW || height!=panelH ||
        stride<4*panelW || (stride&63u) || stride>65535u || (offset&63u) || offset>bytes ||
        bytes>64ull*1024*1024 || uint64_t(panelH-1)*stride+4*panelW>bytes-offset) return false;
    uint8_t *d=out+headerBytes;
    for (unsigned y=factor/2;y<panelH;y+=factor) {
        const uint8_t *row=src+offset+uint64_t(y)*stride;
        for (unsigned x=factor/2;x<panelW;x+=factor) {
            const uint8_t *c=row+4*x;
            const uint32_t pixel=(uint32_t(c[2]&248u)<<8)|(uint32_t(c[1]&252u)<<3)|(c[0]>>3);
            put16(d,pixel);d+=2;
        }
    }
    return d==out+need;
}
inline bool sealFrame(uint8_t *out,uint32_t capacity,unsigned factor,uint32_t token) {
    const unsigned need=bodyBytes(factor);
    if (!out || !need || capacity<need || !token) return false;
    __builtin_memcpy(out,"ERF1",4);
    put32(out+4,token);
    put16(out+8,panelW/factor);put16(out+10,panelH/factor);
    put32(out+12,adler(out+headerBytes,need-headerBytes));
    return true;
}
} // namespace erhai_usb
