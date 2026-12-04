#include "platform.h"
#include "encoder.h"
#include "convert.h"
#include "log.h"
#include "openh264_binary.h"

#include <libyuv.h>
#include <wels/codec_api.h>
#include <wels/codec_ver.h>

#if !defined(__GLIBC__) && !defined(_WIN32)
#include <dlfcn.h>
#endif
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MIN_QP 20
#define MAX_QP 42

typedef int (*create_fn)(ISVCEncoder**);
typedef void (*destroy_fn)(ISVCEncoder*);
typedef long (*create_decoder_fn)(ISVCDecoder**);
typedef void (*destroy_decoder_fn)(ISVCDecoder*);
typedef OpenH264Version (*version_fn)(void);

static struct {
    pthread_mutex_t lock;
    create_fn create;
    destroy_fn destroy;
    create_decoder_fn create_decoder;
    destroy_decoder_fn destroy_decoder;
} g_lib = { .lock = PTHREAD_MUTEX_INITIALIZER };

static bool load_library(void) {
    pthread_mutex_lock(&g_lib.lock);
    bool loaded = g_lib.create != NULL;
    const char* path = loaded ? NULL : nx_openh264_binary();
#if !defined(__GLIBC__) && !defined(_WIN32)
    static void* gcompat;
    if (path && !gcompat) gcompat = dlopen("libgcompat.so.0", RTLD_NOW | RTLD_GLOBAL);
    if (path && !gcompat) LOG_WARN("OpenH264: libgcompat.so.0 is not installed");
#endif
    void* handle = path ? nx_dl_open(path) : NULL;
    if (path && !handle) LOG_WARN("OpenH264: %s cannot be loaded: %s", path, nx_dl_error());

    if (handle) {
        const version_fn version = (version_fn) nx_dl_sym(handle, "WelsGetCodecVersion");
        const create_fn create = (create_fn) nx_dl_sym(handle, "WelsCreateSVCEncoder");
        const destroy_fn destroy = (destroy_fn) nx_dl_sym(handle, "WelsDestroySVCEncoder");
        const OpenH264Version v = version ? version() : (OpenH264Version) { 0 };

        if (!create || !destroy || v.uMajor != OPENH264_MAJOR || v.uMinor != OPENH264_MINOR) {
            LOG_WARN("OpenH264: %s is version %u.%u.%u, the engine is built for %d.%d; not used", path,
                     v.uMajor, v.uMinor, v.uRevision, OPENH264_MAJOR, OPENH264_MINOR);
            nx_dl_close(handle);
        } else {
            LOG_DEBUG("OpenH264 %u.%u.%u loaded from %s", v.uMajor, v.uMinor, v.uRevision, path);
            LOG_INFO(NX_OPENH264_NOTICE);
            g_lib.create = create;
            g_lib.destroy = destroy;
            g_lib.create_decoder = (create_decoder_fn) nx_dl_sym(handle, "WelsCreateDecoder");
            g_lib.destroy_decoder = (destroy_decoder_fn) nx_dl_sym(handle, "WelsDestroyDecoder");
            loaded = true;
        }
    }
    pthread_mutex_unlock(&g_lib.lock);
    return loaded;
}

typedef struct {
    nx_encoder base;
    ISVCEncoder* enc;
    int fps;
    int width, height;
    uint8_t* planes[3];
    int strides[3];
    uint8_t* out;
    size_t out_cap;
    int64_t frame;
} oh_encoder;

static void oh_close(nx_encoder* base) {
    oh_encoder* e = (oh_encoder*) base;
    if (e->enc) {
        (*e->enc)->Uninitialize(e->enc);
        g_lib.destroy(e->enc);
    }
    for (int i = 0; i < 3; i++) free(e->planes[i]);
    free(e->out);
    free(e);
}

static int thread_count(const int width, const int height) {
    const long cpus = nx_cpu_count();
    int wanted = (width * height > 1280 * 720) ? 4 : 2;
    if (cpus > 0 && wanted > cpus) wanted = (int) cpus;
    return wanted < 1 ? 1 : wanted;
}

