// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run the exact staged menu header. Any unexpected MMIO address, request,
// countdown or overlong poll is a test failure.
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

typedef uintptr_t UINTN;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef bool BOOLEAN;
#define STATIC static
#define CONST const
#define FALSE false
#define TRUE true
#define EFI_ERROR(x) ((x) != 0)
enum { SCAN_UP = 1, SCAN_DOWN = 2, CHAR_CARRIAGE_RETURN = 13, UniXNUEntryXnu = 3 };
typedef struct { unsigned ScanCode, UnicodeChar; } EFI_INPUT_KEY;
typedef struct { wchar_t Notice[10]; } UNIXNU_UI;
typedef struct {
    const char *Id;
    const wchar_t *Path, *Confirm;
    void *Volume;
    UINTN ConfirmCount;
    unsigned Type;
    bool KextConfigError;
} UNIXNU_ENTRY;
typedef struct {
    UINTN EntryCount, DefaultIndex;
    UNIXNU_ENTRY *Entries;
    char Error[10], Notice[10];
    bool KextConfigError;
} UNIXNU_CONFIG;

struct Keyboard { int (*ReadKeyStroke)(struct Keyboard *, EFI_INPUT_KEY *); };
static struct { struct Keyboard *ConIn; } table, *gST = &table;
static struct {
    unsigned polls, frames, draws, footer, quiet, visible, requests;
    unsigned keys[160], current, stall_error;
    UINT64 tick;
    bool unavailable, wrong_ee, read_error;
} test;
static int stall(UINTN delay)
{
    assert(delay == 10000 && ++test.polls < 160);
    return test.polls == test.stall_error;
}
static struct { int (*Stall)(UINTN); } services = {stall}, *gBS = &services;
static int keyboard(struct Keyboard *self, EFI_INPUT_KEY *key)
{
    assert(self && test.frames == 1);
    *key = (EFI_INPUT_KEY){0};
    if (test.polls == 0) key->ScanCode = SCAN_DOWN;
    else if (test.polls == 1) key->UnicodeChar = CHAR_CARRIAGE_RETURN;
    else return 1;
    return 0;
}

#define ER_KEYS_HOST_MODEL
static UINT32 er_keys_load(UINTN);
static void er_keys_request(UINTN);
static UINT64 er_keys_ticks(void) { return ++test.tick; }
static UINT32 er_keys_frequency(void) { return 19200000; }
#include "ErhaiKeys.h"

_Static_assert(ER_KEYS_READ_STS == 0x08000100u, "only read INT_RT_STS, length 1");
static void er_keys_request(UINTN channel)
{
    assert(channel == ER_KEYS_OBSV || channel == ER_KEYS_OBSV + 0x20);
    assert(!test.unavailable && !test.wrong_ee);
    test.current = (unsigned)channel;
    ++test.requests;
}

static UINT32 er_keys_load(UINTN addr)
{
    switch (addr) {
    case ER_KEYS_CORE: return test.unavailable ? 0 : 0x70000000u;
    case ER_KEYS_CORE+4: return 2;
    case ER_KEYS_CORE+0x2000: return 0x01300;
    case ER_KEYS_CORE+0x2004: return 0x18d00;
    case ER_KEYS_CNFG: return test.wrong_ee ? 1 : 0;
    case ER_KEYS_CNFG+4: return 0;
    default: break;
    }
    if (addr == test.current + 8) return test.read_error ? 2 : 1;
    assert(addr == test.current + 0x18);
    unsigned key = test.keys[test.polls];
    if (test.current == ER_KEYS_OBSV)
        return ((key & 1) << 7) | ((key & 2) << 5);
    return !(key & 4);
}

#define AsciiStrCmp strcmp
#define UniXNULog(log) do { if (strstr(log,"silent xnu")) test.quiet++; else test.visible++; } while (0)
#define UniXNUUiDrawFrame(ui,conf) do { ++test.frames; } while (0)
#define UniXNUUiDrawEntry(ui,conf,index,on) do { assert((index)<(conf)->EntryCount); ++test.draws; } while (0)
#define UniXNUUiDrawStatus(ui,n,text) do { assert((n)<3 && (text)[0]); ++test.footer; } while (0)
#include "ErhaiQuietMenu.h"

