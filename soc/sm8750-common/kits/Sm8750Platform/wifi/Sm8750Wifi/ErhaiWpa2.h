// SPDX-License-Identifier: BSD-2-Clause-Patent
// Single-owner RSN station for WPA2-Personal, AKM 2 and CCMP-128.
// The owner keeps this object off the kernel stack, sends tx before sent(),
// and resets both this state and NetKeys whenever the association ends.
#pragma once
#include "WifiNet.h"
#include "WifiProfile.h"

#if defined(KERNEL)
#include <sys/types.h>
#include <sys/random.h>
extern "C" {
#include <corecrypto/cc.h>
#include <corecrypto/ccmode.h>
#include <corecrypto/ccaes.h>
#include <corecrypto/ccsha1.h>
// These three interfaces belong to 24A446's statically linked, namespaced
// corecrypto-2023 kernel archive. XNU's EXTERNAL_HEADERS omit their declarations.
// Keep the SHA-1 descriptor, HMAC, and PBKDF2 on that same implementation.
void cc14_cchmac(const struct ccdigest_info *, size_t, const void *, size_t, const void *, unsigned char *);
int ccpbkdf2_hmac(const struct ccdigest_info *, size_t, const void *, size_t, const void *, size_t, size_t, void *);
int ccwrap_auth_decrypt(const struct ccmode_ecb *, ccecb_ctx *, size_t, const void *, size_t *, void *);
}
#elif defined(ERHAI_WPA2_HOST_TEST)
#include <CommonCrypto/CommonCryptoError.h>
#include <CommonCrypto/CommonHMAC.h>
#include <CommonCrypto/CommonKeyDerivation.h>
#include <CommonCrypto/CommonSymmetricKeywrap.h>
#include <stdlib.h>
#include <string.h>
#else
#error "ErhaiWpa2 requires XNU or the explicit macOS host-test adapter"
#endif

