/*
 * Copyright (c) 2026 SwanLink (Jiangsu) Technology Development Co., LTD.
 *
 * HDF is dual licensed: you can use it either under the terms of
 * the GPL, or the BSD license, at your option.
 * See the LICENSE file in the root of this repository for complete details.
 */

/*
 * P7885 (Unisoc wukong100) VBC DAI driver.
 *
 * Drives the "normal AP01" path of the Unisoc VBC v4 front end directly
 * through the VBC phy AP registers (the vendor ap_vbc_* helpers are not
 * exported), with the address and span taken from the dts "reg" of the vbc
 * node:
 *
 *   HwParams : FIFO watermark -> data format -> (capture) AP01 AD SRC on
 *   Start    : FIFO clear -> (playback) FIFO pre fill -> AP FIFO enable ->
 *              AP DMA channel enable
 *   Stop     : AP DMA channel disable -> AP FIFO enable off
 *
 * The AGCP audio access gate is opened by DaiGetBase() because the dai comes
 * up before the codec. Only AP01 playback/capture is handled.
 *
 * Data width: the AP FIFO moves whole 32 bit words, so only 16 bit
 * (VBC_DAT_L16) and 32 bit (VBC_DAT_H24) are accepted; packed 24 bit PCM is
 * rejected in DaiFormatToVbcFormat().
 */

#include <linux/delay.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>

#include "audio_common.h"
#include "audio_driver_log.h"
#include "dai_driver_interface.h"
#include "hdf_base.h"
#include "osal_io.h"
#include "osal_mutex.h"
#include "p7885_uadm_audio.h"
#include "p7885_uadm_vbc_dsp.h"

#define HDF_LOG_TAG p7885_dai_audio

/* published to the dma driver through p7885_uadm_audio.h, one entry per direction */
struct P7885AudioStreamAttr g_p7885AudioAttr[P7885_AUDIO_ATTR_COUNT] = {{0}};

static void __iomem *g_vbcBase = NULL;
static unsigned long g_vbcPhyBase = P7885_VBC_PHY_BASE;
static uint32_t g_vbcPhySize = P7885_VBC_PHY_SIZE;
static struct platform_device *g_vbcPdev = NULL;
static bool g_vbcPmHeld = false;
static bool g_vbcBound = false;
static struct OsalMutex g_daiMutex;
static bool g_daiMutexReady = false;

/* last accepted stream settings, used to restore a paused stream */
struct P7885DaiStreamState {
    bool configured;
    uint32_t channels;
    uint32_t rate;
    uint32_t sampleBytes;
    uint32_t dataFormat;    /* VBC FIFO dat_fmt, restored after dsp STARTUP resets it */
};

static struct P7885DaiStreamState g_renderState = {0};
static struct P7885DaiStreamState g_captureState = {0};

static struct P7885DaiStreamState *DaiGetStreamState(enum AudioStreamType streamType)
{
    if (streamType == AUDIO_RENDER_STREAM) {
        return &g_renderState;
    }
    if (streamType == AUDIO_CAPTURE_STREAM) {
        return &g_captureState;
    }
    return NULL;
}

/*
 * Bind the vbc platform device: take the AP window address/span from its
 * "reg" and hold the AGDSP power domain with pm_runtime for the driver
 * lifetime (the vendor driver resumes it per access). HDF_FAILURE is
 * returned only when a bound driver owns the domain and refused to resume.
 */
static int32_t DaiVbcBindDevice(void)
{
    struct platform_device *pdev = NULL;
    struct device_node *node = NULL;
    struct resource res;

    if (g_vbcBound) {
        if (g_vbcPdev != NULL) {
            /* Re-checked on every start: an autosuspend dropping the domain
             * silently would leave the fifo write port dead. */
            AUDIO_DEVICE_LOG_INFO("vbc still bound (driver %s, pm %s suspended %d), hold reused.",
                (g_vbcPdev->dev.driver != NULL) ? g_vbcPdev->dev.driver->name : "<none>",
                pm_runtime_enabled(&g_vbcPdev->dev) ? "enabled" : "disabled",
                (int32_t)pm_runtime_status_suspended(&g_vbcPdev->dev));
        }
        return HDF_SUCCESS;
    }

    node = of_find_compatible_node(NULL, NULL, P7885_VBC_DTS_COMPATIBLE);
    if (node == NULL) {
        node = of_find_node_by_path(P7885_VBC_DTS_PATH);
    }
    if (node == NULL) {
        AUDIO_DEVICE_LOG_WARNING("vbc dts node not found, use 0x%lx as the ap window.",
            g_vbcPhyBase);
        return HDF_SUCCESS;
    }

    if (of_address_to_resource(node, 0, &res) == 0) {
        g_vbcPhyBase = (unsigned long)res.start;
        g_vbcPhySize = (uint32_t)resource_size(&res);
        if (g_vbcPhySize == 0U) {
            g_vbcPhySize = P7885_VBC_PHY_SIZE;
        }
        if (g_vbcPhyBase != P7885_VBC_PHY_BASE) {
            /* warn when the dts base drifts from the dma driver's compile time base */
            AUDIO_DEVICE_LOG_WARNING("vbc node base 0x%lx differs from dma base 0x%lx.",
                g_vbcPhyBase, P7885_VBC_PHY_BASE);
        }
    } else {
        AUDIO_DEVICE_LOG_WARNING("vbc node has no usable reg, use 0x%lx.", g_vbcPhyBase);
    }

    pdev = of_find_device_by_node(node);
    of_node_put(node);
    if (pdev == NULL) {
        AUDIO_DEVICE_LOG_WARNING("vbc platform device is not registered, skip pm hold.");
        return HDF_SUCCESS;
    }

    if (pm_runtime_get_sync(&pdev->dev) < 0) {
        /* -EACCES means runtime pm is disabled (no bound driver): nothing can
         * suspend the block, drop the references of the failed call. */
        (void)pm_runtime_put_noidle(&pdev->dev);
        if (pdev->dev.driver == NULL) {
            /* No bound driver means no runtime_resume, so no vbc function
             * clock is enabled at this node. */
            put_device(&pdev->dev);
            AUDIO_DEVICE_LOG_WARNING("vbc node has no driver bound: pm hold skipped and no vbc "
                "clock is enabled at this node, the fifo write port may stay dead.");
            return HDF_SUCCESS;
        }

        /* A driver owns the domain and refused to resume: do not touch the window. */
        put_device(&pdev->dev);
        AUDIO_DEVICE_LOG_ERR("vbc pm runtime hold failed, vbc window stays untouched.");
        return HDF_FAILURE;
    }

    g_vbcPmHeld = true;
    g_vbcPdev = pdev;
    g_vbcBound = true;
    /* The vendor normal-AP01 scene takes pm on the codec device; this path
     * holds pm on the vbc node and arms the AGDSP from vbc_dsp. */
    AUDIO_DEVICE_LOG_INFO("vbc bound at 0x%lx span 0x%x, pm hold %d (driver %s, pm %s suspended %d awake %d): "
        "dsp arm is issued from the vbc_dsp layer.",
        g_vbcPhyBase, g_vbcPhySize, (int32_t)g_vbcPmHeld,
        (pdev->dev.driver != NULL) ? pdev->dev.driver->name : "<none>",
        pm_runtime_enabled(&pdev->dev) ? "enabled" : "disabled",
        (int32_t)pm_runtime_status_suspended(&pdev->dev),
        P7885AudioPowered() ? 1 : 0);
    return HDF_SUCCESS;
}

