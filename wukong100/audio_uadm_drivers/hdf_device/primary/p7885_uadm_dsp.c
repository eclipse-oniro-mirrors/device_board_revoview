/*
 * Copyright (c) 2026 SwanLink (Jiangsu) Technology Development Co., LTD.
 *
 * HDF is dual licensed: you can use it either under the terms of
 * the GPL, or the BSD license, at your option.
 * See the LICENSE file in the root of this repository for complete details.
 */

/*
 * p7885_uadm_dsp.c - UADM DSP driver for Unisoc p7885 (wukong100).
 *
 * The render/capture path is a direct VBC <-> AGCP DMA path without DSP
 * firmware. This driver only joins the card lifecycle and returns
 * HDF_ERR_NOT_SUPPORT for all data-plane operations.
 */

#include "audio_common.h"
#include "audio_driver_log.h"
#include "dsp_driver_interface.h"
#include "hdf_base.h"
#include "hdf_device_desc.h"

#define HDF_LOG_TAG p7885_dsp_audio

#define P7885_DSP_STREAM_COUNT 2

struct P7885DspStreamState {
    bool running;
    bool configured;
    uint32_t channels;
    uint32_t rate;
    uint32_t format;
};

static struct P7885DspStreamState g_dspStream[P7885_DSP_STREAM_COUNT];

static struct P7885DspStreamState *DspStreamState(enum AudioStreamType streamType)
{
    if (streamType == AUDIO_RENDER_STREAM) {
        return &g_dspStream[0];
    }
    if (streamType == AUDIO_CAPTURE_STREAM) {
        return &g_dspStream[1];
    }

    return NULL;
}

static int32_t DspDeviceInit(char *serviceName)
{
    (void)serviceName;

    g_dspStream[0] = (struct P7885DspStreamState){0};
    g_dspStream[1] = (struct P7885DspStreamState){0};

    AUDIO_DEVICE_LOG_INFO("p7885 dsp registered in direct bypass mode (no firmware).");
    return HDF_SUCCESS;
}

static int32_t DspDeviceStartup(const enum AudioStreamType streamType)
{
    struct P7885DspStreamState *state = DspStreamState(streamType);

    if (state == NULL) {
        AUDIO_DEVICE_LOG_ERR("invalid stream type %d.", streamType);
        return HDF_ERR_INVALID_PARAM;
    }

    state->running = false;
    state->configured = false;
    AUDIO_DEVICE_LOG_INFO("stream %d startup, dsp bypassed.", streamType);
    return HDF_SUCCESS;
}

static int32_t DspDeviceHwParams(const enum AudioStreamType streamType, uint32_t channels, uint32_t rate,
    uint32_t format)
{
    struct P7885DspStreamState *state = DspStreamState(streamType);

    if (state == NULL) {
        AUDIO_DEVICE_LOG_ERR("invalid stream type %d.", streamType);
        return HDF_ERR_INVALID_PARAM;
    }
    if (channels == 0U || channels > 2U || rate == 0U) {
        AUDIO_DEVICE_LOG_ERR("invalid params, channels %u rate %u.", channels, rate);
        return HDF_ERR_INVALID_PARAM;
    }

    state->channels = channels;
    state->rate = rate;
    state->format = format;
    state->configured = true;

    AUDIO_DEVICE_LOG_INFO("stream %d params %u/%u/%u, dsp bypassed.", streamType, channels, rate, format);
    return HDF_SUCCESS;
}

static int32_t DspDeviceStart(const enum AudioStreamType streamType)
{
    struct P7885DspStreamState *state = DspStreamState(streamType);

    if (state == NULL) {
        AUDIO_DEVICE_LOG_ERR("invalid stream type %d.", streamType);
        return HDF_ERR_INVALID_PARAM;
    }
    if (!state->configured) {
        AUDIO_DEVICE_LOG_WARNING("stream %d start without hw params, continuing on the direct path.", streamType);
    }

    state->running = true;
    AUDIO_DEVICE_LOG_INFO("stream %d started, dsp bypassed.", streamType);
    return HDF_SUCCESS;
}

static int32_t DspDeviceStop(const enum AudioStreamType streamType)
{
    struct P7885DspStreamState *state = DspStreamState(streamType);

    if (state == NULL) {
        AUDIO_DEVICE_LOG_ERR("invalid stream type %d.", streamType);
        return HDF_ERR_INVALID_PARAM;
    }

    state->running = false;
    AUDIO_DEVICE_LOG_INFO("stream %d stopped, dsp bypassed.", streamType);
    return HDF_SUCCESS;
}

