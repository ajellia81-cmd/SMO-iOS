/* ndkmedia_avf.m - the NDK media calls of runtime/android/android_movie.c (the game's movie player), on AVFoundation.
 *
 * iOS port (2026-11-30). android_movie.c is compiled for iOS unchanged; runtime/ios/compat/media/*.h declare what it
 * calls and this file implements it. The split differs from Android's on purpose:
 *   - the "extractor" is an AVAssetReader: it already DECODES (video to NV12, audio to interleaved 16-bit PCM), and
 *     hands out the decoded samples of the selected tracks in presentation order, as an extractor hands out packets;
 *   - the "codec" passes each sample through unchanged, and reports the layout android_movie.c then converts from:
 *     colour format 21 (NV12), stride = width, slice height = height, no crop.
 * So no VideoToolbox session is driven by hand, and the player's protocol code (the game's decoder interface) is the
 * Android port's own. The movie's bytes come from the game's reader (AMediaDataSource) and are written to a file in
 * tmp/ for AVURLAsset, deleted when the extractor goes.
 * Supported: what AVFoundation plays (the game's MP4s: H.264 + AAC). */
#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compat/media/NdkMediaExtractor.h"
#include "compat/media/NdkMediaCodec.h"

/* ---------------------------------------------------------------- AMediaFormat: a small key / value list */
const char *AMEDIAFORMAT_KEY_MIME = "mime", *AMEDIAFORMAT_KEY_DURATION = "durationUs", *AMEDIAFORMAT_KEY_WIDTH = "width",
           *AMEDIAFORMAT_KEY_HEIGHT = "height", *AMEDIAFORMAT_KEY_FRAME_RATE = "frame-rate", *AMEDIAFORMAT_KEY_SAMPLE_RATE = "sample-rate",
           *AMEDIAFORMAT_KEY_CHANNEL_COUNT = "channel-count", *AMEDIAFORMAT_KEY_COLOR_FORMAT = "color-format",
           *AMEDIAFORMAT_KEY_STRIDE = "stride", *AMEDIAFORMAT_KEY_DISPLAY_CROP = "crop";

enum { FT_I32 = 1, FT_I64, FT_FLOAT, FT_STRING, FT_RECT };
typedef struct { char key[32]; int type; int64_t i; float f; char s[64]; int32_t r[4]; } FmtEnt;
struct AMediaFormat { FmtEnt e[32]; int n; };

AMediaFormat *AMediaFormat_new(void) { return calloc(1, sizeof(AMediaFormat)); }
media_status_t AMediaFormat_delete(AMediaFormat *f) { free(f); return AMEDIA_OK; }
media_status_t AMediaFormat_copy(AMediaFormat *to, AMediaFormat *from) { if (!to || !from) return AMEDIA_ERROR_INVALID_PARAMETER; *to = *from; return AMEDIA_OK; }
static FmtEnt *fmt_find(AMediaFormat *f, const char *k) {
    for (int i = 0; f && i < f->n; i++) if (!strcmp(f->e[i].key, k)) return &f->e[i];
    return NULL;
}
static FmtEnt *fmt_put(AMediaFormat *f, const char *k, int type) {
    FmtEnt *e = fmt_find(f, k);
    if (!e && f && f->n < 32) { e = &f->e[f->n++]; memset(e, 0, sizeof *e); snprintf(e->key, sizeof e->key, "%s", k); }
    if (e) e->type = type;
    return e;
}
bool AMediaFormat_getInt32(AMediaFormat *f, const char *k, int32_t *o) { FmtEnt *e = fmt_find(f, k); if (!e || e->type != FT_I32) return false; *o = (int32_t)e->i; return true; }
bool AMediaFormat_getInt64(AMediaFormat *f, const char *k, int64_t *o) { FmtEnt *e = fmt_find(f, k); if (!e || (e->type != FT_I64 && e->type != FT_I32)) return false; *o = e->i; return true; }
bool AMediaFormat_getFloat(AMediaFormat *f, const char *k, float *o) { FmtEnt *e = fmt_find(f, k); if (!e || e->type != FT_FLOAT) return false; *o = e->f; return true; }
bool AMediaFormat_getString(AMediaFormat *f, const char *k, const char **o) { FmtEnt *e = fmt_find(f, k); if (!e || e->type != FT_STRING) return false; *o = e->s; return true; }
bool AMediaFormat_getRect(AMediaFormat *f, const char *k, int32_t *l, int32_t *t, int32_t *r, int32_t *b) {
    FmtEnt *e = fmt_find(f, k);
    if (!e || e->type != FT_RECT) return false;
    *l = e->r[0]; *t = e->r[1]; *r = e->r[2]; *b = e->r[3];
    return true;
}
void AMediaFormat_setInt32(AMediaFormat *f, const char *k, int32_t v) { FmtEnt *e = fmt_put(f, k, FT_I32); if (e) e->i = v; }
void AMediaFormat_setInt64(AMediaFormat *f, const char *k, int64_t v) { FmtEnt *e = fmt_put(f, k, FT_I64); if (e) e->i = v; }
void AMediaFormat_setFloat(AMediaFormat *f, const char *k, float v) { FmtEnt *e = fmt_put(f, k, FT_FLOAT); if (e) e->f = v; }
void AMediaFormat_setString(AMediaFormat *f, const char *k, const char *v) { FmtEnt *e = fmt_put(f, k, FT_STRING); if (e) snprintf(e->s, sizeof e->s, "%s", v ? v : ""); }
void AMediaFormat_setRect(AMediaFormat *f, const char *k, int32_t l, int32_t t, int32_t r, int32_t b) {
    FmtEnt *e = fmt_put(f, k, FT_RECT);
    if (e) { e->r[0] = l; e->r[1] = t; e->r[2] = r; e->r[3] = b; }
}