static UNIXNU_ENTRY entries[3];
static UNIXNU_CONFIG config;
static UNIXNU_UI ui;
static void init(void)
{
    memset(&test,0,sizeof(test));
    memset(&ui,0,sizeof(ui));
    gST->ConIn = NULL;
    entries[0] = (UNIXNU_ENTRY){.Id="xnu", .Path=L"Payloads/kernel.macho",
                               .Volume=&ui, .Type=UniXNUEntryXnu};
    config = (UNIXNU_CONFIG){.Entries=entries, .EntryCount=3};
}

static void hold(unsigned start,unsigned end,unsigned keys)
{
    assert(start < end && end <= 160);
    for (unsigned i=start; i<end; ++i) test.keys[i] = keys;
}
static void expect_quiet(unsigned stall_count)
{
    assert(ErhaiQuietMenu(&ui,&config,true)==config.DefaultIndex);
    assert(test.polls==stall_count && test.quiet==1);
    assert(!(test.frames || test.draws || test.footer || test.visible));
}
static void expect_visible(bool countdown, unsigned chosen)
{
    assert(ErhaiQuietMenu(&ui,&config,countdown)==chosen);
    assert(test.frames==1 && test.draws>=3 && test.footer>=2);
    assert(!test.quiet && test.visible==1);
}
int main(void)
{
    for (unsigned key=0; key<8; ++key) {
        if (key==ErVolumeUp) continue;
        init(); hold(0,160,key); expect_quiet(0);
        assert(test.requests==2);
    }
    for (unsigned count=1; count<=12; ++count) {
        init(); hold(0,count,ErVolumeUp); expect_quiet(count);
    }
    init(); test.unavailable=true; expect_quiet(0); assert(!test.requests);
    init(); test.wrong_ee=true; expect_quiet(0); assert(!test.requests);
    init(); test.read_error=true; expect_quiet(0);
    init(); hold(0,160,ErVolumeUp); test.stall_error=2; expect_quiet(2);
    init(); config.DefaultIndex=2; entries[2]=entries[0]; expect_quiet(0);
    puts("PASS zero frames, zero delay without hold, early release, chord, wrong owner and read failure");

    init(); hold(0,23,ErVolumeUp); hold(32,41,ErVolumeDown); hold(53,64,ErPower);
    expect_visible(true,1); assert(test.polls==68 && test.draws==5);
    init(); hold(0,13,ErVolumeUp); hold(26,38,ErVolumeUp); hold(56,71,ErPower);
    expect_visible(true,2); assert(test.polls==75 && test.draws==5);
    init(); hold(0,20,ErVolumeUp); hold(28,32,ErVolumeDown); hold(46,55,ErPower);
    hold(55,57,ErPower|ErVolumeUp); hold(76,92,ErPower);
    expect_visible(true,0); assert(test.polls==96 && test.draws==3);
    puts("PASS sustained volume-up debug entry, no auto-repeat, navigation, release-only confirmation");

    for (int fault=0; fault<10; ++fault) {
        init();
        switch (fault) {
        case 0: ui.Notice[0]=L'!'; break;
        case 1: config.Error[0]='!'; break;
        case 2: config.Notice[0]='!'; break;
        case 3: config.KextConfigError=true; break;
        case 4: entries[0].Confirm=L"confirm"; break;
        case 5: entries[0].Type=1; break;
        case 6: entries[0].Volume=NULL; break;
        case 7: entries[0].Id="other"; break;
        case 8: entries[0].Path=L""; break;
        case 9: entries[0].KextConfigError=true; break;
        }
        hold(15,29,ErVolumeDown); hold(40,56,ErPower); expect_visible(true,1);
    }
    init(); hold(0,19,ErPower); hold(26,38,ErVolumeUp); hold(51,66,ErPower);
    expect_visible(false,2); assert(test.polls==70);
    init(); struct Keyboard kb={keyboard}; test.unavailable=true; gST->ConIn=&kb;
    expect_visible(false,1);
    puts("PASS configuration refusal, visible loader-return menu, physical-button and keyboard recovery");
    return 0;
}
