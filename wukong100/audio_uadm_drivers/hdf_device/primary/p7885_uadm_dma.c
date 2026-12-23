/*
 * Copyright (c) 2026 SwanLink (Jiangsu) Technology Development Co., LTD.
 *
 * HDF is dual licensed: you can use it either under the terms of
 * the GPL, or the BSD license, at your option.
 * See the LICENSE file in the root of this repository for complete details.
 */

/*
 * P7885 (Unisoc wukong100) VBC DMA driver.
 *
 * Feeds the VBC phy AP FIFOs with the Unisoc agcp dma controller
 * (drivers/dma/sprd-dma.c), one channel per FIFO side:
 *   playback : normal_p_l -> P7885_VBC_AUDPLY_FIFO_WR_0, normal_p_r -> WR_1
 *   capture  : normal_c_l -> P7885_VBC_AUDRCD_FIFO_RD_0, normal_c_r -> RD_1
 *
 * Channel i owns bufVirt + i * (bufSize / channels): the render buffer is
 * de-interleaved in DmaWrite and the capture buffer re-interleaved in
 * DmaRead. The transfer is a link-list of P7885_DMA_PERIOD_COUNT nodes whose
 * last node points back to the first, submitted with SPRD_DMA_NO_INT; the
 * position is read from the channel address register through
 * dmaengine_tx_status().
 *
 * Gated by CONFIG_DRIVERS_HDF_AUDIO_UADM_P7885 (default n).
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/dma/sprd-dma.h>
#include <linux/dmaengine.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_dma.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>

#include "audio_common.h"
#include "audio_driver_log.h"
#include "dma_driver_interface.h"
#include "hdf_base.h"
#include "p7885_uadm_audio.h"
#include "p7885_uadm_vbc_dsp.h"
#include "securec.h"

#define HDF_LOG_TAG p7885_dma_audio

#define P7885_DMA_CHANNEL_MAX  2
#define P7885_DMA_BUF_SIZE     (128 * 1024) /* default ring when the caller asks for nothing */
#define P7885_DMA_BUF_MAX      (4 * 1024 * 1024)
#define P7885_DMA_PERIOD_COUNT 8

/*
 * One link-list node: struct sprd_dma_chn_hw in drivers/dma/sprd-dma.c
 * (16 u32 = 64 byte). The controller writes the nodes, only the stride matters.
 */
#define P7885_DMA_LL_NODE_SIZE 64

/* dts node of the platform that owns the dma-names used below */
#define P7885_DMA_DTS_PATH "/sprd-pcm-audio"

struct P7885DmaStream {
    struct dma_chan *chans[P7885_DMA_CHANNEL_MAX];
    struct dma_slave_config cfg[P7885_DMA_CHANNEL_MAX];
    struct sprd_dma_linklist ll[P7885_DMA_CHANNEL_MAX];
    dma_cookie_t cookie[P7885_DMA_CHANNEL_MAX];
    struct scatterlist *sgl[P7885_DMA_CHANNEL_MAX];
    void *llVirt[P7885_DMA_CHANNEL_MAX];
    dma_addr_t llPhy[P7885_DMA_CHANNEL_MAX];
    void *bufVirt;
    dma_addr_t bufPhy;
    uint32_t allocSize; /* coherent allocation actually backing bufVirt */
    uint32_t bufSize;
    uint32_t frameSize;
    uint32_t channels;
    uint32_t sampleBytes;
    uint32_t periodCount;
    uint32_t periodFrames; /* whole frames per period, per channel */
    uint32_t lastPointer;  /* last frame index reported to the platform layer */
    /* capture DC blocker state, one pair of sample memories per channel */
    int32_t dcPrevIn[P7885_DMA_CHANNEL_MAX];
    int32_t dcPrevOut[P7885_DMA_CHANNEL_MAX];
    bool dcPrimed; /* DC blocker primed with the first sample of this stream */
    bool paused;
    bool running;
};

static struct P7885DmaStream g_renderStream = {0};
static struct P7885DmaStream g_captureStream = {0};

static struct device *g_pcmDev = NULL;
static struct device_node *g_pcmNode = NULL;

static const char * const g_renderChanNames[P7885_DMA_CHANNEL_MAX] = {"normal_p_l", "normal_p_r"};
static const char * const g_captureChanNames[P7885_DMA_CHANNEL_MAX] = {"normal_c_l", "normal_c_r"};
/* cap the "residue outside the ring" warnings, the pointer is polled in a loop */
static uint32_t g_dmaResidueWarn = 0;
/* cap the "pointer polled without a running stream" warnings the same way */
static uint32_t g_dmaIdleWarn = 0;
/*
 * free run guard, one baseline per direction: last accepted frame index, its
 * timestamp and how often a forward jump was held back. While the fifo read
 * side is down the descriptor list runs at memory speed; a held pointer is the
 * backpressure the contract has.
 */
static uint64_t g_dmaPtrPrevNs[P7885_AUDIO_ATTR_COUNT] = {0, 0};
static uint32_t g_dmaPtrHold[P7885_AUDIO_ATTR_COUNT] = {0, 0};
static uint32_t g_dmaSpeedWarn = 0;

static struct P7885DmaStream *P7885DmaGetStream(const enum AudioStreamType streamType)
{
    if (streamType == AUDIO_RENDER_STREAM) {
        return &g_renderStream;
    }
    if (streamType == AUDIO_CAPTURE_STREAM) {
        return &g_captureStream;
    }
    return NULL;
}

static const char * const *P7885DmaGetChanNames(const enum AudioStreamType streamType)
{
    return (streamType == AUDIO_RENDER_STREAM) ? g_renderChanNames : g_captureChanNames;
}

/* ------------------------------------------------------------------------ */
/* device / channel setup                                                    */
/* ------------------------------------------------------------------------ */

static int32_t P7885DmaGetDevice(void)
{
    struct platform_device *pdev = NULL;

    if (g_pcmDev != NULL) {
        return HDF_SUCCESS;
    }

    g_pcmNode = of_find_node_by_path(P7885_DMA_DTS_PATH);
    if (g_pcmNode == NULL) {
        AUDIO_DEVICE_LOG_ERR("dts node %s not found.", P7885_DMA_DTS_PATH);
        return HDF_FAILURE;
    }

    pdev = of_find_device_by_node(g_pcmNode);
    if (pdev == NULL) {
        AUDIO_DEVICE_LOG_ERR("platform device of %s not ready.", P7885_DMA_DTS_PATH);
        return HDF_FAILURE;
    }

    g_pcmDev = &pdev->dev;
    AUDIO_DEVICE_LOG_INFO("dma consumer device %s.", dev_name(g_pcmDev));
    return HDF_SUCCESS;
}

