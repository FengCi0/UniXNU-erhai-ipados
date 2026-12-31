#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Local RAM protocol tests. No device node, mount, USB command or privileged step."""
import gzip
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import socket
import struct
import subprocess
import tempfile
import time
import unittest
import zlib

ROOT=Path(__file__).resolve().parents[2]
SCRIPT=ROOT/'scripts/read-erhai-log.py'
M=runpy.run_path(str(SCRIPT))
D=M['DIAG']
PKG=ROOT/'package'
INIT=(PKG/'erhai-logreader/init').read_text()
LOG=(PKG/'BootLog.c').read_text()
BASE=120579273-8192-65536
BS=4096


def archive(files,compressed=False,root=b'/',mode=0o100644):
    data=b'M2VCACH1'+struct.pack('<I',len(root))+root+struct.pack('<I',len(files))
    for name,body in files:
        data+=struct.pack('<IIIIQ',len(name.encode()),mode,501,501,len(body))+name.encode()+body
    z=zlib.compress(data) if compressed else b''
    return (b'SHEXP001' if compressed else b'SHEXR001')+struct.pack('<II',len(data),len(z))+(z or data)


def ring(magic,fmt,fields):
    return struct.pack('<4sIII',magic,1,1,0)+struct.pack(fmt,*fields)


def fixture():
    files=[
        ('kernel.rings.txt',b'C 30 0 100000000 SpringBoard 12000000\n'),
        ('kernel.latency.bin',ring(b'LAT1','<QQII6Q',[13000000,34,22,30,30,6,2,6,1,0])),
        ('kernel.client.bin',ring(b'CLI1','<QiHhIiQQ11Q',
                                  [13000001,30,1,47,123,29,1000,0,0x237f1ecd4]+[0x180021004]*10)),
        ('kernel.cpus.bin',ring(b'CPU1','<Q8h16B',[124]+[1]*24)),
        ('kernel.ptime.bin',ring(b'PTM1','<QiIIhH',[125,30,1200,150,5,0])),
        ('kernel.boalloc.bin',ring(b'BOA1','<Q10IiIiIQ16Q48xII',
                                   [127,8192,0,0,34,4200,0,1,0,0,2048,0,4500,30,0,0]+[0]*16+[0,0])),
        ('kernel.cpufreq.bin',ring(b'CPF1','<Q10HI',[129]+[0]*3+[1800,3300,0]+[0]*5)),
        ('kernel.touch.bin',ring(b'TCH1','<Q',[133])),
        ('kernel.vsync.bin',ring(b'VSY1','<Q',[(155<<3)|1])),
        ('private/var/root/Library/Logs/CrashReporter/lsd-test.ips',b'{"test":true}'),
        ('private/var/mobile/Library/Logs/CrashReporter/SpringBoard-test.ips',b'{"fixture":true}'),
        ('diag-skipped.txt',b'\0'*4096)]
    return files


def seal(b):
    b[168:176]=b'ERCHK010'
    struct.pack_into('<I',b,176,zlib.crc32(b[:168]))


def sample(regular=b'',diag=b'',first=0,second=32768):
    b=bytearray(M['WINDOW'])
    M['HEADER'].pack_into(b,0,b'SHLOG001',5,168,0x124,124188667,8192,1,32,4,33,16,509,
                          1,22,1,0,0,0,2,b'erhai-3c10',first if regular else 0,65536,len(regular),
                          1 if regular else 0,65536,second if diag else 0,len(diag),1,0,4,0)
    seal(b)
    b[4096:4100]=b'abc\n'
    s=b'#slot 0 t=22s tag=erhai-3c10\n[erhai kmsg] first=0 bytes=4 data=6162630a\n'
    b[33*BS:33*BS+len(s)]=s
    return b