static void DaiVbcUnbindDevice(void)
{
    if (g_vbcPdev == NULL) {
        return;
    }
    if (g_vbcPmHeld) {
        (void)pm_runtime_put_sync(&g_vbcPdev->dev);
        g_vbcPmHeld = false;
    }
    /* of_find_device_by_node() owns one reference, drop it here */
    put_device(&g_vbcPdev->dev);
    g_vbcPdev = NULL;
}

static void __iomem *DaiGetBase(void)
{
    if (g_vbcBase != NULL) {
        return g_vbcBase;
    }

    /* Prove the window is reachable before the first access. The dai is
     * initialised before the codec, so the gate has to be opened here. */
    if (P7885AudioAccessOpen() != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("audio access gate is not available, vbc window stays untouched.");
        return NULL;
    }

    g_vbcBase = (void __iomem *)OsalIoRemap(g_vbcPhyBase, g_vbcPhySize);
    if (g_vbcBase == NULL) {
        AUDIO_DEVICE_LOG_ERR("map vbc phy 0x%lx failed.", g_vbcPhyBase);
        return NULL;
    }
    return g_vbcBase;
}

/* ------------------------------------------------------------------------ */
/* register helpers                                                          */
/* ------------------------------------------------------------------------ */

static bool DaiIsValidReg(uint32_t reg)
{
    if (reg >= g_vbcPhySize) {
        AUDIO_DEVICE_LOG_ERR("vbc reg 0x%x is out of range.", reg);
        return false;
    }
    /* the AP window is 32bit aligned only, keep the accesses word sized */
    if ((reg & 0x3U) != 0U) {
        AUDIO_DEVICE_LOG_ERR("vbc reg 0x%x is not word aligned.", reg);
        return false;
    }
    return true;
}

static int32_t DaiDeviceRead(uint32_t reg, uint32_t *value)
{
    void __iomem *base = DaiGetBase();

    if (value == NULL) {
        return HDF_ERR_INVALID_PARAM;
    }
    if ((base == NULL) || !DaiIsValidReg(reg)) {
        return HDF_FAILURE;
    }

    *value = (uint32_t)readl(base + reg);
    return HDF_SUCCESS;
}

static int32_t DaiDeviceWrite(uint32_t reg, uint32_t value)
{
    void __iomem *base = DaiGetBase();

    if ((base == NULL) || !DaiIsValidReg(reg)) {
        return HDF_FAILURE;
    }

    writel(value, base + reg);
    return HDF_SUCCESS;
}

static int32_t DaiDeviceUpdateBits(uint32_t reg, uint32_t mask, uint32_t value)
{
    void __iomem *base = DaiGetBase();
    uint32_t oldValue;
    uint32_t newValue;

    if ((base == NULL) || !DaiIsValidReg(reg)) {
        return HDF_FAILURE;
    }

    oldValue = (uint32_t)readl(base + reg);
    newValue = (oldValue & ~mask) | (value & mask);
    writel(newValue, base + reg);
    (void)readl(base + reg); /* flush the posted write before returning */
    return HDF_SUCCESS;
}

/* ------------------------------------------------------------------------ */
/* format / rate mapping                                                     */
/* ------------------------------------------------------------------------ */

static int32_t DaiFormatToVbcFormat(uint32_t format, uint32_t *sampleBytes, uint32_t *dataFormat)
{
    if ((sampleBytes == NULL) || (dataFormat == NULL)) {
        return HDF_ERR_INVALID_PARAM;
    }

    switch (format) {
        case AUDIO_FORMAT_TYPE_PCM_16_BIT:
            *sampleBytes = 2;
            *dataFormat = (uint32_t)P7885_VBC_DAT_L16;
            break;
        case AUDIO_FORMAT_TYPE_PCM_32_BIT:
            /* the 24 bit dac takes the high bits of the 32 bit word */
            *sampleBytes = 4;
            *dataFormat = (uint32_t)P7885_VBC_DAT_H24;
            break;
        case AUDIO_FORMAT_TYPE_PCM_24_BIT:
            /* UADM models 24 bit as a packed 3 byte sample, the AP FIFO needs a
             * whole 32 bit word per sample, so this layout cannot be fed */
            AUDIO_DEVICE_LOG_ERR("pcm 24 bit is not supported, use 16 or 32 bit.");
            return HDF_ERR_NOT_SUPPORT;
        default:
            AUDIO_DEVICE_LOG_ERR("format %u is not supported by vbc ap01.", format);
            return HDF_ERR_NOT_SUPPORT;
    }
    return HDF_SUCCESS;
}

