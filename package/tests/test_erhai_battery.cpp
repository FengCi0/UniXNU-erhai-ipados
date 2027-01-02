// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host end-to-end replay test for ErhaiBattery.cpp + BatteryBattmgr.c +
// ChargeModel + UCSI 1.1 + OPLUS READ_PDOS + USBC_PAN on synthetic OPD2413
// PMIC GLINK traffic. Zero hardware or firmware access.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#define ERHAI_BATTERY_HOST 1
#define OSDeclareDefaultStructors(t)
#define OSDefineMetaClassAndStructors(t, s)
#define OSTypeAlloc(t) new t()
#define OSSafeReleaseNULL(p) do { if (p) (p)->release(); (p) = nullptr; } while (0)

struct OSSymbol {
    const char *name;
    static const OSSymbol *withCString(const char *s) { return new OSSymbol{s}; }
    void release() const { delete this; }
};
struct OSNumber {
    uint64_t raw;
    static OSNumber *withNumber(uint64_t n, unsigned bits) {
        assert(bits == 32);
        return new OSNumber{n};
    }
    void release() const { delete this; }
};
struct OSBoolean { bool value; };
static OSBoolean gYes{true}, gNo{false};
static auto *const kOSBooleanTrue = &gYes;
static auto *const kOSBooleanFalse = &gNo;

struct IOService {
    static IOService *getPlatform() { static IOService platform; return &platform; }
};
struct IOPMPowerSource : IOService {
    bool registered = false;
    int updates = 0;
    std::map<std::string, int32_t> numbers;
    std::map<std::string, bool> flags;
    bool init() { return true; }
    bool attach(IOService *s) { return s == getPlatform(); }
    void setPSProperty(const OSSymbol *key, OSNumber *v) { numbers[key->name] = int32_t(v->raw); }
    void setPSProperty(const OSSymbol *key, OSBoolean *v) {
        assert(v == kOSBooleanTrue || v == kOSBooleanFalse);
        flags[key->name] = v->value;
    }
    void setBatteryInstalled(bool b) { flags["BatteryInstalled"] = b; }
    void setIsCharging(bool b) { flags["IsCharging"] = b; }
    void setExternalConnected(bool b) { flags["ExternalConnected"] = b; }
    void setExternalChargeCapable(bool b) { flags["ExternalChargeCapable"] = b; }
    void setAtWarnLevel(bool b) { flags["AtWarnLevel"] = b; }
    void setAtCriticalLevel(bool b) { flags["AtCriticalLevel"] = b; }
    void setTimeRemaining(int n) { numbers["TimeRemaining"] = n; }
    void setCurrentCapacity(unsigned n) { numbers["CurrentCapacity"] = int(n); }
    void setMaxCapacity(unsigned n) { numbers["MaxCapacity"] = int(n); }
    void setVoltage(unsigned n) { numbers["Voltage"] = int(n); }
    void setAmperage(int n) { numbers["Amperage"] = n; }
    void updateStatus() { ++updates; }
    void registerService() {
        assert(!registered && updates == 1 && flags.at("BatteryInstalled"));
        assert(numbers.at("MaxCapacity") == 100 && numbers.at("CurrentCapacity") <= 100);
        registered = true;
    }
    virtual ~IOPMPowerSource() = default;
    void release() { delete this; }
};

#include "ErhaiBattery.cpp"
#include "PumpSession.h"

using namespace erhai_battery;

struct Sm8750AdspChannel {};
static Sm8750AdspChannel gPmic;

struct SetRecord {
    uint32_t opcode, property, value;
    uint64_t atMs;
    int32_t vbusUv, ibusUa, iclUa;
    uint32_t rdo;
};

struct Opd2413Sim {
    uint64_t now = 1000;
    int32_t usbConnMc = 34000;
    int32_t battConnMc = 32000;
    int32_t usbConnErr = 0;
    int32_t battConnErr = 0;
    int sendError = 0;

    // Simulated OPLUS ADSP battery & USB property tables.
    int32_t batt[128] = {};
    int32_t usb[128] = {};
    bool battInvalid[128] = {};
    bool usbInvalid[128] = {};
    uint32_t setResult = 0;
    bool dropSetNotify = false;
    bool dropUcsi = false;
    bool layoutObservedOplus = false;
    bool allowPumpWrites = false;
    uint32_t ppsVoltMv = 0;
    uint32_t ppsCurrMa = 0;
    uint32_t ppsEnabled = 0;

    // Simulated UCSI 1.1 PPM (exact OPD2413 bmOptionalFeatures = 0).
    enum class SourceKind { None, MacBook, OnePlus100W } source = SourceKind::MacBook;
    bool ucsiResetDone = false;
    uint64_t ucsiLastCmd = 0;
    uint32_t ucsiCci = 0;
    uint8_t ucsiMsgIn[16] = {};
    uint32_t ucsiRdo = 0;
    unsigned statusCalls = 0;
    bool simulateStall = false;
    int failToggle = -1;
    bool loseToggleAck = false;
    uint8_t bcStatus = 0;
    // A contract and successful SET replies do not establish current flow.
    // Model the two possible recoveries and a non-recovering source separately.
    enum class Fixed9Flow { Normal, AfterAicl, AfterRearm, Stuck, AiclRefused, AiclTimeout };
    Fixed9Flow flow = Fixed9Flow::Normal;
    uint64_t aiclAckDue = 0, aiclAckAt = 0;
    bool rearmOffSeen = false;

    // Exact OnePlus VCBAUACH 100 W PDO list captured on OPD2413 Rounds 09/10/11.
    static constexpr uint32_t kOnePlusPdos[6] = {
        0x0a01912cu, // Fixed 5 V / 3.0 A (USB comm bit 26 = 0)
        0x0002d12cu, // Fixed 9 V / 3.0 A
        0x0003c12cu, // Fixed 12 V / 3.0 A
        0x0004b12cu, // Fixed 15 V / 3.0 A
        0x00064145u, // Fixed 20 V / 3.25 A
        0xc1a4213cu, // PPS APDO 3.3..21 V / 3.0 A
    };

    // Counters and captured writes.
    unsigned totalSends = 0;
    unsigned panEnables = 0;
    unsigned panAcks = 0;
    unsigned setNotifySends = 0;
    unsigned readPdosSends = 0;
    std::vector<SetRecord> sets;

    Opd2413Sim() {
        batt[0] = 2;          // status: discharging
        batt[1] = 1;          // health: good
        batt[2] = 1;          // present
        batt[3] = 1;          // charge type
        batt[4] = 7420;       // 74.20 %
        batt[7] = 3980000;    // 3.98 V
        batt[9] = 1447000;    // discharging 1447 mA (discharge positive)
        batt[10] = 3000000;   // FCC 3.0 A
        batt[11] = 6000000;   // FCC max 6.0 A
        batt[12] = 3150;      // OPLUS temp: 31.50 C (Probe 12)
        batt[13] = 2;         // OPLUS tech: Li-ion (Probe 13)
        batt[14] = 8900000;   // charge counter 8900 mAh
        batt[15] = 42;        // cycles
        batt[16] = 12140000;  // design 12140 mAh
        batt[17] = 12000000;  // full 12000 mAh
        batt[19] = 3600;      // ttf
        batt[20] = 14400;     // tte
        batt[24] = 1;         // BATT_CHG_EN
        batt[30] = 1;         // OPLUS gauge auth
        batt[40] = 1;         // OPLUS gauge hmac
        setMacBook();
    }

    void setUnplugged() {
        source = SourceKind::None;
        statusCalls = 0;
        ucsiRdo = 0;
        usb[0] = 0;          // online
        usb[1] = 0;          // vbus
        usb[3] = 0;          // ibus
        usb[4] = 0;          // current max
        usb[5] = 0;          // icl
        usb[6] = 0;          // type
        usb[7] = 0;          // adapter
        usb[11] = 0;         // real type
        usb[21] = 0;         // cid
        batt[0] = 2;
        batt[9] = 2100000;   // discharging 2.1 A
    }

    void setMacBook() {
        source = SourceKind::MacBook;
        statusCalls = 0;
        ucsiRdo = 0;
        usb[0] = 1;
        usb[1] = 5123000;
        usb[3] = 1440000;
        usb[4] = 1500000;
        usb[5] = 1500000;
        usb[6] = 1;
        usb[7] = 1;          // SDP (computer port)
        usb[11] = 1;
        usb[21] = 1;
        batt[0] = 2;
        batt[9] = 1447000;   // net discharging under 14 W load on 7.2 W USB
    }

    void setOnePlus100W() {
        source = SourceKind::OnePlus100W;
        statusCalls = 0;
        ucsiRdo = 0x1304b12cu; // PDO #1: 5 V / 3 A initially
        usb[0] = 1;
        usb[1] = 5190000;      // 5.19 V initially
        usb[3] = 991000;       // 991 mA initially (exact OPD2413 boot capture)
        usb[4] = 3000000;
        usb[5] = 2000000;
        usb[6] = 4;
        usb[7] = 2;            // DCP (exact OPD2413 USB_ADAP_TYPE = 2)
        usb[11] = 8;           // PD_PPS (exact OPD2413 USB_REAL_TYPE = 8)
        usb[21] = 1;
        usb[36] = 3000;        // PPS grant 3 A (ignored since no pumps)
        batt[0] = 1;
        batt[9] = 1350000;     // still net discharging at 5 V
    }

    void setFixed9Replay(Fixed9Flow behavior) {
        setOnePlus100W();
        flow = behavior;
        batt[4] = 8200;
        batt[7] = 4160000;
        batt[11] = 4500000;
        batt[12] = 2800;
        batt[14] = 9840000;
        usb[26] = 0;
    }

