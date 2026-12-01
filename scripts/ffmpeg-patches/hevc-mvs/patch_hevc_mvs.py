#!/usr/bin/env python3
"""Inject HEVC motion-vector export into an FFmpeg 8.1 source tree.

Idempotent: running twice is a no-op.

The data is already there: FFmpeg's HEVC decoder maintains a complete
per-4x4-unit MV field (HEVCFrame.tab_mvf) because inter prediction needs it, and
intra units are already marked with pred_flag == PF_INTRA. What is missing is
only the export step -- unlike H.264, which reaches ff_print_debug_info2(), the
HEVC decoder never publishes that data through frame side data.

Timing is the whole difficulty. Three natural placements fail:

  * ff_hevc_output_frames() unconditionally: output is reordered by the DPB, so
    by then tab_mvf has gone back to the refstruct pool and may belong to a newer
    frame. Symptom: the first 5-6 frames report zero vectors, and the tab_mvf
    pointers of frame N and N+5 are identical.

  * hevc_frame_start(): runs before the slice is decoded, so the table is zeroed
    or still holds an unrelated frame.

  * Attaching to cur_frame->f right after decoding: hevc_frame_start() queues the
    frame into output_fifo *before* decoding it, and the FIFO holds its own
    reference. Side data added to the source frame afterwards never reaches the
    caller.

So the vectors are snapshotted right after the slice is decoded, and delivered in
whichever of two ways applies:

  1. The frame is already queued: attach to the FIFO's copy of it. The copy is
     identified by data[0] (av_frame_ref() shares plane memory; buf[] pointers
     differ because each reference gets a fresh AVBufferRef). This is the common
     case for low-delay streams.

  2. The frame is not queued yet (the DPB can delay output by several frames,
     which happens with B-frames): keep the snapshot in a small per-POC table on
     HEVCContext and attach it from ff_hevc_output_frames() when the frame is
     finally written out.
"""

import io
import os
import sys

SRC = os.environ.get("FFMPEG_SRC", "/home/hxk/hevc-poc/ffmpeg-8.1")
REFS = os.path.join(SRC, "libavcodec/hevc/refs.c")
HDR = os.path.join(SRC, "libavcodec/hevc/hevcdec.h")
DEC = os.path.join(SRC, "libavcodec/hevc/hevcdec.c")

# ---------------------------------------------------------------- refs.c ----

INCLUDE_OLD = '#include "libavutil/mem.h"\n#include "libavutil/stereo3d.h"'
INCLUDE_NEW = ('#include "libavutil/mem.h"\n'
               '#include "libavutil/motion_vector.h"\n'
               '#include "libavutil/stereo3d.h"')

