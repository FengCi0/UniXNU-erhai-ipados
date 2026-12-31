// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise installer transactions in RAM only. No system or device operations.
#include "../erhai-dual/LayoutOps.h"
#include "PersistOverlay.h"
#include <cassert>
#include <fstream>
#include <cstdio>
#include <cstring>
using namespace install;
static uint8_t old[captureBytes], proposed[captureBytes], current[captureBytes], checked[captureBytes];
static void load(const char *path,void *dst,size_t n) {
    std::ifstream f(path,std::ios::binary);
    assert(f.read((char *)dst,n));
}
static bool valid(unsigned header,unsigned table) {
    uint8_t h[92];
    memcpy(h,current+header*block,92);
    uint32_t saved=persist::get32(h+16);
    memset(h+16,0,4);
    return persist::crc32(h,92)==saved &&
        persist::crc32(current+table*block,4096)==persist::get32(h+88);
}
static void healthy() {
    assert(valid(1,2) || valid(10,6));
    assert(equal(old,current,block));
    for(unsigned i:{2,6}) {
        assert(equal(old+i*block,current+i*block,14*128));
        assert(equal(old+(i+1)*block,current+(i+1)*block,3*block));
    }
}
struct Disk {
    unsigned writes=0,cut=9,bytes=block;
    bool capture(uint8_t *p){memcpy(p,current,sizeof current);return true;}
    bool write(uint64_t lba,const uint8_t *p,size_t n){
        assert(writes<4 && gptTarget(lba,n) && lba==order[writes] && n==block);
        const unsigned i=indexes[writes];
        assert(p==proposed+i*block);
        const bool broken=(writes++==cut);
        memcpy(current+i*block,p,broken?bytes:block);
        healthy();
        return !broken;
    }
};
int main(int argc,char **argv) {
    assert(argc==4);
    load(argv[1],old,sizeof old);load(argv[2],proposed,sizeof proposed);
    unsigned runs=0;
    for(unsigned k=0;k<4;k++){
        for(unsigned cut:{0u,1u,16u,20u,64u,92u,512u,1024u,1792u,1833u,1840u,1856u,1936u,2048u,4095u,4096u}) {
            memcpy(current,old,sizeof current);
            Disk d{0,k,cut};assert(applyGpt(d,old,proposed,checked)!=0);
            assert(d.writes==k+1);healthy();++runs;
        }
    }
    memcpy(current,old,sizeof old);
    Disk clean{};
    assert(!applyGpt(clean,old,proposed,checked) && clean.writes==4);
    assert(valid(1,2)&&valid(10,6)&&equal(current,proposed,captureBytes));
    Disk repeated{};assert(applyGpt(repeated,old,proposed,checked)==32 && !repeated.writes);
    for(unsigned i=0;i<sectors;i++) {
        memcpy(current,old,sizeof old);
        current[block*i+5]^=1;
        Disk changed{};
        assert(applyGpt(changed,old,proposed,checked)==32 && !changed.writes);
    }
    printf("PASS %u interrupted writes (one GPT always intact), stale state rejection, no PMBR/partitions in write set\n",runs);
    uint8_t h[block], expected[block];
    load(argv[3],h,block);
    uint64_t generation=0;
    assert(!persist::checkHeader(h,pages,h+24,&generation));
    assert(generation==1 && persist::windowBlocks(pages)==store && persist::bitmapBlocks(pages)==bitmapBlocks);
    persist::encodeHeader(expected,pages,h+24,1);
    assert(equal(expected,h,block));
    assert(!ipadTarget(0,partBytes) && !ipadTarget(0,0) && !ipadTarget(0,1));
    assert(ipadTarget(0,block) && ipadTarget(1,partBytes-block));
    for(unsigned i=1;i<total;i++)assert(ipadTarget(step*i,partBytes));
    assert(ipadTarget(storeOffset,provisionBlocks*block) && !ipadTarget(storeOffset,partBytes));
    assert(!ipadTarget(root,partBytes)&&!ipadTarget(ipadBlocks,partBytes)&&!ipadTarget(~0ULL,block));
    assert(!ipadTarget(storeOffset+provisionBlocks,block));
    assert(ipadTarget(logOffset,partBytes) && ipadTarget(logOffset+step,partBytes));
    puts("PASS new header byte-identical to kernel encoder; only root, blank store metadata and log slices allowed");
}