/* ---------------------------------------------------------------- AMediaDataSource */
struct AMediaDataSource { void *ud; AMediaDataSourceReadAt read_at; AMediaDataSourceGetSize get_size; AMediaDataSourceClose close; };
AMediaDataSource *AMediaDataSource_new(void) { return calloc(1, sizeof(AMediaDataSource)); }
void AMediaDataSource_delete(AMediaDataSource *ds) { if (ds && ds->close) ds->close(ds->ud); free(ds); }
void AMediaDataSource_setUserdata(AMediaDataSource *ds, void *ud) { ds->ud = ud; }
void AMediaDataSource_setReadAt(AMediaDataSource *ds, AMediaDataSourceReadAt f) { ds->read_at = f; }
void AMediaDataSource_setGetSize(AMediaDataSource *ds, AMediaDataSourceGetSize f) { ds->get_size = f; }
void AMediaDataSource_setClose(AMediaDataSource *ds, AMediaDataSourceClose f) { ds->close = f; }

/* ---------------------------------------------------------------- AMediaExtractor: an AVAssetReader */
#define MAXT 8
typedef struct {
    int kind;                       /* 0 video, 1 audio, -1 other (never selected) */
    int selected, ended;
    int w, h, rate, ch;
    AVAssetTrack *track;
    AVAssetReaderTrackOutput *out;
    CMSampleBufferRef pending;      /* the next decoded sample of this track, read ahead */
} XTrack;
struct AMediaExtractor {
    pthread_mutex_t lock;
    char path[1024];
    AVURLAsset *asset;
    AVAssetReader *reader;
    XTrack t[MAXT];
    int nt, cur;                    /* cur: the track of the sample getSampleTrackIndex chose, -1 none */
    int64_t start_us;               /* the reader's start (seekTo) */
    int64_t dur_us;
};

AMediaExtractor *AMediaExtractor_new(void) {
    AMediaExtractor *x = calloc(1, sizeof *x);
    pthread_mutex_init(&x->lock, NULL);
    x->cur = -1;
    return x;
}
static void reader_drop(AMediaExtractor *x) {
    for (int i = 0; i < x->nt; i++) {
        if (x->t[i].pending) { CFRelease(x->t[i].pending); x->t[i].pending = NULL; }
        x->t[i].out = nil; x->t[i].ended = 0;
    }
    if (x->reader) { [x->reader cancelReading]; x->reader = nil; }
    x->cur = -1;
}
media_status_t AMediaExtractor_delete(AMediaExtractor *x) {
    if (!x) return AMEDIA_OK;
    @autoreleasepool {
        reader_drop(x);
        for (int i = 0; i < x->nt; i++) x->t[i].track = nil;
        x->asset = nil;
    }
    if (x->path[0]) unlink(x->path);
    pthread_mutex_destroy(&x->lock);
    free(x);
    return AMEDIA_OK;
}
media_status_t AMediaExtractor_setDataSourceCustom(AMediaExtractor *x, AMediaDataSource *ds) {
    static volatile int32_t serial;
    ssize_t size = ds && ds->get_size ? ds->get_size(ds->ud) : -1;
    if (size <= 0 || !ds->read_at) return AMEDIA_ERROR_UNKNOWN;
    @autoreleasepool {
        snprintf(x->path, sizeof x->path, "%s/smo_movie_%d_%d.mp4", NSTemporaryDirectory().UTF8String, (int)getpid(), (int)__atomic_add_fetch(&serial, 1, __ATOMIC_RELAXED));
        FILE *f = fopen(x->path, "wb");
        if (!f) { printf("movie (iOS): cannot write %s\n", x->path); x->path[0] = 0; return AMEDIA_ERROR_UNKNOWN; }
        static char buf[1 << 16];
        for (off64_t at = 0; at < size; ) {
            size_t want = (size_t)(size - at) < sizeof buf ? (size_t)(size - at) : sizeof buf;
            ssize_t got = ds->read_at(ds->ud, at, buf, want);
            if (got <= 0) break;
            fwrite(buf, 1, (size_t)got, f);
            at += got;
        }
        fclose(f);
        x->asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:x->path]] options:@{AVURLAssetPreferPreciseDurationAndTimingKey: @YES}];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        NSArray<AVAssetTrack *> *tracks = x->asset.tracks;              /* synchronous: the file is local and small */
        CMTime d = x->asset.duration;
