#!/usr/bin/env bash
# Smoke test for dist/webify: exercises the externally observable claims of the
# simplified webify — video -> H.264/AAC MP4 (faststart, piped output too) and
# image/GIF -> AVIF (still + animated, alpha kept), the -q size ordering, the
# --max box, rotation/EXIF baking, mono audio, HDR tonemapping, interlaced
# sources deinterlaced, the dropped format/effort flags rejected, and
# stdin/stdout byte-identical to file i/o.
# Fixtures are generated on the host: needs ffmpeg, ffprobe, python3.
#
#   ./build.sh && ./test.sh
set -euo pipefail
cd "$(dirname "$0")"
SRCDIR="$PWD" # repo root: where goldens/ lives (cwd changes to a tmp dir below)

WEBIFY="${WEBIFY:-$PWD/dist/webify}"
for tool in ffmpeg ffprobe python3; do
    command -v "$tool" >/dev/null || { echo "missing host tool: $tool"; exit 1; }
done
# the fixture recipes need host ffmpeg >= 6 (-display_rotation is a 6.0
# option); git/master builds report no leading number and skip the check
ffv=$(ffmpeg -version | sed -n '1s/^ffmpeg version n\{0,1\}\([0-9]\{1,\}\).*/\1/p')
if [ -n "$ffv" ] && [ "$ffv" -lt 6 ]; then
    echo "host ffmpeg is too old ($ffv): the fixture recipes need ffmpeg >= 6"
    exit 1
fi
[ -x "$WEBIFY" ] || { echo "missing $WEBIFY — run ./build.sh first"; exit 1; }

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
cd "$TMP"

pass=0 fail=0
t() { # <description> <command...> — command's exit code decides pass/fail
    local d="$1"; shift
    if "$@" >/dev/null 2>&1; then echo "ok   - $d"; pass=$((pass+1))
    else                          echo "FAIL - $d"; fail=$((fail+1)); fi
}
eq()      { [ "$1" = "$2" ]; }
lt()      { [ "$1" -lt "$2" ]; }
has()     { case "$1" in *"$2"*) ;; *) return 1 ;; esac; } # $1 contains $2?
rejects() { ! "$WEBIFY" "$@" 2>/dev/null; }
# <stderr text> <webify args...>: a clean refusal — exit 1 (not a crash, not a
# usage error) that names the reason
refuses() {
    local want="$1" err rc=0; shift
    err=$("$WEBIFY" "$@" 2>&1 >/dev/null) || rc=$?
    [ "$rc" -eq 1 ] && has "$err" "$want"
}

# The encodes dominate the suite's wall time and are all independent (distinct
# outputs, fixture inputs only), so queue them all into one $(nproc)-way pool,
# drained once before the first assert that reads an output. Outputs are
# deterministic (bitexact muxing), so parallel runs change no bytes.
W=$(printf '%q' "$WEBIFY")
JOBS=()
enc()   { JOBS+=("$1"); } # queue one encode command line (runs via bash -c)
drain() {
    # a failed encode must not end the suite here: the asserts on its output name it
    printf '%s\n' "${JOBS[@]}" | xargs -P "$(nproc)" -d '\n' -r -I CMD bash -c CMD ||
        echo "note - an encode exited non-zero; the asserts below tell which"
    JOBS=()
}

