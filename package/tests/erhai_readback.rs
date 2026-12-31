#[test]
fn erhai_3c5_cpu_readback() {
    let mut dev = core::ptr::null_mut();
    assert_eq!(nm_v2_device_create(0, &mut dev), NM_V2_OK);
    let mut a = NmV2ResourceInfo::default();
    let mut b = NmV2ResourceInfo::default();
    let mut view = NmV2ResourceInfo::default();
    for output in [&mut a, &mut b] {
        assert_eq!(nm_v2_resource_alloc(dev,ResourceKind::Buffer as u16,
            8192,4096,0,0,0,0,0,output),NM_V2_OK);
    }
    assert_eq!(nm_v2_resource_create_view(dev,a.token_id,a.token_generation,a.token_kind,a.token_flags,
             ResourceKind::Buffer as u16,0,4096,0,0,0,0,&mut view),NM_V2_OK);
    let wait=|r:&NmV2ResourceInfo| {
        let mut flag=9u32;
        let rc=nm_erhai_readback_fence(dev,r.token_id,r.token_generation,r.token_kind,r.token_flags,&mut flag);
        assert_eq!(rc,NM_V2_OK);
        flag
    };
    assert_eq!(wait(&a),0);
    assert_eq!(wait(&view),0);
    let mut flag=9;
    assert_eq!(nm_erhai_readback_fence(dev,0,0,0,0,&mut flag),NM_V2_ERR_INVALID_ARG);
    assert_eq!(nm_erhai_readback_fence(dev,a.token_id,a.token_generation+1,a.token_kind,
              a.token_flags,&mut flag),NM_V2_ERR_PLAN);
    for (writer, reader) in [(&view,&a),(&a,&view),(&view,&view)] {
        let mut batch=core::ptr::null_mut();
        assert_eq!(nm_v2_batch_create(dev,&mut batch),NM_V2_OK);
        assert_eq!(nm_v2_batch_blit_fill_buffer(batch,writer.token_id,writer.token_generation,
                writer.token_kind,writer.token_flags,0,64,0x90ab2c03),NM_V2_OK);
        let mut fence=0u64;
        assert_eq!(nm_v2_batch_commit(dev,batch,&mut fence),NM_V2_OK);
        assert_eq!(wait(&b),0,"unrelated BO must not wait");
        assert_eq!(wait(reader),1,"newly submitted use must be retired first");
        assert_eq!(wait(reader),0,"repeat read already retired");
        nm_v2_batch_destroy(batch);
    }
    for r in [&view,&a,&b] {
        assert_eq!(nm_v2_resource_destroy(dev,r.token_id,r.token_generation,r.token_kind,r.token_flags),NM_V2_OK);
    }
    nm_v2_device_destroy(dev);
}
