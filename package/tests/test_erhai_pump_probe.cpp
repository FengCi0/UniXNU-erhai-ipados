// SPDX-License-Identifier: GPL-2.0-only
// Host-only register images and electrical line replay. No I/O device access.
#include "../ErhaiPumpProbe.h"
#include "Sm8750TimedI2c.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>

#ifdef NDEBUG
#error "Probe tests need assertions"
#endif

namespace {
using namespace erhai_probe;
using namespace sm8750i2c;

void sourceLimits() {
    assert(parkedSecondary(1,1,1,0));
    assert(primaryGrant(0,0x801,0x801,3));
    for (unsigned i = 0; i < 65536; ++i) {
        assert(parkedSecondary(1,i,1,0) == (i == 1));
        assert(parkedSecondary(1,1,i,0) == (i == 1));
        assert(primaryGrant(0,i,0x801,3) == (i == 0x801));
        assert(primaryGrant(0,0x801,i,3) == (i == 0x801));
    }
    for (unsigned i = 0; i < 4; ++i) {
        assert(parkedSecondary(i,1,1,0) == (i == 1));
        assert(parkedSecondary(1,1,1,i) == (i == 0));
        assert(!parkedSecondary(i,0x801,0x801,0));
        assert(primaryGrant(i,0x801,0x801,3) == (i == 0));
        assert(primaryGrant(0,0x801,0x801,i) == (i == 3));
    }
    assert(!primaryGrant(0,0x10801,0x10801,3));
    assert(!primaryGrant(0,0x801,0x801,7));
    const Source base{37, 3100, 30000, 31000, 4980, 1100, true, true, true};
    assert(base.safe());
    for (auto key : {&Source::data, &Source::sink, &Source::fresh}) {
        auto s = base;
        s.*key = false;
        assert(!s.safe());
    }
    auto range = [&](int Source::*key, int lo, int hi) {
        auto s = base;
        for (int x : {-1, lo - 1, lo, hi, hi + 1}) {
            s.*key = x;
            assert(s.safe() == (x >= lo && x <= hi));
        }
    };
    range(&Source::pct, 20, 89);
    range(&Source::cellCenti, 1500, 3999);
    range(&Source::usbMc, 10000, 44999);
    range(&Source::battMc, 10000, 44999);
    range(&Source::vbus, 4400, 5500);
    range(&Source::ibus, 1, 2000);
    auto pd = base;
    pd.vbus = 9000;
    assert(!pd.safe());
    Qualification gate{};
    auto s = base;
    assert(!gate.accept(s,1,1000));
    assert(!gate.accept(s,1,2200));
    assert(!gate.accept(pd,2,2300));
    assert(!gate.accept(s,3,2400));
    ++s.epoch;
    assert(!gate.accept(s,4,4000));
    ++s.generation;
    assert(!gate.accept(s,5,8000));
    assert(!gate.accept(s,6,8999));
    assert(gate.accept(s,7,9000));
    assert(!gate.accept(s,8,16000));
    assert(!gate.accept(s,9,100));
    assert(gate.accept(s,10,4100));
}

unsigned allowedWidth(unsigned bus, unsigned reg) {
    if (bus == 2) return (reg == 0 || reg == 3 || reg == 4 || (reg >= 0x38 && reg <= 0x3b)) ? 1 : 0;
    if (bus >= 3) return 0;
    switch (reg) {
    case 0x36: case 0x07: case 0x06: case 0x09: case 0x11: case 0x12: return 1;
    case 0x13: case 0x15: case 0x1b: case 0x1f: return 2;
    default: return 0;
    }
}

void allowList() {
    for (unsigned bus : {0u, 1u, 2u, 3u, ~0u}) {
        for (unsigned reg = 0; reg <= 0x4ff; ++reg) {
            const auto width = allowedWidth(bus, reg);
            for (unsigned n : {0u, 1u, 2u, 3u, 4u, 255u, ~0u})
                assert(readable(bus, reg, n) == (width && width == n));
        }
    }
}

// The two pump buses expose no write path.
struct Image {
    unsigned index, failAt = 0, changeAt = 0, calls = 0;
    uint8_t flip = 1;
    uint8_t data[256]{};
    unsigned count[256]{};
    void word(unsigned reg, unsigned value) {
        data[reg] = uint8_t(value >> 8);
        data[reg+1] = uint8_t(value);
    }
    explicit Image(unsigned chip) : index(chip) {
        if (chip == 2) {
            data[0] = 4;
            data[3] = 0x98;
            data[4] = 0x14;
            data[0x3a] = 1;
            data[0x3b] = 3;
        } else {
            data[0x36] = 0x67;
            data[0x07] = uint8_t(chip);
            data[0x09] = 0x10;
            data[0x11] = 0x84;
            word(0x13, 0xf000 + 80);
            word(0x15, 0xf000 + 1280);
            word(0x1b, 0xf000 + 3200);
            word(0x1f, 0xfe00 + 52);
        }
    }
    bool read(uint8_t reg, uint8_t *out, unsigned n) {
        assert(allowedWidth(index, reg) == n && out && n);
        if (calls == 0) assert(reg == (index == 2 ? 0 : 0x36));
        ++count[reg];
        if (++calls == failAt) return false;
        for (unsigned i = 0; i < n; ++i) out[i] = data[reg+i];
        if (calls == changeAt) out[0] ^= flip;
        return true;
    }
};

void pumps() {
    Chip p{};
    for (unsigned chip : {0u, 1u}) {
        Image ok(chip);
        assert(inspectPump(ok,p) == 0 && p.id == 0x67 && p.ctrl == int(chip) && p.valid == 1);
        assert(p.ibus == 150 && p.vbus == 4800 && p.vbat == 4000 && p.die == 260);
        for (unsigned r : {0x13, 0x15, 0x1b, 0x1f}) assert(ok.count[r] == 1);
        for (unsigned r : {0x36, 0x07, 0x06, 0x11, 0x12}) assert(ok.count[r] == 2);
        for (unsigned fail = 1; fail <= ok.calls; ++fail) {
            Image bad(chip);
            bad.failAt = fail;
            p.valid = 1;
            assert(inspectPump(bad,p) == Transport && !p.valid && bad.calls == fail);
        }
        for (unsigned id : {0x00, 0x49, 0xff}) {
            Image bad(chip);
            bad.data[0x36] = uint8_t(id);
            assert(inspectPump(bad,p) == BadId && !p.valid && bad.calls == 1);
        }
        for (unsigned active : {0x80, 0x40, 0x04}) {
            Image bad(chip);
            bad.data[active == 4 ? 0x06 : 0x07] |= uint8_t(active);
            assert(inspectPump(bad,p) == Live && !p.valid && bad.calls <= 3);
            assert(!bad.count[0x09] && !bad.count[0x13]);
        }
        for (unsigned adc : {0, 0x04, 0xa4, 0xc4}) {
            Image off(chip);
            off.data[0x11] = uint8_t(adc);
            assert(inspectPump(off,p) == 0 && !p.valid && p.adc == int(adc));
        }
        for (unsigned mask : {0x01, 0x02, 0x08, 0x40, 0xff}) {
            Image off(chip);
            off.data[0x12] = uint8_t(mask);
            assert(inspectPump(off,p) == 0 && !p.valid);
        }
        for (unsigned invalid : {0x15, 0x1b, 0x1f}) {
            for (unsigned value : {0, 0xffff}) {
                Image bad(chip);
                bad.word(invalid, value);
                assert(inspectPump(bad,p) == 0 && !p.valid);
            }
        }
        for (unsigned pos = 11; pos <= ok.calls; ++pos) {
            Image err(chip);
            err.changeAt = pos;
            err.flip = 0xff;
            assert(inspectPump(err,p) == Unstable && !p.valid);
        }
    }
}

// Emulate the USBSS selector independently of the register image. Any
// access to page 0 offsets 3, 4 or 0x38..0x3b is an immediate test failure.
struct Usbss : Image {
    uint8_t initial;
    unsigned lostAck = 0, ignored = 0;
    bool verifiedPage = false;
    std::vector<uint8_t> writes, reads;
    explicit Usbss(uint8_t page) : Image(2), initial(page) { data[0] = page; }