static uint32_t DaiRateToSrcMode(uint32_t rate)
{
    switch (rate) {
        case 48000:
            return (uint32_t)P7885_SRC_MODE_48000;
        case 44100:
            return (uint32_t)P7885_SRC_MODE_44100;
        case 32000:
            return (uint32_t)P7885_SRC_MODE_32000;
        case 24000:
            return (uint32_t)P7885_SRC_MODE_24000;
        case 22050:
            return (uint32_t)P7885_SRC_MODE_22050;
        case 16000:
            return (uint32_t)P7885_SRC_MODE_16000;
        case 12000:
            return (uint32_t)P7885_SRC_MODE_12000;
        case 11025:
            return (uint32_t)P7885_SRC_MODE_11025;
        case 9600:
            return (uint32_t)P7885_SRC_MODE_NA;
        case 8000:
            return (uint32_t)P7885_SRC_MODE_8000;
        case 96000:
            return (uint32_t)P7885_SRC_MODE_96000;
        case 192000:
            return (uint32_t)P7885_SRC_MODE_192000;
        default:
            AUDIO_DEVICE_LOG_ERR("rate %u is not handled, fall back to 48000.", rate);
            return (uint32_t)P7885_SRC_MODE_48000;
    }
}

/* Capture FIFO requests follow the record watermark scaled with the rate;
 * the value must stay even so the L/R pair requests whole frames. */
static uint32_t DaiCaptureWatermark(uint32_t rate)
{
    uint32_t watermark;

    if (rate == 0U) {
        rate = P7885_VBC_DEFAULT_RATE;
    }
    watermark = (rate * P7885_VBC_AUDREC01_FULL_WATERMARK) / P7885_VBC_DEFAULT_RATE;
    return watermark & ~1U;
}

/* ------------------------------------------------------------------------ */
/* dai ops                                                                   */
/* ------------------------------------------------------------------------ */

static int32_t DaiDeviceInit(char *serviceName)
{
    int32_t ret;

    (void)serviceName;

    if (!g_daiMutexReady) {
        ret = OsalMutexInit(&g_daiMutex);
        if (ret != HDF_SUCCESS) {
            AUDIO_DEVICE_LOG_ERR("init mutex failed, ret = %d.", ret);
            return ret;
        }
        g_daiMutexReady = true;
    }

    ret = DaiVbcBindDevice();
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("bind vbc failed, ret = %d.", ret);
        return ret;
    }
    if (DaiGetBase() == NULL) {
        return HDF_FAILURE;
    }

    /* start from a quiet controller, like the vendor driver */
    (void)DaiDeviceWrite(P7885_VBC_AUD_DMA_EN, 0);
    (void)DaiDeviceWrite(P7885_VBC_AUD_EN, 0);
    (void)DaiDeviceWrite(P7885_VBC_AUD_SRC_CTRL, 0);
    (void)DaiDeviceWrite(P7885_VBC_AUD_CLR,
        (uint32_t)P7885_VBC_AUDPLY_FIFO_CLR | (uint32_t)P7885_VBC_AUDRCD_FIFO_CLR);
    udelay(10);

    /* first access after the gate opened, a dropped write shows up here */
    {
        uint32_t dmaEn = 0;
        uint32_t en = 0;
        uint32_t src = 0;

        (void)DaiDeviceRead(P7885_VBC_AUD_DMA_EN, &dmaEn);
        (void)DaiDeviceRead(P7885_VBC_AUD_EN, &en);
        (void)DaiDeviceRead(P7885_VBC_AUD_SRC_CTRL, &src);
        AUDIO_DEVICE_LOG_INFO("controller reset readback: dma_en 0x%08x en 0x%08x src 0x%08x%s.",
            dmaEn, en, src, ((dmaEn == 0U) && (en == 0U) && (src == 0U)) ? " ok" : " MISMATCH");
    }

    AUDIO_DEVICE_LOG_INFO("vbc phy mapped at 0x%lx, size %u, controller reset to idle.",
        g_vbcPhyBase, g_vbcPhySize);
    return HDF_SUCCESS;
}

static int32_t DaiDeviceStartup(enum AudioStreamType streamType)
{
    struct P7885DaiStreamState *state = DaiGetStreamState(streamType);

    if (state == NULL) {
        AUDIO_DEVICE_LOG_ERR("streamType %d is invalid.", streamType);
        return HDF_ERR_INVALID_PARAM;
    }

    /* the vendor ap_startup is a no-op for the normal scene */
    state->configured = false;
    AUDIO_DEVICE_LOG_INFO("stream %d startup, state back to unconfigured.", streamType);
    return HDF_SUCCESS;
}

