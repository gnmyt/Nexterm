#include "encoder.h"
#include "convert.h"
#include "log.h"

#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_enc_h264.h>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define QP_MIN 18
#define QP_MAX 44
#define QP_START 28
#define QP_KEY_OFFSET (-2)
#define SLICE_TYPE_P 0
#define SLICE_TYPE_I 2

#define REFINE_QP 20
#define REFINE_STEP 6
#define REFINE_BUDGET_SECONDS 0.25

typedef struct {
    nx_encoder base;
    nx_encoder_config config;
    int drm_fd;
    VADisplay display;
    VAConfigID va_config;
    VAContextID context;
    VASurfaceID input, recon[2];
    VABufferID coded;
    int width, height;
    int coded_width, coded_height;
    int level;

    uint8_t* nv12;
    int nv12_stride;

    int ref;
    unsigned frame_num, idr_id;
    bool have_ref;
    bool odd;

    int bitrate;
    int qp;
    double debt;
    int coded_qp;
    bool refine_done;

    uint8_t* out;
    size_t out_cap;
} va_encoder;

static const char* const RENDER_NODES[] = { "/dev/dri/renderD128", "/dev/dri/renderD129", "/dev/dri/renderD130" };

static void quiet(void* user, const char* message) {
    (void) user;
    (void) message;
}

static bool pick_config(va_encoder* e) {
    VAConfigAttrib attribs[3] = { { .type = VAConfigAttribRTFormat }, { .type = VAConfigAttribRateControl },
                                  { .type = VAConfigAttribEncPackedHeaders } };
    if (vaGetConfigAttributes(e->display, VAProfileH264ConstrainedBaseline, VAEntrypointEncSlice, attribs, 3) != VA_STATUS_SUCCESS)
        return false;
    if (!(attribs[0].value & VA_RT_FORMAT_YUV420) || attribs[1].value == VA_ATTRIB_NOT_SUPPORTED
            || !(attribs[1].value & VA_RC_CQP))
        return false;

    const unsigned wanted = VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_SLICE;
    if (attribs[2].value == VA_ATTRIB_NOT_SUPPORTED || (attribs[2].value & wanted) != wanted) return false;

    attribs[0].value = VA_RT_FORMAT_YUV420;
    attribs[1].value = VA_RC_CQP;
    attribs[2].value = wanted;
    return vaCreateConfig(e->display, VAProfileH264ConstrainedBaseline, VAEntrypointEncSlice, attribs, 3,
                          &e->va_config) == VA_STATUS_SUCCESS;
}

static bool open_display(va_encoder* e) {
    const char* forced = getenv("NEXTERM_VAAPI_DEVICE");
    for (size_t i = 0; i < sizeof(RENDER_NODES) / sizeof(*RENDER_NODES); i++) {
        const char* path = forced && *forced ? forced : RENDER_NODES[i];
        e->drm_fd = open(path, O_RDWR | O_CLOEXEC);
        if (e->drm_fd >= 0) {
            int major, minor;
            e->display = vaGetDisplayDRM(e->drm_fd);
            if (e->display) {
                vaSetInfoCallback(e->display, quiet, NULL);
                vaSetErrorCallback(e->display, quiet, NULL);
                if (vaInitialize(e->display, &major, &minor) == VA_STATUS_SUCCESS) {
                    if (pick_config(e)) return true;
                    vaTerminate(e->display);
                }
            }
            close(e->drm_fd);
        }
        e->display = NULL;
        e->drm_fd = -1;
        if (forced && *forced) break;
    }
    return false;
}

static void va_close(nx_encoder* base) {
    va_encoder* e = (va_encoder*) base;
    if (e->display) {
        if (e->coded != VA_INVALID_ID) vaDestroyBuffer(e->display, e->coded);
        if (e->context != VA_INVALID_ID) vaDestroyContext(e->display, e->context);
        if (e->input != VA_INVALID_SURFACE) vaDestroySurfaces(e->display, &e->input, 1);
        if (e->recon[0] != VA_INVALID_SURFACE) vaDestroySurfaces(e->display, e->recon, 2);
        if (e->va_config != VA_INVALID_ID) vaDestroyConfig(e->display, e->va_config);
        vaTerminate(e->display);
    }
    if (e->drm_fd >= 0) close(e->drm_fd);
    free(e->nv12);
    free(e->out);
    free(e);
}