static nx_encoder* oh_init(const nx_encoder_config* config) {
    if (!load_library()) return NULL;

    oh_encoder* e = calloc(1, sizeof(*e));
    if (!e) return NULL;
    e->fps = config->fps;
    e->width = ((config->width & ~1) + 15) & ~15;
    e->height = ((config->height & ~1) + 15) & ~15;

    if (g_lib.create(&e->enc) != 0 || !e->enc) {
        free(e);
        return NULL;
    }

    const int threads = thread_count(e->width, e->height);

    SEncParamExt param = { 0 };
    SEncParamExt* p = &param;
    (*e->enc)->GetDefaultParams(e->enc, p);
    p->iUsageType = SCREEN_CONTENT_REAL_TIME;
    p->iPicWidth = e->width;
    p->iPicHeight = e->height;
    p->fMaxFrameRate = (float) config->fps;
    p->iTargetBitrate = config->bitrate;
    p->iMaxBitrate = UNSPECIFIED_BIT_RATE;
    p->iRCMode = RC_BITRATE_MODE;
    p->iTemporalLayerNum = config->temporal_layers > 1 ? 2 : 1;
    p->iSpatialLayerNum = 1;
    p->uiIntraPeriod = 0;
    p->iNumRefFrame = 1;
    p->eSpsPpsIdStrategy = CONSTANT_ID;
    p->bPrefixNalAddingCtrl = false;
    p->bEnableSSEI = false;
    p->bSimulcastAVC = false;
    p->iComplexityMode = LOW_COMPLEXITY;
    p->iEntropyCodingModeFlag = 0;
    p->bEnableFrameSkip = false;
    p->bEnableDenoise = false;
    p->bEnableBackgroundDetection = true;
    p->bEnableAdaptiveQuant = false;
    p->bEnableLongTermReference = false;
    p->bEnableSceneChangeDetect = false;
    p->iMinQp = MIN_QP;
    p->iMaxQp = MAX_QP;
    p->iMultipleThreadIdc = (unsigned short) threads;

    SSpatialLayerConfig* layer = &p->sSpatialLayers[0];
    layer->iVideoWidth = e->width;
    layer->iVideoHeight = e->height;
    layer->fFrameRate = (float) config->fps;
    layer->iSpatialBitrate = config->bitrate;
    layer->iMaxSpatialBitrate = UNSPECIFIED_BIT_RATE;
    layer->uiProfileIdc = PRO_BASELINE;
    layer->uiLevelIdc = LEVEL_UNKNOWN;
    layer->sSliceArgument.uiSliceMode = threads > 1 ? SM_FIXEDSLCNUM_SLICE : SM_SINGLE_SLICE;
    layer->sSliceArgument.uiSliceNum = (unsigned int) threads;
    layer->bVideoSignalTypePresent = true;
    layer->uiVideoFormat = VF_UNDEF;
    layer->bFullRange = false;
    layer->bColorDescriptionPresent = true;
    layer->uiColorPrimaries = CP_BT709;
    layer->uiTransferCharacteristics = TRC_IEC61966_2_1;
    layer->uiColorMatrix = CM_SMPTE170M;

    int trace = WELS_LOG_ERROR;
    (*e->enc)->SetOption(e->enc, ENCODER_OPTION_TRACE_LEVEL, &trace);

    if ((*e->enc)->InitializeExt(e->enc, p) != cmResultSuccess) {
        LOG_WARN("OpenH264: initialisation failed for %dx%d", e->width, e->height);
        g_lib.destroy(e->enc);
        free(e);
        return NULL;
    }

    int format = videoFormatI420;
    (*e->enc)->SetOption(e->enc, ENCODER_OPTION_DATAFORMAT, &format);

    e->strides[0] = (e->width + 31) & ~31;
    e->strides[1] = e->strides[2] = e->strides[0] / 2;
    e->planes[0] = malloc((size_t) e->strides[0] * e->height);
    e->planes[1] = malloc((size_t) e->strides[1] * (e->height / 2));
    e->planes[2] = malloc((size_t) e->strides[2] * (e->height / 2));
    if (!e->planes[0] || !e->planes[1] || !e->planes[2]) {
        oh_close(&e->base);
        return NULL;
    }
    memset(e->planes[0], 16, (size_t) e->strides[0] * e->height);
    memset(e->planes[1], 128, (size_t) e->strides[1] * (e->height / 2));
    memset(e->planes[2], 128, (size_t) e->strides[2] * (e->height / 2));

    snprintf(e->base.codec_string, sizeof(e->base.codec_string), "avc1.42e0%02x",
             nx_h264_level(e->width, e->height, config->fps));
    return &e->base;
}

