// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2413, iPadOS 27 24A446. The static kernel owns en0 for this boot.
// Registry classes provide discovery. All packet I/O goes through XNU's DLIL.
#ifdef ERHAI_IPADOS27
#include "ErhaiWifiNet.h"
#include "Sm8750WifiNet.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <mach/kmod.h>
#include <kern/thread.h>
#include <sys/proc.h>
#include <sys/systm.h>
extern "C" {
#include <sys/kern_event.h>
}
#include <sys/socket.h>
#include <sys/sockio.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_media.h>
#include <net/if_ether.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <sys/kpi_mbuf.h>
extern "C" {
#include <net/bpf.h>
}

extern kmod_info_t g_kernel_kmod_info;
extern "C" void erhai_wifi_net_meta_init(void) __asm__("__GLOBAL__sub_I_ErhaiWifiNet.cpp");

namespace {
constexpr char kName[] = "en0";
constexpr int kMedia = IFM_IEEE80211 | IFM_AUTO;
constexpr int kMtu = 1500;
constexpr int kMinMtu = 72; // IF_MINMTU in bsd/net/if_var.h
constexpr uint32_t kMaxRequest = 16384;
// 24A446 consumes the fields at 0x214 and 0x218. The producer initializes
// the entire 548-byte record, including the six-byte address and two pad bytes.
constexpr uint32_t kJoinResultBytes = 548;
constexpr uint32_t kAssocDone = 9;
constexpr uint32_t kHeader = sizeof(ether_header);
static_assert(kHeader == 14 && ETHER_ADDR_LEN == 6 && IFNAMSIZ == 16);
static_assert(KEV_MSG_HEADER_SIZE == 24);

// Only the outer 40 bytes have been copied in by ioctl(2). The four bytes
// before the user address are padding, never a kernel-pointer discriminator.
struct Request {
    char name[IFNAMSIZ];
    int32_t type;
    int32_t value;
    uint32_t length;
    uint32_t padding;
    user_addr_t bytes;
};
constexpr unsigned long kSet = _IOW('i', 200, Request);
constexpr unsigned long kGet = _IOWR('i', 201, Request);
static_assert(sizeof(Request) == 40 && __builtin_offsetof(Request, bytes) == 32);
static_assert(kSet == 0x802869c8UL && kGet == 0xc02869c9UL);

ifnet_t gInterface;
IOLock *gLinkLock;
uint32_t gStarted, gIPv4, gEperm;
bool gAuthorized;

ifnet_t interface() { return __atomic_load_n(&gInterface, __ATOMIC_ACQUIRE); }
bool authorized() { return __atomic_load_n(&gAuthorized, __ATOMIC_ACQUIRE); }

int wirelessRequest(bool set, Request &request) {
    // Keep all radio/credential mutations root-only. Read-only GET queries stay
    // open to system UI/framework clients (Preferences, SpringBoard, locationd),
    // matching Apple IO80211Family and 24A446 Sheng/Uke WifiNet.
    if (set && proc_suser(current_proc())) {
        __atomic_fetch_add(&gEperm, 1u, __ATOMIC_RELAXED);
        return EPERM;
    }
    if (memcmp(request.name, kName, sizeof(kName)) != 0) return ENXIO;
    const uint32_t capacity = request.length;
    if (capacity > kMaxRequest) return EMSGSIZE;
    if (capacity && !request.bytes) return EFAULT;

    auto *buffer = capacity ? static_cast<uint8_t *>(IOMallocZeroData(capacity)) : nullptr;
    if (capacity && !buffer) return ENOMEM;
    uint32_t used = capacity;
    int32_t value = request.value;
    int error = capacity ? copyin(request.bytes, buffer, capacity) : 0;
    if (!error) error = erhai_wifi_apple_request(set, request.type, &value, buffer, &used);
    if (!error && used > capacity) error = EMSGSIZE;
    if (!error && !set) {
        if (used) error = copyout(buffer, request.bytes, used);
        if (!error) {
            request.length = used;
            request.value = value;
            request.padding = 0;
        }
    }
    if (buffer) {
        (void)memset_s(buffer, capacity, 0, capacity);
        IOFreeData(buffer, capacity);
    }
    return error;
}

template <typename MediaRequest>
int mediaRequest(MediaRequest &req) {
    if (req.ifm_count < 0) return EINVAL;
    req.ifm_current = kMedia;
    req.ifm_active = kMedia;
    req.ifm_mask = 0;
    req.ifm_status = IFM_AVALID | (authorized() ? IFM_ACTIVE : 0);
    if (req.ifmu_ulist && !req.ifm_count) return 0;
    req.ifm_count = 1;
    return req.ifmu_ulist ? copyout(&kMedia, req.ifmu_ulist, sizeof(kMedia)) : 0;
}

errno_t control(ifnet_t ifp, unsigned long cmd, void *data) {
    // XNU can issue the flags and multicast callbacks with null data.
    if (cmd == SIOCSIFFLAGS || cmd == SIOCADDMULTI || cmd == SIOCDELMULTI) return 0;
    switch (cmd) {
    case kGet:
    case kSet:
        if (ifp != interface()) return ENXIO;
        return data ? wirelessRequest(cmd == kSet, *static_cast<Request *>(data)) : EINVAL;
    case SIOCGIFMEDIA64:
        return data ? mediaRequest(*static_cast<ifmediareq64 *>(data)) : EINVAL;
    case SIOCGIFMEDIA32:
        return data ? mediaRequest(*static_cast<ifmediareq32 *>(data)) : EINVAL;
    case SIOCSIFMEDIA:
        return data && static_cast<ifreq *>(data)->ifr_media == kMedia ? 0 : EINVAL;
    case SIOCGIFDEVMTU: {
        if (!data) return EINVAL;
        auto &mtu = static_cast<ifreq *>(data)->ifr_devmtu;
        mtu.ifdm_current = static_cast<int>(ifnet_mtu(ifp));
        mtu.ifdm_min = kMinMtu;
        mtu.ifdm_max = kMtu;
        return 0;
    }
    case SIOCSIFMTU: {
        if (!data) return EINVAL;
        const int mtu = static_cast<ifreq *>(data)->ifr_mtu;
        return mtu >= kMinMtu && mtu <= kMtu ? ifnet_set_mtu(ifp, static_cast<uint32_t>(mtu)) : EINVAL;
    }
    case SIOCSIFADDR:
        // Both in_ifinit and in6_ifinit pass an ifaddr here, despite the
        // ioctl's public ifreq encoding. IPv6 link-local is not IPv4.
        if (data && ifaddr_address_family(static_cast<ifaddr_t>(data)) == AF_INET)
            __atomic_fetch_add(&gIPv4, 1u, __ATOMIC_RELAXED);
        return 0;
    default:
        return EOPNOTSUPP;
    }
}

// Legacy output hands ownership of one packet (possibly many mbufs) to
// the driver, including on failure. No checksum offloads are advertised.
errno_t transmit(ifnet_t ifp, mbuf_t packet) {
    const size_t size = mbuf_pkthdr_len(packet);
    int error = ENETDOWN;
    if (ifp == interface() && authorized() && (ifnet_flags(ifp) & IFF_UP)) {
        error = EMSGSIZE;
        if (size >= kHeader && size <= SM8750_WIFI_NET_FRAME_MAX) {
            uint8_t linear[SM8750_WIFI_NET_FRAME_MAX];
            const auto *frame = static_cast<const uint8_t *>(mbuf_data(packet));
            error = 0;
            if (mbuf_len(packet) < size) {
                error = mbuf_copydata(packet, 0, size, linear);
                frame = linear;
            }
            if (!error) {
                bpf_tap_out(ifp, DLT_EN10MB, packet, nullptr, 0);
                error = erhai_wifi_tx(frame, static_cast<uint32_t>(size));
            }
        }
    }
    mbuf_freem(packet);
    ifnet_stat_increment_out(ifp, error ? 0 : 1, error ? 0 : static_cast<uint32_t>(size), error ? 1 : 0);
    return error;
}

void interfaceEvent(ifnet_t, const kev_msg *) {}

int attachInterface(const uint8_t mac[6], ifnet_t &ifp) {
    static const uint8_t broadcast[6] = {255, 255, 255, 255, 255, 255};
    ifnet_init_eparams init{};
    init.ver = IFNET_INIT_CURRENT_VERSION;
    init.len = sizeof(init);
    init.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO;
    init.name = "en";
    init.unit = 0;
    init.family = IFNET_FAMILY_ETHERNET;
    init.subfamily = IFNET_SUBFAMILY_WIFI;
    init.type = IFT_ETHER;
    init.output = transmit;
    init.demux = ether_demux;
    init.add_proto = ether_add_proto;
    init.del_proto = ether_del_proto;
    init.check_multi = ether_check_multi;
    init.framer = ether_frameout;
    init.ioctl = control;
    init.event = interfaceEvent;
    init.broadcast_addr = broadcast;
    init.broadcast_len = sizeof(broadcast);
    int error = ifnet_allocate_extended(&init, &ifp);
    if (error || !ifp) return error ? error : ENOMEM;

    const uint16_t flags = IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST;
    error = ifnet_set_mtu(ifp, kMtu);
    if (!error) error = ifnet_set_flags(ifp, flags, flags);
    if (!error) error = ifnet_set_hdrlen(ifp, kHeader);
    if (!error) error = ifnet_set_addrlen(ifp, ETHER_ADDR_LEN);
    if (!error) error = ifnet_set_eflags(ifp, IFEF_ENQUEUE_MULTI, IFEF_ENQUEUE_MULTI);
    if (!error) error = ifnet_attach(ifp, nullptr);
    if (!error) {
        // DLIL now owns a link-layer ifaddr. Install the station address
        // before enabling BPF or raising IFF_UP.
        error = ifnet_set_lladdr(ifp, mac, ETHER_ADDR_LEN);
        // IPConfiguration uses BPF to exchange DHCP and ARP before an IPv4
        // address exists. Never advertise the interface without this tap.
        if (!error) error = bpf_attach(ifp, DLT_EN10MB, kHeader, nullptr, nullptr);
        if (!error) error = ifnet_set_flags(ifp, IFF_UP, IFF_UP);
        if (error) ifnet_detach(ifp);
    }
    if (error) {
        ifnet_release(ifp);
        ifp = nullptr;
    }
    return error;
}
} // namespace

