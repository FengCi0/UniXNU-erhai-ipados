#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""No USB or device paths. Exercise the selected sources on the Mac."""
import json
from pathlib import Path
import re
import runpy
import struct
import subprocess
import tempfile
import tomllib
import unittest
import zlib

HERE=Path(__file__).resolve().parent
ROOT=HERE.parents[1]
PKG=ROOT/'package'
GPU=ROOT/'soc/sm8750-common/kits/Sm8750Platform/gpu/Sm8750Gpu/adreno830'
H=runpy.run_path(str(HERE/'test_erhai_stage3c3.py'))
N=runpy.run_path(str(HERE/'test_erhai_stage3c9.py'))
F=runpy.run_path(str(HERE/'test_erhai_stage3c10.py'))
TOOL=N['SYMBOLS']
UI=N['UI']
M=F['M']
COMPILE=runpy.run_path(str(ROOT/'scripts/build-native-metal-plugin.py'))
STACK=b'us=110000 tid=321 slide=0 pc=180001234 lr=180006004 walk=0 frames=180003000/180004000\n'
CRASH=b'[erhai abort] seq=1 pid=30 status=6 ns=2 code=6 self=1 desc_present=1 truncated=0 desc=61200a25 '+STACK
EVENT=b'[erhai change] seq=1 pid=111 process=iconservicesagent src=5 dst=0 action=1 syscall=472 '+STACK
BATCH=b'[erhai bbg] seq=2 pid=63 offer_us=50000 input_us=56002 at_us=110000 attempt=1 visited=23 count=1 locked=0 omitted=0 stale=0 lost=0\n'
WORKER=b'[erhai worker] seq=2 pid=63 state=4 hint=0 runq=0 core=7 exact=1 switches=36 cpu_us=6012 '+STACK
AIR=(b'[erhai compile] pid=63 seq=3 tid=321 fn=66ee369b flags=123 shape=41 fc=3 fcid=22664488 stage=2 '
     b'query_us=69999 begin_us=70000 end_us=152000 done_us=153000 key=0123456789abcdef0123456789abcdef keyed=1 '
     b'pack=1 disk=1 recheck=1 compile=0 store=2 result=1 lost=0 dropped=0\n')
EVENTS={'gaps':[dict(seq=12,at_us=140000,delta=90000),dict(seq=13,at_us=230000,delta=50000)]}