static void va_upload(nx_encoder* base, const uint8_t* bgra, const int stride, const nx_damage* dirty) {
    const va_encoder* e = (va_encoder*) base;
    nx_convert_nv12(bgra, stride, dirty, e->nv12, e->nv12_stride,
                    e->nv12 + (size_t) e->nv12_stride * e->coded_height, e->nv12_stride);
}

static bool push_copy(const va_encoder* e) {
    VAImage image;
    uint8_t* data = NULL;
    VAImageFormat format = { .fourcc = VA_FOURCC_NV12, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 12 };
    if (vaCreateImage(e->display, &format, e->coded_width, e->coded_height, &image) != VA_STATUS_SUCCESS) return false;

    bool ok = vaMapBuffer(e->display, image.buf, (void**) &data) == VA_STATUS_SUCCESS;
    if (ok) {
        for (int y = 0; y < e->coded_height; y++)
            memcpy(data + image.offsets[0] + (size_t) y * image.pitches[0], e->nv12 + (size_t) y * e->nv12_stride,
                   (size_t) e->coded_width);
        const uint8_t* uv = e->nv12 + (size_t) e->nv12_stride * e->coded_height;
        for (int y = 0; y < e->coded_height / 2; y++)
            memcpy(data + image.offsets[1] + (size_t) y * image.pitches[1], uv + (size_t) y * e->nv12_stride,
                   (size_t) e->coded_width);
        vaUnmapBuffer(e->display, image.buf);
        ok = vaPutImage(e->display, e->input, image.image_id, 0, 0, (unsigned) e->coded_width, (unsigned) e->coded_height,
                        0, 0, (unsigned) e->coded_width, (unsigned) e->coded_height) == VA_STATUS_SUCCESS;
    }
    vaDestroyImage(e->display, image.image_id);
    return ok;
}

static bool prepare_input(va_encoder* e) {
    e->nv12_stride = e->coded_width;
    e->nv12 = malloc((size_t) e->nv12_stride * e->coded_height * 3 / 2);
    if (!e->nv12) return false;
    memset(e->nv12, 16, (size_t) e->nv12_stride * e->coded_height);
    memset(e->nv12 + (size_t) e->nv12_stride * e->coded_height, 128, (size_t) e->nv12_stride * e->coded_height / 2);
    return true;
}

static bool render(const va_encoder* e, const VABufferType type, const size_t size, void* data) {
    VABufferID buffer;
    if (vaCreateBuffer(e->display, e->context, type, (unsigned) size, 1, data, &buffer) != VA_STATUS_SUCCESS) return false;
    const bool ok = vaRenderPicture(e->display, e->context, &buffer, 1) == VA_STATUS_SUCCESS;
    vaDestroyBuffer(e->display, buffer);
    return ok;
}

typedef struct {
    uint8_t data[256];
    size_t bits;
} bitwriter;

static void put_bits(bitwriter* w, const unsigned value, const int count) {
    for (int i = count - 1; i >= 0; i--, w->bits++) {
        if (w->bits / 8 >= sizeof(w->data)) return;
        if ((value >> i) & 1) w->data[w->bits / 8] |= (uint8_t) (0x80 >> (w->bits % 8));
    }
}

static void put_ue(bitwriter* w, const unsigned value) {
    int length = 0;
    for (unsigned v = value + 1; v > 1; v >>= 1) length++;
    put_bits(w, 0, length);
    put_bits(w, value + 1, length + 1);
}

static void put_se(bitwriter* w, const int value) {
    put_ue(w, value > 0 ? (unsigned) value * 2 - 1 : (unsigned) -value * 2);
}

static size_t finish_nal(bitwriter* w, const uint8_t header, const bool complete, uint8_t* out) {
    if (complete) put_bits(w, 1, 1);
    size_t bytes = (w->bits + 7) / 8, n = 0, inserted = 0;
    int zeros = 0;
    out[n++] = 0; out[n++] = 0; out[n++] = 0; out[n++] = 1;
    out[n++] = header;
    for (size_t i = 0; i < bytes; i++) {
        if (zeros >= 2 && w->data[i] <= 3) {
            out[n++] = 3;
            inserted++;
            zeros = 0;
        }
        out[n++] = w->data[i];
        zeros = w->data[i] == 0 ? zeros + 1 : 0;
    }
    return complete ? n * 8 : (5 + inserted) * 8 + w->bits;
}