namespace sm8750wifi {
namespace wpa2detail {

inline void wipe(void *p, uint32_t n)
{
#if defined(KERNEL)
  cc_clear(n, p);
#else
  netdetail::wipe(static_cast<volatile uint8_t *>(p), n);
#endif
}

inline bool same(const uint8_t *a, const uint8_t *b, uint32_t n)
{
#if defined(KERNEL)
  return cc_cmp_safe(n, a, b) == 0;
#else
  return timingsafe_bcmp(a, b, n) == 0;
#endif
}

inline void hmac(const uint8_t *key, uint32_t bytes, const uint8_t *msg, uint32_t n, uint8_t out[20])
{
#if defined(KERNEL)
  cc14_cchmac(ccsha1_di(), bytes, key, n, msg, out);
#else
  CCHmac(kCCHmacAlgSHA1, key, bytes, msg, n, out);
#endif
}

inline bool pbkdf(const uint8_t *ssid, uint32_t sn, const uint8_t *pw, uint32_t pn, uint8_t *out)
{
#if defined(KERNEL)
  return ccpbkdf2_hmac(ccsha1_di(), pn, pw, sn, ssid, 4096, 32, out) == 0;
#else
  return CCKeyDerivationPBKDF(kCCPBKDF2, reinterpret_cast<const char *>(pw), pn, ssid, sn,
                             kCCPRFHmacAlgSHA1, 4096, out, 32) == kCCSuccess;
#endif
}

inline void randomNonce(uint8_t out[32])
{
#if defined(KERNEL)
  read_random(out, 32);
#else
  arc4random_buf(out, 32);
#endif
}

// The library authenticates the RFC 3394 integrity value before use. Never
// return partial plaintext and keep the context bounded even if the ABI changes.
inline bool unwrap(const uint8_t kek[16], const uint8_t *in, uint32_t n, uint8_t *out, uint32_t capacity)
{
  if (!kek || !in || !out || n < 24 || (n & 7) || n - 8 > capacity) return false;
  size_t got = n - 8;
#if defined(KERNEL)
  const ccmode_ecb *mode = ccaes_ecb_decrypt_mode();
  ccecb_ctx ctx[512 / sizeof(ccecb_ctx)];
  const bool ok = mode && ccecb_block_size(mode) == 16 && ccecb_context_size(mode) != 0 &&
                  ccecb_context_size(mode) <= sizeof ctx && ccecb_init(mode, ctx, 16, kek) == 0 &&
                  ccwrap_auth_decrypt(mode, ctx, n, in, &got, out) == 0;
  wipe(ctx, sizeof ctx);
#else
  const bool ok = CCSymmetricKeyUnwrap(kCCWRAPAES, CCrfc3394_iv, CCrfc3394_ivLen,
                                       kek, 16, in, n, out, &got) == kCCSuccess;
#endif
  if (ok && got == n - 8) return true;
  wipe(out, n - 8);
  return false;
}

inline uint16_t be16(const uint8_t *p) { return uint16_t((p[0] << 8) | p[1]); }
inline void put16(uint8_t *p, uint32_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
inline bool zero(const uint8_t *p, uint32_t n)
{
  uint8_t bits = 0;
  for (uint32_t i = 0; i < n; ++i) bits |= p[i];
  return bits == 0;
}

// IEEE 802.11 PRF-384 for the negotiated CCMP-128 PTK (KCK, KEK, TK).
inline void derivePtk(const uint8_t pmk[32], const uint8_t aa[6], const uint8_t spa[6],
                      const uint8_t anonce[32], const uint8_t snonce[32], uint8_t out[48])
{
  constexpr uint8_t label[] = "Pairwise key expansion";
  uint8_t msg[sizeof label + 76 + 1], digest[20];
  netdetail::copy(msg, label, sizeof label);  // includes the zero separator
  auto pair = [&](uint32_t off, const uint8_t *a, const uint8_t *b, unsigned n) {
    unsigned i = 0;
    while (i < n && a[i] == b[i]) ++i;
    const bool first = i == n || a[i] < b[i];
    netdetail::copy(msg + sizeof label + off, first ? a : b, n);
    netdetail::copy(msg + sizeof label + off + n, first ? b : a, n);
  };
  pair(0, aa, spa, 6);
  pair(12, anonce, snonce, 32);
  for (unsigned i = 0; i < 3; ++i) {
    msg[sizeof msg - 1] = uint8_t(i);
    hmac(pmk, 32, msg, sizeof msg, digest);
    netdetail::copy(out + i * 20, digest, i == 2 ? 8 : 20);
  }
  wipe(digest, sizeof digest);
  wipe(msg, sizeof msg);
}

inline bool suite(const uint8_t *p, uint8_t id)
{
  return p[0] == 0 && p[1] == 0x0f && p[2] == 0xac && p[3] == id;
}

// Require explicit suites in the AP's complete scan element. A transition
// network may advertise other suites alongside the one we negotiated.
inline bool apRsn(const uint8_t *p, uint32_t n, uint8_t groupCipher = kRsnCipherCcmp)
{
  if ((groupCipher != kRsnCipherCcmp && groupCipher != kRsnCipherTkip) ||
      n < 20 || n > 64 || p[0] != kDot11ElementRsn || p[1] + 2u != n ||
      netdetail::get16(p + 2) != 1 || !suite(p + 4, groupCipher)) return false;
  uint32_t i = 8;
  for (unsigned list = 0; list < 2; ++list) {
    if (n - i < 2) return false;
    const uint32_t count = netdetail::get16(p + i);
    i += 2;
    if (!count || count > (n - i) / 4) return false;
    bool found = false;
    for (unsigned j = 0; j < count; ++j, i += 4)
      found |= suite(p + i, list ? kRsnAkmPsk : kRsnCipherCcmp);
    if (!found) return false;
  }
  if (i == n) return true;
  if (n - i < 2 || (netdetail::get16(p + i) & kRsnCapMfpRequired)) return false;
  i += 2;
  if (i == n) return true;
  if (n - i < 2) return false;
  const uint32_t pmkids = netdetail::get16(p + i);
  i += 2;
  if (pmkids > (n - i) / 16) return false;
  i += pmkids * 16;
  return i == n || n - i == 4;
}

}  // namespace wpa2detail

struct ErhaiWpa2 {
  uint8_t tx[kEapolKeyFixedBytes + 64] = {};
  uint32_t txLen = 0;