    bool selectPage(uint8_t page) {
        assert(initial == 0 && count[0] != 0);
        assert(writes.size() < 2 && page == (writes.empty() ? 4 : 0));
        writes.push_back(page);
        verifiedPage = false;
        if (writes.size() != ignored) data[0] = page;
        return writes.size() != lostAck;
    }
    bool read(uint8_t reg, uint8_t *out, unsigned width) {
        assert(!reg || (data[0] == 4 && verifiedPage));
        reads.push_back(reg);
        const bool ok = Image::read(reg,out,width);
        if (!reg) verifiedPage = ok && *out == data[0];
        return ok;
    }
    void checkRestored(const Switch &s) const {
        assert(data[0] == initial && verifiedPage && reads.back() == 0);
        assert(s.page == initial && s.finalPage == initial && s.restored == 1);
        if (initial == 0) assert(writes == std::vector<uint8_t>({4, 0}));
        else assert(writes.empty());
    }
};

void switches() {
    Switch s{};
    for (uint8_t page : {0,4}) {
        Usbss good(page);
        assert(inspectSwitch(good,s) == 0 && s.revision == 0 && s.signature == 0x00000103);
        assert(s.enable == 0x98 && s.select == 0x14 && s.soc == 1);
        good.checkRestored(s);
        for (unsigned r : {3,4,0x38,0x39,0x3a,0x3b}) assert(good.count[r] == 2);
        assert(good.count[0] >= 3);

        Usbss rev2(page);
        rev2.data[0x39] = 1;
        assert(inspectSwitch(rev2,s) == 0 && s.revision == 1 && s.signature == 0x00010103);
        rev2.checkRestored(s);

        // Inject failure at *each* read including the restoration readback.
        for (unsigned i = 1; i <= good.calls; ++i) {
            Usbss bad(page);
            bad.failAt = i;
            assert(inspectSwitch(bad,s) != 0 && !s.soc);
            assert(bad.calls >= i && bad.data[0] == page);
            if (page == 4 || i == 1) assert(bad.writes.empty());
            if (!bad.writes.empty()) assert(bad.writes == std::vector<uint8_t>({4,0}));

            if (i <= 1) continue;
            Usbss changed(page);
            changed.changeAt = i;
            assert(inspectSwitch(changed,s) != 0 && !s.soc);
            if (page == 4) assert(changed.writes.empty());
        }
        for (unsigned r = 0x38; r <= 0x3b; ++r) {
            Usbss wrong(page);
            wrong.data[r] ^= 0x80;
            assert(inspectSwitch(wrong,s) == BadId && s.revision == -1 && !s.soc);
            wrong.checkRestored(s);
        }
        for (unsigned enable : {0x00,0x18,0x80,0x88,0x90}) {
            Usbss offline(page);
            offline.data[3] = uint8_t(enable);
            assert(inspectSwitch(offline,s) != 0 && !s.soc);
            offline.checkRestored(s);
        }
        for (unsigned select : {0x00,0x04,0x10,0x18,0x24,0x28,0x3c}) {
            Usbss wrongRoute(page);
            wrongRoute.data[4] = uint8_t(select);
            assert(inspectSwitch(wrongRoute,s) != 0 && !s.soc);
            wrongRoute.checkRestored(s);
        }
    }
    for (unsigned page = 1; page < 256; ++page) {
        if (page == 4) continue;
        Usbss wrong{uint8_t(page)};
        s.soc = 1;
        assert(inspectSwitch(wrong,s) == WrongPage && s.revision == -1 && !s.soc);
        assert(wrong.writes.empty() && !wrong.count[3] && !wrong.count[0x38]);
    }

    // ACK is not a commit record. Even a reported failure may have
    // reached the target. No further ID reads or retries are permitted.
    Usbss uncertain(0);
    uncertain.lostAck = 1;
    assert(inspectSwitch(uncertain,s) != 0 && !s.soc && !uncertain.count[0x38]);
    uncertain.checkRestored(s);
    for (unsigned which : {1u,2u}) {
        Usbss ignored(0);
        ignored.ignored = which;
        assert(inspectSwitch(ignored,s) != 0 && !s.soc);
        if (which == 1) assert(!ignored.count[0x38] && ignored.data[0] == 0);
        else assert(ignored.data[0] == 4 && s.restored != 1);
    }
    Usbss unconfirmed(0);
    unconfirmed.lostAck = 2;
    assert(inspectSwitch(unconfirmed,s) != 0 && !s.soc);
    assert(unconfirmed.writes == std::vector<uint8_t>({4,0}));
}

// Capture what the controller drives at each rising SCL edge, and supply
// only ACK bits and read data from a virtual target. Transitions on SDA
// while SCL is high delimit the START, repeated START and STOP conditions.
struct Wire {
    bool sda = true, scl = true, stuckData = false, stuckClock = false;
    bool selecting = false;
    unsigned starts = 0, stops = 0, changes = 0, nack = 0;
    unsigned stretchAt = 0;
    unsigned contestAt = 0;
    std::vector<unsigned> edges[2];
    uint8_t response[2]{0x67, 0xa5};
    uint64_t clock = 0;

