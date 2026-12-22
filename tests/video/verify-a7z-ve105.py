#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Verify A7Z VE105/106 streams, write logs, held DMA ranges and input cadence."""
import argparse
from hashlib import sha256
from pathlib import Path
import re
import runpy
import subprocess
import tempfile
import sys

tools = Path(__file__).resolve().parent
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('result', type=Path)
parser.add_argument('--long', action='store_true')
parser.add_argument('--require-on-time', action='store_true',
                    help='fail on any queued input a full period late, requires --long')
args = parser.parse_args()
if args.require_on_time and not args.long:
    parser.error('--require-on-time requires --long')


def run(tool, *params):
    proc = subprocess.run([sys.executable, tools / tool, *params],
                          text=True, stdout=subprocess.PIPE, check=True)
    print(proc.stdout.rstrip())
    return proc.stdout


def require(test, reason):
    if not test:
        raise ValueError(reason)


def digest(path):
    with path.open('rb') as f:
        h = sha256()
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
        return h.hexdigest()


expected = {
    ('direct','h264'): '2039900423dc6debc92d0d43d0f430ef6770ac5c226596804efb28bd21def058',
    ('direct','hevc'): '3430f2665be1e4195faf6836218308b5d0b78244aa7b14b18b08de49afe75ee3',
    ('long','h264'): 'f0927ac3a589bd8857489bc82395d721a07a43fbd70d480b90e6cb1da214dc46',
    ('long','hevc'): '00924ef287ad9795de71b89442445da5ecbc3a43a2758b18be3e899d831c5b39',
}
pixels = {}
misses = []


def check(mode):
    paced = mode in ('paced-base', 'paced')
    held = mode in ('hold', 'burst')
    queued = mode not in ('base', 'paced-base')
    length = 'long' if paced or mode == 'burst' else 'direct'
    frames = 180 if length == 'long' else 18
    files = []
    for arch in ['arm64', 'x86']:
        for codec, extension in [('h264','mjpeg'), ('hevc','m4v')]:
            stream = args.result / f'{arch}-{mode}.{codec}'
            files.append(stream)
            log = Path(str(stream) + '.log')
            content = log.read_text(encoding='ascii', errors='replace')
            require('no NV12 readback' in content and 'hardware (DXVA) decoding' in content,
                    f'{stream}: no direct hardware result')
            summary = re.findall(r'VE2 queue frames=(\d+) peak=(\d+) stalls=(\d+)', content)
            require(len(summary) == int(queued), f'{stream}: queue mode mismatch')
            if queued:
                n, peak, stalls = map(int, summary[0])
                require(n == frames and 1 <= peak <= min(96,n), f'{stream}: invalid queue statistics')
                if held:
                    require(peak == min(96,n) and (n <= 96 or stalls > 0), f'{stream}: queue not filled')
            hold = re.findall(r'VE2 held packets=(\d+) before first write', content)
            require(hold == ([str(min(96,frames))] if held else []), f'{stream}: hold mismatch')
            if paced:
                require('VE2 timing fps=30/1 samples=180 duration-100ns=60000000' in content and
                        ' flush=1 ' in content, f'{stream}: incomplete timed output')
                require(digest(stream) == digest(args.result / f'arm64-paced-base.{codec}'),
                        f'{stream}: different paced output')
            else:
                require(digest(stream) == expected[length,codec], f'{stream}: digest mismatch')
            extra = ['--pace-fps','30'] if paced else []
            details = run('verify-ve-writes.py', stream, log, *extra)
            if paced and queued and ' missed=0 ' not in details:
                misses.append(stream.name)
            # Streams are byte-checked across modes and architectures above.
            if arch == 'arm64' and mode in ('base','burst','paced-base'):
                source = tools / f'{length}.{extension}'
                flags = ['--vui-fps','30'] if paced else []
                proof = run('verify-ve-video.py', stream, '--codec',codec,'--size','1920','1080',
                            '--frames',str(frames),'--source-video',source,'--bottom-rows','8',
                            '--min-psnr','35', *flags)
                pixel, = re.findall(r' NV12 ([a-f0-9]{64})', proof)
                require(pixels.setdefault((length,codec),pixel) == pixel, f'{stream}: decoded image changed')
    if not paced:
        trace = args.result / f'{mode}.xml'
        if not trace.exists() and sys.platform == 'win32':
            subprocess.run(['tracerpt',trace.with_suffix('.etl'),'-of','XML','-lr','-o',trace], check=True)
        require(trace.exists(), f'export {trace.with_suffix(".etl")} with tracerpt -of XML -lr -o {trace}')
        extra = ['--check-queue'] if queued else []
        if held:
            extra += ['--held-prefix',str(min(96,frames))]
        run('verify-ve-transcode.py', trace, *files, *extra)