  // Text only, as in WifiProfile.h. A raw binary PMK goes directly to begin().
  static bool derivePmk(const uint8_t *ssid, uint32_t ssidLen, const uint8_t *psk, uint32_t pskLen, uint8_t pmk[32])
  {
    if (!pmk) return false;
    bool ok = ssid && ssidLen && ssidLen <= 32 && psk && pskLen >= 8 && pskLen <= 64;
    uint8_t key[32] = {};
    if (ok && pskLen == 64) {
      for (unsigned i = 0; i < 64; ++i) {
        const uint8_t c = psk[i], lower = uint8_t(c | 0x20);
        unsigned v = 0;
        if (c >= '0' && c <= '9') v = c - '0';
        else if (lower >= 'a' && lower <= 'f') v = lower - 'a' + 10;
        else ok = false;
        key[i / 2] = uint8_t((unsigned(key[i / 2]) << 4) | v);
      }
    } else if (ok) {
      for (uint32_t i = 0; i < pskLen; ++i) ok &= psk[i] >= 0x20 && psk[i] <= 0x7e;
      if (ok) ok = wpa2detail::pbkdf(ssid, ssidLen, psk, pskLen, key);
    }
    if (ok) netdetail::copy(pmk, key, 32);
    else wpa2detail::wipe(pmk, 32);
    wpa2detail::wipe(key, sizeof key);
    return ok;
  }

  void reset() { wpa2detail::wipe(this, sizeof *this); }

  bool begin(const sm8750_wifi_8021x_link &link, const uint8_t pmk[32])
  {
    using namespace wpa2detail;
    reset();
    const bool groupOk = link.group == kRsnCipherCcmp || link.group == kRsnCipherTkip;
    uint8_t own[22];
    const uint32_t n = groupOk ? netRsnElement(own, sizeof own, link.group, kRsnCipherCcmp, kRsnAkmPsk) : 0;
    if (!pmk || !groupOk || link.version != SM8750_WIFI_8021X_VERSION ||
        link.state != SM8750_WIFI_8021X_STATE_ASSOCIATED || !link.generation ||
        link.security != Sm8750WifiSecWpa2Psk || link.akm != kRsnAkmPsk ||
        link.pairwise != kRsnCipherCcmp ||
        (link.own[0] & 1) || (link.bssid[0] & 1) || zero(link.own, 6) || zero(link.bssid, 6) ||
        same(link.own, link.bssid, 6) || !apRsn(link.ap_rsn, link.ap_rsn_len, link.group) ||
        n != sizeof own || link.own_rsn_len != n || !same(link.own_rsn, own, n)) return false;
    association = link;
    netdetail::copy(master, pmk, 32);
    return true;
  }

