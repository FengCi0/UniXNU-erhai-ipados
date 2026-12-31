// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS only. Generate ErhaiWifiBoard.h with wifi/board-header.py, then build
// with clang++ -std=c++20 -I.. -I<generated> -fsanitize=address,undefined.
// Add -DERHAI_IPADOS27=1 to include the real station port and WMI wire format.
// Public known answers and a synthetic AP only. No captured frames or secrets.
#define ERHAI_WPA2_HOST_TEST 1
#include "ErhaiWpa2.h"
#include "WifiAssoc.h"
#ifdef ERHAI_IPADOS27
#include "ErhaiStation.h"
#endif
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace sm8750wifi;
using Bytes = std::vector<uint8_t>;
using Ptk = std::array<uint8_t, 48>;
static unsigned checks;
#define CHECK(c) do { ++checks; if (!(c)) { std::fprintf(stderr, "check failed at line %d\n", __LINE__); std::abort(); } } while (0)

static bool zeroed(const void *p, size_t n)
{
  const auto *v = static_cast<const uint8_t *>(p);
  return std::all_of(v, v + n, [](uint8_t b) { return b == 0; });
}

static Bytes hex(const char *s)
{
  Bytes out;
  auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
  for (; *s; s += 2) out.push_back(uint8_t(16 * digit(s[0]) + digit(s[1])));
  return out;
}

static const Bytes pmk = hex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
static const Bytes aa = hex("020000000022"), spa = hex("020000000011");
static const Bytes nonce = hex("202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f");
static const Bytes gtk = hex("00112233445566778899aabbccddeeff");
static const Bytes ownRsn = hex("30140100000fac040100000fac040100000fac020000");
static const Bytes apRsn = hex("30180100000fac040100000fac040200000fac02000fac088000");

static void knownAnswers()
{
  const uint8_t ssid[] = "salt", password[] = "password";
  uint8_t key[32] = {};
  CHECK(ErhaiWpa2::derivePmk(ssid, 4, password, 8, key));
  // RFC 6070, section 2, c=4096, dkLen=20 (first 20 bytes).
  CHECK(!std::memcmp(key, hex("4b007901b765489abead49d926f721d065a429c1").data(), 20));
  CHECK(ErhaiWpa2::derivePmk(ssid, 4, Bytes(32, 'x').data(), 32, key));
  CHECK(!std::memcmp(key, hex("fa21f4c9c64881412d43e22e508c0e66deee16f4e212c486d4a98cdd846e1283").data(), 32));
  const uint8_t keyText[] = "000102030405060708090a0b0c0d0e0f101112131415161718191A1B1C1D1E1F";
  CHECK(ErhaiWpa2::derivePmk(ssid, 4, keyText, 64, key) && !std::memcmp(key, pmk.data(), 32));
  CHECK(!ErhaiWpa2::derivePmk(ssid, 4, pmk.data(), 32, key) && zeroed(key, 32));
  CHECK(!ErhaiWpa2::derivePmk(ssid, 4, password, 7, key) && zeroed(key, 32));
  CHECK(!ErhaiWpa2::derivePmk(ssid, 4, Bytes(64, 'g').data(), 64, key) && zeroed(key, 32));
  CHECK(!ErhaiWpa2::derivePmk(ssid, 4, keyText, 65, key));
  CHECK(!ErhaiWpa2::derivePmk(ssid, 0, password, 8, key));
  CHECK(!ErhaiWpa2::derivePmk(ssid, 33, password, 8, key));
  CHECK(!ErhaiWpa2::derivePmk(nullptr, 4, password, 8, key));
  CHECK(!ErhaiWpa2::derivePmk(ssid, 4, nullptr, 8, key));
  CHECK(!ErhaiWpa2::derivePmk(ssid, 4, password, 8, nullptr));
  CHECK(ErhaiWpa2::derivePmk(Bytes(32, 0).data(), 32, Bytes(63, '~').data(), 63, key));

  // RFC 3394, section 4.1.
  Bytes wrapped = hex("1fa68b0a8112b447aef34bd8fb5a7b829d3e862371d2cfe5");
  CHECK(wpa2detail::unwrap(pmk.data(), wrapped.data(), 24, key, 16));
  CHECK(!std::memcmp(key, gtk.data(), 16));
  wrapped[0] ^= 1;
  CHECK(!wpa2detail::unwrap(pmk.data(), wrapped.data(), 24, key, 16) && zeroed(key, 16));
  CHECK(!wpa2detail::unwrap(pmk.data(), wrapped.data(), 24, key, 15));
  CHECK(!wpa2detail::unwrap(pmk.data(), wrapped.data(), 23, key, 16));

  // Fixed synthetic PRF-384 answer, independently calculated with Python hmac.
  Ptk ptk = {};
  const Bytes expected = hex("ed480ac87c18f74394e6b757dd88dff696e94420e2ee2e1c79c371dfd2ebf07d"
                             "f808fee38ea7d95cb33c470ceed70061");
  wpa2detail::derivePtk(pmk.data(), aa.data(), spa.data(), nonce.data(), pmk.data(), ptk.data());
  CHECK(!std::memcmp(ptk.data(), expected.data(), 48));
  wpa2detail::derivePtk(pmk.data(), spa.data(), aa.data(), pmk.data(), nonce.data(), ptk.data());
  CHECK(!std::memcmp(ptk.data(), expected.data(), 48));
}

