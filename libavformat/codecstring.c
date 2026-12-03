/*
 * Copyright (c) 2014 Martin Storsjo
 * Copyright (c) 2018 Akamai Technologies, Inc.
 *
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include "libavutil/avstring.h"
#include "libavutil/bprint.h"
#include "libavutil/dovi_meta.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "libavutil/rational.h"

#include "av1.h"
#include "avc.h"
#include "avformat.h"
#include "internal.h"
#include "lcevc.h"
#include "nal.h"
#include "vpcc.h"

static const struct codec_string {
    enum AVCodecID id;
    char str[8];
} codecs[] = {
    { AV_CODEC_ID_VP8, "vp8" },
    { AV_CODEC_ID_VP9, "vp9" },
    { AV_CODEC_ID_VORBIS, "vorbis" },
    { AV_CODEC_ID_OPUS, "opus" },
    { AV_CODEC_ID_FLAC, "flac" },
    { AV_CODEC_ID_NONE }
};

static void set_vp9_codec_str(void *logctx, const AVCodecParameters *par,
                              const AVRational *frame_rate, AVBPrint *out)
{
    VPCC vpcc;
    int ret = ff_isom_get_vpcc_features(logctx, par, NULL, 0, frame_rate, &vpcc);
    if (ret == 0) {
        av_bprintf(out, "vp09.%02d.%02d.%02d",
                   vpcc.profile, vpcc.level, vpcc.bitdepth);
    } else {
        // Default to just vp9 in case of error while finding out profile or level
        if (logctx)
            av_log(logctx, AV_LOG_WARNING, "Could not find VP9 profile and/or level\n");
        av_bprintf(out, "vp9");
    }
}

/**
 * The header byte of the first NAL unit in Annex B data whose header byte,
 * masked, is the one sought, with at least min_size bytes past it; NULL when
 * there is none. Parameter sets need not come first: an access unit
 * delimiter or an SEI may precede them.
 */
static const uint8_t *find_annexb_nal(const uint8_t *data, int size,
                                      uint8_t mask, uint8_t type, int min_size)
{
    const uint8_t *end = data + size;
    const uint8_t *nal = ff_nal_find_startcode(data, end);

    for (;;) {
        /* past the zeros and the one of the start code */
        while (nal < end && !*(nal++));
        if (nal == end)
            return NULL;
        if ((*nal & mask) == type && end - nal > min_size)
            return nal;
        nal = ff_nal_find_startcode(nal, end);
    }
}

/**
 * From the twelve bytes of a profile_tier_level, laid out alike in hvcC and
 * in an SPS: profile space, tier and profile, compatibility flags, constraint
 * flags, level.
 */
static void set_hevc_codec_str(AVBPrint *out, uint32_t tag, const uint8_t *ptl)
{
    uint32_t flags = AV_RB32(ptl + 1), reversed = 0;
    int space = ptl[0] >> 6, last = 10, i;

    for (i = 0; i < 32; i++)
        if (flags & (1U << i))
            reversed |= 1U << (31 - i);
    av_bprintf(out, "%s.", av_fourcc2str(tag));
    if (space)
        av_bprint_chars(out, 'A' + space - 1, 1);
    av_bprintf(out, "%d.%x.%c%d", ptl[0] & 0x1f, reversed,
               ptl[0] & 0x20 ? 'H' : 'L', ptl[11]);
    /* trailing zero bytes of the constraint flags are left out */
    while (last >= 5 && !ptl[last])
        last--;
    for (i = 5; i <= last; i++)
        av_bprintf(out, ".%02X", ptl[i]);
}