static int32_t DspDevicePause(const enum AudioStreamType streamType)
{
    struct P7885DspStreamState *state = DspStreamState(streamType);

    if (state == NULL) {
        AUDIO_DEVICE_LOG_ERR("invalid stream type %d.", streamType);
        return HDF_ERR_INVALID_PARAM;
    }

    AUDIO_DEVICE_LOG_INFO("stream %d paused, dsp bypassed.", streamType);
    return HDF_SUCCESS;
}

static int32_t DspDeviceResume(const enum AudioStreamType streamType)
{
    struct P7885DspStreamState *state = DspStreamState(streamType);

    if (state == NULL) {
        AUDIO_DEVICE_LOG_ERR("invalid stream type %d.", streamType);
        return HDF_ERR_INVALID_PARAM;
    }

    AUDIO_DEVICE_LOG_INFO("stream %d resumed, dsp bypassed.", streamType);
    return HDF_SUCCESS;
}

static int32_t DspDeviceShutdown(const enum AudioStreamType streamType)
{
    struct P7885DspStreamState *state = DspStreamState(streamType);

    if (state == NULL) {
        AUDIO_DEVICE_LOG_ERR("invalid stream type %d.", streamType);
        return HDF_ERR_INVALID_PARAM;
    }

    state->running = false;
    state->configured = false;
    AUDIO_DEVICE_LOG_INFO("stream %d shutdown, dsp bypassed.", streamType);
    return HDF_SUCCESS;
}

static int32_t DspDeviceRead(void *msgs, uint32_t len)
{
    (void)msgs;
    (void)len;
    AUDIO_DEVICE_LOG_ERR("dsp read is not available in bypass mode.");
    return HDF_ERR_NOT_SUPPORT;
}

static int32_t DspDeviceWrite(const void *msgs, uint32_t len)
{
    (void)msgs;
    (void)len;
    AUDIO_DEVICE_LOG_ERR("dsp write is not available in bypass mode.");
    return HDF_ERR_NOT_SUPPORT;
}

static int32_t DspDeviceDecode(const void *msgs, uint32_t len)
{
    (void)msgs;
    (void)len;
    AUDIO_DEVICE_LOG_ERR("dsp decode is not available in bypass mode.");
    return HDF_ERR_NOT_SUPPORT;
}

static int32_t DspDeviceEncode(const void *msgs, uint32_t len)
{
    (void)msgs;
    (void)len;
    AUDIO_DEVICE_LOG_ERR("dsp encode is not available in bypass mode.");
    return HDF_ERR_NOT_SUPPORT;
}

static int32_t DspDeviceEqualizer(const void *msgs, uint32_t len)
{
    (void)msgs;
    (void)len;
    AUDIO_DEVICE_LOG_ERR("dsp equalizer is not available in bypass mode.");
    return HDF_ERR_NOT_SUPPORT;
}

static int32_t DspDeviceRelease(void)
{
    g_dspStream[0] = (struct P7885DspStreamState){0};
    g_dspStream[1] = (struct P7885DspStreamState){0};

    AUDIO_DEVICE_LOG_INFO("p7885 dsp released.");
    return HDF_SUCCESS;
}

static struct DspDeviceOps g_p7885DspOps = {
    .Init      = DspDeviceInit,
    .Startup   = DspDeviceStartup,
    .HwParams  = DspDeviceHwParams,
    .Start     = DspDeviceStart,
    .Stop      = DspDeviceStop,
    .Pause     = DspDevicePause,
    .Resume    = DspDeviceResume,
    .Shutdown  = DspDeviceShutdown,
    .Read      = DspDeviceRead,
    .Write     = DspDeviceWrite,
    .Decode    = DspDeviceDecode,
    .Encode    = DspDeviceEncode,
    .Equalizer = DspDeviceEqualizer,
    .Release   = DspDeviceRelease,
};

static struct DspDevice g_p7885DspDevice = {
    .ops = &g_p7885DspOps,
};

static int32_t DspDriverInit(struct HdfDeviceObject *device)
{
    if (device == NULL) {
        AUDIO_DEVICE_LOG_ERR("device is NULL.");
        return HDF_ERR_INVALID_PARAM;
    }
    device->priv = (void *)&g_p7885DspDevice;

    g_dspStream[0] = (struct P7885DspStreamState){0};
    g_dspStream[1] = (struct P7885DspStreamState){0};

    AUDIO_DEVICE_LOG_INFO("p7885 UADM DSP driver registered (direct bypass).");
    return HDF_SUCCESS;
}

struct HdfDriverEntry g_p7885DspDriverEntry = {
    .moduleVersion = 1,
    .moduleName    = "P7885_DSP_PRIMARY",
    .Bind          = AudioDspDriverBind,
    .Init          = DspDriverInit,
    .Release       = AudioDspDriverRelease,
};

HDF_INIT(g_p7885DspDriverEntry);
