// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "WifiRddm.h"

#ifdef ERHAI_IPADOS27
#ifndef ERHAI_WIFI_CRASH_HOST_TEST
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

namespace sm8750wifi::erhai {

constexpr size_t kCrashReasonMax = 128;

// Bounded, serial-masked post-mortem snapshot captured BEFORE safeOff() when
// WCN7860 enters RDDM/SYSERR or stalls at MHI/IPCR/QMI/WMI startup.
// Never holds SSIDs, keys, MAC addresses, or raw kernel pointers.
struct CrashSnapshot {
  uint32_t recorded = 0;   // published last with __ATOMIC_RELEASE
  uint32_t where = 0;      // 40=l4-boot, 41=l4-amss, 50=l5-ipcr, 51=l5-qrtr, 52=l5-qmi, 60=l6-scan, 80=l8-sta
  uint32_t mhiStatus = 0;
  uint32_t ee = 0;
  uint32_t bhiErr = 0;
  uint32_t bhiDbg[3] = {};
  uint32_t rxVecStatus = 0;
  uint32_t rddmArmed = 0;
  uint32_t rddmPoll = 0;   // 0=waiting, 1=complete, 2=error
  uint32_t rddmSegs = 0;
  uint32_t rddmDataEnd = 0;
  uint32_t rddmWord0 = 0;
  uint32_t rddmWord1 = 0;
  uint32_t smmuScr0 = 0;
  uint32_t smmuGfsr = 0;
  uint32_t smmuGfsynr1 = 0;
  uint32_t smmuBank = 0;
  uint32_t smmuSctlr = 0;
  uint32_t smmuFsr = 0;
  uint32_t smmuFsynr0 = 0;
  uint64_t smmuFar = 0;
  uint32_t msiEnabled = 0;
  uint32_t msiChanged = 0;
  uint32_t msiFirstVal = 0;
  uint32_t pciEpCmd = 0;
  uint32_t pciRpSec = 0;
  uint32_t parfInt = 0;
  uint32_t cmdRpOff = 0xffffffffu;
  uint32_t cmdWpOff = 0xffffffffu;
  uint32_t ev0RpOff = 0xffffffffu;
  uint32_t ev0WpOff = 0xffffffffu;
  uint32_t ev0AckOff = 0xffffffffu;
  uint32_t ev1RpOff = 0xffffffffu;
  uint32_t ev1WpOff = 0xffffffffu;
  uint32_t ch20Cfg = 0;
  uint32_t ch20RpOff = 0xffffffffu;
  uint32_t ch20WpOff = 0xffffffffu;
  uint32_t ch21Cfg = 0;
  uint32_t l4Writes = 0;
  uint32_t l4Acks = 0;
  uint32_t arenaUsedKib = 0;
  uint32_t qmiStep = 0;
  uint32_t qmiErr = 0;
  char reason[kCrashReasonMax + 1] = {};
};

inline uint32_t ringOffset(uint64_t ptr, uint64_t base, uint64_t len)
{
  if (!len || !base) return 0xffffffffu;
  if (!ptr) return 0xeeeeeeeeu;
  if (ptr < base || ptr > base + len) return 0xffffffffu;
  return uint32_t(ptr - base);
}

// Sanitize a decoded RDDM reason / error string into a single printable ASCII
// line (no newlines, no control chars, no '%' format markers, chip serial masked).
inline void setCrashReason(CrashSnapshot &out, const char *src, uint32_t serial)
{
  out.reason[0] = 0;
  if (!src || !*src) return;
  char tmp[kRddmReasonBytes + 1] = {};
  size_t i = 0;
  for (; src[i] && i < kRddmReasonBytes; ++i) tmp[i] = src[i];
  tmp[i] = 0;
  rddmMask(tmp, serial);
  size_t n = 0;
  bool space = true;
  for (size_t k = 0; tmp[k] && n < kCrashReasonMax; ++k) {
    const unsigned char c = static_cast<unsigned char>(tmp[k]);
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      if (!space) out.reason[n++] = ' ';
      space = true;
      continue;
    }
    if (c < 0x20 || c >= 0x7f) {
      out.reason[n++] = '.';
    } else if (c == '%') {
      out.reason[n++] = '_';
    } else {
      out.reason[n++] = char(c);
    }
    space = false;
  }
  while (n && out.reason[n - 1] == ' ') --n;
  out.reason[n] = 0;
}

inline void pickRddmReason(CrashSnapshot &out, const RddmReport &rep, uint32_t serial)
{
  if (rep.reason[0]) {
    setCrashReason(out, rep.reason, serial);
  } else if (rep.strings && rep.string[0].text[0]) {
    setCrashReason(out, rep.string[0].text, serial);
  } else if (rep.why && rep.why[0]) {
    setCrashReason(out, rep.why, serial);
  } else {
    out.reason[0] = 0;
  }
}

inline int formatWifiCrash(const CrashSnapshot &c, char *dst, unsigned bytes)
{
  if (!dst || !bytes || !__atomic_load_n(&c.recorded, __ATOMIC_ACQUIRE)) return 0;
  int total = 0;
  const int n1 = snprintf(
      dst, bytes,
      "[wifi-crash] at=%u st=%08x ee=%u bhi=%08x dbg=%08x/%08x/%08x rxv=%08x rddm=%u/%u segs=%u end=%#x w=%08x/%08x "
      "pci=%08x/%08x parf=%08x arena=%uK\n",
      c.where, c.mhiStatus, c.ee, c.bhiErr, c.bhiDbg[0], c.bhiDbg[1], c.bhiDbg[2], c.rxVecStatus, c.rddmArmed,
      c.rddmPoll, c.rddmSegs, c.rddmDataEnd, c.rddmWord0, c.rddmWord1, c.pciEpCmd, c.pciRpSec, c.parfInt,
      c.arenaUsedKib);
  if (n1 <= 0 || unsigned(n1) >= bytes) return 0;
  total += n1;
  const int n2 = snprintf(
      dst + total, bytes - unsigned(total),
      "[wifi-dma] scr0=%08x gfsr=%08x gsyn1=%08x cb=%u sctlr=%08x fsr=%08x far=%#llx fsyn0=%08x msi=%u/%u/%08x "
      "cmd=%x/%x ev0=%x/%x/%x ev1=%x/%x ch20=%04x:%x/%x ch21=%04x ctx=%u/%u qmi=%u/%u\n",
      c.smmuScr0, c.smmuGfsr, c.smmuGfsynr1, c.smmuBank, c.smmuSctlr, c.smmuFsr, (unsigned long long)c.smmuFar,
      c.smmuFsynr0, c.msiEnabled, c.msiChanged, c.msiFirstVal, c.cmdRpOff, c.cmdWpOff, c.ev0RpOff, c.ev0WpOff,
      c.ev0AckOff, c.ev1RpOff, c.ev1WpOff, c.ch20Cfg & 0xffffu, c.ch20RpOff, c.ch20WpOff, c.ch21Cfg & 0xffffu,
      c.l4Writes, c.l4Acks, c.qmiStep, c.qmiErr);
  if (n2 <= 0 || unsigned(total + n2) >= bytes) return total;
  total += n2;
  if (c.reason[0]) {
    const int n3 = snprintf(dst + total, bytes - unsigned(total), "[wifi-sfr] %s\n", c.reason);
    if (n3 > 0 && unsigned(total + n3) < bytes) total += n3;
  }
  return total;
}

}  // namespace sm8750wifi::erhai
#endif
