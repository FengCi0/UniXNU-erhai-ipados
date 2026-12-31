// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "../../drivers/ShengUfs/ErhaiDual.h"

namespace install {
using namespace erhai_dual;
constexpr size_t block=4096;
constexpr uint64_t diskBlocks=124196864;
constexpr uint64_t androidBlocks=first-android;
constexpr uint64_t ipadBlocks=end-first;
constexpr uint64_t step=4096; // 16 MiB
constexpr size_t partBytes=step*block;
constexpr unsigned total=root/step;
constexpr unsigned bitmapBlocks=unsigned(store-pages-1);
constexpr unsigned provisionBlocks=1+bitmapBlocks;
constexpr uint64_t storeOffset=data-first;
constexpr uint64_t logOffset=ipadBlocks-8192;
constexpr unsigned sectors=11;
constexpr unsigned captureBytes=sectors*block;
static_assert(total==939 && total*step==root && step<root && storeOffset>=root+1024);
static_assert(provisionBlocks==1713 && storeOffset+store==ipadBlocks-reserve);
static_assert(end+5==diskBlocks && first==63907840 && first+ipadBlocks==end);

inline bool equal(const uint8_t *a,const uint8_t *b,size_t n) {
    for(size_t i=0;i<n;i++) if(a[i]!=b[i])return false;
    return true;
}
// A fixed four-block plan with the secondary copy first and its header last.
// A staged interruption never invalidates both headers. No PMBR, LUN 0
// partition data or table padding is included in the write set.
constexpr uint64_t order[]={end,diskBlocks-1,2,1};
constexpr unsigned indexes[]={6,10,2,1};
constexpr bool gptTarget(uint64_t start,size_t bytes) {
    return bytes==block && (start==1 || start==2 || start==end || start==diskBlocks-1);
}
inline bool allowedTransition(const uint8_t *before,const uint8_t *after) {
    if(!equal(before,after,block))return false;
    for(unsigned j=0;j<2;j++) {
        const unsigned h=j?10:1, t=j?6:2;
        const auto a=before+h*block,b=after+h*block;
        if(!equal(a,b,16)||!equal(a+20,b+20,68)||!equal(a+92,b+92,block-92))return false;
        const auto x=before+t*block,y=after+t*block;
        if(!equal(x,y,14*128+40) || !equal(x+14*128+48,y+14*128+48,80) ||
           !equal(x+16*128,y+16*128,4*block-16*128))return false;
    }
    return equal(after+2*block,after+6*block,4*block);
}

template<class Device> int applyGpt(Device &io,const uint8_t *before,const uint8_t *after,uint8_t *current) {
    if(!allowedTransition(before,after))return 31;
    if(!io.capture(current) || !equal(current,before,captureBytes))return 32;
    for(unsigned n=0;n<4;n++) {
        const auto k=indexes[n];
        if (!gptTarget(order[n],block) || !io.write(order[n],after+k*block,block))return 33+n;
        if (!io.capture(current))return 37+n;
        for(unsigned j=0;j<sectors;j++) {
            bool done=false;
            for(unsigned index=0;index<=n;index++) if(j==indexes[index])done=true;
            if(!equal(current+j*block,(done?after:before)+j*block,block))return 41+n;
        }
    }
    return equal(current,after,captureBytes)?0:45;
}
inline bool ipadTarget(uint64_t rel,size_t len) {
    if(!len || len%block || rel>=ipadBlocks || len/block>ipadBlocks-rel)return false;
    // The only permitted writes are an exact materialized root chunk, its
    // first withheld manifest, the overlay metadata and two log halves.
    if(rel==0 && len==block)return true;
    if(rel==1 && len==partBytes-block)return true;
    if(rel>0 && rel<root && rel%step==0 && len==partBytes)return true;
    if(rel==storeOffset && len==provisionBlocks*block)return true;
    return (rel==logOffset || rel==logOffset+step) && len==partBytes;
}
} // namespace install
