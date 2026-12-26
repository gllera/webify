# webify

A single, fully static binary that transcodes any popular video file to
**H.264/AAC MP4**, any popular audio file to **AAC M4A**, and any popular image
file to **AVIF** — with sane defaults tuned for serving the result over the
internet: H.264 in CRF mode at preset `veryslow`, the `moov` atom at the head of
the file (faststart), and AVIF at AV1 Main profile (8-bit 4:2:0, the one profile
hardware decoders reliably implement). Input type is auto-detected, and one
option set covers every mode:

```
webify input.mp4 output.mp4
webify song.mp3  song.m4a                        # audio-only -> AAC M4A
webify photo.jpg photo.avif
webify anim.gif  anim.avif                       # animated GIF -> animated AVIF
webify -q 6 --max 720x1280 input.mov output.mp4  # fit 720 tall, 1280 wide
webify input.mp4 > output.mp4                     # output omitted = stdout
cat input.mkv | webify - > output.mp4             # '-' = stdin (or explicit stdout)
cat photo.png | webify - > photo.avif
```

This is a deliberately simplified descendant of the original
[`webify`](https://github.com/gllera/webify): it always writes those two
formats, at one tuned effort level. There are **no** `--next` / `--legacy`
format switches and **no** `--fast` / `--best` effort tiers — `-q` is the only
quality dial.

## Options

Options mean the same thing for video and image inputs (and go before the
file arguments):

- `-q`, `--quality <0-10>` — target quality, higher is better (decimals
  allowed; default ≈8). Mapped **directly** onto each encoder's own CRF using
  recommended web-delivery values — the x264 CRF for video, the AVIF CRF for
  images, with the AAC bitrate scaling along. See
  [doc/calibration.md](doc/calibration.md) for the exact curves.
- `-m`, `--max [HxW | S][@F]` — size and frame-rate caps in one flag. The
  box part is height×width (`720x1280`), a single number `S` to bound both
  sides, or one-sided (`720x` = height only, `x1280` = width only):
  downscale to fit (applied after rotation), preserving aspect ratio; never
  upscales. With no box at all, images keep their resolution and video fits
  within a height of 480; giving a box replaces that default entirely. The
  `@F` part is video only and off by default: drop frames to cap the frame
  rate (e.g. `--max @30` halves the frame budget of a 60 fps screencast; a
  source at or under the cap keeps every frame).
  Each part is optional: `720`, `480x854`, `720x`, `@30`, and `480x@30`
  are all valid.
- `--max-pixels <N>` — reject any decoded frame larger than `N` pixels
  (width×height); a decompression-bomb guard enforced inside the decoders, so an
  over-large frame is refused before it is allocated (`--peek` reports such an
  input as `supported:false`). Default `134217728` (128 MP — well above 8K or
  a 108 MP phone photo); `0` disables. Also `WEBIFY_MAX_PIXELS`.
- `--timeout <S>` — kill the transcode after `S` wall-clock seconds; `0` =
  unlimited. Default 12 hours (5 minutes for `--peek`), which only stops a
  runaway: a batch caller feeding untrusted input should set its own. Also
  `WEBIFY_TIMEOUT`.
- `WEBIFY_MEM_MB` (environment only) — the memory limit, in MB of address space;
  `0` = unlimited. Default `4096`, enough for a 128 MP still. Reading a file's
  index is always held to 512 MB of it, because a 1 KB MP4 can declare one that
  takes gigabytes. A service should set less: 2048 is enough for a 48 MP photo or
  an 8K video scaled down.
- `--json` — after writing to a **file** `<output>`, print the result's
  `{"mimetype","extension"}` as JSON to stdout (e.g.
  `{"mimetype":"image/avif","extension":"avif"}`). The media bytes are
  unchanged — `--json` only adds the report — so the output file must be a real
  path, not stdout (which carries the JSON). Lets a caller learn the produced
  type without re-sniffing the bytes.
- `--peek <input>` — identify `<input>` and print
  `{"mimetype","extension","supported","encoding"}` **without** encoding (just
  open + probe). If webify can transcode it, it predicts the output type
  (`image/avif` / `video/mp4` / `audio/mp4`, `supported:true`). Otherwise
  `supported:false` and the source's own type, so a caller hosts the original
  unchanged: media FFmpeg recognizes but webify can't convert is typed by
  **FFmpeg** itself (e.g. `image/heic`); non-media (PDF, SVG, fonts, …) is sniffed by
  a statically-linked, **embedded** **libmagic** — looking *inside* a gzip
  wrapper and reporting the inner type with `encoding:"gzip"` (an HTTP
  `Content-Encoding`). Everything is in the binary, so there is no runtime
  dependency. Always exits 0; the JSON, not the exit code, carries the verdict.
  Takes no `<output>`.
- `-h`, `--help` / `--version` — the usual; `--version` also reports the
  vendored FFmpeg version baked into the binary.

Exit status: 0 on success, 1 when a conversion fails, 2 for usage errors.
Some inputs are refused (status 1) rather than converted badly: an output that is
the same file as the input, a tiled HEIC/AVIF (how phones store photos) and an
AVIF with transparency, which webify can't read whole yet. A damaged or
cut-short file converts with a warning, as long as most of it decodes.
When stderr is a terminal and the input declares a duration, video
conversions print percentage progress.

## Sandbox

Because webify is meant to be pointed at untrusted input, it fences itself the
moment the CLI is parsed and before it opens a single byte: **Landlock** limits
the filesystem to the input file, the output's directory and `$TMPDIR`; a
**seccomp-bpf allowlist** kills (`SIGSYS`) any syscall a transcode doesn't
make — including `execve`, `socket`, `connect`, `ptrace` and `mount` — so a
decoder exploit can neither run a program nor open a network connection; and
`--max-pixels`, `--timeout` and `WEBIFY_MEM_MB` cap a decompression bomb or a
runaway loop, with defaults in force when none is given. The
guards are best-effort (an old kernel simply gets fewer) and never change the
output bytes. Set `WEBIFY_NO_SANDBOX=1` to disable them for debugging (or
`WEBIFY_NO_SECCOMP=1` for just the syscall filter).

Both formats work from stdin/stdout (`-` — and the output argument can simply
be omitted, which means stdout), and piping never changes the result: the
bytes are identical to file i/o, with the seek-needing MP4 spooled through a
temporary file — see [doc/piping.md](doc/piping.md) for how each case is
handled.

## What it does for web delivery

- **Video → H.264/AAC MP4** with the `moov` atom up front (faststart), piped
  output included. x264 runs in pure CRF mode (its lookahead/mbtree plan the
  rate ahead, so no two-pass is needed) at preset `veryslow` — no bitrate cap,
  CRF spends exactly what the chosen quality needs and `--max` bounds the
  resolution.
- **Images → AVIF** (vendored libaom), still or animated (animated GIF →
  animated AVIF, alpha kept as the auxiliary alpha stream when it is really
  used). Stills encode all-intra; everything stays 8-bit 4:2:0 = AV1 Main
  profile.
- **Never upscale; mono stays mono** (96k base, scaling with `-q`);
  smaller-than-480p video is not enlarged.
- **EXIF orientation** and display-matrix rotation are baked into the pixels
  (including the mirrored variants).
- **Interlaced video is deinterlaced** (bwdif), and **HDR video (PQ/HLG) is
  tonemapped** to SDR bt709.
- **Deterministic output** (`AVFMT_FLAG_BITEXACT`), which is what makes the
  piped-output spool byte-identical to a file run.

## Getting it

Build it yourself — everything builds inside Docker, nothing is installed on
the host:

```
./build.sh                        # -> dist/webify (static musl binary)
UPX=1 ./build.sh                  # also upx-compress (~60% smaller, slower start)
PLATFORM=linux/arm64 ./build.sh   # cross-build via qemu/binfmt (slow)
./test.sh                         # smoke test with host ffmpeg/ffprobe/python3
                                  # (behavioral asserts; golden byte checks skip)
TEST=1 ./build.sh                 # hermetic test image: behavioral + byte-exact
                                  # golden hashes against a digest-pinned ffmpeg
FUZZ=1 ./build.sh                 # -> dist/webify_fuzz (libFuzzer build)
```

## Design

- **Zero third-party code** — one C++ file (`src/webify.cpp`) against the
  official FFmpeg API.
- **Official upstream sources only** — every vendored library pinned to a
  release tarball + sha256 in its own `vendor.d/*.sh`, kept current by a
  monthly auto-update PR.
- **Minimal FFmpeg** — `--disable-everything` + whitelist: reads every popular
  video/image format, writes only MP4 and AVIF. Four vendored libraries:
  x264 (H.264 encode), libaom (AV1/AVIF encode), dav1d (AV1 decode), zimg
  (HDR tonemapping).
- **Fully static** (musl) — runs on any Linux of the same architecture,
  including `FROM scratch` containers.

Details — vendoring, the update workflow, CI: [doc/build.md](doc/build.md).

## Documentation

- [doc/build.md](doc/build.md) — building, vendoring, CI, releases
- [doc/piping.md](doc/piping.md) — stdin/stdout behavior
- [doc/calibration.md](doc/calibration.md) — where the `-q` → CRF curves come
  from

## License

webify is licensed under the **GNU General Public License, version 2 or (at
your option) any later version** — see [COPYING](COPYING).

The binary statically links LGPL-2.1+ code (FFmpeg), BSD code (dav1d, libaom,
libmagic), WTFPL code (zimg) — and **GPL-2.0+ code (x264)**, with FFmpeg built
`--enable-gpl`. The combined binary is therefore governed by the GPL-2.0+: if
you redistribute it, GPL terms apply (provide the full corresponding source).
GitHub Releases carry that source as `webify-<tag>-source.tar.gz`: this
repository at the tag plus the exact upstream tarballs `vendor.d` pins
(`./sources.sh <name>` builds it; for releases older than October 2026, which
predate it, run it on a checkout of the tag).
