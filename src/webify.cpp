/*
 * webify — transcode any popular video file to H.264/AAC MP4, any popular audio
 * file to AAC M4A, or any popular image file to AVIF (auto-detected). One option
 * set covers every mode:
 * -q/--quality 0-10 (mapped to the x264 CRF for video, the AVIF CRF for
 * images) and -m/--max [HxW | S][@F] (downscale to fit H px tall / W px wide —
 * a single number S bounds both, a missing side ("480x", "x854") is
 * unbounded — never upscale; @F is a video-only frame rate cap, off by
 * default).
 *
 * This is a deliberately simplified descendant of the original `webify`: it
 * always writes the two formats above, at one tuned effort level, with no
 * format or effort switches. Everything is still tuned for serving the result
 * over the internet:
 *   - video → H.264/AAC MP4 (vendored x264) with the moov atom up front
 *     (faststart), piped output included via a temp-file spool (only the
 *     no-temp-file fallback writes a fragmented MP4). x264 runs in pure CRF
 *     mode at preset veryslow (its lookahead/mbtree plan the rate ahead, so no
 *     two-pass is needed); -q maps directly onto a recommended CRF and the
 *     audio bitrate scales with it. No bitrate cap — CRF spends what the
 *     quality needs, and --max bounds the resolution
 *   - images → AVIF (vendored libaom), still or animated (animated GIF →
 *     animated AVIF, alpha kept as the auxiliary alpha stream). -q maps
 *     directly onto a recommended AVIF CRF; stills encode all-intra
 *     (still-picture), animations inter-code at the video gop. Everything stays
 *     8-bit 4:2:0 — AV1 Main profile, the one profile hardware decoders
 *     reliably implement
 *   - mono audio stays mono (96k base) instead of being upmixed to stereo
 *     (128k); -q scales the AAC bitrate, and a lossy source's own rate caps it
 *   - EXIF orientation (frame side data) and display-matrix rotation are baked
 *     into the pixels, including the mirrored variants
 *   - interlaced video frames are deinterlaced (bwdif, always in the video
 *     chain): frames the decoder flags interlaced are rebuilt before any
 *     rotation/scaling touches their fields, progressive frames pass through
 *     untouched
 *   - HDR video (PQ/HLG) is tonemapped to SDR bt709 (zscale linearize + hable),
 *     with the source peak taken from in-stream SEI or container metadata
 *     (1000-nit fallback) since ffmpeg 8's zscale strips HDR side data before
 *     tonemap can read it; the final float → 8-bit step is error-diffusion
 *     dithered or the smooth gradients tonemapping produces would band visibly
 *   - never upscale: smaller-than-480p video is not enlarged, and --max only
 *     ever shrinks
 *   - output is deterministic (AVFMT_FLAG_BITEXACT on the muxer), which is what
 *     makes the piped-output spool byte-identical to a file run
 *   - progress on stderr when it is a terminal and the duration is known
 *
 * -q is the only quality dial: it maps directly onto each encoder's own CRF,
 * using values recommended for web delivery (see doc/calibration.md). There is
 * no cross-format calibration and no separate bitrate budget — each encoder's
 * CRF is its own quality control, and --max picks the resolution.
 *
 * Official libav* API only; structure follows FFmpeg's doc/examples/transcode.c.
 */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* the sandbox (see the ==== Sandbox ==== section): Landlock fences the
 * filesystem, a seccomp allowlist kills exec/socket/ptrace, and rlimits/timers
 * cap a bomb or a runaway loop. Linux-only, which webify already is. */
#include <libgen.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>

#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/landlock.h>
#include <linux/seccomp.h>

#include <magic.h> /* libmagic: content sniffing for --peek's non-media fallback */
#include <zlib.h>  /* gunzip the head ourselves to sniff inside a gzip wrapper */

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/avstring.h>
#include <libavutil/channel_layout.h>
#include <libavutil/display.h>
#include <libavutil/imgutils.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixdesc.h>
#include <libavutil/samplefmt.h>
}

/* the embedded compiled libmagic database (magic.mgc), linked in by the Docker
 * build via `ld -r -b binary` so webify stays a single self-contained binary */
extern "C" {
extern const unsigned char _binary_magic_mgc_start[];
extern const unsigned char _binary_magic_mgc_end[];
}

/* the release tag, baked in by the Docker build arg (build.yml passes
 * github.ref_name on tag builds); local/branch builds report "dev" */
#ifndef WEBIFY_VERSION
#define WEBIFY_VERSION "dev"
#endif

#define VIDEO_FILTERS "format=yuv420p" /* the scale step is built in init_video */
/* always first in the video chain: frames the decoder flagged interlaced are
 * deinterlaced, progressive frames pass through untouched (a zero-copy ref
 * forward), so this needs no detection step and handles mixed/telecined
 * streams per frame. It must run before transpose (rotation would turn the
 * fields into columns) and before scaling (fields are interleaved source
 * lines); send_frame keeps the frame rate */
#define DEINT_FILTER "bwdif=mode=send_frame:deint=interlaced,"
/* FFmpeg's native AAC encoder takes planar float (fltp) */
#define AUDIO_FILTERS "aresample=48000,aformat=sample_fmts=fltp:channel_layouts=%s"
/* high-quality swscale conversions for the image pipeline (rounding flags are
 * no-ops where they don't apply; lanczos only kicks in for --max scaling, and
 * libaom takes no RGB so swscale always does the RGB→YUV subsampling) */
#define IMAGE_SWS "lanczos+accurate_rnd+full_chroma_int+full_chroma_inp"
/* the video downscale: sharper than swscale's default bicubic, which needs
 * 5-14% more bytes for the same VMAF. No effect when nothing is scaled */
#define VIDEO_SWS "lanczos+accurate_rnd"

/* -q/--quality and the --max box mean the same thing in both the video and
 * image pipelines, so callers don't care which one runs */
static struct {
    int    max_w;   /* 0 = unbounded */
    int    max_h;   /* 0 = unbounded (video: 480 when no box is given at all) */
    double quality; /* internal 0-100 scale (CLI -q is 0-10, x10 at parse),
                       higher = better; <0 = per-mode default */
    double max_fps; /* video only; 0 = keep every frame */
    long   max_pixels; /* reject any decoded frame bigger than this (w*h); a
                          decompression-bomb guard. 0 = unbounded */
    int    timeout;    /* wall-clock ceiling in seconds; 0 = unlimited, <0 =
                          the mode's default (sandbox_limits) */
} opt = { 0, 0, -1.0, 0, 134217728L /* 128 MP */, -1 };

/* progress on stderr, only when it is a terminal and the duration is known */
static struct {
    int         tty;
    int64_t     duration; /* of the input, in AV_TIME_BASE units */
    const char *label;    /* NULL = progress off */
    int         pct;      /* last percentage printed */
} prog = { 0, 0, NULL, -1 };

static void progress_tick(double t)
{
    int pct;

    if (!prog.tty || !prog.label || prog.duration <= 0)
        return;
    pct = (int)(t * 100.0 * AV_TIME_BASE / prog.duration);
    pct = av_clip(pct, 0, 100);
    if (pct != prog.pct) {
        fprintf(stderr, "\r%s %3d%%", prog.label, pct);
        prog.pct = pct;
    }
}

static void progress_start(const char *label)
{
    prog.label = label;
    prog.pct   = -1; /* the first tick always prints */
}

static void progress_done(void)
{
    if (prog.tty && prog.label)
        fprintf(stderr, "\r\033[K"); /* leave a clean line behind */
    prog.label = NULL;
}

struct Pipe {
    int              in_index;    /* stream index in the input file  */
    int              out_index;   /* stream index in the output file */
    int              out_index_a; /* AVIF alpha: the auxiliary stream */
    AVCodecContext  *dec;
    AVCodecContext  *enc;
    AVCodecContext  *enc_a;     /* AVIF alpha plane encoder (or NULL)       */
    AVFilterGraph   *graph;
    AVFilterContext *src;
    AVFilterContext *sink;
    AVFrame         *dec_frame;
    AVFrame         *filt_frame;
    AVPacket        *enc_pkt;
    int              prog;      /* report progress from this pipe's frames  */
    double           min_gap;   /* --max @F as a minimum pts spacing (s)    */
    double           next_keep; /* next pts (s) that won't be dropped       */
    int64_t          ts_off;    /* the input's start, taken off every pts   */
    int64_t          next_pts;  /* where the last frame ends                */
    int              frames;    /* frames decoded                           */
    int              bad;       /* packets the decoder gave up on           */
};

/* av_err2str's compound literal is not valid C++ */
static const char *err2str(int errnum)
{
    static char buf[AV_ERROR_MAX_STRING_SIZE];
    return av_make_error_string(buf, sizeof(buf), errnum);
}

/* a frame of w*h pixels within the --max-pixels bomb guard? Checked against the
 * container's coded dimensions (check_picture, before the decoder allocates) and
 * again against each decoded frame (headers can lie). */
static int pixels_ok(int w, int h)
{
    return opt.max_pixels <= 0 || (long)w * h <= opt.max_pixels;
}

/* --max-pixels as libavcodec's own max_pixels (which tops out at INT_MAX), so a
 * decoder refuses an over-large frame before allocating it rather than handing
 * it to pixels_ok afterwards. 0 = guard off (libavcodec's default applies) */
static int64_t codec_max_pixels(void)
{
    return opt.max_pixels > 0 ? FFMIN(opt.max_pixels, (long)INT_MAX) : 0;
}

/* avformat_open_input under a tighter memory limit than the rest of the run.
 * Opening only reads headers and builds the sample index, but the index's size
 * is whatever the file declares: 1 KB of MP4 can claim 80 million samples, which
 * FFmpeg allocates and fills (2.8 GB) before a byte of media is read. A real
 * ten-hour film needs about 100 MB. `extra` is what the caller already holds (a
 * slurped input). No limit in force = none set here either. */
#define OPEN_MEM ((rlim_t)512 << 20)

static int open_input(AVFormatContext **ifmt, const char *path, size_t extra)
{
    struct rlimit all, low;
    int ret, capped = !getrlimit(RLIMIT_AS, &all) && all.rlim_cur != RLIM_INFINITY;

    if (capped) {
        low          = all;
        low.rlim_cur = FFMIN(all.rlim_cur, OPEN_MEM + extra);
        setrlimit(RLIMIT_AS, &low);
    }
    ret = avformat_open_input(ifmt, path, NULL, NULL);
    if (capped)
        setrlimit(RLIMIT_AS, &all);
    return ret;
}

/* avformat_find_stream_info with the guard handed to the decoders it opens: it
 * decodes a frame of any stream whose size no header carries (a PNG, say), and
 * without max_pixels that probe allocates the whole canvas before pixels_ok
 * ever sees its dimensions */
static int find_stream_info(AVFormatContext *ifmt)
{
    AVDictionary **opts = NULL;
    unsigned n = ifmt->nb_streams, i;
    int ret;

    if (codec_max_pixels() && n) {
        if (!(opts = (AVDictionary **)av_calloc(n, sizeof(*opts))))
            return AVERROR(ENOMEM);
        for (i = 0; i < n; i++)
            av_dict_set_int(&opts[i], "max_pixels", codec_max_pixels(), 0);
    }
    ret = avformat_find_stream_info(ifmt, opts);
    for (i = 0; opts && i < n; i++)
        av_dict_free(&opts[i]);
    av_free(opts);
    return ret;
}

/* ---- stdin input -----------------------------------------------------------
 * Probing the first bytes lets us pick the right strategy: image files are
 * slurped whole into memory so demuxers that need a seekable input still work
 * (HEIC/AVIF item layout, TIFF's no-parser whole-file read); every other
 * piped input is spooled to an unlinked temp file so it rewinds like a file
 * (the HDR peek, end-indexed containers). Streaming the probed prefix ahead of
 * the live pipe survives only as the fallback when no temp file can be
 * created. */

#define PREFIX_SIZE (64 * 1024)
#define IO_BUFSIZE  (64 * 1024)

/* the image demuxers vendor.d/80-ffmpeg.sh enables: image2 (opened by file
 * name) and the image pipes (sniffed) */
static int is_image_demuxer(const char *name)
{
    return av_match_name(name, "image2,png_pipe,jpeg_pipe,bmp_pipe,tiff_pipe,"
                               "webp_pipe,gif");
}

struct StdinIO {
    AVIOContext *src;     /* the real pipe; closed early when slurping   */
    AVIOContext *pb;      /* what the demuxer reads                      */
    uint8_t     *buf;     /* probed prefix (video) or whole file (image) */
    size_t       size, pos;
    int          fd = -1; /* unlinked temp file when seeking is needed   */
};

static int mem_read(void *opaque, uint8_t *dst, int n)
{
    StdinIO *io = (StdinIO *)opaque;

    if (io->pos >= io->size)
        return AVERROR_EOF;
    n = (int)FFMIN((size_t)n, io->size - io->pos);
    memcpy(dst, io->buf + io->pos, n);
    io->pos += n;
    return n;
}

static int64_t mem_seek(void *opaque, int64_t off, int whence)
{
    StdinIO *io = (StdinIO *)opaque;

    if (whence == AVSEEK_SIZE)
        return io->size;
    if (whence == SEEK_CUR)
        off += io->pos;
    else if (whence == SEEK_END)
        off += io->size;
    if (off < 0 || (size_t)off > io->size)
        return AVERROR(EINVAL);
    io->pos = off;
    return off;
}

static int file_read(void *opaque, uint8_t *dst, int n)
{
    StdinIO *io = (StdinIO *)opaque;
    ssize_t r = read(io->fd, dst, n);

    if (r == 0)
        return AVERROR_EOF;
    return r < 0 ? AVERROR(errno) : (int)r;
}

static int64_t file_seek(void *opaque, int64_t off, int whence)
{
    StdinIO *io = (StdinIO *)opaque;

    if (whence == AVSEEK_SIZE) {
        struct stat st;
        return fstat(io->fd, &st) ? AVERROR(errno) : st.st_size;
    }
    off = lseek(io->fd, off, whence);
    return off < 0 ? AVERROR(errno) : off;
}

/* replay the probed prefix, then read straight from the pipe */
static int pre_read(void *opaque, uint8_t *dst, int n)
{
    StdinIO *io = (StdinIO *)opaque;

    if (io->pos < io->size)
        return mem_read(opaque, dst, n);
    return avio_read_partial(io->src, dst, n);
}