IMPL = r'''
/**
 * Build the AVMotionVector list for a frame from its decoded MV field.
 *
 * HEVC keeps one MvField per 4x4 unit for prediction; intra units carry
 * pred_flag == PF_INTRA. Emit one record per inter unit and two for a
 * bi-predicted unit, mirroring the H.264 exporter in ff_print_debug_info2():
 * dst_* is the block centre and src_* = dst_* + mv/scale. These vectors come
 * straight from the bitstream, they are not estimated from pixels.
 *
 * Returns NULL when the frame has no exportable vectors (intra picture).
 */
static AVMotionVector *collect_mvs(const HEVCContext *s, const HEVCFrame *frame,
                                   int width, int height, int *out_nb)
{
    const HEVCSPS *sps     = frame->pps ? frame->pps->sps : NULL;
    const MvField *tab_mvf = frame->tab_mvf;
    AVMotionVector *mvs;
    int log2_min_pu, pu_size, pu_w, pu_h, nb = 0;

    *out_nb = 0;
    if (!sps || !tab_mvf)
        return NULL;

    if (width <= 0 || height <= 0) {
        width  = sps->width;
        height = sps->height;
    }

    log2_min_pu = sps->log2_min_pu_size;
    pu_size     = 1 << log2_min_pu;
    pu_w        = sps->min_pu_width;
    pu_h        = sps->min_pu_height;
    if (pu_w <= 0 || pu_h <= 0)
        return NULL;

    /* At most two records per unit: a bi-predicted unit uses both lists. */
    mvs = av_malloc_array((size_t)pu_w * pu_h, 2 * sizeof(*mvs));
    if (!mvs)
        return NULL;

    for (int y = 0; y < pu_h; y++) {
        for (int x = 0; x < pu_w; x++) {
            const MvField *mvf = &tab_mvf[y * pu_w + x];
            const int dst_x    = (x << log2_min_pu) + pu_size / 2;
            const int dst_y    = (y << log2_min_pu) + pu_size / 2;

            if (mvf->pred_flag == PF_INTRA)
                continue;
            /* Drop the CTU padding area outside the visible picture. */
            if (dst_x >= width || dst_y >= height)
                continue;

            for (int dir = 0; dir < 2; dir++) {
                AVMotionVector *mv;

                if (!(mvf->pred_flag & (dir ? PF_L1 : PF_L0)))
                    continue;

                mv               = &mvs[nb++];
                /* Negative source: past reference; positive: future reference.
                 * Keep the reference index so callers can tell ref0 from ref3. */
                mv->source       = dir ? 1 + FFMAX(mvf->ref_idx[1], 0)
                                       : -(1 + FFMAX(mvf->ref_idx[0], 0));
                mv->w            = pu_size;
                mv->h            = pu_size;
                mv->dst_x        = dst_x;
                mv->dst_y        = dst_y;
                mv->motion_x     = mvf->mv[dir].x;
                mv->motion_y     = mvf->mv[dir].y;
                mv->motion_scale = 4; /* HEVC stores motion in quarter-pel */
                mv->src_x        = dst_x + mv->motion_x / mv->motion_scale;
                mv->src_y        = dst_y + mv->motion_y / mv->motion_scale;
                mv->flags        = 0;
            }
        }
    }

    if (!nb) {
        av_free(mvs);
        return NULL;
    }

    *out_nb = nb;
    return mvs;
}

void ff_hevc_export_mvs(const HEVCContext *s, const HEVCFrame *frame,
                        AVFrame *out)
{
    AVFrameSideData *sd;
    AVMotionVector *mvs;
    int nb;

    mvs = collect_mvs(s, frame, out->width, out->height, &nb);
    if (!mvs)
        return;

    av_frame_remove_side_data(out, AV_FRAME_DATA_MOTION_VECTORS);
    sd = av_frame_new_side_data(out, AV_FRAME_DATA_MOTION_VECTORS,
                                nb * sizeof(*mvs));
    if (sd)
        memcpy(sd->data, mvs, nb * sizeof(*mvs));
    else
        av_log(s->avctx, AV_LOG_WARNING,
               "Failed to attach %d motion vectors to frame POC %d\n",
               nb, frame->poc);

    av_free(mvs);
}

/**
 * Locate the export slot for a POC, optionally claiming a free one.
 * A slot is in use while it holds a non-NULL mvs pointer.
 */
static HEVCMvExport *mv_export_slot(HEVCContext *s, int poc, int alloc)
{
    HEVCMvExport *free_slot = NULL;

    for (int i = 0; i < HEVC_MV_EXPORT_SLOTS; i++) {
        if (s->mv_export[i].mvs && s->mv_export[i].poc == poc)
            return &s->mv_export[i];
        if (!s->mv_export[i].mvs && !free_slot)
            free_slot = &s->mv_export[i];
    }

    return alloc ? free_slot : NULL;
}

void ff_hevc_save_mvs(HEVCContext *s, const HEVCFrame *frame)
{
    HEVCMvExport *slot;
    int nb;

    slot = mv_export_slot(s, frame->poc, 1);
    if (!slot) {
        av_log(s->avctx, AV_LOG_WARNING,
               "Motion vector table is full, dropping frame POC %d\n",
               frame->poc);
        return;
    }

    av_freep(&slot->mvs);
    slot->nb  = 0;
    slot->poc = frame->poc;

    slot->mvs = collect_mvs(s, frame,
                            frame->f ? frame->f->width  : 0,
                            frame->f ? frame->f->height : 0, &nb);
    slot->nb  = nb;
    if (!slot->mvs)
        slot->poc = 0; /* intra-only picture, leave the slot free */
}

void ff_hevc_attach_mvs(HEVCContext *s, int poc, AVFrame *out)
{
    HEVCMvExport *slot = mv_export_slot(s, poc, 0);
    AVFrameSideData *sd;

    if (!slot || !slot->mvs || slot->nb <= 0)
        return;

    av_frame_remove_side_data(out, AV_FRAME_DATA_MOTION_VECTORS);
    sd = av_frame_new_side_data(out, AV_FRAME_DATA_MOTION_VECTORS,
                                slot->nb * sizeof(AVMotionVector));
    if (sd)
        memcpy(sd->data, slot->mvs, slot->nb * sizeof(AVMotionVector));
    else
        av_log(s->avctx, AV_LOG_WARNING,
               "Failed to attach %d motion vectors to frame POC %d\n",
               slot->nb, poc);

    av_freep(&slot->mvs);
    slot->nb  = 0;
    slot->poc = 0;
}

void ff_hevc_clear_mv_export(HEVCContext *s)
{
    for (int i = 0; i < HEVC_MV_EXPORT_SLOTS; i++) {
        av_freep(&s->mv_export[i].mvs);
        s->mv_export[i].nb  = 0;
        s->mv_export[i].poc = 0;
    }
}

'''