    void deliverDelayedReply() {
        if (!aiclAckDue || now < aiclAckDue) return;
        aiclAckDue = 0;
        aiclAckAt = now;
        uint8_t rsp[PBM_REQUEST_BYTES] = {};
        pbat_put32(rsp, PBM_OWNER);
        pbat_put32(rsp + 4, PBM_TYPE_REQUEST);
        pbat_put32(rsp + 8, PBM_OP_USB_SET);
        pbat_put32(rsp + 12, PbmPropOplusRerunAicl);
        erhai_battery_receive(rsp, sizeof(rsp));
    }

    void pushPanNotify() {
        uint8_t msg[16] = {};
        pbat_put32(msg, USBC_PAN_OWNER);
        pbat_put32(msg + 4, 2u);
        pbat_put32(msg + 8, 0x16u);
        msg[12] = 0;
        erhai_battery_receive(msg, sizeof(msg));
    }

    void pushPbmNotify(uint32_t what) {
        uint8_t msg[16] = {};
        pbat_put32(msg, PBM_OWNER);
        pbat_put32(msg + 4, PBM_TYPE_NOTIFY);
        pbat_put32(msg + 8, PBM_OP_NOTIFY);
        pbat_put32(msg + 12, what);
        erhai_battery_receive(msg, sizeof(msg));
    }

    void checkSafetyAllowlist(uint32_t op, uint32_t prop) {
        // Hard safety invariant: OTG boost writes are ALWAYS forbidden; PPS pump
        // writes are only permitted when pumpMode > 0.
        if (op == PBM_OP_USB_SET) {
            assert(prop != PbmPropOplusOtgApEnable && prop != PbmPropOplusOtgSwitch &&
                   prop != PbmPropOplusOtgVbus && prop != PbmPropOplusOtgCurrent);
            if (!allowPumpWrites) {
                assert(prop != PbmPropOplusPpsVolt && prop != PbmPropOplusPpsCurr &&
                       prop != PbmPropOplusPpsMosCtrl && prop != PbmPropOplusPpsCpModeInit &&
                       prop != PbmPropOplusPpsEnable);
            }
        }
        if (op == PBM_OP_BATTERY_SET && !allowPumpWrites) {
            assert(prop != PbmPropOplusFastchgAllow);
        }
    }

    void recomputeElectrical() {
        if (source != SourceKind::OnePlus100W) return;
        const bool suspended = (usb[5] == 0);
        const bool chgOn = (batt[24] != 0);
        if (suspended) {
            usb[3] = 0;
            batt[0] = 2;
            batt[9] = 2800000;
            return;
        }
        if (simulateStall) {
            usb[3] = 0;
            batt[0] = 2;
            batt[9] = 3500000;
            return;
        }
        const int32_t effIcl = (usb[5] == -1) ? 3000000 : usb[5];
        if (usb[1] >= 8000000) {
            if (flow != Fixed9Flow::Normal) {
                usb[3] = 0;              // 9 V reached, no input current
                batt[0] = chgOn ? 1 : 2; // ADSP status can still say charging
                batt[9] = 3464000;       // the cell actually supplies 3.464 A
                return;
            }
            usb[3] = effIcl < 3000000 ? effIcl : 3000000;
            if (chgOn && usb[3] >= 1800000) {
                batt[0] = 1;
                batt[9] = -(usb[3] - 400000); // strong net charging!
            } else {
                batt[0] = chgOn ? 1 : 2;
                batt[9] = 1200000;
            }
        } else {
            usb[3] = effIcl < 991000 ? effIcl : 991000;
            batt[0] = chgOn ? 1 : 2;
            batt[9] = 1350000;
        }
    }

    void handleUcsiWrite(const uint8_t *data, uint32_t len) {
        assert(len == 64); // UCSI 1.1: 12 header + 48 buffer + 4 reserved
        const uint64_t cmd = uint64_t(pbat_le32(data + 20)) | (uint64_t(pbat_le32(data + 24)) << 32);
        ucsiLastCmd = cmd;
        const uint8_t op = uint8_t(cmd & 0xffu);
        memset(ucsiMsgIn, 0, sizeof(ucsiMsgIn));
        if (op == 0x01u) { // PPM_RESET
            ucsiResetDone = true;
            ucsiCci = 1u << 27; // RESET_COMPLETE
        } else if (op == 0x04u) { // ACK_CC_CI
            ucsiCci = 1u << 29; // ACK_COMPLETE
        } else if (op == 0x05u) { // SET_NOTIFICATION_ENABLE
            ucsiCci = 1u << 31; // COMMAND_COMPLETE
        } else if (op == 0x06u) { // GET_CAPABILITY
            ucsiMsgIn[4] = 1; // bNumConnectors = 1
            ucsiMsgIn[5] = 0; // bmOptionalFeatures = 0 (exact OPD2413!)
            ucsiMsgIn[6] = 0;
            ucsiCci = (1u << 31) | (16u << 8);
        } else if (op == 0x12u) { // GET_CONNECTOR_STATUS
            uint32_t flags = 0;
            if (source == SourceKind::MacBook) {
                flags = (1u << 19); // connected=1, sink=1 (bit 20=0), opmode=0 (non-PD)
            } else if (source == SourceKind::OnePlus100W) {
                // Exact OPD2413 Round 09/10/11 flags: 0x200b5a44 -> 0x200b0240!
                const uint16_t low = (statusCalls++ % 2 == 0) ? 0x5a44u : 0x0240u;
                flags = 0x200b0000u | low;
            }
            pbat_put32(ucsiMsgIn, flags);
            pbat_put32(ucsiMsgIn + 4, ucsiRdo);
            ucsiMsgIn[8] = bcStatus;
            ucsiCci = (1u << 31) | (9u << 8);
        } else {
            assert(false && "Unexpected UCSI command (GET_PDOS must not be sent when features=0)");
        }
        uint8_t ack[16] = {};
        pbat_put32(ack, SM8750_CONTRACT_OWNER);
        pbat_put32(ack + 4, 1u);
        pbat_put32(ack + 8, SM8750_CONTRACT_WRITE);
        pbat_put32(ack + 12, 0u);
        erhai_battery_receive(ack, sizeof(ack));
    }

    void handleUcsiRead() {
        uint8_t rsp[64] = {};
        pbat_put32(rsp, SM8750_CONTRACT_OWNER);
        pbat_put32(rsp + 4, 1u);
        pbat_put32(rsp + 8, SM8750_CONTRACT_READ);
        rsp[12] = 0x10; // UCSI 1.1 (0x0110)
        rsp[13] = 0x01;
        pbat_put32(rsp + 16, ucsiCci);
        pbat_put32(rsp + 20, uint32_t(ucsiLastCmd));
        pbat_put32(rsp + 24, uint32_t(ucsiLastCmd >> 32));
        memcpy(rsp + 28, ucsiMsgIn, 16);
        pbat_put32(rsp + 60, 0u);
        erhai_battery_receive(rsp, sizeof(rsp));
    }