static int32_t P7885DmaRequestChannels(struct P7885DmaStream *stream, const enum AudioStreamType streamType)
{
    const char * const *names = P7885DmaGetChanNames(streamType);
    uint32_t i;
    struct dma_chan *chan = NULL;

    if (stream->chans[0] != NULL) {
        return HDF_SUCCESS;
    }

    for (i = 0; i < P7885_DMA_CHANNEL_MAX; i++) {
        chan = dma_request_chan(g_pcmDev, names[i]);
        if (IS_ERR_OR_NULL(chan)) {
            AUDIO_DEVICE_LOG_ERR("request dma channel %s failed.", names[i]);
            stream->chans[i] = NULL;
            /* the pair is useless with a single side, release what we got */
            for (uint32_t j = 0; j < i; j++) {
                dma_release_channel(stream->chans[j]);
                stream->chans[j] = NULL;
            }
            return HDF_FAILURE;
        }
        stream->chans[i] = chan;
        AUDIO_DEVICE_LOG_INFO("dma channel %s -> chan_id %d on %s.", names[i], chan->chan_id,
            dev_name(chan->device->dev));
    }
    return HDF_SUCCESS;
}

static void P7885DmaFreeDescriptors(struct P7885DmaStream *stream)
{
    uint32_t i;

    if (g_pcmDev == NULL) {
        return;
    }
    for (i = 0; i < P7885_DMA_CHANNEL_MAX; i++) {
        if (stream->sgl[i] != NULL) {
            kfree(stream->sgl[i]);
            stream->sgl[i] = NULL;
        }
        if (stream->llVirt[i] != NULL) {
            dma_free_coherent(g_pcmDev, stream->periodCount * P7885_DMA_LL_NODE_SIZE,
                stream->llVirt[i], stream->llPhy[i]);
            stream->llVirt[i] = NULL;
            stream->llPhy[i] = 0;
        }
    }
}

/* poll gap beyond which the speed guard has no usable baseline (ms) */
#define P7885_DMA_PTR_MAX_GAP_MS   1000U
/* how often the guard may hold the pointer before it trusts the position */
#define P7885_DMA_PTR_HOLD_MAX     8U

/* cap the "completed while running" warnings the same way as the others */
static uint32_t g_dmaCompleteWarn = 0;

/* ------------------------------------------------------------------------ */
/* dma ops                                                                   */
/* ------------------------------------------------------------------------ */

static int32_t DmaDeviceInit(char *serviceName)
{
    (void)serviceName;

    if (P7885DmaGetDevice() != HDF_SUCCESS) {
        return HDF_FAILURE;
    }
    AUDIO_DEVICE_LOG_INFO("dma consumer ready on pcm node %s.", (g_pcmDev != NULL) ? dev_name(g_pcmDev) : "?");
    return HDF_SUCCESS;
}

static int32_t DmaDeviceBufAlloc(const enum AudioStreamType streamType, uint32_t bufSize, unsigned long *virtAddr)
{
    struct P7885DmaStream *stream = P7885DmaGetStream(streamType);
    uint32_t allocSize;

    if ((stream == NULL) || (virtAddr == NULL)) {
        AUDIO_DEVICE_LOG_ERR("invalid parameter.");
        return HDF_ERR_INVALID_PARAM;
    }
    if (P7885DmaGetDevice() != HDF_SUCCESS) {
        return HDF_FAILURE;
    }

    /* the audio service picks the ring size from the stream latency, so the
     * allocation follows the request instead of capping it at 128K */
    allocSize = (bufSize == 0U) ? (uint32_t)P7885_DMA_BUF_SIZE : ALIGN(bufSize, PAGE_SIZE);
    if (allocSize > P7885_DMA_BUF_MAX) {
        AUDIO_DEVICE_LOG_ERR("buffer size %u is bigger than %u.", bufSize, (uint32_t)P7885_DMA_BUF_MAX);
        return HDF_ERR_INVALID_PARAM;
    }

    if ((stream->bufVirt != NULL) && (stream->allocSize < allocSize)) {
        /* grow: the old block cannot hold the new ring */
        dma_free_coherent(g_pcmDev, stream->allocSize, stream->bufVirt, stream->bufPhy);
        stream->bufVirt = NULL;
        stream->bufPhy = 0;
        stream->allocSize = 0;
    }

    if (stream->bufVirt == NULL) {
        stream->bufVirt = dma_alloc_coherent(g_pcmDev, allocSize, &stream->bufPhy, GFP_KERNEL);
        if (stream->bufVirt == NULL) {
            AUDIO_DEVICE_LOG_ERR("dma_alloc_coherent %u failed.", allocSize);
            return HDF_FAILURE;
        }
        stream->allocSize = allocSize;
        (void)memset_s(stream->bufVirt, allocSize, 0, allocSize);
    }

    *virtAddr = (unsigned long)stream->bufVirt;
    AUDIO_DEVICE_LOG_INFO("stream %d buffer virt 0x%lx phy 0x%lx size %u.", streamType,
        (unsigned long)stream->bufVirt, (unsigned long)stream->bufPhy, stream->allocSize);
    return HDF_SUCCESS;
}

static int32_t DmaDeviceBufFree(const enum AudioStreamType streamType)
{
    struct P7885DmaStream *stream = P7885DmaGetStream(streamType);

    if (stream == NULL) {
        return HDF_ERR_INVALID_PARAM;
    }
    if ((g_pcmDev == NULL) || (stream->bufVirt == NULL)) {
        return HDF_SUCCESS;
    }

    stream->running = false;
    dma_free_coherent(g_pcmDev, stream->allocSize, stream->bufVirt, stream->bufPhy);
    stream->bufVirt = NULL;
    stream->bufPhy = 0;
    stream->allocSize = 0;
    stream->bufSize = 0;
    stream->frameSize = 0;
    AUDIO_DEVICE_LOG_INFO("stream %d buffer released.", streamType);
    return HDF_SUCCESS;
}

static int32_t DmaDevicePrep(const enum AudioStreamType streamType)
{
    if (P7885DmaGetStream(streamType) == NULL) {
        return HDF_ERR_INVALID_PARAM;
    }
    /* descriptors are built in DmaStart, nothing to prepare up front */
    AUDIO_DEVICE_LOG_INFO("stream %d prep, descriptors deferred to start.", streamType);
    return HDF_SUCCESS;
}

/*
 * Resolve channels/sample width for the stream. The UADM platform layer only
 * knows bufferSize and frameSize, so the dai published values are preferred
 * and a frameSize based guess is used as a fallback.
 */
static int32_t P7885DmaResolveFormat(struct P7885DmaStream *stream, enum AudioStreamType streamType,
    uint32_t frameSize)
{
    const struct P7885AudioStreamAttr *attr = P7885AudioAttrGet(streamType);
    uint32_t channels;
    uint32_t sampleBytes;

    if (attr->valid && (attr->frameSize == frameSize)) {
        channels = attr->channels;
        sampleBytes = attr->sampleBytes;
    } else {
        switch (frameSize) {
            case 2: /* mono 16 bit */
                channels = 1;
                sampleBytes = 2;
                break;
            case 4: /* stereo 16 bit */
                channels = 2;
                sampleBytes = 2;
                break;
            case 8: /* stereo 32 bit */
                channels = 2;
                sampleBytes = 4;
                break;
            case 6: /* stereo packed 24 bit, not feedable by the vbc ap fifo */
            default:
                AUDIO_DEVICE_LOG_ERR("unsupported frame size %u.", frameSize);
                return HDF_ERR_NOT_SUPPORT;
        }
        AUDIO_DEVICE_LOG_WARNING("dai attribute missing, frame size %u guessed as %u ch / %u byte.",
            frameSize, channels, sampleBytes);
    }

    if ((channels == 0U) || (channels > P7885_DMA_CHANNEL_MAX) ||
        ((sampleBytes != 2U) && (sampleBytes != 4U))) {
        AUDIO_DEVICE_LOG_ERR("invalid stream format %u ch / %u byte.", channels, sampleBytes);
        return HDF_ERR_NOT_SUPPORT;
    }

    stream->channels = channels;
    stream->sampleBytes = sampleBytes;
    stream->frameSize = frameSize;
    return HDF_SUCCESS;
}