ANCHOR_IMPL = 'int ff_hevc_output_frames(HEVCContext *s,'

OUT_OLD = '''            if (output) {
                if (frame->flags & HEVC_FRAME_FLAG_CORRUPT)'''

OUT_NEW = '''            if (output) {
                if (s->avctx->export_side_data & AV_CODEC_EXPORT_DATA_MVS)
                    ff_hevc_attach_mvs(s, frame->poc, f);
                if (frame->flags & HEVC_FRAME_FLAG_CORRUPT)'''

# ------------------------------------------------------------- hevcdec.h ----

HDR_INC_OLD = ('#include "libavutil/buffer.h"\n'
               '#include "libavutil/mem_internal.h"')
HDR_INC_NEW = ('#include "libavutil/buffer.h"\n'
               '#include "libavutil/mem_internal.h"\n'
               '#include "libavutil/motion_vector.h"')

HDR_TYPE = '''/**
 * One picture's motion vectors, held outside the DPB.
 *
 * tab_mvf belongs to the decoder's refstruct pool and is recycled as soon as a
 * frame stops being referenced, which happens before the frame is output once
 * the DPB reorders (B-frames). A copy keyed by POC decouples the export from
 * that lifetime.
 */
#define HEVC_MV_EXPORT_SLOTS 32

typedef struct HEVCMvExport {
    int poc;
    int nb;
    AVMotionVector *mvs;
} HEVCMvExport;

'''

ANCHOR_TYPE = 'typedef struct HEVCContext {'

HDR_FIELD_OLD = '''    AVBufferRef *rpu_buf;       ///< 0 or 1 Dolby Vision RPUs.
    DOVIContext dovi_ctx;       ///< Dolby Vision decoding context
} HEVCContext;'''

HDR_FIELD_NEW = '''    AVBufferRef *rpu_buf;       ///< 0 or 1 Dolby Vision RPUs.
    DOVIContext dovi_ctx;       ///< Dolby Vision decoding context

    /** Per-POC motion vectors kept outside the DPB; see HEVCMvExport. */
    HEVCMvExport mv_export[HEVC_MV_EXPORT_SLOTS];
} HEVCContext;'''

HDR_DECL = '''/**
 * Attach the frame's decoded motion vectors to out as
 * AV_FRAME_DATA_MOTION_VECTORS. Call only while tab_mvf still belongs to frame.
 */
void ff_hevc_export_mvs(const HEVCContext *s, const HEVCFrame *frame, AVFrame *out);

void ff_hevc_save_mvs(HEVCContext *s, const HEVCFrame *frame);
void ff_hevc_attach_mvs(HEVCContext *s, int poc, AVFrame *out);
void ff_hevc_clear_mv_export(HEVCContext *s);

'''