static sm8750_wifi_8021x_link linkInfo()
{
  sm8750_wifi_8021x_link link = {};
  link.version = SM8750_WIFI_8021X_VERSION;
  link.state = SM8750_WIFI_8021X_STATE_ASSOCIATED;
  link.generation = 7;
  link.security = Sm8750WifiSecWpa2Psk;
  link.pairwise = link.group = 4;
  link.akm = 2;
  std::copy(aa.begin(), aa.end(), link.bssid);
  std::copy(spa.begin(), spa.end(), link.own);
  std::copy(ownRsn.begin(), ownRsn.end(), link.own_rsn);
  std::copy(apRsn.begin(), apRsn.end(), link.ap_rsn);
  link.ap_rsn_len = uint8_t(apRsn.size());
  link.own_rsn_len = uint8_t(ownRsn.size());
  return link;
}

static void boundary()
{
  ErhaiWpa2 w;
  auto link = linkInfo();
  auto reject = [&](const sm8750_wifi_8021x_link &l) {
    CHECK(!w.begin(l, pmk.data()) && zeroed(&w, sizeof w));
  };
  CHECK(w.begin(link, pmk.data()));
  CHECK(!w.begin(link, nullptr) && zeroed(&w, sizeof w));
  link.version = 0; reject(link);
  link = linkInfo(); link.generation = 0; reject(link);
  link = linkInfo(); link.state = SM8750_WIFI_8021X_STATE_AUTHORIZED; reject(link);
  link = linkInfo(); link.security = Sm8750WifiSecSae; reject(link);
  link = linkInfo(); link.group = 1; reject(link);
  link = linkInfo(); link.pairwise = 2; reject(link);
  link = linkInfo(); link.akm = 6; reject(link);
  link = linkInfo(); link.own[0] |= 1; reject(link);
  link = linkInfo(); std::memset(link.bssid, 0, 6); reject(link);
  link = linkInfo(); std::memcpy(link.bssid, link.own, 6); reject(link);
  link = linkInfo(); link.own_rsn[19] = 6; reject(link);
  link = linkInfo(); link.ap_rsn[24] |= 0x40; reject(link);
  link = linkInfo(); link.ap_rsn[7] = 2; reject(link);
  link = linkInfo(); link.ap_rsn[13] = 2; reject(link);
  link = linkInfo(); link.ap_rsn[19] = 6; reject(link);
  link = linkInfo(); link.ap_rsn[8] = 255; reject(link);
  link = linkInfo(); link.ap_rsn[15] = 255; reject(link);
  link = linkInfo(); link.ap_rsn_len = 65; reject(link);
  link = linkInfo(); link.own_rsn_len = 65; reject(link);
  for (uint32_t i = 0; i < apRsn.size(); ++i) {
    link = linkInfo(); link.ap_rsn_len = uint8_t(i); reject(link);
  }
}

static void be(Bytes &b, size_t i, size_t n)
{
  b.at(i) = uint8_t(n >> 8);
  b.at(i + 1) = uint8_t(n);
}

static void append(Bytes &out, const Bytes &b) { out.insert(out.end(), b.begin(), b.end()); }

// Synthetic AP, independent framing and key derivation.
static Ptk apPtk(const Bytes &challenge, const Bytes &m2)
{
  const Bytes stationNonce(m2.begin() + 17, m2.begin() + 49);
  const char text[] = "Pairwise key expansion";
  Bytes seed(text, text + sizeof text);
  append(seed, std::min(aa, spa));
  append(seed, std::max(aa, spa));
  append(seed, std::min(challenge, stationNonce));
  append(seed, std::max(challenge, stationNonce));
  seed.push_back(0);
  std::array<uint8_t, 60> blocks;
  for (uint8_t i = 0; i < 3; ++i) {
    seed.back() = i;
    CCHmac(kCCHmacAlgSHA1, pmk.data(), pmk.size(), seed.data(), seed.size(), blocks.data() + 20 * i);
  }
  Ptk ptk;
  std::copy_n(blocks.begin(), ptk.size(), ptk.begin());
  return ptk;
}

static void sign(Bytes &f, const Ptk &ptk)
{
  std::fill(f.begin() + 81, f.begin() + 97, 0);
  uint8_t digest[20];
  CCHmac(kCCHmacAlgSHA1, ptk.data(), 16, f.data(), f.size(), digest);
  std::copy_n(digest, 16, f.begin() + 81);
}

