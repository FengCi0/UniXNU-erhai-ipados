#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host checks for the measured 3C failure cases and the DPU12 handoff."""
import re
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
PATCHES = ROOT/'patches/xnu-12377'


def added(name):
    return '\n'.join(line[1:] for line in (PATCHES/name).read_text().splitlines()
                     if line.startswith('+') and not line.startswith('+++'))


def execute(src):
    with tempfile.TemporaryDirectory() as t:
        exe = Path(t)/'check'
        subprocess.run(['xcrun','clang++','-std=c++20','-O2','-Wall','-Wextra','-Werror',
                        '-fsanitize=address,undefined','-fno-sanitize-recover=all',
                        '-I',ROOT/'package','-x','c++','-','-o',exe], input=src.encode(),check=True)
        subprocess.run([exe],check=True)


class TestStage3C2(unittest.TestCase):
    def test_budget(self):
        text = added('erhai-widget-footprint.patch')
        self.assertEqual(text.count('erhai_widget_after_exec(p);'), 2)
        predicates = text[text.index('static bool'):text.index('/* xpcproxy')]
        inherited = re.search(r'(?m)^void erhai_widget_after_exec\(proc_t p\);.*?^\}', text, re.S)[0]
        direct = text[text.index('\tif (active_limit == 30'):].split('proc_list_lock();')[0]
        execute('''
#include <cstring>
#include <initializer_list>
#include <cassert>
struct Proc {const char *name; bool platform; int p_memstat_memlimit_active; bool fatal; int p_memstat_memlimit_inactive=0; bool inactiveFatal=false;};
using proc_t = Proc *;
int locks;
bool csproc_get_platform_binary(proc_t p) { return p->platform; }
const char *proc_best_name(proc_t p) { return p->name; }
bool _memstat_proc_active_memlimit_is_fatal(proc_t p) { return p->fatal; }
bool _memstat_proc_inactive_memlimit_is_fatal(proc_t p) { return p->inactiveFatal; }
void proc_list_lock() {++locks;}
void proc_list_unlock() {--locks;}
void memorystatus_raise_memlimit_locked(proc_t p,int value,int inactive) {
    assert(locks==1 && (!inactive || !value));
    if(value) p->p_memstat_memlimit_active=value;
    if(inactive) p->p_memstat_memlimit_inactive=inactive;
}
''' + predicates + inherited + '''
int limit(proc_t p, int active_limit, int options, int inactive_limit=0) {
    const int MEMLIMIT_ACTIVE_FATAL = 1, MEMLIMIT_INACTIVE_FATAL=2;
''' + direct + '''
    return inactive_limit?inactive_limit:active_limit;
}
int main() {
    const char *observed[] = {"JournalWidgets","HomeWidgetLockScreen","HearingWidgetExtension","PodcastsWidget",
        "CalendarWidgetExtension","GCWidgets","HomeEnergyWidgetsExtension","JournalWidgetsSecure",
        "HealthMedicationsWidgetExtension","HealthCycleTrackingWidgetExtensi","HomeWidget",
        "com.apple.mobilenotes.WidgetExte","NewsToday2","AppStoreWidgetsExtension","NewsTag","HealthBalanceWidgetExtension"};
    for (auto name : observed) {
        Proc proc{name,true,30,true};
        assert(limit(&proc,30,1)==64 && limit(&proc,30,0)==30);
        assert(limit(&proc,24,1)==24 && limit(&proc,80,1)==80 && limit(&proc,-1,1)==-1);
        erhai_widget_after_exec(&proc);
        assert(!locks && proc.p_memstat_memlimit_active==64);
        proc.platform=false; proc.p_memstat_memlimit_active=30;
        erhai_widget_after_exec(&proc);
        assert(proc.p_memstat_memlimit_active==30 && limit(&proc,30,1)==30);
    }
    for (const char *name: {"iconservicesagent","com.apple.MapKit.SnapshotService"}) {
        const int n=name[0]=='i'?15:14;
        Proc p{name,true,1224,true,n,true};
        assert(limit(&p,1224,3,n)==64 && limit(&p,1224,1,n)==n);
        assert(limit(&p,1224,3,-1)==-1 && limit(&p,1224,3,29-n)==29-n);
        assert(limit(&p,1224,3,96)==96 && limit(&p,30,3)==30);
        erhai_widget_after_exec(&p);
        assert(!locks && p.p_memstat_memlimit_active==1224 && p.p_memstat_memlimit_inactive==64);
        p.p_memstat_memlimit_inactive=n;p.inactiveFatal=false;
        erhai_widget_after_exec(&p);
        assert(p.p_memstat_memlimit_inactive==n);
        p.inactiveFatal=true;p.platform=false;
        erhai_widget_after_exec(&p);
        assert(p.p_memstat_memlimit_inactive==n && limit(&p,1224,3,n)==n);
    }
    const char *other[]={"", "Preferences", "WidgetRenderer_Default","HomeWidgetOther","xpcproxy","dasd"};
    for (auto name:other) {
        Proc p{name,true,30,true};
        erhai_widget_after_exec(&p);
        assert(p.p_memstat_memlimit_active==30 && limit(&p,30,1)==30);
    }
}
''')

    def test_smaller_mapping(self):
        text = added('erhai-decmpfs-map-pressure.patch')
        retry = text[text.index('if (kr == KERN_NO_SPACE'):]
        execute('''
#include <cassert>
#include <cstdint>
#include <cstddef>
using user_ssize_t = int64_t;
#define MAX(a,b) ((a)>(b)?(a):(b))
int attempt(int kr, int released, size_t alignment_size, user_ssize_t remaining, user_ssize_t capacity) {
    const int KERN_NO_SPACE=3, KERN_SUCCESS=0;
    user_ssize_t map_limit=remaining, curUplPos=0, curUplSize=0;
    void *upl=nullptr,*pli=nullptr,*data=nullptr;
    int calls=0;
    while (remaining) {
        assert(++calls<=65);
        curUplPos+=curUplSize;
        curUplSize=remaining<map_limit?remaining:map_limit;
        assert(curUplPos%alignment_size==0 && curUplSize%alignment_size==0);
        if (curUplSize>capacity) {
''' + retry + '''
            return -calls;
        }
        assert(!upl && !pli && !data);
        remaining-=curUplSize;
    }
    return int(curUplPos+curUplSize);
}
int main() {
    assert(attempt(3,0,4096,1048576,65536)==1048576);
    assert(attempt(3,0,131072,1048576,131072)==1048576);
    assert(attempt(3,0,65536,65536,0)==-1);
    assert(attempt(3,0,131072,131072,0)==-1);
    assert(attempt(1,0,4096,1048576,0)==-1);
    assert(attempt(3,1,4096,1048576,0)==-1);
}
''')

    def test_flip_policy(self):
        execute('''
#include "ErhaiFlipPolicy.h"
#include <cassert>
using namespace erhai_flip;
int main() {
    assert(eligible(true,3392,2400,13568,kBgra,1,kFrame));
    assert(!eligible(true,3392,2400,13568,0x52476841,1,kFrame*2));
    assert(!eligible(false,3392,2400,13568,kBgra,1,kFrame));
    assert(!eligible(true,3392,2400,13568,kBgra,2,kFrame));
    assert(!eligible(true,3392,2400,13568,kBgra,1,kFrame-1));
    for (unsigned bits=0;bits<256;++bits) for(unsigned route=0;route<8;++route) {
        bool ok=permitted(2,4,bits&1,bits&2,bits&4,7,route,120000,bits&8,bits&16);
        assert(ok==((bits&31)==31 && (route==4 || route==5)));
    }
    for (unsigned mask=0;mask<16;++mask)
        assert(permitted(2,4,true,true,1,mask,4,90000,true,true)==((mask&7)==7));
    assert(!permitted(2,4,true,true,1,15,4,0,true,true));
    assert(!permitted(1,4,true,true,1,15,4,120000,true,true));
    assert(streamMatches(0x80020800,3,3));
    assert(!streamMatches(0x80000801,3,3));
    assert(!streamMatches(0x80030800,3,3));
    assert(!streamMatches(0x80000042,3,3));
    assert(streamMatches(0x80000042,3,4));
    uint64_t now=100;
    unsigned waits=0;
    uint32_t issued=7,done=5,epoch=4;
    auto query=[&](uint32_t *s,uint32_t *d,uint32_t *e){*s=issued;*d=done;*e=epoch;return true;};
    const auto prefix=capture(now,query);
    issued=13;
    auto complete=[&](uint32_t seq,uint64_t deadline){
        assert(seq==7 && deadline==100+kBudgetNs);
        ++waits; now+=17000000;done=7;
    };
    auto clock=[&]{return now;};
    assert(producerReady(prefix,query,complete,clock)==Readiness::Ready && waits==1);
    assert(producerReady(prefix,query,complete,clock)==Readiness::Ready && waits==1);
    ++epoch;
    assert(producerReady(prefix,query,complete,clock)==Readiness::Reset && waits==1);
    issued=0;
    assert(producerReady(capture(now,query),query,complete,clock)==Readiness::Invalid);
    issued=0xffffffff;done=1;
    assert(producerReady(capture(now,query),query,complete,clock)==Readiness::Ready && waits==1);
    issued=20;done=1;
    auto stuck=capture(now,query);
    auto interrupted=[](uint32_t,uint64_t){};
    assert(producerReady(stuck,query,interrupted,clock)==Readiness::Interrupted);
    auto timeout=[&](uint32_t,uint64_t until){now=until;++waits;};
    assert(producerReady(stuck,query,timeout,clock)==Readiness::Timeout && waits==2);
    assert(producerReady(stuck,query,timeout,clock)==Readiness::Timeout && waits==2);
    auto reset=[&](uint32_t seq,uint64_t){done=seq;++epoch;};
    assert(producerReady(capture(now,query),query,reset,clock)==Readiness::Reset);
    for(unsigned i=1;i<=25;i++)assert(waitBucket(i*1000000)>=waitBucket((i-1)*1000000));
}
''')


if __name__ == '__main__':
    unittest.main()