static size_t write_sps(const va_encoder* e, uint8_t* out) {
    bitwriter w = { 0 };
    put_bits(&w, 66, 8);
    put_bits(&w, 0xe0, 8);
    put_bits(&w, (unsigned) e->level, 8);
    put_ue(&w, 0);
    put_ue(&w, 12);
    put_ue(&w, 2);
    put_ue(&w, 1);
    put_bits(&w, 0, 1);
    put_ue(&w, (unsigned) e->coded_width / 16 - 1);
    put_ue(&w, (unsigned) e->coded_height / 16 - 1);
    put_bits(&w, 1, 1);
    put_bits(&w, 1, 1);
    const bool crop = e->coded_width != e->width || e->coded_height != e->height;
    put_bits(&w, crop, 1);
    if (crop) {
        put_ue(&w, 0);
        put_ue(&w, (unsigned) (e->coded_width - e->width) / 2);
        put_ue(&w, 0);
        put_ue(&w, (unsigned) (e->coded_height - e->height) / 2);
    }

    put_bits(&w, 1, 1);
    put_bits(&w, 0, 1);
    put_bits(&w, 0, 1);
    put_bits(&w, 1, 1);
    put_bits(&w, 5, 3);
    put_bits(&w, 0, 1);
    put_bits(&w, 1, 1);
    put_bits(&w, 1, 8);
    put_bits(&w, 13, 8);
    put_bits(&w, 6, 8);
    put_bits(&w, 0, 1);
    put_bits(&w, 1, 1);
    put_bits(&w, 0, 16); put_bits(&w, 1, 16);
    put_bits(&w, 0, 16); put_bits(&w, (unsigned) e->config.fps * 2, 16);
    put_bits(&w, 0, 1);
    put_bits(&w, 0, 1);
    put_bits(&w, 0, 1);
    put_bits(&w, 0, 1);
    put_bits(&w, 1, 1);
    put_bits(&w, 1, 1);
    put_ue(&w, 0);
    put_ue(&w, 0);
    put_ue(&w, 16);
    put_ue(&w, 16);
    put_ue(&w, 0);
    put_ue(&w, 1);
    return finish_nal(&w, 0x67, true, out) / 8;
}

static size_t write_pps(uint8_t* out) {
    bitwriter w = { 0 };
    put_ue(&w, 0);
    put_ue(&w, 0);
    put_bits(&w, 0, 1);
    put_bits(&w, 0, 1);
    put_ue(&w, 0);
    put_ue(&w, 0);
    put_ue(&w, 0);
    put_bits(&w, 0, 1);
    put_bits(&w, 0, 2);
    put_se(&w, 0);
    put_se(&w, 0);
    put_se(&w, 0);
    put_bits(&w, 1, 1);
    put_bits(&w, 0, 1);
    put_bits(&w, 0, 1);
    return finish_nal(&w, 0x68, true, out) / 8;
}

static size_t write_slice_header(const va_encoder* e, const bool key, const bool reference, const int qp, uint8_t* out) {
    bitwriter w = { 0 };
    put_ue(&w, 0);
    put_ue(&w, key ? SLICE_TYPE_I : SLICE_TYPE_P);
    put_ue(&w, 0);
    put_bits(&w, e->frame_num & 0xffff, 16);
    if (key) put_ue(&w, e->idr_id & 0xffff);
    if (!key) {
        put_bits(&w, 0, 1);
        put_bits(&w, 0, 1);
    }
    if (key) {
        put_bits(&w, 0, 1);
        put_bits(&w, 0, 1);
    } else if (reference) {
        put_bits(&w, 0, 1);
    }
    put_se(&w, qp - 26);
    put_ue(&w, 0);
    put_se(&w, 0);
    put_se(&w, 0);
    return finish_nal(&w, key ? 0x65 : reference ? 0x41 : 0x01, false, out);
}

