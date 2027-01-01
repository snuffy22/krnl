# Video playback checks

The test player decodes silent video through the shared software media API and
presents frames at their original size through SDL and DRM. VP9 uses krnl's
native decoder. With `--hardware` the player submits H.264 access units to a
DRM decoder and requests XRGB presentation. With `--overlay` it asks the driver
to present the native image directly. Both modes report an error if the
device cannot handle the request.

## Build

Build an AArch64 kernel with the full Rivr toolset and put Clang, Clang++
and LLD on PATH. From the repository root run

```sh
tests/videoplay/build.sh
```

The script uses the existing AArch64 libraries and writes
`build/aarch64/videoplay/videoplay`. The default build needs no external codec
library or source downloads.

## Run

Use short clips up to 16 MiB with at most one displayed picture per video packet.
The player reads the entire clip before starting the timer. The argument
after the filename sets a fixed frame rate from 1 to 240. Omit it for 30 FPS or use
zero to measure unpaced playback. The player ignores audio and variable frame
timing.

```sh
videoplay motion.webm
videoplay motion.ivf 0
videoplay --hardware motion.mp4
videoplay --hardware motion.h264 0
videoplay --overlay motion.mp4
```

All modes report frame count, elapsed time including pacing and missed
deadlines. Software mode also reports decode time, draw time and a sampled
RGBA fingerprint. Hardware mode reports submission and presentation times.
Presentation time includes synchronization with the display. With
`--hardware` the player can write to the primary scanout if a back buffer
is unavailable and DRM permissions allow it. Playback is silent, and a fingerprint alone cannot establish
correctness.

## Buffered software playback

Paced playback fills up to five slots before presenting the first frame.
A shorter clip starts when decoding ends. Unpaced playback uses two slots
and starts on the first frame. Each slot keeps its pixels until presentation
returns. If thread creation fails, the player decodes and presents in sequence.

For AV1, up to four threads including the producer decode independent tiles.
Larger tile payloads start first. Filtering and colour conversion run in
bands even when a single entropy decoder handles the whole picture.
The player converts into DRM upload rows on XRGB displays, falling back to
SDL if the frame does not fit. Colour conversion counts towards decode time.

`decode_native(packet, picture)` returns false on a decoding error. A valid
packet with no displayed frame returns true and a null picture. Continue
reading in that case. The decoder owns the returned planes until the next
decode or reset.

For a comparison with the original intra-only decoder, generate key frames
with `-g 1`. With inter prediction enabled, use `-g 90` to test motion.
Compare each layout with its own reference, using identical files in RAM.

```sh
ffmpeg -f lavfi -i testsrc2=size=854x480:rate=30 -frames:v 90 -c:v libaom-av1 \
    -threads 4 -row-mt 1 -crf 32 -b:v 0 -g 1 -cpu-used 6 -lag-in-frames 25 \
    -pix_fmt yuv420p -tiles 2x2 tiled.ivf
videoplay tiled.ivf 0
videoplay tiled.ivf 30
```

Use `frames * 1000000 / elapsed_us` for unpaced throughput. The total
includes `startup_us` and `playback_us`. Deadlines start at the first
presentation attempt, allowing one frame interval for each presentation.
Decode and draw times overlap. Check the sampled RGBA fingerprint against
the same clip across runs.

## Host checks

Use a C++20 compiler and FFmpeg with the H.264 and VP9 encoders enabled.
The H.264 test checks MP4 and Annex B framing by comparing the resulting
decoded NV12 images. Pass extra clips as arguments to test other inputs.
The VP9 test uses FFmpeg to generate WebM fixtures and reference YUV planes.
It compares every output pixel from the native decoder and repeats the
first frame after a reset.

```sh
tests/videoplay/test-hardware.sh
tests/host/media-test/vp9.sh
```

The generated VP9 clips are under `build/vp9-test/`. To check another
studio-range 8-bit YUV420 clip, pass its path and matrix (`601` or `709`).

Run `tests/host/av1-test/build.sh run` for AV1 plane comparisons. The
reference decoder and encoders are host test tools only.
