// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// OPD2413 512 GB, stock LUN 0, split at the nearest 8 MiB boundary.
// Shipping Erhai builds include this before RootCommands and RootLayout.
// Isolated legacy upstream fixtures can still exercise their generic parser.
#define ERHAI_DUAL_UFS 1
namespace erhai_dual {
constexpr uint64_t first = 63907840ULL;
constexpr uint64_t end = 124196859ULL;   // exclusive
constexpr uint64_t android = 3617586ULL;
constexpr uint64_t root = 3846144ULL;
constexpr uint64_t logs = 8192ULL + 65536ULL;
constexpr uint64_t reserve = 262144ULL;
constexpr uint64_t pages = 214ULL * 262144ULL;
constexpr uint64_t store = 1 + ((pages + 32767) / 32768) + pages;
constexpr uint64_t data = end - reserve - store;
static_assert(first % 2048 == 0 && data == 67834186 && data >= first + root + 1024 && reserve >= logs, "OPD2413 split");
static constexpr char label[] = "ipados_userdata";
static constexpr uint8_t type[16] = {
    0x45,0x43,0x48,0x52,0x49,0x41,0x44,0x42,0x82,0x52,0x49,0x50,0x41,0x44,0x30,0x31
};
// SHA-256 of the exact 4064-byte 24A446 SHNGROOT v2 manifest, not a credential.
static constexpr uint8_t trailer[32] = {
    0x72,0xcd,0xe9,0xb5,0x09,0xa7,0x95,0xcc,0xea,0x7f,0xb8,0xe9,0x0a,0x89,0x09,0x1d,
    0x9b,0xce,0x41,0xdf,0x5e,0xd6,0x81,0xae,0x3a,0x58,0x12,0x7a,0x0b,0xd9,0xb3,0x2b
};
static inline bool partitionName (const uint8_t *entry, const char *labelText) {
  for (unsigned i = 0; i < 36; ++i) {
    if (entry[56+2*i] != static_cast<uint8_t>(*labelText) || entry[57+2*i]) return false;
    if (*labelText) ++labelText;
  }
  return !*labelText;
}
static inline bool within (uint64_t offset, uint64_t count, uint64_t start, uint64_t length) {
  return count && offset >= start && offset - start < length && count <= length - (offset - start);
}
static inline bool writable (uint64_t offset, uint64_t count) {
  return within(offset,count,data,store) || within(offset,count,end-logs,logs);
}
} // namespace erhai_dual
