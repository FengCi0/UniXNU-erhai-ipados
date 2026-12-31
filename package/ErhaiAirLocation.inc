// SPDX-License-Identifier: BSD-2-Clause-Patent
// This is inserted into the private iOS plugin after its standard cache picker.
// Never reuse a writable cache across different service UIDs. Never replace an
// explicit override. Keep SpringBoard and WidgetRenderer on their working roots.
// Do not call into the container manager synchronously while a pipeline
// compiler holds its lock. The system resolves the agent's own group and
// salt. A nil URL is retryable. Never replace the process' cached defaults.
static void erhaiIconStoreProbe(unsigned attempt) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,attempt ? 3LL*NSEC_PER_SEC : 0),
                   dispatch_get_global_queue(QOS_CLASS_UTILITY,0), ^{
        @autoreleasepool {
            using namespace erhai_detail;
            if (erhai_health::current()!=erhai_health::Icons || geteuid()!=276) return;
            Class cls=NSClassFromString(@"ISDefaults");
            SEL getURL=NSSelectorFromString(@"cacheURL");
            unsigned created=0;
            int rc=ENOTSUP;
            id defaults=cls?[[cls alloc] init]:nil;
            if ([defaults respondsToSelector:getURL]) {
                id url=((id (*)(id,SEL))objc_msgSend)(defaults,getURL);
                rc=ENOENT;
                if ([url isKindOfClass:NSURL.class] && [(NSURL *)url isFileURL]) {
                    NSString *parent=@"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache/Library/Caches";
                    NSString *path=[(NSURL *)url path];
                    if ([path hasPrefix:@"/var/"]) path=[@"/private" stringByAppendingString:path];
                    NSString *root=[parent stringByAppendingPathComponent:@"com.apple.IconsCache"];
                    rc=EXDEV;
                    if ([path.stringByDeletingLastPathComponent isEqualToString:root]) {
                        rc=erhai_cache::iconStore(parent.fileSystemRepresentation,
                                                  path.lastPathComponent.fileSystemRepresentation,created);
                    }
                }
            }
            set(Paths,StoreStatus,((attempt+1u)<<24)|(created<<16)|(uint32_t(rc)&65535u));
            if (!attempt && rc==ENOENT) erhaiIconStoreProbe(1);
        }
    });
}

static const char *nm_v2_air_cache_dir(void) {
    using namespace erhai_detail;
    const auto role=erhai_health::current();
    const char *requested=getenv("NATIVE_METAL_CACHE_DIR");
    if (nm_v2_disk_cache_disabled() || (requested && *requested) ||
        (role!=erhai_health::Compositor && role!=erhai_health::Icons)) {
        const char *picked=nm_erhai_fallback_dir();
        if (active() && requested && *requested && picked && get(Paths,Route)!=erhai_cache::Explicit)
            set(Paths,Route,erhai_cache::Explicit);
        return picked;
    }
    static char published[1024]={};
    static uint32_t ready=0,trying=0;
    static uint64_t retryAt=0;
    if (__atomic_load_n(&ready,__ATOMIC_ACQUIRE)) return published;
    const auto t=erhai_health::now();
    if (t>=__atomic_load_n(&retryAt,__ATOMIC_RELAXED) &&
        !__atomic_exchange_n(&trying,1u,__ATOMIC_ACQUIRE)) {
        if (!__atomic_load_n(&ready,__ATOMIC_ACQUIRE) &&
            t>=__atomic_load_n(&retryAt,__ATOMIC_RELAXED)) {
            @autoreleasepool {
                inc(Paths,Attempts);
                const bool bb=role==erhai_health::Compositor;
                const char *job=bb?"com.apple.backboardd":"com.apple.iconservicesagent";
                char darwin[1024]={};
                const size_t n=confstr(_CS_DARWIN_USER_CACHE_DIR,darwin,sizeof darwin);
                const char *base=(n>1 && n<=sizeof darwin)?darwin:nullptr;
                const char *user=NSSearchPathForDirectoriesInDomains(
                    NSCachesDirectory,NSUserDomainMask,YES).firstObject.fileSystemRepresentation;
                // Only these two 24A446 jobs try their own app-specific cache.
                // A failed access is recorded and never triggers a permission change.
                auto attempt=[&](const char *parent,const char *sub,erhai_cache::Route route,
                                 Path error,bool flat=false) {
                    const int rc=erhai_cache::probe(parent,sub,flat,published,sizeof published);
                    set(Paths,error,uint32_t(rc));
                    if (rc) {set(Paths,LastPathError,uint32_t(rc));return false;}
                    set(Paths,Route,route);
                    set(Paths,LastPathError,0);
                    return true;
                };
                const char *mobile="/private/var/mobile/Library/Caches";
                const bool mobileJob=(bb && geteuid()==501) || (!bb && geteuid()==276);
                // Probe only the assigned IconServices directory. Opening the
                // shared parent for enumeration returned EPERM on both v6 boots.
                const char *iconRoot="/private/var/mobile/Library/Caches/com.apple.iconservicesagent";
                const char *metalRoot="/private/var/mobile/Library/Caches/com.apple.metal";
                const char *group="/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache/Library/Caches";
                if (!bb && mobileJob) {
                    if (get(Paths,Attempts)==1) erhaiIconStoreProbe(0);
                    // Distinguish a missing job directory from failure to create
                    // a shard or write a file below it. Never enumerate Caches.
                    struct stat st{};
                    const int miss=::lstat(iconRoot,&st);
                    set(Delivery,JobStat,miss ? uint32_t(errno) :
                        !S_ISDIR(st.st_mode) ? ENOTDIR : st.st_uid==geteuid() ? 0 : EACCES);
                }
                const bool ok=(!bb && mobileJob && attempt(iconRoot,nullptr,erhai_cache::Service,JobError)) ||
                    attempt(base,nullptr,erhai_cache::Darwin,DarwinError) ||
                    attempt(user,job,erhai_cache::Container,ContainerError) ||
                    (bb && mobileJob && attempt(mobile,job,erhai_cache::Service,JobError)) ||
                    (!bb && mobileJob && attempt(group,job,erhai_cache::Group,GroupError)) ||
                    attempt(base,"com.apple.metal",erhai_cache::Metal,MetalError,true) ||
                    attempt(user,"com.apple.metal",erhai_cache::Metal,MetalError,true) ||
                    (mobileJob && attempt(metalRoot,nullptr,erhai_cache::Metal,MetalError,true));
                if (ok) __atomic_store_n(&ready,1u,__ATOMIC_RELEASE);
                else {
                    const uint64_t interval=get(Paths,Attempts)<4?5000000000ULL:60000000000ULL;
                    __atomic_store_n(&retryAt,t+interval,__ATOMIC_RELAXED);
                }
            }
        }
        __atomic_store_n(&trying,0u,__ATOMIC_RELEASE);
    }
    if (__atomic_load_n(&ready,__ATOMIC_ACQUIRE)) return published;
    return nm_erhai_fallback_dir();
}