static const AVInputFormat *probe_format(uint8_t *buf, int size)
{
    AVProbeData pd = {};

    pd.filename = "";
    pd.buf      = buf;
    pd.buf_size = size;
    return av_probe_input_format(&pd, 1);
}

static int probe_is_image(const AVInputFormat *fmt, const uint8_t *buf, int size)
{
    if (!fmt)
        return 0;
    if (is_image_demuxer(fmt->name))
        return 1;
    if (size >= 12 && !memcmp(buf + 4, "ftyp", 4)) { /* HEIF/AVIF brands */
        static const char *const brands[] = { "heic", "heix", "hevc", "hevx",
                                              "mif1", "msf1", "avif", "avis",
                                              NULL };
        for (int i = 0; brands[i]; i++)
            if (!memcmp(buf + 8, brands[i], 4))
                return 1;
    }
    return 0;
}

/* the ffmpeg-CLI "pipe:" URL convention (main maps '-' onto it) */
static int is_pipe(const char *path)
{
    return !strncmp(path, "pipe:", 5);
}

static int write_all(int fd, const uint8_t *p, size_t n)
{
    while (n > 0) {
        ssize_t w = write(fd, p, n);

        if (w < 0) {
            if (errno == EINTR)
                continue;
            return AVERROR(errno);
        }
        p += w;
        n -= w;
    }
    return 0;
}

/* $TMPDIR or /tmp: where every webify temp file lives — and so the directory
 * the sandbox's Landlock ruleset must grant */
static const char *tmp_dir(void)
{
    const char *d = getenv("TMPDIR");
    return d && *d ? d : "/tmp";
}

/* every webify temp file comes from here: webify-XXXXXX in tmp_dir()
 * (doc/piping.md documents that name as the SIGKILL-leftover caveat).
 * Returns the mkstemp fd, path gets the name */
static int make_temp(char *path, size_t len)
{
    snprintf(path, len, "%s/webify-XXXXXX", tmp_dir());
    return mkstemp(path);
}

/* forward the whole pipe to a temp file, unlinked right away so it is gone
 * when the process exits no matter how it exits */
static int spool_to_file(StdinIO *io)
{
    char path[512];
    uint8_t chunk[IO_BUFSIZE];
    int n, ret;

    if ((io->fd = make_temp(path, sizeof(path))) < 0)
        return AVERROR(errno);
    unlink(path);

    if ((ret = write_all(io->fd, io->buf, io->size)) < 0) /* probed prefix */
        return ret;
    while ((n = avio_read(io->src, chunk, (int)sizeof(chunk))) > 0)
        if ((ret = write_all(io->fd, chunk, n)) < 0)
            return ret;
    if (n < 0 && n != AVERROR_EOF)
        return n;

    avio_closep(&io->src);
    av_freep(&io->buf);
    io->size = io->pos = 0;
    return lseek(io->fd, 0, SEEK_SET) < 0 ? AVERROR(errno) : 0;
}

/* stream a finished temp output file to stdout (the piped-output spool:
 * the muxer wrote a regular seekable file, the pipe gets its bytes now) */
static int drain_file_to_stdout(const char *path)
{
    uint8_t chunk[IO_BUFSIZE];
    ssize_t n;
    int ret = 0, fd = open(path, O_RDONLY);

    if (fd < 0)
        return AVERROR(errno);
    while ((n = read(fd, chunk, sizeof(chunk))) != 0) {
        if (n < 0) {
            if (errno == EINTR)
                continue;
            ret = AVERROR(errno);
            break;
        }
        if ((ret = write_all(STDOUT_FILENO, chunk, (size_t)n)) < 0)
            break;
    }
    close(fd);
    return ret;
}

/* the custom avio context the demuxer reads a StdinIO through (freed by
 * close_stdin_io) */
static int alloc_stdin_pb(StdinIO *io, int (*read_cb)(void *, uint8_t *, int),
                          int64_t (*seek_cb)(void *, int64_t, int))
{
    uint8_t *iobuf = (uint8_t *)av_malloc(IO_BUFSIZE);

    if (!iobuf)
        return AVERROR(ENOMEM);
    io->pb = avio_alloc_context(iobuf, IO_BUFSIZE, 0, io, read_cb, NULL, seek_cb);
    if (!io->pb) {
        av_free(iobuf);
        return AVERROR(ENOMEM);
    }
    return 0;
}

/* open a demuxer on a custom avio context (the stdin paths) */
static int open_with_pb(AVFormatContext **ifmt, const StdinIO *io)
{
    if (!(*ifmt = avformat_alloc_context()))
        return AVERROR(ENOMEM);
    (*ifmt)->pb = io->pb;
    return open_input(ifmt, "", 2 * io->size); /* its buffer grows by doubling */
}

static int open_stdin_input(const char *in_path, AVFormatContext **ifmt, StdinIO *io)
{
    const AVInputFormat *fmt;
    int (*read_cb)(void *, uint8_t *, int) = pre_read;
    int64_t (*seek_cb)(void *, int64_t, int) = NULL;
    int n, ret, image;

    if ((ret = avio_open(&io->src, in_path, AVIO_FLAG_READ)) < 0)
        return ret;
    if (!(io->buf = (uint8_t *)av_malloc(PREFIX_SIZE + AVPROBE_PADDING_SIZE)))
        return AVERROR(ENOMEM);

    n = avio_read(io->src, io->buf, PREFIX_SIZE);
    if (n < 0 && n != AVERROR_EOF)
        return n;
    io->size = FFMAX(n, 0);
    memset(io->buf + io->size, 0, AVPROBE_PADDING_SIZE);
    fmt   = probe_format(io->buf, (int)io->size);
    image = probe_is_image(fmt, io->buf, (int)io->size);

    if (image) { /* images are small: slurp so the demuxer can seek */
        size_t cap = PREFIX_SIZE;

        for (;;) {
            if (io->size == cap) {
                uint8_t *nb = (uint8_t *)
                    av_realloc(io->buf, (cap *= 2) + AVPROBE_PADDING_SIZE);
                if (!nb)
                    return AVERROR(ENOMEM);
                io->buf = nb;
            }
            n = avio_read(io->src, io->buf + io->size, (int)(cap - io->size));
            if (n == AVERROR_EOF)
                break;
            if (n < 0)
                return n;
            io->size += n;
        }
        avio_closep(&io->src);
    } else if ((ret = spool_to_file(io)) < 0) {
        /* every piped video is spooled so the pipe changes nothing about
         * the output: the HDR-peak peek can always rewind, exactly as with a
         * file argument (and containers that outright need a seekable input —
         * mp4/mov without faststart, AVI — just work). Images are slurped
         * above for the same reason */
        if (io->fd >= 0) /* spool started; the pipe is partly consumed */
            return ret;
        av_log(NULL, AV_LOG_WARNING, "cannot spool piped input to a temp "
               "file (%s), streaming instead\n", err2str(ret));
    }

    if (image) {
        read_cb = mem_read;
        seek_cb = mem_seek;
    } else if (io->fd >= 0) {
        read_cb = file_read;
        seek_cb = file_seek;
    }
    if ((ret = alloc_stdin_pb(io, read_cb, seek_cb)) < 0)
        return ret;
    return open_with_pb(ifmt, io);
}

static void close_stdin_io(StdinIO *io)
{
    avio_closep(&io->src);
    if (io->pb) {
        av_freep(&io->pb->buffer);
        avio_context_free(&io->pb);
    }
    av_freep(&io->buf);
    if (io->fd >= 0)
        close(io->fd); /* already unlinked: this removes the temp file */
}

/* threads: 0 = auto (frame threading), 1 when only a first frame is wanted —
 * frame threading must be fed ~nproc packets before it returns any frame */
static int open_decoder(AVFormatContext *ifmt, int stream_index, int threads,
                        AVCodecContext **out)
{
    AVStream *st = ifmt->streams[stream_index];
    const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
    AVCodecContext *dec;
    int ret;

    if (!codec) {
        av_log(NULL, AV_LOG_ERROR, "no decoder for '%s' in this build\n",
               avcodec_get_name(st->codecpar->codec_id));
        return AVERROR_DECODER_NOT_FOUND;
    }
    if (!(dec = avcodec_alloc_context3(codec)))
        return AVERROR(ENOMEM);
    if ((ret = avcodec_parameters_to_context(dec, st->codecpar)) < 0) {
        avcodec_free_context(&dec);
        return ret;
    }
    dec->pkt_timebase = st->time_base;
    dec->thread_count = threads;
    if (codec_max_pixels()) /* refuse a bomb frame before allocating it */
        dec->max_pixels = codec_max_pixels();
    if (dec->codec_type == AVMEDIA_TYPE_VIDEO)
        dec->framerate = av_guess_frame_rate(ifmt, st, NULL);
    if ((ret = avcodec_open2(dec, codec, NULL)) < 0) {
        avcodec_free_context(&dec);
        return ret;
    }
    *out = dec;
    return 0;
}

/* the decoder's next frame, stepping over what it cannot decode: a damaged
 * packet costs its own frames, not the whole job. Returns 0, EAGAIN/EOF as
 * avcodec_receive_frame does, or an error worth stopping for — out of memory,
 * or a decoder that only ever errors (each real error uses up a queued packet,
 * and no decoder queues that many). */
static int next_frame(AVCodecContext *dec, AVFrame *f, int *bad)
{
    int ret, tries = 0;

    while ((ret = avcodec_receive_frame(dec, f)) < 0 &&
           ret != AVERROR(EAGAIN) && ret != AVERROR_EOF &&
           ret != AVERROR(ENOMEM) && ++tries < 256)
        ++*bad;
    return ret;
}

static int alloc_pipe_buffers(Pipe *p)
{
    p->dec_frame  = av_frame_alloc();
    p->filt_frame = av_frame_alloc();
    p->enc_pkt    = av_packet_alloc();
    return (p->dec_frame && p->filt_frame && p->enc_pkt) ? 0 : AVERROR(ENOMEM);
}

static void free_pipe(Pipe *p)
{
    avcodec_free_context(&p->dec);
    avcodec_free_context(&p->enc);
    avcodec_free_context(&p->enc_a);
    avfilter_graph_free(&p->graph);
    av_frame_free(&p->dec_frame);
    av_frame_free(&p->filt_frame);
    av_packet_free(&p->enc_pkt);
}

/* buffer/abuffer "in" -> parsed filter spec -> buffersink/abuffersink "out";
 * sws_opts (e.g. "flags=...") applies to auto-inserted format conversions */
static int init_graph(Pipe *p, const char *src_name, const char *src_args,
                      const char *sink_name, const char *spec, const char *sws_opts)
{
    AVFilterInOut *inputs  = avfilter_inout_alloc();
    AVFilterInOut *outputs = avfilter_inout_alloc();
    int ret;

    p->graph = avfilter_graph_alloc();
    if (!inputs || !outputs || !p->graph) {
        ret = AVERROR(ENOMEM);
        goto end;
    }
    if (sws_opts && !(p->graph->scale_sws_opts = av_strdup(sws_opts))) {
        ret = AVERROR(ENOMEM);
        goto end;
    }

    ret = avfilter_graph_create_filter(&p->src, avfilter_get_by_name(src_name),
                                       "in", src_args, NULL, p->graph);
    if (ret < 0)
        goto end;
    ret = avfilter_graph_create_filter(&p->sink, avfilter_get_by_name(sink_name),
                                       "out", NULL, NULL, p->graph);
    if (ret < 0)
        goto end;

    outputs->name       = av_strdup("in");
    outputs->filter_ctx = p->src;
    outputs->pad_idx    = 0;
    outputs->next       = NULL;
    inputs->name        = av_strdup("out");
    inputs->filter_ctx  = p->sink;
    inputs->pad_idx     = 0;
    inputs->next        = NULL;
    if (!outputs->name || !inputs->name) {
        ret = AVERROR(ENOMEM);
        goto end;
    }

    if ((ret = avfilter_graph_parse_ptr(p->graph, spec, &inputs, &outputs, NULL)) < 0)
        goto end;
    ret = avfilter_graph_config(p->graph, NULL);
end:
    avfilter_inout_free(&inputs);
    avfilter_inout_free(&outputs);
    return ret;
}

/* Rotation/mirroring stored as a display matrix — by phones on the stream,
 * or converted from EXIF orientation by the image decoders onto the frame.
 * The matrix-to-filter mapping is the same as the ffmpeg CLI's autorotate,
 * including the mirrored variants (EXIF orientations 2/4/5/7). */
static void build_rotate(const int32_t *m, char *buf, size_t size)
{
    double theta;

    buf[0] = '\0';
    if (!m)
        return;
    theta = -av_display_rotation_get(m);
    theta -= 360 * floor(theta / 360 + 0.9 / 360);

    if (fabs(theta - 90) < 1.0) {
        av_strlcpy(buf, m[3] > 0 ? "transpose=cclock_flip,"
                                 : "transpose=clock,", size);
    } else if (fabs(theta - 270) < 1.0) {
        av_strlcpy(buf, m[3] < 0 ? "transpose=clock_flip,"
                                 : "transpose=cclock,", size);
    } else if (fabs(theta - 180) < 1.0 || fabs(theta) < 1.0) {
        if (m[0] < 0)
            av_strlcat(buf, "hflip,", size);
        if (m[4] < 0)
            av_strlcat(buf, "vflip,", size);
    }
}

static int is_hdr_trc(enum AVColorTransferCharacteristic trc)
{
    return trc == AVCOL_TRC_SMPTE2084 || trc == AVCOL_TRC_ARIB_STD_B67;
}

/* encoder threads by output width, never by core count: x264's output depends
 * on the number. libaom's does not, but it can use no more than this */
static int aom_threads(int w)
{
    return w >= 2560 ? 16 : w >= 1280 ? 8 : w >= 512 ? 4 : 2;
}
static int x264_threads(int w)
{
    return w >= 2560 ? 16 : w >= 512 ? 8 : 4;
}

/* does the frame actually use transparency? checks the palette for
 * palettized formats and scans the alpha component otherwise — an image
 * whose alpha channel is fully opaque doesn't really have one */
