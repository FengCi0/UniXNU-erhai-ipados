#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Prepare an isolated UEFI copy. Keep the original shim and display setup.
Reuse the board vendor's FDT-derived layout. No edits to original repositories."""
import argparse, hashlib, runpy, subprocess, tempfile, tomllib
from pathlib import Path

BASE = Path(__file__).resolve().parents[1]
def change(text,a,b):
    if text.count(a)!=1:raise ValueError('unexpected template '+repr(a))
    return text.replace(a,b)


def segmented(rel, source, name, input_sha, patch_sha, expected):
    """Stage only an audited transformation of a known input in a scratch tree."""
    digest = lambda data: hashlib.sha256(data).hexdigest()
    patch = (BASE/'firmware/erhai'/('erhai-segmented-'+name+'.patch')).read_bytes()
    if digest(patch) != patch_sha or rel.is_absolute() or '..' in rel.parts:
        raise ValueError('bad segmented memory patch')
    if digest(source) == expected:
        return source
    if digest(source) != input_sha:
        raise ValueError('unexpected memory source '+name)
    with tempfile.TemporaryDirectory() as tmp:
        target = Path(tmp)/rel
        target.parent.mkdir(parents=True)
        target.write_bytes(source)
        subprocess.run(['git','apply','--whitespace=error','-'],cwd=tmp,
                       input=patch,check=True)
        result = target.read_bytes()
    if digest(result) != expected:
        raise ValueError('memory source drift '+name)
    return result