    int onSend(const void *raw, uint32_t len) {
        if (sendError) return sendError;
        ++totalSends;
        const auto *data = static_cast<const uint8_t *>(raw);
        assert(len >= 12);
        const uint32_t owner = pbat_le32(data);
        const uint32_t type = pbat_le32(data + 4);
        const uint32_t op = pbat_le32(data + 8);

        if (owner == USBC_PAN_OWNER) {
            assert(len == 24 && type == 1u && op == 0x15u);
            const uint32_t sub = pbat_le32(data + 12);
            if (sub == 0x10u) ++panEnables;
            else if (sub == 0x11u) ++panAcks;
            else assert(false);
            uint8_t ack[16] = {};
            pbat_put32(ack, USBC_PAN_OWNER);
            pbat_put32(ack + 4, 1u);
            pbat_put32(ack + 8, 0x15u);
            erhai_battery_receive(ack, sizeof(ack));
            return 0;
        }

        if (owner == SM8750_CONTRACT_OWNER) {
            if (dropUcsi) return 0;
            if (op == SM8750_CONTRACT_READ) {
                assert(len == 12);
                handleUcsiRead();
            } else if (op == SM8750_CONTRACT_WRITE) {
                handleUcsiWrite(data, len);
            } else {
                assert(false);
            }
            return 0;
        }

        assert(owner == PBM_OWNER);
        if (op == PBM_OP_SET_NOTIFY) {
            assert(len == PBM_NOTIFY_REQUEST_BYTES && type == PBM_TYPE_NOTIFY);
            ++setNotifySends;
            if (!dropSetNotify) {
                uint8_t ack[24] = {};
                pbat_put32(ack, PBM_OWNER);
                pbat_put32(ack + 4, PBM_TYPE_REQUEST);
                pbat_put32(ack + 8, PBM_OP_SET_NOTIFY);
                erhai_battery_receive(ack, sizeof(ack));
            }
            return 0;
        }
        if (op == ERHAI_READ_PDOS) {
            assert(len == 16 && type == PBM_TYPE_REQUEST && pbat_le32(data + 12) == 512u);
            ++readPdosSends;
            uint8_t rsp[528] = {};
            pbat_put32(rsp, PBM_OWNER);
            pbat_put32(rsp + 4, PBM_TYPE_REQUEST);
            pbat_put32(rsp + 8, ERHAI_READ_PDOS);
            if (source == SourceKind::OnePlus100W) {
                // Real OPD2413 firmware reports size=512 with 6 real PDOs + zero padding!
                pbat_put32(rsp + 12, 3000u); // pps imax
                pbat_put32(rsp + 16, 21000u); // pps vmax
                for (unsigned i = 0; i < 6; ++i) pbat_put32(rsp + 20 + 4 * i, kOnePlusPdos[i]);
                pbat_put32(rsp + 524, 512u);
            } else {
                pbat_put32(rsp + 524, 8u);
            }
            erhai_battery_receive(rsp, sizeof(rsp));
            return 0;
        }
        assert(len == PBM_REQUEST_BYTES && type == PBM_TYPE_REQUEST);
        const uint32_t prop = pbat_le32(data + 16);
        const uint32_t val = pbat_le32(data + 20);
        uint8_t rsp[24] = {};
        pbat_put32(rsp, PBM_OWNER);
        pbat_put32(rsp + 4, PBM_TYPE_REQUEST);
        pbat_put32(rsp + 8, op);
        pbat_put32(rsp + 12, prop);
        if (op == PBM_OP_BATTERY_GET) {
            assert(prop < 128);
            if (prop == 13) layoutObservedOplus = true;
            if (battInvalid[prop]) {
                pbat_put32(rsp + 20, 5u);
            } else {
                pbat_put32(rsp + 16, uint32_t(batt[prop]));
                pbat_put32(rsp + 20, 0u);
            }
        } else if (op == PBM_OP_USB_GET) {
            assert(prop < 128);
            if (usbInvalid[prop]) {
                pbat_put32(rsp + 20, 5u);
            } else {
                pbat_put32(rsp + 16, uint32_t(usb[prop]));
                pbat_put32(rsp + 20, 0u);
            }
        } else if (op == PBM_OP_BATTERY_SET || op == PBM_OP_USB_SET) {
            assert(layoutObservedOplus && "No vendor write allowed before runtime OPLUS probe!");
            checkSafetyAllowlist(op, prop);
            sets.push_back({op, prop, val, now, usb[1], usb[3], usb[5], ucsiRdo});
            if (aiclAckAt && op == PBM_OP_BATTERY_SET && prop == PbmPropOplusChargeEnable &&
                failToggle == int(val)) {
                if (!loseToggleAck) {
                    pbat_put32(rsp + 20, 5u);
                    erhai_battery_receive(rsp, sizeof(rsp));
                }
                return 0;
            }
            const bool aicl9 = op == PBM_OP_USB_SET && prop == PbmPropOplusRerunAicl &&
                               usb[1] >= 8000000;
            if (aicl9) {
                assert(val == 0);
                if (flow == Fixed9Flow::AiclTimeout) return 0;
                if (flow == Fixed9Flow::AiclRefused) {
                    pbat_put32(rsp + 20, 5u);
                    erhai_battery_receive(rsp, sizeof(rsp));
                    return 0;
                }
                if (flow == Fixed9Flow::Stuck || flow == Fixed9Flow::AfterRearm) {
                    // Separate submission from success so the 8 s clock must start at ACK.
                    assert(!aiclAckDue && !aiclAckAt);
                    aiclAckDue = now + 1250;
                    return 0;
                }
                if (!setResult) {
                    aiclAckAt = now;
                    if (flow == Fixed9Flow::AfterAicl) flow = Fixed9Flow::Normal;
                }
            }
            pbat_put32(rsp + 16, val);
            pbat_put32(rsp + 20, setResult);
            if (!setResult) {
                if (op == PBM_OP_BATTERY_SET) {
                    if (prop == PbmPropOplusChargeEnable) {
                        batt[24] = int32_t(val);
                        if (val == 1 && simulateStall) simulateStall = false;
                        if (flow == Fixed9Flow::AfterRearm && aiclAckAt && usb[1] >= 8000000) {
                            if (!val) rearmOffSeen = true;
                            else if (rearmOffSeen) flow = Fixed9Flow::Normal;
                        }
                    } else if (prop == PbmPropChargeControlLimit) {
                        batt[10] = int32_t(val);
                    } else if (prop == PbmPropOplusSetPdo && source == SourceKind::OnePlus100W) {
                        if (val == 9000u) {
                            usb[1] = 9020000;
                            ucsiRdo = 0x2304b12cu; // PDO #2 (9 V / 3 A)
                        } else if (val == 5000u) {
                            usb[1] = 5150000;
                            ucsiRdo = 0x1304b12cu; // PDO #1 (5 V / 3 A)
                        }
                    }
                } else if (op == PBM_OP_USB_SET) {
                    if (prop == PbmPropUsbInputLimit) {
                        usb[5] = int32_t(val);
                    } else if (prop == PbmPropOplusPpsVolt) {
                        ppsVoltMv = val;
                        usb[1] = int32_t(val) * 1000;
                    } else if (prop == PbmPropOplusPpsCurr) {
                        ppsCurrMa = val;
                    } else if (prop == PbmPropOplusPpsEnable) {
                        ppsEnabled = val;
                        if (!val) {
                            ppsVoltMv = ppsCurrMa = 0;
                            usb[1] = 5150000;
                            ucsiRdo = 0x1304b12cu;
                        }
                    }
                }
                recomputeElectrical();
            }
        } else {
            assert(false);
        }
        erhai_battery_receive(rsp, sizeof(rsp));
        return 0;
    }
};

static Opd2413Sim *gSim = nullptr;

extern "C" int sm8750_thermal_connector(const char *name, int32_t *mc, uint64_t *at) {
    assert(gSim != nullptr);
    assert(!strcmp(name, "usb-connector") || !strcmp(name, "battery-connector"));
    if (!strcmp(name, "usb-connector")) {
        if (gSim->usbConnErr) return gSim->usbConnErr;
        *mc = gSim->usbConnMc;
    } else {
        if (gSim->battConnErr) return gSim->battConnErr;
        *mc = gSim->battConnMc;
    }
    *at = gSim->now - 50;
    return 0;
}

extern "C" int sm8750_adsp_send(Sm8750AdspChannel *ch, const void *data, uint32_t n) {
    assert(ch == &gPmic && gSim != nullptr);
    return gSim->onSend(data, n);
}

struct Harness {
    Opd2413Sim sim;
    Sm8750AdspHealth health{};
    Reader reader{};

    explicit Harness(bool enableControl = true, uint32_t maxInputUA = kDefaultMaxInputUA, uint32_t pumpMode = 0u) {
        gSim = &sim;
        sim.allowPumpWrites = (pumpMode > 0u);
        inbox.clear();
        published = {};
        pumpLink = {};
        hostPumpClockMs = 0;
        __atomic_store_n(&linkUp, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&lost, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&linkEpoch, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&stopRequested, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&shutdownSafe, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&sequence, 0u, __ATOMIC_RELEASE);
        health.version = SM8750_ADSP_HEALTH_VERSION;
        health.dsp_up = 1;
        health.link_generation = 1;
        health.charger_generation = 1;
        health.charger_pd = kPdUp;
        reader.init(&gPmic, enableControl, maxInputUA, pumpMode);
        erhai_battery_link(1);
    }

    ~Harness() {
        OSSafeReleaseNULL(reader.service);
        gSim = nullptr;
    }

    unsigned tick(uint64_t dt = 20) {
        sim.now += dt;
        sim.deliverDelayedReply();
        const unsigned wait = reader.step(sim.now, health);
        record(reader.report);
        return wait;
    }

    void runMs(uint64_t durationMs, uint64_t dt = 20) {
        const uint64_t end = sim.now + durationMs;
        while (sim.now < end) {
            const unsigned w = tick(dt);
            if (!w) break;
        }
    }

    bool hasSet(uint32_t op, uint32_t prop, uint32_t val) const {
        for (const auto &s : sim.sets)
            if (s.opcode == op && s.property == prop && s.value == val) return true;
        return false;
    }

    int findSet(uint32_t op, uint32_t prop, uint32_t val, size_t start = 0) const {
        for (size_t i = start; i < sim.sets.size(); ++i)
            if (sim.sets[i].opcode == op && sim.sets[i].property == prop && sim.sets[i].value == val)
                return int(i);
        return -1;
    }

    unsigned countSet(uint32_t op, uint32_t prop, uint32_t val, size_t start = 0) const {
        unsigned n = 0;
        for (size_t i = start; i < sim.sets.size(); ++i) {
            const auto &s = sim.sets[i];
            if (s.opcode == op && s.property == prop && s.value == val) ++n;
        }
        return n;
    }

    void checkChargeField(const char *name, int value) const {
        char buf[1024];
        const int n = erhai_charge_snapshot(buf, sizeof(buf));
        assert(n > 0 && size_t(n) == strlen(buf));
        const std::string line(buf, strcspn(buf, "\n"));
        assert(line.starts_with("[charge] "));
        const std::string key = std::string(" ") + name + "=";
        const auto pos = line.find(key);
        assert(pos != std::string::npos && line.find(key, pos + 1) == std::string::npos);
        const auto from = pos + key.size();
        assert(line.substr(from, line.find(' ', from) - from) == std::to_string(value));
    }

    void checkRecovery(int attempts, int rearms) const {
        checkChargeField("aicl9", attempts);
        checkChargeField("rearm9", rearms);
    }
};

static void testOplusReadPdosTrimming() {
    uint8_t msg[528] = {};
    uint32_t out[7] = {};
    pbat_put32(msg, PBM_OWNER);
    pbat_put32(msg + 4, PBM_TYPE_REQUEST);
    pbat_put32(msg + 8, ERHAI_READ_PDOS);
    for (unsigned i = 0; i < 6; ++i) pbat_put32(msg + 20 + 4 * i, Opd2413Sim::kOnePlusPdos[i]);
    pbat_put32(msg + 524, 512u); // exact OPD2413 zero-padded 512-byte buffer size
    assert(erhai_source_pdos(msg, sizeof(msg), out) == 6);
    for (unsigned i = 0; i < 6; ++i) assert(out[i] == Opd2413Sim::kOnePlusPdos[i]);
    // Interior zero hole must still be rejected.
    pbat_put32(msg + 28, 0u);
    assert(erhai_source_pdos(msg, sizeof(msg), out) == 0);
    puts("PASS OPD2413 512-byte zero-padded ERHAI_READ_PDOS trimming & hole rejection");
}