static int32_t DaiDeviceHwParams(enum AudioStreamType streamType, uint32_t channels, uint32_t rate, uint32_t format)
{
    struct P7885DaiStreamState *state = DaiGetStreamState(streamType);
    uint32_t sampleBytes = 0;
    uint32_t dataFormat = 0;
    uint32_t watermark;
    uint32_t value;
    int32_t ret;

    if (state == NULL) {
        AUDIO_DEVICE_LOG_ERR("streamType %d is invalid.", streamType);
        return HDF_ERR_INVALID_PARAM;
    }
    if ((channels == 0U) || (channels > 2U) || (rate == 0U)) {
        AUDIO_DEVICE_LOG_ERR("invalid hw params channels %u rate %u.", channels, rate);
        return HDF_ERR_INVALID_PARAM;
    }

    ret = DaiFormatToVbcFormat(format, &sampleBytes, &dataFormat);
    if (ret != HDF_SUCCESS) {
        return ret;
    }

    if (!g_daiMutexReady) {
        AUDIO_DEVICE_LOG_ERR("dai is not initialized.");
        return HDF_FAILURE;
    }
    (void)OsalMutexLock(&g_daiMutex);

    if (streamType == AUDIO_RENDER_STREAM) {
        /* empty level watermark, requests are raised below it */
        watermark = P7885_VBC_AUDPLY01_EMPTY_WATERMARK;
        ret = DaiDeviceUpdateBits(P7885_VBC_AUDPLY_FIFO_CTRL,
            P7885_VBC_FIFO_EMPTY_LVL_MASK, watermark);
        if (ret == HDF_SUCCESS) {
            value = dataFormat << P7885_VBC_FIFO_DAT_FMT_SHIFT;
            ret = DaiDeviceUpdateBits(P7885_VBC_AUDPLY_FIFO_CTRL,
                P7885_VBC_FIFO_DAT_FMT_MASK, value);
        }
    } else {
        watermark = DaiCaptureWatermark(rate);
        ret = DaiDeviceUpdateBits(P7885_VBC_AUDRCD_FIFO_CTRL,
            P7885_VBC_FIFO_FULL_LVL_MASK, watermark << P7885_VBC_FIFO_FULL_LVL_SHIFT);
        if (ret == HDF_SUCCESS) {
            value = dataFormat << P7885_VBC_FIFO_DAT_FMT_SHIFT;
            ret = DaiDeviceUpdateBits(P7885_VBC_AUDRCD_FIFO_CTRL,
                P7885_VBC_FIFO_DAT_FMT_MASK, value);
        }
        if (ret == HDF_SUCCESS) {
            /* AP01 capture goes through the record side src (ad_src) */
            value = DaiRateToSrcMode(rate) << P7885_VBC_AUDPLY_SRC_MODE_SHIFT;
            ret = DaiDeviceUpdateBits(P7885_VBC_AUD_SRC_CTRL,
                P7885_VBC_AUDPLY_SRC_MODE_MASK, value);
        }
        if (ret == HDF_SUCCESS) {
            /* Mono capture enables AP01 source 0 only; stereo enables both. */
            uint32_t srcMask = (uint32_t)P7885_VBC_AP01_RCD_SRC_EN_0 |
                (uint32_t)P7885_VBC_AP01_RCD_SRC_EN_1;
            uint32_t srcBits = (channels == 1U) ? (uint32_t)P7885_VBC_AP01_RCD_SRC_EN_0 : srcMask;

            ret = DaiDeviceUpdateBits(P7885_VBC_AUD_EN, srcMask, srcBits);
        }
    }

    (void)OsalMutexUnlock(&g_daiMutex);
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("program vbc hw params failed.");
        return ret;
    }

    /* Read back the programming: a dropped write or a wrong mask would leave
     * the fifo with the wrong format/watermark and never raise a request. */
    {
        uint32_t plyCtrl = 0;
        uint32_t rcdCtrl = 0;
        uint32_t srcCtrl = 0;
        uint32_t en = 0;
        uint32_t rbLvl;
        uint32_t rbFmt;
        uint32_t rbMode;
        uint32_t wantMode = 0;

        (void)DaiDeviceRead(P7885_VBC_AUDPLY_FIFO_CTRL, &plyCtrl);
        (void)DaiDeviceRead(P7885_VBC_AUDRCD_FIFO_CTRL, &rcdCtrl);
        (void)DaiDeviceRead(P7885_VBC_AUD_SRC_CTRL, &srcCtrl);
        (void)DaiDeviceRead(P7885_VBC_AUD_EN, &en);
        if (streamType == AUDIO_RENDER_STREAM) {
            rbLvl = plyCtrl & P7885_VBC_FIFO_EMPTY_LVL_MASK;
            rbFmt = (plyCtrl & P7885_VBC_FIFO_DAT_FMT_MASK) >> P7885_VBC_FIFO_DAT_FMT_SHIFT;
            rbMode = 0;
        } else {
            rbLvl = (rcdCtrl & P7885_VBC_FIFO_FULL_LVL_MASK) >> P7885_VBC_FIFO_FULL_LVL_SHIFT;
            rbFmt = (rcdCtrl & P7885_VBC_FIFO_DAT_FMT_MASK) >> P7885_VBC_FIFO_DAT_FMT_SHIFT;
            rbMode = (srcCtrl & P7885_VBC_AUDPLY_SRC_MODE_MASK) >> P7885_VBC_AUDPLY_SRC_MODE_SHIFT;
            wantMode = DaiRateToSrcMode(rate);
        }
        AUDIO_DEVICE_LOG_INFO("stream %d hw_params readback: ply_ctrl 0x%08x rcd_ctrl 0x%08x "
            "src 0x%08x en 0x%08x: lvl %u (want %u) fmt %u (want %u) src_mode %u (want %u).",
            streamType, plyCtrl, rcdCtrl, srcCtrl, en, rbLvl, watermark, rbFmt, dataFormat,
            rbMode, wantMode);
        if ((rbLvl != watermark) || (rbFmt != dataFormat) || (rbMode != wantMode)) {
            AUDIO_DEVICE_LOG_WARNING("stream %d hw_params readback mismatch, the block did not "
                "latch the watermark / format.", streamType);
        }
    }

    state->channels = channels;
    state->rate = rate;
    state->sampleBytes = sampleBytes;
    state->dataFormat = dataFormat;
    state->configured = true;
    P7885AudioAttrPublish(streamType, channels, rate, sampleBytes);

    AUDIO_DEVICE_LOG_INFO("stream %d channels %u rate %u sampleBytes %u watermark %u.",
        streamType, channels, rate, sampleBytes, watermark);
    return HDF_SUCCESS;
}

