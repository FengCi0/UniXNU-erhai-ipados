// SPDX-License-Identifier: BSD-2-Clause-Patent
// Inside _finalizeShadowEntriesAfterRetire, AFTER the failed/timeout exits.
// The two shadow BOs are reserved by the existing physical-range coordinator.
// Never run two independent lock/copy/unlock sequences on a single surface.
        if ((e->_accessFlags & kNMV2ShadowAccessShadowWrite) && r->_iosurface &&
            erhai_health::current()==erhai_health::Widget &&
            IOSurfaceGetPixelFormat(r->_iosurface)==0x5f524234u) {
            using namespace erhai_detail;
            NMV2IoSurfaceShadowRoot *parts[2]={nil,nil};
            BOOL duplicate=NO;
            for (NMV2ShadowSyncEntry *s in entries) {
                NMV2IoSurfaceShadowRoot *q=s?s->_root:nil;
                if (!q || !q->_iosurface || !(s->_accessFlags & kNMV2ShadowAccessShadowWrite) ||
                    q->_physRange.iosurfaceId!=r->_physRange.iosurfaceId) continue;
                if (q->_plane>=2 || parts[q->_plane]) {duplicate=YES;break;}
                parts[q->_plane]=q;
            }
            NMV2IoSurfaceShadowRoot *g=parts[0], *br=parts[1];
            // Only plane zero publishes. An orphaned plane is an error.
            if (!duplicate && br && g && r==br) continue;
            auto publish=[&]() -> bool {
                if (duplicate || !g || !br || !_dev || !g->_physRange.iosurfaceId ||
                    !g->_res.cpu_ptr || !br->_res.cpu_ptr) return false;
                IOSurfaceRef surf=g->_iosurface;
                const size_t w=IOSurfaceGetWidth(surf), h=IOSurfaceGetHeight(surf);
                if (h!=g->_planeHeight || h!=br->_planeHeight ||
                    g->_lastRowCopyBytes<w || br->_lastRowCopyBytes<w*2 ||
                    IOSurfaceGetPlaneCount(surf)!=2 ||
                    IOSurfaceGetBytesPerElementOfPlane(surf,0)!=1 ||
                    IOSurfaceGetBytesPerElementOfPlane(surf,1)!=2) return false;
                const erhai_rb4::Transfer plan{w,h,
                    {size_t(g->_physRange.relOffset),g->_origBpr,w},
                    {size_t(br->_physRange.relOffset),br->_origBpr,2*w}};
                if (!plan.fits(IOSurfaceGetAllocSize(surf)) ||
                    plan.g.end(h)-plan.g.offset>g->_physRange.byteExtent ||
                    plan.br.end(h)-plan.br.offset>br->_physRange.byteExtent) return false;
                for (auto q : parts) {
                    [_shadowCond lock];
                    while (!_shadowClosing && !q->_faulted &&
                           ![self _hasFaultedDirectRangeOverlappingLocked:q->_physRange] &&
                           [self _hasInFlightDirectAccessOverlappingLocked:q->_physRange
                                                            writesOnly:NO skipLeaseId:0ULL])
                        [_shadowCond wait];
                    const BOOL bad=_shadowClosing || q->_faulted ||
                        [self _hasFaultedDirectRangeOverlappingLocked:q->_physRange];
                    [_shadowCond unlock];
                    if (bad || nm_v2_resource_prepare_cpu_read(_dev,q->_res.token_id,
                            q->_res.token_generation,q->_res.token_kind,q->_res.token_flags)!=NM_V2_OK)
                        return false;
                }
                const std::vector<NMV2PhysRange> ranges{g->_physRange,br->_physRange};
                NMV2DirectRootCpuScope scope{};
                if ([self _beginDirectCpuCacheScopeForRanges:ranges extraTokens:{} skipLeaseId:0ULL
                    isCpuWrite:YES doPrepareCpuRead:YES outScope:&scope outHasAlias:nullptr]!=NM_V2_OK)
                    return false;
                bool copied=false, unlocked=false;
                uint32_t seed=0;
                if (IOSurfaceLock(surf,0,nullptr)==kIOReturnSuccess) {
                    auto base=static_cast<uint8_t *>(IOSurfaceGetBaseAddress(surf));
                    const auto size=IOSurfaceGetAllocSize(surf);
                    if (base && plan.fits(size) &&
                        base+plan.g.offset==IOSurfaceGetBaseAddressOfPlane(surf,0) &&
                        base+plan.br.offset==IOSurfaceGetBaseAddressOfPlane(surf,1)) {
                        copied=plan.publish(base,size,(const uint8_t *)g->_res.cpu_ptr,
                            g->_shadowViewBytes,g->_shadowBpr,(const uint8_t *)br->_res.cpu_ptr,
                            br->_shadowViewBytes,br->_shadowBpr);
                    }
                    unlocked=IOSurfaceUnlock(surf,0,&seed)==kIOReturnSuccess;
                }
                if (copied) [self _endDirectCpuCacheScope:scope writeRanges:ranges writeExtraTokens:{}];
                else [self _endDirectCpuCacheScope:scope writeRanges:{} writeExtraTokens:{}];
                if (!copied || !unlocked) return false;
                [_shadowCond lock];
                for (auto q : parts) {
                    q->_lastSyncedSeed=seed;
                    q->_shadowHasValidData=YES;
                    q->_directNeedsCpuClean=YES;
                }
                [_shadowCond unlock];
                _diagShadowWritebackCount.fetch_add(2ULL,std::memory_order_relaxed);
                return true;
            };
            if (publish()) inc(Delivery,RB4Published);
            else {
                inc(Delivery,RB4Failed);
                [_shadowCond lock];
                for (auto q : parts) if (q) q->_shadowHasValidData=NO;
                [_shadowCond unlock];
                if (!firstErr) firstErr=nm_make_error(NM_V2_ERR_BACKEND,@"Erhai RB4 pair publication failed");
            }
            continue;
        }