// SystemConfiguration opens the network stack before naming interfaces.
// en0 is already named. Acknowledge the namer's commands without persisting
// its dictionary or allowing arbitrary registry writes through this client.
class IONetworkStackUserClient : public IOUserClient {
    OSDeclareDefaultStructors(IONetworkStackUserClient);
public:
    IOReturn setProperties(OSObject *properties) override {
        if (clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
            return kIOReturnNotPrivileged;
        return OSDynamicCast(OSDictionary, properties) ? kIOReturnSuccess : kIOReturnBadArgument;
    }
    IOReturn clientClose() override { terminate(); return kIOReturnSuccess; }
};
OSDefineMetaClassAndStructors(IONetworkStackUserClient, IOUserClient);

class IONetworkStack : public IOService {
    OSDeclareDefaultStructors(IONetworkStack);
public:
    IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *,
                           IOUserClient **handler) override {
        if (!handler || !task) return kIOReturnBadArgument;
        *handler = nullptr;
        if (IOUserClient::clientHasPrivilege(task, kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
            return kIOReturnNotPrivileged;
        auto *client = OSTypeAlloc(IONetworkStackUserClient);
        if (!client) return kIOReturnNoMemory;
        if (!client->initWithTask(task, security, type) || !client->attach(this)) {
            client->release();
            return kIOReturnError;
        }
        if (!client->start(this)) {
            client->detach(this);
            client->release();
            return kIOReturnError;
        }
        *handler = client;
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(IONetworkStack, IOService);

class IO80211Controller : public IOService { OSDeclareDefaultStructors(IO80211Controller); };
OSDefineMetaClassAndStructors(IO80211Controller, IOService);
class IONetworkInterface : public IOService { OSDeclareDefaultStructors(IONetworkInterface); };
OSDefineMetaClassAndStructors(IONetworkInterface, IOService);
class IO80211Interface : public IONetworkInterface {
    OSDeclareDefaultStructors(IO80211Interface);
public:
    IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) override {
        // 24A446 IO80211 can use the private en0 ioctls.
        return kIOReturnUnsupported;
    }
};
OSDefineMetaClassAndStructors(IO80211Interface, IONetworkInterface);

namespace {
int registerClasses() {
    // On iOS a duplicate OSMetaClass panics. Check every name while the
    // module-load lock is held, before invoking the stripped constructors.
    static const char *const names[] = {"IONetworkStackUserClient", "IONetworkStack",
        "IO80211Controller", "IONetworkInterface", "IO80211Interface"};
    void *token = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!token) return ENOMEM;
    int error = 0;
    for (const auto *name : names) {
        const auto *symbol = OSSymbol::withCString(name);
        if (!symbol) { error = ENOMEM; break; }
        if (OSMetaClass::getMetaClassWithName(symbol)) error = EEXIST;
        symbol->release();
        if (error) break;
    }
    if (!error) erhai_wifi_net_meta_init();
    if (OSMetaClass::postModLoad(token) != kOSReturnSuccess) return EIO;
    return error;
}

bool startService(IOService *service, IOService *parent, const char *name) {
    service->setName(name);
    if (!service->attach(parent)) return false;
    if (service->start(parent)) return true;
    service->detach(parent);
    return false;
}

int publish(const uint8_t mac[6], IOService *platform) {
    auto *stack = OSTypeAlloc(IONetworkStack);
    auto *controller = OSTypeAlloc(IO80211Controller);
    auto *wlan = OSTypeAlloc(IO80211Interface);
    auto *address = OSData::withBytes(mac, ETHER_ADDR_LEN);
    int error = ENOMEM;
    if (stack && controller && wlan && address && stack->init() && controller->init() && wlan->init() &&
        // Clients may start at either matching service. Use the same immutable
        // station identity as DLIL and never publish a half-configured pair.
        controller->setProperty("IOMACAddress", address) &&
        controller->setProperty("local-mac-address", address) &&
        controller->setProperty("IOBuiltin", true) &&
        wlan->setProperty("IOMACAddress", address) &&
        wlan->setProperty("local-mac-address", address) &&
        wlan->setProperty("device_type", "wlan") &&
        wlan->setProperty("IOInterfaceName", kName) && wlan->setProperty("BSD Name", kName) &&
        wlan->setProperty("IOInterfaceNamePrefix", "en") && wlan->setProperty("IOInterfaceUnit", 0ULL, 32) &&
        wlan->setProperty("IOInterfaceType", IFT_ETHER, 32) && wlan->setProperty("IOBuiltin", true) &&
        wlan->setProperty("IOPrimaryInterface", true) &&
        wlan->setProperty("IO80211InterfaceRole", "Infrastructure") &&
        wlan->setProperty("NativeSandboxGrantProcess", "wifid,configd,wifip2pd")) {
        bool s = startService(stack, platform, "IONetworkStack");
        bool c = s && startService(controller, platform, "ErhaiWLANController");
        bool w = c && startService(wlan, controller, "ErhaiWLAN");
        ifnet_t ifp = nullptr;
        error = w ? attachInterface(mac, ifp) : EIO;
        if (!error) {
            __atomic_store_n(&gInterface, ifp, __ATOMIC_RELEASE);
            stack->registerService();
            controller->registerService();
            wlan->registerService();
        } else {
            if (w) { wlan->stop(controller); wlan->detach(controller); }
            if (c) { controller->stop(platform); controller->detach(platform); }
            if (s) { stack->stop(platform); stack->detach(platform); }
        }
    }
    OSSafeReleaseNULL(address);
    OSSafeReleaseNULL(wlan);
    OSSafeReleaseNULL(controller);
    OSSafeReleaseNULL(stack);
    return error;
}
} // namespace

extern "C" int erhai_wifi_net_start(const uint8_t mac[6]) {
    static const uint8_t zero[6]{};
    if (!mac || (mac[0] & 1) || !memcmp(mac, zero, sizeof(zero))) return EINVAL;
    if (interface()) return 0;
    auto *platform = IOService::getPlatform();
    if (!platform) return ENXIO;
    ifnet_t existing = nullptr;
    if (!ifnet_find_by_name(kName, &existing)) {
        ifnet_release(existing);
        return EEXIST;
    }
    // Constructor invocation is one-shot, even on a partial registration.
    if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL)) return EALREADY;
    int error = registerClasses();
    if (error) return error;
    gLinkLock = IOLockAlloc();
    if (!gLinkLock) return ENOMEM;
    error = publish(mac, platform);
    if (error) {
        IOLockFree(gLinkLock);
        gLinkLock = nullptr;
    }
    return error;
}