static int frame_has_real_alpha(const AVFrame *fr)
{
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get((AVPixelFormat)fr->format);

    if (!d)
        return 0;
    if (d->flags & AV_PIX_FMT_FLAG_PAL) {
        const uint32_t *pal = (const uint32_t *)fr->data[1];

        for (int i = 0; i < 256; i++)
            if ((pal[i] >> 24) != 0xFFu)
                return 1;
        return 0;
    }
    if (!(d->flags & AV_PIX_FMT_FLAG_ALPHA))
        return 0;
    {
        const AVComponentDescriptor *c = &d->comp[d->nb_components - 1];
        const unsigned max = (1u << c->depth) - 1;

        for (int y = 0; y < fr->height; y++) {
            const uint8_t *px = fr->data[c->plane] +
                                (ptrdiff_t)y * fr->linesize[c->plane] + c->offset;

            for (int x = 0; x < fr->width; x++, px += c->step) {
                unsigned v = c->depth > 8
                           ? (d->flags & AV_PIX_FMT_FLAG_BE ? AV_RB16(px)
                                                            : AV_RL16(px))
                           : *px;

                if (((v >> c->shift) & max) != max)
                    return 1;
            }
        }
    }
    return 0;
}

/* the source's peak brightness from HDR metadata payloads, in the 100-nit
 * units the tonemap chain wants: MaxCLL when present, else the mastering
 * display's max luminance, else 0 (the caller picks the fallback) */
static double peak_from_metadata(const uint8_t *cll, const uint8_t *mdm)
{
    if (cll && ((const AVContentLightMetadata *)cll)->MaxCLL > 0)
        return ((const AVContentLightMetadata *)cll)->MaxCLL / 100.0;
    if (mdm && ((const AVMasteringDisplayMetadata *)mdm)->has_luminance)
        return av_q2d(((const AVMasteringDisplayMetadata *)mdm)
                      ->max_luminance) / 100.0;
    return 0;
}

/* a stream's coded (container-level) side data payload, NULL when absent */
static const uint8_t *coded_sd(const AVStream *st, enum AVPacketSideDataType t)
{
    const AVPacketSideData *sd =
        av_packet_side_data_get(st->codecpar->coded_side_data,
                                st->codecpar->nb_coded_side_data, t);
    return sd ? sd->data : NULL;
}

/* EXIF rotation and HDR peak brightness (SEI) only surface as side data of a
 * *decoded frame*, and the filter graph (with its transpose/tonemap steps)
 * must exist before frames flow; so when the input can rewind — images
 * always can: slurped, spooled or real files — decode the first frame just
 * to look at it, and let the caller rewind. With detect_anim (every image
 * input, whose still/animation encoder setup differs before any frame flows)
 * it keeps decoding a GIF to learn whether a second frame proves an animation,
 * and looks for real transparency (the AVIF auxiliary alpha stream); a video
 * peek wants only the orientation/HDR side data of the first frame. Any other
 * image format is its first frame: what follows it in the file is not part of
 * the picture (the gain map after an Ultra HDR JPEG, a camera's preview). A
 * still keeps its one frame (`still`), which the transcode encodes directly
 * instead of rewinding to decode it again. */
static struct {
    int32_t m[9]; int set; double peak; int animated; int alpha;
    AVFrame *still;
} peeked;

static void peek_first_frame(AVFormatContext *ifmt, int vidx, int detect_anim)
{
    AVCodecContext *dec = NULL;
    AVPacket *pkt = av_packet_alloc();
    AVFrame *fr = av_frame_alloc();
    int ret, flushed = 0, frames = 0, eof = 0, bad = 0, keep = 0;
    int can_animate = !strcmp(ifmt->iformat->name, "gif");

    peeked = {};
    if (!pkt || !fr || open_decoder(ifmt, vidx, detect_anim ? 0 : 1, &dec) < 0)
        goto end;
    for (;;) {
        if (!flushed && (ret = av_read_frame(ifmt, pkt)) >= 0) {
            ret = pkt->stream_index == vidx ? avcodec_send_packet(dec, pkt) : 0;
            av_packet_unref(pkt);
        } else if (!flushed) { /* tiny input: flush to get the frame out */
            eof     = ret == AVERROR_EOF;
            flushed = 1;
            ret     = avcodec_send_packet(dec, NULL);
        } else { /* the whole input decoded: a still's one frame is final */
            keep = eof && frames == 1;
            break;
        }
        if (ret < 0 && ret != AVERROR(ENOMEM))
            continue; /* a damaged packet: the transcode skips it too */
        if (ret < 0)
            break;
        while ((ret = next_frame(dec, fr, &bad)) >= 0) {
            if (!pixels_ok(fr->width, fr->height)) {
                av_frame_unref(fr);
                goto end; /* bomb guard: let the caller reopen and reject */
            }
            if (++frames == 1) {
                const AVFrameSideData *sd =
                    av_frame_get_side_data(fr, AV_FRAME_DATA_DISPLAYMATRIX);
                const AVFrameSideData *cll =
                    av_frame_get_side_data(fr, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL);
                const AVFrameSideData *mdm =
                    av_frame_get_side_data(fr, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA);

                if (sd && sd->size >= 9 * sizeof(int32_t)) {
                    memcpy(peeked.m, sd->data, sizeof(peeked.m));
                    peeked.set = 1;
                }
                peeked.peak = peak_from_metadata(cll ? cll->data : NULL,
                                                 mdm ? mdm->data : NULL);
                if (detect_anim) /* kept at the end if it proves a still */
                    peeked.still = av_frame_clone(fr);
            }
            if (detect_anim && !peeked.alpha && frame_has_real_alpha(fr))
                peeked.alpha = 1;
            av_frame_unref(fr);
            if (frames >= 2)
                peeked.animated = 1;
            /* images keep decoding until both the animation verdict and the
             * alpha verdict are settled; a video peek wants only the first
             * frame's side data */
            if (peeked.animated && peeked.alpha)
                goto end;
            if (detect_anim && !can_animate) {
                keep = 1;
                goto end;
            }
        }
        if (ret != AVERROR(EAGAIN) && ret != AVERROR_EOF)
            break;
        if (frames > 0 && !detect_anim)
            break; /* the first frame settles it */
    }
end:
    if (!keep)
        av_frame_free(&peeked.still);
    avcodec_free_context(&dec);
    av_packet_free(&pkt);
    av_frame_free(&fr);
}

/* Image inputs become AVIF instead of MP4. Plain images arrive via the image
 * pipe demuxers (or image2 when opened by file name); HEIC/AVIF arrive via the
 * mov demuxer as a lone one-frame video stream. */
static int input_is_image(const AVFormatContext *ifmt, int vidx, int aidx)
{
    if (is_image_demuxer(ifmt->iformat->name))
        return 1;
    if (ifmt->streams[vidx]->disposition & AV_DISPOSITION_STILL_IMAGE)
        return 1;
    /* exactly 1: heif/avif items report nb_frames = 1, while 0 means the
     * demuxer doesn't know the count (fragmented mp4) — that is video */
    return aidx < 0 && ifmt->streams[vidx]->nb_frames == 1 &&
           av_match_name("mov", ifmt->iformat->name);
}

/* what webify_run transcodes an input as — and so what --peek predicts */
enum InputKind { IN_NONE, IN_AUDIO, IN_IMAGE, IN_VIDEO };

/* pick the streams and classify the input: a real video stream drives
 * image/video mode (a cover-art "video" doesn't count); with only audio,
 * transcode that to AAC in an .m4a (mp4 muxer). *vidx comes back -1 unless
 * there is a real video stream, *aidx -1 for an image (its pipeline takes no
 * audio). */
