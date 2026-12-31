// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-only driver replay. The test volume is a regular file on the host.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include "Sm8750AdspFirmware.c"

static FILE *media;
static uint64_t blocks;
static unsigned lookups,reads;
static int present;
enum { first=314 };
int native_ufs_part_find(const char *name,uint32_t *lun,uint64_t *lba,uint64_t *count) {
    assert(!strcmp(name,"modem_a"));
    ++lookups;
    *lun=4; *lba=first; *count=blocks;
    return present;
}
int native_ufs_part_read(uint32_t lun,uint64_t lba,uint32_t count,void *dst) {
    assert(lun==4 && lba>=first && lba-first<blocks && count && count<=256 && count<=blocks-(lba-first));
    ++reads;
    return !fseeko(media,(lba-first)*4096,SEEK_SET) && fread(dst,4096,count,media)==count;
}
static void image(const char *name,uint64_t base,uint64_t capacity) {
    void *file=NULL;uint64_t size=0;
    assert(sm8750_fw_open(name,&file,&size)==0);
    QcomMdtImage elf;
    assert(qcom_mdt_parse(&elf,size,sm8750_fw_read,file)==QcomMdtOk);
    assert(qcom_mdt_span(&elf)<=capacity);
    uint64_t n=qcom_mdt_metadata_size(&elf);
    assert(n && n<=size);
    uint8_t *m=malloc(n);
    assert(m && qcom_mdt_metadata(&elf,sm8750_fw_read,file,m,n)==QcomMdtOk);
    free(m);
    unsigned loaded=0;
    for(unsigned i=0;i<elf.count;++i) if(elf.segment[i].load) {
        const QcomMdtSegment *s=&elf.segment[i];
        uint64_t off=0;
        assert(!qcom_mdt_place(&elf,i,base,capacity,&off));
        assert(off<=capacity && s->memory_size<=capacity-off);
        if(s->file_size) {
            uint8_t *data=malloc(s->file_size);
            assert(data && !sm8750_fw_read(file,s->file_offset,data,s->file_size));
            free(data);
        }
        ++loaded;
    }
    assert(loaded);
    printf("PASS %s %u segments, %llu bytes\n",name,loaded,(unsigned long long)size);
    sm8750_fw_close(file);
}
int main(int argc,char **argv) {
    assert(argc==2);
    struct stat st;
    assert(!stat(argv[1],&st) && S_ISREG(st.st_mode) && st.st_size>0 && !(st.st_size%4096));
    media=fopen(argv[1],"rb");
    assert(media);
    blocks=st.st_size/4096;
    void *file=NULL;
    uint64_t size=0;
    assert(sm8750_fw_open("modem:adsp",&file,&size)==ENXIO);
    assert(lookups==1 && reads==0);
    assert(sm8750_fw_open("modem:../other",&file,&size)==EINVAL);
    assert(sm8750_fw_open("/image/adsp.mbn",&file,&size)==EINVAL);
    assert(lookups==1);
    present=1;
    image("modem:adsp_dtb",0x9ed80000,0x80000);
    image("modem:adsp",0x9ee00000,0x5080000);
    image("modem:soccp",0x9ec00000,0x180000);
    assert(lookups==2);
    uint8_t out[2];unsigned saved=reads;
    assert(partitionRead(gPart,blocks*4096-1,out,2)==EIO);
    assert(partitionRead(gPart,UINT64_MAX,out,2)==EIO);
    assert(reads==saved);
    printf("PASS %u bounded, read-only block requests\n",reads);
    fclose(media);
}