static int32_t DaiFifoClear(enum AudioStreamType streamType)
{
    uint32_t bit = (streamType == AUDIO_RENDER_STREAM) ?
        (uint32_t)P7885_VBC_AUDPLY_FIFO_CLR : (uint32_t)P7885_VBC_AUDRCD_FIFO_CLR;
    uint32_t value = 0;
    int32_t ret;

    ret = DaiDeviceUpdateBits(P7885_VBC_AUD_CLR, bit, bit);
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("stream %d fifo clear failed, ret = %d.", streamType, ret);
        return ret;
    }
    udelay(10);

    /* the clear bit is a self clearing pulse, make sure the fifo really got it */
    if ((DaiDeviceRead(P7885_VBC_AUD_CLR, &value) == HDF_SUCCESS) && ((value & bit) != 0U)) {
        AUDIO_DEVICE_LOG_WARNING("vbc fifo clear bit 0x%x did not self clear, clr 0x%x.", bit, value);
    }
    AUDIO_DEVICE_LOG_INFO("stream %d fifo cleared, clr 0x%x.", streamType, value);
    return HDF_SUCCESS;
}

static void DaiPlaybackPreFill(void)
{
    /* Vendor pre-fills both AP01 playback fifos before enabling them so the
     * first dma request finds an entry and no underrun occurs. */
    (void)DaiDeviceWrite(P7885_VBC_AUDPLY_FIFO_WR_0, 0);
    (void)DaiDeviceWrite(P7885_VBC_AUDPLY_FIFO_WR_1, 0);
}

/* Probe the write port now that the fifo is enabled: a clockless write side
 * accepts the word on the bus and silently keeps the write pointer. A zero
 * sample is written on purpose: if it lands it is silence, not noise. */
static void DaiProbeWritePort(const char *tag)
{
    uint32_t before0 = 0;
    uint32_t before1 = 0;
    uint32_t after0 = 0;
    uint32_t after1 = 0;
    uint32_t addrBefore0;
    uint32_t addrBefore1;
    uint32_t addrAfter0;
    uint32_t addrAfter1;
    uint32_t word;

    if ((DaiDeviceRead(P7885_VBC_AUDPLY_FIFO0_STS, &before0) != HDF_SUCCESS) ||
        (DaiDeviceRead(P7885_VBC_AUDPLY_FIFO1_STS, &before1) != HDF_SUCCESS)) {
        return;
    }
    /* Several words, not one: a single entry could be drained before the
     * status is read back and look frozen. */
    for (word = 0; word < P7885_VBC_PROBE_WORDS; word++) {
        (void)DaiDeviceWrite(P7885_VBC_AUDPLY_FIFO_WR_0, 0);
        (void)DaiDeviceWrite(P7885_VBC_AUDPLY_FIFO_WR_1, 0);
    }
    if ((DaiDeviceRead(P7885_VBC_AUDPLY_FIFO0_STS, &after0) != HDF_SUCCESS) ||
        (DaiDeviceRead(P7885_VBC_AUDPLY_FIFO1_STS, &after1) != HDF_SUCCESS)) {
        return;
    }

    addrBefore0 = before0 & P7885_VBC_FIFO_STS_ADDR_W_MASK;
    addrBefore1 = before1 & P7885_VBC_FIFO_STS_ADDR_W_MASK;
    addrAfter0 = after0 & P7885_VBC_FIFO_STS_ADDR_W_MASK;
    addrAfter1 = after1 & P7885_VBC_FIFO_STS_ADDR_W_MASK;

    if ((after0 == before0) && (after1 == before1)) {
        uint32_t src = 0;
        uint32_t chnl = 0;
        uint32_t plyCtrl = 0;

        (void)DaiDeviceRead(P7885_VBC_AUD_SRC_CTRL, &src);
        (void)DaiDeviceRead(P7885_VBC_AUD_CHNL_INT_SEL, &chnl);
        (void)DaiDeviceRead(P7885_VBC_AUDPLY_FIFO_CTRL, &plyCtrl);
        AUDIO_DEVICE_LOG_ERR("[%s] fifo write port stuck: addr_w %u/%u, sts 0x%08x/0x%08x "
            "unchanged after %u cpu words, the vbc write side accepts nothing.",
            tag, addrBefore0, addrBefore1, after0, after1, (uint32_t)P7885_VBC_PROBE_WORDS);
        /* Dump routing at the instant the port is proven dead: expected
         * chnl_sel 0 and src mode 0 for playback. */
        AUDIO_DEVICE_LOG_ERR("[%s] fifo dead context: src 0x%08x chnl_sel 0x%08x ply_ctrl 0x%08x "
            "rd %u/%u: routing looks correct (want chnl_sel 0), suspect vbc clock or missing "
            "dsp arm rather than these registers.",
            tag, src, chnl, plyCtrl,
            (before0 >> P7885_VBC_FIFO_STS_ADDR_R_SHIFT) & P7885_VBC_FIFO_STS_ADDR_R_MASK,
            (before1 >> P7885_VBC_FIFO_STS_ADDR_R_SHIFT) & P7885_VBC_FIFO_STS_ADDR_R_MASK);
    } else {
        AUDIO_DEVICE_LOG_INFO("[%s] fifo write port alive: addr_w %u->%u (+%u) and %u->%u (+%u) "
            "over %u cpu words, sts 0x%08x->0x%08x and 0x%08x->0x%08x.", tag,
            addrBefore0, addrAfter0, (addrAfter0 - addrBefore0),
            addrBefore1, addrAfter1, (addrAfter1 - addrBefore1),
            (uint32_t)P7885_VBC_PROBE_WORDS, before0, after0, before1, after1);
    }
}

