"""Generate the small, synthetic 60 Hz AVC and HEVC fixtures with FFmpeg."""

import argparse
from pathlib import Path
import re
import struct
import subprocess
import tempfile


def run(*args):
    subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-y", *args], check=True)


def sample(output, temp, hevc):
    name = "hevc" if hevc else "avc"
    mp4 = temp / f"{name}.mp4"
    annex = temp / f"{name}.annex"
    params = "aud=1:repeat-headers=1:keyint=30:scenecut=0:bframes=0"
    encoder = ["-c:v", "libx264", "-x264-params", params, "-threads", "2"]
    if hevc:
        encoder = ["-c:v", "libx265", "-x265-params", params + ":pools=1:frame-threads=1:log-level=error"]
    run("-f", "lavfi", "-i", "color=red:s=1280x720:r=60",
        "-f", "lavfi", "-i", "color=green:s=640x720:r=60",
        "-f", "lavfi", "-i", "color=yellow:s=48x48:r=60",
        "-filter_complex", "[0:v][1:v]overlay=640:0,drawbox=x=0:y=0:w=1280:h=50:color=white:t=fill[s];"
        "[s][2:v]overlay=x=mod(n*18\\,1232):y=604",
        "-frames:v", "180", "-pix_fmt", "yuv420p", *encoder, str(mp4))
    run("-i", str(mp4), "-c:v", "copy", "-bsf:v",
        "hevc_mp4toannexb" if hevc else "h264_mp4toannexb",
        "-f", "hevc" if hevc else "h264", str(annex))

    box = mp4.read_bytes()
    offset = box.index(b"hvcC" if hevc else b"avcC")
    length, = struct.unpack_from(">I", box, offset - 4)
    record = box[offset + 4:offset + length - 4]
    parameter_types = {32, 33, 34} if hevc else {7, 8}
    delimiter = 35 if hevc else 9
    prefix = b"\x00\x00\x00\x01"
    csd = {}
    frames = []
    current = bytearray()
    key = False
    for unit in re.split(rb"\x00\x00(?:\x00)?\x01", annex.read_bytes())[1:]:
        kind = (unit[0] >> 1) & 63 if hevc else unit[0] & 31
        if kind == delimiter:
            if current:
                frames.append((key, bytes(current)))
            current.clear()
            key = False
        elif kind in parameter_types:
            csd.setdefault(kind, prefix + unit)
        elif kind <= (31 if hevc else 5):
            current.extend(prefix + unit)
            key |= 16 <= kind <= 23 if hevc else kind == 5
    if current:
        frames.append((key, bytes(current)))
    assert len(frames) == 180 and frames[0][0] and len(csd) == len(parameter_types)
    csd0 = csd[32] + csd[33] if hevc else csd[7]
    csd1 = csd[34] if hevc else csd[8]
    with (output / f"{name}.clip").open("wb") as file:
        for data in (csd0, csd1, record):
            file.write(struct.pack(">I", len(data)))
            file.write(data)
        file.write(struct.pack(">I", len(frames)))
        for key, frame in frames:
            file.write(struct.pack(">BI", key, len(frame)))
            file.write(frame)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--scratch", type=Path, required=True)
    options = parser.parse_args()
    with tempfile.TemporaryDirectory(dir=options.scratch) as directory:
        for hevc in (False, True):
            sample(Path(__file__).parent / "fixture" / "assets", Path(directory), hevc)