  // -1 requires teardown, 0 means ignored, 1 provides a PDU in tx. The owner
  // retains the same PDU under TX backpressure and enforces a finite deadline.
  int rx(uint32_t generation, const uint8_t peer[6], const uint8_t *pdu, uint32_t len)
  {
    using namespace wpa2detail;
    if (!generation || generation != association.generation || !peer || !same(peer, association.bssid, 6) ||
        txLen || !pdu || len < kEapolKeyFixedBytes || len > sizeof scratch ||
        pdu[0] < 1 || pdu[0] > 3 || pdu[1] != kEapolTypeKey || be16(pdu + 2) + 4u != len ||
        pdu[4] != 2 || be16(pdu + 97) + kEapolKeyFixedBytes != len) return 0;
    uint64_t counter = 0;
    for (unsigned i = 9; i < 17; ++i) counter = (counter << 8) | pdu[i];
    if (active && counter <= verified) return 0;
    const uint16_t info = be16(pdu + 5), keyLen = be16(pdu + 7);
    if (info == m1 || (active && info == (m1 | kEapolKeyInfoSecure))) {
      if (keyLen != 16 || zero(pdu + 17, 32) || (active && same(pdu + 17, liveNonce, 32))) return 0;
      const bool retry = candidate && same(pdu + 17, anonce, 32);
      if (candidate && (counter < challenge || (counter == challenge && !retry))) return 0;
      if (!retry) {
        netdetail::copy(anonce, pdu + 17, 32);
        randomNonce(snonce);
        if (zero(snonce, 32) || same(snonce, anonce, 32)) return fail();
        derivePtk(master, association.bssid, association.own, anonce, snonce, pendingPtk);
        candidate = true;
      }
      // An unverified M1 is never allowed to change the authenticated replay floor.
      challenge = counter;
      return reply(pdu, uint16_t(m2 | (info & kEapolKeyInfoSecure)), pendingPtk, true);
    }
    const bool pairwise = info == m3;
    const uint16_t gtkBytes = association.group == kRsnCipherTkip ? 32u : 16u;
    const bool keyLenOk = pairwise ? (keyLen == 16) : (keyLen == 0 || keyLen == 16 || keyLen == gtkBytes);
    if ((!pairwise && info != group1) || !keyLenOk) return 0;
    const bool newPtk = pairwise && candidate && same(pdu + 17, anonce, 32);
    if (newPtk && counter <= challenge) return 0;
    if (!newPtk && (!active || (pairwise && !same(pdu + 17, liveNonce, 32)))) return 0;
    const uint8_t *ptk = newPtk ? pendingPtk : live;
    if (!verifyMic(ptk, pdu, len)) return 0;
    const uint32_t wrapped = len - kEapolKeyFixedBytes;
    if (!zero(pdu + 71, 2) || !unwrap(ptk + 16, pdu + kEapolKeyFixedBytes, wrapped, scratch, sizeof scratch))
      return fail();
    const bool parsed = parseData(wrapped - 8, pairwise);
    wipe(scratch, wrapped - 8);
    if (!parsed) return fail();
    for (unsigned i = 0; i < 6; ++i) groupKey.rsc |= uint64_t(pdu[65 + i]) << (i * 8);

    // A retransmission can have a newer authenticated replay counter. Acknowledge
    // it without ever resubmitting installed key material or resetting its RSC.
    hmac(master, 32, groupKey.key, groupKey.key_len, pendingTag);
    offerGroup = true;
    for (unsigned i = 1; i <= 3; ++i) {
      if ((seen & (1u << i)) && same(pendingTag, groupTag[i], 20)) {
        if (i != currentGroup || i != groupKey.index) return fail();
        offerGroup = false;
      }
    }
    if (pairwise && !newPtk && offerGroup) return fail();
    offerPair = newPtk;
    verified = counter;
    return reply(pdu, pairwise ? m4 : group2, ptk, false);
  }

  // Called once after the data path accepts tx. Only NetKeys owns unsent TK/GTK
  // afterward. The owner authorizes only after netKeysReady(keys, false).
  bool sent(NetKeys &keys)
  {
    using namespace wpa2detail;
    // A fresh association must not inherit a previous generation's readiness
    // or outstanding commands. An active rekey waits for a fully installed set.
    const bool stale = !active && (keys.inFlight || keys.pairwiseWaiting || keys.groupWaiting ||
                                   keys.igtkWaiting || keys.pairwiseDone || keys.groupDone || keys.igtkDone);
    if (!txLen || txLen > sizeof tx || stale || keys.completionUncertain || keys.keyFailed ||
        (active && (offerPair || offerGroup) && !netKeysReady(keys, false))) {
      reset();
      return false;
    }
    if (offerPair) {
      sm8750_wifi_8021x_key tk = {};
      tk.generation = association.generation;
      tk.cipher = kRsnCipherCcmp;
      tk.key_len = 16;
      netdetail::copy(tk.key, pendingPtk + 32, 16);
      const bool ok = netKeysOffer(keys, tk, ++seq);
      wipe(&tk, sizeof tk);
      if (!ok) { reset(); return false; }
      netdetail::copy(live, pendingPtk, sizeof live);
      netdetail::copy(liveNonce, anonce, 32);
      wipe(pendingPtk, sizeof pendingPtk);
      wipe(snonce, sizeof snonce);
      wipe(anonce, sizeof anonce);
      active = true;
      candidate = false;
    }
    if (offerGroup) {
      if (!netKeysOffer(keys, groupKey, ++seq)) {
        netKeysReset(keys);
        reset();
        return false;
      }
      currentGroup = groupKey.index;
      seen |= uint8_t(1u << currentGroup);
      netdetail::copy(groupTag[currentGroup], pendingTag, 20);
    }
    wipe(&groupKey, sizeof groupKey);
    wipe(pendingTag, sizeof pendingTag);
    wipe(tx, txLen);
    txLen = 0;
    offerPair = offerGroup = false;
    return true;
  }

private:
  // RSN descriptor version 2 only. Exact flag sets rule out request/error,
  // plaintext key data, disabled MIC, and non-CCMP variants.
  static constexpr uint16_t m1 = 0x008a, m2 = 0x010a, m3 = 0x13ca, m4 = 0x030a;
  static constexpr uint16_t group1 = 0x1382, group2 = 0x0302;
  sm8750_wifi_8021x_link association = {};
  uint8_t master[32] = {}, live[32] = {}, liveNonce[32] = {};
  uint8_t pendingPtk[48] = {}, anonce[32] = {}, snonce[32] = {};
  uint64_t challenge = 0, verified = 0;
  bool active = false, candidate = false, offerPair = false, offerGroup = false;
  sm8750_wifi_8021x_key groupKey = {};
  uint8_t groupTag[4][20] = {}, pendingTag[20] = {}, seen = 0, currentGroup = 0;
  uint32_t seq = 0;
  uint8_t scratch[SM8750_WIFI_8021X_EAPOL_MAX] = {};