static Bytes keyData(uint8_t index, const Bytes &key)
{
  Bytes out = {221, uint8_t(6 + key.size()), 0, 15, 172, 1, index, 0};
  append(out, key);
  return out;
}

static Bytes message(uint16_t info, uint64_t replay, const Bytes &challenge = nonce,
                     const Ptk *ptk = nullptr, Bytes plain = {}, uint64_t rsc = 0)
{
  Bytes f(99, 0);
  f[0] = 2; f[1] = 3; f[4] = 2;
  be(f, 5, info);
  be(f, 7, 16);
  for (unsigned i = 0; i < 8; ++i) {
    f[16 - i] = uint8_t(replay >> (8 * i));
    f[65 + i] = uint8_t(rsc >> (8 * i));
  }
  std::copy(challenge.begin(), challenge.end(), f.begin() + 17);
  if (!plain.empty()) {
    if (plain.size() % 8) plain.push_back(221);
    while (plain.size() % 8) plain.push_back(0);
    size_t n = plain.size() + 8;
    f.resize(99 + n);
    CHECK(CCSymmetricKeyWrap(kCCWRAPAES, CCrfc3394_iv, CCrfc3394_ivLen, ptk->data() + 16, 16,
                             plain.data(), plain.size(), f.data() + 99, &n) == kCCSuccess);
    be(f, 97, n);
  }
  be(f, 2, f.size() - 4);
  if (ptk) sign(f, *ptk);
  return f;
}

static Bytes fullData()
{
  Bytes data = apRsn;
  append(data, keyData(1, gtk));
  return data;
}

struct Station {
  ErhaiWpa2 w;
  NetKeys keys;
  Station() { CHECK(w.begin(linkInfo(), pmk.data())); }
  int rx(const Bytes &pdu) { return w.rx(7, aa.data(), pdu.data(), uint32_t(pdu.size())); }
  Bytes tx() const { return Bytes(w.tx, w.tx + w.txLen); }

  void reply(const Bytes &input, const Ptk &ptk, uint16_t flags)
  {
    Bytes f = tx(), expected = f;
    CHECK(f.size() == (flags == 0x010a ? 99 + ownRsn.size() : 99));
    CHECK(f[0] == input[0] && f[1] == 3 && f[4] == 2 && f[5] == flags / 256 && f[6] == uint8_t(flags));
    CHECK(f[2] == 0 && f[3] + 4u == f.size() && f[97] == 0 && f[98] + 99u == f.size());
    CHECK(!std::memcmp(f.data() + 9, input.data() + 9, 8));
    CHECK(zeroed(f.data() + 7, 2) && zeroed(f.data() + 49, 32));
    if (flags == 0x010a) {
      CHECK(!zeroed(f.data() + 17, 32));
      CHECK(!std::memcmp(f.data() + 99, ownRsn.data(), ownRsn.size()));
    } else CHECK(zeroed(f.data() + 17, 32));
    sign(expected, ptk);
    CHECK(expected == f);
    CHECK(w.sent(keys) && !w.txLen && zeroed(w.tx, sizeof w.tx));
  }

  Ptk start(uint64_t replay = 1, const Bytes &challenge = nonce)
  {
    const Bytes m1 = message(0x008a, replay, challenge);
    CHECK(rx(m1) == 1);
    const Bytes m2 = tx();
    CHECK(rx(m1) == 0 && tx() == m2);
    const Ptk ptk = apPtk(challenge, m2);
    reply(m1, ptk, 0x010a);
    CHECK(rx(m1) == 1 && tx() == m2);
    reply(m1, ptk, 0x010a);
    CHECK(!keys.inFlight && !keys.pairwiseWaiting && !keys.groupWaiting);
    return ptk;
  }

  void install(const uint8_t *key, uint8_t index, uint64_t rsc = 0)
  {
    uint32_t seq = 0;
    const auto *k = netKeysNext(keys, &seq);
    CHECK(k && seq && k->generation == 7 && k->cipher == 4 && k->key_len == 16);
    CHECK(k->index == index && k->group == !!index && k->rsc == rsc);
    CHECK(!std::memcmp(k->key, key, 16) && zeroed(k->key + 16, 16));
    KeyInstall install;
    install.vdevId = 3;
    install.index = index; install.group = k->group != 0; install.rsc = k->rsc;
    std::copy(aa.begin(), aa.end(), install.peer);
    install.keyBytes = k->key_len; install.key = k->key;
    WmiWriter writer;
    uint8_t cmd[256];
    const uint32_t n = assocBuildInstallKey(writer, cmd, sizeof cmd, install);
    CHECK(n && !std::memcmp(cmd + n - 16, key, 16));
    netKeysSent(keys, index != 0, 10, 3, aa.data());
    CHECK(zeroed(k, sizeof *k) && !netKeysNext(keys, nullptr) && !netKeysReady(keys, false));
    const uint32_t flags = index ? kWmiKeyGroup : kWmiKeyPairwise;
    CHECK(!netKeysMatches(keys, 2, index, flags, aa.data(), true));
    CHECK(!netKeysMatches(keys, 3, index, flags, spa.data(), true));
    CHECK(!netKeysMatches(keys, 3, index, flags, aa.data(), false));
    CHECK(netKeysMatches(keys, 3, index, flags, aa.data(), true));
    CHECK(netKeysDone(keys, true) == seq);
    CHECK(!netKeysMatches(keys, 3, index, flags, aa.data(), true));
  }
};

