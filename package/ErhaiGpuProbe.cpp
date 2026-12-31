// SPDX-License-Identifier: BSD-2-Clause-Patent
// Called from LegacyDisplayProbe before the render server can open a GPU client.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include "ErhaiGpuBoard.h"
#include "Sm8750Gpu.h"
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoPoolBypass.h"
#include "Adreno830Status.h"
#include "Sm8750SocInfo.h"
#include "Sm8750Spmi.h"

extern "C" {
Sm8750SpmiWords sm8750_spmi_words = {};
extern volatile uint32_t erhai_gpu_probe_step, erhai_gpu_probe_rc;
extern const uint8_t native_adreno_firmware_image[], native_adreno_sqe_firmware_image[],
                     native_adreno_aqe_firmware_image[], native_adreno_zap_image[];
extern const uint64_t native_adreno_firmware_image_size, native_adreno_sqe_firmware_image_size,
                      native_adreno_aqe_firmware_image_size, native_adreno_zap_image_size;
}

// Never block a GPU IRQ or format a recursive console message.
extern "C" void sm8750_a830_note(const char *format, ...)
{
  static bool busy;
  if (ml_at_interrupt_context() || !ml_get_interrupts_enabled() ||
      __atomic_exchange_n(&busy, true, __ATOMIC_ACQUIRE)) return;
  char line[224];
  va_list args;
  va_start(args, format);
  vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  IOLog("Erhai A830: %s\n", line);
  __atomic_store_n(&busy, false, __ATOMIC_RELEASE);
}

extern "C" void boot_progress_gpu_event(const char *text)
{
  if (text) sm8750_a830_note("%s", text);
}

namespace {
Adreno830Board board;

bool bootArg(const char *name, uint32_t *value)
{
  return PE_parse_boot_argn(name, value, sizeof(*value));
}

int readWord(void *ctx, uint32_t offset, uint32_t *word)
{
  if (!ctx || (offset & 3) || uint64_t(offset)+4 > board.smem.bytes) return 1;
  *word = *reinterpret_cast<volatile const uint32_t *>(static_cast<volatile uint8_t *>(ctx)+offset);
  return 0;
}

bool readIdentity()
{
  auto *mem = IODeviceMemory::withRange(board.smem.phys, board.smem.bytes);
  if (!mem) return false;
  auto *map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
  mem->release();
  if (!map) return false;
  Sm8750SocInfoIo io = {reinterpret_cast<void *>(map->getVirtualAddress()), readWord};
  Sm8750SocInfo info = {};
  const auto rc = Sm8750SocInfoRead(&io, &info);
  map->release();
  if (rc != Sm8750SocInfoOk || !erhai_gpu::supportedSoc(info.id)) {
    sm8750_a830_note("SMEM read=%u id=%u", unsigned(rc), info.id);
    return false;
  }
  board.soc_id = info.id;
  return true;
}
} // namespace

// The tracer can call the sink with interrupts masked. Capture short lines into a
// bounded buffer without allocations or sleeping, and print from thread context.
namespace {
struct TraceLine { char text[160]; };
TraceLine recent[64];
unsigned head, count;
bool tracing, locked;

void drainTrace()
{
  // Called after the synchronous S0..S10 run. No waiting on a contended producer.
  __atomic_store_n(&tracing, false, __ATOMIC_RELEASE);
  if (__atomic_exchange_n(&locked, true, __ATOMIC_ACQUIRE)) return;
  const unsigned first = (head - count) % 64;
  const unsigned length = count;
  __atomic_store_n(&locked, false, __ATOMIC_RELEASE);
  for (unsigned i = 0; i < length; ++i) sm8750_a830_note("%s", recent[(first + i) % 64].text);
}
}

extern "C" int boot_progress_trace_enabled(void)
{
  return __atomic_load_n(&tracing, __ATOMIC_ACQUIRE);
}

extern "C" void boot_progress_trace(const char *text)
{
  if (!text || !boot_progress_trace_enabled() || __atomic_exchange_n(&locked, true, __ATOMIC_ACQUIRE)) return;
  if (boot_progress_trace_enabled()) {
    strlcpy(recent[head++ % 64].text, text, sizeof(recent[0].text));
    if (count < 64) ++count;
  }
  __atomic_store_n(&locked, false, __ATOMIC_RELEASE);
}