static int32_t DaiFifoEnable(enum AudioStreamType streamType, bool enable)
{
    struct P7885DaiStreamState *state = DaiGetStreamState(streamType);
    uint32_t allBits = (streamType == AUDIO_RENDER_STREAM) ?
        ((uint32_t)P7885_VBC_AUDPLY_AP_FIFO0_EN | (uint32_t)P7885_VBC_AUDPLY_AP_FIFO1_EN) :
        ((uint32_t)P7885_VBC_AUDRCD_AP_FIFO0_EN | (uint32_t)P7885_VBC_AUDRCD_AP_FIFO1_EN);
    uint32_t bits = allBits;
    uint32_t en = 0;
    int32_t ret;

    /* Mono capture uses FIFO0 only; stereo uses both FIFOs. */
    if (enable && (streamType == AUDIO_CAPTURE_STREAM) && (state != NULL) && (state->channels == 1U)) {
        bits = (uint32_t)P7885_VBC_AUDRCD_AP_FIFO0_EN;
    }
    ret = DaiDeviceUpdateBits(P7885_VBC_AUD_EN, allBits, enable ? bits : 0U);
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("stream %d fifo enable %d failed, ret = %d.",
            streamType, (int32_t)enable, ret);
        return ret;
    }

    /* a bit that does not stick means the block dropped the write */
    if (DaiDeviceRead(P7885_VBC_AUD_EN, &en) != HDF_SUCCESS) {
        return HDF_FAILURE;
    }
    if (enable) {
        AUDIO_DEVICE_LOG_INFO("stream %d fifo enable on: en 0x%08x bits 0x%x%s.",
            streamType, en, bits, ((en & bits) == bits) ? " ok" : " MISSING");
    } else {
        AUDIO_DEVICE_LOG_INFO("stream %d fifo enable off: en 0x%08x bits 0x%x%s.",
            streamType, en, bits, ((en & bits) == 0U) ? " ok" : " STILL SET");
    }
    return HDF_SUCCESS;
}

static int32_t DaiDmaChannelEnable(enum AudioStreamType streamType, bool enable)
{
    struct P7885DaiStreamState *state = DaiGetStreamState(streamType);
    uint32_t allBits = (streamType == AUDIO_RENDER_STREAM) ?
        ((uint32_t)P7885_VBC_AUDPLY_DMA_DA0_EN | (uint32_t)P7885_VBC_AUDPLY_DMA_DA1_EN) :
        ((uint32_t)P7885_VBC_AUDRCD_DMA_AD0_EN | (uint32_t)P7885_VBC_AUDRCD_DMA_AD1_EN);
    uint32_t bits = allBits;
    uint32_t dmaEn = 0;
    int32_t ret;

    /* Mono capture uses DMA channel 0 only; stereo uses both channels. */
    if (enable && (streamType == AUDIO_CAPTURE_STREAM) && (state != NULL) && (state->channels == 1U)) {
        bits = (uint32_t)P7885_VBC_AUDRCD_DMA_AD0_EN;
    }
    ret = DaiDeviceUpdateBits(P7885_VBC_AUD_DMA_EN, allBits, enable ? bits : 0U);
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("stream %d dma channel enable %d failed, ret = %d.",
            streamType, (int32_t)enable, ret);
        return ret;
    }

    /* request line to the dma controller: without it the buffer never drains */
    if (DaiDeviceRead(P7885_VBC_AUD_DMA_EN, &dmaEn) != HDF_SUCCESS) {
        return HDF_FAILURE;
    }
    if (enable) {
        AUDIO_DEVICE_LOG_INFO("stream %d dma channel enable on: dma_en 0x%08x bits 0x%x%s.",
            streamType, dmaEn, bits, ((dmaEn & bits) == bits) ? " ok" : " MISSING");
    } else {
        AUDIO_DEVICE_LOG_INFO("stream %d dma channel enable off: dma_en 0x%08x bits 0x%x%s.",
            streamType, dmaEn, bits, ((dmaEn & bits) == 0U) ? " ok" : " STILL SET");
    }
    return HDF_SUCCESS;
}