static int32_t DmaDeviceConfigHwParams(const enum AudioStreamType streamType, uint32_t buffSize, uint32_t frameSize)
{
    struct P7885DmaStream *stream = P7885DmaGetStream(streamType);
    uint32_t frames;
    uint32_t periodCount;
    int32_t ret;

    if (stream == NULL) {
        return HDF_ERR_INVALID_PARAM;
    }
    if ((buffSize == 0U) || (frameSize == 0U)) {
        AUDIO_DEVICE_LOG_ERR("invalid buffer size %u frame size %u.", buffSize, frameSize);
        return HDF_ERR_INVALID_PARAM;
    }
    if ((stream->allocSize != 0U) && (buffSize > stream->allocSize)) {
        AUDIO_DEVICE_LOG_ERR("buffer size %u exceeds the %u bytes allocated.", buffSize, stream->allocSize);
        return HDF_ERR_INVALID_PARAM;
    }

    ret = P7885DmaResolveFormat(stream, streamType, frameSize);
    if (ret != HDF_SUCCESS) {
        return ret;
    }

    /*
     * Whole frames only, and the period count divides the frame count: the link
     * list describes the ring period by period.
     */
    frames = (buffSize - (buffSize % frameSize)) / frameSize;
    if (frames < 2U) {
        AUDIO_DEVICE_LOG_ERR("buffer holds only %u frames.", frames);
        return HDF_ERR_INVALID_PARAM;
    }

    periodCount = P7885_DMA_PERIOD_COUNT;
    if (periodCount > frames) {
        periodCount = frames;
    }
    for (; periodCount > 2U; periodCount--) {
        if ((frames % periodCount) == 0U) {
            break;
        }
    }

    stream->periodCount = periodCount;
    stream->periodFrames = frames / periodCount;
    stream->bufSize = stream->periodFrames * periodCount * frameSize;

    AUDIO_DEVICE_LOG_INFO("stream %d buffer %u frame %u: %u periods of %u frames, %u ch / %u byte.",
        streamType, stream->bufSize, frameSize, stream->periodCount, stream->periodFrames,
        stream->channels, stream->sampleBytes);
    return HDF_SUCCESS;
}

/*
 * FIFO request size in frames per channel, written into both frg_len and
 * blk_len of the channel descriptor; a byte count would overrun the FIFO.
 */
static uint32_t P7885DmaFragmentFrames(const enum AudioStreamType streamType)
{
    const struct P7885AudioStreamAttr *attr = P7885AudioAttrGet(streamType);
    uint32_t frames = P7885_VBC_AUDPLY01_FRAGMENT;

    if (streamType == AUDIO_CAPTURE_STREAM) {
        uint32_t rate = (attr->valid && (attr->rate != 0U)) ? attr->rate : P7885_VBC_DEFAULT_RATE;
        frames = (rate * P7885_VBC_AUDRCD01_FRAGMENT) / P7885_VBC_DEFAULT_RATE;
        frames &= ~1U;
        if (frames == 0U) {
            frames = P7885_VBC_AUDRCD01_FRAGMENT;
        }
    }
    return frames;
}

static int32_t P7885DmaPrepareChannel(struct P7885DmaStream *stream, uint32_t index,
    uint32_t chanBytes, uint32_t nodeBytes)
{
    uint32_t j;

    if (stream->sgl[index] == NULL) {
        stream->sgl[index] = kcalloc(stream->periodCount, sizeof(struct scatterlist), GFP_KERNEL);
        if (stream->sgl[index] == NULL) {
            return HDF_FAILURE;
        }
        sg_init_table(stream->sgl[index], stream->periodCount);
    }
    if (stream->llVirt[index] == NULL) {
        stream->llVirt[index] = dma_alloc_coherent(g_pcmDev,
            stream->periodCount * P7885_DMA_LL_NODE_SIZE, &stream->llPhy[index], GFP_KERNEL);
        if (stream->llVirt[index] == NULL) {
            AUDIO_DEVICE_LOG_ERR("link list alloc failed.");
            return HDF_FAILURE;
        }
        (void)memset_s(stream->llVirt[index], stream->periodCount * P7885_DMA_LL_NODE_SIZE, 0,
            stream->periodCount * P7885_DMA_LL_NODE_SIZE);
    }
    for (j = 0; j < stream->periodCount; j++) {
        struct scatterlist *sg = &stream->sgl[index][j];
        sg_dma_address(sg) = stream->bufPhy + (index * chanBytes) + (j * nodeBytes);
        sg_dma_len(sg) = nodeBytes;
    }
    return HDF_SUCCESS;
}

static int32_t P7885DmaConfigChannel(struct P7885DmaStream *stream, uint32_t index,
    const enum AudioStreamType streamType, bool isRender, uint32_t chanBytes, uint32_t fifoAddr,
    uint32_t fragmentFrames)
{
    struct dma_slave_config *cfg = &stream->cfg[index];
    int32_t ret;

    (void)memset_s(cfg, sizeof(*cfg), 0, sizeof(*cfg));
    cfg->direction = isRender ? DMA_MEM_TO_DEV : DMA_DEV_TO_MEM;
    cfg->src_addr_width = (enum dma_slave_buswidth)stream->sampleBytes;
    cfg->dst_addr_width = (enum dma_slave_buswidth)stream->sampleBytes;
    cfg->src_maxburst = fragmentFrames;
    cfg->dst_maxburst = fragmentFrames;
    cfg->src_port_window_size = stream->sampleBytes;
    cfg->dst_port_window_size = stream->sampleBytes;
    if (isRender) {
        cfg->src_addr = stream->bufPhy + (index * chanBytes);
        cfg->dst_addr = P7885_VBC_PHY_BASE + fifoAddr + (index * 4U);
    } else {
        cfg->src_addr = P7885_VBC_PHY_BASE + fifoAddr + (index * 4U);
        cfg->dst_addr = stream->bufPhy + (index * chanBytes);
    }
    stream->ll[index].virt_addr = (unsigned long)stream->llVirt[index];
    stream->ll[index].phy_addr = (phys_addr_t)stream->llPhy[index];
    stream->ll[index].wrap_addr = 0;
    ret = dmaengine_slave_config(stream->chans[index], cfg);
    if (ret != 0) {
        AUDIO_DEVICE_LOG_ERR("slave config of %s failed, ret = %d.",
            P7885DmaGetChanNames(streamType)[index], ret);
        return HDF_FAILURE;
    }
    return HDF_SUCCESS;
}

