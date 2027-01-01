// SPDX-License-Identifier: BSD-2-Clause-Patent
// Serialized, transport-independent UCSI and OPLUS source-list exchange.
// No MMIO or channel registration. This owner must run on the PMIC worker,
// never on the GLINK thread. A PPM reset is not a passive battery query.
// Do not bind to a live channel without exclusive ownership of the PPM.
#pragma once
#include "BatteryWire.h"
#include "ErhaiChargeInput.h"

namespace erhai_input {
class PortContract {
public:
    struct BuckReport {
        uint32_t pdo[7],count,rdo,flags,residual,bc,generation,seq;
        uint64_t at;
    };
private:
    BuckReport buck{};
    // Distinguish the PPM's change generation from a verified, continuous
    // attachment. Only the fixed observer may bridge a negotiation event.
    struct {
        BuckReport anchor{};
        uint32_t rawGeneration=0;
        uint64_t last=0, hintAt=0;
        bool enabled=false, parked=false, switching=false, hinted=false;
    } fixed;
    uint32_t buckSeq=0, initialGeneration=0;
    bool buckOnly=false, buckCandidate=false, initialStatus=false;
    Sm8750ChargeContract port{};
    uint64_t epoch=0, sent=0, changeAt=0, resetSent=0;
    bool pendingList=false, haveList=false, online=false, changing=false, statusOnly=false;
    uint32_t listGeneration=0;
    bool observeOnly=false;
    bool recordChanges=false, discardAck=false, conflictAcked=false;
    uint32_t verifyHint=0;
    bool drainNeeded=false, draining=false, drainWindow=false;
    uint64_t drainAt=0;
    Connector previousBattery{}, previousUsb{};
    uint32_t previousGeneration=0;
    int previousType=-1,previousSubtype=-1;
    uint64_t resetAt=0;
    bool settled=false;
    static bool near(const Connector &a,const Connector &b) {
        // Conservative admission filter, independent of thermal trip values.
        // An unchanged cached sensor is not a second observation.
        const auto diff=int64_t(a.mc)-b.mc;
        return diff>=-5000 && diff<=5000;
    }
    void clearReadings(uint64_t at=0) {
        previousBattery={}; previousUsb={}; settled=false;
        previousType=previousSubtype=-1;
        resetAt=at;
    }
    int quarantine(int cause=SM8750_CONTRACT_FRAME,unsigned layer=0) {
        buck={};buckCandidate=initialStatus=false;
        discardAck=conflictAcked=false;
        pendingList=haveList=changing=drainNeeded=draining=drainWindow=false;
        clearReadings();
        if (cause==SM8750_CONTRACT_TIMEOUT) {
            port.timeout_layer=uint8_t(layer);
            sm8750_contract_timeout(&port,0);
        } else sm8750_contract_fail(&port,cause,1);
        return -1;
    }
    // The worker can receive a late reply before calling next() again.
    // Apply the same deadlines at both boundaries. Neither a new notification
    // nor repeated connector changes may keep the status exchange alive.
    bool expired(uint64_t now) {
        auto due=[now](uint64_t start,unsigned ms){return now<start || now-start>=ms;};
        unsigned layer=0;
        if (fixed.hinted && due(fixed.hintAt,5000)) layer=3;
        else if (pendingList && due(sent,1000)) layer=1;
        else if (port.in_flight && due(port.sent_ms,1500)) layer=1;
        else if (port.stage==Sm8750ContractReset && port.resets && due(resetSent,10000)) layer=4;
        else if ((port.notify_pending && due(port.notify_ms,5000)) ||
                 (drainWindow && due(drainAt,5000)) ||
                 (changing && due(changeAt,5000))) layer=3;
        else if (port.wire==2 && port.stage!=Sm8750ContractReset &&
                 port.stage!=Sm8750ContractClearReset && due(port.command_ms,5000)) layer=2;
        if (!layer) return false;
        quarantine(SM8750_CONTRACT_TIMEOUT,layer);
        return true;
    }
    bool verifyStage() const {
        return port.stage==Sm8750ContractVerify && !port.wire && !port.in_flight &&
               port.stage_connected && port.stage_sink && port.stage_pd &&
               port.pdo_fallback && !(port.features&16u);
    }
    // A delayed ACK/command completion notification is only a hint. A
    // physical CCI read must prove the mailbox idle before continuing.
    static bool completionOnly(const uint8_t *p) {
        const uint32_t cci=pbat_le32(p+12);
        const auto n=(cci>>8)&255u;
        return cci==(1u<<29) ||
               ((cci&~0xff00u)==(1u<<31) && (!n || (n>=9 && n<=16)));
    }
    // Notifications do not contain a trustworthy contract. The caller
    // also witnesses cable/PMIC/USB generations while the observer rests.
    int fixedHint(uint32_t cci,uint64_t now) {
        const auto kind=cci&~2u;
        if ((kind && kind!=(1u<<29) && kind!=(1u<<31) && kind!=0x80000900u) ||
            now<fixed.last || fixed.rawGeneration!=port.generation)
            return quarantine(SM8750_CONTRACT_CHANGED);
        if (!fixed.hinted) {fixed.hinted=true;fixed.hintAt=now;}
        buck={};
        ++port.notifies;
        return 1;
    }
    bool fixedSource(const Sm8750ContractDecoded &d) const {
        if (!fixed.enabled) return true;
        if (d.protocol!=SM8750_CONTRACT_FIXED || d.object!=1 || d.mv!=5000)
            return false;
        if (!buckSeq) return true;
        const auto &a=fixed.anchor;
        if (!a.seq || a.count!=port.stage_pdos || a.rdo!=port.stage_rdo) return false;
        for (unsigned i=0;i<a.count;i++) if (a.pdo[i]!=port.stage_pdo[i]) return false;
        return true;
    }
    // UCSI 1.1 observation only. A well-formed but conflicting status
    // still needs an ACK. Never route it through Commit or repeat its GET.
    static bool pdSink(uint32_t flags) {
        const unsigned role=flags>>16;
        return !(flags&(1u<<15)) && (role&31u)==11u && !(role&0x1fe0u) && (role>>13)<=1;
    }
    // Reject unsupported or malformed unselected source objects too.
    // Object numbers are never sorted, compacted or inferred from a label.
    static bool buckList(const uint32_t *objects,unsigned count) {
        unsigned previous=0;
        bool programmable=false;
        for (unsigned i=0;i<count;++i) {
            const uint32_t object=objects[i];
            if (!(object>>30)) {
                const auto mv=((object>>10)&1023u)*50u, ma=(object&1023u)*10u;
                if (programmable || mv<=previous || mv>21000 || ma<100 || ma>5000) return false;
                previous=mv;
            } else if ((object>>28)==0xcu) {
                const auto lo=(object>>8)&255u, hi=(object>>17)&255u, units=object&127u;
                if (lo<30 || hi>210 || hi<lo || units<10 || units>100) return false;
                programmable=true;
            } else return false;
        }
        return count && !(objects[0]&(1u<<26)) && erhaipower::fixedPdo(objects[0],5000);
    }
    // Only a separate, non-authorizing observation can retain historical
    // change bits. The live mask is the one ACKed by the PPM in this epoch.
    bool prepareBuck(uint32_t flags,uint32_t rdo,uint32_t cci,uint8_t last) {
        const auto prior=port.stage_flags;
        const auto residual=flags&0xffffu;
        const auto enabled=uint32_t(port.enabled>>16);
        Sm8750ContractDecoded decoded{};
        if (!initialStatus || !haveList || port.cap_connectors!=1 || (port.features&16u) ||
            port.generation!=initialGeneration || port.generation!=listGeneration ||
            port.connector_event || cci!=0x80000900u || port.stage_status_bytes!=9 ||
            (prior>>16)!=0x200bu || (flags>>16)!=(prior>>16) || rdo!=port.stage_rdo ||
            (last&0xfcu) || last!=port.stage_status_raw[8] ||
            !(enabled&(1u<<9)) || (enabled&(1u<<6)) ||
            (residual&~0x0240u) || (residual&~prior) || (residual&enabled) ||
            !sm8750_contract_decode(port.stage_pdo,port.stage_pdos,rdo,&decoded) ||
            !fixedSource(decoded)) return false;
        buck={};
        buck.count=port.stage_pdos;
        for (unsigned i=0;i<buck.count;i++) buck.pdo[i]=port.stage_pdo[i];
        buck.rdo=rdo; buck.flags=flags; buck.residual=residual;
        buck.bc=last; buck.generation=port.generation;
        return true;
    }
    int verifyCompletion(const uint8_t *data,unsigned bytes,uint32_t cci,uint64_t now) {
        const auto length=(cci>>8)&255u;
        if (bytes!=64 || port.version!=0x110 || data[12]!=0x10 || data[13]!=1 ||
            pbat_le32(data+60) || port.wire!=2 || port.command!=0x10012 ||
            (cci&~0x8000ff02u) || length<9 || length>16 || length!=port.stage_status_bytes ||
            (verifyHint && verifyHint!=cci) ||
            !port.stage_pdos || (haveList && port.generation!=listGeneration))
            return quarantine(SM8750_CONTRACT_FRAME);
        verifyHint=0;
        const uint32_t flags=pbat_le32(data+28), rdo=pbat_le32(data+32);
        if (!pdSink(flags) || !pdSink(port.stage_flags) || (port.stage_pdo[0]&(1u<<26)))
            return quarantine(SM8750_CONTRACT_CHANGED);
        const bool connector=(cci&2u)!=0;
        if (buckOnly) {
            buckCandidate=prepareBuck(flags,rdo,cci,data[36]);
        } else if (!connector && !(flags&0xffffu) && (flags>>16)==(port.stage_flags>>16) &&
            rdo==port.stage_rdo) return 0; // leave the valid fast path to the shared codec

        clearReadings(now);
        // A successful observation did not change the physical attachment.
        // Route it to Idle via the real ACK, never to the shared Commit.
        sm8750_contract_invalidate(&port,buckCandidate?SM8750_CONTRACT_OK:SM8750_CONTRACT_CHANGED,
                                   buckCandidate?0:1);
        port.updated_ms=0;
        port.status_flags=port.status_change=port.status_bytes=port.pdo_origin=0;
        port.connected=port.sink=port.pd=0;
        port.stage_flags=port.stage_change=port.stage_rdo=port.stage_status_bytes=0;
        port.stage_connected=port.stage_sink=port.stage_pd=port.stage_pdos=0;
        sm8750_contract_zero(port.status_raw,sizeof(port.status_raw));
        sm8750_contract_zero(port.stage_status_raw,sizeof(port.stage_status_raw));
        sm8750_contract_zero(port.stage_pdo,sizeof(port.stage_pdo));
        port.in_flight=port.notify_pending=port.wanted=0;
        port.cci=cci; ++port.read_replies;
        port.connector_event=connector;
        haveList=false;
        discardAck=true;
        sm8750_contract_ack_stage(&port,Sm8750ContractIdle,connector);
        return 1;
    }
public:
    // A new epoch requires a drained transport and a new channel owner.
    // Reusing the same epoch cannot clear quarantine.
    bool link(uint64_t fresh,bool onlyStatus=false) {
        if (!fresh || fresh<=epoch || online) return false;
        clearReadings();
        epoch=fresh;sent=changeAt=resetSent=0;
        pendingList=haveList=changing=drainNeeded=draining=drainWindow=false;
        // link() resets the wire state while preserving seq and incrementing
        // generation. Reinitializing here would alias the last attachment.
        statusOnly=onlyStatus;observeOnly=recordChanges=discardAck=conflictAcked=false;
        buck={};buckOnly=buckCandidate=initialStatus=false;buckSeq=0;
        fixed={};
        verifyHint=0;
        sm8750_contract_allow_firmware_pdos(&port,!statusOnly);
        sm8750_contract_link(&port,1);
        online=true;
        return true;
    }
    // This session may decode PD evidence, but may never authorize the
    // charging state machine, regardless of what the partner advertises.
    bool observe(uint64_t fresh,bool recordConflicts=false) {
        if (!link(fresh,false)) return false;
        observeOnly=true;
        recordChanges=recordConflicts;
        return true;
    }
    bool observeBuck(uint64_t fresh) {
        if (!observe(fresh,true)) return false;
        buckOnly=true;
        return true;
    }
    bool observeFixed(uint64_t fresh) {
        return observeBuck(fresh) && enableFixedObservation();
    }
    bool enableFixedObservation() {
        if (!buckOnly || fixed.enabled || stopped() || busy() || port.stage!=Sm8750ContractProbe ||
            port.reads || port.writes || port.wanted || port.initialized || port.notifies) return false;
        fixed.enabled=true;
        return true;
    }
    // After two completed 5 V rounds the same fixed contract must be
    // proven again. A refresh cannot use the previous receipt as evidence.
    bool refreshFixed(uint64_t now) {
        if (!fixed.enabled || !fixed.parked || buckSeq<2 || pending() || stopped() ||
            expired(now) || !port.initialized || port.last_error || port.pending_error ||
            fixed.rawGeneration!=port.generation || now<fixed.last) return false;
        clearReadings(now);
        buck={};
        fixed.parked=false;
        fixed.switching=true;
        sm8750_contract_refresh(&port);
        return true;
    }
    bool buckReport(uint64_t now,BuckReport &out) const {
        out={};
        if (!buckOnly || stopped() || pending() || discardAck || conflictAcked ||
            !buck.seq || buck.generation!=port.generation || age(now,buck.at)>3500 ||
            !port.initialized || !port.linked || port.last_error || port.pending_error) return false;
        out=buck;
        if (fixed.enabled) out.generation=fixed.anchor.generation;
        return true;
    }
    bool conflict() const {
        return recordChanges && conflictAcked && !stopped() && !pending();
    }
    struct Evidence {
        unsigned mode,partnerType,partnerFlags,source,count,object,protocol;
        unsigned mv,ma,sourceMa;
        uint32_t pdo[7];
    };
    bool evidence(uint64_t now,Evidence &out) const {
        out={};
        if (buckOnly || !observeOnly || discardAck || conflictAcked || stopped() || pending() || !port.pd ||
            !coherentContract(port,now) || (port.status_flags&(1u<<15)) ||
            port.status_bytes<9 || !port.seq) return false;
        const auto bits=port.status_flags>>16;
        if ((bits&7)!=3 || !(bits&8) || (bits&16) || ((bits>>5)&255u) ||
            (bits>>13)>1 || (port.version>=0x200 &&
            (port.status_bytes<11 || !(port.status_raw[10]&0x80)))) return false;
        out.mode=bits&7;out.partnerType=bits>>13;out.partnerFlags=(bits>>5)&255u;
        out.source=port.pdo_origin;out.count=port.pdos;out.object=port.object;
        out.protocol=port.protocol;out.mv=port.mv;out.ma=port.ma;out.sourceMa=port.source_ma;
        for (unsigned j=0;j<port.pdos;j++) out.pdo[j]=port.source_pdo[j];
        return true;
    }
    void detach() {
        clearReadings();
        fixed={};
        sm8750_contract_link(&port,0);
        buck={};buckOnly=buckCandidate=initialStatus=false;
        discardAck=conflictAcked=false;
        verifyHint=0;
        pendingList=haveList=online=changing=drainNeeded=draining=drainWindow=false;
    }
    void refresh() {
        if (stopped() || discardAck) return;
        if (fixed.enabled && (buckSeq>=2 || conflictAcked)) return;
        if (buckOnly) {
            if (pending()) return;
            buck={};initialStatus=buckCandidate=false;
        }
        if (conflictAcked) {
            if (pending()) return;
            conflictAcked=false;
            port.last_error=SM8750_CONTRACT_OK; // independent STATUS, no PPM reset
        }
        sm8750_contract_refresh(&port);
    }
    bool busy() const {return pendingList || port.in_flight;}
    bool stopped() const {return !online || port.quarantined;}
    // Logical work includes polling gaps when no transport frame is in flight.
    bool pending() const {
        return !stopped() && (busy() || drainNeeded || draining || port.wanted || port.stage!=Sm8750ContractIdle ||
                              port.wire || port.notify_pending || port.connector_event || changing);
    }
    // Diagnostic state only. A status or data-capable peer is not a grant.
    const Sm8750ChargeContract &state() const {return port;}
    void sendFailed() { if (busy()) quarantine(SM8750_CONTRACT_RETURN); }
    const Sm8750ChargeContract *snapshot(uint64_t now) const {
        if (observeOnly || stopped() || pending() || !coherentContract(port,now)) return nullptr;
        const auto flags=port.status_flags;
        const unsigned mode=(flags>>16)&7u;
        // UCSI partner flags start at bit 21, partner type at bit 29.
        // Sink is a power role. It does not imply exclusive use of D+/D-.
        if (!mode || mode>5 || (flags>>21) || (flags&(1u<<15)) ||
            (port.version>=0x200 && (port.status_bytes<11 || !(port.status_raw[10]&0x80))))
            return nullptr;
        return &port;
    }
    // Only this peer's completed status may qualify this source. An owner
    // cannot pass in a port snapshot retained across detach or notification.
    Assessment sample(const int32_t (&v)[Fields],Context c,erhaipower::Facts &out) {
        c.contract=snapshot(c.now);
        // A rejected source must never seed the next attachment's thermal
        // history. In particular, APSD can change without a UCSI generation.
        auto a=evaluate(v,c,out);
        if (!a.usable() || (previousType>=0 && (previousGeneration!=port.generation ||
            previousType!=v[PbmUsbAdapter] || previousSubtype!=a.subtype))) {
            clearReadings(c.now);
        } else if (c.battery.at>resetAt && c.usb.at>resetAt) {
            previousGeneration=port.generation;
            previousType=v[PbmUsbAdapter];
            previousSubtype=a.subtype;
            if (!previousBattery.valid(c.now) || !previousUsb.valid(c.now) ||
                c.battery.at<previousBattery.at || c.usb.at<previousUsb.at ||
                !near(c.battery,previousBattery) || !near(c.usb,previousUsb)) {
                settled=false;
                previousBattery=c.battery;previousUsb=c.usb;
            } else if (c.battery.at>previousBattery.at && c.usb.at>previousUsb.at) {
                settled=true;
                previousBattery=c.battery;previousUsb=c.usb;
            }
        } else {
            clearReadings(resetAt);
        }
        if (!settled) {
            a.blocked|=Thermal;
            out={};
            out.stop=true;
        }
        return a;
    }
    // The caller must first retire any scalar GET. No battery SET is
    // emitted, and the only OPLUS request asks for source capabilities.
    unsigned next(uint64_t now,bool scalarPending,uint8_t (&out)[SM8750_CONTRACT_REQUEST_MAX]) {
        if (stopped() || expired(now) || pendingList || scalarPending) return 0;
        if (observeOnly && drainNeeded && !port.in_flight) {
            if (!verifyStage()) {quarantine(SM8750_CONTRACT_CHANGED);return 0;}
            port.stage=Sm8750ContractNotifyRead;
            drainNeeded=false;
            draining=true;
        }
        if (verifyStage() && !haveList) {
            pbat_zero(out,16);
            pbat_put32(out,PBM_OWNER);pbat_put32(out+4,PBM_TYPE_REQUEST);
            pbat_put32(out+8,ERHAI_READ_PDOS);pbat_put32(out+12,512);
            listGeneration=port.generation;
            pendingList=true;
            sent=now;
            return 16;
        }
        const uint32_t n=sm8750_contract_next(&port,now,out);
        if (buckOnly && n && port.in_flight==SM8750_CONTRACT_WRITE) {
            if (port.version!=0x110 || n!=64 || port.resets>1 ||
                (port.stage==Sm8750ContractEnableEvents &&
                 ((port.features&16u) || port.cap_connectors!=1))) {
                quarantine(SM8750_CONTRACT_CAPABILITY);return 0;
            }
            if (port.stage==Sm8750ContractEnableEvents) {
                // Subscribe to battery capability changes (bit 9). No
                // unadvertised PDO or negotiated-level notifications.
                port.command|=uint64_t(1)<<25;
                pbat_put32(out+20,uint32_t(port.command));
            }
        }
        // The cold reset may be issued at monotonic time zero. In that
        // case reset_ms alone cannot distinguish it from a pending reset.
        if (n && port.stage==Sm8750ContractReset && port.in_flight==SM8750_CONTRACT_WRITE &&
            port.resets==1) resetSent=now;
        return n;
    }
    int receive(uint64_t from,uint64_t now,const uint8_t *data,unsigned bytes) {
        if (stopped() || from!=epoch || !data || bytes<12) return 0;
        const uint32_t owner=pbat_le32(data),op=pbat_le32(data+8);
        if (owner!=SM8750_CONTRACT_OWNER && !(owner==PBM_OWNER && op==ERHAI_READ_PDOS)) return 0;
        if (expired(now)) return -1;
        if (owner==PBM_OWNER && op==ERHAI_READ_PDOS) {
            if (!pendingList) return 0;
            if (!verifyStage() || bytes!=528 ||
                port.generation!=listGeneration || (port.notify_pending && !(observeOnly && drainNeeded)) ||
                (buckOnly && (!initialStatus || initialGeneration!=listGeneration || pbat_le32(data+524)!=512)) ||
                (!observeOnly && pbat_le32(data+524)>36)) return quarantine();
            uint32_t pdos[7]={};
            unsigned n=erhai_source_pdos(data,bytes,pdos);
            if (!n || n>7) return quarantine();
            if (observeOnly) {
                // OnePlus' 528-byte mailbox may describe the capacity
                // of its zero-padded buffer. Trim only a terminal run of
                // zeroes. Interior holes cannot move a numbered PDO.
                const auto words=pbat_le32(data+524)/4u-2u;
                // An understated length may silently drop high-numbered
                // objects. Reject contradictory data in the seven slots.
                for (unsigned i=words;i<7;i++)
                    if (pbat_le32(data+20+4*i)) return quarantine();
                for (unsigned i=7;i<words;i++)
                    if (pbat_le32(data+20+4*i)) return quarantine();
                while (n && !pdos[n-1]) --n;
                if (!n) return quarantine();
            }
            for (unsigned i=0;i<n;i++) if (!pdos[i]) return quarantine();
            if (buckOnly && !buckList(pdos,n)) return quarantine();
            sm8750_contract_zero(port.stage_pdo,sizeof(port.stage_pdo));
            for (unsigned i=0;i<n;i++) port.stage_pdo[i]=pdos[i];
            port.stage_pdos=uint8_t(n);
            pendingList=false;haveList=true;
            return 1;
        }
        if (op==SM8750_CONTRACT_NOTIFY) {
            if (bytes!=24 || pbat_le32(data+4)!=2 || pbat_le32(data+16))
                return buckOnly?quarantine():0;
            if (fixed.parked || fixed.switching)
                return fixedHint(pbat_le32(data+12),now);
            // A zero hint requests a real CCI read. It cannot complete a
            // command, act as a connector ACK or establish a grant.
            const bool emptyHint=buckOnly && !pbat_le32(data+12);
            if ((discardAck || conflictAcked) && !emptyHint && !completionOnly(data))
                return quarantine(SM8750_CONTRACT_CHANGED);
            clearReadings(now);
            const auto hint=pbat_le32(data+12);
            if (recordChanges && port.stage==Sm8750ContractVerify && port.command==0x10012 &&
                (port.wire==2 || port.in_flight==SM8750_CONTRACT_WRITE) &&
                (hint&~0xff00u)==0x80000002u) {
                // Never ACK on a notification alone. Only the corresponding
                // physical status and CCI can qualify this discard.
                if (verifyHint && verifyHint!=hint) return quarantine(SM8750_CONTRACT_CHANGED);
                verifyHint=hint;
            } else if (observeOnly && (pendingList || draining || verifyStage() || haveList)) {
                if (!emptyHint && !completionOnly(data)) return quarantine(SM8750_CONTRACT_CHANGED);
                if (!drainWindow) {drainWindow=true;drainAt=now;}
                // Keep the original list's deadline. A notification during
                // its reply must not enqueue a concurrent GLINK transaction.
                // An in-progress Verify or ACK already owns its CCI poll.
                if (pendingList || draining || verifyStage()) drainNeeded=true;
            } else if (pendingList) return quarantine(SM8750_CONTRACT_CHANGED);
        } else if (!port.in_flight || op!=port.in_flight || pbat_le32(data+4)!=1) return 0;
        // During BUSY only BUSY is meaningful. The codec still verifies
        // version, transport result and deadlines before scheduling a poll.
        const bool polling=recordChanges && op==SM8750_CONTRACT_READ &&
            (bytes==64 || bytes==544) && (pbat_le32(data+16)&(1u<<28));
        if (op==SM8750_CONTRACT_READ && (bytes==64 || bytes==544) && port.initialized && !polling) {
            const auto cci=pbat_le32(data+16);
            if (buckOnly) {
                const bool status=port.stage==Sm8750ContractStatus && (cci&(1u<<31));
                if (status && ((cci&~2u)!=0x80000900u || bytes!=64 || port.command!=0x10012 ||
                    !pdSink(pbat_le32(data+28)) || (pbat_le32(data+28)>>16)!=0x200bu ||
                    (pbat_le32(data+28)&0x2419u) || (data[36]&0xfcu)))
                    return quarantine(SM8750_CONTRACT_PAYLOAD);
                if (fixed.enabled && buckSeq && status) {
                    // In a continuous attachment only the negotiated level
                    // and battery capability can change. A new connector,
                    // partner, direction, mode or source list is not a PDO
                    // transition. The codec ACKs the real connector number.
                    const auto changes=pbat_le32(data+28)&0xffffu;
                    if ((changes&~0x0240u) || fixed.rawGeneration!=port.generation ||
                        ((cci&2u) && (!fixed.switching || !changes)) ||
                        (buckSeq>=2 && !fixed.switching))
                        return quarantine(SM8750_CONTRACT_CHANGED);
                }
                if (fixed.switching && !status && (cci&0x01ff00ffu))
                    return quarantine(SM8750_CONTRACT_CHANGED);
                if ((initialStatus || buck.seq) && (cci&0x01ff00ffu) &&
                    port.stage!=Sm8750ContractVerify) return quarantine(SM8750_CONTRACT_CHANGED);
            }
            if (recordChanges && port.stage==Sm8750ContractVerify && (cci&(1u<<31))) {
                const int handled=verifyCompletion(data,bytes,cci,now);
                if (handled) return handled;
            }
            if ((discardAck || conflictAcked) && cci && cci!=(1u<<29) &&
                (cci&~0xff00u)!=(1u<<31)) return quarantine(SM8750_CONTRACT_CHANGED);
            if (draining && cci && cci!=(1u<<29)) return quarantine(SM8750_CONTRACT_CHANGED);
            // No connector indication or reserved low bits across the
            // source-list window, even on an otherwise complete ACK.
            if (observeOnly && haveList && (cci&0x01ff00ffu)) return quarantine(SM8750_CONTRACT_CHANGED);
            if (observeOnly && port.stage==Sm8750ContractVerify && (cci&(1u<<31)) &&
                !(cci&(1u<<28)) && (pbat_le32(data+28)&0xffffu)) return quarantine(SM8750_CONTRACT_CHANGED);
            const bool unacked=port.connector_event && port.stage==Sm8750ContractAck &&
                               !(port.command&(1u<<16));
            const bool event=!(cci&(1u<<28)) && (((cci>>1)&127u)==port.connector || unacked);
            if (event) {
                if (!changing) {changing=true;changeAt=now;}
                clearReadings(now);
                // A connector change can first be reported in the *last*
                // ACK_COMPLETE. Divert the transition before the codec can
                // commit the pre-change status, including on non-PD sources.
                if (port.stage==Sm8750ContractAck && (cci&(1u<<29)) &&
                    (port.next_stage==Sm8750ContractCommit || port.next_stage==Sm8750ContractVerify ||
                     port.next_stage==Sm8750ContractPdos0 || port.next_stage==Sm8750ContractPdos4 ||
                     port.next_stage==Sm8750ContractIdle)) {
                    port.next_stage=Sm8750ContractStatus;
                    haveList=false;
                }
            }
        }
        const uint32_t seq=port.seq;
        int rc=sm8750_contract_receive(&port,now,data,bytes);
        if (rc<0) {
            haveList=changing=false;
            clearReadings(now);
            port.quarantined=1;
            return -1;
        }
        if (buckOnly && op==SM8750_CONTRACT_READ && !polling && !port.wire &&
            port.stage==Sm8750ContractAck && port.next_stage==Sm8750ContractVerify) {
            if (initialStatus || port.stage_status_bytes!=9 || port.cap_connectors!=1 ||
                (port.features&16u)) return quarantine(SM8750_CONTRACT_CHANGED);
            initialGeneration=port.generation;
            initialStatus=true;
            fixed.switching=fixed.hinted=false;
        }
        if (discardAck && op==SM8750_CONTRACT_READ && !polling && port.stage==Sm8750ContractIdle) {
            if (port.cci!=(1u<<29) || port.connector_event || port.notify_pending ||
                port.in_flight || port.wire || port.valid || port.status_valid)
                return quarantine(SM8750_CONTRACT_CHANGED);
            changing=drainWindow=discardAck=false;
            if (buckCandidate) {
                if (!buckOnly || !initialStatus || buck.generation!=port.generation ||
                    !now || buckSeq==UINT32_MAX) return quarantine(SM8750_CONTRACT_CHANGED);
                buck.at=now; buck.seq=++buckSeq;
                if (fixed.enabled) {
                    if (fixed.last && now<=fixed.last) return quarantine(SM8750_CONTRACT_CHANGED);
                    if (buckSeq==1) fixed.anchor=buck;
                    fixed.rawGeneration=port.generation;
                    fixed.last=now;
                    fixed.parked=buckSeq>=2;
                }
                buckCandidate=initialStatus=false;
            } else conflictAcked=true;
            return 1;
        }
        if (draining && op==SM8750_CONTRACT_READ && !polling) {
            if (rc!=2 || port.stage!=Sm8750ContractIdle || port.connector_event || port.notify_pending)
                return quarantine(SM8750_CONTRACT_CHANGED);
            draining=false;
            port.stage=Sm8750ContractVerify;
            return 1; // only the later Verify + final ACK may publish
        }
        // A 5 V-only client must finish the CCI ACK, but a PD indication
        // rules out BC recovery. Never request source objects for that
        // client, even when GET_PDOS is advertised. Missing PDOs are not
        // a usable PD contract and cannot be reclassified as non-PD.
        if (statusOnly && port.stage==Sm8750ContractAck && port.stage_pd &&
            (port.next_stage==Sm8750ContractPdos0 || port.next_stage==Sm8750ContractVerify))
            port.next_stage=Sm8750ContractCommit;
        if (port.seq!=seq) {
            if (port.connector_event) return quarantine(SM8750_CONTRACT_CHANGED);
            if (haveList) {
                if (!port.valid || !port.pd || !port.sink || !port.connected ||
                    port.generation!=listGeneration) return quarantine();
                port.pdo_origin=SM8750_CONTRACT_PDO_FIRMWARE;
            }
            haveList=changing=drainWindow=false;
        }
        return rc;
    }
};
}