ff()       { ffmpeg -hide_banner -loglevel error -y "$@"; }
probe()    { ffprobe -v error -select_streams "$1" -show_entries "stream=$2" -of csv=p=0 "$3"; }
dims()     { probe v:0 width,height "$1" | head -1; } # first line only: mpegts lists the stream once per program
codecs()   { ffprobe -v error -show_entries stream=codec_name -of csv=p=0 "$1" | paste -sd+; } # all streams
channels() { probe a:0 channels "$1"; }
trc()      { probe v:0 color_transfer "$1"; }
pixfmt()   { probe v:0 pix_fmt "$1"; }
size()     { stat -c%s "$1"; }
colors()   { probe v:0 color_space,color_transfer,color_primaries "$1"; }
# frames a player shows: decoded, so the edit list counts (nb_frames ignores it)
frames()   { ffprobe -v error -count_frames -select_streams v:0 -show_entries stream=nb_read_frames -of csv=p=0 "$1"; }
duration() { ffprobe -v error -show_entries format=duration -of csv=p=0 "$1"; } # seconds
near()     { python3 -c 'import sys; a, b, tol = map(float, sys.argv[1:]); sys.exit(abs(a - b) > tol)' "$@"; }
# peak RSS of a command in MB (its exit status is ignored)
peak_mb() {
    python3 -c 'import resource, subprocess, sys
subprocess.run(sys.argv[1:], capture_output=True)
print(resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss // 1024)' "$@"
}
# MP4 faststart: the moov atom must precede the mdat atom
moov_at_head() {
    python3 -c 'import sys
d = open(sys.argv[1], "rb").read()
m = d.find(b"moov"); k = d.find(b"mdat")
sys.exit(0 if 0 <= m < k else 1)' "$1"
}
# combing metric of the first decoded frame, x1000: adjacent-row luma
# differences over two-rows-apart ones — interleaved fields from different
# moments push it well above 1000, clean progressive frames sit below
comb() {
    python3 - "$1" "$(dims "$1")" <<'EOF'
import subprocess as sp, sys
path = sys.argv[1]
w, h = map(int, sys.argv[2].split(",")[:2])
px = sp.run(
    ["ffmpeg", "-v", "error", "-i", path, "-frames:v", "1",
     "-vf", "format=gray", "-f", "rawvideo", "-"],
    capture_output=True).stdout
def diff(step):
    s = 0
    for y in range(0, h - step - 1, 2):
        a, b = px[y*w:(y+1)*w], px[(y+step)*w:(y+step+1)*w]
        s += sum(abs(p - q) for p, q in zip(a, b))
    return s or 1
print(diff(1) * 1000 // diff(2))
EOF
}

# --- fixtures ----------------------------------------------------------------
# The media recipes are independent (each dependency chain runs as one job), so
# they run concurrently: fx backgrounds one, and fx_wait waits PID by PID so a
# failing recipe still aborts the suite under set -e.
FX=()
fx()      { "$@" & FX+=("$!"); }
fx_wait() { local p; for p in "${FX[@]}"; do wait "$p"; done; FX=(); }

fx ff -f lavfi -i "testsrc2=size=640x480:duration=1:rate=1" -frames:v 1 photo.png
# -threads 1 on every re-encoded fixture: libx264/mpeg2 output is thread-count
# dependent, so without it the fixture bytes (and the golden hashes derived from
# them) would vary with the runner's core count. webify's own output is already
# thread-stable (fixed width-based encoder threads + deterministic decode).
{ ff -f lavfi -i "testsrc2=size=1280x720:duration=2:rate=30" \
     -f lavfi -i "sine=frequency=440:duration=2" \
     -c:v libx264 -threads 1 -pix_fmt yuv420p -c:a aac -ac 1 -shortest tv.mp4
  ff -i tv.mp4 -c copy tv.mkv                       # mkv: declares no per-stream rates
  ff -display_rotation 90 -i tv.mp4 -c copy rot.mp4 # portrait via display matrix
} & FX+=("$!")
fx ff -f lavfi -i "testsrc2=size=320x240:duration=1:rate=30" \
   -c:v libx264 -threads 1 -pix_fmt yuv420p -movflags +frag_keyframe+empty_moov frag.mp4 # muted, nb_frames unknown
# a source big/long enough that a veryslow re-encode reliably outlasts --timeout 1
# (its own preset is irrelevant: webify's re-encode time is what counts)
fx ff -f lavfi -i "testsrc2=size=1280x720:duration=8:rate=30" -c:v libx264 -preset ultrafast -pix_fmt yuv420p slow.mp4
# a PNG bomb: 12000x12000 gray (144 MP, over the 128 MP default) in ~200 KB. Its
# size lives only in the IHDR, so FFmpeg learns it by decoding a frame
python3 - > bomb.png <<'EOF' &
import struct, sys, zlib
W = H = 12000
def chunk(t, d): return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
c = zlib.compressobj(9); row = bytes(W + 1)
idat = b"".join(c.compress(row) for _ in range(H)) + c.flush()
sys.stdout.buffer.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 0, 0, 0, 0))
                        + chunk(b"IDAT", idat) + chunk(b"IEND", b""))
EOF
FX+=("$!")
python3 - > evil.mp4 <<'EOF'                      # crafted 64-bit atom size: garbage in must not hang
import struct, sys
out  = b"\x00\x00\x00\x10ftypisom\x00\x00\x02\x00"
out += b"\x00\x00\x00\x01free" + struct.pack(">Q", (1 << 64) - 8)
sys.stdout.buffer.write(out + b"\x00" * 4096)
EOF
fx ff -f lavfi -i "testsrc2=size=320x240:duration=1:rate=30" \
   -f lavfi -i "sine=frequency=440:duration=1" \
   -c:v libx264 -threads 1 -pix_fmt yuv420p -c:a aac -ac 2 -shortest stereo.mp4
fx ff -f lavfi -i "sine=frequency=440:duration=1" audio.wav        # no video stream at all
fx ff -f lavfi -i "testsrc2=size=200x150:duration=1:rate=5" anim.gif
fx ff -f lavfi -i "color=c=red@0.5:size=320x240:rate=1,format=rgba" -frames:v 1 alpha.png
fx ff -f lavfi -i "color=c=red:size=320x240:rate=1,format=rgba" -frames:v 1 opaque.png # alpha channel, all 0xFF
# PQ-tagged HDR. setparams stamps the frame-level color tags so they survive
# across ffmpeg versions — a bare -color_trc doesn't land on the stream under
# ffmpeg 8+ (the hermetic test toolchain), leaving webify nothing to tonemap.
fx ff -f lavfi -i "testsrc2=size=640x480:duration=1:rate=30" \
   -vf "setparams=color_primaries=bt2020:color_trc=smpte2084:colorspace=bt2020nc" \
   -c:v libx264 -threads 1 -pix_fmt yuv420p \
   -color_primaries bt2020 -color_trc smpte2084 -colorspace bt2020nc hdr.mp4
fx ff -f lavfi -i "testsrc2=size=640x480:duration=1:rate=50" \
   -vf "tinterlace=mode=interleave_top,setparams=field_mode=tff" \
   -c:v mpeg2video -threads 1 -flags +ildct+ilme -q:v 3 ilace.ts # truly interlaced 25i (fields 20ms apart)
{ ff -f lavfi -i "testsrc2=size=640x480:duration=1:rate=1" -frames:v 1 -q:v 3 plain.jpg
  python3 - <<'EOF'                               # plain.jpg + EXIF Orientation=6 -> exif.jpg
import struct
jpg   = open("plain.jpg", "rb").read()
tiff  = b"II*\x00\x08\x00\x00\x00" + struct.pack("<H", 1)
tiff += struct.pack("<HHI", 0x0112, 3, 1) + struct.pack("<HH", 6, 0)  # rotate 90 cw
tiff += struct.pack("<I", 0)
exif  = b"Exif\x00\x00" + tiff
open("exif.jpg", "wb").write(jpg[:2] + b"\xff\xe1" +
                             struct.pack(">H", len(exif) + 2) + exif + jpg[2:])
EOF
} & FX+=("$!")
# MPEG program streams: the demuxer names their codecs by probing the payload
fx ff -f lavfi -i "testsrc2=size=320x240:duration=1:rate=25" -f lavfi -i "sine=frequency=440:duration=1" \
   -c:v mpeg2video -threads 1 -c:a mp2 -f vob ps.vob