static void P7885DmaLogChannel(const struct P7885DmaStream *stream, enum AudioStreamType streamType,
    uint32_t index, bool isRender, uint32_t nodeBytes)
{
    AUDIO_DEVICE_LOG_INFO("stream %d chan %s/%d cfg %s: src 0x%llx dst 0x%llx w %u/%u "
        "burst %u step %u/%u nodes %u ll 0x%llx.", streamType,
        P7885DmaGetChanNames(streamType)[index], stream->chans[index]->chan_id,
        isRender ? "mem2dev" : "dev2mem",
        (unsigned long long)stream->cfg[index].src_addr,
        (unsigned long long)stream->cfg[index].dst_addr,
        (uint32_t)stream->cfg[index].src_addr_width, (uint32_t)stream->cfg[index].dst_addr_width,
        stream->cfg[index].src_maxburst, stream->cfg[index].src_port_window_size,
        stream->cfg[index].dst_port_window_size, stream->periodCount,
        (unsigned long long)stream->llPhy[index]);
    AUDIO_DEVICE_LOG_INFO("stream %d chan %s sg first (0x%llx,%u) last (0x%llx,%u) node %u.",
        streamType, P7885DmaGetChanNames(streamType)[index],
        (unsigned long long)sg_dma_address(&stream->sgl[index][0]),
        (uint32_t)sg_dma_len(&stream->sgl[index][0]),
        (unsigned long long)sg_dma_address(&stream->sgl[index][stream->periodCount - 1U]),
        (uint32_t)sg_dma_len(&stream->sgl[index][stream->periodCount - 1U]), nodeBytes);
}

static int32_t P7885DmaBuildChannel(struct P7885DmaStream *stream, const enum AudioStreamType streamType,
    uint32_t index, bool isRender, uint32_t chanBytes, uint32_t nodeBytes, uint32_t fifoAddr,
    uint32_t fragmentFrames)
{
    const enum dma_transfer_direction direction = isRender ? DMA_MEM_TO_DEV : DMA_DEV_TO_MEM;
    const unsigned long flags = SPRD_DMA_FLAGS(SPRD_DMA_CHN_MODE_NONE, SPRD_DMA_NO_TRG,
        SPRD_DMA_FRAG_REQ, SPRD_DMA_NO_INT);
    struct dma_async_tx_descriptor *desc = NULL;
    int32_t ret;

    ret = P7885DmaPrepareChannel(stream, index, chanBytes, nodeBytes);
    if (ret != HDF_SUCCESS) {
        return ret;
    }
    ret = P7885DmaConfigChannel(stream, index, streamType, isRender, chanBytes, fifoAddr, fragmentFrames);
    if (ret != HDF_SUCCESS) {
        return ret;
    }
    P7885DmaLogChannel(stream, streamType, index, isRender, nodeBytes);
    desc = stream->chans[index]->device->device_prep_slave_sg(stream->chans[index], stream->sgl[index],
        stream->periodCount, direction, flags, &stream->ll[index]);
    if (desc == NULL) {
        AUDIO_DEVICE_LOG_ERR("prep slave sg of %s failed.", P7885DmaGetChanNames(streamType)[index]);
        return HDF_FAILURE;
    }
    stream->cookie[index] = dmaengine_submit(desc);
    if (dma_submit_error(stream->cookie[index])) {
        AUDIO_DEVICE_LOG_ERR("submit of %s failed.", P7885DmaGetChanNames(streamType)[index]);
        return HDF_FAILURE;
    }
    AUDIO_DEVICE_LOG_INFO("stream %d chan %s/%d submitted cookie %d.", streamType,
        P7885DmaGetChanNames(streamType)[index], stream->chans[index]->chan_id,
        (int32_t)stream->cookie[index]);
    return HDF_SUCCESS;
}

static void P7885DmaIssueChannels(struct P7885DmaStream *stream, enum AudioStreamType streamType)
{
    uint32_t i;

    for (i = 0; i < stream->channels; i++) {
        struct dma_tx_state state;
        enum dma_status status;

        dma_async_issue_pending(stream->chans[i]);
        (void)memset_s(&state, sizeof(state), 0, sizeof(state));
        status = dmaengine_tx_status(stream->chans[i], stream->cookie[i], &state);
        AUDIO_DEVICE_LOG_INFO("stream %d chan %s/%d issued: status %d residue 0x%x %s.", streamType,
            P7885DmaGetChanNames(streamType)[i], stream->chans[i]->chan_id, (int32_t)status,
            (uint32_t)state.residue, (status == DMA_IN_PROGRESS) ? "running" : "still queued or complete");
    }
}

static void P7885DmaStartGraph(enum AudioStreamType streamType)
{
    int32_t audioRet = P7885DaiDmaChannelEnable(streamType, true);

    if (audioRet == HDF_SUCCESS) {
        (void)P7885VbcDspTrigger(streamType, true);
    } else {
        AUDIO_DEVICE_LOG_WARNING("stream %d dma request line enable failed.", streamType);
    }
}

static void P7885DmaResetStats(struct P7885DmaStream *stream, enum AudioStreamType streamType)
{
    uint32_t slot = (streamType == AUDIO_CAPTURE_STREAM) ? 1U : 0U;

    g_dmaResidueWarn = 0;
    g_dmaIdleWarn = 0;
    g_dmaCompleteWarn = 0;
    stream->lastPointer = 0;
    g_dmaPtrPrevNs[slot] = 0;
    g_dmaPtrHold[slot] = 0;
    stream->running = true;
}

static int32_t P7885DmaBuildStream(struct P7885DmaStream *stream, const enum AudioStreamType streamType)
{
    const bool isRender = (streamType == AUDIO_RENDER_STREAM);
    const uint32_t fifoAddr = isRender ? (P7885_VBC_AUDPLY_FIFO_WR_0) : (P7885_VBC_AUDRCD_FIFO_RD_0);
    const uint32_t periodBytes = stream->bufSize / stream->periodCount;
    const uint32_t chanBytes = stream->bufSize / stream->channels;
    const uint32_t nodeBytes = stream->periodFrames * stream->sampleBytes;
    const uint32_t fragmentFrames = P7885DmaFragmentFrames(streamType);
    uint32_t i;
    int32_t ret;

    if ((periodBytes == 0U) || (nodeBytes == 0U) || (stream->periodCount < 2U)) {
        AUDIO_DEVICE_LOG_ERR("invalid period layout: period %u node %u.", periodBytes, nodeBytes);
        return HDF_FAILURE;
    }
    for (i = 0; i < stream->channels; i++) {
        ret = P7885DmaBuildChannel(stream, streamType, i, isRender, chanBytes, nodeBytes, fifoAddr,
            fragmentFrames);
        if (ret != HDF_SUCCESS) {
            return ret;
        }
    }
    P7885DmaIssueChannels(stream, streamType);
    P7885DmaStartGraph(streamType);
    P7885DmaResetStats(stream, streamType);
    AUDIO_DEVICE_LOG_INFO("stream %d running: %u periods of %u byte, node %u, fragment %u frames.",
        streamType, stream->periodCount, periodBytes, nodeBytes, fragmentFrames);
    AUDIO_DEVICE_LOG_INFO("stream %d program: buf 0x%lx ll 0x%lx/0x%lx fifo 0x%lx burst %u.",
        streamType, (unsigned long)stream->bufPhy, (unsigned long)stream->llPhy[0],
        (unsigned long)stream->llPhy[1], (unsigned long)(P7885_VBC_PHY_BASE + fifoAddr),
        stream->cfg[0].src_maxburst);
    return HDF_SUCCESS;
}