def stage(workspace,build):
    workspace=workspace.resolve(strict=True)
    build=build.resolve(strict=True)
    for item in ('UniXNU','NativeMetal-A830','uefi-sheng','repo','vendor-ref-erhai'):
        ref=(workspace/item).resolve()
        if build.is_relative_to(ref) or ref.is_relative_to(build):
            raise ValueError('build must be separate from reference trees')
    if (build/'tree').is_symlink() or (build/'uefi').is_symlink():
        raise ValueError('no aliases for staged trees')
    loader=Path('tree/drivers/DarwinBoot/DarwinBootPkg/Driver/DarwinBoot.c')
    lp=build/loader
    if lp.resolve()!=lp or not lp.is_file() or lp.stat().st_nlink!=1:
        raise ValueError('isolated DarwinBoot source required')
    handoff=segmented(loader,lp.read_bytes(),'handoff',
        'c69b5d21d7e0d837b1a74bd9c22ac71d473d4edf66b2e2cdb28a7784dc5a8ceb',
        '9559a64b60067237172d997655781bcc3eb1f653ebe4fecc1a28a63eb24d8bb5',
        'f89f90eaea71c97ad11dbad4d9c47baaf23c86a0509dc60f0f8fb31d61232320')
    if not (build/'tree/.cache/xnu-work').is_dir() or build.resolve()==workspace.resolve():
        raise ValueError('isolated target required')
    vendor=workspace/'vendor-ref-erhai'
    if subprocess.check_output(['git','-C',vendor,'rev-parse','HEAD'],text=True).strip()!='c5dee36fa8637bc6b558168fc0609f5ae8750547':
        raise ValueError('vendor revision')
    original=workspace/'uefi-sheng'
    target=build/'uefi'
    if target.resolve()==original.resolve() or not target.is_dir():raise ValueError('do not change the reference')
    def write(to,content):
        if not to.resolve().is_relative_to(build.resolve()) or to.is_symlink():raise ValueError('escape')
        if to.resolve()!=to or (to.exists() and to.stat().st_nlink!=1):
            raise ValueError('staging requires private files')
        to.parent.mkdir(parents=True,exist_ok=True)
        to.write_bytes(content if isinstance(content,bytes) else content.encode())
    mem=Path('Platforms/OnePlus/erhaiPkg/Library/MemoryMapLib')
    sec=Path('Silicon/Qualcomm/PakalaPkg/Library/PlatformSecLib')
    lib=(original/mem/'MemoryMapLib.c').read_text()
    # Retain the r3 high region only as a fallback on unrecognized FDTs. SEC
    # must not add it to the live layout, or it would double-count physical RAM.
    high=next(x for x in lib.splitlines() if '{"Erhai_High_RAM"' in x)
    lib=change(lib,'gMemoryDescriptor[] = {','mBaseMemoryDescriptor[] = {')
    lib=change(lib,high,'')
    lib=change(lib,'VOID\nGetMemoryMap (','''#include "ErhaiLiveMap.inc"

VOID
GetMemoryMap (''')
    lib=change(lib,'''  *MemoryDescriptor      = gMemoryDescriptor;
  *MemoryDescriptorCount = ARRAY_SIZE (gMemoryDescriptor);''','''  if (!mRegionCount) {
    // Default R3 compatibility view, also used by separate DXE consumers.
    for (UINTN i=0; i<ARRAY_SIZE(mBaseMemoryDescriptor); ++i) gMemoryDescriptor[i]=mBaseMemoryDescriptor[i];
    STATIC CONST EFI_MEMORY_REGION_DESCRIPTOR Fallback =
      '''+high.strip().rstrip(',')+''';
    gMemoryDescriptor[ARRAY_SIZE(mBaseMemoryDescriptor)] = Fallback;
    *MemoryDescriptorCount = (UINT8)ARRAY_SIZE(mBaseMemoryDescriptor)+1;
  } else {
    *MemoryDescriptorCount = mRegionCount;
  }
  *MemoryDescriptor = gMemoryDescriptor;''')
    write(target/mem/'MemoryMapLib.c',lib)
    write(target/mem/'MemoryMapLib.inf',change((original/mem/'MemoryMapLib.inf').read_text(),
                              '  MemoryMapLib.c','  MemoryMapLib.c\n  ErhaiMemoryFdt.c'))
    for f in ('ErhaiMemoryFdt.c','ErhaiMemoryFdt.h'):
        write(target/mem/f,(vendor/'boot/darwin'/f).read_bytes())
    board=tomllib.loads((BASE/'board.toml').read_text())
    config=runpy.run_path(str(vendor/'tools/erhai-memory.py'))
    hdr=config['render_board_reserved_header'](board)
    write(target/mem/'ErhaiBoardReserved.h',hdr)
    ref=(vendor/'firmware/erhai/DiagnosticMemory.c.inc').read_text()
    # Handoff x0 is an ABL FDT, not the vendor diagnostic console.
    ref=ref[:ref.index('BOOLEAN\nMapDiagnosticMailbox')] + ref[ref.index('BOOLEAN\nBuildDynamicMemoryMap'):]
    ref=change(ref,'BuildDynamicMemoryMap(CONST VOID *Fdt, UINT64 MailboxBase, UINT32 MailboxBytes)','ErhaiPrepareMap(CONST VOID *Fdt)')
    ref=change(ref,'    mRegionCount = count;\n\n    if (!MapDiagnosticMailbox(MailboxBase, MailboxBytes))\n        return FALSE;','    mRegionCount = count;')
    # The diagnostic DarwinLoader maps its own window; UniXNU DarwinBoot asks
    # AllocatePages, and needs the already filtered high runs as conventional.
    a=ref.index('e->source == EM_FD_XNU_RAM')
    b=ref.index('e->source == EM_FD_RAMOOPS',a)
    ref=ref[:a]+change(ref[a:b],'dst->MemoryType = BsData;', 'dst->MemoryType = Conv;')+ref[b:]
    ref=change(ref,'    UINT32 baseCount =','''    if (layout.main_base < 0x880000000ULL ||
        layout.main_span > 0x380000000ULL || layout.main_base > 0xc00000000ULL - layout.main_span ||
        layout.main_usable < 0x200000000ULL || layout.excluded_count > 56)
        return FALSE;
    UINT32 baseCount =''')
    ref+='''
VOID ErhaiLoadMemoryMap(UINT64 Entry) {
    mRegionCount = 0;
    // ABL enters with translation off and puts its tree in low DRAM.
    if (Entry < 0x80000000ULL || Entry > 0x100000000ULL - EM_MAX_FDT_SIZE || (Entry & 7U)) return;
    if (!ErhaiPrepareMap((CONST VOID *)(UINTN)Entry)) {
        mRegionCount = 0;
        return;
    }
    for (UINTN i=0; i<mRegionCount; ++i) {
        UINT64 p=gMemoryDescriptor[i].Address, n=gMemoryDescriptor[i].Length;
        if (!n || p>MAX_UINT64-n) { mRegionCount=0;return; }
        if (p < 0x80000000ULL) continue;
        for (UINTN j=0; j<i; ++j) {
            UINT64 q=gMemoryDescriptor[j].Address, m=gMemoryDescriptor[j].Length;
            if (q<p+n && p<q+m) { mRegionCount=0;return; }
        }
    }
}
'''
    # The intermediate vendor format is never built as-is. Only the verified
    # bootstrap region may be conventional before ExitBootServices.
    rel=Path('uefi')/mem/'ErhaiLiveMap.inc'
    finalmap=segmented(rel,ref.encode(),'efi',
        '8ae266e7f4762696e8cc773a038c91517cfa63ed1c8525f0d47d31028fc44313',
        '8a007cecf5d341375228bfe01dba870dfe2a358be57a1d7b3d5abddc2536e3c4',
        '0e470eb9d26bc5f3c9d4a6a34723fda8684c35eda80f35663dc7879743080b29')
    write(build/rel,finalmap)
    write(lp,handoff)
    write(target/sec/'PlatformSecLib.inf',change((original/sec/'PlatformSecLib.inf').read_text(),
                                               '  ArmSmmuDetachLib','  ArmSmmuDetachLib\n  MemoryMapLib'))
    code=change((original/sec/'PlatformSec.c').read_text(),'VOID\nPlatformInitialize', '''extern UINT64 gSecEntryArg0;
VOID ErhaiLoadMemoryMap(UINT64 Entry);

VOID
PlatformInitialize''')
    code=change(code,'  // Set MDP SIDs','  ErhaiLoadMemoryMap(gSecEntryArg0);\n  // Set MDP SIDs')
    write(target/sec/'PlatformSec.c',code)
    secpart=(workspace/'repo/.cache/firmware/erhai/SecParti.cfg').read_bytes()
    if hashlib.sha256(secpart).hexdigest()!='6970a330bd67203e7d6c05046ad5bf2f2f5e15cb239bfbbe0f33a556339d1c5e':
        raise ValueError('signed platform data mismatch')
    write(target/'Binaries/erhai/RawFiles/SecParti.cfg',secpart)
    print('PASS isolated platform SEC and FDT parser. Preserve MDP setup. Pin splash, ADSP, ramoops and fixed board reservations.')


if __name__=='__main__':
    p=argparse.ArgumentParser()
    p.add_argument('workspace',type=Path);p.add_argument('build',type=Path)
    a=p.parse_args()
    stage(a.workspace,a.build)