static void testMacBookBootAndDataPreserve() {
    Harness h;
    h.runMs(8000, 25);

    assert(h.sim.panEnables == 1);
    assert(h.sim.setNotifySends == 1);
    assert(h.reader.battery.enabled == 1);
    assert(h.reader.battery.layout == PbmLayoutOplus && !h.reader.battery.layout_assumed);
    assert(h.reader.service && h.reader.service->registered);
    assert(h.reader.report.stage == 3 && h.reader.report.error == 0);
    assert(erhai_battery_external() == 1);
    assert(erhai_battery_data_allowed() == 1);
    assert(h.reader.service->flags.at("ExternalConnected"));
    assert(h.reader.service->flags.at("ExternalChargeCapable"));
    assert(!h.reader.service->flags.at("IsCharging")); // net discharging on MacBook 5 V

    // ChargeCell initialized cleanly on OPLUS firmware; AICL rerun on non-PD MacBook;
    // zero 9 V PDO or ICL overrides on MacBook USB-C.
    assert(h.hasSet(PBM_OP_BATTERY_SET, PbmPropFloatVoltage, 4490));
    assert(h.hasSet(PBM_OP_BATTERY_SET, PbmPropOplusSetFull, 0));
    assert(h.hasSet(PBM_OP_BATTERY_SET, PbmPropOplusChargeEnable, 1));
    assert(h.hasSet(PBM_OP_USB_SET, PbmPropOplusRerunAicl, 0));
    assert(!h.hasSet(PBM_OP_BATTERY_SET, PbmPropOplusSetPdo, 9000));
    assert(h.reader.report.path == uint8_t(erhaipower::Supply::Base));
    assert(h.reader.report.ucsiInit == 1 && h.reader.report.ucsiStatus == 1 && h.reader.report.ucsiPd == 0);

    // Verify [battery], [charge], [ucsi] snapshot formatting & truncation bounds.
    char buf[1024];
    const int nb = erhai_battery_snapshot(buf, sizeof(buf));
    assert(nb > 0 && size_t(nb) == strlen(buf));
    assert(strstr(buf, "[battery] stage=3 ready=1 pct=74 mv=3980 ma=-1447 temp=3150 usb=1 charging=0 full=0 "));
    assert(strstr(buf, "vbus_mv=5123 ibus_ma=1440 in_mw=7377 max_ma=1500 icl_ma=1500 adapter=1 real=1 enabled=1 health=1\n"));
    for (int i = 1; i <= nb; ++i) {
        memset(buf, 'z', sizeof(buf));
        assert(!erhai_battery_snapshot(buf, unsigned(i)) && buf[0] == 0 && buf[i] == 'z');
    }
    const int nc = erhai_charge_snapshot(buf, sizeof(buf));
    assert(nc > 0 && size_t(nc) == strlen(buf));
    assert(strstr(buf, "[charge] ctrl=1 stop=0 hot=0 data_off=0 layout=1 notify=1 "));
    assert(strstr(buf, "[ucsi] init=1 valid=0 status=1 conn=1 sink=1 pd=0 "));
    h.checkChargeField("chg_type", 1);
    h.checkChargeField("usb_type", 1);
    h.checkChargeField("fast_type", 0);
    h.checkChargeField("fcc_now", h.sim.batt[10] / 1000);
    h.checkRecovery(0, 0);
    for (int i = 1; i <= nc; ++i) {
        memset(buf, 'z', sizeof(buf));
        assert(!erhai_charge_snapshot(buf, unsigned(i)) && buf[0] == 0 && buf[i] == 'z');
    }
    puts("PASS MacBook USB-C boot: OPLUS probe, USBC_PAN, ChargeCell, data preserved, snapshots");
}

static void testWallChargerFixed9VAndNetCharging() {
    Harness h;
    h.runMs(6000, 25);
    assert(erhai_battery_data_allowed() == 1);

    // Unplug MacBook.
    h.sim.setUnplugged();
    h.sim.pushPanNotify();
    h.runMs(5000, 25);
    assert(erhai_battery_external() == 0);
    assert(erhai_battery_data_allowed() == 0);
    assert(!h.reader.service->flags.at("ExternalConnected"));

    // Plug in OnePlus 100 W wall charger (adapter=2, real=8, 0x200b5a44 -> 0x200b0240, 6 PDOs).
    const size_t setBase = h.sim.sets.size();
    h.sim.setOnePlus100W();
    h.sim.pushPanNotify();
    h.runMs(12000, 25);

    assert(h.sim.panAcks >= 2);
    assert(h.sim.readPdosSends >= 1);
    assert(erhai_battery_external() == 1);
    assert(erhai_battery_data_allowed() == 0); // dedicated charger, PDO[0] bit 26 == 0
    assert(h.reader.report.ucsiValid == 1);
    assert(h.reader.report.ucsiPd == 1);
    assert(h.reader.report.ucsiOrigin == SM8750_CONTRACT_PDO_FIRMWARE);
    assert(h.reader.report.ucsiPdos == 6);
    assert(h.reader.report.ucsiPdo[0] == 0x0a01912cu && h.reader.report.ucsiPdo[1] == 0x0002d12cu);

    // Verify safe Fixed 9 V sequencing: standby ICL (500 mA) BEFORE Pdo=9000,
    // followed by raised FCC (6000 mA from ChargeEnvelope, capped at fccMaxUA) and 2000 mA ICL once VBUS >= 7.5 V.
    const int idxStandby = h.findSet(PBM_OP_USB_SET, PbmPropUsbInputLimit, 500000u, setBase);
    const int idxPdo9 = h.findSet(PBM_OP_BATTERY_SET, PbmPropOplusSetPdo, 9000u, setBase);
    const int idxIcl2A = h.findSet(PBM_OP_USB_SET, PbmPropUsbInputLimit, 2000000u, setBase);
    const int idxFcc6A = h.findSet(PBM_OP_BATTERY_SET, PbmPropChargeControlLimit, 6000000u, setBase);
    assert(idxStandby >= 0 && idxPdo9 > idxStandby && idxIcl2A > idxPdo9 && idxFcc6A > idxPdo9);

    assert(h.reader.report.path == uint8_t(erhaipower::Supply::Fixed9));
    assert(h.reader.report.pdoSet == 9000 && h.reader.report.iclSet == 2000 && h.reader.report.fccSet == 6000);
    assert(h.reader.report.input.vbus == 9020 && h.reader.report.input.ibus == 2000);
    assert(h.reader.report.input.mw == 18040);
    assert(h.reader.report.ma == 1600 && h.reader.report.charging == 1);
    assert(h.reader.service->flags.at("IsCharging"));
    assert(h.reader.service->numbers.at("ErhaiInputVoltageMV") == 9020);
    assert(h.reader.service->numbers.at("ErhaiInputPowerMW") == 18040);

    // Run past 90 seconds continuously to verify zero dropout / zero spurious resets.
    h.runMs(90000, 100);
    assert(h.reader.report.path == uint8_t(erhaipower::Supply::Fixed9));
    assert(h.reader.report.charging == 1 && h.reader.report.input.vbus == 9020 && h.reader.report.input.ibus == 2000);
    h.checkRecovery(0, 0);
    assert(h.findSet(PBM_OP_USB_SET, PbmPropOplusRerunAicl, 0, size_t(idxPdo9)) == -1);
    puts("PASS OnePlus 100 W wall charger: UCSI 0x0240 commit, 6 PDOs, 9V/2A net charging sustained >90 s");
}

static void testAdspStallRearmRecovery() {
    Harness h;
    h.sim.setOnePlus100W();
    h.runMs(12000, 25);
    assert(h.reader.report.path == uint8_t(erhaipower::Supply::Fixed9) && h.reader.report.charging == 1);

    // Simulate ADSP charger firmware stalling at 0 mA for > 60 s.
    const size_t beforeSets = h.sim.sets.size();
    h.sim.simulateStall = true;
    h.sim.recomputeElectrical();
    h.runMs(75000, 50);

    assert(h.reader.report.rearms >= 1);
    const int offIdx = h.findSet(PBM_OP_BATTERY_SET, PbmPropOplusChargeEnable, 0u, beforeSets);
    assert(offIdx >= 0);
    const int onIdx = h.findSet(PBM_OP_BATTERY_SET, PbmPropOplusChargeEnable, 1u, size_t(offIdx) + 1);
    assert(onIdx > offIdx);
    assert(h.reader.report.charging == 1 && h.reader.report.input.ibus == 2000);
    puts("PASS ADSP stall recovery: ChgEn 0 -> 1 re-arm restores charging after 60 s stall");
}

using Fixed9Flow = Opd2413Sim::Fixed9Flow;