/*
 * The position reached before stop: a residue still at the ring start after a
 * whole play means no descriptor was executed.
 */
static int32_t P7885DmaTerminate(struct P7885DmaStream *stream)
{
    uint32_t i;

    stream->paused = false;
    stream->lastPointer = 0;
    /* a fresh start begins a new sample stream, clear the filter memories */
    (void)memset_s(stream->dcPrevIn, sizeof(stream->dcPrevIn), 0, sizeof(stream->dcPrevIn));
    (void)memset_s(stream->dcPrevOut, sizeof(stream->dcPrevOut), 0, sizeof(stream->dcPrevOut));
    /* Re-prime the DC blocker on the next stream. */
    stream->dcPrimed = false;
    g_dmaPtrPrevNs[(stream == &g_captureStream) ? 1U : 0U] = 0;
    g_dmaPtrHold[(stream == &g_captureStream) ? 1U : 0U] = 0;
    if (stream->running) {
        for (i = 0; i < P7885_DMA_CHANNEL_MAX; i++) {
            struct dma_tx_state state;
            enum dma_status status;

            if (stream->chans[i] == NULL) {
                continue;
            }
            (void)memset_s(&state, sizeof(state), 0, sizeof(state));
            status = dmaengine_tx_status(stream->chans[i], stream->cookie[i], &state);
            AUDIO_DEVICE_LOG_INFO("terminate: chan %d status %d residue 0x%x, ring 0x%lx %u B.",
                stream->chans[i]->chan_id, (int32_t)status, (uint32_t)state.residue,
                (unsigned long)stream->bufPhy, stream->bufSize);
            (void)dmaengine_terminate_sync(stream->chans[i]);
        }
        stream->running = false;
    }
    return HDF_SUCCESS;
}

static int32_t DmaDeviceStart(const enum AudioStreamType streamType)
{
    struct P7885DmaStream *stream = P7885DmaGetStream(streamType);
    int32_t ret;

    if (stream == NULL) {
        return HDF_ERR_INVALID_PARAM;
    }
    if ((stream->bufVirt == NULL) || (stream->bufSize == 0U) || (stream->frameSize == 0U)) {
        AUDIO_DEVICE_LOG_ERR("stream %d has no buffer/hw params yet.", streamType);
        return HDF_FAILURE;
    }
    if (P7885DmaGetDevice() != HDF_SUCCESS) {
        return HDF_FAILURE;
    }
    /* a gated access aborts asynchronously, so open the access gate first */
    if (P7885AudioAccessOpen() != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("audio register window is gated, stream %d not started.", streamType);
        return HDF_FAILURE;
    }
    ret = P7885DmaRequestChannels(stream, streamType);
    if (ret != HDF_SUCCESS) {
        return ret;
    }

    /* a restart always starts from a known state */
    ret = P7885DmaTerminate(stream);
    if (ret != HDF_SUCCESS) {
        return ret;
    }

    ret = P7885DmaBuildStream(stream, streamType);
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("build stream %d failed.", streamType);
        return ret;
    }

    AUDIO_DEVICE_LOG_INFO("stream %d start: buffer 0x%lx %u bytes, %u ch frame %u, periods %u.",
        streamType, (unsigned long)stream->bufPhy, stream->bufSize, stream->channels, stream->frameSize,
        (uint32_t)P7885_DMA_PERIOD_COUNT);
    return HDF_SUCCESS;
}

/*
 * The ring buffer is channel contiguous while the upper layer speaks
 * interleaved frames: split (render) or merge (capture) sample by sample.
 */
static void DmaDeinterleave(const struct P7885DmaStream *stream, uint32_t chanOffset, uint32_t frames,
    const char *src)
{
    const uint32_t chanBytes = stream->bufSize / stream->channels;
    char *chan0 = (char *)stream->bufVirt + chanOffset;
    char *chan1 = chan0 + chanBytes;
    uint32_t f;

    if (stream->channels == 1U) {
        (void)memcpy_s(chan0, chanBytes - chanOffset, src, frames * stream->sampleBytes);
        return;
    }

    if (stream->sampleBytes == 2U) {
        const uint16_t *in = (const uint16_t *)src;
        uint16_t *out0 = (uint16_t *)chan0;
        uint16_t *out1 = (uint16_t *)chan1;

        for (f = 0; f < frames; f++) {
            out0[f] = in[f * 2U];
            out1[f] = in[(f * 2U) + 1U];
        }
    } else {
        const uint32_t *in = (const uint32_t *)src;
        uint32_t *out0 = (uint32_t *)chan0;
        uint32_t *out1 = (uint32_t *)chan1;

        for (f = 0; f < frames; f++) {
            out0[f] = in[f * 2U];
            out1[f] = in[(f * 2U) + 1U];
        }
    }
}

static void DmaInterleave(const struct P7885DmaStream *stream, uint32_t chanOffset, uint32_t frames,
    char *dst)
{
    const char *chan0 = (const char *)stream->bufVirt + chanOffset;
    uint32_t f;

    if (stream->channels == 1U) {
        (void)memcpy_s(dst, frames * stream->sampleBytes, chan0, frames * stream->sampleBytes);
        return;
    }

    /* Only the left ADC is connected; mirror it to the right channel so
     * stereo output stays valid. */
    if (stream->sampleBytes == 2U) {
        const uint16_t *in0 = (const uint16_t *)chan0;
        uint16_t *out = (uint16_t *)dst;

        for (f = 0; f < frames; f++) {
            out[f * 2U] = in0[f];
            out[(f * 2U) + 1U] = in0[f];
        }
    } else {
        const uint32_t *in0 = (const uint32_t *)chan0;
        uint32_t *out = (uint32_t *)dst;

        for (f = 0; f < frames; f++) {
            out[f * 2U] = in0[f];
            out[(f * 2U) + 1U] = in0[f];
        }
    }
}

/* ------------------------------------------------------------------------ */
/* capture DC blocker                                                        */
/* ------------------------------------------------------------------------ */

/*
 * One pole DC blocker, y[n] = x[n] - x[n-1] + R*y[n-1], with the pole at
 * P7885_DC_BLOCK_CUTOFF_HZ: a constant capture offset settles within
 * 1/(1-R) samples (about 8 ms).
 */
#define P7885_DC_BLOCK_CUTOFF_HZ 20U
#define P7885_DC_BLOCK_Q         15
/* the kernel headers carry no INT16_MAX / INT32_MAX, spell the limits out */
#define P7885_DC_S16_MAX  32767LL
#define P7885_DC_S16_MIN  (-32768LL)
#define P7885_DC_S32_MAX  2147483647LL
#define P7885_DC_S32_MIN  (-2147483648LL)

/*
 * The first capture block after boot may contain runs of railed samples
 * (+32767 / -32768). Replace each railed sample with the last valid sample;
 * a leading run uses the first valid sample, and an all-railed channel is
 * zeroed.
 */
#define P7885_DMA_START_RAIL_S16 32000
/* Same threshold on the 32-bit sample scale. */
#define P7885_DMA_START_RAIL_S32 (P7885_DMA_START_RAIL_S16 * 65536LL)