static bool render_packed(va_encoder* e, const unsigned type, uint8_t* data, const size_t bits) {
    VAEncPackedHeaderParameterBuffer header = { .type = type, .bit_length = (uint32_t) bits, .has_emulation_bytes = 1 };
    return render(e, VAEncPackedHeaderParameterBufferType, sizeof(header), &header)
        && render(e, VAEncPackedHeaderDataBufferType, (bits + 7) / 8, data);
}

static bool render_parameter_sets(va_encoder* e) {
    uint8_t sets[400];
    size_t size = write_sps(e, sets);
    size += write_pps(sets + size);
    return render_packed(e, VAEncPackedHeaderSequence, sets, size * 8);
}

static bool render_sequence(va_encoder* e) {
    VAEncSequenceParameterBufferH264 seq;
    memset(&seq, 0, sizeof(seq));
    seq.level_idc = (uint8_t) e->level;
    seq.intra_period = 1u << 30;
    seq.intra_idr_period = 1u << 30;
    seq.ip_period = 1;
    seq.max_num_ref_frames = 1;
    seq.picture_width_in_mbs = (uint16_t) (e->coded_width / 16);
    seq.picture_height_in_mbs = (uint16_t) (e->coded_height / 16);
    seq.seq_fields.bits.chroma_format_idc = 1;
    seq.seq_fields.bits.frame_mbs_only_flag = 1;
    seq.seq_fields.bits.direct_8x8_inference_flag = 1;
    seq.seq_fields.bits.log2_max_frame_num_minus4 = 12;
    seq.seq_fields.bits.pic_order_cnt_type = 2;
    seq.time_scale = (uint32_t) e->config.fps * 2;
    seq.num_units_in_tick = 1;
    seq.vui_parameters_present_flag = 1;
    seq.vui_fields.bits.timing_info_present_flag = 1;
    seq.vui_fields.bits.bitstream_restriction_flag = 1;
    seq.vui_fields.bits.motion_vectors_over_pic_boundaries_flag = 1;
    seq.vui_fields.bits.log2_max_mv_length_horizontal = 16;
    seq.vui_fields.bits.log2_max_mv_length_vertical = 16;
    if (e->coded_width != e->width || e->coded_height != e->height) {
        seq.frame_cropping_flag = 1;
        seq.frame_crop_right_offset = (uint32_t) (e->coded_width - e->width) / 2;
        seq.frame_crop_bottom_offset = (uint32_t) (e->coded_height - e->height) / 2;
    }
    return render(e, VAEncSequenceParameterBufferType, sizeof(seq), &seq);
}

static void set_picture(VAPictureH264* pic, const VASurfaceID surface, const unsigned frame_num, const int poc, const bool reference) {
    memset(pic, 0, sizeof(*pic));
    pic->picture_id = surface;
    pic->frame_idx = frame_num;
    pic->TopFieldOrderCnt = poc;
    pic->BottomFieldOrderCnt = poc;
    pic->flags = reference ? VA_PICTURE_H264_SHORT_TERM_REFERENCE : 0;
}

static void invalidate(VAPictureH264* pics, const int count) {
    for (int i = 0; i < count; i++) {
        memset(&pics[i], 0, sizeof(pics[i]));
        pics[i].picture_id = VA_INVALID_SURFACE;
        pics[i].flags = VA_PICTURE_H264_INVALID;
    }
}

static int collect(va_encoder* e, nx_packet* out) {
    VACodedBufferSegment* segment = NULL;
    if (vaMapBuffer(e->display, e->coded, (void**) &segment) != VA_STATUS_SUCCESS) return -1;

    size_t total = 0;
    for (const VACodedBufferSegment* s = segment; s; s = s->next) total += s->size;
    if (total > e->out_cap) {
        uint8_t* grown = realloc(e->out, total + total / 2);
        if (!grown) {
            vaUnmapBuffer(e->display, e->coded);
            return -1;
        }
        e->out = grown;
        e->out_cap = total + total / 2;
    }

    size_t offset = 0;
    for (const VACodedBufferSegment* s = segment; s; s = s->next) {
        memcpy(e->out + offset, s->buf, s->size);
        offset += s->size;
    }
    vaUnmapBuffer(e->display, e->coded);

    out->data = e->out;
    out->size = total;
    return 0;
}