ANCHOR_DECL = 'int ff_hevc_output_frames(HEVCContext *s,'

# ------------------------------------------------------------- hevcdec.c ----

CALL_OLD = '''    if (s->avctx->active_thread_type == FF_THREAD_SLICE  &&
        s->sh.num_entry_point_offsets > 0                &&
        pps->num_tile_rows == 1 && pps->num_tile_columns == 1)
        return hls_slice_data_wpp(s, nal);

    return hls_decode_entry(s, gb);
}'''

CALL_NEW = '''    if (s->avctx->active_thread_type == FF_THREAD_SLICE  &&
        s->sh.num_entry_point_offsets > 0                &&
        pps->num_tile_rows == 1 && pps->num_tile_columns == 1)
        ret = hls_slice_data_wpp(s, nal);
    else
        ret = hls_decode_entry(s, gb);

    /* The slice data has just been decoded, so tab_mvf holds this frame's real
     * vectors. Two delivery paths, see the note in ff_hevc_save_mvs():
     *   - already queued in output_fifo (low-delay): attach to the queue's copy,
     *     found by data[0], which av_frame_ref() keeps pointing at the same
     *     plane memory (buf[] would not match: each reference gets a fresh
     *     AVBufferRef);
     *   - not queued yet (B-frame reordering delays output): snapshot it and let
     *     ff_hevc_output_frames() attach when the frame finally comes out. */
    if (ret >= 0 && s->cur_frame && s->cur_frame->f && s->cur_frame->f->data[0] &&
        (s->avctx->export_side_data & AV_CODEC_EXPORT_DATA_MVS)) {
        const size_t nb_out = av_container_fifo_can_read(s->output_fifo);
        int attached = 0;

        for (size_t i = 0; i < nb_out; i++) {
            AVFrame *out = NULL;

            if (av_container_fifo_peek(s->output_fifo, (void **)&out, i) < 0 || !out)
                continue;
            if (out->data[0] != s->cur_frame->f->data[0])
                continue;

            ff_hevc_export_mvs(s, s->cur_frame, out);
            attached = 1;
            break;
        }

        if (!attached)
            ff_hevc_save_mvs(s, s->cur_frame);
    }

    return ret;
}'''

FREE_OLD = '''    ff_dovi_ctx_unref(&s->dovi_ctx);'''

FREE_NEW = '''    ff_dovi_ctx_unref(&s->dovi_ctx);

    ff_hevc_clear_mv_export(s);'''


def patch(path, edits, marker):
    if not os.path.exists(path):
        sys.exit("source file not found: %s" % path)
    src = io.open(path, encoding="utf-8").read()
    if marker in src:
        print("  already patched: %s" % os.path.basename(path))
        return
    for name, old, new in edits:
        n = src.count(old)
        if n != 1:
            sys.exit("%s: anchor %r matched %d times, refusing to patch"
                     % (os.path.basename(path), name, n))
        src = src.replace(old, new)
    io.open(path, "w", encoding="utf-8", newline="\n").write(src)
    print("  patched: %s" % os.path.basename(path))


def main():
    for p in (REFS, HDR, DEC):
        if not os.path.exists(p):
            sys.exit("source tree not found: %s" % p)

    patch(REFS, [
        ("include", INCLUDE_OLD, INCLUDE_NEW),
        ("implementation", ANCHOR_IMPL, IMPL + ANCHOR_IMPL),
        ("output call", OUT_OLD, OUT_NEW),
    ], "ff_hevc_export_mvs")

    patch(HDR, [
        ("include", HDR_INC_OLD, HDR_INC_NEW),
        ("type", ANCHOR_TYPE, HDR_TYPE + ANCHOR_TYPE),
        ("context field", HDR_FIELD_OLD, HDR_FIELD_NEW),
        ("declarations", ANCHOR_DECL, HDR_DECL + ANCHOR_DECL),
    ], "HEVCMvExport")

    patch(DEC, [
        ("save call", CALL_OLD, CALL_NEW),
        ("free call", FREE_OLD, FREE_NEW),
    ], "ff_hevc_save_mvs")

    print("done")


if __name__ == "__main__":
    main()