int ff_make_codec_str(void *logctx, const AVCodecParameters *par,
                      const AVRational *frame_rate, struct AVBPrint *out)
{
    int i;

    // common Webm codecs are not part of RFC 6381
    for (i = 0; codecs[i].id != AV_CODEC_ID_NONE; i++)
        if (codecs[i].id == par->codec_id) {
            if (codecs[i].id == AV_CODEC_ID_VP9) {
                set_vp9_codec_str(logctx, par, frame_rate, out);
            } else {
                av_bprintf(out, "%s", codecs[i].str);
            }
            return 0;
        }

    if (par->codec_id == AV_CODEC_ID_H264) {
        // RFC 6381
        const uint8_t *data = par->extradata;
        const uint8_t *sps = NULL, *nal;
        const char *tag = par->codec_tag == MKTAG('a','v','c','3') ? "avc3" : "avc1";

        if (data && par->extradata_size >= 4 && data[0] == 0x01)  /* avcC */
            sps = &data[1];
        else if (data && (nal = find_annexb_nal(data, par->extradata_size, 0x1f, 7, 3)))
            sps = nal + 1;
        if (sps) {
            av_bprintf(out, "%s.%02x%02x%02x", tag, sps[0], sps[1], sps[2]);
        } else if (par->profile != AV_PROFILE_UNKNOWN && par->level != AV_LEVEL_UNKNOWN) {
            /* No SPS before the first packet, as in some MPEG-TS: the
             * constraint flags are known only as the profile carries them. */
            av_bprintf(out, "%s.%02x%02x%02x", tag, par->profile & 0xff,
                       (par->profile & AV_PROFILE_H264_CONSTRAINED ? 0x40 : 0) |
                       (par->profile & AV_PROFILE_H264_INTRA ? 0x10 : 0),
                       par->level & 0xff);
        } else {
            return AVERROR(EINVAL);
        }
    } else if (par->codec_id == AV_CODEC_ID_HEVC) {
        // ISO/IEC 14496-15, Annex E
        const uint8_t *data = par->extradata;
        const AVPacketSideData *dovi_side = av_packet_side_data_get(par->coded_side_data,
                                                                    par->nb_coded_side_data,
                                                                    AV_PKT_DATA_DOVI_CONF);
        uint32_t tag = par->codec_tag == MKTAG('h','v','c','1') ?
                       MKTAG('h','v','c','1') : MKTAG('h','e','v','1');

        /* The sample entry the mov muxer writes, which the string names:
         * hev1 unless the stream is tagged otherwise. */
        if ((par->codec_tag == MKTAG('d','v','h','1') ||
             par->codec_tag == MKTAG('d','v','h','e')) && dovi_side) {
            const AVDOVIDecoderConfigurationRecord *dovi =
                (const AVDOVIDecoderConfigurationRecord *)dovi_side->data;
            av_bprintf(out, "%s.%02d.%02d", av_fourcc2str(par->codec_tag),
                       dovi->dv_profile, dovi->dv_level);
            return 0;
        }

        if (data && par->extradata_size >= 13 && data[0] == 1) {
            /* hvcC, as Matroska and MP4 carry it */
            set_hevc_codec_str(out, tag, &data[1]);
        } else if (data) {
            /* Annex B, as MPEG-TS carries it: the SPS follows the VPS */
            const uint8_t *nal = find_annexb_nal(data, par->extradata_size, 0x7e, 33 << 1, 14);
            const uint8_t *end = data + par->extradata_size;
            uint8_t *rbsp;
            int rbsp_size;

            if (!nal)
                goto from_parameters;
            rbsp = ff_nal_unit_extract_rbsp(nal + 2, end - nal - 2, &rbsp_size, 0);
            if (!rbsp)
                return AVERROR(ENOMEM);
            if (rbsp_size < 13) {
                av_freep(&rbsp);
                goto from_parameters;
            }
            /* past sps_video_parameter_set_id, sps_max_sub_layers_minus1 and
             * sps_temporal_id_nesting_flag, profile_tier_level as in hvcC */
            set_hevc_codec_str(out, tag, &rbsp[1]);
            av_freep(&rbsp);
        } else {
            goto from_parameters;
        }
        return 0;

from_parameters:
        /* No parameter set before the first packet: the main tier, the
         * profile compatible with itself alone, no constraint flag known. */
        if (par->profile == AV_PROFILE_UNKNOWN || par->level == AV_LEVEL_UNKNOWN ||
            par->profile < 1 || par->profile > 31)
            return AVERROR(EINVAL);
        av_bprintf(out, "%s.%d.%x.L%d", av_fourcc2str(tag), par->profile,
                   1U << par->profile, par->level);
    } else if (par->codec_id == AV_CODEC_ID_LCEVC) {
        LCEVCDecoderConfigurationRecord lvcc;
        int err;
        if (!par->extradata_size)
            return AVERROR(EINVAL);
        if ((err = ff_lcvec_parse_config_record(&lvcc, par->extradata, par->extradata_size, logctx)) < 0)
            return err;
        av_bprintf(out, "lvc1.vprf%u.vlev%u", lvcc.profile_idc, lvcc.level_idc);
    } else if (par->codec_id == AV_CODEC_ID_AV1) {
        // https://aomediacodec.github.io/av1-isobmff/#codecsparam
        AV1SequenceParameters seq;
        int err;
        if (!par->extradata_size)
            return AVERROR(EINVAL);
        if ((err = ff_av1_parse_seq_header(&seq, par->extradata, par->extradata_size)) < 0)
            return err;

        av_bprintf(out, "av01.%01u.%02u%s.%02u",
                    seq.profile, seq.level, seq.tier ? "H" : "M", seq.bitdepth);
        if (seq.color_description_present_flag)
            av_bprintf(out, ".%01u.%01u%01u%01u.%02u.%02u.%02u.%01u",
                       seq.monochrome,
                       seq.chroma_subsampling_x, seq.chroma_subsampling_y, seq.chroma_sample_position,
                       seq.color_primaries, seq.transfer_characteristics, seq.matrix_coefficients,
                       seq.color_range);
    } else if (par->codec_id == AV_CODEC_ID_MPEG4) {
        // RFC 6381
        av_bprintf(out, "mp4v.20");
        // Unimplemented, should output ProfileLevelIndication as a decimal number
        if (logctx)
            av_log(logctx, AV_LOG_WARNING, "Incomplete RFC 6381 codec string for mp4v\n");
    } else if (par->codec_id == AV_CODEC_ID_MP2) {
        av_bprintf(out, "mp4a.40.33");
    } else if (par->codec_id == AV_CODEC_ID_MP3) {
        av_bprintf(out, "mp4a.40.34");
    } else if (par->codec_id == AV_CODEC_ID_AAC) {
        // RFC 6381
        int aot = 2;
        if (par->extradata_size >= 2) {
            aot = par->extradata[0] >> 3;
            if (aot == 31)
                aot = ((AV_RB16(par->extradata) >> 5) & 0x3f) + 32;
        } else if (par->profile != AV_PROFILE_UNKNOWN)
            aot = par->profile + 1;
        av_bprintf(out, "mp4a.40.%d", aot);
    } else if (par->codec_id == AV_CODEC_ID_AC3) {
        av_bprintf(out, "ac-3");
    } else if (par->codec_id == AV_CODEC_ID_EAC3) {
        av_bprintf(out, "ec-3");
    } else {
        return AVERROR(EINVAL);
    }
    return 0;
}

int av_mime_codec_str(const AVCodecParameters *par,
                      AVRational frame_rate, struct AVBPrint *out)
{
    return ff_make_codec_str(NULL, par, &frame_rate, out);
}