static void oh_upload(nx_encoder* base, const uint8_t* bgra, const int stride, const nx_damage* dirty) {
    const oh_encoder* e = (oh_encoder*) base;
    nx_convert_i420(bgra, stride, dirty, e->planes[0], e->strides[0],
                    e->planes[1], e->strides[1], e->planes[2], e->strides[2]);
}

static int oh_encode(nx_encoder* base, const unsigned flags, nx_packet* out) {
    oh_encoder* e = (oh_encoder*) base;
    memset(out, 0, sizeof(*out));

    if (flags & NX_ENCODE_KEY) (*e->enc)->ForceIntraFrame(e->enc, true);

    SSourcePicture pic;
    memset(&pic, 0, sizeof(pic));
    pic.iColorFormat = videoFormatI420;
    pic.iPicWidth = e->width;
    pic.iPicHeight = e->height;
    for (int i = 0; i < 3; i++) {
        pic.pData[i] = e->planes[i];
        pic.iStride[i] = e->strides[i];
    }
    pic.uiTimeStamp = e->frame++ * 1000 / e->fps;

    SFrameBSInfo info;
    memset(&info, 0, sizeof(info));
    if ((*e->enc)->EncodeFrame(e->enc, &pic, &info) != cmResultSuccess) return -1;
    if (info.eFrameType == videoFrameTypeSkip || info.eFrameType == videoFrameTypeInvalid) return 0;

    size_t total = 0;
    for (int l = 0; l < info.iLayerNum; l++)
        for (int n = 0; n < info.sLayerInfo[l].iNalCount; n++)
            total += (size_t) info.sLayerInfo[l].pNalLengthInByte[n];

    if (total > e->out_cap) {
        uint8_t* grown = realloc(e->out, total + total / 2);
        if (!grown) return -1;
        e->out = grown;
        e->out_cap = total + total / 2;
    }

    size_t offset = 0;
    int temporal_id = 0;
    for (int l = 0; l < info.iLayerNum; l++) {
        const SLayerBSInfo* layer = &info.sLayerInfo[l];
        size_t size = 0;
        for (int n = 0; n < layer->iNalCount; n++) size += (size_t) layer->pNalLengthInByte[n];
        memcpy(e->out + offset, layer->pBsBuf, size);
        offset += size;
        if (layer->uiLayerType == VIDEO_CODING_LAYER) temporal_id = layer->uiTemporalId;
    }

    out->data = e->out;
    out->size = total;
    out->key = info.eFrameType == videoFrameTypeIDR;
    out->droppable = temporal_id > 0;
    return 0;
}

static void oh_set_bitrate(nx_encoder* base, const int bitrate) {
    const oh_encoder* e = (oh_encoder*) base;
    SBitrateInfo info = { .iLayer = SPATIAL_LAYER_ALL, .iBitrate = bitrate };
    (*e->enc)->SetOption(e->enc, ENCODER_OPTION_BITRATE, &info);
}

const nx_encoder_ops nx_encoder_openh264 = {
    .name = "openh264",
    .init = oh_init,
    .upload = oh_upload,
    .encode = oh_encode,
    .set_bitrate = oh_set_bitrate,
    .close = oh_close,
};

bool nx_openh264_decode(const uint8_t* au, const size_t size, const int width, const int height, uint8_t* bgra) {
    ISVCDecoder* decoder = NULL;
    if (!load_library() || g_lib.create_decoder(&decoder) != 0) return false;

    const SDecodingParam param = { .sVideoProperty = { .size = sizeof(SVideoProperty), .eVideoBsType = VIDEO_BITSTREAM_AVC } };
    uint8_t* planes[3] = { 0 };
    SBufferInfo info = { 0 };
    if ((*decoder)->Initialize(decoder, &param) == cmResultSuccess) {
        (*decoder)->DecodeFrameNoDelay(decoder, au, (int) size, planes, &info);
        if (info.iBufferStatus != 1) (*decoder)->FlushFrame(decoder, planes, &info);
    }
    const SSysMEMBuffer* picture = &info.UsrData.sSystemBuffer;
    const bool decoded = info.iBufferStatus == 1 && picture->iWidth == width && picture->iHeight == height;
    if (decoded)
        I420ToARGB(planes[0], picture->iStride[0], planes[1], picture->iStride[1], planes[2], picture->iStride[1],
                   bgra, width * 4, width, height);
    (*decoder)->Uninitialize(decoder);
    g_lib.destroy_decoder(decoder);
    return decoded;
}