// Replay the transition observed on the tablet. Count the actual packets
// starting at the fixed PDO request, excluding normal startup cell writes.
static size_t waitForAicl9(Harness &h, Fixed9Flow flow) {
    h.sim.setFixed9Replay(flow);
    const uint64_t end = h.sim.now + 35000;
    int request = -1, attempt = -1;
    while (h.sim.now < end && attempt < 0) {
        assert(h.tick(10));
        request = h.findSet(PBM_OP_BATTERY_SET, PbmPropOplusSetPdo, 9000);
        if (request >= 0)
            attempt = h.findSet(PBM_OP_USB_SET, PbmPropOplusRerunAicl, 0, size_t(request));
    }
    assert(request >= 0 && attempt > request);
    const int raised = h.findSet(PBM_OP_USB_SET, PbmPropUsbInputLimit, 2000000, size_t(request));
    assert(raised > request && raised < attempt);
    const auto &a = h.sim.sets[size_t(attempt)];
    assert(a.atMs > h.sim.sets[size_t(raised)].atMs);
    assert(a.vbusUv == 9020000 && a.ibusUa == 0 && a.iclUa == 2000000 && a.rdo == 0x2304b12cu);
    const Report &r = h.reader.report;
    assert(r.ucsiValid && r.ucsiPd && r.ucsiSink && r.ucsiObj == 2 && r.ucsiMv == 9000);
    assert(r.input.status == 1 && r.input.enabled == 1 && r.input.limit == 2000);
    assert(r.input.ibus == 0 && r.input.mw == 0 && r.ma == -3464 && !r.charging);
    assert(!h.reader.service->flags.at("IsCharging"));
    assert(h.findSet(PBM_OP_BATTERY_SET, PbmPropOplusChargeEnable, 0, size_t(raised)) < 0);
    h.checkChargeField("chg_type", 1);
    h.checkChargeField("usb_type", 4);
    h.checkChargeField("fast_type", 0);
    h.checkChargeField("fcc_now", 4500);
    return size_t(attempt);
}

static void testFixed9AiclRestoresInput() {
    Harness h;
    const size_t at = waitForAicl9(h, Fixed9Flow::AfterAicl);
    h.runMs(120000, 20);
    assert(h.sim.aiclAckAt != 0);
    assert(h.countSet(PBM_OP_USB_SET, PbmPropOplusRerunAicl, 0, at) == 1);
    assert(!h.countSet(PBM_OP_BATTERY_SET, PbmPropOplusChargeEnable, 0, at));
    assert(!h.countSet(PBM_OP_BATTERY_SET, PbmPropOplusChargeEnable, 1, at));
    assert(h.reader.report.input.ibus == 2000 && h.reader.report.charging && h.reader.report.ma > 0);
    h.checkRecovery(1, 0);
    puts("PASS Fixed9 zero IBUS: AICL restored input, no charge-enable cycle");
}

static void testFixed9OneRearm(Fixed9Flow flow) {
    Harness h;
    const size_t at = waitForAicl9(h, flow);
    const uint64_t submitted = h.sim.sets[at].atMs;
    h.runMs(1400, 10);
    const uint64_t ack = h.sim.aiclAckAt;
    assert(ack == submitted + 1250 && !h.reader.report.setsFail);
    // A burst of real battery-status notifications must not age the timer.
    for (unsigned i = 0; i < 8; ++i) {
        h.sim.pushPbmNotify(0x80);
        h.runMs(800, 10);
    }
    while (h.sim.now + 10 < ack + 8000) assert(h.tick(10));
    assert(!h.countSet(PBM_OP_BATTERY_SET, PbmPropOplusChargeEnable, 0, at));
    h.checkRecovery(1, 0);
    int off = -1;
    while (off < 0 && h.sim.now < ack + 22000) {
        assert(h.tick(10));
        off = h.findSet(PBM_OP_BATTERY_SET, PbmPropOplusChargeEnable, 0, at);
    }
    assert(off > int(at));
    const uint64_t cut = h.sim.sets[size_t(off)].atMs;
    assert(cut >= ack + 8000);
    assert(h.sim.batt[24] == 0 && h.sim.usb[3] == 0);
    const uint64_t supervision = h.reader.model.cell.nextSample;
    const auto cycles = h.reader.report.cycles;
    h.runMs(120000, 20);
    const int on = h.findSet(PBM_OP_BATTERY_SET, PbmPropOplusChargeEnable, 1, size_t(off) + 1);
    assert(on > off);
    const uint64_t restored = h.sim.sets[size_t(on)].atMs;
    assert(restored > cut && restored >= supervision && restored <= cut + 10000);
    assert(h.reader.report.cycles > cycles && h.sim.batt[24] == 1);
    assert(h.countSet(PBM_OP_USB_SET, PbmPropOplusRerunAicl, 0, at) == 1);
    assert(h.countSet(PBM_OP_BATTERY_SET, PbmPropOplusChargeEnable, 0, at) == 1);
    assert(h.countSet(PBM_OP_BATTERY_SET, PbmPropOplusChargeEnable, 1, at) == 1);
    h.checkRecovery(1, 1);
    if (flow == Fixed9Flow::AfterRearm) {
        assert(h.sim.rearmOffSeen && h.reader.report.input.ibus == 2000);
        assert(h.reader.report.charging && h.reader.report.ma > 0);
    } else {
        assert(flow == Fixed9Flow::Stuck);
        assert(!h.reader.report.charging && h.reader.report.ma == -3464);
        assert(h.reader.report.input.status == 1 && h.reader.report.input.ibus == 0);
    }
    printf("PASS Fixed9 %s: ACK to off %llu ms, off to on %llu ms, no repeat over 120 s\n",
           flow == Fixed9Flow::Stuck ? "permanent zero" : "input restored on re-arm",
           static_cast<unsigned long long>(cut - ack), static_cast<unsigned long long>(restored - cut));
}

static void testFixed9AiclFailed(Fixed9Flow flow) {
    Harness h;
    const size_t at = waitForAicl9(h, flow);
    h.runMs(120000, 20);
    assert(h.reader.report.setsFail > 0 && !h.sim.aiclAckAt);
    assert(h.countSet(PBM_OP_USB_SET, PbmPropOplusRerunAicl, 0, at) == 1);
    assert(!h.countSet(PBM_OP_BATTERY_SET, PbmPropOplusChargeEnable, 0, at));
    assert(!h.countSet(PBM_OP_BATTERY_SET, PbmPropOplusChargeEnable, 1, at));
    assert(h.reader.report.input.ibus == 0 && !h.reader.report.charging);
    h.checkRecovery(1, 0);
    puts(flow == Fixed9Flow::AiclTimeout ? "PASS Fixed9 missing ACK: no retry or re-arm" :
                                         "PASS Fixed9 refused ACK: no retry or re-arm");
}

static void testFixed9RecoveryGuards() {
    enum class Condition { Unplug, Stop, Warm, NtcFailed, InvalidRdo };
    for (auto condition : {Condition::Unplug, Condition::Stop, Condition::Warm,
                           Condition::NtcFailed, Condition::InvalidRdo}) {
        Harness h;
        const size_t at = waitForAicl9(h, Fixed9Flow::Stuck);
        h.runMs(1600, 10);
        assert(h.sim.aiclAckAt);
        switch (condition) {
        case Condition::Unplug: h.sim.setUnplugged(); h.sim.pushPanNotify(); break;
        case Condition::Stop: erhai_battery_prepare_shutdown(); break;
        case Condition::Warm: h.sim.usbConnMc = 66000; break;
        case Condition::NtcFailed: h.sim.battConnErr = -1; break;
        case Condition::InvalidRdo: h.sim.ucsiRdo = 0; h.sim.pushPanNotify(); break;
        }
        h.sim.pushPbmNotify(0x80);
        h.runMs(24000, 10);
        assert(h.countSet(PBM_OP_USB_SET, PbmPropOplusRerunAicl, 0, at) == 1);
        if (condition == Condition::Unplug) {
            // Ordinary offline release may update the cell's enable.
            assert(!h.reader.report.usb);
            h.checkChargeField("rearm9", 0);
        } else {
            assert(!h.countSet(PBM_OP_BATTERY_SET, PbmPropOplusChargeEnable, 0, at));
            if (condition == Condition::Stop) {
                assert(h.reader.report.stopping && h.reader.report.input.vbus == 5150);
            } else if (condition == Condition::Warm) {
                assert(h.reader.report.iclSet == 1500 && h.reader.report.input.limit == 1500);
            } else if (condition == Condition::InvalidRdo) {
                assert(!h.reader.report.ucsiValid);
            }
            h.checkChargeField("rearm9", 0);
        }
    }
    puts("PASS Fixed9 re-arm cancelled by detach, shutdown, warm connector, missing NTC or invalid contract");
}

static void testFixed9FailureBoundaries() {
    for (int fail : {0, 1}) for (bool loss : {false, true}) {
        Harness h;
        h.sim.failToggle = fail;
        h.sim.loseToggleAck = loss;
        h.sim.bcStatus = 1;
        const size_t at = waitForAicl9(h, Fixed9Flow::Stuck);
        h.runMs(120000, 10);
        h.checkRecovery(1, 1);
        assert(h.countSet(PBM_OP_USB_SET, PbmPropOplusRerunAicl, 0, at) == 1);
        assert(h.countSet(PBM_OP_BATTERY_SET, PbmPropOplusChargeEnable, 0, at) == 1);
        assert(h.countSet(PBM_OP_BATTERY_SET, PbmPropOplusChargeEnable, 1, at) == unsigned(fail));
        h.checkChargeField(fail ? "on9_rc" : "off9_rc", loss ? -60 : 5);
    }
    for (uint8_t bc : {2, 3, 5}) {
        Harness h;
        h.sim.bcStatus = bc;
        h.sim.setFixed9Replay(Fixed9Flow::Stuck);
        h.runMs(95000, 10);
        h.checkRecovery(0, 0);
        h.checkChargeField("bc_raw", bc);
        assert(!h.reader.report.rearms);
    }
    puts("PASS no replay after ambiguous ChgEn ACKs; no stall override on slow or limited supply");
}

