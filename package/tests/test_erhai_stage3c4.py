#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Test the compiled Erhai selectors and log code against host doubles."""
import os
from pathlib import Path
import runpy
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
PKG = ROOT/'package'
UI = (PKG/'BootUiTraceProbe.c').read_text()
TOOLS = runpy.run_path(str(ROOT/'scripts/symbolicate-erhai-ui.py'))


def run(code):
    with tempfile.TemporaryDirectory() as d:
        exe = Path(d)/'host'
        cmd = ['xcrun','clang','-std=c17','-O1','-Wall','-Wextra','-Werror','-Wno-unused-function',
               '-Wno-unused-variable','-fsanitize=address,undefined','-fno-sanitize-recover=all',
               '-I',PKG,'-x','c','-','-o',exe]
        subprocess.run(cmd,input=code.encode(),check=True)
        subprocess.run([exe],check=True)


MODEL = r'''
#include <stdbool.h>
#include <stdint.h>
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include "BootUiTraceCore.h"
typedef void *vm_map_t;
typedef void *event_t;
typedef const char *proc_t;
typedef struct {uint64_t task_shared_region_slide;} *task_t;
typedef struct {uint64_t pc,lr,fp;} arm_saved_state_t;
typedef unsigned mach_port_type_t;
static unsigned held,notifications;
static proc_t process;
static task_t kernel_task;
static proc_t current_proc(void) {return process;}
static const char *proc_best_name(proc_t p){return p;}
static int proc_pid(proc_t p){assert(p==process);return 312;}
static task_t current_task(void){static struct {uint64_t slide;} task={0x10000};return (task_t)&task;}
static int current_thread(void){return 1;}
static unsigned thread_tid(int t){assert(t==1);return 314;}
static bool is_saved_state64(arm_saved_state_t *s){return s->pc!=0;}
static uint64_t argument;
static uint64_t get_saved_state_reg(arm_saved_state_t *s,unsigned i){assert(s && i==26);return argument;}
static unsigned reads;
static unsigned char data[32768];
static vm_map_t current_map(void){return data;}
static void vm_map_reference(vm_map_t m){assert(m==data);++held;}
static uint64_t mach_absolute_time(void){return 1234000000;}
static void absolutetime_to_nanoseconds(uint64_t t,uint64_t *out){*out=t;}
static uint64_t task_get_all_image_info_addr(task_t t){assert(t);return 4096;}
static uint64_t get_saved_state_pc(arm_saved_state_t *s){return s->pc;}
static uint64_t get_saved_state_lr(arm_saved_state_t *s){return s->lr;}
static uint64_t get_saved_state_fp(arm_saved_state_t *s){return s->fp;}
static void thread_wakeup(event_t e){assert(e);++notifications;}
static int read_user(void *m,uint64_t at,void *out,unsigned n){
    assert(m==data);++reads;if(at>=sizeof data || n>sizeof data-at)return 1;
    memcpy(out,data+at,n);return 0;
}
''' + UI[UI.index('enum { ER_TRAPS'):UI.index('static void er_port_info')]