static void exchange()
{
  Station s;
  const Ptk ptk = s.start();
  constexpr uint64_t rsc = 0xaabbccddeeffull;
  const Bytes m3 = message(0x13ca, 2, nonce, &ptk, fullData(), rsc);
  Bytes bad = m3;
  bad[81] ^= 1;
  CHECK(s.rx(bad) == 0 && s.w.txLen == 0);
  CHECK(s.rx(message(0x13ca, 1, nonce, &ptk, fullData())) == 0);
  CHECK(s.rx(message(0x13ca, 3, Bytes(32, 0x73), &ptk, fullData())) == 0);
  CHECK(s.rx(message(0x038a, 5, nonce, &ptk)) == 0);
  CHECK(s.rx(message(0x03ca, 6, nonce, &ptk, fullData())) == 0);
  CHECK(s.rx(message(0x13c9, 7, nonce, &ptk, fullData())) == 0);
  CHECK(s.rx(m3) == 1 && !s.keys.pairwiseWaiting && !s.keys.groupWaiting);
  s.reply(m3, ptk, 0x030a);
  CHECK(!netKeysReady(s.keys, false) && s.keys.pairwiseWaiting && s.keys.groupWaiting);
  s.install(ptk.data() + 32, 0);
  CHECK(!netKeysReady(s.keys, false));
  s.install(gtk.data(), 1, rsc);
  CHECK(netKeysReady(s.keys, false) && s.keys.installed == 2);
  CHECK(s.rx(m3) == 0 && s.rx(message(0x008a, 1)) == 0);
  const Bytes repeated = message(0x13ca, 3, nonce, &ptk, fullData(), rsc);
  CHECK(s.rx(repeated) == 1);
  s.reply(repeated, ptk, 0x030a);
  CHECK(s.keys.installed == 2 && netKeysReady(s.keys, false) && !netKeysNext(s.keys, nullptr));
  const Bytes gtk2(16, 0x65);
  const Bytes rekey = message(0x1382, 4, {}, &ptk, keyData(2, gtk2), 15);
  CHECK(s.rx(rekey) == 1);
  s.reply(rekey, ptk, 0x0302);
  CHECK(!s.keys.pairwiseWaiting && s.keys.groupWaiting);
  s.install(gtk2.data(), 2, 15);
  CHECK(s.rx(rekey) == 0);
  const Bytes duplicate = message(0x1382, 5, {}, &ptk, keyData(2, gtk2));
  CHECK(s.rx(duplicate) == 1);
  s.reply(duplicate, ptk, 0x0302);
  CHECK(s.keys.installed == 3 && netKeysReady(s.keys, false));
  const Bytes fresh(32, 0x74);
  const Ptk rotated = s.start(6, fresh);
  // The existing KCK/KEK remain in effect for group traffic until a fresh M3
  // verifies. A group exchange must not discard or reuse the pending PTK.
  const Bytes gtk3(16, 0x96);
  const Bytes interim = message(0x1382, 7, {}, &ptk, keyData(3, gtk3));
  CHECK(s.rx(interim) == 1);
  s.reply(interim, ptk, 0x0302);
  s.install(gtk3.data(), 3);
  Bytes data = apRsn;
  append(data, keyData(3, gtk3));
  const Bytes freshM3 = message(0x13ca, 8, fresh, &rotated, data);
  CHECK(s.rx(freshM3) == 1);
  s.reply(freshM3, rotated, 0x030a);
  CHECK(s.keys.pairwiseWaiting && !s.keys.groupWaiting);
  s.install(rotated.data() + 32, 0);
  CHECK(netKeysReady(s.keys, false) && s.keys.installed == 5);
  CHECK(s.rx(message(0x1382, 9, {}, &ptk, keyData(3, gtk))) == 0);
  CHECK(s.rx(message(0x1382, 9, {}, &rotated, keyData(1, gtk))) < 0);
  CHECK(zeroed(&s.w, sizeof s.w));
  netKeysReset(s.keys);
  CHECK(!netKeysReady(s.keys, false));
}

