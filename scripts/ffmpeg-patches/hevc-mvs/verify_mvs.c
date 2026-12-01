/*
 * verify_mvs -- dump HEVC motion vectors decoded from AV_FRAME_DATA_MOTION_VECTORS.
 *
 * Build (against a static FFmpeg tree):
 *   gcc -O2 -o verify_mvs verify_mvs.c -I<ffmpeg> \
 *       -L<ffmpeg>/libavformat -L<ffmpeg>/libavcodec -L<ffmpeg>/libavutil \
 *       -lavformat -lavcodec -lavutil -lm -lpthread
 *
 * Usage:
 *   verify_mvs <file> [--hist]
 *
 * Reports per frame: picture type, record count, forward/backward split and the
 * modal motion vector in pixels (mv / motion_scale). With --hist it also prints
 * the full (mvx,mvy) histogram of forward records, which is how a synthetic
 * "shift the whole picture by N pixels" clip is checked against the truth.
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libavcodec/avcodec.h"
#include "libavformat/avformat.h"
#include "libavutil/frame.h"
#include "libavutil/motion_vector.h"

#define MAX_BUCKETS 4096

typedef struct {
    int mvx, mvy; /* in pixels */
    int count;
} MvBucket;

static MvBucket g_buckets[MAX_BUCKETS];
static int g_nbuckets;

static void bump(int mvx, int mvy) {
    for (int i = 0; i < g_nbuckets; i++) {
        if (g_buckets[i].mvx == mvx && g_buckets[i].mvy == mvy) {
            g_buckets[i].count++;
            return;
        }
    }
    if (g_nbuckets < MAX_BUCKETS) {
        g_buckets[g_nbuckets].mvx = mvx;
        g_buckets[g_nbuckets].mvy = mvy;
        g_buckets[g_nbuckets].count = 1;
        g_nbuckets++;
    }
}

static int bucket_cmp(const void* a, const void* b) {
    const MvBucket *x = a, *y = b;
    return y->count - x->count;
}