extern "C" void erhai_wifi_net_link(bool up, uint64_t bps) {
    const auto ifp = interface();
    if (!ifp) return;
    IOLockLock(gLinkLock);
    ifnet_set_baudrate(ifp, up ? bps : 0);
    if (up != authorized()) {
        if (!up) __atomic_store_n(&gAuthorized, false, __ATOMIC_RELEASE);
        ifnet_set_flags(ifp, up ? IFF_RUNNING : 0, IFF_RUNNING);
        if (up) __atomic_store_n(&gAuthorized, true, __ATOMIC_RELEASE);
        // ifnet_event notifies protocol listeners and updates DLIL's
        // interface generation, in addition to the userspace KEV.
        alignas(kern_event_msg) uint8_t bytes[KEV_MSG_HEADER_SIZE + sizeof(net_event_data)]{};
        auto *event = reinterpret_cast<kern_event_msg *>(bytes);
        event->total_size = sizeof(bytes);
        event->vendor_code = KEV_VENDOR_APPLE;
        event->kev_class = KEV_NETWORK_CLASS;
        event->kev_subclass = KEV_DL_SUBCLASS;
        event->event_code = up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF;
        auto *data = reinterpret_cast<net_event_data *>(bytes + KEV_MSG_HEADER_SIZE);
        data->if_family = IFNET_FAMILY_ETHERNET;
        data->if_unit = 0;
        memcpy(data->if_name, "en", 3);
        ifnet_event(ifp, event);
    }
    IOLockUnlock(gLinkLock);
}