static void invalidInputs()
{
  Station s;
  const Bytes m1 = message(0x008a, 5);
  CHECK(s.w.rx(6, aa.data(), m1.data(), uint32_t(m1.size())) == 0);
  CHECK(s.w.rx(7, spa.data(), m1.data(), uint32_t(m1.size())) == 0);
  CHECK(s.w.rx(7, nullptr, m1.data(), uint32_t(m1.size())) == 0);
  CHECK(s.w.rx(7, aa.data(), nullptr, uint32_t(m1.size())) == 0);
  CHECK(s.rx(Bytes(1501, 0)) == 0);
  for (unsigned i = 0; i < m1.size(); ++i) CHECK(s.w.rx(7, aa.data(), m1.data(), i) == 0);
  for (unsigned i : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 97u, 98u}) {
    Bytes bad = m1;
    bad[i] ^= 0x40;
    CHECK(s.rx(bad) == 0);
  }
  CHECK(s.rx(message(0x008a, 8, Bytes(32, 0))) == 0);
  CHECK(s.rx(message(0x13ca, 9)) == 0);
  const Ptk ptk = s.start(5);
  CHECK(s.rx(message(0x008a, 4)) == 0);
  CHECK(s.rx(message(0x008a, 4, Bytes(32, 0x72))) == 0);
  CHECK(s.rx(message(0x008a, 5, Bytes(32, 0x72))) == 0);
  const Bytes m3 = message(0x13ca, 6, nonce, &ptk, fullData());
  for (uint32_t n = 0; n < m3.size(); ++n) CHECK(s.w.rx(7, aa.data(), m3.data(), n) == 0);
  for (unsigned i = 81; i < 97; ++i) {
    Bytes bad = m3;
    bad[i] ^= 0x80;
    CHECK(s.rx(bad) == 0);
  }
  CHECK(!s.keys.pairwiseWaiting && !s.keys.groupWaiting);
  CHECK(s.rx(m3) == 1);
  s.w.reset();
  CHECK(zeroed(&s.w, sizeof s.w) && !s.w.sent(s.keys));
  CHECK(!netKeysReady(s.keys, false));

  for (int i = 0; i < 12; ++i) {
    Station t;
    const Ptk tk = t.start();
    Bytes d = fullData();
    switch (i) {
    case 0: d[24] ^= 0x80; break;    // AP element differs
    case 1: d = keyData(1, gtk); break;
    case 2: d = apRsn; break;
    case 3: d[apRsn.size() + 6] = 0; break;
    case 4: d[apRsn.size() + 1] = 23; break;
    case 5: append(d, apRsn); break;
    case 6: append(d, keyData(2, gtk)); break;
    case 7: d.push_back(221); d.push_back(0); d.push_back(1); break;
    case 8: d[apRsn.size() + 7] = 1; break;
    case 9: d.resize(d.size() - 6); break;
    default: break;
    }
    Bytes invalid = message(0x13ca, 2, nonce, &tk, d, i == 10 ? UINT64_MAX : 0);
    if (i == 11) { invalid.back() ^= 1; sign(invalid, tk); }
    CHECK(t.rx(invalid) < 0 && zeroed(&t.w, sizeof t.w));
    CHECK(!t.keys.pairwiseWaiting && !t.keys.groupWaiting);
  }
}

static void timeouts()
{
  Station stale;
  stale.keys.pairwiseDone = stale.keys.groupDone = true;
  CHECK(stale.rx(message(0x008a, 1)) == 1 && !stale.w.sent(stale.keys));
  CHECK(zeroed(&stale.w, sizeof stale.w));
  Station s;
  const Ptk ptk = s.start();
  const Bytes m3 = message(0x13ca, 2, nonce, &ptk, fullData());
  CHECK(s.rx(m3) == 1 && s.w.sent(s.keys));
  netKeysSent(s.keys, false, 1, 3, aa.data());
  CHECK(netKeysDone(s.keys, false, true) != 0);
  CHECK(!netKeysReady(s.keys, false) && s.keys.completionUncertain);
  s.w.reset();
  netKeysReset(s.keys);
  CHECK(s.keys.completionUncertain && zeroed(&s.keys.group, sizeof s.keys.group));
  CHECK(s.w.begin(linkInfo(), pmk.data()));
  CHECK(s.rx(message(0x008a, 1)) == 1 && !s.w.sent(s.keys));
  CHECK(zeroed(&s.w, sizeof s.w));
}