  int fail() { reset(); return -1; }

  int reply(const uint8_t *pdu, uint16_t info, const uint8_t *kck, bool second)
  {
    using namespace wpa2detail;
    const uint32_t data = second ? association.own_rsn_len : 0;
    txLen = kEapolKeyFixedBytes + data;
    wipe(tx, txLen);
    tx[0] = pdu[0];
    tx[1] = kEapolTypeKey;
    put16(tx + 2, txLen - 4);
    tx[4] = 2;
    put16(tx + 5, info);
    netdetail::copy(tx + 9, pdu + 9, 8);
    if (second) {
      netdetail::copy(tx + 17, snonce, 32);
      put16(tx + 97, data);
      netdetail::copy(tx + kEapolKeyFixedBytes, association.own_rsn, data);
    }
    uint8_t digest[20];
    hmac(kck, 16, tx, txLen, digest);
    netdetail::copy(tx + 81, digest, 16);
    wipe(digest, sizeof digest);
    return 1;
  }

  bool verifyMic(const uint8_t *kck, const uint8_t *pdu, uint32_t n)
  {
    using namespace wpa2detail;
    netdetail::copy(scratch, pdu, n);
    wipe(scratch + 81, 16);
    uint8_t digest[20];
    hmac(kck, 16, scratch, n, digest);
    const bool ok = same(pdu + 81, digest, 16);
    wipe(scratch, n);
    wipe(digest, sizeof digest);
    return ok;
  }

  bool parseData(uint32_t n, bool needRsn)
  {
    using namespace wpa2detail;
    const uint32_t gtkBytes = association.group == kRsnCipherTkip ? 32u : 16u;
    bool haveRsn = false, haveGtk = false;
    for (uint32_t i = 0; i < n;) {
      const uint8_t *p = scratch + i;
      const uint32_t left = n - i;
      if (p[0] == 0xdd && (left == 1 || p[1] == 0)) {
        if (!zero(p + 1, left - 1)) return false;
        break;
      }
      if (left < 2 || p[1] + 2u > left) return false;
      const uint32_t bytes = p[1] + 2u;
      if (p[0] == kDot11ElementRsn) {
        if (haveRsn || bytes != association.ap_rsn_len || !same(p, association.ap_rsn, bytes)) return false;
        haveRsn = true;
      } else if (p[0] == 0xdd && bytes >= 6 && suite(p + 2, 1)) {
        if (haveGtk || bytes != 8u + gtkBytes || !(p[6] & 3) || (p[6] & 0xf8) || p[7] ||
            zero(p + 8, gtkBytes)) return false;
        groupKey.generation = association.generation;
        groupKey.group = 1;
        groupKey.index = p[6] & 3;
        groupKey.cipher = association.group;
        groupKey.key_len = uint8_t(gtkBytes);
        netdetail::copy(groupKey.key, p + 8, gtkBytes);
        haveGtk = true;
      }
      i += bytes;
    }
    return haveGtk && (!needRsn || haveRsn);
  }
};
}  // namespace sm8750wifi