static void testFixed9DetectionGuards() {
    // The same raw status and a discharging cell do not prove input starvation.
    // First qualify a working link, then vary one condition before losing input.
    enum class Condition { Computer, MissingUsbNtc, InvalidRdo, PositiveInput };
    for (auto condition : {Condition::Computer, Condition::MissingUsbNtc,
                           Condition::InvalidRdo, Condition::PositiveInput}) {
        Harness h;
        if (condition != Condition::Computer) h.sim.setFixed9Replay(Fixed9Flow::Normal);
        h.runMs(14000, 10);
        if (condition == Condition::Computer) {
            assert(erhai_battery_data_allowed() == 1);
            // An ordinary 5 V AICL action at enumeration is a separate path.
            assert(h.hasSet(PBM_OP_USB_SET, PbmPropOplusRerunAicl, 0));
        } else {
            assert(h.reader.report.ucsiValid && h.reader.report.ucsiObj == 2);
            assert(h.reader.report.charging && h.reader.report.input.ibus == 2000);
        }
        if (condition == Condition::MissingUsbNtc) h.sim.usbConnErr = -1;
        if (condition == Condition::InvalidRdo) {
            h.sim.ucsiRdo = 0;
            h.sim.pushPanNotify();
            h.runMs(7000, 10);
            assert(!h.reader.report.ucsiValid);
        }
        const size_t start = h.sim.sets.size();
        h.sim.usb[3] = condition == Condition::PositiveInput ? 500000 : 0;
        h.sim.batt[0] = 1;
        h.sim.batt[9] = 1200000;
        h.sim.pushPbmNotify(0x80);
        h.runMs(24000, 10);
        h.checkRecovery(0, 0);
        assert(!h.countSet(PBM_OP_USB_SET, PbmPropOplusRerunAicl, 0, start));
        assert(!h.countSet(PBM_OP_BATTERY_SET, PbmPropOplusChargeEnable, 0, start));
        if (condition == Condition::Computer) {
            assert(h.sim.sets.size() == start && erhai_battery_data_allowed() == 1);
        }
        if (condition == Condition::PositiveInput) {
            assert(h.reader.report.input.ibus == 500 && h.reader.report.ma < 0 && !h.reader.report.charging);
        }
    }
    puts("PASS Fixed9 no extra action on data port, missing NTC, invalid contract or positive input");
}

static void testConnectorThermalDeratingAndHotCutoff() {
    Harness h;
    h.sim.setOnePlus100W();
    // Warm USB connector (66 C >= 65 C) caps Fixed 9 V entry to 1.5 A (13.5 W).
    h.sim.usbConnMc = 66000;
    h.runMs(12000, 25);
    assert(h.reader.report.path == uint8_t(erhaipower::Supply::Fixed9));
    assert(h.reader.report.iclSet == 1500);
    assert(h.reader.report.input.ibus == 1500);

    // Over-temperature connector (81 C >= 80 C) latches hot cutoff & suspends buck input.
    const size_t hotBase = h.sim.sets.size();
    h.sim.usbConnMc = 81000;
    h.runMs(8000, 25);
    assert(h.reader.report.connHot == 1);
    assert(h.reader.report.path == uint8_t(erhaipower::Supply::Base));
    assert(h.hasSet(PBM_OP_USB_SET, PbmPropUsbInputLimit, 0u));
    assert(h.reader.report.input.ibus == 0 && h.reader.report.charging == 0);

    // Hysteresis: stays latched at 75 C (> 70 C cool threshold).
    h.sim.usbConnMc = 75000;
    h.runMs(6000, 25);
    assert(h.reader.report.connHot == 1 && h.reader.report.input.ibus == 0);

    // Once both connectors cool <= 70 C, releases input suspension (0xffffffff) and resumes 9 V / 2 A.
    h.sim.usbConnMc = 40000;
    h.sim.battConnMc = 38000;
    h.runMs(16000, 25);
    assert(h.reader.report.connHot == 0);
    assert(h.findSet(PBM_OP_USB_SET, PbmPropUsbInputLimit, 0xffffffffu, hotBase) >= 0);
    assert(h.reader.report.path == uint8_t(erhaipower::Supply::Fixed9));
    assert(h.reader.report.iclSet == 2000 && h.reader.report.charging == 1);
    puts("PASS Connector NTC warm 1.5 A derating, 80 C hot cutoff + suspend, 70 C hysteresis recovery");
}

static void testShutdownRollback9VTo5V() {
    Harness h;
    h.sim.setOnePlus100W();
    h.runMs(12000, 25);
    assert(h.reader.report.path == uint8_t(erhaipower::Supply::Fixed9));
    assert(h.reader.report.input.vbus == 9020);
    assert(__atomic_load_n(&shutdownSafe, __ATOMIC_ACQUIRE) == 0);

    const size_t shutBase = h.sim.sets.size();
    const uint64_t t0 = h.sim.now;
    erhai_battery_prepare_shutdown();
    unsigned wait = 15;
    while (!__atomic_load_n(&shutdownSafe, __ATOMIC_ACQUIRE) && h.sim.now - t0 < 2000) {
        wait = h.tick(wait);
        assert(wait > 0);
    }
    const uint64_t elapsed = h.sim.now - t0;
    assert(__atomic_load_n(&shutdownSafe, __ATOMIC_ACQUIRE) == 1);
    assert(elapsed < 1500);
    assert(h.findSet(PBM_OP_USB_SET, PbmPropUsbInputLimit, 500000u, shutBase) >= 0);
    assert(h.findSet(PBM_OP_BATTERY_SET, PbmPropOplusSetPdo, 5000u, shutBase) >= 0);
    assert(h.findSet(PBM_OP_USB_SET, PbmPropUsbInputLimit, 2000000u, shutBase) >= 0);
    assert(h.reader.report.input.vbus == 5150);
    printf("PASS Shutdown rollback 9 V -> 5 V completed in %llu ms (< 1500 ms bound)\n",
           static_cast<unsigned long long>(elapsed));
}

static void testKillSwitchAndCustomCap() {
    {
        Harness ro(/*enableControl=*/false);
        ro.sim.setOnePlus100W();
        ro.runMs(10000, 25);
        assert(ro.reader.report.stage == 3 && ro.reader.report.ctrlEnabled == 0);
        assert(ro.reader.report.ucsiValid == 1 && ro.reader.report.ucsiPdos == 6);
        assert(ro.sim.sets.empty() && ro.reader.report.setsOk == 0 && ro.reader.report.setsFail == 0);
    }
    {
        Harness capped(/*enableControl=*/true, /*maxInputUA=*/1800000u);
        capped.sim.setOnePlus100W();
        capped.runMs(12000, 25);
        assert(capped.reader.report.path == uint8_t(erhaipower::Supply::Fixed9));
        assert(capped.reader.report.iclSet == 1800);
    }
    {
        Harness opt3a(/*enableControl=*/true, /*maxInputUA=*/3000000u);
        opt3a.sim.setOnePlus100W();
        opt3a.runMs(12000, 25);
        assert(opt3a.reader.report.path == uint8_t(erhaipower::Supply::Fixed9));
        assert(opt3a.reader.report.iclSet == 3000);
    }
    puts("PASS erhai-charge=0 read-only kill-switch and erhai-charge-max-ma (1.8 A / 3.0 A opt-in)");
}

static void testFaultsQuietRelinkAndMalformedFrames() {
    Harness h;
    h.sim.setOnePlus100W();
    h.runMs(12000, 25);
    assert(h.reader.report.path == uint8_t(erhaipower::Supply::Fixed9));

    // Malformed / short / wrong-owner / oversized frames are safely ignored.
    uint8_t junk[600] = {};
    erhai_battery_receive(nullptr, 24);
    erhai_battery_receive(junk, 0);
    erhai_battery_receive(junk, 11);
    erhai_battery_receive(junk, sizeof(junk));
    pbat_put32(junk, 0xdeadbeefu);
    erhai_battery_receive(junk, 24);

    // Quiet mode suspends service cleanly and resumes without corrupting charging.
    h.health.quiet = 1;
    assert(h.tick(25) == 250);
    assert(h.reader.report.stage == 2 && h.reader.report.error == -16);
    assert(!h.reader.service->flags.at("TelemetryValid"));
    h.health.quiet = 0;
    h.runMs(6000, 25);
    assert(h.reader.report.stage == 3 && h.reader.report.path == uint8_t(erhaipower::Supply::Fixed9));

    // Link drop + reconnect (transportReset) and charger PD generation restart (firmwareReset).
    erhai_battery_link(0);
    assert(h.tick(25) == 250);
    assert(erhai_battery_external() == -1 && erhai_battery_data_allowed() == 0);
    erhai_battery_link(1);
    h.health.charger_generation = 2;
    h.runMs(12000, 25);
    assert(h.reader.report.stage == 3 && h.reader.report.path == uint8_t(erhaipower::Supply::Fixed9));

    // UCSI transport timeout -> quarantine -> 30 s exponential-backoff relink recovery.
    h.sim.dropUcsi = true;
    h.sim.pushPanNotify();
    h.runMs(3000, 50);
    assert(h.reader.report.ucsiQuar == 1 && h.reader.report.ucsiTimeouts >= 1);
    h.sim.dropUcsi = false;
    h.runMs(35000, 100);
    assert(h.reader.report.ucsiQuar == 0 && h.reader.report.ucsiRelinks >= 1 && h.reader.report.ucsiValid == 1);

    // ADSP fatal crash terminates worker loop safely and marks shutdownSafe.
    h.health.fatal = 1;
    assert(h.tick(25) == 0);
    assert(h.reader.report.stage == -3 && __atomic_load_n(&shutdownSafe, __ATOMIC_ACQUIRE) == 1);
    puts("PASS Malformed frames, quiet pause/wake, link/ADSP reset, UCSI quarantine relink, ADSP fatal");
}

