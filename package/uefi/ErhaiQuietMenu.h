// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2413 only. The selector has released Power by the time the firmware
// starts. Require a new, sustained volume-up hold at the second menu.
#ifndef ERHAI_QUIET_MENU_H
#define ERHAI_QUIET_MENU_H

#include "ErhaiKeys.h"

enum { ErPower = 1, ErVolumeUp = 2, ErVolumeDown = 4 };

STATIC BOOLEAN
ErhaiVolumeHeld (CONST ErKeys *Keys)
{
    for (UINTN i = 0; i <= 12; ++i) {
        UINT32 mask;
        // A normal boot reads once, with no stall or countdown.
        if (i && EFI_ERROR(gBS->Stall(10000))) return FALSE;
        if (!er_keys_read(Keys, &mask) || mask != ErVolumeUp) return FALSE;
    }
    return TRUE;
}

// No timer on the rescue path. Never turn a failed boot into a retry loop
// if firmware input discovery, a timer, or the observer has failed.
STATIC UINTN
ErhaiQuietMenu (UNIXNU_UI *Ui, UNIXNU_CONFIG *Config, BOOLEAN Countdown)
{
    UINTN count = Config->EntryCount;
    UINTN selected = Config->DefaultIndex;
    CONST UNIXNU_ENTRY *entry = &Config->Entries[selected];
    ErKeys keys = {0};
    BOOLEAN present = er_keys_frequency() == 19200000U && er_keys_init(&keys);
    if (Countdown && Ui->Notice[0] == 0 && Config->Error[0] == 0 && Config->Notice[0] == 0 &&
        !Config->KextConfigError && !entry->KextConfigError && entry->Type == UniXNUEntryXnu &&
        entry->Volume && entry->Path && entry->Path[0] != 0 && entry->Id &&
        AsciiStrCmp(entry->Id, "xnu") == 0 && !entry->Confirm && !entry->ConfirmCount &&
        !(present && ErhaiVolumeHeld(&keys))) {
        UniXNULog("erhai: silent xnu");
        return selected;
    }

    // Use the normal renderer, including all error and return notices.
    UniXNULog("erhai: visible menu");
    UniXNUUiDrawFrame(Ui, Config);
    for (UINTN i = 0; i < count; ++i)
        UniXNUUiDrawEntry(Ui, Config, i, i == selected);
    UniXNUUiDrawStatus(Ui, 0, L"Select an entry");
    UniXNUUiDrawStatus(Ui, 1, present ? L"Volume: move    Power: select" : L"Up/Down: move    Enter: select");
    if (Ui->Notice[0]) UniXNUUiDrawStatus(Ui, 2, Ui->Notice);

    // Require four stable 10 ms intervals and release before arming.
    // Commit on release, cancelling chords and invalid samples. A held
    // launch key never scrolls or activates a selection.
    UINT32 candidate = 0, pending = 0;
    UINTN samples = 0;
    BOOLEAN armed = FALSE;
    for (;;) {
        UINT32 action = 0, mask;
        if (present) {
            if (!er_keys_read(&keys, &mask) || (mask && (mask & (mask - 1)))) {
                armed = FALSE;
                pending = 0;
                samples = 0;
            } else if (mask != candidate || samples == 0) {
                candidate = mask;
                samples = 1;
                if (mask && pending && mask != pending) {
                    pending = 0;
                    armed = FALSE;
                }
            } else if (samples < 5 && ++samples == 5) {
                if (!mask) {
                    action = pending;
                    pending = 0;
                    armed = TRUE;
                } else if (armed) {
                    pending = mask;
                    armed = FALSE;
                }
            }
        }
        if (!action && gST->ConIn) {
            EFI_INPUT_KEY key;
            if (!EFI_ERROR(gST->ConIn->ReadKeyStroke(gST->ConIn, &key))) {
                if (key.ScanCode == SCAN_UP) action = ErVolumeUp;
                if (key.ScanCode == SCAN_DOWN) action = ErVolumeDown;
                if (key.UnicodeChar == CHAR_CARRIAGE_RETURN) action = ErPower;
            }
        }
        if (action == ErPower) return selected;
        if (action == ErVolumeUp || action == ErVolumeDown) {
            UINTN previous = selected;
            selected = (selected + (action == ErVolumeUp ? count - 1 : 1)) % count;
            UniXNUUiDrawEntry(Ui, Config, previous, FALSE);
            UniXNUUiDrawEntry(Ui, Config, selected, TRUE);
        }
        gBS->Stall(10000);
    }
}
#endif
