// SPDX-License-Identifier: BSD-2-Clause-Patent
// Additional 3C-6 *numeric* snapshots carried by the existing 128-byte Note.
// These counters are untrusted. They never select a job or change GPU state.
#pragma once
namespace erhai_detail {
enum Page : unsigned { Paths, Surfaces, Errors, Delivery, RB4Checks,
#ifdef ERHAI_IPADOS27
    Artwork,
#endif
    Pages };
enum Check : unsigned { Checked, NewSeed, OnlyBR, OnlyG, Both, Retry, SampleFailed, SubmitFailed, Refreshed,
    LinearTarget, UnexpectedLayout, SampleView, ViewError, FragmentBind, ComputeBind,
    VertexBind, CopyTexture, CopyBuffer, ArgHandle, MipCall, RoleReject, ShapeReject,
    PlaneG, PlaneBR, OtherPlane, LastView, LastUsage, LastRejectedFormat, CheckCount };
constexpr uint32_t Base=0x45364310;
constexpr unsigned Width=29;
enum Path : unsigned {
    Route, Attempts, LastPathError, DarwinError, ContainerError, JobError,
    MetalError, Deferred, Terminal, WithConstants, WithLinked, WithTables,
    Stitched, RawAir, DiskCorrupt, StoreBusy, LastSlowId, LastSlowUs,
    LastSlowFlags, LastSlowMode, StoreStatus, NoKey, GroupError, PathCount
};
enum Surface : unsigned {
    Import, Unsupported, Shadow, Direct, FourCC, Pixel, WidthPx, HeightPx, Pitch,
    ColorTagged, PlaneCompression, MetaSamples, Read, ReadZero, ReadWhite,
    ReadMixed, ReadUnknown, ReadPixel, ReadWidth, ReadHeight, Load, Clear,
    ClearWhite, ClearZero, Discard, Blend, Masked, Stored, SurfaceCount
};
enum DeliveryWord : unsigned {
    JobStat, RB4Requested, RB4Write, RB4Encoded, RB4Published, RB4Failed,
    ImportNil, TextureNil, ViewNil, PipelineNil, LastRejectFmt, LastRejectWhy,
    SubmitOk, SubmitError, IconTarget, IconPublished, IconZero, IconMixed, IconOther,
    IconPitch, IconFormat, IconSize, IconMask, IconView, IconRB4, IconClear, IconBlend,
    IconOverride, IconStore, DeliveryCount
};
static_assert(CheckCount<=Width && DeliveryCount<=Width && PathCount<=Width && SurfaceCount<=Width, "ABI payload");
// Local correlation with an offline library inventory, never log strings.
inline uint32_t nameId(const char *s) {
    if (!s) return 0;
    uint32_t h=2166136261u;
    for (unsigned i=0; i<256 && s[i]; ++i) h=(h^uint8_t(s[i]))*16777619u;
    return h;
}
#ifdef ERHAI_METAL_PLUGIN
inline uint32_t category(const char *s) {
    if (!s) return 0;
    if (strstr(s,"unbound visible_function_table")) return 1;
    if (strstr(s,"external/linked function")) return 2;
    if (strstr(s,"required Metal function constant")) return 3;
    if (strstr(s,"entry argument metadata")) return 4;
    if (strstr(s,"unsupported") || strstr(s,"unhandled")) return 5;
    return 6;
}
#endif
// Sample a bounded grid of a successful copy. Never inspect padding.
// Class 1 and 2 describe the samples, not a claim about the whole layer.
inline unsigned sample(const uint8_t *p,uint64_t w,uint64_t h,uint64_t stride,
                       uint64_t span,unsigned bytes) {
    if (!p || !w || !h || w>4096 || h>4096 || (bytes!=4 && bytes!=8) ||
        stride<w*bytes || stride>65536 || span<(h-1)*stride+w*bytes) return 0;
    bool zero=true,white=true;
    for (unsigned j=0;j<8;++j) {
        for (unsigned i=0;i<8;++i) {
            const uint8_t *q=p+((h-1)*j/7)*stride+((w-1)*i/7)*bytes;
            if (bytes==4) {
                zero &= q[3]==0;
                white &= (q[0]&q[1]&q[2]&q[3])==255;
            } else {
                uint16_t v[4];memcpy(v,q,sizeof v);
                zero &= (v[3]&0x7fffu)==0;
                for (auto x:v) white &= x==0x3c00;
            }
            if (!zero && !white) return 3;
        }
    }
    return zero?1u:2u;
}

// One compact timing row per cold compositor request. All timestamps
// are microseconds in CLOCK_UPTIME_RAW, comparable to offer_us. No raw
// function constants, shader data, user pointers or file names.
constexpr uint32_t AirTag=0x45364321;
enum AirWord : unsigned {
    Serial, Function, Flags, Shape, FcCount, FcId, Stage,
    ThreadLo, ThreadHi, QueryLo, QueryHi, BeginLo, BeginHi, EndLo, EndHi,
    DoneLo, DoneHi, Key0, Key1, Key2, Key3, Pack, Disk, Recheck, Compile,
    Store, Result, Lost, HasKey
};
static_assert(HasKey+1==Width,"air note");
enum AirResult : unsigned { Built=1, SavedByRecheck, InFlight, Warm, Unavailable };
constexpr int Untried=-99;
struct AirQueue {
    struct Slot { uint32_t state,pid,v[Width]; };
    Slot rows[64];
    uint32_t lost,pending;
    bool put(uint32_t owner,const uint32_t *v) {
        for (auto &s:rows) {
            uint32_t empty=0;
            if (!__atomic_compare_exchange_n(&s.state,&empty,1u,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))continue;
            s.pid=owner;
            memcpy(s.v,v,sizeof s.v);
            __atomic_fetch_add(&pending,1u,__ATOMIC_RELEASE);
            __atomic_store_n(&s.state,2u,__ATOMIC_RELEASE);
            return true;
        }
        __atomic_fetch_add(&lost,1u,__ATOMIC_RELAXED);
        return false;
    }
    uint32_t take(uint32_t *v) {
        if (!__atomic_load_n(&pending,__ATOMIC_ACQUIRE))return 0;
        for (auto &s:rows) {
            uint32_t ready=2;
            if (!__atomic_compare_exchange_n(&s.state,&ready,3u,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))continue;
            const uint32_t pid=s.pid;
            memcpy(v,s.v,sizeof s.v);
            __atomic_store_n(&s.state,0u,__ATOMIC_RELEASE);
            __atomic_fetch_sub(&pending,1u,__ATOMIC_RELEASE);
            return pid;
        }
        return 0;
    }
};
#ifdef ERHAI_METAL_PLUGIN
inline AirQueue airQueue{};
#else
// Separate late archives are linked with hidden visibility. An inline
// variable can leave the producer and reader using different queues.
extern AirQueue airQueue;
#endif
// The 24A446 fragment declares 60 numbered bool/uchar/ucharN constants
// (68 bytes). Do not send arbitrary argument blocks or image content.
// '-' means that the function does not declare this index.
constexpr char QcLayout[]="b--1b1-bbbbbbbbbbbbbbbbbbbbb11-11-111bbbbbbb--b1111111111114422bb11";
constexpr uint32_t QcTag=0x45364322;
constexpr unsigned QcWidth=68;
static_assert(sizeof(QcLayout)==68 && 12+QcWidth/4==Width,"24A446 note");
#ifdef ERHAI_METAL_PLUGIN
inline AirQueue qcQueue{};
template<class Req> inline bool qcRecipe(const Req &req,const uint8_t *key,unsigned shape,unsigned stage,
                                        unsigned serial,unsigned fcId,uint32_t *out) {
    if (!key || !req.function_name || strcmp(req.function_name,"fixed_frag_lph_cph") ||
        stage!=2 || req.flags!=0x123 || shape!=0x41 || req.func_constant_count!=60 ||
        !req.func_constants)return false;
    unsigned n=0,k=0;
    auto *bytes=reinterpret_cast<uint8_t *>(out+12);
    for(unsigned i=0;i<sizeof(QcLayout)-1;++i) {
        char c=QcLayout[i];
        if(c=='-')continue;
        if(k>=60)return false;
        const auto &fc=req.func_constants[k++];
        const unsigned width=c=='b'?1u:unsigned(c-'0');
        const unsigned type=c=='b'?1u:3u|(width>1?width<<8:0u);
        if(fc.index!=i || fc.type!=type || fc.size!=width || n+width>QcWidth)return false;
        memcpy(bytes+n,fc.data,width);n+=width;
    }
    if(n!=QcWidth || k!=60)return false;
    out[0]=serial;out[1]=req.flags;out[2]=nameId(req.function_name);out[3]=fcId;
    memcpy(out+4,key,32);
    return true;
}
#else
extern AirQueue qcQueue;
#endif

inline uint64_t airTime(const uint32_t *v,unsigned lo) {
    return v[lo] | (uint64_t(v[lo+1])<<32);
}
#ifdef ERHAI_METAL_PLUGIN
struct AirTiming {
    uint32_t words[Width];
    void stamp(unsigned index,uint64_t value) {
        words[index]=uint32_t(value);words[index+1]=uint32_t(value>>32);
    }
    template <class Req>
    void publish(const Req &req,const uint8_t *key,uint32_t stage,uint32_t shape,
                 uint64_t tid,unsigned result) {
        static uint32_t sequence;
        words[Serial]=__atomic_add_fetch(&sequence,1u,__ATOMIC_RELAXED);
        words[Function]=nameId(req.function_name);
        words[Flags]=req.flags;words[Stage]=stage;words[Shape]=shape;
        words[FcCount]=req.func_constant_count;
        // Trace the exact, sorted runtime list. This ID is diagnostic only
        // and must never substitute for nm_air_cache_compute_key.
        uint32_t id=2166136261u;
        auto mix=[&](uint32_t x){id=(id^x)*16777619u;};
        for(unsigned i=0;i<req.func_constant_count && req.func_constants;++i) {
            const auto &c=req.func_constants[i];mix(c.index);mix(c.type);mix(c.size);
            const auto n=c.size && c.size<=sizeof(c.data)?c.size:sizeof(c.data);
            for(unsigned j=0;j<n;++j)mix(c.data[j]);
        }
        words[FcId]=id;
        if(key){memcpy(words+Key0,key,16);words[HasKey]=1;}
        stamp(ThreadLo,tid);stamp(DoneLo,erhai_health::now()/1000);
        words[Result]=result;words[Lost]=__atomic_load_n(&airQueue.lost,__ATOMIC_RELAXED);
        airQueue.put(1,words);
        uint32_t recipe[Width]{};
        if ((result==Built || result==Warm || result==SavedByRecheck) && words[Compile]==0 &&
            qcRecipe(req,key,shape,stage,words[Serial],words[FcId],recipe))
            qcQueue.put(1,recipe);
    }
};
#endif

#ifndef ERHAI_METAL_PLUGIN
struct Snapshot {
    uint32_t pid,words[Width],busy;
    void put(uint32_t owner,const uint32_t *v) {
        if (__atomic_exchange_n(&busy,1u,__ATOMIC_ACQUIRE)) return;
        memcpy(words,v,sizeof words);
        pid=owner;
        __atomic_store_n(&busy,0u,__ATOMIC_RELEASE);
    }
    uint32_t copy(uint32_t *out) {
        if (__atomic_exchange_n(&busy,1u,__ATOMIC_ACQUIRE)) return 0;
        uint32_t owner=pid;
        if (owner) memcpy(out,words,sizeof words);
        __atomic_store_n(&busy,0u,__ATOMIC_RELEASE);
        return owner;
    }
};
extern Snapshot reports[erhai_health::Roles][Pages];
inline bool accept(erhai_health::Role r,uint32_t owner,uint32_t kind,uint32_t count,const uint32_t *w) {
    if (r==erhai_health::Compositor && owner && kind==2 && count==Width+1 && w && w[0]==QcTag)
        return qcQueue.put(owner,w+1);
    if (r==erhai_health::Compositor && owner && kind==2 && count==Width+1 && w && w[0]==AirTag)
        return airQueue.put(owner,w+1);
    if (!owner || r==erhai_health::Other || unsigned(r)>=erhai_health::Roles ||
        kind!=2 || count!=Width+1 || !w || w[0]<Base || w[0]-Base>=Pages) return false;
#ifdef ERHAI_IPADOS27
    if (w[0]==Base+Artwork && r!=erhai_health::Icons) return false;
#endif
    reports[r][w[0]-Base].put(owner,w+1);
    return true;
}
#else
static uint32_t detail[Pages][Width],pending,seq,errorBusy;
static uint64_t next;
static inline bool active() {return erhai_health::current()!=erhai_health::Other;}
static inline void mark(Page page) { __atomic_fetch_or(&pending,1u<<page,__ATOMIC_RELEASE); }
static inline void set(Page page,unsigned i,uint32_t v) {
    __atomic_store_n(&detail[page][i],v,__ATOMIC_RELAXED);
    mark(page);
}
static inline void inc(Page page,unsigned i) {
    __atomic_fetch_add(&detail[page][i],1u,__ATOMIC_RELAXED);
    mark(page);
}
static inline uint32_t get(Page page,unsigned i) {
    return __atomic_load_n(&detail[page][i],__ATOMIC_RELAXED);
}
// Status magnitude, Metal stage, request shape and reason, each in one byte.
// The last seven terminal failures and most recent deferred example
// can be followed across the ordinary compact BootLog snapshots.
static inline void failure(const char *fn,int rc,uint32_t stage,uint32_t flags,
                           unsigned shape,const char *reason,bool deferred) {
    if (!active()) return;
    const uint32_t signature=(uint32_t(0)-uint32_t(rc))&255u;
    const uint32_t key=signature | ((stage&255u)<<8) | ((shape&255u)<<16) | (category(reason)<<24);
    if (deferred) {
        inc(Paths,Deferred);
        set(Paths,23,nameId(fn));set(Paths,24,key);
        return;
    }
    inc(Paths,Terminal);
    // Count each failure even if publishing the bounded detail would block.
    if (__atomic_exchange_n(&errorBusy,1u,__ATOMIC_ACQUIRE)) return;
    const unsigned i=(seq%7)*4;
    detail[Errors][i+1]=nameId(fn);detail[Errors][i+2]=key;detail[Errors][i+3]=flags;
    detail[Errors][i]=++seq;
    __atomic_store_n(&errorBusy,0u,__ATOMIC_RELEASE);
    mark(Errors);
}
extern "C" int erhai_metal_detail(uint32_t *);
extern "C" int erhai_metal_detail(uint32_t *out) {
    if (airQueue.take(out+3)) {
        out[0]=2;out[1]=Width+1;out[2]=AirTag;return 1;
    }
    if (qcQueue.take(out+3)) {
        out[0]=2;out[1]=Width+1;out[2]=QcTag;return 1;
    }
    unsigned bits=__atomic_load_n(&pending,__ATOMIC_ACQUIRE);
    if (!bits) return 0;
    const auto t=erhai_health::now();
    uint64_t due=__atomic_load_n(&next,__ATOMIC_RELAXED);
    if (t<due || !__atomic_compare_exchange_n(&next,&due,t+50000000ULL,false,
                                            __ATOMIC_RELAXED,__ATOMIC_RELAXED)) return 0;
#if defined(ERHAI_IPADOS27) && defined(__OBJC__)
    // Piggyback counters on the existing 50 ms note rotation. No extra
    // connection, callbacks into rendering, or polling while idle.
    if (erhai_health::current()==erhai_health::Icons && (bits&(1u<<Delivery))) {
        static Class<ErhaiArtworkReader> source =
            (Class<ErhaiArtworkReader>)NSClassFromString(@"ErhaiArtworkSnapshot");
        uint32_t sample[Width]{};
        [source erhaiCopyArtworkCounters:sample capacity:Width];
        for (unsigned i=0;i<Width;i++) {
            if (get(Artwork,i)!=sample[i]) {
                set(Artwork,i,sample[i]);
                bits|=1u<<Artwork;
            }
        }
    }
#endif
    // A terminal error has priority. Rotate snapshots without increasing the note rate.
    static unsigned last=Surfaces;
    const unsigned prev=__atomic_load_n(&last,__ATOMIC_RELAXED);
    unsigned page=Errors;
    if (!(bits&(1u<<Errors))) {
        for (unsigned delta=1;delta<=Pages;++delta) {
            const unsigned candidate=(prev+delta)%Pages;
            if (bits&(1u<<candidate)) {page=candidate;break;}
        }
    }
    if (page!=Errors) __atomic_store_n(&last,page,__ATOMIC_RELAXED);
    if (page==Errors && __atomic_exchange_n(&errorBusy,1u,__ATOMIC_ACQUIRE)) return 0;
    __atomic_fetch_and(&pending,~(1u<<page),__ATOMIC_ACQ_REL);
    out[0]=2;out[1]=Width+1;out[2]=Base+page;
    if (page==Errors) {
        memcpy(out+3,detail[Errors],sizeof detail[Errors]);
        __atomic_store_n(&errorBusy,0u,__ATOMIC_RELEASE);
    } else for (unsigned i=0;i<Width;++i) out[i+3]=get(Page(page),i);
    return 1;
}
#endif
}
