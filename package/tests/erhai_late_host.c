// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <stdint.h>
#include <stdio.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <Library/MemoryMapLib.h>
#include "MemoryWindow.h"
#include "erhai_late.h"
#define ARM_VM_OUTSIDE_RANGES 64
#define PAGE_SIZE 4096u
#define PAGE_MASK 4095u
#define PAGE_SHIFT 12u
#define MAX(a,b) ((a)>(b)?(a):(b))
#define MIN(a,b) ((a)<(b)?(a):(b))
#define __probable(x) (x)
#define atop(x) ((x)>>12)
#define os_atomic_load(p,o) __atomic_load_n(p,__ATOMIC_RELAXED)
typedef uint64_t pmap_paddr_t;
typedef void *DTEntry;
typedef struct { uint64_t base,end; } range;
static uint64_t gPhysBase=ER_MAIN,mem_size=ER_LIMIT-ER_MAIN,gDramBase=ER_LBASE,gDramSize=ER_LO_BYTES;
static unsigned erhai_late_radix_limit;
static uint64_t arm_vm_outside_base,arm_vm_outside_end;
static unsigned arm_vm_outside_count;
static range arm_vm_outside_table[64];
static unsigned disabled,shortened;
static uint64_t supplied[128],kept[128],saved[128];
static uint64_t valid[ER_EXT_BYTES/4096/64];
static uint64_t *vm_outside_valid=valid;
static uint64_t vm_first_phys=ER_MAIN,vm_last_phys=ER_LIMIT;
static uint64_t vm_outside_first_phys,vm_outside_last_phys;
static unsigned vm_outside_first_index=(ER_LIMIT-ER_MAIN)>>12;
static EFI_MEMORY_DESCRIPTOR map[]={
#include "regions.inc"
};
enum { kSuccess=1 };
static int SecureDTLookupEntry(void *d,const char *s,DTEntry *l){
    assert(!d && !strcmp(s,"/chosen"));*l=map;return 1;
}
static int SecureDTGetProperty(DTEntry e,const char *name,const void **v,unsigned *size){
    assert(e==map);
    if(!strcmp(name,"darwinboot-memory-outside")){
        *v=supplied;*size=sizeof(supplied)-shortened;return 1;
    }
    if(!strcmp(name,"darwinboot-memory-outside-kept")){
        *v=kept;*size=sizeof kept;return 1;
    }
    return -1;
}
static void PE_parse_boot_argn(const char *name,uint32_t *v,size_t size){
    assert(!strcmp(name,"memory-outside") && size==4);
    if(disabled)*v=0;
}
#include "policy.inc"
static void load(void){
    arm_vm_outside_count=0;arm_vm_outside_base=arm_vm_outside_end=0;
    erhai_late_radix_limit=0;
    memset(arm_vm_outside_table,0,sizeof(arm_vm_outside_table));
    arm_vm_outside_init();
    vm_outside_first_phys=arm_vm_outside_base;
    vm_outside_last_phys=arm_vm_outside_end;
}
static void expect_rejection(void){
    load();
    assert(!arm_vm_outside_count && !erhai_late_radix_limit && !arm_vm_outside_end && !arm_vm_outside_base);
    memcpy(supplied,saved,sizeof(saved));memset(kept,0,sizeof(kept));disabled=shortened=0;
}
static uint64_t verify_ranges(void){
    uint64_t sum=0,base,end,last=0;
    for(unsigned i=0;arm_vm_outside_range(i,&base,&end);++i){
        assert(base>=last && base<end && ((base|end)&4095)==0);
        assert((end<=ER_MAIN || base>=ER_LIMIT) && (end<=0xafff00000ULL || base>=0xb00000000ULL));
        for(uint64_t pa=base;pa<end;pa+=4096){
            assert(erhai_ext_permitted(pa));
            uint32_t ix=erhai_ext_page(ER_LBASE,ER_END,pa);
            assert(ix < ER_EXT_BYTES/4096 && !pa_valid(pa));
            assert(pa_index(pa)==vm_outside_first_index+ix);
            assert(pai_to_pa(pa_index(pa))==pa);
            valid[ix/64]|=1ULL<<(ix&63);
            assert(pa_valid(pa) && pa_valid(pa+4095));
        }
        sum+=end-base;last=end;
    }
    assert(!pa_valid(0x9ee00000ULL) && !pa_valid(0xafff00000ULL) &&
        !pa_valid(0xfc800000ULL) && !pa_valid(ER_END) && !pa_valid(0x878000000ULL));
    memset(valid,0,sizeof(valid));
    return sum;
}
int main(int argc,char **argv){
    assert(argc==2);
    uint64_t total=0;
    unsigned count=DarwinOutsideRangesEx(map,sizeof(map),sizeof(map[0]),ER_MAIN,ER_LIMIT-ER_MAIN,4096,4096,TRUE,NULL,0,(uint8_t*)supplied,64,&total);
    assert(count>8 && count<64);
    memcpy(saved,supplied,sizeof(saved));
    FILE *out=fopen(argv[1],"wb");assert(out&&fwrite(supplied,sizeof(supplied),1,out)==1);fclose(out);
    load();
    assert(erhai_late_radix_limit==ER_PP_LIMIT);
    uint64_t bytes=verify_ranges();
    assert(bytes>6900ULL*1024*1024 && bytes<=total);
    for(unsigned i=0;i<ER_EXT_BYTES/4096;i++){
        uint64_t pa=erhai_ext_pa(ER_LBASE,ER_END,i);
        assert(erhai_ext_page(ER_LBASE,ER_END,pa)==i);
        assert(pa<ER_MAIN||pa>=ER_LIMIT);
        assert(pa_index(pa)==i+vm_outside_first_index);
    }
    for(uint64_t p=ER_MAIN;p<ER_LIMIT;p+=4096){
        assert(erhai_ext_page(ER_LBASE,ER_END,p)==ER_OUT_NONE);
        assert(pai_to_pa(pa_index(p))==p);
    }
    printf("PASS 4,194,304 indexed pages, no aliases, %u grant ranges, %llu late pages in fixture\n",arm_vm_outside_count,(unsigned long long)(bytes/4096));
    kept[0]=ER_LIMIT+8192;kept[1]=40960;
    load();assert(verify_ranges()==bytes-kept[1]);memset(kept,0,sizeof(kept));
    shortened=1;expect_rejection();
    disabled=1;expect_rejection();
    mem_size-=4096;expect_rejection();mem_size+=4096;
    gPhysBase-=4096;expect_rejection();gPhysBase+=4096;
    gDramSize-=4096;expect_rejection();gDramSize+=4096;
    kept[0]=~0ULL-4095;kept[1]=8192;expect_rejection();
    supplied[1]++;expect_rejection();
    supplied[0]=ER_MAIN;supplied[1]=4096;expect_rejection();
    supplied[0]=~0ULL-4095;supplied[1]=8192;expect_rejection();
    supplied[0]=supplied[1]=0;expect_rejection();
    supplied[2]=supplied[0];expect_rejection();
    memset(supplied,0,sizeof(supplied));expect_rejection();
    memset(supplied,0,sizeof(supplied));supplied[0]=0xafff00000ULL;supplied[1]=1ULL<<20;expect_rejection();
    assert(erhai_ext_pa(ER_LBASE,ER_END,(uint32_t)(ER_EXT_BYTES/4096))==UINT64_MAX);
    assert(erhai_ext_page(ER_LBASE,ER_END,0x100000000ULL)==ER_OUT_NONE);
    assert(erhai_ext_page(ER_LBASE,ER_END,ER_LIMIT-1)==ER_OUT_NONE);
    assert(erhai_ext_page(ER_LBASE,ER_END,ER_END)==ER_OUT_NONE);
    puts("PASS 13 malformed, disabled or mismatched layouts, explicit keepout, RAM holes, high-page canonical range");
    return 0;
}