static void P7885DmaDropStartBurstS16(int16_t *samples, uint32_t channels, uint32_t frames)
{
    uint32_t ch;
    uint32_t f;
    uint32_t k;

    for (ch = 0; ch < channels; ch++) {
        int32_t hold = 0;
        bool have = false;

        for (k = 0; k < frames; k++) {
            int32_t v = samples[(k * channels) + ch];

            if ((v > -P7885_DMA_START_RAIL_S16) && (v < P7885_DMA_START_RAIL_S16)) {
                hold = v;
                have = true;
                break;
            }
        }
        if (!have) {
            for (f = 0; f < frames; f++) {
                samples[(f * channels) + ch] = 0;
            }
            continue;
        }
        for (f = 0; f < frames; f++) {
            uint32_t idx = (f * channels) + ch;
            int32_t v = samples[idx];

            if ((v <= -P7885_DMA_START_RAIL_S16) || (v >= P7885_DMA_START_RAIL_S16)) {
                samples[idx] = (int16_t)hold;
            } else {
                hold = v;
            }
        }
    }
}

static void P7885DmaDropStartBurstS32(int32_t *samples, uint32_t channels, uint32_t frames)
{
    uint32_t ch;
    uint32_t f;
    uint32_t k;

    for (ch = 0; ch < channels; ch++) {
        int32_t hold = 0;
        bool have = false;

        for (k = 0; k < frames; k++) {
            int64_t v = samples[(k * channels) + ch];

            if ((v > -P7885_DMA_START_RAIL_S32) && (v < P7885_DMA_START_RAIL_S32)) {
                hold = (int32_t)v;
                have = true;
                break;
            }
        }
        if (!have) {
            for (f = 0; f < frames; f++) {
                samples[(f * channels) + ch] = 0;
            }
            continue;
        }
        for (f = 0; f < frames; f++) {
            uint32_t idx = (f * channels) + ch;
            int64_t v = samples[idx];

            if ((v <= -P7885_DMA_START_RAIL_S32) || (v >= P7885_DMA_START_RAIL_S32)) {
                samples[idx] = hold;
            } else {
                hold = (int32_t)v;
            }
        }
    }
}

static void P7885DmaDropStartBurst(const struct P7885DmaStream *stream, char *buffer, uint32_t frames)
{
    if ((stream->channels == 0U) || (stream->channels > P7885_DMA_CHANNEL_MAX) || (frames == 0U)) {
        return;
    }
    if (stream->sampleBytes == 2U) {
        P7885DmaDropStartBurstS16((int16_t *)buffer, stream->channels, frames);
    } else {
        P7885DmaDropStartBurstS32((int32_t *)buffer, stream->channels, frames);
    }
}

static int32_t P7885DmaDcBlockPole(void)
{
    const struct P7885AudioStreamAttr *attr = P7885AudioAttrGet(AUDIO_CAPTURE_STREAM);
    uint32_t rate = (attr->valid && (attr->rate != 0U)) ? attr->rate : P7885_VBC_DEFAULT_RATE;
    /* R = 1 - 2*pi*fc/fs in Q15; 6 stands in for 2*pi to keep R below one */
    uint32_t sub = (6U * P7885_DC_BLOCK_CUTOFF_HZ * (1U << P7885_DC_BLOCK_Q)) / rate;

    sub = (sub == 0U) ? 1U : sub;
    sub = (sub > 32767U) ? 32767U : sub;
    return (int32_t)((1U << P7885_DC_BLOCK_Q) - sub);
}

/*
 * Prime the filter with the first sample of the stream so y[0] = 0. dcPrimed
 * is reset in P7885DmaTerminate and preserved across pause/resume.
 */
static void P7885DmaDcBlockPrime(struct P7885DmaStream *stream, char *buffer, uint32_t frames)
{
    uint32_t ch;

    P7885DmaDropStartBurst(stream, buffer, frames);
    if (stream->sampleBytes == 2U) {
        const int16_t *samples = (const int16_t *)buffer;

        for (ch = 0; ch < stream->channels; ch++) {
            stream->dcPrevIn[ch] = samples[ch];
            stream->dcPrevOut[ch] = 0;
        }
    } else {
        const int32_t *samples = (const int32_t *)buffer;

        for (ch = 0; ch < stream->channels; ch++) {
            stream->dcPrevIn[ch] = samples[ch];
            stream->dcPrevOut[ch] = 0;
        }
    }
}

static void P7885DmaDcBlock(struct P7885DmaStream *stream, char *buffer, uint32_t frames)
{
    const int32_t pole = P7885DmaDcBlockPole();
    uint32_t ch;
    uint32_t f;

    if ((stream->channels == 0U) || (stream->channels > P7885_DMA_CHANNEL_MAX) || (frames == 0U)) {
        return;
    }
    if (!stream->dcPrimed) {
        P7885DmaDcBlockPrime(stream, buffer, frames);
    }
    if (stream->sampleBytes == 2U) {
        int16_t *samples = (int16_t *)buffer;

        for (ch = 0; ch < stream->channels; ch++) {
            int64_t prevIn = stream->dcPrevIn[ch];
            int64_t prevOut = stream->dcPrevOut[ch];

            for (f = 0; f < frames; f++) {
                uint32_t idx = (f * stream->channels) + ch;
                int64_t x = samples[idx];
                int64_t y = x - prevIn + ((prevOut * pole) >> P7885_DC_BLOCK_Q);

                prevIn = x;
                y = (y > P7885_DC_S16_MAX) ? P7885_DC_S16_MAX : y;
                y = (y < P7885_DC_S16_MIN) ? P7885_DC_S16_MIN : y;
                prevOut = y;
                samples[idx] = (int16_t)y;
            }
            stream->dcPrevIn[ch] = (int32_t)prevIn;
            stream->dcPrevOut[ch] = (int32_t)prevOut;
        }
    } else {
        int32_t *samples = (int32_t *)buffer;

        for (ch = 0; ch < stream->channels; ch++) {
            int64_t prevIn = stream->dcPrevIn[ch];
            int64_t prevOut = stream->dcPrevOut[ch];

            for (f = 0; f < frames; f++) {
                uint32_t idx = (f * stream->channels) + ch;
                int64_t x = samples[idx];
                int64_t y = x - prevIn + ((prevOut * pole) >> P7885_DC_BLOCK_Q);

                prevIn = x;
                y = (y > P7885_DC_S32_MAX) ? P7885_DC_S32_MAX : y;
                y = (y < P7885_DC_S32_MIN) ? P7885_DC_S32_MIN : y;
                prevOut = y;
                samples[idx] = (int32_t)y;
            }
            stream->dcPrevIn[ch] = (int32_t)prevIn;
            stream->dcPrevOut[ch] = (int32_t)prevOut;
        }
    }
    stream->dcPrimed = true;
}