class Stage3C12(unittest.TestCase):
    def test_full_key_recheck(self):
        driver=H['DRIVER']
        src=driver/'cpp/air-to-nir'
        cache=COMPILE['stage_ios_air_cache']((driver/COMPILE['A830_CACHE']).read_text())
        staged=COMPILE['stage_ios_readback'](COMPILE['stage_ios_objc']((driver/COMPILE['A830_OBJC']).read_text()))
        begin=staged.index('if (erBB && haveKey && cacheDir &&')
        second=staged[begin:staged.index('if (erResult!=erhai_detail::SavedByRecheck)',begin)]
        self.assertLess(staged.index('st->_airInFlight.emplace(keyArr, inFlight)'),begin)
        self.assertLess(begin,staged.index('const auto erCompileStart='))
        self.assertIn('cacheDir && erResult!=erhai_detail::SavedByRecheck',staged)
        self.assertEqual(staged.count('erAir.publish('),1)
        H['execute'](cache+r'''
#include <thread>
#include <filesystem>
#include <cassert>
#include "ErhaiMetalHealth.h"
#include "ErhaiMetalDetails.h"
extern "C" int nm_air_a840_imm_preamble_enabled() {return 0;}
extern "C" const char *nm_air_compiler_revision() {return "host-test";}
extern "C" void nm_air_shader_free(NmAirCompiledShader *s) {free(s->ir3_bytes);*s={};}
extern "C" uint32_t nm_air_compiler_chip_id(const NmAirCompiler *) {return 0;}
extern "C" NmAirStatus nm_air_compile(NmAirCompiler *,const NmAirCompileRequest *,NmAirCompiledShader *) {abort();}
int main() {
    std::filesystem::create_directory("root");
    auto root=std::filesystem::absolute("root").string();
    const char *cacheDir=root.c_str();
    const unsigned cacheChipId=0x44050001u;
    const uint8_t bytes[]={1,2,3,4,5,6,7,8};
    NmAirCompileRequest req{};
    req.bitcode_bytes=bytes;req.bitcode_size=sizeof(bytes);
    req.function_name="fixed_frag_lph_cph";req.flags=0x123;
    NmAirCacheKey unspecialized{},cacheKey{},variant{};
    assert(nm_air_cache_compute_key(cacheChipId,&req,&unspecialized)==NM_AIR_OK);
    NmAirFuncConstValue c{};c.index=3;c.type=1;c.size=1;c.data[0]=1;
    req.func_constants=&c;req.func_constant_count=1;
    assert(nm_air_cache_compute_key(cacheChipId,&req,&cacheKey)==NM_AIR_OK);
    c.data[0]=0;
    assert(nm_air_cache_compute_key(cacheChipId,&req,&variant)==NM_AIR_OK);
    assert(memcmp(cacheKey.bytes,unspecialized.bytes,32) && memcmp(cacheKey.bytes,variant.bytes,32));
    NmAirCompiledShader compiled{};
    assert(nm_air_cache_load(cacheDir,cacheChipId,&cacheKey,&compiled)==NM_AIR_CACHE_MISS);
    // The original owner commits between our first lookup and ownership.
    std::thread publisher([&] {
        uint8_t ir3[]={3,1,4,1};
        NmAirCompiledShader out{};out.ir3_bytes=ir3;
        out.ir3_byte_count=out.reflection.binary_bytes=sizeof ir3;
        out.reflection.chip_id=cacheChipId;
        assert(nm_air_cache_store(cacheDir,&cacheKey,&out)==NM_AIR_CACHE_STORED);
    });
    publisher.join();
    bool erBB=true,haveKey=true;
    struct {uint32_t words[29];} erAir{};
    erAir.words[erhai_detail::Disk]=NM_AIR_CACHE_MISS;
    auto attempt=[&] {
        auto ast=NM_AIR_ERR_BACKEND_UNAVAILABLE;
        unsigned erResult=erhai_detail::Unavailable;
        '''+second+r'''
        return erResult==erhai_detail::SavedByRecheck && ast==NM_AIR_OK;
    };
    assert(attempt() && compiled.ir3_byte_count==4 && compiled.ir3_bytes[2]==4);
    nm_air_shader_free(&compiled);
    erBB=false;assert(!attempt());erBB=true;
    haveKey=false;assert(!attempt());haveKey=true;
    cacheKey=variant;assert(!attempt());
    cacheKey=unspecialized;assert(!attempt());
}
''',['-I',GPU,'-I',src/'include','-I',driver/'schema/include',src/'src/mtlb_parser.cpp'])

    def test_observation_budget(self):
        due=UI[UI.index('static int er_bb_due('):UI.index('static void er_bb_capture(')]
        N['run'](N['COMMON']+due+r'''
int main(void) {
 assert(!er_bb_due(54999,5000,50200,4000,0));
 assert(er_bb_due(55000,5000,50200,4000,0));
 assert(!er_bb_due(124999,5000,50200,4000,1));
 assert(er_bb_due(125000,5000,50200,4000,1));
 assert(!er_bb_due(125000,5000,50200,4000,2));
 assert(!er_bb_due(800000,5000,50200,4000,1));
 assert(!er_bb_due(925000,5000,810000,900000,0));
 assert(!er_bb_due(50000,5000,50200,4000,0));
}
''')
        cap=UI[UI.index('static void er_bb_capture'):UI.index('static int er_bb_dump(char *buf')]
        self.assertLess(cap.index('task_unlock(task)'),cap.index('cs_exact_live('))
        self.assertLess(cap.index('thread_deallocate(w->ref)'),cap.index('bt_walk_n('))
        self.assertIn('t->last_run_time>=since',cap)

    def test_event_intersection(self):
        detail=TOOL['timeline']([EVENT+BATCH+WORKER+AIR+CRASH],CRASH,EVENTS)
        self.assertEqual(detail['changes'][0]['call'],'unlinkat')
        self.assertEqual(detail['changes'][0]['src_key'],'BB51A4F2')
        self.assertEqual(len(detail['aborts']),1)
        self.assertEqual(detail['aborts'][0]['description'],'a \n%')
        self.assertEqual(detail['compiles'][0]['overlap_us'],{'12':70000})
        self.assertEqual(detail['workers'][0]['during_compile'],[3])
        self.assertEqual(detail['batches'][0]['gap_ids'],[12])
        self.assertTrue(detail['batches'][0]['complete'])
        d=TOOL['timeline']([BATCH+WORKER.replace(b'tid=321',b'tid=322')+AIR],b'',EVENTS)
        self.assertEqual(d['workers'][0]['during_compile'],[])
        d=TOOL['timeline']([BATCH+AIR.replace(b'begin_us=70000',b'begin_us=140000')],b'',EVENTS)
        self.assertEqual(d['compiles'][0]['overlap_us'],{})
        self.assertFalse(d['batches'][0]['complete'])
        for row in [EVENT.replace(b'src=5',b'src=18'),CRASH.replace(b'61200a25',b'a2g'),
                    AIR.replace(b'begin_us=70000',b'begin_us=154000')]:
            with self.assertRaises(ValueError):
                TOOL['timeline']([row],b'',EVENTS)

    def test_only_fatal_message(self):
        h=F['sample']()
        h[88:99]=b'erhai-3c12\0'
        h[168:176]=b'ERCHK011'
        for i in (44,156):
            struct.pack_into('<I',h,i,len(CRASH))
        struct.pack_into('<I',h,176,zlib.crc32(h[:168]))
        h[4096:4096+len(CRASH)]=CRASH
        payload=b'#slot 0 t=22s tag=erhai-3c12\n'+EVENT+AIR+BATCH+WORKER
        h[33*4096:33*4096+len(payload)]=payload
        with tempfile.TemporaryDirectory() as tmp:
            bounds=Path(tmp)/'bounds'
            subprocess.run(['xcrun','clang','-std=c17','-O2','-DERHAI_HOST',
                            PKG/'erhai-logreader/bounds.c','-o',bounds],check=True)
            self.assertEqual(subprocess.check_output([bounds],input=h[:180]).split(),[b'0']*6)
            path=M['save'](h,Path(tmp))
            M['DIAG']['analyze'](path)
            detail=json.loads((path/'analysis/causes.json').read_text())
            self.assertEqual(len(detail['aborts']),1)
            self.assertEqual(len(detail['changes']),1)
            self.assertIn('cache@',(path/'analysis/ui-stacks.txt').read_text())
            struct.pack_into('<I',h,144,16)
            struct.pack_into('<I',h,176,zlib.crc32(h[:168]))
            self.assertNotEqual(subprocess.run([bounds],input=h[:180]).returncode,0)
            with self.assertRaises(ValueError):
                M['unpack'](h)

    def test_one_use_guard(self):
        old=N['patched']('erhai-ls-guard.patch')
        new=N['patched']('erhai-ls-probe.patch')
        journal=N['JOURNAL'].replace('!strcmp(s,"/private/var/.erhai-ls-guard") &&',
            '(!strcmp(s,"/private/var/.erhai-ls-guard") || !strcmp(s,"/private/var/.erhai-ls-probe-3c15")) &&')
        journal=journal.replace('open("journal",','open(strstr(s,"probe")?"spent":"journal",')
        journal=journal.replace('static unsigned autols=1,','static unsigned probe,autols,')
        journal=journal.replace('*v=!strcmp(s,"erhai-ls-auto")?autols:persist;return 1;',r'''
 if(!strcmp(s,"erhai-ls-probe")){*v=probe;return probe!=0;}
 *v=!strcmp(s,"data-persist")?persist:1;return 1;''').replace('probe,autols,','probe,')
        guard=old[old.index('enum { ER_LS_NEW'):old.index('static int\ner_ls_file(')]
        file_ops=new[new.index('static int\ner_ls_file_at'):new.index('\n}',new.index('static int\ner_ls_file('))+2]
        drop=new[new.index('static int\ner_ls_probe_once'):]
        N['run'](N['COMMON']+journal+guard+file_ops+'\n'+drop+r'''
int main(void) {
 (void)er_ls_desktop;(void)er_ls_current;
 er_ls_volumes=127;
 erhai_registry[25]=erhai_registry[26]=1;erhai_registry[27]=11064;
 native_ls_store_drop(1,0);
 assert(erhai_ls_journal[0]==ER_LS_OFF && rebuilds==1 && !scans && access("spent",F_OK));
 probe=1;
 native_ls_store_drop(1,0);
 assert(rebuilds==2 && access("spent",F_OK));
 struct er_ls_token old=er_ls_arm(&(struct er_ls_token){0},ER_LS_NEW,er_ls_identity),readback={0};
 assert(!er_ls_file(&readback,&old,1));
 assert(er_ls_probe_once(0,1)==EINVAL && er_ls_probe_once(1,0)==EINVAL);
 er_ls_identity++;
 assert(er_ls_probe_once(1,1)==EINVAL && access("spent",F_OK));
 er_ls_identity--;
 persist=0;native_ls_store_drop(1,0);
 assert(rebuilds==3 && access("spent",F_OK));persist=2;
 native_ls_store_drop(1,0);
 assert(native_ls_store_status==-5 && erhai_ls_journal[0]==9 && rebuilds==3);
 assert(!access("spent",F_OK));
 native_ls_store_drop(1,0);
 assert(native_ls_store_status==1035 && rebuilds==4 && erhai_ls_journal[3]==EEXIST);
 assert(!er_ls_file(&readback,NULL,0) && !memcmp(&old,&readback,sizeof old));
 probe=0;
 unsigned inspected=scans;
 native_ls_store_drop(1,0);
 assert(erhai_ls_journal[0]==ER_LS_OFF && rebuilds==5 && inspected==scans && !access("spent",F_OK));
}
''')

    def test_abort_reporting(self):
        # Compile the kernel reason formatter with a synthetic map. No raw
        # stack or address access from the test harness.
        reader=UI[UI.index('static int er_generic_reason('):UI.index('// Single BootLog consumer. Fatal')]
        N['run'](N['COMMON']+r'''
#include "stdbool.h"
typedef int (*bt_reader)(void *,uint64_t,void *,unsigned);
static int map,ver=7,valid=1,flushed,walks;
static const char generic[]="terminating due to uncaught exception of type NSException";
static unsigned er_enabled=1;
enum {ER_FREE,ER_CAPTURE,ER_QUEUED,ER_PUBLISHED,ER_FATAL_SLOTS=6,ER_FATAL_TEXT=1024};
struct er_origin {uint64_t when;unsigned walk;uint64_t slide;};
static int bt_user(uint64_t a,unsigned size){return a>=4096 && a<0x800000000000ULL-size;}
static int read_user(void *map,uint64_t a,void *p,unsigned n){
 const unsigned char u[]={0xce,0x33,0xb2,0xba,0x2e,0xbb,0x3b,0x58,0xa0,0x4e,0x19,0x53,0xe1,0x21,0x12,0xae};
 if(a==0x180000058ULL){memcpy(p,u,n);return !valid;}
 if(a==0x2ce20aaf8ULL){uint64_t info[2]={ver,16384};memcpy(p,info,n);return 0;}
 if(a==16384 || a==16416){memset(p,0,n);size_t off=a-16384;
   memcpy(p,generic+off,strlen(generic)-off<n?strlen(generic)-off:n);return 0;}
 if(a==0x1e4159080ULL){uint64_t info[2]={ver,8190};memcpy(p,info,n);return 0;}
 if(a==8190){assert(n==2);memcpy(p,"xx",2);return 0;}
 if(a==8192){memset(p,0,n);memcpy(p,"y\n%",3);return 0;}
 return 1;
}
static void *current_map(void){return &map;}
static int ml_at_interrupt_context(void){return 0;}
static int ml_get_interrupts_enabled(void){return 1;}
static int get_preemption_level(void){return 0;}
static uint64_t mach_absolute_time(void){return 1200;}
static void er_origin_here(struct er_origin *o,unsigned depth){assert(depth==20);walks++;}
static int er_origin_text(char *p,unsigned n,const struct er_origin *o){
 return snprintf(p,n,"us=12 tid=321 slide=0 pc=180001234 lr=0 walk=%u frames=",o->walk);
}
static char latest[2688];
void boot_log_erhai_flush(const char *p,unsigned n){
 assert(n<sizeof latest && p[n-1]=='\n' && !strchr(p,'%'));
 memcpy(latest,p,n);latest[n]=0;flushed++;
}
'''+reader+r'''
int main(void){
 assert(er_generic_reason(generic) && !er_generic_reason("specific code"));
 boot_log_erhai_exit(30,6,2,6,generic,1);
 assert(flushed==1 && walks==1 && strstr(latest,"annotation=libsystem_c desc=7878790a25 "));
 valid=0;boot_log_erhai_exit(31,6,2,6,NULL,1);
 assert(flushed==2 && strstr(latest,"desc_present=0 truncated=0 annotation=- desc= "));
 valid=1;ver=8;boot_log_erhai_exit(32,6,2,6,"",1);
 assert(flushed==3 && strstr(latest,"annotation=- desc= "));
 boot_log_erhai_exit(33,6,2,6,"A\nB%",1);
 assert(flushed==4 && strstr(latest,"annotation=- desc=410a4225 "));
 boot_log_erhai_exit(34,6,2,6,"foreign",0);
 assert(flushed==4 && walks==4 && strstr(er_fatal_rows[4].line,"self=0"));
 char huge[1401];memset(huge,'q',1400);huge[1400]=0;
 boot_log_erhai_exit(35,6,2,6,huge,1);
 assert(flushed==5 && strstr(latest,"truncated=1"));
 boot_log_erhai_exit(36,6,2,6,NULL,1);
 assert(flushed==5);
}
''')

    def test_compile_queue(self):
        H['execute'](r'''
#include <cassert>
#include <thread>
#include "ErhaiMetalHealth.h"
#include "ErhaiMetalDetails.h"
namespace erhai_detail { Snapshot reports[erhai_health::Roles][Pages]{}; AirQueue airQueue{},qcQueue{}; }
int main() {
 using namespace erhai_detail;
 uint32_t packet[Width+1]={AirTag};
 assert(!accept(erhai_health::Icons,111,2,30,packet));
 assert(!accept(erhai_health::Compositor,63,2,29,packet));
 assert(!accept(erhai_health::Compositor,0,2,30,packet));
 auto send=[](unsigned first) {
  for(unsigned i=first;i<first+32;++i) {
   uint32_t row[Width+1]={AirTag};row[Serial+1]=i;row[Key3+1]=i+4;
   assert(accept(erhai_health::Compositor,63,2,30,row));
  }
 };
 std::thread a(send,0),b(send,32);a.join();b.join();
 assert(!accept(erhai_health::Compositor,63,2,30,packet));
 assert(airQueue.lost==1);
 bool seen[64]={};uint32_t v[Width]={};
 for(unsigned i=0;i<64;++i) {
  assert(airQueue.take(v)==63 && v[Serial]<64 && v[Key3]==v[Serial]+4 && !seen[v[Serial]]);
  seen[v[Serial]]=true;
 }
 assert(!airQueue.take(v));
}
''',['-I',GPU])

    def test_fatal_flush_uses_only_existing_ring(self):
        log=F['LOG']
        head=log[log.index('enum {LogBlock ='):log.index('// Writer state for the board page')]
        stamp=log[log.index('_Static_assert(sizeof(struct boot_log_header)==168'):log.index('static int er_diag_publish(')]
        stream=log[log.index('static struct {const char *bufc;'):log.index('static int msg_stream_write(void)')]
        store=log[log.index('static int msg_stream_write(void)'):]
        flush=log[log.index('void boot_log_erhai_flush(const char *,unsigned);'):]
        body=stream+store[:store.index('\n}')+2]+'\n'+flush[:flush.index('\n// Called by the panic screen')]
        N['run'](N['COMMON']+head+stamp+r'''
struct boot_log_msgbuf {int msg_magic,msg_size,msg_bufx,msg_bufr;char *msg_bufc;};
static struct boot_log_msgbuf *msgbufp;
static struct boot_log_header h,*boot_log_live=&h;
static unsigned er_ls_trial=1,er_ls_flushed;
static int writer_lock=1,locked,boot_log_state=2,boot_log_panicked,erhai_compact_log=1,irq,sequence,bad;
static unsigned char ring[32*4096],header[4096],disk[33*4096],*boot_log_msg_ring=ring,*flush_hdr_block=header;
static int ml_at_interrupt_context(void){return irq;}
static void IOLockLock(int gate){assert(gate&&!locked);locked=1;}
static void IOLockUnlock(int gate){assert(gate&&locked);locked=0;}
__attribute__((weak)) int native_ufs_log_write(unsigned n,unsigned count,unsigned char *p) {
 assert(locked && (n? n<33 && count<=33-n : count==1));
 assert((n && !sequence) || (!n && sequence==1));
 sequence++;
 if(bad && n)return 0;
 memcpy(disk+n*4096,p,count*4096);
 return 1;
}
__attribute__((weak)) int native_ufs_log_sync(void) {
 assert(locked && sequence==2);sequence++;return 1;
}
''' +body+r'''
int main(void) {
 memcpy(h.tag,"erhai-3c12",11);
 const char line[]="[erhai abort] seq=1\n";
 irq=1;boot_log_erhai_flush(line,sizeof line-1);irq=0;
 boot_log_panicked=1;boot_log_erhai_flush(line,sizeof line-1);boot_log_panicked=0;
 boot_log_erhai_flush(NULL,3);boot_log_erhai_flush(line,3000);
 assert(!sequence);
 bad=1;boot_log_erhai_flush(line,sizeof line-1);
 assert(sequence==3 && !h.msg_bytes && !locked && !er_ls_flushed);
 sequence=bad=0;boot_log_flush_now();
 assert(sequence==3 && !locked && h.msg_bytes==sizeof line);
 assert(!memcmp(disk+168,"ERCHK011",8) && !memcmp(disk+4097,line,sizeof line-1));
 assert(!er_ls_flushed);
 for(int k=0;k<3;++k) {sequence=0;boot_log_erhai_flush(line,sizeof line-1);}
 assert(er_ls_flushed==3);
 er_ls_trial=0;sequence=0;boot_log_erhai_flush(line,sizeof line-1);
 assert(er_ls_flushed==3);
}
''')

    def test_compact_link_guard(self):
        check=runpy.run_path(str(ROOT/'scripts/check-erhai-gpu-addon.py'))['check_trial_writer']
        image=bytearray(4096)
        pc=256
        def word(delta,op):
            struct.pack_into('<I',image,pc+delta,op)
        for i,(delta,reg,tag) in enumerate([(-148,1,b'erhai-3c11'),(-128,1,b'erhai-3c12'),
                                             (-108,1,b'erhai-3c10'),(-88,8,b'ERCHK010'),(-76,8,b'ERCHK011')]):
            at=512+i*16
            image[at:at+len(tag)]=tag
            word(delta,0x90000000|reg)
            word(delta+4,0x91000000|(at<<10)|(reg<<5)|reg)
        for i in range(3):
            word(-140+20*i,0x91016280)
            word(-136+20*i,0x94000020-i*5)
        for rel,n in {-132:0x340001c0,-112:0x34000120,-92:0x35000320,-80:0x14000003,
                      -60:0x5290640b,-56:0x72bdb70b,-16:0xf102a13f,-12:0x54fffec1}.items():
            word(rel,n)
        image[pc-8:pc+8]=bytes.fromhex('e9032a2a 080140f9 685600f9 69b200b9')
        check(image)
        for at in (512,528,544,560,576,pc-132,pc-60,pc-4,pc,pc+4):
            damaged=bytearray(image)
            damaged[at]^=1
            with self.assertRaises(ValueError):
                check(damaged)

    def test_default(self):
        b=tomllib.loads((ROOT/'board.toml').read_text())
        args=b['payload']['kernel_args']
        self.assertEqual(b['arch']['page_size'],4096)
        self.assertEqual([v for v in args if v.startswith('build-tag=')],['build-tag=erhai-3d01'])
        self.assertLess(len(' '.join(args).encode()),1000)
        self.assertTrue({'erhai-perf=1','log=1','data-persist=2'}<=set(args))
        self.assertFalse(any(v.startswith(('data-reset','erhai-ls-','diag','shots','autoreset'))for v in args))
        self.assertIn('erhai-system-events.patch',(ROOT/'patches/xnu-12377/series').read_text())


if __name__=='__main__':
    unittest.main()