static enum InputKind pick_streams(AVFormatContext *ifmt, int *vidx, int *aidx)
{
    *vidx = av_find_best_stream(ifmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    *aidx = av_find_best_stream(ifmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (*vidx < 0 ||
        (ifmt->streams[*vidx]->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
        *vidx = -1;
        return *aidx >= 0 ? IN_AUDIO : IN_NONE;
    }
    if (input_is_image(ifmt, *vidx, *aidx)) {
        *aidx = -1;
        return IN_IMAGE;
    }
    return IN_VIDEO;
}

/* can webify convert all of this picture? Two things say no, and --peek and the
 * transcode ask here so they agree. Logs why; returns 0 or the error.
 *
 * A HEIC/AVIF whose image is put together from several streams: a grid of tiles
 * (how phones store photos), or colour plus a separate alpha stream. Decoding
 * just the one stream would "succeed" with a single tile, or with the
 * transparency gone, so refuse and let the caller keep the original.
 *
 * The decompression-bomb guard on the coded dimensions, before the decoder
 * allocates a frame buffer for them (the per-frame check in push_frame catches
 * headers that lie). A codec whose size only decoding reveals (PNG) was
 * already refused by the probe decoder's max_pixels, which leaves the size
 * unknown — and an unknown size can't build the buffersrc anyway, so name the
 * likely cause here rather than fail later in the filter graph. */
static int check_picture(const AVFormatContext *ifmt, int vidx, const char *in_path)
{
    const AVCodecParameters *par = ifmt->streams[vidx]->codecpar;

    for (unsigned g = 0; g < ifmt->nb_stream_groups; g++) {
        const AVStreamGroup *stg = ifmt->stream_groups[g];
        int tiles = stg->type == AV_STREAM_GROUP_PARAMS_TILE_GRID;

        if (!tiles && stg->type != AV_STREAM_GROUP_PARAMS_ALPHA)
            continue;
        for (unsigned i = 0; i < stg->nb_entries; i++)
            if (stg->entries[i]->type == AV_STREAM_GROUP_ENTRY_STREAM &&
                stg->entries[i]->stream->index == vidx) {
                av_log(NULL, AV_LOG_ERROR, tiles
                       ? "'%s' is a tiled image, which webify cannot join yet\n"
                       : "'%s' keeps its transparency in a separate image, "
                         "which webify cannot read yet\n", in_path);
                return AVERROR(ENOTSUP);
            }
    }
    if (par->width <= 0 || par->height <= 0) {
        av_log(NULL, AV_LOG_ERROR, "cannot determine the size of '%s'%s\n",
               in_path, opt.max_pixels > 0 ? " (over --max-pixels?)" : "");
        return AVERROR_INVALIDDATA;
    }
    if (!pixels_ok(par->width, par->height)) {
        av_log(NULL, AV_LOG_ERROR, "input %dx%d exceeds --max-pixels %ld\n",
               par->width, par->height, opt.max_pixels);
        return AVERROR(ERANGE);
    }
    return 0;
}

/* ==== Quality settings =======================================================
 * -q 0..10 (×10 to this internal 0..100 scale at parse) maps directly onto each
 * encoder's own CRF, using values recommended for web delivery: higher -q =
 * better quality = lower CRF = bigger file. There is no cross-format
 * calibration — each encoder's CRF is its own quality dial — and no separate
 * bitrate budget: CRF mode lets the encoder spend exactly the bits the chosen
 * quality needs, and --max controls the resolution (hence the size envelope).
 * Background on the ranges: doc/calibration.md.
 * ========================================================================== */

/* the internal 0..100 quality, with the default (no -q) applied: -q 8 — high
 * quality, the value the original webify defaulted images to */
static double quality(void)
{
    return opt.quality < 0 ? 80.0 : opt.quality;
}

/* x264 CRF for a -q: linear over the recommended web range, CRF 33 (-q 0, low)
 * down to 17 (-q 10, near visually lossless); the -q 8 default lands at ~20,
 * x264's "good quality" zone. x264 CRF is 0-51, default 23. */
static int x264_video_crf(void)
{
    return av_clip((int)lrint(33.0 - 0.16 * quality()), 12, 40);
}

/* still-image AVIF (libaom) CRF for a -q: linear over CRF 52 (-q 0, low) down
 * to 16 (-q 10, excellent); the -q 8 default lands at ~23, a high-quality AVIF
 * still. libaom CRF is 0-63. */
static int avif_still_crf(void)
{
    return av_clip((int)lrint(52.0 - 0.36 * quality()), 6, 55);
}

/* animated-AVIF CRF for a -q: ~10 CRF above the still curve — motion masks the
 * extra quantization and keeps animations from ballooning (CRF 62 at -q 0 down
 * to 26 at -q 10; -q 8 default ~33). */
static int avif_anim_crf(void)
{
    return av_clip((int)lrint(62.0 - 0.36 * quality()), 12, 63);
}

/* the AAC bitrate for a -q: recommended rates of 128k stereo / 96k mono at the
 * -q 8 default, half that at -q 0 and ~1.13x at -q 10. A lossy source's own
 * rate caps it (floored at a useful minimum) — bits past the source rate
 * cannot recover quality the input never had; lossless/PCM/multichannel
 * sources declare rates far above the cap and stay uncapped. */
static int64_t audio_bitrate(int mono, int64_t src)
{
    int64_t base = mono ? 96000 : 128000;
    int64_t bps  = (int64_t)(base * (0.5 + quality() / 160.0));
    int64_t lo   = mono ? 32000 : 48000;

    if (src > 0 && src < bps)
        bps = FFMAX(src, lo);
    return bps;
}

/* ==== end of quality settings ============================================= */

/* one output stream mirroring an opened encoder: parameters copied, the
 * encoder's time base kept, the stream index returned */
static int add_stream(AVFormatContext *ofmt, const AVCodecContext *enc, int *index)
{
    AVStream *ost = avformat_new_stream(ofmt, NULL);
    int ret;

    if (!ost)
        return AVERROR(ENOMEM);
    if ((ret = avcodec_parameters_from_context(ost->codecpar, enc)) < 0)
        return ret;
    ost->time_base = enc->time_base;
    *index = ost->index;
    return 0;
}

/* the HDR (PQ/HLG) -> SDR tonemap chain: linearize with zimg, tone-map to
 * SDR in linear light, re-encode as bt709 — without this the encode
 * "succeeds" but every color comes out gray and washed. Runs after the
 * scaler so the float math runs at output resolution. Untagged streams get
 * the in-practice-universal bt2020 guess. tonemap needs the source's peak
 * brightness, but ffmpeg 8's zscale strips HDR side data during conversion,
 * so fish it out of the input ourselves: the peeked first frame (in-stream
 * SEI), the container (mkv/mp4 boxes), or assume the typical 1000-nit
 * master. The last zscale quantizes tonemap's float output down to 8 bits:
 * undithered, the smooth gradients tonemapping produces band visibly
 * (zscale's dither default is none). It runs on one thread: error diffusion
 * carries each row's rounding error into the next, so slicing the frame
 * across threads makes the output depend on the core count — the only such
 * step in any encode path, so pinned here it keeps HDR output deterministic. */
static void tonemap_spec(const AVCodecContext *dec, const AVStream *ist,
                         char *buf, size_t size)
{
    double peak = peeked.peak;

    if (peak <= 0)
        peak = peak_from_metadata(
            coded_sd(ist, AV_PKT_DATA_CONTENT_LIGHT_LEVEL),
            coded_sd(ist, AV_PKT_DATA_MASTERING_DISPLAY_METADATA));
    if (peak <= 0)
        peak = 10.0;

    snprintf(buf, size,
             "zscale=tin=%s%s%s:t=linear:npl=100,format=gbrpf32le,"
             "zscale=p=bt709,tonemap=hable:desat=0:peak=%.6g,"
             "zscale=t=bt709:m=bt709:r=tv:dither=error_diffusion:threads=1,",
             dec->color_trc == AVCOL_TRC_SMPTE2084
                 ? "smpte2084" : "arib-std-b67",
             dec->colorspace == AVCOL_SPC_UNSPECIFIED
                 ? ":min=2020_ncl" : "",
             dec->color_primaries == AVCOL_PRI_UNSPECIFIED
                 ? ":pin=2020" : "",
             peak);
    av_log(NULL, AV_LOG_WARNING, "HDR input (%s, %.6g-nit peak):"
           " tonemapping to SDR bt709\n",
           dec->color_trc == AVCOL_TRC_SMPTE2084 ? "PQ" : "HLG",
           peak * 100);
}

/* the named encoder and a fresh context for it in p->enc */
static int alloc_encoder(Pipe *p, const char *name, const AVCodec **codec)
{
    if (!(*codec = avcodec_find_encoder_by_name(name))) {
        av_log(NULL, AV_LOG_ERROR, "%s encoder missing from this build\n", name);
        return AVERROR_ENCODER_NOT_FOUND;
    }
    return (p->enc = avcodec_alloc_context3(*codec)) ? 0 : AVERROR(ENOMEM);
}

/* the libaom options the AVIF color and alpha streams share: row-mt at the
 * tuned speed (avifenc defaults to speed 6; webify digs deeper — files are
 * downloaded many times), and all-intra for a still. A still also gets 64x64
 * superblocks: libaom would pick 128x128 above 480p, which leaves row-mt half
 * the rows to work on (~25% slower) for no gain in size */
static void avif_opts(AVDictionary **opts, int crf)
{
    av_dict_set_int(opts, "crf", crf, 0);
    av_dict_set(opts, "row-mt", "1", 0);
    av_dict_set(opts, "cpu-used", "4", 0);
    if (!peeked.animated) {
        av_dict_set(opts, "usage", "allintra", 0);
        av_dict_set(opts, "still-picture", "1", 0);
        av_dict_set(opts, "aom-params", "sb-size=64", 0);
    }
}

/* images: AVIF via libaom, stills and animations alike. -q maps to the
 * recommended CRF (avif_still_crf / avif_anim_crf, in the quality-settings
 * section). Everything stays 8-bit 4:2:0 = AV1 Main profile. */
static void setup_avif(Pipe *p, AVDictionary **opts)
{
    p->enc->bit_rate     = 0;
    p->enc->thread_count = aom_threads(p->enc->width);
    avif_opts(opts, peeked.animated ? avif_anim_crf() : avif_still_crf());
    /* animated GIF -> animated AVIF (the muxer's 'avis' brand), inter-coded at
     * the video gop — all-intra would spend a full keyframe on every GIF frame
     * (gop_size left at its default of 12 would too, every 12) */
    if (peeked.animated)
        p->enc->gop_size = 240;
}

/* video: H.264 via libx264 in pure CRF mode (its lookahead/mbtree plan the
 * rate ahead, so single-pass already targets a quality; no bitrate cap — CRF
 * spends what the quality needs, --max bounds the resolution). preset
 * veryslow: the recommended quality/size tradeoff for download-once web video
 * (placebo costs ~4x the time for ~1% fewer bytes). bit_rate stays 0 — a
 * nonzero rate would flip libx264 into ABR mode. cpu-independent: x264's
 * AVX-512 mbtree rounds differently from its other versions, so without it the
 * bytes depend on the machine's CPU (no measurable cost in time or size). */
static void setup_video(Pipe *p, AVDictionary **opts)
{
    p->enc->bit_rate     = 0;
    p->enc->gop_size     = 240;
    p->enc->thread_count = x264_threads(p->enc->width);
    av_dict_set_int(opts, "crf", x264_video_crf(), 0);
    av_dict_set(opts, "preset", "veryslow", 0);
    av_dict_set(opts, "x264-params", "cpu-independent=1", 0);
}

/* a tag the source states and H.264 can carry? Files hold reserved values, and
 * FFmpeg numbers its own additions from 256 */
static int tag_known(int v, const char *name)
{
    return v != AVCOL_PRI_UNSPECIFIED && v < 256 && name && strcmp(name, "reserved");
}

/* the colour tags of an SDR video. Browsers trust the matrix only when the
 * primaries and the transfer are stated too; with any of them missing, Chrome
 * guesses all three from the *output* height, so an HD (BT.709) source scaled to
 * 480p was shown with BT.601 colours. Keep what the source states and fill the
 * gaps by the source's size, as players do. RGB sources are BT.601/sRGB: that is
 * what swscale converts them to. PAL's nominal gamma 2.8 is written as BT.709:
 * no player applies it, but Chrome would, and darken the picture. */
static void tag_colors(AVCodecContext *enc, const AVCodecContext *dec, int rgb)
{
    int hd = !rgb && (dec->width >= 1280 || dec->height > 576);

    if (enc->colorspace == AVCOL_SPC_UNSPECIFIED)
        enc->colorspace = hd ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M;
    enc->color_primaries =
        tag_known(dec->color_primaries, av_color_primaries_name(dec->color_primaries))
            ? dec->color_primaries
            : hd || rgb ? AVCOL_PRI_BT709 : AVCOL_PRI_SMPTE170M;
    enc->color_trc =
        tag_known(dec->color_trc, av_color_transfer_name(dec->color_trc)) &&
        dec->color_trc != AVCOL_TRC_GAMMA28
            ? dec->color_trc
            : rgb ? AVCOL_TRC_IEC61966_2_1 : AVCOL_TRC_BT709;
}

/* the AVIF transparency layout: the alpha plane rides as a second AV1
 * stream that the muxer stores as the auxiliary alpha item, encoded as
 * monochrome AV1 (the muxer wants one plane here) */
static int init_alpha(Pipe *p, const AVCodec *codec)
{
    AVDictionary *aopts = NULL;
    int ret;

    if (!(p->enc_a = avcodec_alloc_context3(codec)))
        return AVERROR(ENOMEM);
    p->enc_a->width               = p->enc->width;
    p->enc_a->height              = p->enc->height;
    p->enc_a->time_base           = p->enc->time_base;
    p->enc_a->sample_aspect_ratio = p->enc->sample_aspect_ratio;
    p->enc_a->flags               = p->enc->flags;
    p->enc_a->pix_fmt             = AV_PIX_FMT_GRAY8;
    p->enc_a->thread_count        = p->enc->thread_count;
    p->enc_a->bit_rate            = 0;
    /* alpha is full-range by definition (MIAF), and decoders assume so:
     * left at the limited-range default the bitstream says "tv" and
     * libavif-class decoders stretch 16-235 to 0-255, distorting every
     * gradient (measured SSIM 0.90 on a radial alpha vs 1.0 intended) */
    p->enc_a->color_range  = AVCOL_RANGE_JPEG;
    /* crf 0 ~ lossless: alpha gradients band visibly while costing few bits */
    avif_opts(&aopts, 0);
    ret = avcodec_open2(p->enc_a, codec, &aopts);
    av_dict_free(&aopts);
    return ret;
}

/* Map the deprecated yuvjXXXp (JPEG/full-range) pixel formats to their
 * canonical yuvXXXp equivalents plus an explicit AVCOL_RANGE_JPEG; everything
 * else passes through. The layouts are bit-identical — the J variants only
 * signalled full range. mjpeg & friends decode to them; applied to both the
 * buffersrc args and every frame pushed into it, so the two agree (the graph
 * never sees frame properties change on the fly) and swscale never sees a J
 * format (silencing its "deprecated pixel format ... set range" warning). */
static void dejpeg(int *fmt, enum AVColorRange *range)
{
    int canon;

    switch (*fmt) {
    case AV_PIX_FMT_YUVJ420P: canon = AV_PIX_FMT_YUV420P; break;
    case AV_PIX_FMT_YUVJ422P: canon = AV_PIX_FMT_YUV422P; break;
    case AV_PIX_FMT_YUVJ444P: canon = AV_PIX_FMT_YUV444P; break;
    case AV_PIX_FMT_YUVJ440P: canon = AV_PIX_FMT_YUV440P; break;
    case AV_PIX_FMT_YUVJ411P: canon = AV_PIX_FMT_YUV411P; break;
    default:                  return;
    }
    *fmt   = canon;
    *range = AVCOL_RANGE_JPEG;
}

/* image != 0 selects the AVIF pipeline (libaom, alpha kept when really used);
 * otherwise the H.264 video pipeline (libx264). */
static int init_video(Pipe *p, AVFormatContext *ifmt, AVFormatContext *ofmt,
                      int stream_index, int image)
{
    AVStream *ist = ifmt->streams[stream_index];
    AVRational sar;
    const AVCodec *codec;
    AVDictionary *opts = NULL;
    const AVPacketSideData *psd;
    const int32_t *mat = NULL;
    char args[512], spec[768], scale[256] = "", rotate[40], tonemap[256] = "";
    int ret, hdr, alpha = image && peeked.alpha; /* the AVIF alpha stream */
    int maxw = opt.max_w, maxh = opt.max_h;

    p->in_index = stream_index;
    if ((ret = open_decoder(ifmt, stream_index, 0, &p->dec)) < 0)
        return ret;

    sar = p->dec->sample_aspect_ratio;
    int               pix = p->dec->pix_fmt;
    enum AVColorRange rng = p->dec->color_range;
    dejpeg(&pix, &rng);
    snprintf(args, sizeof(args),
             "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d"
             ":colorspace=%d:range=%d:chroma_location=%d:alpha_mode=%d",
             p->dec->width, p->dec->height, pix,
             ist->time_base.num, ist->time_base.den, sar.num, FFMAX(sar.den, 1),
             p->dec->colorspace, rng, p->dec->chroma_sample_location,
             p->dec->alpha_mode);
    if (p->dec->framerate.num > 0 && p->dec->framerate.den > 0)
        av_strlcatf(args, sizeof(args), ":frame_rate=%d/%d",
                    p->dec->framerate.num, p->dec->framerate.den);

    psd = av_packet_side_data_get(ist->codecpar->coded_side_data,
                                  ist->codecpar->nb_coded_side_data,
                                  AV_PKT_DATA_DISPLAYMATRIX);
    if (peeked.set) /* EXIF orientation found on the first decoded frame */
        mat = peeked.m;
    else if (psd && psd->size >= 9 * sizeof(int32_t))
        mat = (const int32_t *)psd->data;
    build_rotate(mat, rotate, sizeof(rotate));

    /* fit inside the max_w x max_h box after rotation, keeping aspect ratio
     * and never upscaling; video additionally needs even dims for yuv420p */
    if (!image && !maxw && !maxh)
        maxh = 480; /* classic default: fit within 480p */
    if (maxw || maxh)
        snprintf(scale, sizeof(scale),
                 "scale=w=min(iw\\,%d):h=min(ih\\,%d)"
                 ":force_original_aspect_ratio=decrease%s,",
                 maxw ? maxw : INT_MAX, maxh ? maxh : INT_MAX,
                 image ? ":flags=" IMAGE_SWS
                       : ":force_divisible_by=2:flags=" VIDEO_SWS);
    hdr = is_hdr_trc(p->dec->color_trc);
    if (image) {
        /* AVIF stays 4:2:0 (= AV1 Main profile, the one hardware decoders
         * reliably implement); libaom takes no RGB, so the high-quality
         * swscale conversion (IMAGE_SWS) does the subsampling. Alpha survives
         * in the yuva frame and becomes the avif muxer's auxiliary alpha
         * stream below, but only when the peek saw real transparency (a fully
         * opaque alpha channel would just waste an extra AV1 stream). */
        if (hdr)
            av_log(NULL, AV_LOG_WARNING, "HDR image input: colors may come "
                   "out washed; only video inputs are tonemapped\n");
        snprintf(spec, sizeof(spec), "%s%sformat=%s", rotate, scale,
                 alpha ? "yuva420p" : "yuv420p");
    } else {
        if (hdr) /* tone-map PQ/HLG to SDR bt709 (see tonemap_spec) */
            tonemap_spec(p->dec, ist, tonemap, sizeof(tonemap));
        snprintf(spec, sizeof(spec), DEINT_FILTER "%s%s%s%s", rotate, scale,
                 tonemap, VIDEO_FILTERS);
    }

    if ((ret = init_graph(p, "buffer", args, "buffersink", spec,
                          image ? "flags=" IMAGE_SWS : NULL)) < 0)
        return ret;

    if ((ret = alloc_encoder(p, image ? "libaom-av1" : "libx264", &codec)) < 0)
        return ret;

    p->enc->width               = av_buffersink_get_w(p->sink);
    p->enc->height              = av_buffersink_get_h(p->sink);
    p->enc->pix_fmt             = (AVPixelFormat)av_buffersink_get_format(p->sink);
    if (alpha) {
        /* libaom takes no alpha plane: the color planes of a yuva420p frame
         * are a valid yuv420p frame as-is, and the alpha plane rides as a
         * second AV1 stream that the avif muxer stores as the auxiliary
         * alpha item (the standard AVIF transparency layout) */
        p->enc->pix_fmt = AV_PIX_FMT_YUV420P;
    }
    p->enc->sample_aspect_ratio = av_buffersink_get_sample_aspect_ratio(p->sink);
    p->enc->time_base           = av_buffersink_get_time_base(p->sink);
    p->enc->framerate           = av_buffersink_get_frame_rate(p->sink);
    p->enc->colorspace          = av_buffersink_get_colorspace(p->sink);
    p->enc->color_range         = av_buffersink_get_color_range(p->sink);
    if (!image && hdr) { /* tonemapped: the output really is bt709 now */
        p->enc->color_primaries = AVCOL_PRI_BT709;
        p->enc->color_trc       = AVCOL_TRC_BT709;
    } else if (!image) {
        const AVPixFmtDescriptor *d = av_pix_fmt_desc_get((AVPixelFormat)pix);

        tag_colors(p->enc, p->dec, d && d->flags & (AV_PIX_FMT_FLAG_RGB |
                                                    AV_PIX_FMT_FLAG_PAL));
    }
    /* --max @F drops frames in push_frame, by the gap since the last one kept.
     * A source at or under the cap keeps them all, however its timestamps
     * jitter; over it, allow the gap the millisecond that matroska rounds to */
    if (!image && opt.max_fps > 0) {
        double fps = p->enc->framerate.num > 0 ? av_q2d(p->enc->framerate) : 0;

        if (fps <= 0 || fps > opt.max_fps * 1.001) {
            p->min_gap   = 1.0 / opt.max_fps - 0.001;
            p->next_keep = -INFINITY;
        }
        if (p->min_gap > 0 && fps > 0)
            p->enc->framerate = av_d2q(opt.max_fps, 100000);
    }
    /* each frame's own duration goes to the muxer: without it the last frame
     * lasts 0 s, and the MP4 edit list then cuts it off */
    p->enc->flags |= AV_CODEC_FLAG_FRAME_DURATION;
    if (ofmt->oformat->flags & AVFMT_GLOBALHEADER)
        p->enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

    if (image)
        setup_avif(p, &opts);
    else
        setup_video(p, &opts);
    ret = avcodec_open2(p->enc, codec, &opts);
    av_dict_free(&opts);
    if (ret < 0)
        return ret;

    if (alpha && (ret = init_alpha(p, codec)) < 0)
        return ret;

    if ((ret = add_stream(ofmt, p->enc, &p->out_index)) < 0)
        return ret;
    if (p->enc_a && (ret = add_stream(ofmt, p->enc_a, &p->out_index_a)) < 0)
        return ret;

    return alloc_pipe_buffers(p);
}

static int init_audio(Pipe *p, AVFormatContext *ifmt, AVFormatContext *ofmt,
                      int stream_index)
{
    AVStream *ist = ifmt->streams[stream_index];
    const AVCodec *codec;
    char args[512], layout[128], spec[128];
    int ret, mono;

    p->in_index = stream_index;
    if ((ret = open_decoder(ifmt, stream_index, 0, &p->dec)) < 0)
        return ret;

    if (p->dec->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC)
        av_channel_layout_default(&p->dec->ch_layout, p->dec->ch_layout.nb_channels);
    av_channel_layout_describe(&p->dec->ch_layout, layout, sizeof(layout));
    snprintf(args, sizeof(args),
             "time_base=%d/%d:sample_rate=%d:sample_fmt=%s:channel_layout=%s",
             ist->time_base.num, ist->time_base.den, p->dec->sample_rate,
             av_get_sample_fmt_name(p->dec->sample_fmt), layout);

    /* mono sources stay mono (an upmix would just spend bits twice on the
     * same signal); anything else is downmixed to stereo */
    mono = p->dec->ch_layout.nb_channels == 1;
    snprintf(spec, sizeof(spec), AUDIO_FILTERS, mono ? "mono" : "stereo");
    if ((ret = init_graph(p, "abuffer", args, "abuffersink", spec, NULL)) < 0)
        return ret;

    if ((ret = alloc_encoder(p, "aac", &codec)) < 0)
        return ret;

    p->enc->sample_rate = av_buffersink_get_sample_rate(p->sink);
    p->enc->sample_fmt  = (AVSampleFormat)av_buffersink_get_format(p->sink);
    if ((ret = av_buffersink_get_ch_layout(p->sink, &p->enc->ch_layout)) < 0)
        return ret;
    /* -q scales the audio too, capped by a lossy source's own rate (the
     * anchors and the why live in audio_bitrate, in the calibration section) */
    /* the header bitrate: mkv/webm declare none, which leaves the cap off */
    p->enc->bit_rate  = audio_bitrate(mono, ist->codecpar->bit_rate);
    p->enc->time_base = AVRational{ 1, p->enc->sample_rate };
    if (ofmt->oformat->flags & AVFMT_GLOBALHEADER)
        p->enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

    if ((ret = avcodec_open2(p->enc, codec, NULL)) < 0)
        return ret;
    /* aac consumes fixed-size frames; let the sink chunk them for us */
    av_buffersink_set_frame_size(p->sink, p->enc->frame_size);

    if ((ret = add_stream(ofmt, p->enc, &p->out_index)) < 0)
        return ret;

    return alloc_pipe_buffers(p);
}

/* tag, rescale and hand one encoded packet to the muxer's interleaver */
static int write_packet(AVFormatContext *ofmt, AVPacket *pkt,
                        AVRational enc_tb, int out_index)
{
    pkt->stream_index = out_index;
    av_packet_rescale_ts(pkt, enc_tb, ofmt->streams[out_index]->time_base);
    return av_interleaved_write_frame(ofmt, pkt);
}

/* frame == NULL flushes the encoder */
static int encode_one(AVFormatContext *ofmt, Pipe *p, AVCodecContext *enc,
                      int out_index, AVFrame *frame)
{
    int ret = avcodec_send_frame(enc, frame);
    if (ret < 0)
        return ret;
    for (;;) {
        ret = avcodec_receive_packet(enc, p->enc_pkt);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
            return 0;
        if (ret < 0)
            return ret;
        if ((ret = write_packet(ofmt, p->enc_pkt, enc->time_base, out_index)) < 0)
            return ret;
    }
}

/* the alpha plane of a yuva420p frame as a monochrome (gray8) frame: the
 * avif muxer requires its auxiliary alpha stream to be single-plane, which
 * libaom encodes as monochrome AV1 */
static AVFrame *alpha_frame(const AVFrame *src)
{
    AVFrame *f = av_frame_alloc();

    if (!f)
        return NULL;
    f->format = AV_PIX_FMT_GRAY8;
    f->width  = src->width;
    f->height = src->height;
    if (av_frame_get_buffer(f, 0) < 0) {
        av_frame_free(&f);
        return NULL;
    }
    av_image_copy_plane(f->data[0], f->linesize[0], src->data[3],
                        src->linesize[3], src->width, src->height);
    f->pts         = src->pts;
    f->duration    = src->duration;
    f->pict_type   = AV_PICTURE_TYPE_NONE;
    f->color_range = AVCOL_RANGE_JPEG; /* matches the alpha encoder */
    return f;
}

static int encode_write(AVFormatContext *ofmt, Pipe *p, AVFrame *frame)
{
    AVFrame *m = NULL, *a = NULL;
    int ret;

    if (!p->enc_a)
        return encode_one(ofmt, p, p->enc, p->out_index, frame);
    /* AVIF with transparency: color planes to the main stream, the alpha
     * plane to the auxiliary one (NULL falls through and flushes both) */
    if (frame) {
        if (!(m = av_frame_clone(frame)) || !(a = alpha_frame(frame))) {
            ret = AVERROR(ENOMEM);
            goto end;
        }
        m->format      = p->enc->pix_fmt; /* planes 0-2 of yuva* as-is */
        m->data[3]     = NULL;
        m->linesize[3] = 0;
    }
    if ((ret = encode_one(ofmt, p, p->enc, p->out_index, m)) >= 0)
        ret = encode_one(ofmt, p, p->enc_a, p->out_index_a, a);
end:
    av_frame_free(&m);
    av_frame_free(&a);
    return ret;
}

static int drain_sink(AVFormatContext *ofmt, Pipe *p)
{
    for (;;) {
        int ret = av_buffersink_get_frame(p->sink, p->filt_frame);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
            return 0;
        if (ret < 0)
            return ret;
        p->filt_frame->pict_type = AV_PICTURE_TYPE_NONE;
        ret = encode_write(ofmt, p, p->filt_frame);
        av_frame_unref(p->filt_frame);
        if (ret < 0)
            return ret;
    }
}

/* one decoded frame (p->dec_frame) into the pipe: the per-frame bomb guard,
 * the pts, progress and the --max @F drop, the yuvj re-stamp, then through the
 * graph to the encoder */
static int push_frame(AVFormatContext *ofmt, Pipe *p)
{
    AVFrame *f = p->dec_frame;
    int ret;

    if (!pixels_ok(f->width, f->height)) {
        av_log(NULL, AV_LOG_ERROR, "frame %dx%d exceeds --max-pixels %ld\n",
               f->width, f->height, opt.max_pixels);
        av_frame_unref(f);
        return AVERROR(ERANGE);
    }
    p->frames++;
    f->pts = f->best_effort_timestamp;
    if (f->pts != AV_NOPTS_VALUE)
        f->pts -= p->ts_off;
    if (p->dec->codec_type == AVMEDIA_TYPE_VIDEO) {
        /* what the container leaves out: FLV and AVI state no frame durations,
         * and AVI has no time for the frames a B-frame decoder holds back */
        if (f->duration <= 0 && p->dec->framerate.num > 0)
            f->duration = av_rescale_q(1, av_inv_q(p->dec->framerate),
                                       p->dec->pkt_timebase);
        if (f->pts == AV_NOPTS_VALUE && p->frames > 1)
            f->pts = p->next_pts;
        if (f->pts != AV_NOPTS_VALUE)
            p->next_pts = f->pts + f->duration;
    }
    if ((p->prog || p->min_gap > 0) && f->pts != AV_NOPTS_VALUE) {
        double t = f->pts * av_q2d(p->dec->pkt_timebase);

        if (p->prog)
            progress_tick(t);
        if (p->min_gap > 0) { /* --max @F: enforce a minimum pts gap */
            if (t < p->next_keep) {
                av_frame_unref(f);
                return 0;
            }
            p->next_keep = t + p->min_gap;
        }
    }
    if (p->dec->codec_type == AVMEDIA_TYPE_VIDEO)
        dejpeg(&f->format, &f->color_range); /* as the buffersrc (init_video) */
    /* flags=0: the graph consumes our reference (we don't reuse the frame) */
    ret = av_buffersrc_add_frame_flags(p->src, f, 0);
    av_frame_unref(f);
    if (ret < 0)
        return ret;
    return drain_sink(ofmt, p);
}

/* pkt == NULL flushes the decoder */
static int decode_packet(AVFormatContext *ofmt, Pipe *p, AVPacket *pkt)
{
    int ret = avcodec_send_packet(p->dec, pkt);
    if (ret == AVERROR(ENOMEM))
        return ret;
    if (ret < 0 && ret != AVERROR_EOF)
        p->bad++; /* a damaged packet: go on without it */
    for (;;) {
        ret = next_frame(p->dec, p->dec_frame, &p->bad);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
            return 0;
        if (ret < 0)
            return ret;
        if ((ret = push_frame(ofmt, p)) < 0)
            return ret;
    }
}

static int flush_pipe(AVFormatContext *ofmt, Pipe *p)
{
    int ret;

    if (!p->dec) /* pipe was never initialized */
        return 0;
    if ((ret = decode_packet(ofmt, p, NULL)) < 0)       /* drain decoder  */
        return ret;
    if ((ret = av_buffersrc_add_frame_flags(p->src, NULL, 0)) < 0) /* EOF graph */
        return ret;
    if ((ret = drain_sink(ofmt, p)) < 0)
        return ret;
    return encode_write(ofmt, p, NULL);                 /* flush encoder  */
}

/* after the flush: did enough of the stream decode to call the result a copy of
 * it? Damage here and there is only worth a warning, but not when most of the
 * packets were lost, or when the output's main stream came out empty. */
static int check_decoded(const Pipe *p, int main_stream)
{
    const char *what;

    if (!p->dec || (!p->bad && (p->frames || !main_stream)))
        return 0;
    what = av_get_media_type_string(p->dec->codec_type);
    if (!p->frames || p->bad > 2 * p->frames) {
        av_log(NULL, AV_LOG_ERROR, "too little of the %s could be decoded "
               "(%d frames, %d errors)\n", what, p->frames, p->bad);
        return AVERROR_INVALIDDATA;
    }
    av_log(NULL, AV_LOG_WARNING, "skipped %d damaged %s packets\n", p->bad, what);
    return 0;
}

static int input_can_rewind(const AVFormatContext *ifmt)
{
    return ifmt->pb && (ifmt->pb->seekable & AVIO_SEEKABLE_NORMAL);
}

/* the EXIF/HDR peek (and the image animation/alpha detection) consumed the
 * input; rewind by reopening, which covers both real files and the
 * spooled/slurped stdin paths behind the custom pb. Reopening invalidates the
 * stream indices, so they are rebound here; the discard flags reset too — the
 * caller re-applies those */
static int reopen_input(const char *in_path, AVFormatContext **ifmt,
                        StdinIO *io, int *vidx, int *aidx)
{
    int64_t pos;
    int ret;

    avformat_close_input(ifmt); /* custom pb (io->pb) survives this */
    if (io->pb) {
        if ((pos = avio_seek(io->pb, 0, SEEK_SET)) < 0)
            return (int)pos;
        ret = open_with_pb(ifmt, io);
    } else {
        ret = open_input(ifmt, in_path, 0);
    }
    if (ret < 0)
        return ret;
    if ((ret = find_stream_info(*ifmt)) < 0)
        return ret;
    pick_streams(*ifmt, vidx, aidx);
    return *vidx < 0 ? AVERROR_STREAM_NOT_FOUND : 0;
}

/* let the demuxer drop packets of the streams webify won't read */
static void discard_other_streams(AVFormatContext *ifmt, int vidx, int aidx)
{
    for (unsigned i = 0; i < ifmt->nb_streams; i++)
        if ((int)i != vidx && (int)i != aidx)
            ifmt->streams[i]->discard = AVDISCARD_ALL;
}

/* the output webify produces for each input class: image -> AVIF, audio-only ->
 * AAC in an .m4a (the mp4 muxer with just an audio stream), everything else
 * (video) -> H.264/AAC MP4. Shared by the --json report and --peek's prediction. */
static void output_type(int image, int audio_only, const char **mime, const char **ext)
{
    *mime = image ? "image/avif" : audio_only ? "audio/mp4" : "video/mp4";
    *ext  = image ? "avif" : audio_only ? "m4a" : "mp4";
}

/* do both paths name one file (a link counts)? Opening the output empties it,
 * so the source would be gone before it was read */
static int same_file(const char *in_path, const char *out_path)
{
    struct stat a, b;

    return !is_pipe(in_path) && !is_pipe(out_path) &&
           !stat(in_path, &a) && !stat(out_path, &b) &&
           S_ISREG(a.st_mode) && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

/* the piped-output spool while it exists, else "" — global so that on_timeout
 * can remove it */
static char tmp_out[512];

static int webify_run(const char *in_path, const char *out_path, int emit_json)
{
    AVFormatContext *ifmt = NULL, *ofmt = NULL;
    Pipe video = {}, audio = {};
    StdinIO io = {};
    AVPacket *pkt = NULL;
    AVDictionary *muxopts = NULL;
    const char *sink, *oname;
    enum InputKind kind;
    int ret, vidx, aidx, image = 0, audio_only = 0, mem_out = 0;
    int out_pipe = is_pipe(out_path);

    av_log_set_level(AV_LOG_WARNING);

    if (same_file(in_path, out_path)) {
        av_log(NULL, AV_LOG_ERROR, "'%s' and '%s' are the same file: "
               "write to another one\n", in_path, out_path);
        return 1;
    }

    if (is_pipe(in_path))
        ret = open_stdin_input(in_path, &ifmt, &io);
    else
        ret = open_input(&ifmt, in_path, 0);
    if (ret < 0) {
        av_log(NULL, AV_LOG_ERROR, "cannot open '%s': %s\n", in_path, err2str(ret));
        goto end;
    }
    if ((ret = find_stream_info(ifmt)) < 0)
        goto end;

    kind = pick_streams(ifmt, &vidx, &aidx);
    if (kind == IN_NONE) {
        av_log(NULL, AV_LOG_ERROR, "'%s' has no video or audio stream\n", in_path);
        ret = AVERROR_STREAM_NOT_FOUND;
        goto end;
    }
    audio_only = kind == IN_AUDIO;
    image      = kind == IN_IMAGE;
    if (!audio_only && (ret = check_picture(ifmt, vidx, in_path)) < 0)
        goto end;

    prog.tty      = isatty(STDERR_FILENO);
    prog.duration = ifmt->duration;

    /* images peek for animation/alpha/orientation; HDR videos peek for the
     * source peak — both consume the input, so rewind after (HDR videos that
     * cannot rewind fall back to tag defaults). A still the peek decoded
     * cleanly needs no rewind: its frame is encoded as-is below */
    if (!audio_only &&
        (image ||
         (is_hdr_trc((AVColorTransferCharacteristic)
                     ifmt->streams[vidx]->codecpar->color_trc) &&
          input_can_rewind(ifmt)))) {
        peek_first_frame(ifmt, vidx, image);
        if (!peeked.still && (ret = reopen_input(in_path, &ifmt, &io, &vidx, &aidx)) < 0)
            goto end;
    }

    discard_other_streams(ifmt, vidx, aidx);

    /* piped video output spools through a named temp file so the pipe changes
     * nothing about the bytes: faststart re-shuffles the finished MP4, a
     * seek-back a pipe cannot do. Named, not an unlinked fd: movenc's faststart
     * pass re-opens the output by URL to read it back. The file is streamed to
     * stdout and removed at the end. Images never need this — they are
     * assembled in memory below */
    if (!image && out_pipe) {
        int fd = make_temp(tmp_out, sizeof(tmp_out));

        if (fd < 0) {
            av_log(NULL, AV_LOG_WARNING, "cannot create a temp file for "
                   "piped output (%s): writing a streamable file instead\n",
                   err2str(AVERROR(errno)));
            tmp_out[0] = '\0';
        } else {
            close(fd);
        }
    }
    /* the muxer's actual sink: the temp spool when one was made, the real
     * output otherwise — every "can the muxer seek?" decision keys off it */
    sink = tmp_out[0] ? tmp_out : out_path;

    oname = image ? "avif" : "mp4";
    if ((ret = avformat_alloc_output_context2(&ofmt, NULL, oname, sink)) < 0)
        goto end;
    /* deterministic output: the same input and options always produce the
     * same bytes. This is what makes the piped-output spool byte-identical to
     * a file run (and same-input reruns cache-friendly) */
    ofmt->flags |= AVFMT_FLAG_BITEXACT;

    if (!image) { /* progress rides the video frames, or audio-only's audio */
        progress_start("encoding:");
        video.prog = !audio_only;
        audio.prog = audio_only;
    }
    if (!audio_only && (ret = init_video(&video, ifmt, ofmt, vidx, image)) < 0)
        goto end;
    if (aidx >= 0 && (ret = init_audio(&audio, ifmt, ofmt, aidx)) < 0)
        goto end;
    /* the output starts at 0: a program or transport stream's clock starts
     * anywhere, and the difference would be a blank lead-in */
    if (!image && ifmt->start_time != AV_NOPTS_VALUE) {
        if (video.dec)
            video.ts_off = av_rescale_q(ifmt->start_time, AV_TIME_BASE_Q,
                                        video.dec->pkt_timebase);
        if (audio.dec)
            audio.ts_off = av_rescale_q(ifmt->start_time, AV_TIME_BASE_Q,
                                        audio.dec->pkt_timebase);
    }

    if (!(pkt = av_packet_alloc())) {
        ret = AVERROR(ENOMEM);
        goto end;
    }

    /* the avif muxer (mov family) seeks back to patch item offsets/sizes; for
     * stdout, write into memory and dump the finished file at the end (images
     * stay off disk on purpose — video uses the temp spool above) */
    mem_out = out_pipe && image;
    if (!(ofmt->oformat->flags & AVFMT_NOFILE)) {
        ret = mem_out ? avio_open_dyn_buf(&ofmt->pb)
                      : avio_open(&ofmt->pb, sink, AVIO_FLAG_WRITE);
        if (ret < 0) {
            av_log(NULL, AV_LOG_ERROR, "cannot create '%s': %s\n", out_path,
                   err2str(ret));
            goto end;
        }
    }
    if (image) { /* loop animations forever, like GIF (avif takes a loop count;
                  * 0 = infinite — a no-op on a single-frame still) */
        av_dict_set(&muxopts, "loop", "0", 0);
    } else {
        /* the MP4 spelling of faststart; pipes get it too via the temp-file
         * spool above — only its no-temp-file fallback drops to a fragmented
         * MP4 (playable everywhere MSE is, but not by every old player) */
        av_dict_set(&muxopts, "movflags",
                    is_pipe(sink)
                        ? "+frag_keyframe+empty_moov+default_base_moof"
                        : "+faststart", 0);
    }
    ret = avformat_write_header(ofmt, &muxopts);
    av_dict_free(&muxopts);
    if (ret < 0)
        goto end;

    /* the peek's still, pushed like any decoded frame, is the whole picture:
     * nothing more is read */
    if (peeked.still) {
        av_frame_move_ref(video.dec_frame, peeked.still);
        if ((ret = push_frame(ofmt, &video)) < 0)
            goto end;
    }

    while (!peeked.still && (ret = av_read_frame(ifmt, pkt)) >= 0) {
        if (video.dec && pkt->stream_index == video.in_index)
            ret = decode_packet(ofmt, &video, pkt);
        else if (audio.dec && pkt->stream_index == audio.in_index)
            ret = decode_packet(ofmt, &audio, pkt);
        av_packet_unref(pkt);
        if (ret < 0)
            goto end;
    }
    /* a file cut short ends in "invalid data" rather than EOF: keep what came
     * before it (check_decoded refuses the job if that is nothing) */
    if (ret < 0 && ret != AVERROR_EOF && ret != AVERROR_INVALIDDATA)
        goto end;

    if ((ret = flush_pipe(ofmt, &video)) < 0 ||
        (ret = flush_pipe(ofmt, &audio)) < 0)
        goto end;
    if ((ret = check_decoded(&video, 1)) < 0 ||
        (ret = check_decoded(&audio, audio_only)) < 0)
        goto end;
    ret = av_write_trailer(ofmt);

end:
    progress_done(); /* leave stderr on a clean line for any error below */
    av_frame_free(&peeked.still);
    free_pipe(&video);
    free_pipe(&audio);
    av_packet_free(&pkt);
    avformat_close_input(&ifmt);
    close_stdin_io(&io);
    if (ofmt) {
        if (mem_out && ofmt->pb) { /* the piped AVIF, assembled in memory */
            uint8_t *buf = NULL;
            int n = avio_close_dyn_buf(ofmt->pb, &buf);

            ofmt->pb = NULL;
            if (ret >= 0 && (ret = write_all(STDOUT_FILENO, buf, n)) < 0)
                av_log(NULL, AV_LOG_ERROR, "cannot write output: %s\n",
                       err2str(ret));
            av_free(buf);
        }
        if (!(ofmt->oformat->flags & AVFMT_NOFILE))
            avio_closep(&ofmt->pb);
        avformat_free_context(ofmt);
    }
    if (tmp_out[0]) { /* piped-output spool: hand the finished file over */
        if (ret >= 0 && (ret = drain_file_to_stdout(tmp_out)) < 0)
            av_log(NULL, AV_LOG_ERROR, "cannot write output: %s\n",
                   err2str(ret));
        unlink(tmp_out);
        tmp_out[0] = '\0';
    }
    if (ret < 0) {
        av_log(NULL, AV_LOG_ERROR, "transcode failed: %s%s\n", err2str(ret),
               ret == AVERROR(ENOMEM) ? " (WEBIFY_MEM_MB raises the limit)" : "");
        return 1;
    }
    /* --json: the bytes went to a file, so stdout is free for the result's type
     * (fixed per input class — see output_type). No content-encoding field —
     * these formats are never transfer-compressed. */
    if (emit_json) {
        const char *mt, *ex;

        output_type(image, audio_only, &mt, &ex);
        printf("{\"mimetype\":\"%s\",\"extension\":\"%s\"}\n", mt, ex);
    }
    return 0;
}

/* a browser-facing file extension for the common web asset types `file` reports
 * (empty when unmapped — the caller then keeps the source name's extension) */
static const char *mime_to_ext(const char *mime)
{
    /* only the types the --peek fallbacks can actually emit: libmagic on the
     * curated db (MAGIC_SET = pdf/sgml/fonts, plus built-in text/JSON) and ffmpeg_mime
     * (audio). FFmpeg-decodable raster/video never reach here (they're
     * supported:true). Anything unmapped returns "" and the caller keeps the
     * source name's extension; add a row if MAGIC_SET grows a type that needs a
     * specific extension. */
    static const struct {
        const char *mime, *ext;
    } map[] = {
        { "application/pdf", "pdf" }, { "image/svg+xml", "svg" },
        { "text/html", "html" },     { "text/xml", "xml" },
        { "application/xml", "xml" }, { "text/plain", "txt" },
        { "application/json", "json" },
        { "font/woff2", "woff2" },   { "font/woff", "woff" },
        { "font/ttf", "ttf" },       { "audio/mpeg", "mp3" },
        { "audio/wav", "wav" },      { "audio/flac", "flac" },
        { "audio/ogg", "ogg" },      { "audio/aac", "aac" },
        { "audio/aiff", "aiff" },    { "audio/mp4", "m4a" },
        { "image/avif", "avif" },    { "image/heic", "heic" },
    };
    for (size_t i = 0; i < FF_ARRAY_ELEMS(map); i++)
        if (!strcmp(mime, map[i].mime))
            return map[i].ext;
    return "";
}

/* identify a non-media input with the statically-linked, embedded libmagic
 * database. A gzip source is inflated here (zlib `gz*`, already linked) and its
 * *inner* type sniffed — libmagic's own MAGIC_COMPRESS dlopens zlib, which a
 * fully-static musl binary can't do — and tagged encoding="gzip" (a browser
 * Content-Encoding) so it is hosted and rendered as that inner type. The
 * mimetype is a standard, browser-compatible type. Best-effort: the fields stay
 * empty on any failure, so the caller falls back to the source name. */
static void peek_identify(const char *path, char *mime, size_t mn,
                          char *ext, size_t en, char *enc, size_t cn)
{
    magic_t m = magic_open(MAGIC_MIME_TYPE | MAGIC_ERROR);
    if (!m)
        return;
    void  *db  = (void *)_binary_magic_mgc_start;
    size_t len = (size_t)(_binary_magic_mgc_end - _binary_magic_mgc_start);
    if (magic_load_buffers(m, &db, &len, 1) != 0) {
        magic_close(m);
        return;
    }

    const char *t      = NULL;
    gzFile      gz     = gzopen(path, "rb"); /* gzdirect: not the gzip magic */
    int         gz_src = gz && !gzdirect(gz);
    if (gz_src) {
        /* inflate up to CAP bytes, not just a header: libmagic's compiled-in
         * whole-document detectors (JSON, CSV) reject a truncated fragment, so
         * an 8 KB peek mis-typed a >8 KB gzipped JSON as text/plain. CAP bounds
         * the inflate so a huge gz can't exhaust memory; it's well above any
         * document libmagic would scan on the uncompressed magic_file() path. */
        const size_t   CAP  = 10u * 1024 * 1024;
        unsigned char *head = (unsigned char *)av_malloc(CAP);

        if (head) {
            size_t off = 0;
            int    n;
            while (off < CAP &&
                   (n = gzread(gz, head + off, (unsigned)(CAP - off))) > 0)
                off += (size_t)n;
            if (off > 0)
                t = magic_buffer(m, head, off); /* t points into libmagic's own
                                                 * buffer, safe past av_free */
        }
        av_free(head);
    } else {
        t = magic_file(m, path);
    }
    if (gz)
        gzclose(gz);

    if (t && *t) {
        av_strlcpy(mime, t, mn);
        av_strlcpy(ext, mime_to_ext(mime), en);
        if (gz_src)
            av_strlcpy(enc, "gzip", cn);
    }
    magic_close(m);
}

/* the mimetype FFmpeg already knows for a container it opened but webify can't
 * transcode (an undecodable codec, a canvas over --max-pixels, a tiled HEIC;
 * `kind` and `vidx` are pick_streams' verdict). Prefers the demuxer's
 * own mime_type (set for e.g. mp3 -> audio/mpeg); otherwise maps the stable
 * demuxer name, since most audio demuxers leave mime_type unset. Stays empty for
 * a demuxer that pins nothing useful (e.g. the generic image2 used for SVG) — the
 * caller then falls back to libmagic. */
static void ffmpeg_mime(const AVFormatContext *ifmt, enum InputKind kind,
                        int vidx, char *mime, size_t mn)
{
    int video = kind >= IN_IMAGE;
    const char *mt = ifmt->iformat->mime_type;
    if (mt && *mt) { /* a comma-joined list for some demuxers; take the first,
                      * or with a video stream the first video/ one (matroska's
                      * list leads with audio/webm) */
        const char *v = video ? strstr(mt, "video/") : NULL;
        if (v)
            mt = v;
        size_t n = strcspn(mt, ",");
        av_strlcpy(mime, mt, FFMIN(n + 1, mn));
        return;
    }
    static const struct {
        const char *name, *mime;
    } map[] = {
        { "wav", "audio/wav" },   { "flac", "audio/flac" }, { "ogg", "audio/ogg" },
        { "aac", "audio/aac" },   { "adts", "audio/aac" },  { "mp3", "audio/mpeg" },
        { "aiff", "audio/aiff" },
    };
    const char *n = ifmt->iformat->name;
    for (size_t i = 0; i < FF_ARRAY_ELEMS(map); i++)
        if (!strcmp(n, map[i].name)) {
            av_strlcpy(mime, map[i].mime, mn);
            return;
        }
    /* the mov/mp4/m4a family is one comma-joined demuxer name: a HEIC or AVIF
     * image (told apart by the codec), an mp4 when it carries a video stream
     * webify won't transcode (no decoder, or over --max-pixels), else audio (m4a) */
    if (av_match_name("mp4", n))
        av_strlcpy(mime, kind == IN_IMAGE
                             ? ifmt->streams[vidx]->codecpar->codec_id == AV_CODEC_ID_AV1
                                   ? "image/avif" : "image/heic"
                             : video ? "video/mp4" : "audio/mp4", mn);
}

/* --peek: identify the input and print {"mimetype","extension","supported",
 * "encoding"} to stdout WITHOUT encoding (open + probe only). For a webify-
 * encodable input it predicts the transcode output (image/avif, video/mp4, or
 * audio/mp4 for audio-only) with supported=true. Otherwise supported=false and
 * the source's real type: from FFmpeg for media it can open but not transcode,
 * else from `file` (libmagic — seeing inside a gzip wrapper and tagging
 * encoding="gzip"), so the caller hosts the original unchanged. Always exits 0 —
 * the JSON, not the exit code, carries the verdict. */
static int webify_peek(const char *in_path)
{
    AVFormatContext *ifmt = NULL;
    StdinIO          io   = {};
    char        mime[256] = "", ext[16] = "", enc[16] = "";
    int         supported = 0, vidx = -1, aidx = -1;
    const char *mt, *ex;

    av_log_set_level(AV_LOG_FATAL); /* a non-media input failing to open is the
                                     * expected supported:false path, not noise */

    int ret    = is_pipe(in_path) ? open_stdin_input(in_path, &ifmt, &io)
                                  : open_input(&ifmt, in_path, 0);
    int opened = ret >= 0 && find_stream_info(ifmt) >= 0;
    /* the same split and picture gate webify_run applies, so a supported:true
     * never promises an output the transcode then rejects (an unsizable or
     * over-large canvas, or a tiled image, reports the source's type instead) */
    enum InputKind kind = opened ? pick_streams(ifmt, &vidx, &aidx) : IN_NONE;
    int st = kind == IN_AUDIO ? aidx : vidx;

    /* a stream webify can actually decode (not just a demuxer match — e.g. SVG
     * is recognized but has no decoder): transcodes to avif/mp4/m4a */
    if (kind != IN_NONE && avcodec_find_decoder(ifmt->streams[st]->codecpar->codec_id) &&
        (kind == IN_AUDIO || check_picture(ifmt, vidx, in_path) >= 0)) {
        supported = 1;
        output_type(kind == IN_IMAGE, kind == IN_AUDIO, &mt, &ex);
        av_strlcpy(mime, mt, sizeof mime);
        av_strlcpy(ext, ex, sizeof ext);
    } else if (opened) {
        /* FFmpeg recognized the container but webify can't transcode it (an
         * undecodable codec, a picture check_picture refuses): report the type
         * FFmpeg already knows */
        ffmpeg_mime(ifmt, kind, vidx, mime, sizeof mime);
        if (*mime)
            av_strlcpy(ext, mime_to_ext(mime), sizeof ext);
    }
    avformat_close_input(&ifmt);
    close_stdin_io(&io);

    /* FFmpeg pinned no type (it didn't recognize the file, or its demuxer exposes
     * none): sniff a non-media web asset with libmagic, gzip-aware */
    if (!*mime && !is_pipe(in_path))
        peek_identify(in_path, mime, sizeof mime, ext, sizeof ext, enc, sizeof enc);

    printf("{\"mimetype\":\"%s\",\"extension\":\"%s\",\"supported\":%s,"
           "\"encoding\":\"%s\"}\n",
           mime, ext, supported ? "true" : "false", enc);
    return 0;
}

/* ==== Sandbox ================================================================
 * webify is fed arbitrary internet bytes, so after the CLI is parsed and before
 * any libav* call opens the input, the process drops what it will never need:
 * Landlock fences the filesystem to {tmp, input, output-dir}; a seccomp
 * allowlist kills any exec/socket/ptrace/mount attempt; and --max-pixels /
 * --timeout cap a decompression bomb or a runaway loop. Every guard is
 * best-effort (an old kernel just gets fewer of them) and every guard is
 * defeatable with WEBIFY_NO_SANDBOX=1 (or WEBIFY_NO_SECCOMP=1 for just the
 * syscall filter) for a debugging session. Applied in every mode — transcode,
 * --peek and --json alike.
 * ========================================================================== */

#ifndef SECCOMP_RET_KILL_PROCESS /* older <linux/seccomp.h>: only KILL_THREAD */
#define SECCOMP_RET_KILL_PROCESS 0x80000000U
#endif

#if defined(__x86_64__)
#define SECCOMP_AUDIT_ARCH AUDIT_ARCH_X86_64
#elif defined(__aarch64__)
#define SECCOMP_AUDIT_ARCH AUDIT_ARCH_AARCH64
#else
#error "webify sandbox: unsupported architecture"
#endif

/* Landlock has no musl wrappers — raw syscalls. __NR_* resolve per-arch. */
static long ll_create_ruleset(const struct landlock_ruleset_attr *attr,
                              size_t size, __u32 flags)
{
    return syscall(__NR_landlock_create_ruleset, attr, size, flags);
}
static long ll_add_rule(int fd, enum landlock_rule_type t, const void *attr,
                        __u32 flags)
{
    return syscall(__NR_landlock_add_rule, fd, t, attr, flags);
}
static long ll_restrict_self(int fd, __u32 flags)
{
    return syscall(__NR_landlock_restrict_self, fd, flags);
}

/* grant `path` (a file or a directory) the given rights; a path that can't be
 * opened is skipped (e.g. a pipe end, or an output file not created yet — the
 * caller grants its parent directory instead) */
static void ll_allow(int rs, const char *path, __u64 access)
{
    struct landlock_path_beneath_attr pb;
    int fd;

    if (!path || (fd = open(path, O_PATH | O_CLOEXEC)) < 0)
        return;
    pb.allowed_access = access;
    pb.parent_fd      = fd;
    ll_add_rule(rs, LANDLOCK_RULE_PATH_BENEATH, &pb, 0);
    close(fd);
}

/* fence the filesystem to exactly what a transcode touches: the temp dir (the
 * input spool + the piped-output temp), the input file, and the output's
 * directory. Best-effort — a kernel without Landlock (or an older ABI) gets
 * fewer rights or none, and webify still runs. out_path is NULL for --peek; a
 * pipe end needs no grant (its fd is already open; Landlock doesn't gate
 * pipes). */
static void sandbox_fs(const char *in_path, const char *out_path)
{
    struct landlock_ruleset_attr attr = {};
    __u64 rw_dir, ro_file;
    char dir[PATH_MAX];
    int abi, rs;

    abi = (int)ll_create_ruleset(NULL, 0, LANDLOCK_CREATE_RULESET_VERSION);
    if (abi < 1)
        return; /* no Landlock on this kernel — skip quietly */

    ro_file = LANDLOCK_ACCESS_FS_READ_FILE;
    rw_dir  = LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_WRITE_FILE |
              LANDLOCK_ACCESS_FS_READ_DIR | LANDLOCK_ACCESS_FS_MAKE_REG |
              LANDLOCK_ACCESS_FS_REMOVE_FILE;
    if (abi >= 3) /* avio truncates the output on open */
        rw_dir |= LANDLOCK_ACCESS_FS_TRUNCATE;

    attr.handled_access_fs = rw_dir;
    rs = (int)ll_create_ruleset(&attr, sizeof(attr), 0);
    if (rs < 0) {
        av_log(NULL, AV_LOG_WARNING, "Landlock unavailable (%s); "
               "filesystem not fenced\n", strerror(errno));
        return;
    }

    ll_allow(rs, tmp_dir(), rw_dir);     /* spool + piped-output temp */
    if (!is_pipe(in_path))
        ll_allow(rs, in_path, ro_file);  /* the input file (read)     */
    if (out_path && !is_pipe(out_path)) { /* the output's directory   */
        av_strlcpy(dir, out_path, sizeof(dir));
        ll_allow(rs, dirname(dir), rw_dir);
    }

    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || ll_restrict_self(rs, 0))
        av_log(NULL, AV_LOG_WARNING, "Landlock restrict failed (%s); "
               "filesystem not fenced\n", strerror(errno));
    close(rs);
}

/* the syscalls a threaded transcode legitimately makes. Anything absent — most
 * pointedly execve/execveat/socket/connect/ptrace/mount — kills the process
 * (SECCOMP_RET_KILL_PROCESS). Symbolic __NR_* resolve per-arch; the *at-only
 * arches (arm64) simply lack the legacy names, so those are #ifdef-guarded. The
 * list is generous on purpose: a false negative is a killed encode, so CI runs
 * the whole fixture set under this filter to prove the list is complete. */
static const int seccomp_allow[] = {
    /* I/O on already-open or freshly-granted fds */
    __NR_read, __NR_write, __NR_readv, __NR_writev, __NR_pread64, __NR_pwrite64,
    __NR_lseek, __NR_close, __NR_fcntl, __NR_ftruncate, __NR_fsync,
    __NR_dup, __NR_dup3,
    /* open / stat / dirents (temp files, the input, isatty's fstat) */
    __NR_openat, __NR_newfstatat, __NR_statx, __NR_getdents64, __NR_getcwd,
    __NR_readlinkat, __NR_faccessat, __NR_unlinkat, __NR_ioctl,
    /* memory */
    __NR_mmap, __NR_munmap, __NR_mremap, __NR_mprotect, __NR_madvise, __NR_brk,
    /* threads / synchronisation (libaom, libx264 and ffmpeg thread pools) */
    __NR_clone, __NR_futex, __NR_set_robust_list, __NR_get_robust_list,
    __NR_sched_getaffinity, __NR_sched_setaffinity, __NR_sched_yield,
    __NR_gettid, __NR_getpid, __NR_getppid, __NR_tgkill, __NR_set_tid_address,
    __NR_getuid, __NR_getgid, __NR_geteuid, __NR_getegid, __NR_membarrier,
    /* signals (thread cancellation, our SIGALRM timeout, clean teardown) */
    __NR_rt_sigaction, __NR_rt_sigprocmask, __NR_rt_sigreturn,
    __NR_rt_sigtimedwait, __NR_sigaltstack, __NR_restart_syscall,
    /* time / rng / limits / identity / process control */
    __NR_getrandom, __NR_clock_gettime, __NR_clock_nanosleep, __NR_nanosleep,
    __NR_gettimeofday, __NR_sysinfo, __NR_uname, __NR_prlimit64, __NR_getrlimit,
    __NR_setitimer, __NR_prctl, __NR_ppoll,
    /* exit */
    __NR_exit, __NR_exit_group,
#ifdef __NR_dup2
    __NR_dup2,
#endif
#ifdef __NR_open
    __NR_open,
#endif
#ifdef __NR_openat2
    __NR_openat2,
#endif
#ifdef __NR_stat
    __NR_stat,
#endif
#ifdef __NR_lstat
    __NR_lstat,
#endif
#ifdef __NR_fstat
    __NR_fstat,
#endif
#ifdef __NR_access
    __NR_access,
#endif
#ifdef __NR_faccessat2
    __NR_faccessat2,
#endif
#ifdef __NR_unlink
    __NR_unlink,
#endif
#ifdef __NR_readlink
    __NR_readlink,
#endif
#ifdef __NR_poll
    __NR_poll,
#endif
#ifdef __NR_clone3
    __NR_clone3,
#endif
#ifdef __NR_rseq
    __NR_rseq,
#endif
#ifdef __NR_arch_prctl
    __NR_arch_prctl,
#endif
};

static void sandbox_seccomp(void)
{
    const size_t K = FF_ARRAY_ELEMS(seccomp_allow);
    struct sock_filter f[2 * FF_ARRAY_ELEMS(seccomp_allow) + 16];
    struct sock_fprog prog;
    size_t n = 0;
#define PUSH(...) do { struct sock_filter _f = __VA_ARGS__; f[n++] = _f; } while (0)

    /* kill on an arch mismatch (blocks the x86 compat / x32 confusion bypass) */
    PUSH(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)));
    PUSH(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SECCOMP_AUDIT_ARCH, 1, 0));
    PUSH(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS));
    PUSH(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)));