    void driveData(bool high) {
        ++changes;
        if (sda != high && scl && !stuckClock) {
            if (high) ++stops;
            else ++starts;
        }
        sda = high;
    }
    void driveClock(bool high) {
        ++changes;
        if (high && !scl) {
            assert(starts > 0 && starts <= 2 && !stops);
            edges[starts-1].push_back(sda);
            if (stretchAt && edges[0].size() == stretchAt) stuckClock = true;
        }
        scl = high;
    }
    bool readData() const {
        if (stuckData || !sda) return false;
        if (!scl || stops || !starts) return true;
        unsigned n = unsigned(edges[starts-1].size());
        if (starts == 1 && contestAt && n == contestAt) return false;
        if (starts == 1) {
            if (n == 9) return nack == 1;
            if (n == 18) return nack == 2;
            if (selecting && n == 27) return nack == 3;
        } else {
            if (n == 9) return nack == 3;
            if (n >= 10 && n <= 27) {
                unsigned pos = n-10, bit = pos%9;
                if (bit < 8) return (response[pos/9] >> (7-bit)) & 1;
            }
        }
        return true;
    }
    TimedI2c master() {
        TimedI2c bus;
        bus.configure({this,
            [](void *p, bool h){ static_cast<Wire *>(p)->driveData(h); },
            [](void *p, bool h){ static_cast<Wire *>(p)->driveClock(h); },
            [](void *p){ return static_cast<Wire *>(p)->readData(); },
            [](void *p){ auto w = static_cast<Wire *>(p); return w->scl && !w->stuckClock; },
            [](void *p){ return ++static_cast<Wire *>(p)->clock; }
        }, {62, 33, 16, 4, 16, 16, 16, 33, 24000});
        return bus;
    }
    int read(uint8_t address, uint8_t index, uint8_t *data, unsigned n) {
        return master().readIdleRegister(address, index, data, n);
    }
    int select(uint8_t page) {
        selecting = true;
        return master().selectUsbssPage(page);
    }
    unsigned byte(unsigned segment, unsigned pos) const {
        unsigned v = 0;
        for (unsigned i = 0; i < 8; ++i) v = (v << 1) | edges[segment].at(9*pos+i);
        return v;
    }
    void checkFrame(unsigned address, unsigned index, unsigned width) const {
        assert(starts == 2 && stops == 1 && scl && sda);
        // Each START/STOP boundary accounts for one extra high clock.
        assert(edges[0].size() == 19 && edges[1].size() == 9*(1+width)+1);
        assert(byte(0,0) == address*2 && byte(0,1) == index);
        assert(edges[0][8] && edges[0][17] && edges[0].back() == 1);
        assert(byte(1,0) == address*2+1 && edges[1][8]);
        for (unsigned j = 0; j < width; ++j) {
            assert(byte(1,j+1) == 0xff); // release SDA while receiving
            assert(edges[1][9*(1+j)+8] == unsigned(j+1 == width));
        }
        assert(edges[1].back() == 0);
    }
};

void pageProtocol() {
    for (unsigned page = 0; page < 256; ++page) {
        Wire w;
        int rc = w.select(uint8_t(page));
        if (page != 0 && page != 4) {
            assert(rc == kI2cIo && !w.changes && !w.starts && !w.stops);
            continue;
        }
        assert(rc == 0 && w.starts == 1 && w.stops == 1 && w.sda && w.scl);
        // 7-bit address 0x0e + W, 8-bit selector offset, one page byte.
        assert(w.edges[0].size() == 28 && w.edges[1].empty());
        assert(w.byte(0,0) == 0x1c && w.byte(0,1) == 0 && w.byte(0,2) == page);
        assert(w.edges[0][8] && w.edges[0][17] && w.edges[0][26] && !w.edges[0][27]);
        for (unsigned i = 1; i <= 3; ++i) {
            Wire busy;
            busy.stuckClock = i & 1;
            busy.stuckData = i & 2;
            assert(busy.select(uint8_t(page)) == kI2cBusy && !busy.changes);

            Wire nack;
            nack.nack = i;
            assert(nack.select(uint8_t(page)) == (i == 1 ? kI2cNxio : kI2cIo));
            assert(nack.starts == 1 && nack.stops == 1 && nack.edges[0].size() == i*9+1);
        }
    }
    for (unsigned edge : {4,5,6,24}) { // High bits of address byte and page 4.
        Wire conflict;
        conflict.contestAt = edge;
        assert(conflict.select(4) == kI2cBusy);
        assert(conflict.starts == 1 && !conflict.stops && conflict.edges[0].size() == edge);
        assert(conflict.sda && conflict.scl);
    }
    Wire timeout;
    timeout.stretchAt = 26;
    assert(timeout.select(4) == kI2cTimedOut);
    assert(timeout.starts == 1 && timeout.clock < 52000);
}

void wireProtocol() {
    uint8_t data[3]{};
    for (unsigned busy = 1; busy <= 3; ++busy) {
        Wire w;
        w.stuckClock = busy & 1;
        w.stuckData = busy & 2;
        assert(w.read(0x6f,0x36,data,1) == kI2cBusy);
        assert(!w.changes && !w.starts && !w.stops);
    }
    Wire bad;
    assert(bad.read(0x6f,0x36,nullptr,1) == kI2cIo);
    for (unsigned n : {0u, 3u, 255u, ~0u})
        assert(bad.read(0x6f,0x36,data,n) == kI2cIo);
    for (unsigned addr : {0, 7, 0x78, 0xff})
        assert(bad.read(uint8_t(addr),0x36,data,1) == kI2cIo);
    assert(!bad.changes);

    for (unsigned i = 1; i <= 3; ++i) {
        Wire w;
        w.nack = i;
        assert(w.read(0x6f,0x36,data,1) == (i == 2 ? kI2cIo : kI2cNxio));
        assert(w.stops == 1 && w.starts == (i == 3 ? 2u : 1u));
        assert(w.edges[0].size() == (i == 1 ? 10u : 19u));
        assert(w.edges[1].size() == (i == 3 ? 10u : 0u));
    }
    Wire timeout;
    timeout.stretchAt = 5;
    assert(timeout.read(0x6f,0x36,data,1) == kI2cTimedOut);
    assert(timeout.starts == 1 && timeout.clock < 52000);
    Wire lost;
    lost.contestAt = 1; // high address bit, forced low by a second owner
    assert(lost.read(0x6f,0x36,data,1) == kI2cBusy);
    assert(lost.sda && lost.scl && lost.starts == 1 && !lost.stops && lost.edges[0].size() == 1);

    for (unsigned i = 0; i < 3; ++i) {
        uint8_t address = i == 2 ? 0x0e : 0x6f;
        for (unsigned r = 0; r <= 255; ++r) {
            unsigned n = allowedWidth(i,r);
            if (!n) continue;
            Wire w;
            data[0] = data[1] = data[2] = 0xad;
            assert(w.read(address,uint8_t(r),data,n) == 0);
            w.checkFrame(address,r,n);
            assert(data[0] == 0x67 && data[n] == 0xad);
            if (n == 2) assert(data[1] == 0xa5);
        }
    }
}
} // namespace

int main() {
    sourceLimits();
    allowList();
    pumps();
    switches();
    wireProtocol();
    pageProtocol();
    std::puts("PASS OPD2413 source guards, pump and USBSS IDs, ADC, stale samples and transport faults");
    std::puts("PASS read-only I2C frame, repeated START, ACK/NACK, busy refusal and bounded clock timeout");
    std::puts("PASS primary pin eligibility, page-4-only identity and routing reads, selector recovery and wire order");
}