int main(int argc, char** argv) {
    const char* path;
    int want_hist = 0;
    AVFormatContext* fmt = NULL;
    const AVCodec* dec;
    AVCodecContext* ctx;
    AVPacket* pkt;
    AVFrame* frame;
    int stream = -1, ret, nframe = 0, n_with_mv = 0;
    long long total_records = 0;

    if (argc < 2) {
        fprintf(stderr, "usage: %s <file> [--hist]\n", argv[0]);
        return 2;
    }
    path = argv[1];
    for (int i = 2; i < argc; i++)
        if (!strcmp(argv[i], "--hist"))
            want_hist = 1;

    if ((ret = avformat_open_input(&fmt, path, NULL, NULL)) < 0) {
        fprintf(stderr, "open_input: %s\n", av_err2str(ret));
        return 1;
    }
    if ((ret = avformat_find_stream_info(fmt, NULL)) < 0) {
        fprintf(stderr, "find_stream_info: %s\n", av_err2str(ret));
        return 1;
    }
    for (unsigned i = 0; i < fmt->nb_streams; i++) {
        if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            stream = (int)i;
            break;
        }
    }
    if (stream < 0) {
        fprintf(stderr, "no video stream\n");
        return 1;
    }

    dec = avcodec_find_decoder(fmt->streams[stream]->codecpar->codec_id);
    if (!dec) {
        fprintf(stderr, "no decoder\n");
        return 1;
    }

    ctx = avcodec_alloc_context3(dec);
    avcodec_parameters_to_context(ctx, fmt->streams[stream]->codecpar);
    /* This is the same switch VideoEye sets in Decoders.cpp. */
    ctx->export_side_data |= AV_CODEC_EXPORT_DATA_MVS;
    ctx->thread_count = 1; /* keep frame order trivially deterministic */
    if ((ret = avcodec_open2(ctx, dec, NULL)) < 0) {
        fprintf(stderr, "open2: %s\n", av_err2str(ret));
        return 1;
    }

    pkt = av_packet_alloc();
    frame = av_frame_alloc();

    printf("decoder=%s codec=%s size=%dx%d\n", dec->name, avcodec_get_name(fmt->streams[stream]->codecpar->codec_id),
           ctx->width, ctx->height);

    for (;;) {
        ret = av_read_frame(fmt, pkt);
        if (ret < 0)
            break;
        if (pkt->stream_index != stream) {
            av_packet_unref(pkt);
            continue;
        }
        ret = avcodec_send_packet(ctx, pkt);
        av_packet_unref(pkt);
        if (ret < 0) {
            fprintf(stderr, "send_packet: %s\n", av_err2str(ret));
            break;
        }

        while ((ret = avcodec_receive_frame(ctx, frame)) == 0) {
            AVFrameSideData* sd = av_frame_get_side_data(frame, AV_FRAME_DATA_MOTION_VECTORS);
            AVMotionVector* mvs = sd ? (AVMotionVector*)sd->data : NULL;
            int n = sd ? (int)(sd->size / sizeof(AVMotionVector)) : 0;
            int fwd = 0, bwd = 0, modal_x = 0, modal_y = 0, modal_n = 0;
            int wh[8] = {0};

            for (int i = 0; i < n; i++) {
                const AVMotionVector* m = &mvs[i];
                int whidx = 0;
                if (m->source < 0) {
                    fwd++;
                    /* Bucket in pixels so a synthetic shift is readable. */
                    bump(m->motion_x / (m->motion_scale ? m->motion_scale : 1),
                         m->motion_y / (m->motion_scale ? m->motion_scale : 1));
                } else {
                    bwd++;
                }
                whidx = (m->w == 4 ? 0 : m->w == 8 ? 1 : m->w == 16 ? 2 : m->w == 32 ? 3 : m->w == 64 ? 4 : 5);
                wh[whidx]++;
            }

            /* Modal value over this frame's forward records. */
            {
                MvBucket local[MAX_BUCKETS];
                int nl = 0;
                for (int i = 0; i < n; i++) {
                    const AVMotionVector* m = &mvs[i];
                    int mx, my, found = 0;
                    if (m->source >= 0)
                        continue;
                    mx = m->motion_x / (m->motion_scale ? m->motion_scale : 1);
                    my = m->motion_y / (m->motion_scale ? m->motion_scale : 1);
                    for (int k = 0; k < nl; k++)
                        if (local[k].mvx == mx && local[k].mvy == my) {
                            local[k].count++;
                            found = 1;
                            break;
                        }
                    if (!found && nl < MAX_BUCKETS) {
                        local[nl].mvx = mx;
                        local[nl].mvy = my;
                        local[nl].count = 1;
                        nl++;
                    }
                }
                for (int k = 0; k < nl; k++)
                    if (local[k].count > modal_n) {
                        modal_n = local[k].count;
                        modal_x = local[k].mvx;
                        modal_y = local[k].mvy;
                    }
            }

            printf("frame %3d  type=%c  records=%4d  fwd=%4d bwd=%4d  "
                   "modal=(%d,%d)px x%d  w4=%d w8=%d w16=%d w32=%d w64=%d other=%d\n",
                   nframe, av_get_picture_type_char(frame->pict_type), n, fwd, bwd, modal_x, modal_y, modal_n, wh[0],
                   wh[1], wh[2], wh[3], wh[4], wh[5]);

            if (n > 0)
                n_with_mv++;
            total_records += n;
            nframe++;
            av_frame_unref(frame);
        }
        /* EAGAIN just means "need more packets"; only real errors abort. */
        if (ret < 0 && ret != AVERROR(EAGAIN) && ret != AVERROR_EOF) {
            fprintf(stderr, "receive_frame: %s\n", av_err2str(ret));
            break;
        }
    }

    /* Flush. */
    avcodec_send_packet(ctx, NULL);
    while (avcodec_receive_frame(ctx, frame) == 0) {
        AVFrameSideData* sd = av_frame_get_side_data(frame, AV_FRAME_DATA_MOTION_VECTORS);
        int n = sd ? (int)(sd->size / sizeof(AVMotionVector)) : 0;
        if (n > 0)
            n_with_mv++;
        total_records += n;
        nframe++;
        av_frame_unref(frame);
    }

    printf("\nsummary: %d frames, %d with motion vectors, %lld records\n", nframe, n_with_mv, total_records);

    qsort(g_buckets, g_nbuckets, sizeof(g_buckets[0]), bucket_cmp);
    printf("top forward MVs (pixels):");
    for (int i = 0; i < g_nbuckets && i < (want_hist ? 24 : 6); i++)
        printf("\n  (%4d,%4d) x%d", g_buckets[i].mvx, g_buckets[i].mvy, g_buckets[i].count);
    printf("\n");

    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&ctx);
    avformat_close_input(&fmt);
    return 0;
}