extern "C" void erhai_wifi_net_input(const uint8_t *frame, uint32_t len) {
    const auto ifp = interface();
    if (!ifp || !authorized() || !(ifnet_flags(ifp) & IFF_UP)) return;
    // Limit the allocation to a single cluster. Two bytes of headroom
    // align the IP header to four bytes after the Ethernet header.
    constexpr unsigned pad = 2;
    unsigned chunks = 1;
    mbuf_t packet = nullptr;
    if (!frame || len < kHeader || len > SM8750_WIFI_NET_FRAME_MAX ||
        mbuf_allocpacket(MBUF_DONTWAIT, len + pad, &chunks, &packet) || !packet ||
        chunks != 1 || mbuf_next(packet) ||
        mbuf_setdata(packet, static_cast<uint8_t *>(mbuf_datastart(packet)) + pad, len) ||
        mbuf_pkthdr_setrcvif(packet, ifp)) {
        if (packet) mbuf_freem(packet);
        ifnet_stat_increment_in(ifp, 0, 0, 1);
        return;
    }
    memcpy(mbuf_data(packet), frame, len);
    mbuf_pkthdr_setlen(packet, len);
    bpf_tap_in(ifp, DLT_EN10MB, packet, nullptr, 0);
    mbuf_pkthdr_setheader(packet, mbuf_data(packet));
    mbuf_adj(packet, kHeader);
    ifnet_stat_increment_param stats{};
    stats.packets_in = 1;
    stats.bytes_in = len;
    // ifnet_input consumes the packet even on error.
    if (ifnet_input(ifp, packet, &stats)) ifnet_stat_increment_in(ifp, 0, 0, 1);
}