#pragma clang diagnostic pop
        x->dur_us = CMTIME_IS_NUMERIC(d) ? (int64_t)(CMTimeGetSeconds(d) * 1e6) : 0;
        x->nt = 0;
        for (AVAssetTrack *tr in tracks) {
            if (x->nt >= MAXT) break;
            XTrack *t = &x->t[x->nt++];
            memset(t, 0, sizeof *t);
            t->track = tr;
            t->kind = [tr.mediaType isEqualToString:AVMediaTypeVideo] ? 0 : [tr.mediaType isEqualToString:AVMediaTypeAudio] ? 1 : -1;
            if (t->kind == 0) { CGSize s = tr.naturalSize; t->w = (int)s.width; t->h = (int)s.height; }
            else if (t->kind == 1) {
                t->rate = 48000; t->ch = 2;
                if (tr.formatDescriptions.count) {
                    const AudioStreamBasicDescription *a = CMAudioFormatDescriptionGetStreamBasicDescription((__bridge CMAudioFormatDescriptionRef)tr.formatDescriptions[0]);
                    if (a) { if (a->mSampleRate > 0) t->rate = (int)a->mSampleRate; if (a->mChannelsPerFrame > 0) t->ch = (int)a->mChannelsPerFrame; }
                }
            }
        }
        printf("movie (iOS): %zd bytes, %d tracks, %.2f s (AVFoundation decodes, the codec passes through)\n", size, x->nt, x->dur_us / 1e6);
    }
    return x->nt ? AMEDIA_OK : AMEDIA_ERROR_UNKNOWN;
}
size_t AMediaExtractor_getTrackCount(AMediaExtractor *x) { return (size_t)x->nt; }
AMediaFormat *AMediaExtractor_getTrackFormat(AMediaExtractor *x, size_t i) {
    AMediaFormat *f = AMediaFormat_new();
    if (i >= (size_t)x->nt) return f;
    XTrack *t = &x->t[i];
    int64_t d = x->dur_us;
    @autoreleasepool {
        CMTimeRange r = t->track.timeRange;
        if (CMTIMERANGE_IS_VALID(r) && CMTIME_IS_NUMERIC(r.duration)) d = (int64_t)(CMTimeGetSeconds(r.duration) * 1e6);
        if (t->kind == 0) {
            AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, "video/avc");
            AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, t->w);
            AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, t->h);
            if (t->track.nominalFrameRate > 0) AMediaFormat_setFloat(f, AMEDIAFORMAT_KEY_FRAME_RATE, t->track.nominalFrameRate);
        } else if (t->kind == 1) {
            AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, "audio/mp4a-latm");
            AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_SAMPLE_RATE, t->rate);
            AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_CHANNEL_COUNT, t->ch);
        } else AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, "application/octet-stream");
    }
    AMediaFormat_setInt64(f, AMEDIAFORMAT_KEY_DURATION, d);
    return f;
}
media_status_t AMediaExtractor_selectTrack(AMediaExtractor *x, size_t i) {
    if (i >= (size_t)x->nt || x->t[i].kind < 0) return AMEDIA_ERROR_UNSUPPORTED;
    pthread_mutex_lock(&x->lock);
    if (!x->t[i].selected) { x->t[i].selected = 1; reader_drop(x); }      /* made again with this track at the next read */
    pthread_mutex_unlock(&x->lock);
    return AMEDIA_OK;
}
media_status_t AMediaExtractor_unselectTrack(AMediaExtractor *x, size_t i) {
    if (i >= (size_t)x->nt) return AMEDIA_ERROR_INVALID_PARAMETER;
    pthread_mutex_lock(&x->lock);
    if (x->t[i].selected) { x->t[i].selected = 0; reader_drop(x); }
    pthread_mutex_unlock(&x->lock);
    return AMEDIA_OK;
}
static int reader_make(AMediaExtractor *x) {            /* lock held */
    if (x->reader) return 1;
    NSError *err = nil;
    x->reader = [AVAssetReader assetReaderWithAsset:x->asset error:&err];
    if (!x->reader) { printf("movie (iOS): no reader (%s)\n", err.localizedDescription.UTF8String); return 0; }
    if (x->start_us > 0) x->reader.timeRange = CMTimeRangeMake(CMTimeMake(x->start_us, 1000000), kCMTimePositiveInfinity);
    for (int i = 0; i < x->nt; i++) {
        XTrack *t = &x->t[i];
        if (!t->selected) continue;
        NSDictionary *set = t->kind == 0
            ? @{(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)}
            : @{AVFormatIDKey: @(kAudioFormatLinearPCM), AVLinearPCMBitDepthKey: @16, AVLinearPCMIsFloatKey: @NO,
                AVLinearPCMIsBigEndianKey: @NO, AVLinearPCMIsNonInterleaved: @NO, AVSampleRateKey: @(t->rate), AVNumberOfChannelsKey: @(t->ch)};
        t->out = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:t->track outputSettings:set];
        t->out.alwaysCopiesSampleData = NO;
        if ([x->reader canAddOutput:t->out]) [x->reader addOutput:t->out];
        else { printf("movie (iOS): track %d cannot be decoded\n", i); t->out = nil; t->ended = 1; }
    }
    if (![x->reader startReading]) { printf("movie (iOS): reading did not start (%s)\n", x->reader.error.localizedDescription.UTF8String); x->reader = nil; return 0; }
    return 1;
}
static int64_t sample_us(CMSampleBufferRef s) {
    CMTime p = CMSampleBufferGetPresentationTimeStamp(s);
    return CMTIME_IS_NUMERIC(p) ? (int64_t)(CMTimeGetSeconds(p) * 1e6) : 0;
}
static int choose(AMediaExtractor *x) {                 /* lock held: the selected track whose next sample comes first */
    if (x->cur >= 0) return x->cur;
    if (!reader_make(x)) return -1;
    int best = -1;
    int64_t bt = 0;
    for (int i = 0; i < x->nt; i++) {
        XTrack *t = &x->t[i];
        if (!t->selected || !t->out) continue;
        while (!t->pending && !t->ended) {
            CMSampleBufferRef s = [t->out copyNextSampleBuffer];
            if (!s) { t->ended = 1; break; }
            if (CMSampleBufferGetNumSamples(s) > 0 || CMSampleBufferGetImageBuffer(s)) t->pending = s;
            else CFRelease(s);
        }
        if (!t->pending) continue;
        int64_t us = sample_us(t->pending);
        if (best < 0 || us < bt) { best = i; bt = us; }
    }
    x->cur = best;
    return best;
}
ssize_t AMediaExtractor_getSampleTrackIndex(AMediaExtractor *x) {
    pthread_mutex_lock(&x->lock);
    int i;
    @autoreleasepool { i = choose(x); }
    pthread_mutex_unlock(&x->lock);
    return i;
}
int64_t AMediaExtractor_getSampleTime(AMediaExtractor *x) {
    pthread_mutex_lock(&x->lock);
    int64_t us = -1;
    @autoreleasepool { int i = choose(x); if (i >= 0) us = sample_us(x->t[i].pending); }
    pthread_mutex_unlock(&x->lock);
    return us;
}
static ssize_t copy_video(CMSampleBufferRef s, int w, int h, uint8_t *dst, size_t cap) {      /* tightly packed NV12 at w x h */
    CVImageBufferRef pb = CMSampleBufferGetImageBuffer(s);
    if (!pb || w <= 0 || h <= 0) return 0;
    size_t need = (size_t)w * h + (size_t)w * ((h + 1) / 2);
    if (need > cap) return -1;
    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    int pw = (int)CVPixelBufferGetWidthOfPlane(pb, 0), ph = (int)CVPixelBufferGetHeightOfPlane(pb, 0);
    int cw = w < pw ? w : pw, chh = h < ph ? h : ph;
    const uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0), *uv = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    int uvh = (int)CVPixelBufferGetHeightOfPlane(pb, 1);
    memset(dst, 0, (size_t)w * h);
    memset(dst + (size_t)w * h, 128, (size_t)w * ((h + 1) / 2));
    for (int r = 0; y && r < chh; r++) memcpy(dst + (size_t)r * w, y + (size_t)r * ys, (size_t)cw);
    for (int r = 0; uv && r < (chh + 1) / 2 && r < uvh; r++) memcpy(dst + (size_t)w * h + (size_t)r * w, uv + (size_t)r * uvs, (size_t)(cw & ~1));
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    return (ssize_t)need;
}
ssize_t AMediaExtractor_readSampleData(AMediaExtractor *x, uint8_t *buf, size_t cap) {
    pthread_mutex_lock(&x->lock);
    ssize_t n = -1;
    @autoreleasepool {
        int i = choose(x);
        if (i >= 0) {
            XTrack *t = &x->t[i];
            if (t->kind == 0) n = copy_video(t->pending, t->w, t->h, buf, cap);
            else {
                CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(t->pending);
                size_t len = bb ? CMBlockBufferGetDataLength(bb) : 0;
                if (len > cap) { static int said; if (said++ < 4) printf("movie (iOS): an audio block of %zu bytes is cut to %zu\n", len, cap); len = cap; }
                n = bb && CMBlockBufferCopyDataBytes(bb, 0, len, buf) == kCMBlockBufferNoErr ? (ssize_t)len : -1;
            }
        }
    }
    pthread_mutex_unlock(&x->lock);
    return n;
}
bool AMediaExtractor_advance(AMediaExtractor *x) {
    pthread_mutex_lock(&x->lock);
    int more;
    @autoreleasepool {
        int i = choose(x);
        if (i >= 0 && x->t[i].pending) { CFRelease(x->t[i].pending); x->t[i].pending = NULL; }
        x->cur = -1;
        more = choose(x) >= 0;
    }
    pthread_mutex_unlock(&x->lock);
    return more;
}
media_status_t AMediaExtractor_seekTo(AMediaExtractor *x, int64_t us, SeekMode mode) {
    (void)mode;                                       /* AVAssetReader starts decoding at the sync sample before and hands out from us */
    pthread_mutex_lock(&x->lock);
    @autoreleasepool { reader_drop(x); x->start_us = us > 0 ? us : 0; }
    pthread_mutex_unlock(&x->lock);
    return AMEDIA_OK;
}