static void testPumpLinkPpsAndSupervoocEndToEnd() {
    using namespace erhaipower;
    using namespace erhaipump;

    // Hard allowlist checks: OTG levers are NEVER allowed even when pumpMode > 0,
    // and PPS levers are forbidden when pumpMode == 0.
    assert(!leverAllowed(OtgAp, true) && !leverAllowed(OtgSwitch, true) &&
           !leverAllowed(OtgMa, true) && !leverAllowed(OtgVbus, true));
    assert(!leverAllowed(PpsEn, false) && !leverAllowed(PpsMv, false) &&
           !leverAllowed(PpsMa, false) && !leverAllowed(FastAllow, false) &&
           !leverAllowed(CpInit, false) && !leverAllowed(Mos, false));
    assert(leverAllowed(PpsEn, true) && leverAllowed(PpsMv, true) &&
           leverAllowed(PpsMa, true) && leverAllowed(FastAllow, true) &&
           leverAllowed(CpInit, true) && leverAllowed(Mos, true));

    struct Sc8547aChip {
        uint8_t r[0x40] = {};
        int vbusMv = 5150, vbatMv = 3850, ibusMa = 0, tdieDc = 300;
        void initV5RealSilicon(bool secondary) {
            // Exact OPD2413 v5 live silicon readback:
            // main=36bf0100501b2004e0100000045003020060
            // sub =36bf0100501b2001e0100000005003020060
            memset(r, 0, sizeof(r));
            r[0x00] = 0x36; r[0x01] = 0xbf; r[0x02] = 0x01; r[0x03] = 0x00;
            r[0x04] = 0x50; r[0x05] = 0x1b; r[0x06] = 0x20; r[0x07] = secondary ? 0x01 : 0x04;
            r[0x08] = 0xe0; r[0x09] = 0x10; r[0x0c] = secondary ? 0x00 : 0x04;
            r[0x0d] = 0x50; r[0x0e] = 0x03; r[0x10] = 0x02; r[0x11] = 0x00;
            r[0x36] = 0x67; r[0x3a] = 0x60;
        }
        bool on() const { return (r[sc8547a::kChgCtrl] & sc8547a::kChgEn) != 0; }
        void encodeAdc(const sc8547a::Adc &a, int value) {
            const uint32_t raw = value > 0 ? uint32_t((uint64_t(value) * a.den) / a.num) : 0u;
            r[a.reg] = uint8_t((raw >> 8) & a.highMask);
            r[a.reg + 1] = uint8_t(raw & 0xffu);
        }
        void refreshAdc() {
            r[sc8547a::kConverterStatus] = on() ? sc8547a::kSwitching : 0x20u;
            encodeAdc(sc8547a::kVbus, vbusMv);
            encodeAdc(sc8547a::kVbat, vbatMv);
            const uint32_t vsysRaw = uint32_t(((vbatMv + 40) * 100) / 125);
            r[sc8547a::kVsys] = uint8_t((vsysRaw >> 8) & 0xffu);
            r[sc8547a::kVsys + 1] = uint8_t(vsysRaw & 0xffu);
            encodeAdc(sc8547a::kIbus, on() ? ibusMa : 0);
            encodeAdc(sc8547a::kTdie, tdieDc);
        }
    };

    struct PumpCouple {
        Harness *h = nullptr;
        Sc8547aChip chips[2]{};
        bool dpdmPump = false;
        unsigned dpdmRoutes = 0;
        unsigned wakeCount = 0;
        uint32_t rng = 0x24926u;
        PumpStatus status{};
        Session *session = nullptr;
        uint64_t nextStepAt = 0;
        bool stepDue = true;

        static void onWake(void *ctx) {
            auto *self = static_cast<PumpCouple *>(ctx);
            ++self->wakeCount;
            self->stepDue = true;
        }

        Hardware hw() {
            return {this,
                [](void *ctx, unsigned chip, uint8_t reg, uint8_t *val) {
                    auto *self = static_cast<PumpCouple *>(ctx);
                    auto &c = self->chips[chip & 1u];
                    c.refreshAdc();
                    *val = reg < sizeof(c.r) ? c.r[reg] : 0u;
                    return 0;
                },
                [](void *ctx, unsigned chip, uint8_t reg, uint8_t val) {
                    auto *self = static_cast<PumpCouple *>(ctx);
                    auto &c = self->chips[chip & 1u];
                    if (reg == sc8547a::kChgCtrl && (val & sc8547a::kRegReset)) {
                        c.initV5RealSilicon((chip & 1u) != 0);
                        return 0;
                    }
                    if (reg < sizeof(c.r)) c.r[reg] = val;
                    return 0;
                },
                [](void *ctx, unsigned chip, uint8_t reg, uint16_t *val) {
                    auto *self = static_cast<PumpCouple *>(ctx);
                    auto &c = self->chips[chip & 1u];
                    c.refreshAdc();
                    const uint8_t lo = reg < sizeof(c.r) ? c.r[reg] : 0u;
                    const uint8_t hi = (reg + 1u) < sizeof(c.r) ? c.r[reg + 1u] : 0u;
                    *val = uint16_t(lo | (uint16_t(hi) << 8));
                    return 0;
                },
                [](void *ctx, unsigned chip, uint8_t reg, uint16_t val) {
                    auto *self = static_cast<PumpCouple *>(ctx);
                    auto &c = self->chips[chip & 1u];
                    if (reg < sizeof(c.r)) c.r[reg] = uint8_t(val & 0xffu);
                    if (reg + 1u < sizeof(c.r)) c.r[reg + 1u] = uint8_t(val >> 8);
                    return 0;
                },
                [](void *ctx, bool pump) {
                    auto *self = static_cast<PumpCouple *>(ctx);
                    self->dpdmPump = pump;
                    ++self->dpdmRoutes;
                    return 0;
                },
                [](void *ctx, unsigned which, int *mc) {
                    auto *self = static_cast<PumpCouple *>(ctx);
                    *mc = which == 0 ? self->h->sim.battConnMc : self->h->sim.usbConnMc;
                    return 0;
                },
                [](void *ctx) { return static_cast<PumpCouple *>(ctx)->h->sim.now; },
                [](void *ctx) {
                    auto *self = static_cast<PumpCouple *>(ctx);
                    self->rng = self->rng * 1664525u + 1013904223u;
                    return uint16_t(self->rng >> 16);
                }};
        }

        void start(Harness &harness, bool irq, bool sw) {
            h = &harness;
            chips[0].initV5RealSilicon(false);
            chips[1].initV5RealSilicon(true);
            session = new Session(hw(), {4850000u, 4500000u});
            const bool ready = session->probe(irq, sw);
            assert(ready == (irq && sw));
            status = session->step(Input{}).status;
            status.ready = ready;
            assert(status.ppsReady);
            assert(erhai_power_pump_attach(onWake, this));
            PumpFeed feed{};
            erhai_power_pump_sync(&status, true, &feed);
            stepDue = true;
        }

        ~PumpCouple() {
            erhai_power_pump_detach();
            delete session;
        }

        void stepPump() {
            PumpFeed feed{};
            erhai_power_pump_sync(&status, false, &feed);
            if (!stepDue && (!nextStepAt || h->sim.now < nextStepAt)) return;
            Input in{};
            in.want = feed.want;
            in.gauge = {feed.gaugeKnown, feed.soc, feed.temp, feed.mv, feed.ma, feed.gaugeAgeMs};
            const Output out = session->step(in);
            status = out.status;
            stepDue = false;
            nextStepAt = out.nextMs == Session::kIdle ? 0ULL : h->sim.now + out.nextMs;
            erhai_power_pump_sync(&status, out.recheck, &feed);
            const uint32_t totIbus = (chips[0].on() ? uint32_t(chips[0].ibusMa) : 0u) +
                                     (chips[1].on() ? uint32_t(chips[1].ibusMa) : 0u);
            const PumpPower p = {
                status.delivering ? uint32_t(chips[0].vbusMv) : 0u,
                status.delivering ? totIbus : 0u,
                status.delivering ? session->adapterWatts() : 0u,
            };
            erhai_power_pump_power(&p);
        }

        void advance(uint64_t durationMs, uint64_t dt = 5) {
            const uint64_t end = h->sim.now + durationMs;
            while (h->sim.now < end) {
                if (h->sim.ppsEnabled && h->sim.ppsVoltMv > 0) {
                    chips[0].vbusMv = chips[1].vbusMv = int(h->sim.ppsVoltMv);
                    const int split = chips[1].on() ? int(h->sim.ppsCurrMa / 2) : int(h->sim.ppsCurrMa);
                    chips[0].ibusMa = chips[0].on() ? split : 0;
                    chips[1].ibusMa = chips[1].on() ? split : 0;
                }
                const unsigned wait = h->tick(dt);
                stepPump();
                if (!wait) break;
            }
        }

        // VOOCPHY frame helper matching PumpSession.h / tests/session.cpp.
        static uint8_t svoocRx(uint8_t mesg) { return uint8_t((0x04u << 5) | ((mesg & 0xfu) << 1)); }
        static unsigned logicalWord(uint16_t word) {
            const unsigned field = (unsigned(word & 3u) << 8) | (word >> 8);
            unsigned v = 0;
            for (unsigned k = 0; k < 10; ++k) v |= ((field >> (9 - k)) & 1u) << k;
            return v;
        }
        static unsigned txData(uint16_t word) { return logicalWord(word) >> 3; }
        static unsigned txMsb(uint16_t word) {
            unsigned v = 0;
            for (unsigned k = 0; k < 7; ++k) v |= ((txData(word) >> k) & 1u) << (6 - k);
            return v;
        }
        static uint16_t challengeCode(unsigned id, unsigned tmp) {
            static const int idL[7] = {6, 4, -1, 0, -1, -1, 2}, idH[7] = {-1, -1, 6, -1, 0, 4, -1};
            static const int tmpL[7] = {3, -1, 5, -1, -1, 1, -1}, tmpH[7] = {-1, 5, -1, 1, 2, -1, 3};
            unsigned l = 0, h = 0;
            for (unsigned k = 0; k < 7; ++k) {
                if (idL[k] >= 0) l |= ((id >> k) & 1u) << idL[k];
                if (idH[k] >= 0) h |= ((id >> k) & 1u) << idH[k];
                if (tmpL[k] >= 0) l |= ((tmp >> k) & 1u) << tmpL[k];
                if (tmpH[k] >= 0) h |= ((tmp >> k) & 1u) << tmpH[k];
            }
            return uint16_t((h << 9) | (l << 1));
        }
        uint16_t sendVoocFrame(uint8_t rxByte) {
            chips[0].r[0x2e] = rxByte;
            chips[0].r[0x2f] = 0x02u;
            if (session->irq(h->sim.now)) {
                stepDue = true;
                stepPump();
            }
            const uint16_t reply = uint16_t(chips[0].r[0x2c] | (uint16_t(chips[0].r[0x2d]) << 8));
            advance(20, 5);
            return reply;
        }
        void flowVooc(uint64_t ms) {
            for (uint64_t t = 0; t < ms; t += 50) {
                chips[0].r[0x2e] = svoocRx(1); // GetBattVol
                chips[0].r[0x2f] = 0x02u;
                if (session->irq(h->sim.now)) {
                    stepDue = true;
                    stepPump();
                }
                advance(50, 5);
            }
        }
    };

    // 1. PPS-only mode (erhai-pump=1): NO D+/D- switch, NO IRQ, real USB36=3250 mA + PDO6=c1a4213c.
    {
        Harness h(/*enableControl=*/true, kDefaultMaxInputUA, /*pumpMode=*/1u);
        h.sim.setOnePlus100W();
        h.sim.batt[4] = 3500;       // 35% SOC
        h.sim.batt[7] = 3850000;    // 3.85 V cell
        h.sim.batt[12] = 2900;      // 29.0 C
        h.sim.usb[36] = 3250;       // exact measured OPD2413 USB prop 36
        PumpCouple pc;
        pc.start(h, /*irq=*/false, /*sw=*/false);
        pc.advance(12000, 5);

        assert(h.reader.model.supply.path == Supply::Pps);
        assert(pc.status.delivering && pc.chips[0].on());
        assert(pc.dpdmRoutes == 0 && !pc.dpdmPump);
        assert(h.hasSet(PBM_OP_USB_SET, PbmPropOplusPpsEnable, 1u));
        assert(h.sim.ppsVoltMv >= 7500 && h.sim.ppsVoltMv <= 10500);
        assert(h.sim.ppsCurrMa > 0 && h.sim.ppsCurrMa <= 3000);
        assert(h.reader.report.input.mw >= 20000);

        // Clean shutdown rollback: turns off SC8547A, reverts PPS, drops to 5 V.
        const size_t shutBase = h.sim.sets.size();
        erhai_battery_prepare_shutdown();
        for (unsigned i = 0; i < 1200 && !__atomic_load_n(&shutdownSafe, __ATOMIC_ACQUIRE); ++i)
            pc.advance(5, 5);
        assert(__atomic_load_n(&shutdownSafe, __ATOMIC_ACQUIRE) == 1);
        assert(!pc.chips[0].on() && !pc.chips[1].on());
        assert(h.findSet(PBM_OP_USB_SET, PbmPropOplusPpsEnable, 0u, shutBase) >= 0);
        assert(pc.dpdmRoutes == 0);
        puts("PASS End-to-end PumpLink PPS 2:1 (pumpMode=1, USB36=3250, 0 D+/D- writes, clean shutdown)");
    }

    // 2. Full mode (erhai-pump=2): SUPERVOOC 67 W dual SC8547A + WCD939x D+/D- + clean shutdown.
    {
        Harness h(/*enableControl=*/true, kDefaultMaxInputUA, /*pumpMode=*/2u);
        h.sim.setOnePlus100W();
        h.sim.batt[4] = 3500;       // 35% SOC (full 67 W OPD2413 envelope)
        h.sim.batt[7] = 3850000;
        h.sim.batt[12] = 2900;
        h.sim.usb[36] = 3250;
        PumpCouple pc;
        pc.start(h, /*irq=*/true, /*sw=*/true);

        // Wait until ChargeModel opens SUPERVOOC and Session routes D+/D- to pump and arms PHY.
        for (unsigned i = 0; i < 1000 && !pc.dpdmPump; ++i) pc.advance(5, 5);
        assert(pc.dpdmPump && h.reader.model.supply.path == Supply::Pump);
        pc.advance(20, 5);

        // Full SUPERVOOC handshake for OnePlus 100 W adapter (model 0x6c -> OPD2413 67 W code 61).
        assert(pc.sendVoocFrame(0xa8) == 0x3002);
        const unsigned id = PumpCouple::txData(pc.sendVoocFrame(PumpCouple::svoocRx(0x0c))); // Ident
        const unsigned tmp = PumpCouple::txData(pc.sendVoocFrame(PumpCouple::svoocRx(0)));
        const uint16_t code = PumpCouple::challengeCode(id, tmp);
        for (int shift = 12; shift >= 0; shift -= 4)
            pc.sendVoocFrame(PumpCouple::svoocRx(uint8_t((code >> shift) & 0xfu)));
        pc.sendVoocFrame(PumpCouple::svoocRx(5));     // TellModel
        pc.sendVoocFrame(PumpCouple::svoocRx(0x6u));
        pc.sendVoocFrame(PumpCouple::svoocRx(0xcu));
        pc.flowVooc(300);
        assert(pc.status.responded && pc.status.delivering && pc.session->model() == 0x6c);

        // Curve negotiation -> buck ICL=0 ack -> AskFastchg -> IsVbusOk -> AskCurrent (code 61 = 6.1 A / 67 W) -> dual pumps ON!
        pc.sendVoocFrame(PumpCouple::svoocRx(0x0d));  // AskBatModel
        for (int i = 0; i < 6; ++i) pc.sendVoocFrame(PumpCouple::svoocRx(0));
        pc.flowVooc(600);
        assert((PumpCouple::txData(pc.sendVoocFrame(PumpCouple::svoocRx(4))) & 1u) != 0); // AskFastchg
        pc.chips[0].vbusMv = pc.chips[1].vbusMv = 2 * pc.chips[0].vbatMv + 150;
        pc.chips[0].ibusMa = pc.chips[1].ibusMa = 3000;
        pc.sendVoocFrame(PumpCouple::svoocRx(2));     // IsVbusOk -> primary CHG_EN=1
        assert(pc.chips[0].on());
        assert(PumpCouple::txMsb(pc.sendVoocFrame(PumpCouple::svoocRx(3))) == 61u); // AskCurrent -> 6.1 A / 67 W
        pc.flowVooc(800);
        assert(pc.chips[1].on()); // secondary SC8547A engaged!
        assert(h.reader.report.input.mw >= 45000);

        // Clean shutdown rollback restores WCD939x D+/D- to SoC and turns off both pumps.
        erhai_battery_prepare_shutdown();
        for (unsigned i = 0; i < 1200 && !__atomic_load_n(&shutdownSafe, __ATOMIC_ACQUIRE); ++i)
            pc.advance(5, 5);
        assert(__atomic_load_n(&shutdownSafe, __ATOMIC_ACQUIRE) == 1);
        assert(!pc.dpdmPump && !pc.chips[0].on() && !pc.chips[1].on());
        puts("PASS End-to-end PumpLink SUPERVOOC 67 W (dual SC8547A + WCD939x D+/D- + code 61 + clean SoC restore)");
    }

    // 3. MacBook USB-C (SDP computer port) under pumpMode=2: NEVER opens pump or touches D+/D-.
    {
        Harness h(/*enableControl=*/true, kDefaultMaxInputUA, /*pumpMode=*/2u);
        h.sim.setMacBook();
        PumpCouple pc;
        pc.start(h, /*irq=*/true, /*sw=*/true);
        pc.advance(10000, 10);
        assert(!h.reader.model.pumpWant.session);
        assert(!pc.dpdmPump && pc.dpdmRoutes == 0);
        assert(!pc.chips[0].on() && !pc.chips[1].on());
        assert(h.reader.report.chargeOnly == false);
        puts("PASS PumpLink MacBook isolation (SDP computer port, pumpMode=2, 0 D+/D- touches)");
    }
}

int main() {
    testOplusReadPdosTrimming();
    testMacBookBootAndDataPreserve();
    testWallChargerFixed9VAndNetCharging();
    testAdspStallRearmRecovery();
    testFixed9AiclRestoresInput();
    testFixed9OneRearm(Fixed9Flow::AfterRearm);
    testFixed9OneRearm(Fixed9Flow::Stuck);
    testFixed9AiclFailed(Fixed9Flow::AiclRefused);
    testFixed9AiclFailed(Fixed9Flow::AiclTimeout);
    testFixed9RecoveryGuards();
    testFixed9FailureBoundaries();
    testFixed9DetectionGuards();
    testConnectorThermalDeratingAndHotCutoff();
    testShutdownRollback9VTo5V();
    testKillSwitchAndCustomCap();
    testFaultsQuietRelinkAndMalformedFrames();
    testPumpLinkPpsAndSupervoocEndToEnd();
    puts("ALL ERHAI BATTERY + CHARGING TESTS PASSED");
    return 0;
}
