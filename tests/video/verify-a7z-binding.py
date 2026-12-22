#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check the A7Z standard D3D11 allocator handshake and direct picture transfers."""
import argparse
from hashlib import sha256
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

base = Path(__file__).resolve().parent
transcode = runpy.run_path(str(base / 'verify-ve-transcode.py'))
jpeg = runpy.run_path(str(base / 'verify-ve-jpeg.py'))
writes = runpy.run_path(str(base / 'verify-ve-writes.py'))
require = transcode['require']
known = {
    ('small', 'h264'): 'bd5d9edc635d159cc26c32fb2558bbe4878927cdab53c051ac844507bf00d17c',
    ('small', 'hevc'): '5cdb6805c551e3b4d62970d94bb1dcaa3249078eb9871078a1a4cc366795507f',
    ('hd', 'h264'): '2039900423dc6debc92d0d43d0f430ef6770ac5c226596804efb28bd21def058',
    ('hd', 'hevc'): '3430f2665be1e4195faf6836218308b5d0b78244aa7b14b18b08de49afe75ee3',
}


def check_pixels(stream, size, codec):
    source = base / (size + ('.mjpeg' if codec == 'h264' else '.m4v'))
    w, h = (1920, 1080) if size == 'hd' else (320, 240) if codec == 'h264' else (352, 288)
    if codec == 'mjpeg':
        jpeg['check_layout'](stream, w, h, 80, 18)
        with tempfile.TemporaryDirectory() as tmp:
            ref = Path(tmp) / 'source.nv12'
            subprocess.run(['ffmpeg', '-loglevel', 'error', '-nostdin', '-xerror', '-i', source,
                            '-pix_fmt', 'nv12', '-f', 'rawvideo', ref], check=True)
            scores = jpeg['decode'](stream, w, h, 18, ref)
            require(min(scores) >= 30, f'{stream}: low minimum PSNR {scores}')
            print('MJPEG minimum YUV PSNR', scores)
    else:
        subprocess.run([sys.executable, base / 'verify-ve-video.py', stream, '--codec', codec,
                        '--size', str(w), str(h), '--source-video', source,
                        '--frames', '18', '--min-psnr', '35'], check=True)


def check_result(result, size):
    expected = {}
    for mode in ('explicit', 'hint'):
        trace = result / f'{size}-{mode}.xml'
        if not trace.exists() and sys.platform == 'win32':
            subprocess.run(['tracerpt', trace.with_suffix('.etl'), '-of', 'XML', '-lr', '-o', trace], check=True)
        jobs = transcode['sessions'](trace)
        require(len(jobs) == 6, f'{trace}: expected six hardware processes')
        runs = iter(jobs.items())
        for arch in ('arm64', 'x86'):
            for codec in ('h264', 'hevc', 'mjpeg'):
                pid, group = next(runs)
                stream = result / f'{size}-{arch}-{mode}.{codec}'
                log = Path(str(stream) + '.log')
                text = log.read_text(encoding='ascii', errors='replace')
                require('hardware (DXVA) decoding' in text and 'no NV12 readback' in text,
                        f'{stream}: hardware path missing')
                for marker in ('VE2 MF_SA_D3D11_BINDFLAGS=0x400',
                               'VE2 standard binding frames=18 direct NV12, independent compressed output'):
                    require(text.count(marker) == int(mode == 'hint'), f'{stream}: wrong binding mode')
                digest = sha256(stream.read_bytes()).hexdigest()
                if codec not in expected:
                    require(codec == 'mjpeg' or digest == known[size, codec], f'{stream}: changed reference')
                    check_pixels(stream, size, codec)
                    expected[codec] = digest
                require(digest == expected[codec], f'{stream}: output differs')
                writes['check'](stream, [log])
                quality = [80] * 18 if codec == 'mjpeg' else None
                transcode['verify'](pid, group, stream, jpeg_quality=quality)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('result', type=Path)
    parser.add_argument('--hd', action='store_true')
    args = parser.parse_args()
    try:
        for arch in ('aarch64', 'i686'):
            report = (args.result / f'{arch}.log').read_text(encoding='ascii')
            require('PASS standard allocator hint, 6 pairs, decoder=type negotiation, shutdown' in report
                    and report.count('VE2 MF_SA_D3D11_BINDFLAGS=0x400') == 6,
                    f'{arch}: incomplete negotiation')
        check_result(args.result, 'small')
        if args.hd:
            check_result(args.result, 'hd')
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError, ET.ParseError) as exc:
        raise SystemExit(f'FAIL {exc}')
    print('PASS standard binding, direct decoder textures and matching compressed frames')