#ifdef ERHAI_IPADOS27
// Drive the same Port the kernel uses, substituting only the radio transport.
static void stationPort()
{
  sm8750_wifi_profile p = {};
  p.magic = SM8750_WIFI_PROFILE_MAGIC;
  p.version = SM8750_WIFI_PROFILE_VERSION;
  p.security = Sm8750WifiSecWpa2Psk;
  p.ssid_len = 4;
  std::memcpy(p.ssid, "test", 4);
  p.psk_len = 64;
  std::memcpy(p.psk, "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", 64);
  Sta s;
  s.options.vdevId = 3;
  s.step = kStaAssociated;
  s.rsn = s.assocAnswered = s.vdevUp = true;
  s.pairwise = s.groupCipher = 4;
  s.akm = 2;
  std::copy(aa.begin(), aa.end(), s.bssid);
  std::copy(apRsn.begin(), apRsn.end(), s.choice.net.rsnElement);
  s.choice.net.rsnElementLength = uint8_t(apRsn.size());
  erhai::Port port;
  CHECK(port.prepare(7, p) && !std::memcmp(pmk.data(), port.pmk, 32));
  sm8750_wifi_profile_wipe(&p);
  CHECK(port.arm(s, spa.data(), 10) && zeroed(port.pmk, 32));
  bool txReady = false;
  std::vector<Bytes> frames, commands;
  auto rx = [&](const Bytes &body) {
    Bytes eth = spa;
    append(eth, aa);
    append(eth, {0x88, 0x8e});
    append(eth, body);
    port.eapol(eth.data(), uint32_t(eth.size()), spa.data());
  };
  auto data = [&](const uint8_t *f, uint32_t n) {
    CHECK(n >= 14 && !std::memcmp(f, aa.data(), 6) && !std::memcmp(f + 6, spa.data(), 6));
    CHECK(netIsEapol(f));
    if (txReady) frames.emplace_back(f + 14, f + n);
    return txReady;
  };
  auto send = [&](const uint8_t *f, uint32_t n) {
    commands.emplace_back(f, f + n);
    return 1;
  };
  auto drive = [&](uint64_t t) { return port.drive(s, spa.data(), t, data, send); };
  auto complete = [&](uint32_t index, uint32_t vdev = 3) {
    uint8_t ev[28];
    WmiWriter w{ev, sizeof ev, 0, false};
    uint8_t *payload = wmiStruct(w, kWmiTagVdevInstallKeyCompleteEvent, 6);
    CHECK(payload && wmiEnd(w) == sizeof ev);
    wmiPut(payload, 0, vdev);
    std::copy(aa.begin(), aa.end(), payload + 4);
    wmiPut(payload, 3, index);
    wmiPut(payload, 4, index ? kWmiKeyGroup : kWmiKeyPairwise);
    port.keyEvent(ev, sizeof ev);
  };
  rx(message(0x008a, 1));
  CHECK(drive(11) && frames.empty() && commands.empty() && !s.authorized);
  txReady = true;
  CHECK(drive(12) && frames.size() == 1 && commands.empty());
  CHECK(netEapolKind(frames[0].data(), uint32_t(frames[0].size())).message == 2);
  const Ptk ptk = apPtk(nonce, frames[0]);
  rx(message(0x13ca, 2, nonce, &ptk, fullData(), 123));
  txReady = false;
  CHECK(drive(13) && frames.size() == 1 && commands.empty() && !port.keys.pairwiseWaiting);
  txReady = true;
  CHECK(drive(14) && frames.size() == 2 && commands.size() == 1 && !s.authorized);
  CHECK(netEapolKind(frames[1].data(), uint32_t(frames[1].size())).message == 4);
  CHECK(zeroed(port.command, sizeof port.command));
  CHECK(wmiGet(commands[0].data(), 0) == kWmiCmdVdevInstallKey && wmiGet(commands[0].data(), 5) == 0);
  CHECK(!std::memcmp(commands[0].data() + commands[0].size() - 16, ptk.data() + 32, 16));
  complete(0, 4);
  CHECK(drive(15) && commands.size() == 1 && !s.authorized);
  complete(0);
  CHECK(drive(16) && commands.size() == 2 && !s.authorized);
  CHECK(wmiGet(commands[1].data(), 0) == kWmiCmdVdevInstallKey && wmiGet(commands[1].data(), 5) == 1);
  CHECK(wmiGet(commands[1].data(), 8) == 123 && !std::memcmp(commands[1].data() + commands[1].size() - 16, gtk.data(), 16));
  complete(0);
  CHECK(drive(17) && commands.size() == 2 && !s.authorized);
  complete(1);
  CHECK(drive(18) && commands.size() == 3 && s.authorized);
  CHECK(wmiGet(commands[2].data(), 0) == kWmiCmdPeerSetParam &&
        wmiGet(commands[2].data(), 5) == kWmiPeerParamAuthorize && wmiGet(commands[2].data(), 6) == 1);
  rx(message(0x13ca, 3, nonce, &ptk, fullData(), 123));
  CHECK(drive(19) && frames.size() == 3 && commands.size() == 3 && s.authorized);
  port.reset();
  CHECK(zeroed(&port.wpa, sizeof port.wpa) && zeroed(port.pmk, 32) && zeroed(port.command, sizeof port.command));
}
#endif

