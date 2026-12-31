#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build a smaller APFS seed on a private, sparse, Mac disk image only.
Refuse any other store. Never attach the original. Never initialize a device.
"""
import argparse, hashlib, json, os, plistlib, re, shutil, struct, subprocess, sys
import tempfile, time, uuid, zlib
from pathlib import Path
import erhai_layout as g
from erhai_layout import require, sha

OFF=1024*1024
APFS=uuid.UUID('7c3457ef-0000-11aa-aa11-00306543ecac').bytes_le
TARGET=g.PAGES*g.B
HD='/usr/bin/hdiutil'
DU='/usr/sbin/diskutil'


def local_gpt(path,raw,packed):
    """Host-only outer GPT for diskutil. RAW file devices default to 512-byte logical sectors."""
    logical,regions=packed.regions(raw)
    require(logical==256*g.GIB and len(regions)>0,'unexpected original capacity')
    root=bytes(regions[0][1][:4096])
    require(root[32:36]==b'NXSB' and struct.unpack_from('<IQ',root,36)==(4096,logical//4096),'APFS original')
    size=logical+OFF*2
    sectors=size//512
    entries=bytearray(128*128)
    guid=uuid.uuid4().bytes_le
    struct.pack_into('<16s16sQQQ72s',entries,0,APFS,uuid.uuid4().bytes_le,OFF//512,
                     (OFF+logical)//512-1,0,'DbrCopy'.encode('utf-16le'))
    def hdr(own,other,arr):
        h=bytearray(struct.pack('<8sIIIIQQQQ16sQIII',b'EFI PART',65536,92,0,0,own,other,34,
                                sectors-34,guid,arr,128,128,zlib.crc32(entries)))
        struct.pack_into('<I',h,16,zlib.crc32(h))
        return h.ljust(512,b'\0')
    with path.open('xb') as f:
        f.truncate(size)
        m=bytearray(512)
        struct.pack_into('<B3sB3sII',m,446,0,b'\0\2\0',0xee,b'\xff'*3,1,sectors-1)
        m[510:]=b'\x55\xaa'
        f.write(m+hdr(1,sectors-1,2)+entries)
        for start,data in regions:
            f.seek(OFF+start);f.write(data)
        f.seek(size-512-len(entries))
        f.write(entries+hdr(sectors-1,1,sectors-33))
        f.flush();os.fsync(f.fileno())
    return str(uuid.UUID(bytes=root[72:88])).upper()


def plist(*cmd):
    return plistlib.loads(subprocess.check_output(cmd,timeout=60))


def check_disk(path,physical,member):
    require(re.fullmatch('disk[1-9][0-9]*',physical) and member==physical+'s1','device path')
    images=plist(HD,'info','-plist')['images']
    matches=[i for i in images if Path(i.get('image-path','')).resolve()==path.resolve()]
    require(len(matches)==1,'exactly one private sparse image')
    entities={v.get('dev-entry') for v in matches[0]['system-entities']}
    require({'/dev/'+x for x in (physical,member)} <= entities,'device is not our attached image')
    disk=plist(DU,'info','-plist',physical)
    part=plist(DU,'info','-plist',member)
    require(disk['VirtualOrPhysical']=='Virtual' and disk['BusProtocol']=='Disk Image' and
            disk['DeviceBlockSize']==512 and disk['TotalSize']==path.stat().st_size and disk['WholeDisk'],
            'expected our virtual image only')
    require(part['ParentWholeDisk']==physical and part['PartitionMapPartitionOffset']==OFF and
            not part['WholeDisk'] and not part.get('MountPoint'),'target is not our private unmounted image partition')
    return part['TotalSize']


def apfs(physical,uuid_expected,volume_expected):
    dev=physical+'s1'
    for _ in range(20):
        cs=plist(DU,'apfs','list','-plist')['Containers']
        matches=[c for c in cs if [s.get('DeviceIdentifier') for s in c.get('PhysicalStores',[])]==[dev]]
        if matches:break
        time.sleep(.4)
    require(len(matches)==1,'ambiguous APFS')
    c=matches[0]
    require(c['APFSContainerUUID'].upper()==uuid_expected and len(c['Volumes'])==1 and
        [v.get('APFSVolumeUUID','').upper() for v in c['Volumes']]==[volume_expected] and
        not c['Volumes'][0].get('MountPoint'),'APFS UUID or volume mismatch')
    return c['CapacityCeiling']


def resize_copy(path,expected,vol):
    info=plist(HD,'attach','-imagekey','diskimage-class=CRawDiskImage','-nomount','-nobrowse','-noautofsck','-plist',str(path))
    disks=[x['dev-entry'] for x in info['system-entities'] if x.get('content-hint')=='GUID_partition_scheme']
    require(len(disks)==1 and re.fullmatch('/dev/disk[1-9][0-9]*',disks[0]),'GPT attachment')
    parent=disks[0].split('/')[-1]
    dev=parent+'s1'
    try:
        require(apfs(parent,expected,vol)==256*g.GIB, 'initial image size')
        require(check_disk(path,parent,dev)==256*g.GIB, 'image geometry changed')
        print('PASS hdiutil reports unmounted private virtual store with matching APFS identities',flush=True)
        limits=plist(DU,'apfs','resizeContainer',dev,'limits','-plist')
        print('Resize limits', {k:v for k,v in limits.items() if isinstance(v,int)})
        require(check_disk(path,parent,dev)==256*g.GIB,'target drift')
        subprocess.run([DU,'apfs','resizeContainer',dev,str(TARGET)+'B'],check=True,timeout=500)
        require(check_disk(path,parent,dev)==TARGET and apfs(parent,expected,vol)==TARGET,'shrunk capacity')
    finally:
        subprocess.run([HD,'detach',disks[0]],timeout=65,check=True)


def repack(path,dest,packed,uid):
    a=path.parent/'container.raw'
    with path.open('rb',buffering=0) as f,a.open('xb') as out:
        f.seek(1024)
        typ,_,lo,hi,_,_=struct.unpack('<16s16sQQQ72s',f.read(128))
        require(typ==APFS and lo*512==OFF and (hi+1-lo)*512==TARGET,'foreign partition')
        f.seek(OFF);header=f.read(4096)
        require(header[32:36]==b'NXSB' and struct.unpack_from('<IQ',header,36)==(4096,g.PAGES) and
                str(uuid.UUID(bytes=header[72:88])).upper()==uid,'wrong APFS block count')
        out.truncate(TARGET)
        regions=list(packed.data_ranges(f,path.stat().st_size))
        require(0 < sum(end-start for start,end in regions)<512*1024**2,'unexpected allocated bytes')
        for lo,hi in regions:
            lo=max(lo,OFF);hi=min(hi,OFF+TARGET)
            if hi<=lo:continue
            f.seek(lo);out.seek(lo-OFF)
            while hi>lo:
                data=f.read(min(4*1024**2,hi-lo))
                require(data,'raw image EOF')
                out.write(data);lo+=len(data)
    require(a.stat().st_size==TARGET and a.stat().st_blocks*512<=512*1024**2,'raw sparse constraints')
    with a.open('rb') as disk:
        require(disk.read(4096)==header,'container copy mismatch')
    result=packed.pack(a,dest)
    _,regions=packed.regions(dest.read_bytes())
    print('DBR occupied extent count',len(regions),'packed bytes',dest.stat().st_size,
          'APFS volume headers',sum(1 for _,d in regions for i in range(0,len(d),4096) if d[i+32:i+36]==b'APSB'))
    require(result['bytes']==TARGET and packed.inspect(dest)[0]==result,'seed repack')
    return result


def main():
    p=argparse.ArgumentParser()
    p.add_argument('--tree',required=True,type=Path)
    p.add_argument('--original',required=True,type=Path)
    p.add_argument('--original-sha256',required=True,help='SHA-256 from the reviewed input inventory')
    p.add_argument('--output',required=True,type=Path)
    a=p.parse_args()
    os.umask(0o077)
    sys.path.insert(0,str(a.tree/'drivers/DarwinBoot/Test'))
    sys.path.insert(0,str(a.tree/'scripts'))
    import packed_ramdisk
    from unixnu.runtime import seed_uuid
    src,dest=a.original,a.output
    require(sys.platform=='darwin' and src.is_file() and not src.is_symlink() and not dest.is_symlink()
            and not dest.exists() and dest.parent.is_dir() and dest.name=='ipad-only-214.dbr','output guard')
    raw=src.read_bytes()
    require(sha(raw)==a.original_sha256.lower(),'seed pin')
    vol=seed_uuid(a.tree,src)
    with tempfile.TemporaryDirectory(dir=dest.parent,prefix='apfs-working-') as tmp:
        disk=Path(tmp)/'working.raw'
        uid=local_gpt(disk,raw,packed_ramdisk)
        resize_copy(disk,uid,vol)
        result=repack(disk,Path(tmp)/dest.name,packed_ramdisk,uid)
        require(vol==seed_uuid(a.tree,Path(tmp)/dest.name) and src.read_bytes()==raw,'seed identity')
        os.link(Path(tmp)/dest.name,dest)
        print('PASS 214 GiB, APFS container and volume UUID unchanged, DBRDISK1 repack verified')
        print(json.dumps(result,sort_keys=True))


if __name__=='__main__':main()