extern "C" void sheng_gpu_power_probe(void)
{
  static bool started;
  uint32_t level = 0;
  if (!bootArg("sm8750-gpu", &level) || !level || __atomic_exchange_n(&started, true, __ATOMIC_ACQ_REL)) return;
  erhai_gpu_probe_step = 1;
  erhai_gpu::fillBoard(&board, max_mem);
  using erhai_gpu::bindImage;
  if (!bindImage(board.gmu_fw, 0, native_adreno_firmware_image, native_adreno_firmware_image_size) ||
      !bindImage(board.sqe_fw, 1, native_adreno_sqe_firmware_image, native_adreno_sqe_firmware_image_size) ||
      !bindImage(board.aqe_fw, 2, native_adreno_aqe_firmware_image, native_adreno_aqe_firmware_image_size) ||
      !bindImage(board.zap_fw, 3, native_adreno_zap_image, native_adreno_zap_image_size) || !readIdentity()) {
    sm8750_a830_note("invalid firmware or SMEM inputs; retaining CPU GOP");
    return;
  }
  erhai_gpu::Arguments args{level, bootArg};
  Adreno830ParseKnobs(&board, erhai_gpu::knob, &args);
  // The standalone kext's probe is not linked on Erhai. Set up S3 here,
  // before any CB0 allocation, and leave the old pool mode opt-in.
  char mode[16]{};
  const bool paged = PE_parse_boot_argn("sm8750-gpu-mem", mode, sizeof(mode)-1) && !strcmp(mode, "paged");
  const uint32_t cap = sm8750_a830_paged_cap_default(max_mem);
  const uint32_t reserve = uint32_t(NativeAdrenoVmPagedReserveDefault >> 20);
  // The standalone kext that reads this knob never starts here. Three
  // workers plus the allocating caller, with the existing 64 KiB splits.
  uint32_t workers=0;
  bootArg("sm8750-gpu-wire-workers",&workers);
  if (!paged || workers>3) workers=0;
  __atomic_store_n(&native_adreno_wire_workers,workers,__ATOMIC_RELEASE);
  NativeAdrenoMemory::setUnmappedUser(paged);
  __atomic_store_n(&native_adreno_pool_bypass, paged ? 1u : 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&native_adreno_gpu_mem_cap_mib, cap, __ATOMIC_RELEASE);
  __atomic_store_n(&native_adreno_gpu_mem_reserve_mib, reserve, __ATOMIC_RELEASE);
  __atomic_store_n(&native_adreno_gpu_mem_paged, paged ? 1u : 0u, __ATOMIC_RELEASE);
  sm8750_a830_note("soc=%u paged=%u pool=%u MiB level=%u stop=%d",
                    board.soc_id, unsigned(paged), paged ? 0u : board.pool_mib, level, int(board.knobs.stop));
  // S2 creates the shared SCM mutex. The iOS S9 path prepares IOAcceleratorES, publishes
  // the direct service and commits AGXAccelerator once. IOUserClient.cpp owns the grant.
  __atomic_store_n(&tracing, board.knobs.trace != 0, __ATOMIC_RELEASE);
  erhai_gpu_probe_step = 2;
  const IOReturn result = adreno830_start(&board);
  if (!result && workers && paged && max_mem>=(UINT64_C(8)<<30)) erhai_bo::startReserve();
  erhai_gpu_probe_rc = unsigned(result);
  __atomic_store_n(&erhai_gpu_probe_step,3u,__ATOMIC_RELEASE);
  if (board.knobs.trace) drainTrace();
  const auto &s = adreno830_status;
  sm8750_a830_note("S%u state=%u step=%#x reason=%u result=%#x elapsed=%ums",
                   s.stage, s.state, s.step, s.reason, unsigned(result), s.boot_ms);
}

// LegacyDisplay asks for surface-specific fences if the symbol exists. This board
// has a single hardware queue. Flag bit 0 selects its conservative global fence.
extern "C" bool native_adreno_fences(uint32_t *, uint32_t *);
struct NativeAdrenoSurfaceFenceInfo {
  uint32_t global_submitted;
  uint32_t global_retired;
  uint32_t ring_done[2];
  uint32_t surf_target[2];
  uint32_t recovery_epoch;
  uint32_t detail_state;
  uint32_t flags;
};
static_assert(sizeof(NativeAdrenoSurfaceFenceInfo) == 36);
extern "C" bool native_adreno_fences_detail(uint32_t *submitted, uint32_t *retired, uint32_t *detail)
{
  bool known = native_adreno_fences(submitted, retired);
  if (detail) {
    detail[0] = known ? *retired : 0;
    detail[1] = known ? *submitted : 0;
    detail[2] = known ? 2 : 0;
  }
  return known;
}
extern "C" bool native_adreno_surface_fence(uint64_t, uint64_t, uint64_t, NativeAdrenoSurfaceFenceInfo *info)
{
  if (!info) return false;
  *info = {};
  info->flags = 1;
  if (!native_adreno_fences(&info->global_submitted, &info->global_retired)) return false;
  info->ring_done[0] = info->global_retired;
  info->detail_state = 2;
  return true;
}