static void eapolV3AndTkipGroup()
{
  // 1. EAPOL protocol version 3 (IEEE 802.1X-2010) echoes version 3 cleanly.
  {
    Station s;
    Bytes m1 = message(0x008a, 1, nonce);
    m1[0] = 3;
    CHECK(s.rx(m1) == 1);
    const Bytes m2 = s.tx();
    CHECK(m2[0] == 3);
    const Ptk ptk = apPtk(nonce, m2);
    s.reply(m1, ptk, 0x010a);
    Bytes m3 = message(0x13ca, 2, nonce, &ptk, fullData(), 7);
    m3[0] = 3;
    sign(m3, ptk);
    CHECK(s.rx(m3) == 1 && s.tx()[0] == 3);
    s.reply(m3, ptk, 0x030a);
    s.install(ptk.data() + 32, 0);
    s.install(gtk.data(), 1, 7);
    CHECK(netKeysReady(s.keys, false));
  }
  // 2. RSN with TKIP group cipher (32-byte GTK) + CCMP-128 pairwise.
  {
    const Bytes tkipOwnRsn = hex("30140100000fac020100000fac040100000fac020000");
    const Bytes tkipApRsn = hex("30180100000fac020200000fac04000fac020100000fac020000");
    const Bytes tkipGtk = hex("000102030405060708090a0b0c0d0e0f"
                              "101112131415161718191a1b1c1d1e1f");
    const Bytes tkipGtk2 = hex("a0a1a2a3a4a5a6a7a8a9aaabacadaeaf"
                               "b0b1b2b3b4b5b6b7b8b9babbbcbdbebf");
    sm8750_wifi_8021x_link link = linkInfo();
    link.group = kRsnCipherTkip;
    std::copy(tkipOwnRsn.begin(), tkipOwnRsn.end(), link.own_rsn);
    std::copy(tkipApRsn.begin(), tkipApRsn.end(), link.ap_rsn);
    link.own_rsn_len = uint8_t(tkipOwnRsn.size());
    link.ap_rsn_len = uint8_t(tkipApRsn.size());
    ErhaiWpa2 w;
    NetKeys keys;
    CHECK(w.begin(link, pmk.data()));
    const Bytes m1 = message(0x008a, 1, nonce);
    CHECK(w.rx(7, aa.data(), m1.data(), uint32_t(m1.size())) == 1);
    const Bytes m2(w.tx, w.tx + w.txLen);
    const Ptk ptk = apPtk(nonce, m2);
    CHECK(w.sent(keys));
    // Reject 16-byte CCMP GTK KDE when link negotiated TKIP group cipher.
    {
      ErhaiWpa2 bad;
      NetKeys badKeys;
      CHECK(bad.begin(link, pmk.data()));
      CHECK(bad.rx(7, aa.data(), m1.data(), uint32_t(m1.size())) == 1);
      const Ptk badPtk = apPtk(nonce, Bytes(bad.tx, bad.tx + bad.txLen));
      CHECK(bad.sent(badKeys));
      Bytes wrongData = tkipApRsn;
      append(wrongData, keyData(1, gtk));
      const Bytes badM3 = message(0x13ca, 2, nonce, &badPtk, wrongData, 5);
      CHECK(bad.rx(7, aa.data(), badM3.data(), uint32_t(badM3.size())) < 0);
    }
    Bytes tkipData = tkipApRsn;
    append(tkipData, keyData(1, tkipGtk));
    const Bytes m3 = message(0x13ca, 2, nonce, &ptk, tkipData, 55);
    CHECK(w.rx(7, aa.data(), m3.data(), uint32_t(m3.size())) == 1);
    CHECK(w.sent(keys));
    uint32_t seq = 0;
    const auto *pk = netKeysNext(keys, &seq);
    CHECK(pk && !pk->group && pk->cipher == kRsnCipherCcmp && pk->key_len == 16);
    netKeysSent(keys, false, 10, 3, aa.data());
    CHECK(netKeysDone(keys, true) == seq);
    const auto *gk = netKeysNext(keys, &seq);
    CHECK(gk && gk->group && gk->index == 1 && gk->cipher == kRsnCipherTkip && gk->key_len == 32);
    CHECK(!std::memcmp(gk->key, tkipGtk.data(), 32));
    netKeysSent(keys, true, 11, 3, aa.data());
    CHECK(netKeysDone(keys, true) == seq && netKeysReady(keys, false));
    // Group rekey with keyLen == 32 (real-world AP variant) succeeds.
    Bytes rekey = message(0x1382, 3, {}, &ptk, keyData(2, tkipGtk2), 77);
    be(rekey, 7, 32);
    sign(rekey, ptk);
    CHECK(w.rx(7, aa.data(), rekey.data(), uint32_t(rekey.size())) == 1);
    CHECK(w.sent(keys));
    const auto *gk2 = netKeysNext(keys, &seq);
    CHECK(gk2 && gk2->group && gk2->index == 2 && gk2->cipher == kRsnCipherTkip && gk2->key_len == 32);
    CHECK(!std::memcmp(gk2->key, tkipGtk2.data(), 32));
    netKeysSent(keys, true, 12, 3, aa.data());
    CHECK(netKeysDone(keys, true) == seq);

#ifdef ERHAI_IPADOS27
    // Drive erhai::Port end-to-end and verify Michael TX/RX 8-byte half swap in WMI key install.
    sm8750_wifi_profile p = {};
    p.magic = SM8750_WIFI_PROFILE_MAGIC;
    p.version = SM8750_WIFI_PROFILE_VERSION;
    p.security = Sm8750WifiSecWpa2Psk;
    p.ssid_len = 4;
    std::memcpy(p.ssid, "test", 4);
    p.psk_len = 64;
    std::memcpy(p.psk, "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", 64);
    Sta st;
    st.options.vdevId = 3;
    st.step = kStaAssociated;
    st.rsn = st.assocAnswered = st.vdevUp = true;
    st.pairwise = kRsnCipherCcmp;
    st.groupCipher = kRsnCipherTkip;
    st.akm = kRsnAkmPsk;
    std::copy(aa.begin(), aa.end(), st.bssid);
    std::copy(tkipApRsn.begin(), tkipApRsn.end(), st.choice.net.rsnElement);
    st.choice.net.rsnElementLength = uint8_t(tkipApRsn.size());
    erhai::Port port;
    CHECK(port.prepare(9, p));
    sm8750_wifi_profile_wipe(&p);
    CHECK(port.arm(st, spa.data(), 100));
    std::vector<Bytes> frames, commands;
    auto rx = [&](const Bytes &body) {
      Bytes eth = spa;
      append(eth, aa);
      append(eth, {0x88, 0x8e});
      append(eth, body);
      port.eapol(eth.data(), uint32_t(eth.size()), spa.data());
    };
    auto data = [&](const uint8_t *f, uint32_t n) { frames.emplace_back(f + 14, f + n); return true; };
    auto send = [&](const uint8_t *f, uint32_t n) { commands.emplace_back(f, f + n); return 1; };
    auto complete = [&](uint32_t index) {
      uint8_t ev[28];
      WmiWriter wr{ev, sizeof ev, 0, false};
      uint8_t *payload = wmiStruct(wr, kWmiTagVdevInstallKeyCompleteEvent, 6);
      CHECK(payload && wmiEnd(wr) == sizeof ev);
      wmiPut(payload, 0, 3u);
      std::copy(aa.begin(), aa.end(), payload + 4);
      wmiPut(payload, 3, index);
      wmiPut(payload, 4, index ? kWmiKeyGroup : kWmiKeyPairwise);
      port.keyEvent(ev, sizeof ev);
    };
    rx(message(0x008a, 1, nonce));
    CHECK(port.drive(st, spa.data(), 101, data, send) && frames.size() == 1);
    const Ptk portPtk = apPtk(nonce, frames[0]);
    rx(message(0x13ca, 2, nonce, &portPtk, tkipData, 99));
    CHECK(port.drive(st, spa.data(), 102, data, send) && commands.size() == 1);
    complete(0);
    CHECK(port.drive(st, spa.data(), 103, data, send) && commands.size() == 2);
    // Verify TKIP cipher (kWmiCipherTkip=4), key index 1, and swapped Michael TX/RX halves.
    CHECK(wmiGet(commands[1].data(), 0) == kWmiCmdVdevInstallKey &&
          wmiGet(commands[1].data(), 5) == 1 &&
          wmiGet(commands[1].data(), 7) == kWmiCipherTkip);
    const Bytes expectedSwapped = hex("000102030405060708090a0b0c0d0e0f"
                                      "18191a1b1c1d1e1f1011121314151617");
    CHECK(!std::memcmp(commands[1].data() + commands[1].size() - 32, expectedSwapped.data(), 32));
    complete(1);
    CHECK(port.drive(st, spa.data(), 104, data, send) && st.authorized);
    port.reset();
#endif
  }
}

int main()
{
  knownAnswers();
  boundary();
  exchange();
  invalidInputs();
  timeouts();
  eapolV3AndTkipGroup();
#ifdef ERHAI_IPADOS27
  stationPort();
  CHECK(!erhai::reuseScan(100,0,false,0,false));
  CHECK(erhai::reuseScan(1000,100,false,0,false));
  CHECK(!erhai::reuseScan(1600,100,false,0,false));
  CHECK(erhai::reuseScan(6900,0,true,1000,true));
  CHECK(!erhai::reuseScan(7000,0,true,1000,true));
  CHECK(erhai::reuseScan(30999,0,true,1000,false));
  CHECK(!erhai::reuseScan(31000,0,true,1000,false));
  CHECK(!erhai::reuseScan(100,0,true,200,false));
#endif
  std::printf("PASS ErhaiWpa2: %u checks, state %zu bytes, synthetic STA/AP only\n", checks, sizeof(ErhaiWpa2));
}
