// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
enum {kPEHaltCPU,kPERestartCPU,kPEHangCPU,kPEUPSDelayHaltCPU,kPEPanicRestartCPU,
      kPEPanicSync,kPEPagingOff,kPEPanicBegin,kPEPanicEnd,kPEPanicRestartCPUNoCallouts,
      kPEPanicDiagnosticsDone,kPEPanicDiagnosticsInProgress};
#include "../BootPower.h"
static unsigned calls;
static uint32_t last;
static int observe(uint32_t op){calls++;last=op;return 13;}
int main(void){
    for(unsigned k=0;k<15;k++)for(int off=0;off<2;off++)for(int reset=0;reset<2;reset++){
        unsigned want=0;
        if(off && (k==kPEHaltCPU||k==kPEUPSDelayHaltCPU))want=0x84000008;
        if(reset && (k==kPERestartCPU||k==kPEPanicRestartCPU||k==kPEPanicRestartCPUNoCallouts))want=0x84000009;
        calls=0;last=0;
        int r=boot_power_dispatch(k,off,reset,observe);
        if(want)assert(r==13 && calls==1 && last==want);
        else assert(calls==0 && last==0 && r!=13);
    }
    puts("PASS 60 PSCI feature/notification combinations; no transition during sync or setup");
}