static int next_qp(va_encoder* e, const bool key) {
    const double per_frame = (double) e->bitrate / 8.0 / e->config.fps;
    if (e->debt > per_frame * 4) e->qp += e->debt > per_frame * 12 ? 3 : 1;
    else if (e->debt < per_frame) e->qp -= 1;
    if (e->qp < QP_MIN) e->qp = QP_MIN;
    if (e->qp > QP_MAX) e->qp = QP_MAX;
    const int qp = e->qp + (key ? QP_KEY_OFFSET : 0);
    return qp < QP_MIN ? QP_MIN : qp;
}

static void account(va_encoder* e, const size_t bytes) {
    const double per_frame = (double) e->bitrate / 8.0 / e->config.fps;
    e->debt += (double) bytes - per_frame;
    if (e->debt < 0) e->debt = 0;
    if (e->debt > per_frame * e->config.fps) e->debt = per_frame * e->config.fps;
}

static int va_encode(nx_encoder* base, unsigned flags, nx_packet* out) {
    va_encoder* e = (va_encoder*) base;
    memset(out, 0, sizeof(*out));

    bool key = (flags & NX_ENCODE_KEY) || !e->have_ref;
    bool refine = (flags & NX_ENCODE_REFINE) && !key;
    bool droppable = !key && !refine && e->config.temporal_layers > 1 && e->odd;

    int qp;
    if (refine) {
        qp = e->coded_qp - REFINE_STEP < REFINE_QP ? REFINE_QP : e->coded_qp - REFINE_STEP;
        if (e->refine_done || qp >= e->coded_qp) return 0;
    } else {
        qp = next_qp(e, key);
        e->refine_done = false;
    }

    if (key) {
        e->frame_num = 0;
        e->idr_id++;
    }
    int current = e->have_ref ? 1 - e->ref : 0;
    int poc = (int) e->frame_num * 2 - (droppable ? 1 : 0);

    if (!push_copy(e)) return -1;
    if (vaBeginPicture(e->display, e->context, e->input) != VA_STATUS_SUCCESS) return -1;

    bool ok = !key || render_sequence(e);

    VAEncPictureParameterBufferH264 pic;
    memset(&pic, 0, sizeof(pic));
    set_picture(&pic.CurrPic, e->recon[current], e->frame_num, poc, !droppable);
    invalidate(pic.ReferenceFrames, 16);
    if (!key) set_picture(&pic.ReferenceFrames[0], e->recon[e->ref], (e->frame_num - 1) & 0xffff, 0, true);
    pic.coded_buf = e->coded;
    pic.frame_num = (uint16_t) e->frame_num;
    pic.pic_init_qp = 26;
    pic.pic_fields.bits.idr_pic_flag = key;
    pic.pic_fields.bits.reference_pic_flag = !droppable;
    pic.pic_fields.bits.deblocking_filter_control_present_flag = 1;
    ok = ok && render(e, VAEncPictureParameterBufferType, sizeof(pic), &pic);
    if (key) ok = ok && render_parameter_sets(e);

    uint8_t header[64];
    ok = ok && render_packed(e, VAEncPackedHeaderSlice, header, write_slice_header(e, key, !droppable, qp, header));

    VAEncSliceParameterBufferH264 slice;
    memset(&slice, 0, sizeof(slice));
    slice.num_macroblocks = (uint32_t) (e->coded_width / 16) * (uint32_t) (e->coded_height / 16);
    slice.slice_type = key ? SLICE_TYPE_I : SLICE_TYPE_P;
    slice.idr_pic_id = (uint16_t) e->idr_id;
    slice.slice_qp_delta = (int8_t) (qp - 26);
    invalidate(slice.RefPicList0, 32);
    invalidate(slice.RefPicList1, 32);
    if (!key) set_picture(&slice.RefPicList0[0], e->recon[e->ref], (e->frame_num - 1) & 0xffff, 0, true);
    ok = ok && render(e, VAEncSliceParameterBufferType, sizeof(slice), &slice);

    if (vaEndPicture(e->display, e->context) != VA_STATUS_SUCCESS || !ok) return -1;
    if (vaSyncSurface(e->display, e->input) != VA_STATUS_SUCCESS) return -1;
    if (collect(e, out) != 0) return -1;

    out->key = key;
    out->droppable = droppable;
    e->coded_qp = qp;
    if (!refine) account(e, out->size);
    else if ((double) out->size > e->bitrate / 8.0 * REFINE_BUDGET_SECONDS) e->refine_done = true;

    if (!droppable) {
        e->ref = current;
        e->have_ref = true;
        e->frame_num = (e->frame_num + 1) & 0xffff;
    }
    e->odd = key || droppable ? false : !e->odd;
    return 0;
}