fx ff -f lavfi -i "testsrc2=size=320x240:duration=1:rate=25" -c:v mpeg1video -threads 1 -f mpeg ps.mpg
# a transport stream whose clock starts at 100 s, as a cut from a broadcast does
fx ff -f lavfi -i "testsrc2=size=320x240:duration=1:rate=25" -c:v mpeg2video -threads 1 -output_ts_offset 100 late.ts
# --max @F: matroska rounds every timestamp to a millisecond
fx ff -f lavfi -i "testsrc2=size=320x240:duration=2:rate=30" -c:v libx264 -preset ultrafast -threads 1 -pix_fmt yuv420p f30.mkv
fx ff -f lavfi -i "testsrc2=size=320x240:duration=2:rate=60" -c:v libx264 -preset ultrafast -threads 1 -pix_fmt yuv420p f60.mkv
fx ff -f lavfi -i "testsrc2=size=320x240:duration=2:rate=50" -c:v libx264 -preset ultrafast -threads 1 -pix_fmt yuv420p f50.mkv
# colour tags: HD tagged bt709; SD PAL tagged with its gamma-2.8 transfer
fx ff -f lavfi -i "testsrc2=size=1280x720:duration=0.2:rate=30" \
   -vf "scale=out_color_matrix=bt709,setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709" \
   -c:v libx264 -preset ultrafast -threads 1 -pix_fmt yuv420p hd709.mp4
fx ff -f lavfi -i "testsrc2=size=720x576:duration=0.2:rate=25" \
   -vf "setparams=color_primaries=bt470bg:color_trc=bt470bg:colorspace=bt470bg" \
   -c:v libx264 -preset ultrafast -threads 1 -pix_fmt yuv420p pal.mp4
# a cinema-wide HD frame: only the width says HD
fx ff -f lavfi -i "testsrc2=size=1280x536:duration=0.2:rate=30" -c:v libx264 -preset ultrafast -threads 1 -pix_fmt yuv420p wide.mp4
# containers that state no frame durations; the AVI has no time for its last frame
fx ff -f lavfi -i "testsrc2=size=320x240:duration=1:rate=25" -c:v flv -threads 1 nodur.flv
fx ff -f lavfi -i "testsrc2=size=320x240:duration=1:rate=25" -c:v mpeg4 -bf 2 -threads 1 nopts.avi
# a GIF whose last frame is held for 2 s (100 + 100 + 2000 ms)
python3 - > hold.gif <<'EOF'
import struct, sys
def frame(delay, px): # 2x1, uncompressed-style LZW: clear, two pixels, end
    bits, n = 0, 0
    for code in (4, px, 1 - px, 5): bits |= code << n; n += 3
    data = bits.to_bytes(2, "little")
    return (b"\x21\xf9\x04\x00" + struct.pack("<H", delay) + b"\x00\x00"
            + b"\x2c" + struct.pack("<4HB", 0, 0, 2, 1, 0) + b"\x02\x02" + data + b"\x00")
sys.stdout.buffer.write(b"GIF89a" + struct.pack("<2H3B", 2, 1, 0x80, 0, 0) + b"\x00\x00\x00\xff\xff\xff"
                        + b"\x21\xff\x0bNETSCAPE2.0\x03\x01\x00\x00\x00"
                        + frame(10, 0) + frame(10, 1) + frame(200, 0) + b"\x3b")
EOF
# damaged inputs: a good MP3 with 5000 zero bytes after it; an MP4 cut short; an
# MP4 whose every sample is zeroed, so nothing in it decodes
{ ff -f lavfi -i "sine=frequency=440:duration=2" -c:a libmp3lame -b:a 128k ok.mp3
  { cat ok.mp3; head -c 5000 /dev/zero; } > tail0.mp3
} & FX+=("$!")
# two JPEGs in one file, the second smaller: how phones store an Ultra HDR photo
fx ff -f lavfi -i "testsrc2=size=160x120:duration=1:rate=1" -frames:v 1 -q:v 3 small.jpg
# 1,086 bytes declaring four tracks of 20 M samples each: the index FFmpeg
# builds for them took 2.8 GB
python3 - > index_bomb.mp4 <<'EOF'
import struct, sys
N, TRACKS = 20_000_000, 4
def box(t, *c): b = b"".join(c); return struct.pack(">I4s", 8 + len(b), t) + b
def full(t, *c): return box(t, b"\0\0\0\0", *c)
def u(*v): return struct.pack(">%dI" % len(v), *v)
mat = u(0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000)
def trak(i):
    stsd = full(b"stsd", u(1), box(b"mp4v", b"\0" * 6 + struct.pack(">H", 1) + b"\0" * 16
        + struct.pack(">HHIIIH", 64, 64, 0x480000, 0x480000, 0, 1) + b"\0" * 32 + struct.pack(">Hh", 24, -1)))
    stbl = box(b"stbl", stsd, full(b"stts", u(1, N, 1)), full(b"stsc", u(1, 1, N, 1)),
               full(b"stsz", u(1, N)), full(b"stco", u(1, 40)))
    minf = box(b"minf", full(b"vmhd", b"\0" * 8), box(b"dinf", full(b"dref", u(1), box(b"url ", u(1)))), stbl)
    mdia = box(b"mdia", full(b"mdhd", u(0, 0, 1000, 1000, 0x55C40000)), full(b"hdlr", u(0), b"vide", b"\0" * 13), minf)
    return box(b"trak", box(b"tkhd", u(7, 0, 0, i, 0, 1000, 0, 0, 0, 0), mat, u(64 << 16, 64 << 16)), mdia)
