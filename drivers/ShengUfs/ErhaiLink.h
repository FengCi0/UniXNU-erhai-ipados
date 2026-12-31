// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8750 firmware handoff. Only used with the old request list stopped and
// interrupts masked. UIC commands below never submit a block request.
// Board reference: yzddmr6/onepluspad-2pro-macos, drivers/soc/ufs/RootQueue.h.
static bool hostStartErhaiQueue (const char **why)
{
  constexpr unsigned is = 0x20, hcs = 0x30, ahit = 0x18, iacr = 0x4c;
  constexpr uint32_t uccs = 1U << 10, uhxs = 1U << 5, ucrdy = 1U << 3;
  constexpr uint32_t errors = kUfsFatalStatus | (1U << 2); // include UIC error
  constexpr uint32_t peerGet = 0x03, powerMode = 0x1571U << 16, exitH8 = 0x18;
  UfsRootDiagnostics &d = gRootDiagnostic;
  auto fail = [&] (const char *reason, IOReturn result) {
    *why = reason;
    recordTransport (result, 15);
    return false;
  };
  d.stage = "UFS link handoff";
  d.initialAhit = read32 (gHost.hc, ahit);
  d.initialIacr = read32 (gHost.hc, iacr);
  if (d.initialAhit) hostWrite (ahit, 0);
  if (read32 (gHost.hc, ahit)) return fail ("AHIT still active", kIOReturnIOError);

  // UCCS and UHXS can arrive separately. Only acknowledge our completion
  // bits. A timed-out command may still be in flight, so never resubmit it.
  auto uic = [&] (uint32_t op, uint32_t arg) {
    d.linkCommand = op;
    d.linkResult = 0xffffffffU;
    if (!hostWaitRegister (hcs, ucrdy, ucrdy))
      return fail ("UIC not ready", kIOReturnTimeout);
    const uint32_t completion = uccs | (op == exitH8 ? uhxs : 0U);
    if (read32 (gHost.hc, is) & errors) return fail ("prior UIC error", kIOReturnIOError);
    hostWrite (is, completion);
    hostWrite (0x94, arg);
    hostWrite (0x98, 0);
    hostWrite (0x9c, 0);
    hostWrite (0x90, op);
    if (!hostWaitRegister (is, uccs, uccs)) return fail ("UIC completion timeout", kIOReturnTimeout);
    d.linkResult = read32 (gHost.hc, 0x98) & 0xffU;
    if (read32 (gHost.hc, is) & errors) return fail ("UIC error", kIOReturnIOError);
    if (op == exitH8) {
      if (d.linkResult) return fail ("Hibern8 exit rejected", kIOReturnIOError);
      if (!hostWaitRegister (is, uhxs, uhxs, 500))
        return fail ("Hibern8 exit timeout", kIOReturnTimeout);
      if ((read32 (gHost.hc, is) & errors) || ((read32 (gHost.hc, hcs) >> 8) & 7U) != 1U)
        return fail ("Hibern8 exit status", kIOReturnIOError);
    }
    hostWrite (is, completion);
    return true;
  };

  // HCS.DP can remain set while the link is asleep. Check the device's
  // PA_PWRMode rather than assuming local controller readiness is sufficient.
  d.stage = "peer PA_PWRMode";
  if (!uic (peerGet, powerMode)) return false;
  d.firstPeerResult = d.linkResult;
  if (d.firstPeerResult) {
    // OPD2413 returned DME_FAILURE on the initial PA_PWRMode peer read
    // without a controller error. Allow one wake only for this initial
    // probe. Neither code constitutes a successful response.
    constexpr uint32_t peerCommFailure = 0x08, dmeFailure = 0x0a;
    if (d.firstPeerResult != peerCommFailure && d.firstPeerResult != dmeFailure)
      return fail ("peer query rejected", kIOReturnIOError);
    d.stage = "Hibern8 exit";
    if (!uic (exitH8, 0)) return false;
    d.stage = "peer after Hibern8";
    if (!uic (peerGet, powerMode)) return false;
    if (d.linkResult) return fail ("peer still unavailable", kIOReturnNotReady);
  }
  d.peerPower = read32 (gHost.hc, 0x9c);
  d.stage = "legacy request list";
  if (d.initialIacr & (1U << 31)) hostWrite (iacr, 0);
  if (read32 (gHost.hc, iacr) & (1U << 31))
    return fail ("aggregation still enabled", kIOReturnIOError);
  return hostStartQueue (why);
}