#ifdef __x86_64__
    PUSH(BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000, 0, 1)); /* x32 bit */
    PUSH(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS));
#endif
    /* one JEQ per allowed nr, each jumping past the rest to the trailing ALLOW */
    for (size_t i = 0; i < K; i++)
        PUSH(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (unsigned)seccomp_allow[i],
                      (unsigned char)(K - i), 0));
    PUSH(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS)); /* default */
    PUSH(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));        /* jump target */
#undef PUSH

    prog.len    = (unsigned short)n;
    prog.filter = f;
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) ||
        prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog, 0, 0))
        av_log(NULL, AV_LOG_WARNING, "seccomp filter not installed (%s); "
               "syscalls not restricted\n", strerror(errno));
}

/* --timeout expired: last-resort teardown from a signal handler */
static void on_timeout(int)
{
    static const char msg[] = "webify: --timeout expired, killing transcode\n";
    ssize_t r = write(STDERR_FILENO, msg, sizeof(msg) - 1);
    (void)r;
    if (tmp_out[0])
        unlink(tmp_out);
    _exit(1);
}

/* the limits a run gets when nobody sets one. They are the last stop for a
 * hostile file, not a target: a service should pass tighter ones that fit its
 * box. Memory: enough for a 128 MP still (3-4 GB), the biggest thing
 * --max-pixels lets in. Time: a film at veryslow on a small ARM box takes hours;
 * --peek encodes nothing */
