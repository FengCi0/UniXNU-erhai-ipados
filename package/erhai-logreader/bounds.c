// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2413 SHLOG001 v5. No file or device arguments. Consume only the first
// 180 bytes of the RAM snapshot from stdin and emit two validated read plans.
typedef unsigned int u32;
typedef unsigned long long u64;
typedef unsigned char u8;
enum { BLOCK=4096, LOG=8192, REGION=65536, BASE=120579273-LOG-REGION, HEADER=180 };
struct plan {u32 start,count,bytes;};
static u32 word(const u8 *p) {
    return p[0]|(u32)p[1]<<8|(u32)p[2]<<16|(u32)p[3]<<24;
}
static u64 wide(const u8 *p) {return word(p)|((u64)word(p+4)<<32);}
static int same(const u8 *p,const char *s,unsigned n) {
    for (unsigned i=0;i<n;++i) if (p[i]!=(u8)s[i])return 0;
    return 1;
}
static u32 checksum(const u8 *p) {
    u32 c=~0u;
    for (unsigned i=0;i<168;++i) {
        c^=p[i];
        for (unsigned j=0;j<8;++j)c=(c>>1)^((0u-(c&1u))&0xedb88320u);
    }
    return ~c;
}
static int range(u32 first,u32 bytes,struct plan *out) {
    if (!bytes) {
        out->start=out->count=out->bytes=0;
        return !first;
    }
    if (first>=REGION || bytes<16 || bytes>(REGION-first)*BLOCK)return 0;
    out->start=BASE+first;
    out->count=(bytes+BLOCK-1)/BLOCK;
    out->bytes=bytes;
    return 1;
}
static int parse(const u8 *p,struct plan *a,struct plan *b) {
    if (!same(p,"SHLOG001",8) || word(p+8)!=5 ||
        (word(p+12)!=164 && word(p+12)!=168) || !wide(p+16) ||
        wide(p+24)!=3617586ULL+120579273-LOG || word(p+32)!=LOG ||
        word(p+36)!=1 || word(p+40)!=32 || word(p+44)>32*BLOCK ||
        word(p+48)!=33 || word(p+52)!=16 || word(p+56)!=509 ||
        word(p+148)>1 || word(p+84)<2 || word(p+84)>5)return 0;
    unsigned n=0;
    while (n<32 && p[88+n]) {
        if (p[88+n]<32 || p[88+n]>126)return 0;
        ++n;
    }
    if (!n || n==32)return 0;
    int current=same(p+88,"erhai-3c10",11);
    int compact=same(p+88,"erhai-3c11",11) || same(p+88,"erhai-3c12",11) || same(p+88,"erhai-3c13",11) || same(p+88,"erhai-3c14",11) ||
        same(p+88,"erhai-3c15",11) || same(p+88,"erhai-3c16",11) || same(p+88,"erhai-3c17",11) || same(p+88,"erhai-3d01",11);
    if (compact && (word(p+120)||word(p+128)||word(p+132)||word(p+140)||word(p+144)))return 0;
    if (current || compact || same(p+168,"ERCHK010",8) || same(p+168,"ERCHK011",8)) {
        if ((!current && !compact) || word(p+12)!=168 ||
            !same(p+168,compact?"ERCHK011":"ERCHK010",8) ||
            word(p+176)!=checksum(p))return 0;
    }
    const u64 h=wide(p+156);
    if (word(p+148) && word(p+44)!=(h<32*BLOCK?h:32*BLOCK))return 0;
    if (word(p+124)!=REGION || word(p+136)!=REGION ||
        (!!word(p+128)!=!!word(p+132)) ||
        !range(word(p+120),word(p+128),a) ||
        !range(word(p+140),word(p+144),b))return 0;
    if ((a->count||b->count) && (word(p+76)!=word(p+80) || word(p+84)==4))return 0;
    if (a->count && b->count && a->start<b->start+b->count && b->start<a->start+a->count)return 0;
    return 1;
}

#ifdef ERHAI_HOST
#include <stdio.h>
static long input(u8 *p,u32 n){return (long)fread(p,1,n,stdin);}
static long output(const u8 *p,u32 n){return (long)fwrite(p,1,n,stdout);}
#else
static long stream(long nr,long fd,const void *p,u32 n) {
    register long a __asm__("x0")=fd;
    register const void *b __asm__("x1")=p;
    register long c __asm__("x2")=n;
    register long d __asm__("x8")=nr;
    __asm__ volatile("svc 0":"+r"(a):"r"(b),"r"(c),"r"(d):"memory");
    return a;
}
static long input(u8 *p,u32 n){return stream(63,0,p,n);}
static long output(const u8 *p,u32 n){return stream(64,1,p,n);}
#endif
static unsigned decimal(u8 *buf,u32 v) {
    unsigned n=0;
    if (v>=10)n=decimal(buf,v/10);
    buf[n]=(u8)('0'+v%10);
    return n+1;
}
static int run(void) {
    u8 head[HEADER],buf[72];
    u32 used=0;
    while (used<HEADER) {
        long n=input(head+used,HEADER-used);
        if (n<=0)return 1;
        used+=(u32)n;
    }
    struct plan a,b;
    if (!parse(head,&a,&b))return 2;
    const u32 fields[]={a.start,a.count,a.bytes,b.start,b.count,b.bytes};
    used=0;
    for (unsigned i=0;i<6;++i) {
        used+=decimal(buf+used,fields[i]);
        buf[used++]=i==5?'\n':' ';
    }
    return output(buf,used)==(long)used?0:3;
}
#ifdef ERHAI_HOST
int main(void){return run();}
#else
__attribute__((noreturn)) void _start(void) {
    register long rc __asm__("x0")=run();
    register long nr __asm__("x8")=93;
    __asm__ volatile("svc 0"::"r"(rc),"r"(nr):"memory");
    __builtin_unreachable();
}
#endif
