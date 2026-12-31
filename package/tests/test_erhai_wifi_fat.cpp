// SPDX-License-Identifier: BSD-2-Clause-Patent
// A regular host FAT image behind a strict, read-only fake NativeUfs.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include "ErhaiWifiPolicy.h"

#include <vector>

static FILE *volume;
static uint64_t blocks, first=564;
static uint32_t lun=4, reads;
static std::vector<uint8_t> gOdmBdwlan, gOdmRegdb;
static bool gCorruptOdmBdwlan=false;
static bool gOfferFakeAmss=false;
static std::vector<uint8_t> gFakeAmss;

extern "C" int native_ufs_part_find(const char *name,uint32_t *l,uint64_t *at,uint64_t *n) {
    assert(!strcmp(name,"modem_a"));
    *l=lun; *at=first; *n=blocks;
    return 1;
}
extern "C" int native_ufs_part_read(uint32_t l,uint64_t pos,uint32_t count,void *dst) {
    assert(l==4 && pos>=first && pos-first<blocks && count>0 && count<=256);
    assert(count<=blocks-(pos-first));
    ++reads;
    return !fseeko(volume,(pos-first)*4096,SEEK_SET) && fread(dst,4096,count,volume)==count;
}
static std::vector<uint8_t> loadHostFile(const char *path) {
    FILE *fp=fopen(path,"rb");
    assert(fp);
    assert(!fseeko(fp,0,SEEK_END));
    const off_t sz=ftello(fp);
    assert(sz>0);
    assert(!fseeko(fp,0,SEEK_SET));
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    assert(fread(buf.data(),1,buf.size(),fp)==buf.size());
    fclose(fp);
    return buf;
}
static int hostOdmFallback(const char *name,const uint8_t **data,uint32_t *size) {
    if (!strcmp(name,"bdwlan.elf") && !gOdmBdwlan.empty()) {
        *data=gOdmBdwlan.data();
        *size=uint32_t(gOdmBdwlan.size());
        return 1;
    }
    if (!strcmp(name,"regdb.bin") && !gOdmRegdb.empty()) {
        *data=gOdmRegdb.data();
        *size=uint32_t(gOdmRegdb.size());
        return 1;
    }
    if (gOfferFakeAmss && !strcmp(name,"amss20.bin") && !gFakeAmss.empty()) {
        *data=gFakeAmss.data();
        *size=uint32_t(gFakeAmss.size());
        return 1;
    }
    if (data) *data=nullptr;
    if (size) *size=0;
    return 0;
}

int main(int argc,char **argv) {
    namespace policy=sm8750wifi::erhai;
    assert(argc==3 || argc==6 || argc==7);
    const unsigned expected=unsigned(strtoul(argv[2],nullptr,0));
    bool useFallback=false;
    unsigned expectedOdm=0;
    if (argc>=6) {
        useFallback=true;
        expectedOdm=unsigned(strtoul(argv[3],nullptr,0));
        gOdmBdwlan=loadHostFile(argv[4]);
        gOdmRegdb=loadHostFile(argv[5]);
        if (argc==7) {
            if (!strcmp(argv[6],"corrupt-odm")) {
                gCorruptOdmBdwlan=true;
                gOdmBdwlan.back()^=1u;
            } else if (!strcmp(argv[6],"fake-amss")) {
                gOfferFakeAmss=true;
                gFakeAmss.assign(policy::images[0].bytes,0x5au);
            } else {
                assert(false && "unknown mode");
            }
        }
    }
    assert(!policy::isOdmImage("amss20.bin") && !policy::isOdmImage("phy_ucode20.elf") &&
           !policy::isOdmImage("aux_ucode20.elf") && !policy::isOdmImage("qdss_trace_config_v2.cfg") &&
           policy::isOdmImage("bdwlan.elf") && policy::isOdmImage("regdb.bin"));
    struct stat st{};
    assert(!stat(argv[1],&st) && S_ISREG(st.st_mode) && !(st.st_size%4096));
    volume=fopen(argv[1],"rb");
    assert(volume);
    blocks=uint64_t(st.st_size)/4096;
    lun=6;
    assert(sm8750_wifi_firmware_open(nullptr)==Sm8750WifiFwRange && !reads);
    lun=4;
    first=UINT64_MAX;
    assert(sm8750_wifi_firmware_open(nullptr)==Sm8750WifiFwRange && !reads);
    first=564;
    assert(!sm8750_wifi_firmware_open(nullptr));
    assert(sm8750_wifi_firmware_stat("../regdb.bin",nullptr,nullptr)==Sm8750WifiFwNotFound);
    assert(sm8750_wifi_firmware_stat("unknown",nullptr,nullptr)==Sm8750WifiFwNotFound);
    policy::VerifiedImages images{};
    int rc=images.load([](uint32_t bytes){return static_cast<uint8_t *>(malloc(bytes));},
                       useFallback?hostOdmFallback:nullptr);
    assert(images.verified==expected);
    assert(images.odmUsed==expectedOdm);
    assert((expected==63)==(rc==0));
    if (expected==0x3e || gCorruptOdmBdwlan) assert(rc==-8);
    if (!useFallback && expected==0x27) assert(rc==Sm8750WifiFwNotFound || rc==Sm8750WifiFwRange);
    uint8_t one=0;
    assert(sm8750_wifi_firmware_read("amss20.bin",UINT64_MAX,&one,1)==Sm8750WifiFwRange);
    sm8750_wifi_firmware_close();
    fclose(volume);
    if (!rc) {
        for (const auto &f:policy::images) {
            assert(images.size(f.name)==f.bytes);
            assert(!images.read(f.name,f.bytes-1,&one,1));
            assert(images.read(f.name,f.bytes,&one,1)==Sm8750WifiFwRange);
        }
    } else assert(images.read("amss20.bin",0,&one,1)==Sm8750WifiFwNotReady);
    images.release([](uint8_t *p,uint32_t){free(p);});
    assert(!images.verified && !images.odmUsed);
    uint32_t base[8];
    for(unsigned i=0;i<8;++i) base[i]=0x61000+0x100*i;
    for(unsigned i=0;i<8;++i) {
        for(unsigned j=0;j<8;++j)
            assert(policy::canVote(base,sm8750wifi::kRails[i].cmdDb,base[j])==(i==j && i<6));
        assert(!policy::separateBcm(base,base[i]+4));
    }
    assert(policy::separateBcm(base,0x80000));
    for(unsigned i=6;i<8;++i) {
        auto saved=base[i];
        base[i]=base[1]+8;
        assert(!policy::canVote(base,"ldof2",base[1]));
        base[i]=0;
        assert(!policy::uniqueRails(base));
        base[i]=saved;
    }
    printf("PASS modem_a/image/peach verified=%02x odm=%02x rc=%d, %u bounded reads, no PHY alias votes\n",
           expected,expectedOdm,rc,reads);
}