sys.stdout.buffer.write(box(b"ftyp", b"isom", u(0), b"isom")
    + box(b"moov", full(b"mvhd", u(0, 0, 1000, 1000, 0x10000, 0x1000000, 0, 0), mat, b"\0" * 24, u(TRACKS + 1)),
          *[trak(i + 1) for i in range(TRACKS)])
    + box(b"mdat", b"\0" * 64))
EOF
# non-media assets for the --peek libmagic fallback
printf '%%PDF-1.4\n1 0 obj<<>>endobj\ntrailer<<>>\n%%%%EOF\n' > doc.pdf
printf '<svg xmlns="http://www.w3.org/2000/svg" width="4" height="4"/>\n' > pic.svg
gzip -c pic.svg > pic.svgz                          # a gzip-compressed asset
printf 'plain text body\n' > note.txt
python3 -c 'import sys; sys.stdout.buffer.write(bytes(range(8))*16)' > junk.bin  # no magic
python3 -c 'import json,sys; sys.stdout.write(json.dumps({"items":list(range(4000))}))' > data.json  # >8KB JSON
gzip -c data.json > data.json.gz                    # gzipped JSON, inner >8KB
fx_wait
cat plain.jpg small.jpg > two.jpg
head -c $(($(size tv.mkv) / 2)) tv.mkv > cut.mkv
python3 - <<'EOF'                                 # tv.mp4 cut short (moov first), and stereo.mp4 with its samples zeroed
import subprocess
subprocess.run("ffmpeg -v error -y -i tv.mp4 -c copy -movflags +faststart fs.mp4", shell=True, check=True)
d = open("fs.mp4", "rb").read(); open("cut.mp4", "wb").write(d[:len(d) * 6 // 10])
d = open("frag.mp4", "rb").read(); out = bytearray(d); o = 0
while o < len(d):                                 # zero every mdat payload, keep the boxes
    n = int.from_bytes(d[o:o+4], "big")
    if d[o+4:o+8] == b"mdat": out[o+8:o+n] = bytes(n - 8)
    o += n
open("dead.mp4", "wb").write(out)
EOF
# a 2x1 grid AVIF, the layout phones use for HEIC: the shown image is a "grid"
# item, its tiles are items of their own (ffmpeg cannot write one)
ff -f lavfi -i "testsrc2=size=64x64:rate=1" -frames:v 1 tile.png
"$WEBIFY" tile.png tile.avif
python3 - <<'EOF'
import struct
def boxes(b):
    o = 0
    while o < len(b):
        s, t = struct.unpack(">I4s", b[o:o+8]); yield t, b[o+8:o+s]; o += s
def find(b, path):
    for t, p in boxes(b):
        if t == path[0]:
            p = p[4:] if t == b"meta" else p
            return p if len(path) == 1 else find(p, path[1:])
def B(t, p): return struct.pack(">I4s", len(p) + 8, t) + p
def F(t, v, fl, p): return B(t, struct.pack(">I", v << 24 | fl) + p)
src = open("tile.avif", "rb").read()
prop = {t: p for t, p in boxes(find(src, [b"meta", b"iprp", b"ipco"]))}
tile = find(src, [b"mdat"])
ipco = B(b"ispe", prop[b"ispe"]) + B(b"av1C", prop[b"av1C"]) + B(b"pixi", prop[b"pixi"]) + F(b"ispe", 0, 0, struct.pack(">II", 128, 64))
ipma = F(b"ipma", 0, 0, struct.pack(">I", 3) + b"".join(struct.pack(">HB", i, 3) + bytes([1, 0x82, 3]) for i in (1, 2))
         + struct.pack(">HB", 3, 2) + bytes([4, 3]))
infe = lambda i, t, fl=0: F(b"infe", 2, fl, struct.pack(">HH4s", i, 0, t) + b"\0")
iinf = F(b"iinf", 0, 0, struct.pack(">H", 3) + infe(1, b"av01", 1) + infe(2, b"av01", 1) + infe(3, b"grid"))
iref = F(b"iref", 0, 0, B(b"dimg", struct.pack(">4H", 3, 2, 1, 2)))
hdlr = F(b"hdlr", 0, 0, struct.pack(">I4s12x", 0, b"pict") + b"\0")
data = [tile, tile, bytes([0, 0, 0, 1]) + struct.pack(">HH", 128, 64)]
ftyp = B(b"ftyp", b"avif" + struct.pack(">I", 0) + b"avifmif1miaf")
def meta(off):
    e = b""
    for i, d in enumerate(data): e += struct.pack(">HHHII", i + 1, 0, 1, off, len(d)); off += len(d)
    iloc = F(b"iloc", 0, 0, bytes([0x44, 0]) + struct.pack(">H", 3) + e)
    return F(b"meta", 0, 0, hdlr + F(b"pitm", 0, 0, struct.pack(">H", 3)) + iloc + iinf + iref + B(b"iprp", B(b"ipco", ipco) + ipma))
open("grid.avif", "wb").write(ftyp + meta(len(ftyp) + len(meta(0)) + 8) + B(b"mdat", b"".join(data)))
EOF

# --- CLI contract --------------------------------------------------------------
t "--help exits 0 and prints usage"        bash -c "$W --help | grep -q usage"
t "--version names webify and FFmpeg"      bash -c "$W --version | grep -q 'webify .*FFmpeg'"
t "-q 11 (out of range) rejected"          rejects -q 11 in out
t "-q 60 (old 0-100 scale) rejected"       rejects -q 60 in out
t "--max bogus rejected"                   rejects --max bogus in out
t "dropped flag --next rejected"           rejects --next in out
t "dropped flag --legacy rejected"         rejects --legacy in out
t "dropped flag --fast rejected"           rejects --fast in out
t "dropped flag --best rejected"           rejects --best in out
t "no file arguments rejected"             rejects
t "three file arguments rejected"          rejects in out extra
t "input with neither video nor audio rejected"  rejects note.txt x.mp4
t "--max-pixels negative rejected"         rejects --max-pixels -5 in out
t "--max-pixels non-numeric rejected"      rejects --max-pixels abc in out
t "--timeout negative rejected"            rejects --timeout -1 in out

# --- sandbox: Landlock + seccomp fence, bomb + timeout guards -------------------
# the selftest forks a child, installs the full sandbox, then attempts socket();
# a live seccomp filter kills it with SIGSYS (prints "blocked"), the escape
# hatch lets it through ("allowed")
t "sandbox: seccomp filter is active"      bash -c "$W --sandbox-selftest | grep -q blocked"
t "sandbox: WEBIFY_NO_SANDBOX disables it" bash -c "WEBIFY_NO_SANDBOX=1 $W --sandbox-selftest | grep -q allowed"
t "sandbox: WEBIFY_NO_SECCOMP disables it" bash -c "WEBIFY_NO_SECCOMP=1 $W --sandbox-selftest | grep -q allowed"
# --max-pixels bomb guard: photo.png is 640x480 = 307200 px (the encodes that
# must succeed fenced are pooled and asserted after the drain, below)
t "guard: --max-pixels 1000 rejects photo" rejects --max-pixels 1000 photo.png sb2.avif
# the bomb's size is only known by decoding it: the probe decoder gets
# max_pixels too, so it refuses before allocating the 144 MB canvas (without
# that, both modes peaked at ~150 MB before the guard saw the size)
t "guard: PNG bomb rejected"               rejects bomb.png bomb.avif
t "guard: PNG bomb never allocated"        lt "$(peak_mb "$WEBIFY" bomb.png bomb2.avif)" 64
t "guard: --peek PNG bomb never allocated" lt "$(peak_mb "$WEBIFY" --peek bomb.png)" 64
# the default memory limit, tighter still while a file's index is read
t "guard: MP4 index bomb, --peek stays small" lt "$(peak_mb "$WEBIFY" --peek index_bomb.mp4)" 600
t "guard: MP4 index bomb, transcode stays small" lt "$(peak_mb "$WEBIFY" index_bomb.mp4 ib.mp4)" 600
t "guard: MP4 index bomb rejected"         refuses "" index_bomb.mp4 ib.mp4
# what a real run gets with no option or variable set, read off the process
"$WEBIFY" slow.mp4 lim.mp4 2>/dev/null & lim=$!
for _ in $(seq 50); do grep -qs '^Seccomp:.*2' "/proc/$lim/status" && break; sleep 0.1; done
cp "/proc/$lim/limits" limits.txt; cp "/proc/$lim/status" status.txt
kill "$lim"; wait "$lim" 2>/dev/null || true
t "guard: memory is limited by default"    grep -qE '^Max address space +4294967296 ' limits.txt
t "guard: time is limited by default"      grep -qE '^Max cpu time +[0-9]+ ' limits.txt
t "sandbox: seccomp filter is on in a real run" grep -qE '^Seccomp:\s+2' status.txt
t "guard: WEBIFY_MEM_MB lowers the limit"  bash -c "! WEBIFY_MEM_MB=32 $W photo.png mem.avif 2>/dev/null"
t "guard: WEBIFY_MEM_MB=0 lifts it"        env WEBIFY_MEM_MB=0 "$WEBIFY" tile.png mem0.avif
# the source must survive naming it as the output, under any name
cp frag.mp4 same.mp4; ln -s same.mp4 link.mp4; ln same.mp4 hard.mp4
t "guard: output == input refused"         refuses "same file" same.mp4 same.mp4
t "guard: output linked to the input refused" refuses "same file" link.mp4 hard.mp4
t "guard: ... and the source is untouched" cmp -s same.mp4 frag.mp4
# an image webify would only convert in part: say so and leave it to the caller
t "image: tiled (grid) image refused"      refuses "tile" grid.avif grid_out.avif
t "--peek tiled image -> its own type, unsupported" eq "$("$WEBIFY" --peek grid.avif)" '{"mimetype":"image/avif","extension":"avif","supported":false,"encoding":""}'
# --peek applies the transcode's gate: over the guard is supported:false with
# the source's type (not a promised output the transcode then rejects)
t "guard: --peek PNG bomb unsupported"     has "$("$WEBIFY" --peek bomb.png)" '"supported":false'
t "guard: --peek over --max-pixels unsupported" has "$("$WEBIFY" --max-pixels 1000 --peek photo.png)" '"supported":false'
pv=$("$WEBIFY" --max-pixels 1000 --peek tv.mp4)
t "guard: --peek mp4 over it unsupported"  has "$pv" '"supported":false'
t "guard: --peek mp4 over it -> video/mp4" has "$pv" '"mimetype":"video/mp4"'
t "guard: --peek mkv over it -> video/*"   has "$("$WEBIFY" --max-pixels 1000 --peek tv.mkv)" '"mimetype":"video/webm"'

# --- --peek: identify (no encode); media via FFmpeg, the rest via libmagic -----
# webify-native output types (exact — webify owns them)
t "--peek image -> image/avif, supported"    eq "$("$WEBIFY" --peek photo.png)" '{"mimetype":"image/avif","extension":"avif","supported":true,"encoding":""}'
t "--peek animated gif -> image/avif"        eq "$("$WEBIFY" --peek anim.gif)"  '{"mimetype":"image/avif","extension":"avif","supported":true,"encoding":""}'
t "--peek video -> video/mp4, supported"     eq "$("$WEBIFY" --peek tv.mp4)"    '{"mimetype":"video/mp4","extension":"mp4","supported":true,"encoding":""}'
# libmagic fallback for non-media (substring: robust to db bumps)
t "--peek pdf -> application/pdf"            has "$("$WEBIFY" --peek doc.pdf)"  '"mimetype":"application/pdf","extension":"pdf","supported":false,"encoding":""'
t "--peek svg (undecodable) -> svg"         has "$("$WEBIFY" --peek pic.svg)"  '"mimetype":"image/svg+xml","extension":"svg","supported":false'
t "--peek gzipped svg -> inner type + gzip" has "$("$WEBIFY" --peek pic.svgz)" '"mimetype":"image/svg+xml","extension":"svg","supported":false,"encoding":"gzip"'
t "--peek text -> text/plain (built-in)"    has "$("$WEBIFY" --peek note.txt)" '"mimetype":"text/plain"'
t "--peek json -> application/json"         has "$("$WEBIFY" --peek data.json)" '"mimetype":"application/json","extension":"json","supported":false,"encoding":""'
t "--peek gzipped json (>8KB inner) -> json + gzip" has "$("$WEBIFY" --peek data.json.gz)" '"mimetype":"application/json","extension":"json","supported":false,"encoding":"gzip"'
# audio-only: webify transcodes it to AAC/m4a -> supported
t "--peek audio-only -> audio/mp4, supported" has "$("$WEBIFY" --peek audio.wav)" '"mimetype":"audio/mp4","extension":"m4a","supported":true'
t "--peek unknown bytes -> octet-stream"    has "$("$WEBIFY" --peek junk.bin)"  '"mimetype":"application/octet-stream","extension":"","supported":false'
t "--peek exits 0 even when unsupported"     bash -c "$W --peek junk.bin >/dev/null"
t "--peek with an <output> rejected"         rejects --peek photo.png out.x
t "--peek combined with --json rejected"     rejects --peek --json photo.png

# --- encodes (the assert blocks below only read the outputs) -------------------
# images -> AVIF
enc "$W photo.png  q_def.avif"
enc "$W -q 8   photo.png q8.avif"
enc "$W -q 2   photo.png q2.avif"
enc "$W -q 9   photo.png q9.avif"
enc "$W -m 240  photo.png m240.avif"
enc "$W -m 2000 photo.png m2000.avif"
enc "$W - - < photo.png > piped.avif"
enc "$W photo.png > noout.avif"  # <output> omitted: stdout
enc "$W anim.gif anim.avif"
enc "$W alpha.png alpha.avif"
enc "$W opaque.png opaque.avif"
enc "$W exif.jpg exif.avif"
# video -> H.264/AAC MP4
enc "$W tv.mp4 v_def.mp4"
enc "$W -q 2 tv.mp4 v_q2.mp4"
enc "$W -q 9 tv.mp4 v_q9.mp4"
enc "$W rot.mp4 v_rot.mp4"
enc "$W tv.mkv v_file.mp4"      # identity pair on mkv: also covers piping a container with no header rates
enc "$W - - < tv.mkv > v_piped.mp4"
enc "$W tv.mkv > v_noout.mp4"   # <output> omitted: stdout
enc "$W frag.mp4 v_frag.mp4"
enc "$W stereo.mp4 v_stereo.mp4"
enc "$W hdr.mp4 v_hdr.mp4"
enc "$W ilace.ts v_ilace.mp4"
# audio-only -> AAC in .m4a (the mp4 muxer with just an audio stream)
enc "$W audio.wav a_def.m4a"
enc "$W - - < audio.wav > a_piped.m4a"
# guards + --json (exit status / stdout captured to files, asserted below)
enc "$W --max-pixels 500000 photo.png sb3.avif"
enc "timeout 20 $W --timeout 1 slow.mp4 slow_out.mp4 >/dev/null 2>&1; echo \$? > slow.rc"
enc "$W --json photo.png j1.avif > j1.avif.json"
enc "$W --json tv.mp4 j1.mp4 > j1.mp4.json"
enc "mkdir spool; TMPDIR=spool $W --timeout 1 slow.mp4 - > /dev/null 2>&1 || true"
# regressions: frame count, colour tags, --max @F, program streams, damage
enc "$W hold.gif hold.avif"
enc "$W ps.vob v_vob.mp4"
enc "$W ps.mpg v_mpg.mp4"
enc "$W late.ts v_late.mp4"
enc "$W nodur.flv v_flv.mp4"
enc "$W nopts.avi v_avi.mp4"
enc "$W -m @30 f30.mkv v_f30.mp4"
enc "$W -m @30 f60.mkv v_f60.mp4"
enc "$W -m @30 f50.mkv v_f50.mp4"
enc "$W hd709.mp4 v_hd709.mp4"
enc "$W pal.mp4 v_pal.mp4"
enc "$W wide.mp4 v_wide.mp4"
enc "$W tail0.mp3 a_tail0.m4a 2>/dev/null"
enc "$W cut.mkv v_cutmkv.mp4 2>/dev/null"
enc "$W cut.mp4 v_cutmp4.mp4 2>/dev/null"
enc "$W - - < two.jpg > two_piped.avif 2>/dev/null"
enc "$W two.jpg two_file.avif"
drain

# --- sandbox + guards: pooled results ------------------------------------------
# every pooled encode ran under the default (sandboxed) binary — the whole suite
# running green already proves the allowlist is complete; this asserts one
# explicitly for a clear signal
t "sandbox: image encode works fenced"     grep -aq ftypavif q_def.avif
t "guard: --max-pixels 500000 allows photo" grep -aq ftypavif sb3.avif
# --timeout: a veryslow re-encode of an 8s 720p source cannot finish in 1s, and
# the outer `timeout 20` proves webify killed itself (exit != 0 and != 124/hang)
t "guard: --timeout 1 kills a slow encode" bash -c 'c=$(cat slow.rc); [ "$c" -ne 0 ] && [ "$c" -ne 124 ]'
t "guard: --timeout leaves no temp file"   eq "$(ls spool)" ""

# --- --json: transcode to a file, report {mimetype,extension} on stdout --------
t "--json image: stdout reports avif"        eq "$(cat j1.avif.json)" '{"mimetype":"image/avif","extension":"avif"}'
t "--json video: stdout reports mp4"         eq "$(cat j1.mp4.json)"  '{"mimetype":"video/mp4","extension":"mp4"}'
t "--json writes a valid AVIF file"          grep -aq ftypavif j1.avif
t "--json bytes == a plain run (additive)"   bash -c "cmp -s j1.avif q_def.avif && cmp -s j1.mp4 v_def.mp4"
t "--json to a stdout output rejected"       rejects --json photo.png -
t "--json with no explicit <output> rejected" rejects --json photo.png

# --- golden hashes (hermetic ffmpeg only) --------------------------------------
# Encoded outputs are byte-deterministic (AVFMT_FLAG_BITEXACT), but the *fixtures*
# depend on the exact ffmpeg that produced them — so byte-exact golden checks
# only run under WEBIFY_GOLDEN=1, which the Dockerfile `test` stage sets (it pins
# ffmpeg by digest). A dev running ./test.sh with host ffmpeg skips them and gets
# the behavioral asserts only. REBASELINE=1 rewrites goldens/<arch>.sha256 (used
# by rebaseline.yml on vendor bumps). Hashes are per-arch: x264/libaom SIMD is
# not guaranteed bit-identical across amd64/arm64.
# Every encoded path is thread-stable, the HDR tonemap included (its dithering
# zscale is pinned to one thread — error diffusion across slices would make it
# depend on the core count).
GOLDEN_OUTPUTS="q_def.avif q2.avif q9.avif m240.avif m2000.avif anim.avif \
alpha.avif opaque.avif exif.avif v_def.mp4 v_q2.mp4 v_q9.mp4 v_rot.mp4 \
v_file.mp4 v_frag.mp4 v_stereo.mp4 v_ilace.mp4 v_hdr.mp4 a_def.m4a"
if [ -n "${WEBIFY_GOLDEN:-}${REBASELINE:-}" ]; then
    case "$(uname -m)" in
        x86_64)  garch=amd64 ;;
        aarch64) garch=arm64 ;;
        *)       garch="$(uname -m)" ;;
    esac
    gdir="${GOLDEN_DIR:-$SRCDIR/goldens}"
    gfile="$gdir/$garch.sha256"
    if [ -n "${REBASELINE:-}" ]; then
        mkdir -p "$gdir"
        for o in $GOLDEN_OUTPUTS; do sha256sum "$o"; done | sort -k2 > "$gfile"
        echo "== rebaselined $gfile =="; cat "$gfile"
    elif [ -f "$gfile" ]; then
        for o in $GOLDEN_OUTPUTS; do
            want=$(awk -v f="$o" '$2==f{print $1}' "$gfile")
            got=$(sha256sum "$o" | cut -d' ' -f1)
            if [ -n "$want" ] && [ "$want" = "$got" ]; then
                echo "ok   - golden: $o"; pass=$((pass+1))
            else
                echo "FAIL - golden: $o (want ${want:-<none>}, got $got)"
                fail=$((fail+1))
            fi
        done
    else
        echo "warn - no golden file $gfile for $garch; byte checks skipped"
    fi