class Stage3C4(unittest.TestCase):
    def test_user_breakpoint_and_frames(self):
        run(MODEL+r'''
int main(void) {
    arm_saved_state_t state={0x4080,0x180010100ull,23040};
    process="CalculatorWidget";
    erhai_widget_breakpoint(&state,0x1234,6,1,state.pc);
    assert(held==0 && notifications==0);
    er_enabled=1;
    process="CalculatorWidgetTest";
    erhai_widget_breakpoint(&state,0x1234,6,1,state.pc);
    assert(!held);
    for(unsigned i=0;i<3;i++){
        process=er_targets[i];
        for(unsigned j=0;j<4;j++)erhai_widget_breakpoint(&state,0xf2004321u,6,1,state.pc);
        assert(held==3*(i+1) && notifications==held && er_omitted==i+1);
    }
    assert(!reads); // exception path did not touch user pages
    struct er_trace *r=&er_traps[0].trace;
    assert(r->pid==312 && r->exception==6 && r->code==1 && r->subcode==state.pc && r->brk==0x4321);
    uint64_t a[]={1ull<<32,8192}, image=16384, pair[]={0,0x180010304ull};
    uint32_t header[]={0xfeedfacf,0,0,2,1,72,0,0},cmd[]={0x19,72};
    uint64_t size=4096;
    memcpy(data+4096,a,sizeof a);
    memcpy(data+8192,&image,8);
    memcpy(data+image,header,sizeof header);
    memcpy(data+image+32,cmd,8);
    memcpy(data+image+40,"__TEXT",7);
    memcpy(data+image+64,&size,8);
    memcpy(data+state.fp,pair,sizeof pair);
    char row[ER_ROW]="TEST";
    int n=er_frames(row,4,r,data);
    assert(n>0 && n<ER_ROW && strstr(row,"image=4000"));
    assert(strstr(row,"pc_rel=M+80 lr_rel=C+100 walk=0 frames=180010304"));
    uint64_t offset=0;
    assert(er_relative(20480,16384,4096,65536,&offset)=='?' && !offset);
    assert(er_relative(0x300010000ull,0,0,65536,&offset)=='?');
    data[image]=0;
    size=123;assert(!er_image(data,4096,&size) && !size);
    r->bt.fp=3;
    er_frames(row,4,r,data);
    assert(r->bt.error==2);
}
''')

    def test_control_action_marker(self):
        run(MODEL+r'''
int main(void) {
    process="WorldClockWidget";
    arm_saved_state_t state={0x181eeaf54ull,0x181eeaf54ull,23040};
    uint64_t pair[]={0,0x18bd84b14ull};
    memcpy(data+state.fp,pair,sizeof pair);
    er_enabled=1;
    for(unsigned i=0; i<3; ++i) {
        argument=i?0x12345678:0;
        if(i==2)++state.pc;
        unsigned previous=reads;
        erhai_widget_breakpoint(&state,0xf2000001u,6,1,state.pc);
        assert(previous==reads);
        struct er_trace *r=&er_traps[i+3].trace;
        char row[ER_ROW]="TEST";
        assert(er_frames(row,4,r,data)>0);
        assert(!strstr(row,"12345678"));
        if(i==2)assert(!strstr(row,"x26_zero"));
        else assert(strstr(row,i?" x26_zero=0 ":" x26_zero=1 "));
        pair[1]+=4;memcpy(data+state.fp,pair,sizeof pair);
        er_frames(row,4,r,data);
        assert(!strstr(row,"x26_zero"));
        pair[1]-=4;memcpy(data+state.fp,pair,sizeof pair);
    }
}
''')

    def test_receive_only_is_not_a_server(self):
        block = UI[UI.index('static void er_port_info'):UI.index('// One first thread')]
        run(MODEL+r'''
typedef int ipc_space_t;
typedef struct {struct {unsigned imq_msgcount;}ip_messages;}*ipc_port_t;
#define IP_NULL NULL
#define MACH_RCV_MSG 2
#define MACH_SEND_MSG 1
#define MACH_RCV_SYNC_WAIT 0x4000
#define MACH_PORT_VALID(p) ((p)>0 && (p)!=~0u)
#define KERN_SUCCESS 0
#define MACH_PORT_TYPE_RECEIVE 0x20000
static int locks,sends,sets,reply;
static ipc_space_t ipc_space_kernel;
static int mach_port_type(int space,unsigned port,unsigned *out){
 assert(space==2 && port==0x217);*out=sets?0x80000:MACH_PORT_TYPE_RECEIVE;return 0;
}
static int ipc_port_translate_receive(int s,unsigned name,ipc_port_t *out) {
 static struct {unsigned count;} port={3};assert(s==2 && name==0x217 && !sets && !locks);
 ++locks;*out=(ipc_port_t)&port;return 0;
}
static bool ip_is_special_reply_port(ipc_port_t p){assert(locks && p);return reply;}
static int ipc_special_reply_get_pid_locked(ipc_port_t p){assert(locks && p);return 37;}
static int ipc_port_translate_send(int s,unsigned name,ipc_port_t *out) {
 static struct {unsigned count;} port={1};
 assert(s==2 && !locks && name==0x311);++locks;++sends;*out=(ipc_port_t)&port;return 0;
}
static bool ip_in_space(ipc_port_t p,int s){assert(locks && p);return s==2;}
static int ipc_port_get_receiver_task_locked(ipc_port_t p,void *r){assert(p && !r && locks);return 39;}
static void ip_mq_unlock(ipc_port_t p){assert(p && locks==1);--locks;}
static void proc_name(int pid,char *out,int len){assert(!locks);snprintf(out,len,"service%d",pid);}
''' + block + r'''
int main(void) {
 struct er_trace r={.pid=382};
 r.bt.regs[1]=2; r.bt.regs[3]=0x311; r.bt.regs[5]=0x217ull<<32;
 char row[ER_ROW];
 sets=1;
 er_port_info(row,&r,data,2,0);
 assert(!sends && !locks && strstr(row,"rcv=217 rights=80000") && strstr(row,"peer=-1 process=-"));
 sets=0;reply=1;
 er_port_info(row,&r,data,2,0);
 assert(!sends && !locks && strstr(row,"special=1") && strstr(row,"peer=37 process=service37"));
 r.bt.regs[1]=3;r.bt.regs[4]=0x313ull<<32;
 er_port_info(row,&r,data,2,0);
 assert(sends==1 && !locks && strstr(row,"send=311 msgid=313") && strstr(row,"peer=39 process=service39"));
}
''')

    def test_host_decoder(self):
        trap = (b'[erhai trap] pid=2 tid=5 index=0 slide=10000 pc=180011000 lr=180012004 '
                b'frames=180013004/180014004\n')
        ipc = trap.replace(b'trap',b'ipc')
        rows = list(TOOLS['records']([trap+ipc,trap+ipc]))
        self.assertEqual([k for k,_ in rows],['trap','ipc','ipc'])
        self.assertEqual(list(TOOLS['frames'](rows[0][1])),
                         [f'cache@{0x180000000+4096*i:#x}' for i in range(1,5)])
        with self.assertRaises(ValueError):
            list(TOOLS['records']([b'[erhai ipc] pid=1']))

    @unittest.skipUnless(os.getenv('ERHAI_DYLD_CACHE'), 'supply a local 24A446 shared cache')
    def test_pinned_symbols(self):
        table=TOOLS['Symbols'](Path(os.environ['ERHAI_DYLD_CACHE']))
        self.assertIn('mach_msg2_trap',table.resolve(0x237f1eccc))
        self.assertIn('framebuffer_pixel_format',table.resolve(0x184461838))
        self.assertIn('ControlAction.swift:58',table.resolve(0x18bd74b10))
        self.assertNotIn('ControlAction.swift:58',table.resolve(0x18bd74b14))


if __name__ == '__main__':
    unittest.main()