#define DEFAULT_MEM_MB  4096
#define DEFAULT_TIMEOUT (12 * 3600)
#define PEEK_TIMEOUT    300

static void sandbox_limits(int peek)
{
    const char *mb = getenv("WEBIFY_MEM_MB");
    long m = mb && *mb ? atol(mb) : DEFAULT_MEM_MB; /* 0 = no limit */

    if (opt.timeout < 0)
        opt.timeout = peek ? PEEK_TIMEOUT : DEFAULT_TIMEOUT;
    if (opt.timeout > 0) {
        struct sigaction sa = {};
        struct itimerval it = {};
        struct rlimit cpu;
        long ncpu = sysconf(_SC_NPROCESSORS_ONLN);

        sa.sa_handler = on_timeout;
        sigaction(SIGALRM, &sa, NULL);
        it.it_value.tv_sec = opt.timeout;
        setitimer(ITIMER_REAL, &it, NULL); /* wall clock: the primary guard */
        /* CPU-time backstop, for the case SIGALRM is somehow delayed. Sized off
         * the core count so it can NEVER fire before the wall alarm: aggregate
         * CPU time is at most ncpu * wall_seconds, and the encoders scale with
         * the cores (width_threads returns up to 16, decoder auto-threads = the
         * host's nproc), so timeout*(ncpu+1) CPU-seconds is only reached past
         * `timeout` wall-seconds — after on_timeout has already fired. A fixed
         * multiplier (the old *8) killed a wide/many-core encode via SIGXCPU at
         * a fraction of the requested timeout. */
        if (ncpu < 1)
            ncpu = 1;
        cpu.rlim_cur = (rlim_t)opt.timeout * (ncpu + 1) + 4;
        cpu.rlim_max = cpu.rlim_cur;
        setrlimit(RLIMIT_CPU, &cpu);
    }
    if (m > 0) { /* address space: musl's allocator maps little it doesn't use */
        struct rlimit as;

        as.rlim_cur = as.rlim_max = (rlim_t)m * 1024 * 1024;
        setrlimit(RLIMIT_AS, &as);
    }
}