static void va_set_bitrate(nx_encoder* base, const int bitrate) {
    ((va_encoder*) base)->bitrate = bitrate;
}

static bool has_parameter_sets(const nx_packet* packet) {
    bool sps = false, pps = false;
    for (size_t i = 0; i + 4 < packet->size && i < 512; i++) {
        if (packet->data[i] || packet->data[i + 1] || packet->data[i + 2] != 1) continue;
        const int type = packet->data[i + 3] & 0x1f;
        if (type == 7) sps = true;
        if (type == 8) pps = true;
        if (type == 5 || type == 1) break;
    }
    return sps && pps;
}

static nx_encoder* va_init(const nx_encoder_config* config) {
    va_encoder* e = calloc(1, sizeof(*e));
    if (!e) return NULL;
    e->config = *config;
    e->drm_fd = -1;
    e->va_config = VA_INVALID_ID;
    e->context = VA_INVALID_ID;
    e->coded = VA_INVALID_ID;
    e->input = e->recon[0] = e->recon[1] = VA_INVALID_SURFACE;
    e->width = config->width & ~1;
    e->height = config->height & ~1;
    e->coded_width = (e->width + 15) & ~15;
    e->coded_height = (e->height + 15) & ~15;
    e->level = nx_h264_level(e->width, e->height, config->fps);
    e->bitrate = config->bitrate;
    e->qp = QP_START;

    if (!open_display(e)) {
        va_close(&e->base);
        return NULL;
    }

    VASurfaceAttrib format = { .type = VASurfaceAttribPixelFormat, .flags = VA_SURFACE_ATTRIB_SETTABLE,
                               .value = { .type = VAGenericValueTypeInteger, .value.i = VA_FOURCC_NV12 } };
    const unsigned w = (unsigned) e->coded_width, h = (unsigned) e->coded_height;
    const bool ok = vaCreateSurfaces(e->display, VA_RT_FORMAT_YUV420, w, h, &e->input, 1, &format, 1) == VA_STATUS_SUCCESS
        && vaCreateSurfaces(e->display, VA_RT_FORMAT_YUV420, w, h, e->recon, 2, &format, 1) == VA_STATUS_SUCCESS
        && vaCreateContext(e->display, e->va_config, (int) w, (int) h, VA_PROGRESSIVE, e->recon, 2, &e->context) == VA_STATUS_SUCCESS
        && vaCreateBuffer(e->display, e->context, VAEncCodedBufferType, w * h * 3 / 2 + 4096, 1, NULL, &e->coded) == VA_STATUS_SUCCESS
        && prepare_input(e);

    nx_packet probe = { 0 };
    const int probe_rc = ok ? va_encode(&e->base, NX_ENCODE_KEY, &probe) : -1;
    if (!ok || probe_rc != 0 || !has_parameter_sets(&probe)) {
        LOG_DEBUG("VAAPI: H.264 encoding at %dx%d is not usable with this driver (%s)", e->width, e->height,
                 ok ? "no parameter sets in its output" : "setup failed");
        va_close(&e->base);
        return NULL;
    }
    e->have_ref = false;
    e->debt = 0;
    e->qp = QP_START;
    e->coded_qp = QP_MAX;

    e->base.refines = true;
    snprintf(e->base.codec_string, sizeof(e->base.codec_string), "avc1.42e0%02x", e->level);
    LOG_DEBUG("VAAPI: %s", vaQueryVendorString(e->display));
    return &e->base;
}

const nx_encoder_ops nx_encoder_vaapi = {
    .name = "vaapi",
    .init = va_init,
    .upload = va_upload,
    .encode = va_encode,
    .set_bitrate = va_set_bitrate,
    .close = va_close,
};