static int32_t DmaDeviceWrite(const enum AudioStreamType streamType, uint32_t offset, uint32_t buffSize, char *buffer)
{
    struct P7885DmaStream *stream = P7885DmaGetStream(streamType);
    uint32_t chanOffset;
    uint32_t frames;

    if ((stream == NULL) || (buffer == NULL) || (buffSize == 0U)) {
        AUDIO_DEVICE_LOG_ERR("invalid parameter.");
        return HDF_ERR_INVALID_PARAM;
    }
    if (streamType != AUDIO_RENDER_STREAM) {
        AUDIO_DEVICE_LOG_ERR("write is not valid on stream %d.", streamType);
        return HDF_ERR_INVALID_PARAM;
    }
    if ((stream->bufVirt == NULL) || (stream->frameSize == 0U) ||
        (offset + buffSize > stream->bufSize)) {
        AUDIO_DEVICE_LOG_ERR("write out of buffer: offset %u size %u.", offset, buffSize);
        return HDF_ERR_INVALID_PARAM;
    }
    if (((offset % stream->frameSize) != 0U) || ((buffSize % stream->frameSize) != 0U)) {
        AUDIO_DEVICE_LOG_ERR("unaligned write: offset %u size %u frame %u.", offset, buffSize,
            stream->frameSize);
        return HDF_ERR_INVALID_PARAM;
    }

    chanOffset = offset / stream->channels;
    frames = buffSize / stream->frameSize;
    if ((chanOffset + (frames * stream->sampleBytes)) > (stream->bufSize / stream->channels)) {
        AUDIO_DEVICE_LOG_ERR("write overruns the channel half: offset %u frames %u.", chanOffset, frames);
        return HDF_ERR_INVALID_PARAM;
    }

    DmaDeinterleave(stream, chanOffset, frames, buffer);
    return HDF_SUCCESS;
}

static int32_t DmaDeviceRead(const enum AudioStreamType streamType, uint32_t offset, uint32_t buffSize, char *buffer)
{
    struct P7885DmaStream *stream = P7885DmaGetStream(streamType);
    uint32_t chanOffset;
    uint32_t frames;

    if ((stream == NULL) || (buffer == NULL) || (buffSize == 0U)) {
        AUDIO_DEVICE_LOG_ERR("invalid parameter.");
        return HDF_ERR_INVALID_PARAM;
    }
    if (streamType != AUDIO_CAPTURE_STREAM) {
        AUDIO_DEVICE_LOG_ERR("read is not valid on stream %d.", streamType);
        return HDF_ERR_INVALID_PARAM;
    }
    if ((stream->bufVirt == NULL) || (stream->frameSize == 0U) ||
        (offset + buffSize > stream->bufSize)) {
        AUDIO_DEVICE_LOG_ERR("read out of buffer: offset %u size %u.", offset, buffSize);
        return HDF_ERR_INVALID_PARAM;
    }
    if (((offset % stream->frameSize) != 0U) || ((buffSize % stream->frameSize) != 0U)) {
        AUDIO_DEVICE_LOG_ERR("unaligned read: offset %u size %u frame %u.", offset, buffSize,
            stream->frameSize);
        return HDF_ERR_INVALID_PARAM;
    }

    chanOffset = offset / stream->channels;
    frames = buffSize / stream->frameSize;
    if ((chanOffset + (frames * stream->sampleBytes)) > (stream->bufSize / stream->channels)) {
        AUDIO_DEVICE_LOG_ERR("read overruns the channel half: offset %u frames %u.", chanOffset, frames);
        return HDF_ERR_INVALID_PARAM;
    }

    DmaInterleave(stream, chanOffset, frames, buffer);
    P7885DmaDcBlock(stream, buffer, frames);
    return HDF_SUCCESS;
}

/*
 * The sprd tx_status reports the channel address register as residue, so the
 * ring offset is residue minus the buffer base. A reading outside the channel
 * half is not a position (descriptor finished, paused or sampled mid wrap),
 * so hold the last good pointer and let the next poll resynchronise.
 */
static int32_t P7885DmaPointerGetStatus(const struct P7885DmaStream *stream,
    enum AudioStreamType streamType, uint32_t *pointer, uint32_t *residue, bool *valid)
{
    struct dma_tx_state state;
    enum dma_status status;

    *valid = false;
    (void)memset_s(&state, sizeof(state), 0, sizeof(state));
    status = dmaengine_tx_status(stream->chans[0], stream->cookie[0], &state);
    if (status == DMA_ERROR) {
        AUDIO_DEVICE_LOG_ERR("dma transfer error on stream %d.", streamType);
        return HDF_FAILURE;
    }
    if (status == DMA_COMPLETE) {
        if (g_dmaCompleteWarn < 8U) {
            g_dmaCompleteWarn++;
            AUDIO_DEVICE_LOG_WARNING("stream %d dma completed while marked running, "
                "holding pointer %u.", streamType, stream->lastPointer);
        }
        *pointer = stream->lastPointer;
        return HDF_SUCCESS;
    }
    *residue = (uint32_t)state.residue;
    *valid = true;
    return HDF_SUCCESS;
}

static bool P7885DmaPointerResolveOffset(const struct P7885DmaStream *stream,
    enum AudioStreamType streamType, uint32_t residue, uint32_t *offset, uint32_t *pointer)
{
    uint32_t chanRing = stream->bufSize / stream->channels;

    *offset = residue - (uint32_t)stream->bufPhy;
    if (*offset >= chanRing) {
        if (*offset > chanRing) {
            if (g_dmaResidueWarn < 8U) {
                g_dmaResidueWarn++;
                AUDIO_DEVICE_LOG_WARNING("stream %d residue 0x%x outside ring (buf 0x%lx %u bytes), "
                    "holding pointer %u.", streamType, residue, (unsigned long)stream->bufPhy,
                    stream->bufSize, stream->lastPointer);
            }
            *pointer = stream->lastPointer;
            return false;
        }
        *offset = 0;
    }
    return true;
}

static bool P7885DmaPointerSpeedValid(const struct P7885DmaStream *stream,
    enum AudioStreamType streamType, uint32_t frame, uint32_t ringFrames, uint32_t slot,
    uint64_t now, uint32_t *pointer)
{
    const struct P7885AudioStreamAttr *attr = P7885AudioAttrGet(streamType);
    uint32_t elapsedMs;
    uint32_t delta;
    uint32_t maxAdvance;

    if (!attr->valid || (attr->rate == 0U) || (ringFrames == 0U) || (g_dmaPtrPrevNs[slot] == 0U)) {
        return true;
    }
    elapsedMs = (uint32_t)((now - g_dmaPtrPrevNs[slot]) / 1000000ULL);
    if (elapsedMs > P7885_DMA_PTR_MAX_GAP_MS) {
        g_dmaPtrHold[slot] = 0;
        return true;
    }
    delta = (frame + ringFrames - stream->lastPointer) % ringFrames;
    maxAdvance = ((elapsedMs * attr->rate) / 1000U) * 2U + (ringFrames / 8U) + 1U;
    if ((delta > maxAdvance) && (g_dmaPtrHold[slot] < P7885_DMA_PTR_HOLD_MAX)) {
        g_dmaPtrHold[slot]++;
        if (g_dmaSpeedWarn < 8U) {
            g_dmaSpeedWarn++;
            AUDIO_DEVICE_LOG_WARNING("stream %d position walked %u frames in %u ms, "
                "faster than the stream can drain (%u max): holding %u.",
                streamType, delta, elapsedMs, maxAdvance, stream->lastPointer);
        }
        *pointer = stream->lastPointer;
        return false;
    }
    g_dmaPtrHold[slot] = 0;
    return true;
}