/* apply every guard, in order: resource limits/timer first (they need no
 * filter), then Landlock, then seccomp last — the seccomp allowlist omits the
 * landlock_* syscalls, so they must run before it. WEBIFY_NO_SANDBOX disables
 * everything; WEBIFY_NO_SECCOMP just the syscall filter. */
static void sandbox_apply(const char *in_path, const char *out_path)
{
    if (getenv("WEBIFY_NO_SANDBOX"))
        return;
    sandbox_limits(!out_path);
    sandbox_fs(in_path, out_path);
    if (!getenv("WEBIFY_NO_SECCOMP"))
        sandbox_seccomp();
}

/* prove the sandbox is live without disturbing a real run: fork a child that
 * installs the full sandbox, then attempts a forbidden syscall (socket()); a
 * correct filter kills it with SIGSYS. Prints blocked/allowed, exits 0 when
 * blocked. test.sh asserts the filter is active and that WEBIFY_NO_SANDBOX
 * disables it. */
static int sandbox_selftest(void)
{
    int status = 0;
    pid_t pid = fork();

    if (pid == 0) {
        /* its SIGSYS death dumps core by default — ~1 s through a piped core
         * handler — and there is nothing to debug in it */
        prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
        sandbox_apply("pipe:0", NULL);
        syscall(__NR_socket, 2 /*AF_INET*/, 1 /*SOCK_STREAM*/, 0);
        _exit(0); /* socket() returned — not blocked */
    }
    if (pid < 0) {
        perror("webify: fork");
        return 2;
    }
    waitpid(pid, &status, 0);
    printf(WIFSIGNALED(status) ? "blocked\n" : "allowed\n");
    return WIFSIGNALED(status) ? 0 : 1;
}

