// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host only. Exercise the actual root parser against the local GPT snapshot,
// proposed GPT and pinned OS manifest, never against any physical disk.
#define OPENSSL_SUPPRESS_DEPRECATED
#include <openssl/sha.h>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include "../RootDiagnostics.h"
#include "../ErhaiDual.h"

using IOReturn = uint32_t;
constexpr IOReturn kIOReturnSuccess=0;
constexpr unsigned kDataMax=131072;
static UfsRootDiagnostics gRootDiagnostic;
static uint8_t gpt[11*4096],saved[sizeof(gpt)],manifest[4096];
static unsigned rootReads;
static bool backupError;
static IOReturn hostRead4k(uint8_t lun,uint64_t lba,uint32_t blocks,void *out) {
  assert(lun==0 && blocks==1);
  if (lba==1 || lba==2) memcpy(out,gpt+lba*4096,4096);
  else if(lba==erhai_dual::end || lba==erhai_dual::end+4) {
    if (backupError) return 1;
    memcpy(out,gpt+(6+lba-erhai_dual::end)*4096,4096);
  } else if (lba==erhai_dual::first) {
    ++rootReads; memcpy(out,manifest,4096);
  } else { assert(false && "read outside GPT and iPadOS manifest"); }
  return 0;
}
#include "../RootLayout.h"
static void getFile(const char *p,void *buf,size_t n) {
  std::ifstream f(p,std::ios::binary);
  assert(f.read((char*)buf,n) && f.peek()==EOF);
}
static void put32(uint8_t *p,uint32_t n) { memcpy(p,&n,4); }
static void reseal() {
  memcpy(gpt+6*4096,gpt+2*4096,4096);
  for(int i:{1,10}) {
    uint8_t *h=gpt+4096*i;
    put32(h+88,rootCrc32(gpt+8192,4096));
    put32(h+16,rootCrc32(h,92,true));
  }
}
static void check(bool ok,unsigned reads) {
  RootLayout l{};
  const char *why="";
  rootReads=0;
  bool accepted=findRootLayout(&l,&why)&&l.manifestStatus==0;
  if(accepted!=ok||reads!=rootReads) fprintf(stderr,"unexpected %d status %u reads %u %s\n",accepted,l.manifestStatus,rootReads,why);
  assert(accepted==ok && rootReads==reads);
  if(ok) {
    assert(l.windows==2 && l.objects==2 && l.userdataFirst==63907840 &&
           l.userdataLast==124196858 && l.imageBytes==15753805824ULL);
  }
}
int main(int argc,char **argv) {
  assert(argc==4);
  getFile(argv[3],manifest,sizeof(manifest));
  getFile(argv[1],gpt,sizeof(gpt)); check(false,0);
  getFile(argv[2],gpt,sizeof(gpt)); memcpy(saved,gpt,sizeof(gpt)); check(true,1);
  backupError=true;check(false,0);backupError=false;
  for(unsigned off:{4096+16,8192+4,6*4096+42,10*4096+16,10*4096+56}){
    gpt[off]^=1; check(false,0); gpt[off]^=1;
  }
  for(unsigned off:{13*128+40,14*128+32,14*128+40,14*128+56,15*128,15*128+32,15*128+40,15*128+48,15*128+56,16*128}){
    gpt[8192+off]^=1;reseal();check(false,0);memcpy(gpt,saved,sizeof(gpt));
  }
  for(unsigned off:{0,8,12,16,24,4064}) {
    manifest[off]^=1; check(false,1);manifest[off]^=1;
  }
  using namespace erhai_dual;
  assert(!writable(0,1) && !writable(android,1) && !writable(first-1,1) && !writable(first,1));
  assert(!writable(data-1,1) && !writable(data,0) && !writable(data,store+1) && writable(data,store));
  assert(!writable(end-reserve-1,2) && !writable(end-reserve,1) && !writable(end-logs-1,1));
  assert(writable(end-logs,logs) && writable(end-1,1) && !writable(end-1,2) && !writable(end,1));
  assert(!writable(UINT64_MAX,1) && !writable(data,UINT64_MAX));
  check(true,1);
  puts("PASS production parser, physical GPT snapshot rejected before OS read; proposed layout accepted; CRC, peer disagreement, false labels, offsets and store/log boundaries checked");
}
