#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""OPD2413 speaker policy and optional offline firmware replay on a Mac."""
from pathlib import Path
import argparse
import gzip
import hashlib
import re
import runpy
import subprocess
import tempfile
import tomllib

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SOC = ROOT/'soc/sm8750-common/kits/Sm8750Platform'
AUDIO = SOC/'audio'
DSP = SOC/'power/Sm8750Power'
COMMON = SOC/'common'
FLAGS = ['-O1','-Wall','-Wextra','-Werror','-DERHAI_IPADOS27=1',
         '-fsanitize=address,undefined','-fno-sanitize-recover=all']
def run(*args):
    subprocess.run(args,check=True)

def speaker(temp):
    board=tomllib.loads((ROOT/'board.toml').read_text())
    cfg=board['audio']
    assert cfg['i2c_pins']==[[72,73],[80,81]] and cfg['amp_channels']==[[3,1,5],[0,2,6]]
    assert cfg['amp_model']=='aw88261' and cfg['tdm_slots']==8 and cfg['slot_width']==32
    assert len(set(sum(cfg['amp_channels'],[])))==6
    assert cfg['tdm_pins']==[121,122,123,124] and cfg['sample_rate']==48000
    assert cfg['pcm_stream_groups']==[[0x1001,128],[0x1041,32]]
    assert len(cfg['speaker_mix'])==24 and board['arch']['page_size']==4096
    args=board['payload']['kernel_args']
    assert {'adsp=2','audio=12','data-persist=2','build-tag=erhai-3d01'}<=set(args)
    assert not any(a.startswith(('erhai-ls-', 'sm8750-power-fw','data-reset')) for a in args)
    run('python3',AUDIO/'board-header.py',ROOT/'board.toml',temp/'ErhaiAudioBoard.h')
    objects=[]
    for name in ('AudioSequence','Sm8750Gpr','Sm8750AudioReach'):
        objects.append(temp/(name+'.o'))
        run('xcrun','--sdk','macosx','clang','-std=c11',*FLAGS,'-I',temp,'-c',
            AUDIO/'Sm8750Audio'/(name+'.c'),'-o',objects[-1])
    run('xcrun','--sdk','macosx','clang++','-std=c++20',*FLAGS,*objects,'-I',temp,'-I',AUDIO,'-I',AUDIO/'tests/host',
        '-I',AUDIO/'Sm8750Audio',HERE/'test_erhai_speaker.cpp','-o',temp/'speaker')
    run(temp/'speaker')
    print('PASS six AW88261 channels, exact audio opt-in, 101 levels x 65536 S16 samples, '
          'Q15 unity, saturation, 960 silent frames, 480-frame fades, priming, mute before DSP stop, credential pairs')

def replay(temp,ramdisk):
    # Copy only the allowlisted speech-DSP transport files to a temporary,
    # unmounted host FAT image. No device path or user-supplied output path.
    assert ramdisk.is_file()
    entries=runpy.run_path(str(ROOT/'scripts/build-erhai-log-reader.py'))['entries']
    files=[]
    for name,mode,data in entries(gzip.decompress(ramdisk.read_bytes())):
        if not re.fullmatch(r'lib/firmware/qcom/sm8750/erhai/(?:adsp(?:_dtb)?\.(?:b[0-9]+|mdt)|soccp\.mbn)',name):
            continue
        f=temp/Path(name).name
        assert not f.exists()
        f.write_bytes(data)
        files.append(f)
    assert {'adsp.mdt','adsp_dtb.mdt','soccp.mbn'}<={p.name for p in files}
    image=temp/'modem.fat'
    with image.open('xb') as fd:fd.truncate(96*1024*1024)
    run('mformat','-F','-i',image,'::')
    run('mmd','-i',image,'::image')
    run('mcopy','-i',image,*sorted(files),'::image/')
    def digest():
        with image.open('rb') as fd:return hashlib.file_digest(fd,'sha256').digest()
    before=digest()
    for name in ('libkern','IOKit'):(temp/name).mkdir()
    (temp/'libkern/libkern.h').write_text('#include <stdio.h>\n#include <string.h>\n')
    (temp/'IOKit/IOLib.h').write_text('''#include <stdlib.h>
#define IOMallocType(t) ((t*)calloc(1,sizeof(t)))
#define IOFreeType(p,t) free(p)
#define IOMallocData(n) malloc(n)
#define IOFreeData(p,n) free(p)
#define IOLog(...) ((void)0)
''')
    run('xcrun','--sdk','macosx','clang','-std=c11',*FLAGS,'-I',temp,'-I',DSP,
        '-I',COMMON/'include','-I',COMMON/'fat','-I',COMMON/'mdt',
        HERE/'test_erhai_modem.c',COMMON/'fat/FatVolume.c',COMMON/'mdt/QcomMdt.c','-o',temp/'test')
    run(temp/'test',image)
    assert digest()==before
    print('PASS FAT SHA-256 unchanged after reader replay')

if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('--ramdisk',type=Path,help='Local OPD2413 reader initramfs for split-image replay')
    args=parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        speaker(Path(directory))
        if args.ramdisk:replay(Path(directory),args.ramdisk)