class TestExport(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp=tempfile.TemporaryDirectory()
        cls.bounds=Path(cls.temp.name)/'bounds'
        subprocess.run(['xcrun','clang','-std=c17','-Wall','-Wextra','-Werror','-O2','-DERHAI_HOST',
                        PKG/'erhai-logreader/bounds.c','-o',cls.bounds],check=True)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def check_plan(self,b,ok=True):
        cmd=subprocess.run([self.bounds],input=b[:180],capture_output=True)
        if ok:
            self.assertEqual(cmd.returncode,0)
            h=M['unpack'](b)[0]
            vals=[]
            for key in ('export','diag'):
                size=h[key+'_bytes']
                vals.extend([BASE+h[key+'_first'] if size else 0,(size+4095)//4096,size])
            self.assertEqual(list(map(int,cmd.stdout.split())),vals)
        else:
            self.assertNotEqual(cmd.returncode,0)
            self.assertFalse(cmd.stdout)
            with self.assertRaises(ValueError):
                M['unpack'](b)

    def test_independent_bounds(self):
        self.check_plan(sample())
        self.check_plan(sample(b'a'*4096,b'd'*4096,0,65535))
        self.check_plan(sample(b'a'*4097,b'b'*32,65534,0))
        self.check_plan(sample(b'a'*4097,b'd'*16,0,1),False)
        self.check_plan(sample(b'',b'd'*4097,0,65535),False)
        b=sample(b'a'*88,b'd'*8192)
        for pos,value in [(8,4),(12,184),(16,0),(24,123),(32,2),(36,0),(40,2),(44,131080),
                          (48,31),(52,0),(56,510),(80,3),(84,4),(120,65536),(124,65537),
                          (128,0xffffffff),(132,0),(136,65535),(140,0xfffffffe),(144,15),(148,3)]:
            old=b[pos:pos+4]
            struct.pack_into('<I',b,pos,value)
            seal(b)
            self.check_plan(b,False)
            b[pos:pos+4]=old
        seal(b)
        for i in (0,32,60,88,120,140,144,168,176):
            b[i]^=1
            self.check_plan(b,False)
            b[i]^=1
        self.check_plan(b[:175],False)

    def test_envelopes(self):
        for packed in (False,True):
            good=archive(fixture(),packed)
            self.assertEqual([x[0]['path'] for x in D['members'](good,'diag')[1]],
                             [x[0] for x in fixture()])
            for bad in [good[:-1],good+b'junk',b'XXXXXXXX'+good[8:],
                        good[:8]+b'\xff'*4+good[12:],good[:12]+b'\x01'*4+good[16:]]:
                with self.assertRaises((ValueError,zlib.error)):
                    D['members'](bad,'diag')
        for name in ('../outside','/etc/test','../a/../b','hello/./game','/','a\\b','a//b','x:\n','\x00'):
            with self.assertRaises(ValueError):
                D['members'](archive([(name,b'ok')]),'diag')
        for names in [('foo','foo'),('a/b','a'),('a','a/file'),('abc','ABC'),('café','cafe\u0301')]:
            with self.assertRaises(ValueError):
                D['members'](archive([(n,b'x') for n in names]),'diag')
        with self.assertRaises(ValueError):
            D['members'](archive([('alias',b'unused')],mode=0o120777),'diag')
        with tempfile.TemporaryDirectory() as td:
            base=Path(td)
            (base/'diag').symlink_to(base)
            with self.assertRaises(ValueError):D['unpack_export'](archive(fixture()),base,'diag')
            self.assertFalse((base/'files').exists())

    def test_diagnostic_history(self):
        row=b'[erhai kmsg] first=0 bytes=3 data=414243\n'
        head={'msg_mode':1,'msg_head':5,'msg_resyncs':0}
        data,summary=D['history'](head,b'CDE',[row])
        self.assertEqual((data,summary['gaps']),(b'ABCDE',[]))
        self.assertEqual(D['history'](head,b'E',[row])[1]['gaps'],[[3,4]])
        with self.assertRaises(ValueError):D['history'](head,b'XDE',[row])
        with self.assertRaises(ValueError):D['history'](head,b'DE',[row.replace(b'=3 ',b'=9 ')])
        for name,(magic,fmt) in D['RINGS'].items():
            with self.assertRaises(ValueError):D['ring'](struct.pack('<4sIII',magic,1,1,0),name)

    def test_firmware_snapshot_and_transfer(self):
        # Run the actual init's acquisition and framing functions. The shim
        # supplies fixed fixture blocks instead of any device, rejects extra
        # reads or changed write destinations, and records all dd operands.
        with tempfile.TemporaryDirectory() as work:
            w=Path(work).resolve()
            regular=archive([('cache/abc',b'bytes')],True,b'/cached')
            diag=archive(fixture())
            b=sample(regular,diag)
            for name,raw in [('window',b),('export',regular),('diag',diag)]:
                (w/(name+'.source')).write_bytes(raw+b'\0'*(-len(raw)%4096))
            script=INIT[INIT.index('take() {'):INIT.index('gadget() {')]+INIT[INIT.index('serve() {'):INIT.index('\nerror=\n')]
            script=script.replace('/run/',str(w)+'/').replace('/bin/bounds',str(self.bounds))
            shell=r'''
set -o pipefail
finish(){ exit 0; }
sleep(){ :; }
stty(){ :; }
locate(){ part=readonly; }
dd(){
    [ "$1" = if=readonly ] && [ "$3" = bs=4096 ] || exit 101
    case "$2:$4:$5" in
        of="$PWD/window":skip=120571081:count=8192) n=window ;;
        of="$PWD/export.blocks":skip=120505545:count=1) n=export ;;
        of="$PWD/diag.blocks":skip=120538313:count=2) n=diag ;;
        *) exit 102 ;;
    esac
    echo "$n" >> reads
    cat "$n.source" > "${2#of=}"
}
sha256sum(){ shasum -a 256 "$@"; }
'''+script+'\nerror=\nsnapshot\nif [ -n "$error" ];then exit 32;fi\nserve\n'
            a,c=socket.socketpair()
            with a,c:
                proc=subprocess.Popen(['/bin/bash','-c',shell],cwd=w,stdin=a,stdout=a)
                a.close()
                try:
                    run=M['Channel'](c.fileno(),time.monotonic()+45).transfer(w/'out')
                    self.assertEqual(proc.wait(timeout=3),0)
                finally:
                    if proc.poll() is None:proc.kill();proc.wait()
            self.assertEqual((w/'reads').read_text().split(),['window','export','diag'])
            self.assertEqual((run/'export/files/cache/abc').read_bytes(),b'bytes')
            for path,data in fixture():self.assertEqual((run/'diag/files'/path).read_bytes(),data)
            self.assertEqual((run/'messages.bin').read_bytes(),b'abc\n')
            result=D['analyze'](run)
            self.assertFalse(result['errors'] or result['missing'])
            self.assertEqual(len(result['ips']),2)
            self.assertEqual(len(result['records']),8)
            for name in D['RINGS']:
                rows=(run/'analysis'/(name+'.jsonl')).read_text().splitlines()
                self.assertEqual(len(rows),1)
                if name=='client':self.assertEqual(len(json.loads(rows[0])['frames']),11)
                if name=='boalloc':self.assertEqual(json.loads(rows[0])['total_us'],4500)
            bad=bytearray(b);bad[140]^=1
            (w/'window.source').write_bytes(bad)
            self.assertEqual(subprocess.run(['/bin/bash','-c',shell],cwd=w,timeout=6).returncode,32)
            self.assertEqual((w/'reads').read_text().split(),['window','export','diag','window'])

    def test_reject_bad_item_no_ack(self):
        diag=archive(fixture())
        raw=sample(b'',diag)
        data=gzip.compress(raw,compresslevel=1)
        part=b'ERHAI3C READY\nERHAI3C DATA %d %s\n'%(len(data),hashlib.sha256(raw).hexdigest().encode())
        frame=part+data+b'\nERHAI3C END\n'
        for bad in [b'ERHAI3C ITEM diag %d %s\n'%(len(diag),b'0'*64)+diag+b'\nERHAI3C END\n',
                    b'ERHAI3C ITEM diag 999999999 '+b'0'*64+b'\n',
                    b'ERHAI3C ITEM diag %d %s\n'%(len(diag),hashlib.sha256(diag).hexdigest().encode())+diag[:4]]:
            with tempfile.TemporaryDirectory() as wd:
                a,b=socket.socketpair()
                with a,b:
                    a.setsockopt(socket.SOL_SOCKET,socket.SO_SNDBUF,512*1024)
                    a.sendall(frame+bad);a.shutdown(socket.SHUT_WR)
                    with self.assertRaises((ValueError,OSError)):
                        M['Channel'](b.fileno(),time.monotonic()+6).transfer(Path(wd))
                    b.shutdown(socket.SHUT_WR)
                    self.assertEqual(a.makefile('rb').read(),b'GET ERHAI3C\n')
                    self.assertFalse(list(Path(wd).iterdir()))

    def test_no_partition_writes(self):
        self.assertEqual(re.findall(r'^mount (.+?) \|\| finish',INIT,re.M),
                         ['-t sysfs sysfs /sys','-t devtmpfs devtmpfs /dev','-t configfs configfs /sys/kernel/config'])
        self.assertEqual(len(re.findall(r'^\s*dd if="\$part" of=/?"?/run/',INIT,re.M)),2)
        self.assertNotRegex(INIT,r'(?:of=|>)[ "\t]*(?:\$part|/dev/sd)')
        for v in ('PARTNAME=userdata','DEVTYPE=partition','logical_block_size','3617586 * 8','120579273 * 8'):
            self.assertIn(v,INIT)
        self.assertNotIn('eval ',INIT)
        self.assertNotIn('exec sh',INIT)
        helper=(PKG/'erhai-logreader/bounds.c').read_text()
        self.assertNotRegex(helper,r'\b(?:open|openat|mount|ioctl|pwrite|lseek)\s*\(')
        self.assertIn('stream(63,0,p,n)',helper)
        self.assertIn('stream(64,1,p,n)',helper)

    def test_real_writer_commit_order(self):
        # Compile the writer, failure paths, shutdown scheduling and history
        # spill against an in-memory store. Decode its bytes on the Mac.
        header=LOG[LOG.index('enum {LogBlock ='):LOG.index('// Writer state for the board page')]
        body=LOG[LOG.index('static unsigned er_diag_jobs'):LOG.index('static uint64_t log_ticks(void) {')]
        msg=LOG[LOG.index('static uint64_t er_msg_next;'):LOG.index('static uint64_t diag_msg_scan;')]
        source=r'''
#include <stdint.h>
#include <stdlib.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
''' +header+r'''
static struct boot_log_header h,*boot_log_live=&h;
static unsigned export_lock=1,writer_lock=2,export_region=65536,export_ready_bytes,export_ready_first,export_ready;
static unsigned diag_first,diag_bytes,diag_owned,boot_log_state=2,er_diag_enabled=1;
static int boot_diag_status,boot_diag_request,boot_log_panicked;
static uint8_t block[4096],disk[4096],*flush_hdr_block=block;
static uint8_t bank[2][3*262144],cache[131072],*boot_log_msg_ring=cache;
static struct {uint64_t head;}msg_stream;
static int bad,sequence,held,where;
static uint32_t length;
static uint8_t input[512*1024+1];
#define IOMallocAligned(a,b) calloc(1,a)
#define IOFreeAligned(a,b) free(a)
#define IOLockLock(l) do{assert(!(held&(l)));held|=(l);}while(0)
#define IOLockUnlock(l) do{assert(held&(l));held&=~(l);}while(0)
#define THREAD_NULL 0
#define MINPRI_KERNEL 0
#define KERN_SUCCESS 0
#define IOSleep(x) abort()
typedef int thread_t;
typedef int wait_result_t;
static int ml_at_interrupt_context(void){return 0;}
static int ml_get_interrupts_enabled(void){return 1;}
static int kernel_thread_start_priority(void(*f)(void*,int),void*p,int pri,int*worker) {
 *worker=1;f(p,0);return 0;
}
static void thread_deallocate(int worker){assert(worker==1);}
static int native_ufs_log_sync(void) {
 assert(held&writer_lock);
 if(sequence==0){sequence=1;return bad!=2;}
 assert(sequence==2);sequence=3;return bad!=4;
}
static int native_ufs_log_write(uint64_t rel,uint32_t n,const void *p) {
 assert(rel==0 && n==1 && sequence==1 && held==3);
 sequence=2;
 if(bad==3)return 0;
 memcpy(disk,p,4096);return 1;
}
static int native_ufs_export_write(uint64_t rel,uint32_t n,const void *src) {
 assert(rel<65536 && n>0 && n<=64 && n<=65536-rel);
 assert(!held && !sequence);
 unsigned b=rel/32768,offset=rel%32768;
 assert(!diag_bytes || b!=diag_first/32768);
 assert(offset+n<=sizeof bank[0]/4096);
 where=b;
 if(bad==1)return 0;
 memcpy(bank[b]+offset*4096,src,n*4096);return 1;
}
static uint64_t boot_diag_scan(uint64_t budget) {return bad==5?budget+1:length;}
static int boot_diag_stream(int(*fn)(const void*,uint32_t,void*),void*ctx) {
 return fn(input,length-(bad==6),ctx);
}
'''+body+msg+r'''
static void job(int fault) {
 unsigned before=er_diag_commits,prev=diag_first,old=diag_bytes;
 bad=fault;sequence=0;
 assert(er_diag_kick(0) && !held && !er_diag_busy);
 if(fault) {
  assert(er_diag_commits==before && boot_diag_status<0);
  assert(diag_first==prev && diag_bytes==old);
  return;
 }
 assert(sequence==3 && boot_diag_status==2 && diag_bytes==length+16);
 assert(diag_first==32768u*where && er_diag_commits==before+1);
 assert(!memcmp(input,bank[where]+16,length));
}
int main(void) {
 uint32_t at,n;
 assert(!er_diag_plan(65537,0,0,0,0,&at,&n));
 assert(er_diag_plan(65536,5,0,0,0,&at,&n) && at==32768 && n==67108864);
 assert(er_diag_plan(65536,5,0,8,32768,&at,&n) && at==49152);
 assert(!er_diag_plan(65536,5,0,8,0,&at,&n));
 assert(!er_diag_plan(65536,5,8,0,0,&at,&n));
 assert(er_diag_plan(65536,4096,32768,20,0,&at,&n) && at==16384);
 assert(fread(&h,1,sizeof h,stdin)==sizeof h);
 length=(uint32_t)fread(input,1,sizeof input,stdin);
 assert(length>32 && length<sizeof input);
 job(0);
 assert(diag_first==0 && diag_owned && !memcmp(disk+168,"ERCHK010",8));
 assert(fwrite(disk,1,180,stdout)==180);
 assert(fwrite(bank[0],1,length+16,stdout)==length+16);
 length=sizeof input;
 memset(input,'A',length);
 job(1);job(2);job(3);
 assert(er_diag_sealed && !er_diag_kick(0));
 // A subsequent successful normal round recommits the old header.
 er_log_header(disk,&h);er_diag_sealed=0;
 job(5);job(6);
 job(0);assert(diag_first==32768);
 job(0);assert(diag_first==0);
 job(4);assert(er_diag_sealed && !er_diag_kick(0));
 er_log_header(disk,&h);er_diag_sealed=0;bad=0;sequence=0;
 boot_log_diag_shutdown();
 assert(er_diag_stop && !er_diag_kick(0) && er_diag_commits==4);
 uint64_t next=0;
 char text[160]={0};
 memcpy(cache,"ABC",3);msg_stream.head=3;
 assert(er_msg_history(text,0,160,&next)>0 && next==3 && strstr(text,"data=414243"));
 er_msg_next=next;
 assert(er_msg_history(text,0,160,&next)==0);
 msg_stream.head=sizeof(cache)+17;
 assert(er_msg_history(text,0,160,&next)>0 && strstr(text,"first=17 "));
 assert(next>17 && next<msg_stream.head);
}
'''
        with tempfile.TemporaryDirectory() as td:
            exe=Path(td)/'writer'
            subprocess.run(['xcrun','clang','-std=gnu17','-fsanitize=address,undefined',
                            '-fno-sanitize-recover=all','-Wno-pointer-bool-conversion',
                            '-Wno-tautological-pointer-compare','-x','c','-','-o',exe],
                           input=source.encode(),check=True)
            rows=fixture()
            packet=archive(rows)
            data=sample()
            out=subprocess.check_output([exe],input=data[:168]+packet[16:])
            self.assertEqual(out[180:],packet)
            data[:180]=out[:180]
            self.check_plan(data)
            self.assertEqual(len(D['members'](packet,'diag')[1]),len(rows))

    def test_kernel_stream_format_on_host(self):
        # Compile the stream writer and its actual budget calculation with
        # synthetic ring and VFS inputs. Mac decoder must consume those bytes.
        c=(PKG/'BootDiagExport.c').read_text()

        def between(start,end):
            a=c.index(start)
            return c[a:c.index(end,a)]

        records='\n'.join(re.findall(
            r'^struct (?:cpufreq_rec|cs_rec|cs_cpu|cs_ptime|bo_trace|boot_user_image|boot_user_stack|boalloc_rec) \{.*?\};',
            c,re.M|re.S))
        setup=r'''
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include <string.h>
#include <errno.h>
#include <sys/types.h>
#include <stdint.h>
#include <stdbool.h>
#include <fcntl.h>
#define VNODE_LOOKUP_NOFOLLOW_ANY 4
#define VREG 1
#define PAGE_SIZE 4096
#define IO_NOAUTH 0
#define UIO_READ 0
#define UIO_SYSSPACE 0
#define NULLVP 0
typedef int vfs_context_t;
typedef int vnode_t;
static int vfs_context_kernel(void){return 1;}
static int vnode_open(const char *p,int mode,int x,int flags,int *vp,int ctx){
 assert(flags==4 && (mode&FREAD) && !(mode&FWRITE) && (mode&O_NONBLOCK));
 assert(strstr(p,"/Library/Logs/CrashReporter/"));
 *vp=1;return 0;
}
static int vn_rdwr(int dir,int v,void *p,int n,off_t at,int seg,int io,int u,int *rem,int ctx){
 assert(n==3 && !at);memcpy(p,"ips",n);*rem=0;return 0;
}
#define vnode_vtype(vp) VREG
#define vfs_context_ucred(c) (c)
#define vfs_context_proc(c) (c)
#define vnode_close(v,m,c) ((void)0)
#define IOMallocAligned(n,a) malloc(n)
#define IOFreeAligned(p,n) free(p)
#define BDE_DC
static void absolutetime_to_nanoseconds(uint64_t t,uint64_t *out){*out=1000*t;}
static void note(const char*k,const char*p,int e) {assert(0);}
static unsigned char *gpu_trace_data[1],*phase1_display_data,*phase1_e1_data;
static uint32_t gpu_trace_size[1],phase1_display_size,phase1_e1_size,shots_kept;
static const char *gpu_trace_name[1],*phase1_e1_name;
static uint32_t shot_index[1],shot_time[1],shot_w,shot_h;
static uint8_t *shot_data[1];
static char *rings_text,diag_note[32768];static size_t rings_len,diag_note_used;
static uint32_t latency_size;static uint8_t latency_data[16+72];
static uint32_t boot_diag_files,boot_diag_errors,boot_diag_skipped,rings_keep,er_bo_lost;
static uint32_t path_kept,path_total;
struct touch_trace_row {uint64_t v[6];};static const struct touch_trace_row *path_trace;
enum {DiagShots=1,TouchTraceCapacity=64,ClientRing=16,CpuRing=16,TouchRing=16,
      VsyncRing=16,CpuFreqRing=16,BoAllocRing=16,PtimeRing=16};
static int emit_file(const void *p,uint32_t n,void *arg){return fwrite(p,1,n,stdout)!=n;}
static void rings_build(void){
 rings_text="C 30 0 100000000 SpringBoard 12000000\n";rings_len=strlen(rings_text);
}
'''
        setup+=between('enum {DiagMaxFiles','uint32_t boot_cache_input_ready')
        setup+=between('static int er_ips(','static void add(')
        setup+=records+r'''
static uint32_t client_kept,cpu_kept,ptime_kept,boalloc_kept,vsync_kept,touch_kept,cpufreq_kept;
static uint32_t client_keep,cpu_keep,ptime_keep,boalloc_keep,vsync_keep,touch_keep,cpufreq_keep;
static uint32_t boot_client_count=1,boot_cpu_count=1,boot_ptime_count=1,boalloc_count=1;
static uint32_t native_touch_report_count=1,native_legacy_vsync_count=1,native_cpufreq_count=1;
static struct cs_rec boot_client_ring[16];
static struct cs_cpu boot_cpu_ring[16];
static struct cs_ptime boot_ptime_ring[16];
static struct boalloc_rec boalloc_ring[16];
static struct cpufreq_rec native_cpufreq_ring[16];
static uint64_t native_legacy_vsync_ring[16],native_touch_report_ring[16];
static uint64_t cost(uint64_t budget) {
 uint64_t used=8+4+1+4+24+strlen("diag-skipped.txt")+DiagNote+24+strlen("kernel.latency.bin")+sizeof latency_data;
'''
        setup+=between('  const uint64_t fixed=48ULL','typedef int (*boot_diag_emit_t)')
        setup+=c[c.index('typedef int (*boot_diag_emit_t)'):]
        setup+=r'''
int main(void){
 assert(!er_ips("/private/var/mobile/Library/Logs/CrashReporter/a/x.ips"));
 assert(!er_ips("/private/var/mobile/Library/Logs/CrashReporter/../file"));
 assert(!er_ips("/private/var/mobile/Library/Logs/CrashReporter/image.jpg"));
 assert(!er_ips("/private/var/mobile/Library/Caches/x.ips"));
 static struct diag_file reports[2]={
  {.path="/private/var/mobile/Library/Logs/CrashReporter/SpringBoard-1.ips",.size=3,.mode=0600},
  {.path="/private/var/root/Library/Logs/CrashReporter/lsd-2.ips",.size=3,.mode=0600},
 };
 for(unsigned i=0;i<2;i++)assert(er_ips(reports[i].path));
 diag_files=reports;diag_count=2;
 boot_client_ring[0].pid=30;boot_client_ring[0].abs=1234;boot_client_ring[0].peer=29;
 for(unsigned i=0;i<11;i++)boot_client_ring[0].frames[i]=0x180000000ull+i*4;
 native_touch_report_ring[0]=42; native_legacy_vsync_ring[0]=(155<<3)|1;
 boalloc_ring[0].trace.entered=1122;boalloc_ring[0].pid=30;
 native_cpufreq_ring[0].state_mhz[0]=1234;
 uint32_t head[4]={0x3154414c,1,1,0};
 memcpy(latency_data,head,sizeof head);latency_size=sizeof latency_data;
 uint64_t bytes=cost((128u<<20)-16);
 assert(boot_diag_files==2 && !boot_diag_skipped);
 assert(!emit_file("SHEXR001",8,NULL) && !emit_file(&bytes,8,NULL));
 assert(!boot_diag_stream(emit_file,NULL));
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            exe=Path(tmp)/'stream'
            subprocess.run(['xcrun','clang','-std=gnu17','-fsanitize=address,undefined',
                            '-fno-sanitize-recover=all','-Wno-pointer-bool-conversion',
                            '-Wno-tautological-pointer-compare','-x','c','-','-o',exe],
                           input=setup.encode(),check=True)
            blob=subprocess.check_output([exe])
            members={r['path']:bytes(b) for r,b in D['members'](blob,'diag')[1]}
            self.assertEqual(set(members),{p for p,_ in fixture() if not p.endswith('.ips')} |
                {'private/var/mobile/Library/Logs/CrashReporter/SpringBoard-1.ips',
                 'private/var/root/Library/Logs/CrashReporter/lsd-2.ips'})
            for name in D['RINGS']:
                _,rows=D['ring'](members[f'kernel.{name}.bin'],name)
                row=D['decoded'](name,next(rows))
                if name=='client':
                    self.assertEqual((row['us'],row['pid'],row['peer']),(1234,30,29))
                    self.assertEqual(int(row['frames'][10],16),0x180000028)
                if name=='cpufreq':self.assertEqual(row['state_mhz'][0],1234)
                if name=='vsync':self.assertEqual((row['us'],row['event']),(155,1))
                if name=='boalloc':self.assertEqual((row['us'],row['pid']),(1122,30))

    def test_fault_and_exit_join(self):
        name=struct.unpack('<3Q',b'SpringBoard'.ljust(24,b'\0'))
        detail=struct.unpack('<3Q',b'test exit'.ljust(24,b'\0'))
        raw=[(1,99,11,30,42,0x106,6,6,0x180002010,0x180002024),
             (2,99,6,30,42,0,0,0,0,0x2000),
             (3,99,8,30,42,0,0x180002010,0x180002024,0x180002038,0),
             (4,99,12,30,42,0,0,3,501,0),
             (5,99,22,30,30,6,2,6,1,0),
             (6,99,24,30,30,0,0,*name),
             (7,99,23,30,30,6,0,*detail)]
        exits,faults=D['latency_context'](raw)
        self.assertEqual(exits[0]['name'],'SpringBoard')
        self.assertEqual(exits[0]['description'],'test exit')
        self.assertFalse(exits[0]['description_complete'])
        self.assertEqual((faults[0]['name'],faults[0]['depth'],faults[0]['frames'][2]),
                         ('SpringBoard',3,'0x180002038'))

    def test_stream_rollover_and_damaged_inner_ring(self):
        stream=(bytes(range(1,250))*800)
        head={'msg_mode':1,'msg_head':len(stream),'msg_resyncs':0}
        lines=[f'[erhai kmsg] first={at} bytes={len(stream[at:at+8100])} data={stream[at:at+8100].hex()}\n'.encode()
               for at in range(0,len(stream),8100)]
        merged,report=D['history'](head,stream[-131072:],lines)
        self.assertEqual(merged,stream)
        self.assertFalse(report['gaps'])
        merged,report=D['history'](head,stream[-131072:],lines[1:])
        self.assertEqual(report['gaps'],[[0,8100]])
        self.assertTrue(merged.endswith(stream[8100:]))
        self.assertRaises(ValueError,D['ring'],struct.pack('<4sIII',b'CLI1',0,1,0)+bytes(128),'client')

    def test_header_store_checker(self):
        check=runpy.run_path(str(ROOT/'scripts/check-erhai-gpu-addon.py'))['check_diag_header']
        # Observed 24A446-linked arm64e header writer, including the CRC store.
        words=[0xd28a48a9,0xf2a90869,0xf2c60969,0xf2e60629,0xf9005669,0xb900b268]
        check(struct.pack('<6I',*words))
        for i in range(6):
            candidate=words.copy()
            candidate[i]^=0x400
            with self.assertRaises(ValueError):
                check(struct.pack('<6I',*candidate)+b'ERCHK010')

    def test_late_client_slides(self):
        with tempfile.TemporaryDirectory() as work:
            files=Path(work)
            text='C 63 ffffffff 0 backboardd 12000000\nN 344 Preferences\nN 113 iconservicesagen\n'
            data=ring(b'LAT1','<QQII6Q',[1111,42,9,113,2,0x18b8000,0,0,0,0])
            (files/'kernel.latency.bin').write_bytes(data)
            self.assertNotIn('slide',D['target_table'](text,[],files)[63])
            slots=[b'[erhai main] seq=2 pid=63 slide=18b8000\n[erhai ipc] pid=344 slide=18b8000\n']
            a=D['target_table'](text,slots,files)
            self.assertEqual(a[63]['slide'],0x18b8000)
            self.assertEqual(a[344]['name'],'Preferences')
            self.assertEqual(a[113]['slide_sources'],['LAT1'])
            slots.append(b'[erhai main] seq=3 pid=63 slide=1230000\n')
            a=D['target_table'](text,slots,files)
            self.assertTrue(a[63]['ambiguous_slide'])
            self.assertNotIn('slide',a[63])

    def test_selected_configuration(self):
        import tomllib
        args=tomllib.loads((ROOT/'board.toml').read_text())['payload']['kernel_args']
        self.assertIn('build-tag=erhai-3d01',args)
        self.assertFalse(any(arg.startswith('diag=') for arg in args))
        self.assertIn('data-persist=2',args)
        self.assertLess(len(' '.join(args).encode()),1000)
        self.assertFalse(any(x.startswith(('shots','autoreset','data-reset','erhai-ls-')) for x in args))
        self.assertIn('erhai-diag-shutdown.patch',(ROOT/'patches/xnu-12377/series').read_text())
        self.assertIn('native_ufs_log_sync()',LOG)
        self.assertIn('er_diag_publish(k.target,k.filled)',LOG)
        self.assertIn('boot_diag_scan(k.limit-16u)',LOG)
        self.assertIn('if (multi)',LOG)
        self.assertIn('er_msg_history',LOG)


if __name__=='__main__':
    unittest.main()