static int32_t DmaDevicePointer(const enum AudioStreamType streamType, uint32_t *pointer)
{
    struct P7885DmaStream *stream = P7885DmaGetStream(streamType);
    uint32_t offset = 0;
    uint32_t residue = 0;
    uint32_t slot;
    uint32_t frame;
    uint32_t ringFrames;
    uint64_t now;
    bool valid = false;
    int32_t ret;

    if ((stream == NULL) || (pointer == NULL)) {
        return HDF_ERR_INVALID_PARAM;
    }
    *pointer = 0;
    if (!stream->running || (stream->chans[0] == NULL) || (stream->frameSize == 0U)) {
        if (g_dmaIdleWarn < 8U) {
            g_dmaIdleWarn++;
            AUDIO_DEVICE_LOG_WARNING("stream %d pointer polled without start: running %d, channel %d, "
                "frame %u.", streamType, (int32_t)stream->running, (stream->chans[0] != NULL),
                stream->frameSize);
        }
        return HDF_SUCCESS;
    }
    ret = P7885DmaPointerGetStatus(stream, streamType, pointer, &residue, &valid);
    if (ret != HDF_SUCCESS) {
        return ret;
    }
    if (!valid || !P7885DmaPointerResolveOffset(stream, streamType, residue, &offset, pointer)) {
        return HDF_SUCCESS;
    }
    frame = offset / stream->sampleBytes;
    slot = (streamType == AUDIO_CAPTURE_STREAM) ? 1U : 0U;
    now = ktime_get_ns();
    ringFrames = stream->bufSize / stream->frameSize;
    if (!P7885DmaPointerSpeedValid(stream, streamType, frame, ringFrames, slot, now, pointer)) {
        return HDF_SUCCESS;
    }
    g_dmaPtrPrevNs[slot] = now;
    stream->lastPointer = frame;
    *pointer = frame;
    return HDF_SUCCESS;
}

static int32_t DmaDevicePause(const enum AudioStreamType streamType)
{
    struct P7885DmaStream *stream = P7885DmaGetStream(streamType);
    uint32_t i;
    int32_t ret = HDF_SUCCESS;

    if (stream == NULL) {
        return HDF_ERR_INVALID_PARAM;
    }
    if (!stream->running || stream->paused) {
        return HDF_SUCCESS;
    }

    /* sprd-dma pauses in place, the ring position survives the pause */
    for (i = 0; i < stream->channels; i++) {
        if (stream->chans[i] == NULL) {
            continue;
        }
        if (dmaengine_pause(stream->chans[i]) != 0) {
            AUDIO_DEVICE_LOG_ERR("pause channel %u of stream %d failed.", i, streamType);
            ret = HDF_FAILURE;
        }
    }
    if (ret == HDF_SUCCESS) {
        stream->paused = true;
        AUDIO_DEVICE_LOG_INFO("stream %d paused, ring keeps its position.", streamType);
    }
    return ret;
}

static int32_t DmaDeviceResume(const enum AudioStreamType streamType)
{
    struct P7885DmaStream *stream = P7885DmaGetStream(streamType);
    uint32_t i;
    int32_t ret = HDF_SUCCESS;

    if (stream == NULL) {
        return HDF_ERR_INVALID_PARAM;
    }
    if (!stream->paused) {
        /* nothing to resume, a fresh start rebuilds the link list */
        return stream->running ? HDF_SUCCESS : DmaDeviceStart(streamType);
    }

    for (i = 0; i < stream->channels; i++) {
        if (stream->chans[i] == NULL) {
            continue;
        }
        if (dmaengine_resume(stream->chans[i]) != 0) {
            AUDIO_DEVICE_LOG_ERR("resume channel %u of stream %d failed.", i, streamType);
            ret = HDF_FAILURE;
        }
    }
    if (ret == HDF_SUCCESS) {
        stream->paused = false;
        AUDIO_DEVICE_LOG_INFO("stream %d resumed.", streamType);
    }
    return ret;
}

static int32_t DmaDeviceStop(const enum AudioStreamType streamType)
{
    struct P7885DmaStream *stream = P7885DmaGetStream(streamType);

    if (stream == NULL) {
        return HDF_ERR_INVALID_PARAM;
    }
    (void)P7885DmaTerminate(stream);
    g_dmaResidueWarn = 0;
    AUDIO_DEVICE_LOG_INFO("stream %d stopped, channels terminated.", streamType);
    return HDF_SUCCESS;
}

static int32_t DmaDeviceRelease(void)
{
    uint32_t i;

    (void)P7885DmaTerminate(&g_renderStream);
    (void)P7885DmaTerminate(&g_captureStream);

    P7885DmaFreeDescriptors(&g_renderStream);
    P7885DmaFreeDescriptors(&g_captureStream);

    for (i = 0; i < P7885_DMA_CHANNEL_MAX; i++) {
        if (g_renderStream.chans[i] != NULL) {
            dma_release_channel(g_renderStream.chans[i]);
            g_renderStream.chans[i] = NULL;
        }
        if (g_captureStream.chans[i] != NULL) {
            dma_release_channel(g_captureStream.chans[i]);
            g_captureStream.chans[i] = NULL;
        }
    }

    (void)DmaDeviceBufFree(AUDIO_RENDER_STREAM);
    (void)DmaDeviceBufFree(AUDIO_CAPTURE_STREAM);

    if (g_pcmNode != NULL) {
        of_node_put(g_pcmNode);
        g_pcmNode = NULL;
    }
    g_pcmDev = NULL;
    g_dmaResidueWarn = 0;
    AUDIO_DEVICE_LOG_INFO("dma driver released.");
    return HDF_SUCCESS;
}

static struct DmaDeviceOps g_p7885DmaOps = {
    .DmaInit = DmaDeviceInit,
    .DmaBufAlloc = DmaDeviceBufAlloc,
    .DmaBufFree = DmaDeviceBufFree,
    .DmaPrep = DmaDevicePrep,
    .DmaPointer = DmaDevicePointer,
    .DmaConfigHwParams = DmaDeviceConfigHwParams,
    .DmaStart = DmaDeviceStart,
    .DmaWrite = DmaDeviceWrite,
    .DmaRead = DmaDeviceRead,
    .DmaPause = DmaDevicePause,
    .DmaResume = DmaDeviceResume,
    .DmaStop = DmaDeviceStop,
    .DmaRelease = DmaDeviceRelease,
};

static struct DmaDevice g_p7885DmaDevice = {
    .ops = &g_p7885DmaOps,
};

static int32_t DmaDriverInit(struct HdfDeviceObject *device)
{
    if (device == NULL) {
        AUDIO_DEVICE_LOG_ERR("device is NULL.");
        return HDF_ERR_INVALID_PARAM;
    }

    device->priv = (void *)&g_p7885DmaDevice;
    AUDIO_DEVICE_LOG_INFO("p7885 UADM DMA driver registered.");
    return HDF_SUCCESS;
}

struct HdfDriverEntry g_p7885DmaDriverEntry = {
    .moduleVersion = 1,
    .moduleName = "P7885_DMA_PRIMARY",
    .Bind = AudioDmaDriverBind,
    .Init = DmaDriverInit,
    .Release = AudioDmaDriverRelease,
};
HDF_INIT(g_p7885DmaDriverEntry);