static int32_t DaiDeviceStart(enum AudioStreamType streamType)
{
    struct P7885DaiStreamState *state = DaiGetStreamState(streamType);
    int32_t ret;

    if ((state == NULL) || !state->configured) {
        AUDIO_DEVICE_LOG_ERR("stream %d is not configured, start rejected.", streamType);
        return HDF_FAILURE;
    }
    if (!g_daiMutexReady) {
        AUDIO_DEVICE_LOG_ERR("dai is not initialized.");
        return HDF_FAILURE;
    }

    /*
     * Re-bind to hold the AGDSP power domain: DaiDeviceInit runs before the
     * vendor vbc platform driver is loaded, so the bind there found none. A
     * sleeping dsp stops the read side of the AP fifo and every write is
     * dropped.
     */
    ret = DaiVbcBindDevice();
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("stream %d agdsp hold failed, start aborted.", streamType);
        return ret;
    }
    /*
     * A running domain is not enough: the audcp side clears aud_eb / mcdt_eb /
     * audif_ckg between streams, which stops the vbc function clock while the
     * AP window stays readable. Re-arm the branch on every start; a refresh
     * failure is logged and the start continues.
     */
    ret = P7885AudioGateRefresh();
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("stream %d gate refresh failed, continuing on the previous state.", streamType);
    }

    /*
     * The audcp function graph owns the read side of the AP fifo: until the
     * normal AP01 scene is armed on the mailbox every write is dropped. A
     * failure is logged and the start continues so the snapshots show it.
     */
    ret = P7885VbcDspArm(streamType);
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("stream %d audcp arm failed, the fifo read side stays down.", streamType);
    }

    (void)OsalMutexLock(&g_daiMutex);

    /*
     * DSP STARTUP resets the AP owned FIFO control registers to the hardware
     * default (watermark 240 / fmt 0), wiping the HwParams settings. Re-install
     * them after the graph exists and before the fifo is touched.
     */
    {
        uint32_t rbCtrl = 0;
        uint32_t wantWatermark;
        uint32_t wantFmt = state->dataFormat;
        uint32_t wantMasked;

        if (streamType == AUDIO_RENDER_STREAM) {
            wantWatermark = (uint32_t)P7885_VBC_AUDPLY01_EMPTY_WATERMARK;
            ret = DaiDeviceUpdateBits(P7885_VBC_AUDPLY_FIFO_CTRL,
                P7885_VBC_FIFO_EMPTY_LVL_MASK, wantWatermark);
            if (ret == HDF_SUCCESS) {
                ret = DaiDeviceUpdateBits(P7885_VBC_AUDPLY_FIFO_CTRL,
                    P7885_VBC_FIFO_DAT_FMT_MASK, wantFmt << P7885_VBC_FIFO_DAT_FMT_SHIFT);
            }
            wantMasked = (wantWatermark & P7885_VBC_FIFO_EMPTY_LVL_MASK) |
                ((wantFmt << P7885_VBC_FIFO_DAT_FMT_SHIFT) & P7885_VBC_FIFO_DAT_FMT_MASK);
        } else {
            wantWatermark = DaiCaptureWatermark(state->rate);
            ret = DaiDeviceUpdateBits(P7885_VBC_AUDRCD_FIFO_CTRL,
                P7885_VBC_FIFO_FULL_LVL_MASK, wantWatermark << P7885_VBC_FIFO_FULL_LVL_SHIFT);
            if (ret == HDF_SUCCESS) {
                ret = DaiDeviceUpdateBits(P7885_VBC_AUDRCD_FIFO_CTRL,
                    P7885_VBC_FIFO_DAT_FMT_MASK, wantFmt << P7885_VBC_FIFO_DAT_FMT_SHIFT);
            }
            wantMasked = (wantWatermark << P7885_VBC_FIFO_FULL_LVL_SHIFT) |
                ((wantFmt << P7885_VBC_FIFO_DAT_FMT_SHIFT) & P7885_VBC_FIFO_DAT_FMT_MASK);
        }
        if (DaiDeviceRead((streamType == AUDIO_RENDER_STREAM) ?
                P7885_VBC_AUDPLY_FIFO_CTRL : P7885_VBC_AUDRCD_FIFO_CTRL, &rbCtrl) == HDF_SUCCESS) {
            AUDIO_DEVICE_LOG_INFO("stream %d ply_ctrl refresh after startup: want 0x%08x got 0x%08x "
                "(watermark %u fmt %u).", streamType, wantMasked, rbCtrl, wantWatermark, wantFmt);
            if ((wantFmt != 0U) && (rbCtrl != wantMasked)) {
                AUDIO_DEVICE_LOG_WARNING("stream %d ply_ctrl refresh failed (got 0x%08x), "
                    "dsp startup may hold the register.", streamType, rbCtrl);
            }
        }
    }

    ret = DaiFifoClear(streamType);
    if (ret != HDF_SUCCESS) {
        (void)OsalMutexUnlock(&g_daiMutex);
        return ret;
    }

    if (streamType == AUDIO_RENDER_STREAM) {
        DaiPlaybackPreFill();
    }

    ret = DaiFifoEnable(streamType, true);
    if (ret == HDF_SUCCESS) {
        /* probe the write pointer before the dma request line */
        if (streamType == AUDIO_RENDER_STREAM) {
            DaiProbeWritePort("start");
            /*
             * The graph start edge is not sent here: the vendor sends it only
             * once a descriptor is pending (P7885DmaBuildStream() in the dma
             * driver), otherwise ADDR_R freezes at the burst depth.
             */
        } else {
            /*
             * Capture in vendor order: fifo_enable, then the dma request line;
             * the graph start edge is sent by the dma driver once a descriptor
             * is pending.
             */
            ret = DaiDmaChannelEnable(streamType, true);
        }
    }

    (void)OsalMutexUnlock(&g_daiMutex);
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("start stream %d failed.", streamType);
        return ret;
    }

    AUDIO_DEVICE_LOG_INFO("stream %d started: %u ch rate %u sampleBytes %u watermark %u.",
        streamType, state->channels, state->rate, state->sampleBytes,
        (streamType == AUDIO_RENDER_STREAM) ?
            (uint32_t)P7885_VBC_AUDPLY01_EMPTY_WATERMARK : DaiCaptureWatermark(state->rate));
    return HDF_SUCCESS;
}

/* Called by the dma driver right after dma_async_issue_pending(), keeping the
 * vendor order (fifo request line first, then the hw trigger) in one place. */
int32_t P7885DaiDmaChannelEnable(enum AudioStreamType streamType, bool enable)
{
    return DaiDmaChannelEnable(streamType, enable);
}

static int32_t DaiDeviceStop(enum AudioStreamType streamType)
{
    int32_t ret;

    if (DaiGetStreamState(streamType) == NULL) {
        return HDF_ERR_INVALID_PARAM;
    }
    if (!g_daiMutexReady) {
        return HDF_FAILURE;
    }

    (void)OsalMutexLock(&g_daiMutex);
    /* stop the dma channel before the fifo, otherwise it requests data nobody feeds */
    ret = DaiDmaChannelEnable(streamType, false);
    if (ret == HDF_SUCCESS) {
        /* Last look at the port with dma quiet and fifo enabled: proves the
         * port was dead for the whole playback if the stream never drained. */
        if (streamType == AUDIO_RENDER_STREAM) {
            DaiProbeWritePort("stop_pre");
        }
        ret = DaiFifoEnable(streamType, false);
    }
    (void)OsalMutexUnlock(&g_daiMutex);

    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("stop stream %d failed.", streamType);
        return ret;
    }
    AUDIO_DEVICE_LOG_INFO("stream %d stopped.", streamType);
    return HDF_SUCCESS;
}