def check_live():
    jpeg = runpy.run_path(str(tools / 'verify-ve-jpeg.py'))
    transcode = runpy.run_path(str(tools / 'verify-ve-transcode.py'))
    sessions = transcode['sessions']
    direct = args.result / 'arm64-direct.mjpeg'
    with tempfile.TemporaryDirectory() as tmp:
        nv12 = Path(tmp) / 'mpeg4.nv12'
        subprocess.run(['ffmpeg','-nostdin','-v','error','-xerror','-i',tools / 'direct.m4v',
                        '-pix_fmt','nv12','-f','rawvideo',nv12], check=True)
        jpeg['check_layout'](direct,1920,1080,80,18,quality_at=(7,52))
        scores = jpeg['decode'](direct,1920,1080,18,nv12)
        print('MPEG-4 to MJPEG minimum PSNR', scores)
        require(min(scores) > 30, 'direct MJPEG pixel mismatch')
    ref = args.result / 'arm64-cpu.mjpeg'
    source = tools / 'test-320.nv12'
    sizes = jpeg['check_layout'](ref, 320, 240, 80, 12, quality_at=(5, 52))
    print('MJPEG minimum PSNR', jpeg['decode'](ref, 320, 240, 12, source))
    for arch in ('arm64', 'x86'):
        stream = args.result / f'{arch}-direct.mjpeg'
        require(digest(stream) == digest(direct), f'{arch}: MJPEG transcode differs')
        log = stream.with_suffix('.mjpeg.log')
        content = log.read_text(encoding='ascii')
        require('no NV12 readback' in content and 'hardware (DXVA) decoding' in content,
                f'{stream}: hardware path missing')
        run('verify-ve-writes.py', stream, log)
        trace = args.result / f'{arch}-direct.xml'
        if not trace.exists() and sys.platform == 'win32':
            subprocess.run(['tracerpt',trace.with_suffix('.etl'),'-of','XML','-lr','-o',trace], check=True)
        runs = sessions(trace)
        require(len(runs) == 1, f'{trace}: expected one transcode')
        pid, group = next(iter(runs.items()))
        transcode['verify'](pid, group, stream, jpeg_quality=[80]*7+[52]*11)
        for path in ('texture-map', 'cpu', 'upload', 'hold'):
            out = args.result / f'{arch}-{path}.mjpeg'
            require(digest(out) == digest(ref), f'{out}: different JPEG stream')
        trace = args.result / f'{arch}-jpeg.xml'
        if not trace.exists() and sys.platform == 'win32':
            subprocess.run(['tracerpt',trace.with_suffix('.etl'),'-of','XML','-lr','-o',trace], check=True)
        runs = sessions(trace)
        require(len(runs) == 1, f'{trace}: expected one texture job')
        group = next(iter(runs.values()))
        require(len(group['CedarVeMapBuffers']) == 1, f'{trace}: JPEG mapping changed')
        m = group['CedarVeMapBuffers'][0]
        require((m['JpegOnly'],m['Texture'],m['Count'],m['Width'],m['Height']) == (1,1,2,320,240),
                f'{trace}: expected one JPEG output pair')
        pictures = group['CedarVeGpuInput']
        require([p['Bytes'] for p in pictures] == sizes, f'{trace}: JPEG packet boundaries')
        require([p['JpegQuality'] for p in pictures] == [80]*5 + [52]*7, f'{trace}: late or stale quality')
        require(all(p['OutputOnly'] == 1 and not p['Status'] and not p['StreamOffset'] and
                    (p['Width'],p['Height'],p['TextureWidth'],p['TextureHeight']) == (320,240,320,240)
                    for p in pictures), f'{trace}: bad texture submission')
        for codec in ('h264','hevc'):
            stream = args.result / f'{arch}-force.{codec}'
            require(digest(stream) == digest(args.result / f'arm64-force.{codec}'), f'{stream}: bytes')
            log = stream.with_suffix(stream.suffix+'.log').read_text(encoding='ascii')
            require('PASS force-IDR request and input acceptance events' in log, f'{stream}: events')
            run('verify-ve-video.py', stream, '--codec',codec,'--size','320','240','--frames','12',
                '--gop','6','--idr','5','--nv12',source)
        print(f'PASS {arch} JPEG 80 -> 52 at frame 5, one mapping, four input paths')


try:
    if (tools / 'test-320.nv12').exists():
        check_live()
    for mode in ['base','queue','hold'] + (['burst','paced-base','paced'] if args.long else []):
        check(mode)
    if misses:
        print(f'Queued clips with missed input deadlines: {misses}')
    require(not (misses and args.require_on_time), 'full-frame input delays in queued mode')
    print('PASS video streams and queue checks')
except (ValueError, OSError, subprocess.CalledProcessError) as e:
    raise SystemExit(f'FAIL {e}')