extern "C" int erhai_wifi_net_event(uint32_t code, const void *payload, uint32_t length) {
    if (!interface()) return ENXIO;
    if (!code || (length && !payload)) return EINVAL;
    if (length > kJoinResultBytes || (code == kAssocDone && length != kJoinResultBytes)) return EMSGSIZE;
    char name[IFNAMSIZ] = "en0";
    kev_msg msg{};
    msg.vendor_code = KEV_VENDOR_APPLE;
    msg.kev_class = KEV_IEEE80211_CLASS;
    msg.kev_subclass = 1;
    msg.event_code = code;
    msg.dv[0].data_ptr = name;
    msg.dv[0].data_length = sizeof(name);
    msg.dv[1].data_ptr = const_cast<void *>(payload);
    msg.dv[1].data_length = length;
    // The built-in 12377 event path allocates a cluster for the 24-byte
    // header, 16-byte ifname and full association result.
    return kev_post_msg(&msg);
}

// Called from the worker, never under an ioctl or radio lock. A successful
// SIOCSIFADDR callback also occurs for address removal and link-local setup.
// Only return a boolean. Do not store an address, a route, or network names.
extern "C" bool erhai_wifi_net_configured() {
    auto ifp = interface();
    if (!ifp || !authorized()) return false;
    ifaddr_t *items = nullptr;
    if (ifnet_get_address_list_family(ifp, &items, AF_INET) || !items) return false;
    bool found = false;
    for (unsigned i=0; items[i] && !found; ++i) {
        sockaddr address{};
        if (!ifaddr_address(items[i], &address, sizeof(address)) &&
            address.sa_family == AF_INET && address.sa_len >= 8) {
            const auto *p = reinterpret_cast<const uint8_t *>(address.sa_data + 2);
            found = p[0] && p[0] != 127 && p[0] < 224 && !(p[0]==169 && p[1]==254);
        }
    }
    ifnet_free_address_list(items);
    return found && authorized();
}

extern "C" uint32_t erhai_wifi_net_ipv4() {
    return __atomic_load_n(&gIPv4, __ATOMIC_RELAXED);
}

extern "C" uint32_t erhai_wifi_net_eperm() {
    return __atomic_load_n(&gEperm, __ATOMIC_RELAXED);
}
#endif