static int32_t DaiDevicePause(enum AudioStreamType streamType)
{
    int32_t ret;

    /* no pause in the vbc v4 ap path: gate fifo + dma request instead */
    ret = DaiDeviceStop(streamType);
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("pause stream %d failed.", streamType);
        return ret;
    }
    return HDF_SUCCESS;
}

static int32_t DaiDeviceResume(enum AudioStreamType streamType)
{
    struct P7885DaiStreamState *state = DaiGetStreamState(streamType);
    int32_t ret;

    if ((state == NULL) || !state->configured) {
        AUDIO_DEVICE_LOG_ERR("stream %d is not configured, resume rejected.", streamType);
        return HDF_FAILURE;
    }
    if (!g_daiMutexReady) {
        return HDF_FAILURE;
    }

    (void)OsalMutexLock(&g_daiMutex);
    /* re-prime the playback fifos so resume does not underrun */
    if (streamType == AUDIO_RENDER_STREAM) {
        DaiPlaybackPreFill();
    }
    ret = DaiFifoEnable(streamType, true);
    if (ret == HDF_SUCCESS) {
        /* The vendor keeps the dsp running through pause, so only re-assert
         * the idempotent start edge in case the scene timed out. */
        (void)P7885VbcDspTrigger(streamType, true);
        ret = DaiDmaChannelEnable(streamType, true);
    }
    (void)OsalMutexUnlock(&g_daiMutex);

    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("resume stream %d failed.", streamType);
        return ret;
    }
    AUDIO_DEVICE_LOG_INFO("stream %d resumed.", streamType);
    return HDF_SUCCESS;
}

static int32_t DaiDeviceShutdown(enum AudioStreamType streamType)
{
    struct P7885DaiStreamState *state = DaiGetStreamState(streamType);
    int32_t ret;

    if (state == NULL) {
        return HDF_ERR_INVALID_PARAM;
    }

    ret = DaiDeviceStop(streamType);
    if (ret != HDF_SUCCESS) {
        return ret;
    }

    if (g_daiMutexReady) {
        (void)OsalMutexLock(&g_daiMutex);
        (void)DaiFifoClear(streamType);
        if (streamType == AUDIO_CAPTURE_STREAM) {
            (void)DaiDeviceUpdateBits(P7885_VBC_AUD_EN,
                (uint32_t)P7885_VBC_AP01_RCD_SRC_EN_0 | (uint32_t)P7885_VBC_AP01_RCD_SRC_EN_1, 0);
        }
        (void)OsalMutexUnlock(&g_daiMutex);
    }

    /* vendor scene_normal_shutdown leaves the dsp the same way */
    P7885VbcDspDisarm(streamType);

    state->configured = false;
    P7885AudioAttrInvalidate(streamType);
    AUDIO_DEVICE_LOG_INFO("stream %d shut down.", streamType);
    return HDF_SUCCESS;
}

static int32_t DaiDeviceRelease(void)
{
    if (g_vbcBase != NULL) {
        (void)DaiDeviceWrite(P7885_VBC_AUD_DMA_EN, 0);
        (void)DaiDeviceWrite(P7885_VBC_AUD_EN, 0);
        OsalIoUnmap((void *)g_vbcBase);
        g_vbcBase = NULL;
    }
    /* release the AGDSP power domain only after the last register access */
    DaiVbcUnbindDevice();
    g_vbcBound = false;
    if (g_daiMutexReady) {
        (void)OsalMutexDestroy(&g_daiMutex);
        g_daiMutexReady = false;
    }
    g_renderState.configured = false;
    g_captureState.configured = false;
    P7885AudioAttrInvalidate(AUDIO_RENDER_STREAM);
    P7885AudioAttrInvalidate(AUDIO_CAPTURE_STREAM);
    AUDIO_DEVICE_LOG_INFO("dai released, vbc unmapped and agdsp power released.");
    return HDF_SUCCESS;
}

static struct DaiDeviceOps g_p7885DaiOps = {
    .Init = DaiDeviceInit,
    .Read = DaiDeviceRead,
    .Write = DaiDeviceWrite,
    .Startup = DaiDeviceStartup,
    .HwParams = DaiDeviceHwParams,
    .Start = DaiDeviceStart,
    .Stop = DaiDeviceStop,
    .Pause = DaiDevicePause,
    .Resume = DaiDeviceResume,
    .Shutdown = DaiDeviceShutdown,
    .Release = DaiDeviceRelease,
};

static struct DaiDevice g_p7885DaiDevice = {
    .ops = &g_p7885DaiOps,
};

static int32_t DaiDriverInit(struct HdfDeviceObject *device)
{
    if (device == NULL) {
        AUDIO_DEVICE_LOG_ERR("device is NULL.");
        return HDF_ERR_INVALID_PARAM;
    }

    device->priv = (void *)&g_p7885DaiDevice;
    AUDIO_DEVICE_LOG_INFO("p7885 UADM DAI driver registered.");
    return HDF_SUCCESS;
}

struct HdfDriverEntry g_p7885DaiDriverEntry = {
    .moduleVersion = 1,
    .moduleName = "P7885_DAI_PRIMARY",
    .Bind = AudioDaiDriverBind,
    .Init = DaiDriverInit,
    .Release = AudioDaiDriverRelease,
};
HDF_INIT(g_p7885DaiDriverEntry);