fi

# --- images (AVIF) -------------------------------------------------------------
t "image: still -> AVIF (ftyp brand)"                 grep -aq ftypavif q_def.avif
t "image: default == -q 8 byte-identical"             cmp -s q_def.avif q8.avif
t "image: -q 2 smaller than -q 8"                     lt "$(size q2.avif)" "$(size q8.avif)"
t "image: -q 8 smaller than -q 9"                     lt "$(size q8.avif)" "$(size q9.avif)"
t "image: --max 240 fits the box (640x480 -> 240x180)" eq "$(dims m240.avif)" "240,180"
t "image: never upscaled (--max 2000)"                eq "$(dims m2000.avif)" "640,480"
t "image: stdin -> stdout is a valid AVIF"            grep -aq ftypavif piped.avif
t "image: omitted output goes to stdout"              grep -aq ftypavif noout.avif
t "image: default still stays 4:2:0"                  eq "$(pixfmt q_def.avif)" "yuv420p"
t "image: premium -q still stays 4:2:0 (Main profile)" eq "$(pixfmt q9.avif)" "yuv420p"
t "image: animated gif -> animated AVIF (avis brand)" grep -aq ftypavis anim.avif
t "image: EXIF orientation baked in (-> 480x640)"     eq "$(dims exif.avif)" "480,640"
t "image: alpha kept (auxiliary alpha stream)"        grep -aq "auxiliary:alpha" alpha.avif
t "image: fully opaque alpha channel dropped"         bash -c "! grep -aq 'auxiliary:alpha' opaque.avif"
t "image: transparent AVIF input refused"             refuses "transparen" alpha.avif alpha2.avif
t "--peek transparent AVIF -> unsupported"            eq "$("$WEBIFY" --peek alpha.avif)" '{"mimetype":"image/avif","extension":"avif","supported":false,"encoding":""}'
t "image: a second JPEG in the file is ignored"       eq "$(dims two_file.avif)" "640,480"
t "image: ... and a piped one gives the same still"   cmp -s two_piped.avif two_file.avif
t "image: animation keeps the last frame's delay"     near "$(duration hold.avif)" 2.2 0.05

