// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "MemoryMapLib.c"
#include "MemoryWindow.h"

#define MiB (1ULL<<20)
#define GiB (1ULL<<30)
static unsigned char blob[EM_MAX_FDT_SIZE];
static EFI_MEMORY_DESCRIPTOR map[128];
static UINT8 excluded[64*16], outside[64*16];
int main(int argc,char **argv) {
    assert(argc==2 || argc==3);
    FILE *in=fopen(argv[1],"rb"); assert(in);
    size_t n=fread(blob,1,sizeof(blob),in);fclose(in);assert(n>40 && n<sizeof(blob));
    struct em_memory_layout r;
    assert(em_parse_fdt(blob,n,kErhaiBoardReserved,ERHAI_BOARD_RESERVED_COUNT,&r));
    assert(ErhaiPrepareMap(blob));
    assert(r.dram_size==16*GiB && r.main_span<=14*GiB && r.main_usable>13*GiB);
    UINTN num=0;
    for(UINTN i=0; i<mRegionCount; ++i) {
        EFI_MEMORY_REGION_DESCRIPTOR *a=&gMemoryDescriptor[i];
        if (a->Address>=0x80000000ULL) {
            for (UINTN j=0; j<i; ++j) {
                EFI_MEMORY_REGION_DESCRIPTOR *b=&gMemoryDescriptor[j];
                assert(a->Address+a->Length<=b->Address || b->Address+b->Length<=a->Address);
            }
        }
        if(a->HobOption!=AddMem || a->Address<0x80000000ULL)continue;
        assert(!(a->Address%4096) && !(a->Length%4096));
        map[num++]=(EFI_MEMORY_DESCRIPTOR){a->MemoryType,a->Address,0,a->Length/4096,0};
    }
    // Emit a host-only fixture from descriptors, excluding any FDT content.
    if(argc==3) {
        FILE *regs=fopen(argv[2],"wx");assert(regs);
        for(UINTN i=0;i<num;++i) {
            assert(fprintf(regs,"    {%u,0x%llxULL,0,%llu,0},\n",
                   (unsigned)map[i].Type,(unsigned long long)map[i].PhysicalStart,
                   (unsigned long long)map[i].NumberOfPages)>0);
        }
        assert(fclose(regs)==0);
    }
    UINT64 lo=0,hi=0,bytes=0,amount=0,miss=0,rest=0;
    UINTN step=sizeof(map[0]),len=num*step,block=32*MiB;
    UINT64 span=DarwinDynamicHighWindowSize(map,len,step,block,256*MiB,16*GiB,6*GiB,&lo,&hi,&bytes);
    assert(span==8*GiB && lo==0x8c0000000ULL && hi==0xac0000000ULL);
    assert(bytes==8*GiB && r.main_usable-bytes>5940*MiB);
    for(UINTN i=0;i<num;++i) if(map[i].PhysicalStart>=4*GiB && map[i].Type==EfiConventionalMemory) {
        assert(map[i].PhysicalStart==0x8c0000000ULL && map[i].NumberOfPages*4096==8*GiB);
    }
    UINT64 offset=0x1004000,head=256*MiB+DARWIN_WINDOW_RESERVE(span);
    UINT64 start=DarwinWindowStart(map,len,step,block,offset,head,span,0,MAX_UINT64,0,&amount);
    assert(start && start>=lo && start-lo<block && amount==8*GiB-offset && start==0x8c1004000ULL);
    UINTN ex=DarwinWindowExclusions(map,len,step,start,span,excluded,64,&miss);
    assert(ex>0 && ex<=64 && span-miss==amount);
    // Replay every page of the loader span. No allocation in holes, RAM outside
    // ABL-granted memory, or retained high firmware ranges, including ramoops.
    for(UINT64 page=start;page<start+span;page+=4096) {
        int valid=0,skip=0;
        for(UINTN i=0;i<r.main_count;i++)
            valid|=(page>=r.main[i].start && page<r.main[i].end);
        for(UINTN i=0;i<ex;i++)skip|=(page>=DarwinRangeBase(excluded,i) &&
            page-DarwinRangeBase(excluded,i)<DarwinRangeSize(excluded,i));
        if(page>=0xac0000000ULL) valid=0; // withheld, even where electrically accessible
        assert(valid!=skip);
        if(page>=0xafff00000ULL && page<0xb00000000ULL)assert(skip);
    }
    UINTN count=DarwinOutsideRangesEx(map,len,step,start,span,4096,4096,TRUE,NULL,0,outside,64,&rest);
    UINT64 low=0;
    for(UINTN i=0;i<count;i++) {
        UINT64 a=DarwinRangeBase(outside,i),b=a+DarwinRangeSize(outside,i);
        assert(b<=start || a>=start+span);
        if (a<0x80000000ULL || b>0x100000000ULL) continue;
        for(UINTN j=0;j<ERHAI_BOARD_RESERVED_COUNT;j++)
            assert(a>=kErhaiBoardReserved[j].end || b<=kErhaiBoardReserved[j].start);
        low+=b-a;
    }
    printf("PASS 16 GiB physical, %llu MiB window, %llu MiB gaps, %llu MiB usable high, %llu MiB candidate outside (before payload and probe), %zu exclusions\n",
        span/MiB,miss/MiB,amount/MiB,low/MiB,ex);
    blob[0]^=1;
    assert(!ErhaiPrepareMap(blob));
    ErhaiLoadMemoryMap(0);
    assert(!mRegionCount);
    return 0;
}
