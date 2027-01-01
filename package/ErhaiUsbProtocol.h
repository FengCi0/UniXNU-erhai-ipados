// SPDX-License-Identifier: BSD-2-Clause-Patent
// One CDC transport, one outstanding request. No arbitrary argument, path,
// address, key material, console log or user-supplied text may be returned.
#pragma once
#include <stdint.h>
#include <stddef.h>
#if defined(ERHAI_USB_REMOTE)
#include "ErhaiUsbRemote.h"
#endif

namespace erhai_usb {
enum class Operation : unsigned { Invalid, Status, Wifi, Battery, Bootloader };
inline const char *word(Operation op) {
    switch (op) {
        case Operation::Status:return "STATUS";
        case Operation::Wifi:return "WIFI";
        case Operation::Battery:return "BATTERY";
        case Operation::Bootloader:return "BOOTLOADER";
        default:return "";
    }
}
inline size_t width(const char *s) {
    size_t n=0; while (s[n]) ++n;
    return n;
}
inline void clear(void *buf,size_t size) {
    volatile uint8_t *b=static_cast<volatile uint8_t *>(buf);
    while (size--) *b++=0;
}
inline int nibble(uint8_t c) {
    if (c>='0' && c<='9') return c-'0';
    if (c>='a' && c<='f') return c-'a'+10;
    return -1;
}
struct Session {
    static constexpr unsigned kLine=208, kBody=1024;
    uint8_t input[kLine], response[kBody+48], challenge[64];
    unsigned used, remaining, offset;
    uint64_t issuedMs, nextAllowed;
    bool discard, valid;
    uint32_t accepted, rejected;

    void invalidate() {
        valid=false;
        clear(challenge,sizeof challenge);
    }
    void disconnect() {
        invalidate();
        clear(input,sizeof input);
        clear(response,sizeof response);
        discard=false; used=remaining=offset=0;
    }
    void text(const char *s) {
        while (*s && remaining<sizeof response) response[remaining++]=uint8_t(*s++);
    }
    void fail(uint64_t now) {
        invalidate();
        clear(response,sizeof response);
        offset=remaining=0;
        ++rejected;nextAllowed=now+250;
        text("EH1 ERROR\n");
    }
    unsigned take(uint8_t *dst,unsigned limit) {
        const unsigned n=limit<remaining?limit:remaining;
        for (unsigned i=0;i<n;++i) dst[i]=response[offset+i];
        offset+=n;remaining-=n;
        if (!remaining) offset=0;
        return n;
    }
    template<class Backend>
    void dispatch(Backend &io,uint64_t now) {
        if (now<nextAllowed || discard) { fail(now); return; }
        if (used==9 && !__builtin_memcmp(input,"EH1 HELLO",9)) {
            invalidate();
            uint8_t bytes[32]{};
            if (!io.random(bytes,sizeof bytes)) { fail(now);return; }
            static constexpr char hex[]="0123456789abcdef";
            text("EH1 NONCE ");
            for (unsigned i=0;i<32;++i) {
                challenge[2*i]=uint8_t(hex[bytes[i]>>4]);
                challenge[2*i+1]=uint8_t(hex[bytes[i]&15]);
            }
            clear(bytes,sizeof bytes);
            __builtin_memcpy(response+remaining,challenge,sizeof challenge);
            remaining+=sizeof challenge;
            text("\n");
            issuedMs=now;valid=true;
            return;
        }
        if (!valid || now<issuedMs || now-issuedMs>12000 || used<6 ||
            __builtin_memcmp(input,"EH1 ",4)) { fail(now);return; }
        valid=false; // A failed verification also consumes the challenge.
        Operation op=Operation::Invalid;
        unsigned start=0;
        // Locate the last separator. Authenticate the complete canonical
        // operation including every parameter rather than just the verb.
        for (unsigned i=used;i>4;--i) if (input[i-1]==' ') { start=i;break; }
        if (start<6 || start>=used || start-5>48) { fail(now);return; }
        const unsigned commandBytes=start-5;
        for (unsigned v=1;v<=4;++v) {
            const char *name=word(Operation(v));
            const unsigned n=unsigned(width(name));
            if (commandBytes==n && !__builtin_memcmp(input+4,name,n)) {
                op=Operation(v);break;
            }
        }
#if defined(ERHAI_USB_REMOTE)
        RemoteRequest request{};
        if (op==Operation::Invalid && !decodeRequest(input+4,commandBytes,request)) { fail(now);return; }
#else
        if (op==Operation::Invalid) { fail(now);return; }
#endif
        if ((used-start)%2) { fail(now);return; }
        const unsigned n=(used-start)/2;
        uint8_t sig[72]{};
        if (n<8 || n>sizeof sig) { fail(now);return; }
        for (unsigned i=0;i<n;++i) {
            const int a=nibble(input[start+2*i]), b=nibble(input[start+2*i+1]);
            if (a<0 || b<0) { fail(now);return; }
            sig[i]=uint8_t(16*a+b);
        }
        uint8_t msg[144]="Erhai-Control-1\n";
        size_t len=sizeof("Erhai-Control-1\n")-1;
        __builtin_memcpy(msg+len,challenge,sizeof challenge);len+=sizeof challenge;
        invalidate();
        msg[len++]='\n';
        __builtin_memcpy(msg+len,input+4,commandBytes);len+=commandBytes;
        msg[len++]='\n';
        const bool ok=io.verify(msg,len,sig,n);
        clear(msg,sizeof msg);clear(sig,sizeof sig);
        if (!ok) { fail(now);return; }
        ++accepted;
#if defined(ERHAI_USB_REMOTE)
        if (op==Operation::Invalid) {
            if (!io.remote(request,now)) fail(now);
            return;
        }
#endif
        char *body=reinterpret_cast<char *>(response+48);
        const int size=io.reply(op,body,kBody);
        if (size<1 || unsigned(size)>=kBody || body[size-1]!='\n') { fail(now);return; }
        for (int i=0;i<size-1;++i)
            if (body[i]<' ' || body[i]>'~') { fail(now);return; }
        text("EH1 OK ");text(word(op));text(" ");
        unsigned divisor=1000;
        while (divisor>unsigned(size)) divisor/=10;
        for (;divisor;divisor/=10) response[remaining++]=uint8_t('0'+unsigned(size)/divisor%10);
        text("\n");
        for (unsigned i=0;i<unsigned(size);++i) response[remaining+i]=response[48+i];
        remaining+=unsigned(size);
    }
    template<class Backend>
    void feed(Backend &io,const uint8_t *src,unsigned n,uint64_t now) {
        if (!n) return;
        if (remaining) { fail(now);used=0;discard=false;return; }
        for (unsigned i=0;i<n;++i) {
            const uint8_t c=src[i];
            if (c=='\n') {
                // Never execute one line of a pipelined packet.
                if (i+1!=n) fail(now); else dispatch(io,now);
                clear(input,sizeof input);used=0;discard=false;
                return;
            }
            if (c<0x20 || c>0x7e || used==sizeof input) { discard=true;invalidate(); }
            else if (!discard) input[used++]=c;
        }
    }
};
} // namespace erhai_usb