static int usage(FILE *f, int status)
{
    fprintf(f,
            "webify: transcode any popular video to H.264/AAC MP4, audio to\n"
            "         AAC M4A, or any popular image to AVIF (auto-detected)\n"
            "usage: webify [options] <input> [output]\n"
            "       '-' = stdin/stdout; omitting [output] writes to stdout\n"
            "  -q, --quality <0-10>   target quality, higher is better\n"
            "                         (default: 8; video also fits a 480p box\n"
            "                         unless -m overrides it)\n"
            "  -m, --max [HxW|S][@F]  downscale to fit H px tall / W px wide,\n"
            "                         never upscale; a single number S bounds\n"
            "                         both sides, a missing side is unbounded\n"
            "                         (480x854, 720, 480x, x854); video fits\n"
            "                         a height of 480 when no box is given at\n"
            "                         all. @F drops frames to cap the frame\n"
            "                         rate (video only; @30 halves a 60fps\n"
            "                         clip); combine freely: 480x854@30, 480x@30\n"
            "      --max-pixels <N>   reject any decoded frame larger than N\n"
            "                         pixels (w*h); a decompression-bomb guard\n"
            "                         (default 134217728 = 128 MP; 0 = off)\n"
            "      --timeout <S>      kill the transcode after S wall-clock\n"
            "                         seconds (default 43200 = 12 h, --peek 300;\n"
            "                         0 = unlimited)\n"
            "      --json             after writing to a file <output>, print the\n"
            "                         result's {mimetype,extension} JSON to stdout\n"
            "      --peek <input>     identify <input> and print a {mimetype,\n"
            "                         extension,supported,encoding} JSON without\n"
            "                         transcoding; non-media types fall back to\n"
            "                         `file` (sees inside gzip). No <output>\n"
            "  -h, --help             show this help\n"
            "      --version          print version (incl. vendored FFmpeg)\n");
    return status;
}

/* -m/--max [HxW | S][@F]: a pixel box (height first; a single number bounds
 * both sides, a missing side is unbounded) and/or an @fps cap, e.g. "720",
 * "480x854", "480x" (height only), "x854" (width only), "@30", "480x@30" */
static int parse_max(const char *arg)
{
    const char *at = strchr(arg, '@');
    char *end;

    if (at) {
        double fps = strtod(at + 1, &end);

        if (*end || end == at + 1 || fps < 1 || fps > 240) {
            fprintf(stderr, "webify: --max fps must be 1-240, got '%s'\n", at + 1);
            return -1;
        }
        opt.max_fps = fps;
    }
    if (at != arg) { /* a box precedes the optional @F */
        const char *p = arg, *stop = at ? at : arg + strlen(arg);
        long h = 0, w = 0;

        if (*p != 'x') { /* H, or the single number that bounds both */
            h = strtol(p, &end, 10);
            if (end == p)
                goto bad;
            if (h < 1 || h > 16384)
                goto range;
            p = end;
            if (p == stop) { /* bare number: bounds both sides */
                opt.max_h = opt.max_w = (int)h;
                return 0;
            }
        }
        if (*p != 'x')
            goto bad;
        if (++p != stop) { /* xW / HxW; "Hx" leaves the width unbounded */
            w = strtol(p, &end, 10);
            if (end == p || end != stop)
                goto bad;
            if (w < 1 || w > 16384)
                goto range;
        }
        if (!h && !w) /* a bare "x" caps nothing */
            goto bad;
        opt.max_h = (int)h;
        opt.max_w = (int)w;
    }
    return 0;
range:
    fprintf(stderr, "webify: --max box sides must be 1-16384, got '%s'\n", arg);
    return -1;
bad:
    fprintf(stderr, "webify: --max expects [HxW | S][@F], got '%s'\n", arg);
    return -1;
}

/* a non-negative integer option value; -1 (after the error) when it isn't */
static long parse_nonneg(const char *name, const char *arg)
{
    char *end;
    long  v = strtol(arg, &end, 10);

    if (*end || end == arg || v < 0) {
        fprintf(stderr, "webify: --%s must be >= 0, got '%s'\n", name, arg);
        return -1;
    }
    return v;
}

#ifdef WEBIFY_FUZZER
/* libFuzzer entry (Dockerfile `fuzz` stage): drive the demux + first-frame
 * decode path — the --peek/probe CVE surface — over the input bytes in memory,
 * reusing the real code (the slurped-stdin StdinIO path, open_with_pb and
 * peek_first_frame). No encode, no stdout; the --max-pixels guard stays on
 * (opt keeps its default) so a crafted giant canvas can't OOM the fuzzer. No
 * sandbox here — fuzzing wants raw access. */
extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static const int quiet = (av_log_set_level(AV_LOG_QUIET), 0);
    AVFormatContext *ifmt = NULL;
    StdinIO io = {};
    int vidx;
    (void)quiet;

    if (size == 0 || size > (32u << 20)) /* bound the input */
        return 0;
    if (!(io.buf = (uint8_t *)av_malloc(size + AVPROBE_PADDING_SIZE)))
        return 0;
    memcpy(io.buf, data, size);
    memset(io.buf + size, 0, AVPROBE_PADDING_SIZE);
    io.size = size;

    /* open_with_pb frees ifmt itself on failure */
    if (alloc_stdin_pb(&io, mem_read, mem_seek) >= 0 &&
        open_with_pb(&ifmt, &io) >= 0) {
        ifmt->probesize            = 1 << 20;
        ifmt->max_analyze_duration = AV_TIME_BASE;
        /* any video stream, cover art included: more decoders under the fuzzer */
        if (find_stream_info(ifmt) >= 0 &&
            (vidx = av_find_best_stream(ifmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0)) >= 0) {
            peek_first_frame(ifmt, vidx, 1); /* side data + bomb guard */
            av_frame_free(&peeked.still);
        }
    }

    avformat_close_input(&ifmt); /* the custom pb survives this */
    close_stdin_io(&io);
    return 0;
}
#else
int main(int argc, char **argv)
{
    enum { OPT_VERSION = 1000, OPT_JSON, OPT_PEEK, OPT_MAXPIX, OPT_TIMEOUT,
           OPT_SELFTEST };
    static const struct option longopts[] = {
        { "quality",    required_argument, NULL, 'q' },
        { "max",        required_argument, NULL, 'm' },
        { "max-pixels", required_argument, NULL, OPT_MAXPIX },
        { "timeout",    required_argument, NULL, OPT_TIMEOUT },
        { "json",       no_argument,       NULL, OPT_JSON },
        { "peek",       no_argument,       NULL, OPT_PEEK },
        { "help",       no_argument,       NULL, 'h' },
        { "version",    no_argument,       NULL, OPT_VERSION },
        { "sandbox-selftest", no_argument, NULL, OPT_SELFTEST }, /* test.sh only */
        { NULL, 0, NULL, 0 },
    };
    int c, emit_json = 0, peek = 0;
    char *end;
    const char *env;

    /* environment defaults (CLI flags below override them) */
    if ((env = getenv("WEBIFY_MAX_PIXELS")))
        opt.max_pixels = atol(env);
    if ((env = getenv("WEBIFY_TIMEOUT")))
        opt.timeout = atoi(env);

    while ((c = getopt_long(argc, argv, "hq:m:", longopts, NULL)) != -1) {
        switch (c) {
        case 'h':
            return usage(stdout, 0);
        case OPT_VERSION:
            printf("webify %s (FFmpeg %s)\n", WEBIFY_VERSION, av_version_info());
            return 0;
        case OPT_SELFTEST:
            return sandbox_selftest();
        case OPT_JSON:
            emit_json = 1;
            break;
        case OPT_PEEK:
            peek = 1;
            break;
        case OPT_MAXPIX:
            if ((opt.max_pixels = parse_nonneg("max-pixels", optarg)) < 0)
                return 2;
            break;
        case OPT_TIMEOUT:
            if ((opt.timeout = (int)parse_nonneg("timeout", optarg)) < 0)
                return 2;
            break;
        case 'q':
            opt.quality = strtod(optarg, &end);
            if (*end || end == optarg || opt.quality < 0 || opt.quality > 10) {
                fprintf(stderr, "webify: quality must be 0-10, got '%s'\n", optarg);
                return 2;
            }
            opt.quality *= 10; /* the internal scale is 0-100 */
            break;
        case 'm':
            if (parse_max(optarg) < 0)
                return 2;
            break;
        default:
            return usage(stderr, 2);
        }
    }
    /* --peek takes exactly one input and no output (it never writes media);
     * a transcode takes an input and an optional output */
    if (peek ? emit_json || argc - optind != 1
             : argc - optind < 1 || argc - optind > 2)
        return usage(stderr, 2);
    /* the '-' convention lives in the ffmpeg CLI, not libavformat;
     * <output> may be omitted entirely and defaults to stdout */
    const char *in = strcmp(argv[optind], "-") ? argv[optind] : "pipe:0";
    if (peek) {
        sandbox_apply(in, NULL);
        return webify_peek(in);
    }
    const char *out = argc - optind < 2 || !strcmp(argv[optind + 1], "-")
                          ? "pipe:1" : argv[optind + 1];
    /* --json reports on stdout, so the media must go to a file, not stdout */
    if (emit_json && is_pipe(out)) {
        fprintf(stderr, "webify: --json needs a file <output> "
                        "(stdout carries the JSON)\n");
        return 2;
    }
    /* fence the process before a single byte of the input is opened */
    sandbox_apply(in, out);
    return webify_run(in, out, emit_json);
}
#endif /* WEBIFY_FUZZER */