# --- video (H.264/AAC MP4) -----------------------------------------------------
t "video: H.264 + AAC"                                eq "$(codecs v_def.mp4)" "h264+aac"
t "video: 720p source fits the default 480 box"       eq "$(dims v_def.mp4)" "854,480"
t "video: mono source stays mono"                     eq "$(channels v_def.mp4)" "1"
t "video: stereo source stays stereo"                 eq "$(channels v_stereo.mp4)" "2"
t "video: HDR (PQ) tonemapped to SDR bt709"           eq "$(trc v_hdr.mp4)" "bt709"
t "video: interlaced fixture really combs"            lt 1100 "$(comb ilace.ts)"
t "video: interlaced source deinterlaced (bwdif)"     lt "$(comb v_ilace.mp4)" 1000
t "video: -q 2 smaller than -q 9"                     lt "$(size v_q2.mp4)" "$(size v_q9.mp4)"
t "video: display-matrix rotation baked in"           eq "$(dims v_rot.mp4)" "270,480"
t "video: moov at the head (faststart)"               moov_at_head v_def.mp4
# the buffersrc args must declare every property the frames carry (FFmpeg 9.1
# added the chroma location), or the graph warns on each transcode
{ "$WEBIFY" frag.mp4 props.mp4 && "$WEBIFY" alpha.png props.avif; } 2>props.log || true
t "video: source frames match the declared filter input" bash -c "[ -s props.mp4 ] && [ -s props.avif ] && ! grep -q 'Changing video frame properties' props.log"
t "video: no frame lost (30 in, 30 shown)"            eq "$(frames v_frag.mp4)" "30"
t "video: no frame lost, interlaced (25)"             eq "$(frames v_ilace.mp4)" "$(frames ilace.ts)"
t "video: no frame lost, flv"                         eq "$(frames v_flv.mp4)" "25"
t "video: no frame lost or misplaced, avi"            eq "$(frames v_avi.mp4) $(ffprobe -v error -show_entries packet=pts -of csv=p=0 v_avi.mp4 | sort -u | wc -l) $(duration v_avi.mp4)" "25 25 1.000000"
t "video: HD tagged bt709 stays bt709 at 480p"        eq "$(colors v_hd709.mp4)" "bt709,bt709,bt709"
t "video: untagged HD is tagged bt709"                eq "$(colors v_def.mp4)" "bt709,bt709,bt709"
t "video: untagged HD known by its width alone"       eq "$(colors v_wide.mp4)" "bt709,bt709,bt709"
t "video: untagged SD is tagged bt601"                eq "$(colors v_frag.mp4)" "smpte170m,bt709,smpte170m"
t "video: PAL keeps its tags, minus gamma 2.8"        eq "$(colors v_pal.mp4)" "bt470bg,bt709,bt470bg"
t "video: --max @30 keeps all of a 30 fps mkv"        eq "$(frames v_f30.mp4)" "60"
t "video: --max @30 halves a 60 fps mkv"              eq "$(frames v_f60.mp4)" "60"
t "video: --max @30 halves a 50 fps mkv evenly"       eq "$(frames v_f50.mp4)" "50"
t "video: MPEG-2 program stream (.vob)"               eq "$(codecs v_vob.mp4) $(frames v_vob.mp4)" "h264+aac 25"
t "video: MPEG-1 program stream (.mpg)"               eq "$(codecs v_mpg.mp4) $(frames v_mpg.mp4)" "h264 25"
t "--peek program stream -> video/mp4"                has "$("$WEBIFY" --peek ps.vob)" '"mimetype":"video/mp4","extension":"mp4","supported":true'
t "video: a late start leaves no blank lead-in"       near "$(ffprobe -v error -show_entries format=start_time -of csv=p=0 v_late.mp4)" 0 0.1
t "damage: truncated mkv keeps what decodes"          lt 20 "$(frames v_cutmkv.mp4)"
t "damage: truncated mp4 keeps what decodes"          lt 20 "$(frames v_cutmp4.mp4)"
t "damage: nothing decodable is refused"              refuses "" dead.mp4 dead_out.mp4
t "video: piped i/o byte-identical to file i/o"       cmp -s v_file.mp4 v_piped.mp4
t "video: omitted output goes to stdout"              cmp -s v_file.mp4 v_noout.mp4
t "video: piped output keeps moov at the head"        moov_at_head v_piped.mp4

# --- audio-only (AAC in .m4a) --------------------------------------------------
t "audio: audio-only encodes to AAC"                  eq "$(codecs a_def.m4a)" "aac"
t "audio: output has no video stream"                 eq "$(probe v:0 codec_name a_def.m4a)" ""
t "audio: mono source stays mono"                     eq "$(channels a_def.m4a)" "1"
t "audio: moov at the head (faststart)"               moov_at_head a_def.m4a
t "audio: piped i/o byte-identical to file i/o"       cmp -s a_def.m4a a_piped.m4a
t "damage: junk after an mp3 does not lose it"        near "$(duration a_tail0.m4a)" 2 0.2
t "video: muted fragmented mp4 stays video"           eq "$(codecs v_frag.mp4)" "h264"
t "video: crafted mp4 input does not hang"            bash -c "timeout 5 $W - - < evil.mp4 > /dev/null 2>&1; [ \$? -ne 124 ]"

echo
[ "$fail" -eq 0 ] && echo "all $pass tests passed" || { echo "$fail of $((pass+fail)) tests FAILED"; exit 1; }