/* ---------------------------------------------------------------- AMediaCodec: a pass-through queue */
#define NBUF 6
typedef struct { uint8_t *data; size_t cap, size; int64_t us; uint32_t flags; int state; } CBuf;      /* state 0 free, 1 dequeued for input, 2 output ready, 3 output given out */
struct AMediaCodec {
    pthread_mutex_t lock;
    int kind, w, h, rate, ch, started, said_format;
    CBuf b[NBUF];
    int order[NBUF], on;              /* output queue in input order */
};
AMediaCodec *AMediaCodec_createDecoderByType(const char *mime) {
    if (!mime) return NULL;
    int kind = !strncmp(mime, "video/", 6) ? 0 : !strncmp(mime, "audio/", 6) ? 1 : -1;
    if (kind < 0) return NULL;
    AMediaCodec *c = calloc(1, sizeof *c);
    pthread_mutex_init(&c->lock, NULL);
    c->kind = kind;
    return c;
}
media_status_t AMediaCodec_delete(AMediaCodec *c) {
    if (!c) return AMEDIA_OK;
    for (int i = 0; i < NBUF; i++) free(c->b[i].data);
    pthread_mutex_destroy(&c->lock);
    free(c);
    return AMEDIA_OK;
}
media_status_t AMediaCodec_configure(AMediaCodec *c, const AMediaFormat *f_, ANativeWindow *s, AMediaCrypto *cr, uint32_t flags) {
    (void)s; (void)cr; (void)flags;
    AMediaFormat *f = (AMediaFormat *)f_;
    int32_t v;
    if (AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_WIDTH, &v)) c->w = v;
    if (AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_HEIGHT, &v)) c->h = v;
    if (AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_SAMPLE_RATE, &v)) c->rate = v;
    if (AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &v)) c->ch = v;
    size_t cap = c->kind == 0 ? (size_t)(c->w > 0 ? c->w : 1920) * (c->h > 0 ? c->h : 1080) * 3 / 2 + 4096 : (size_t)1 << 20;
    for (int i = 0; i < NBUF; i++) { free(c->b[i].data); c->b[i].data = malloc(cap); c->b[i].cap = cap; c->b[i].state = 0; }
    return AMEDIA_OK;
}
media_status_t AMediaCodec_start(AMediaCodec *c) { c->started = 1; c->said_format = 0; return AMEDIA_OK; }
media_status_t AMediaCodec_stop(AMediaCodec *c) { c->started = 0; return AMEDIA_OK; }
media_status_t AMediaCodec_flush(AMediaCodec *c) {
    pthread_mutex_lock(&c->lock);
    for (int i = 0; i < NBUF; i++) c->b[i].state = 0;
    c->on = 0;
    pthread_mutex_unlock(&c->lock);
    return AMEDIA_OK;
}
ssize_t AMediaCodec_dequeueInputBuffer(AMediaCodec *c, int64_t timeout) {
    (void)timeout;
    pthread_mutex_lock(&c->lock);
    ssize_t r = AMEDIACODEC_INFO_TRY_AGAIN_LATER;
    for (int i = 0; i < NBUF; i++) if (c->b[i].state == 0) { c->b[i].state = 1; r = i; break; }
    pthread_mutex_unlock(&c->lock);
    return r;
}
uint8_t *AMediaCodec_getInputBuffer(AMediaCodec *c, size_t i, size_t *cap) {
    if (i >= NBUF) return NULL;
    if (cap) *cap = c->b[i].cap;
    return c->b[i].data;
}
media_status_t AMediaCodec_queueInputBuffer(AMediaCodec *c, size_t i, off_t off, size_t size, uint64_t us, uint32_t flags) {
    if (i >= NBUF) return AMEDIA_ERROR_INVALID_PARAMETER;
    pthread_mutex_lock(&c->lock);
    CBuf *b = &c->b[i];
    if (off > 0 && (size_t)off + size <= b->cap) memmove(b->data, b->data + off, size);
    b->size = size; b->us = (int64_t)us; b->flags = flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM; b->state = 2;
    if (c->on < NBUF) c->order[c->on++] = (int)i;
    pthread_mutex_unlock(&c->lock);
    return AMEDIA_OK;
}
ssize_t AMediaCodec_dequeueOutputBuffer(AMediaCodec *c, AMediaCodecBufferInfo *info, int64_t timeout) {
    (void)timeout;
    if (!c->said_format) { c->said_format = 1; return AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED; }      /* the layout first, as a real decoder does */
    pthread_mutex_lock(&c->lock);
    ssize_t r = AMEDIACODEC_INFO_TRY_AGAIN_LATER;
    if (c->on > 0) {
        int i = c->order[0];
        memmove(c->order, c->order + 1, (size_t)(c->on - 1) * sizeof c->order[0]);
        c->on--;
        CBuf *b = &c->b[i];
        b->state = 3;
        info->offset = 0; info->size = (int32_t)b->size; info->presentationTimeUs = b->us; info->flags = b->flags;
        r = i;
    }
    pthread_mutex_unlock(&c->lock);
    return r;
}
uint8_t *AMediaCodec_getOutputBuffer(AMediaCodec *c, size_t i, size_t *cap) { return AMediaCodec_getInputBuffer(c, i, cap); }
media_status_t AMediaCodec_releaseOutputBuffer(AMediaCodec *c, size_t i, bool render) {
    (void)render;
    if (i >= NBUF) return AMEDIA_ERROR_INVALID_PARAMETER;
    pthread_mutex_lock(&c->lock);
    c->b[i].state = 0;
    pthread_mutex_unlock(&c->lock);
    return AMEDIA_OK;
}
AMediaFormat *AMediaCodec_getOutputFormat(AMediaCodec *c) {
    AMediaFormat *f = AMediaFormat_new();
    if (c->kind == 0) {
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, 21);      /* NV12, tightly packed (ndkmedia_avf.m copy_video) */
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, c->w);
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, c->h);
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_STRIDE, c->w);
        AMediaFormat_setInt32(f, "slice-height", c->h);
        AMediaFormat_setRect(f, AMEDIAFORMAT_KEY_DISPLAY_CROP, 0, 0, c->w - 1, c->h - 1);
    } else {
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_SAMPLE_RATE, c->rate);
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_CHANNEL_COUNT, c->ch);
    }
    return f;
}
