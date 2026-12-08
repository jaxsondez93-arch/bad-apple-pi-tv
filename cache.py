#!/usr/bin/env python3
import ctypes as C
import ctypes.util
from pathlib import Path
import struct
import subprocess
import sys

WIDTH, HEIGHT, FPS_NUM, FPS_DEN, RATE = 1444, 1080, 30000, 1001, 44100
SIZE = WIDTH * HEIGHT


def build(source, dest, segment):
    dest.mkdir(parents=True, exist_ok=True)
    opts = [] if not segment else ['-ss', segment[0], '-t', segment[1]]
    ffmpeg = ['ffmpeg', '-nostdin', '-v', 'error'] + opts + ['-i', str(source)]
    zstd = C.CDLL(C.util.find_library('zstd'))
    zstd.ZSTD_compressBound.argtypes = [C.c_size_t]
    zstd.ZSTD_compressBound.restype = C.c_size_t
    compress = zstd.ZSTD_compress
    compress.argtypes = [C.c_void_p, C.c_size_t, C.c_void_p, C.c_size_t, C.c_int]
    compress.restype = C.c_size_t
    raw = bytearray(SIZE)
    source_mem = (C.c_ubyte * SIZE).from_buffer(raw)
    compressed = C.create_string_buffer(zstd.ZSTD_compressBound(SIZE))
    view = memoryview(compressed).cast('B')
    count = 0
    video = dest / 'video.zframes'
    with video.open('wb') as out, subprocess.Popen(ffmpeg + [
            '-map', '0:v:0', '-an', '-vf', 'scale=in_range=tv:out_range=pc,format=gray',
            '-fps_mode', 'passthrough', '-f', 'rawvideo', 'pipe:1'], stdout=subprocess.PIPE) as p:
        out.write(struct.pack('<4sHHIIII', b'BAP2', WIDTH, HEIGHT, FPS_NUM, FPS_DEN, RATE, 0))
        while (read := p.stdout.readinto(raw)) != 0:
            if read != SIZE:
                raise ValueError('incomplete source frame')
            n = compress(compressed, len(compressed), source_mem, SIZE, 1)
            if n > len(compressed):
                raise ValueError('zstd compression failed')
            out.write(struct.pack('<I', n))
            out.write(view[:n])
            count += 1
        if p.wait() or not count:
            raise ValueError('no complete video output')
        out.seek(20)
        out.write(struct.pack('<I', count))
    audio = dest / 'audio.s16le'
    subprocess.run(ffmpeg + ['-map', '0:a:0', '-vn', '-ac', '2', '-ar', str(RATE),
                               '-f', 's16le', '-y', str(audio)], check=True)
    print(f'{count} frames at {WIDTH}×{HEIGHT}, {video.stat().st_size:,} video bytes, {audio.stat().st_size:,} audio bytes')


if __name__ == '__main__':
    build(Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3:])