extern "C" uint32_t native_adreno_coherent_imports(void);
extern "C" volatile uint32_t native_adreno_wc_enabled;
extern "C" uint32_t erhai_map_denied[19];
extern "C" uint64_t erhai_map_detail[19];
extern "C" int erhai_vm_snapshot(char *buf, unsigned capacity)
{
  // VM state is published only once the GPU context is ready.
  NativeAdrenoVmPagedStats s{};
  if (__atomic_load_n(&erhai_gpu_probe_step, __ATOMIC_ACQUIRE)==3 && !erhai_gpu_probe_rc) {
    if (auto *vm = NativeAdrenoGpuContextVm()) vm->pagedStats(&s);
  }
  int n = snprintf(buf, capacity,
      "[erhai vm] paged=%u poison=%u mapped_mib=%u peak=%u cap=%u reserve=%u pt=%u/%u/%u records=%u grow_fail=%u\n",
      unsigned(s.paged), unsigned(s.poisoned), unsigned(s.mapped >> 20), unsigned(s.mapped_peak >> 20),
      unsigned(s.cap >> 20), unsigned(s.reserve >> 20), unsigned(s.table_pages), unsigned(s.table_peak),
      unsigned(s.table_cap), unsigned(s.records), unsigned(s.grow_failures));
  static const char *const names[] = {"Unknown","Request","Aperture","Reserved","ReadOnly","Objects","Spans",
      "Overlap","Pages","Alias","ReserveObjects","ReserveSpans","Hold","NotReady","Tables","Cap","ReserveBytes",
      "HandleLimit","AliasSpace"};
  static_assert(sizeof(names)/sizeof(names[0]) == NativeAdrenoVmWhyAliasSpace+1);
  static_assert(sizeof(erhai_map_denied)/sizeof(erhai_map_denied[0]) == NativeAdrenoVmWhyAliasSpace+1);
  for (unsigned i=0; i<=NativeAdrenoVmWhyAliasSpace && n>0 && unsigned(n)<capacity; ++i) {
    const unsigned denied = __atomic_load_n(&erhai_map_denied[i], __ATOMIC_ACQUIRE);
    if (!denied) continue;
    const auto detail = __atomic_load_n(&erhai_map_detail[i], __ATOMIC_ACQUIRE);
    const int k = snprintf(buf+n, capacity-unsigned(n),
        "[erhai bomap] why=%s n=%u slot=%u kib=%u objects=%u used_mib=%u\n",
        names[i], denied, unsigned(detail>>56), unsigned(detail>>32)&0xffffff,
        unsigned(detail>>16)&0xffff, unsigned(detail)&0xffff);
    if (k<=0) break;
    n+=k;
  }
  // Snapshot existing counters without holding a driver lock during formatting.
  using namespace erhai_bo;
  Counters hot{};
  const bool active=snapshot(hot);
  const auto wire=[](unsigned i){return __atomic_load_n(&native_adreno_wire_stats[i],__ATOMIC_RELAXED);};
  const auto load32=[](volatile uint32_t &v){return __atomic_load_n(&v,__ATOMIC_RELAXED);};
  if (n>0 && unsigned(n)<capacity) {
    const bool ready=__atomic_load_n(&erhai_gpu_probe_step,__ATOMIC_ACQUIRE)==3 && !erhai_gpu_probe_rc;
    n+=snprintf(buf+n,capacity-unsigned(n),
        "[erhai backing] workers=%u split=%llu/%llu/%llu/%llu/%llu/%llu coh=%u/%u wc=%u "
        "fresh=%u requests=%u hits=%u misses=%u failed=%u dropped=%u kib=%u lt4=%u ge4=%u lost=%u\n",
        load32(native_adreno_wire_workers),wire(0),wire(1),wire(2),wire(3),wire(4),wire(5),
        ready?unsigned(adreno830_status.coh_limit):0,ready?native_adreno_coherent_imports():0,
        load32(native_adreno_wc_enabled),unsigned(active),hot.requests,hot.hits,hot.skips,hot.failed,
        hot.drops,hot.kib,load32(trace.under4),load32(trace.over4),load32(trace.dropped));
  }
  for (unsigned i=0;i<Rows && n>0 && unsigned(n)<capacity;++i) {
    Event event{};
    if (!trace.read(i,event)) continue;
    const auto &t=event.time;
    n+=snprintf(buf+n,capacity-unsigned(n),
        "[erhai bo] seq=%u at_us=%llu role=%u pid=%u kib=%u source=%u parts=%u spans=%u "
        "lock=%u descriptor=%u wire=%u walk=%u view=%u cache=%u total=%u\n",
        event.seq,event.begin,t.role,t.pid,event.kib,t.source,t.parts,t.spans,t.lock,t.descriptor,
        t.wire,t.walk,t.view,t.cache,event.total);
  }
  return n;
}
