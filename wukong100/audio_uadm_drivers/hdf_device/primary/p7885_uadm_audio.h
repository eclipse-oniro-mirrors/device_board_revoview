/*
 * Copyright (c) 2026 SwanLink (Jiangsu) Technology Development Co., LTD.
 *
 * HDF is dual licensed: you can use it either under the terms of
 * the GPL, or the BSD license, at your option.
 * See the LICENSE file in the root of this repository for complete details.
 */

/*
 * P7885 (Unisoc wukong100) UADM audio internal header.
 *
 * Definitions shared between the UADM drivers (dai/dma/codec/dsp): the VBC
 * phy AP register layout, AP01 FIFO identifiers and the per-stream attributes
 * published by dai in HwParams and consumed by dma in ConfigHwParams.
 */

#ifndef P7885_UADM_AUDIO_H
#define P7885_UADM_AUDIO_H

#include <linux/bitops.h>
#include <linux/types.h>

#include "audio_common.h"

/* ------------------------------------------------------------------------ */
/* VBC phy AP register block                                                 */
/* ------------------------------------------------------------------------ */

/*
 * VBC phy AP register window (vbc@56510000, 0x400 span, sprd,vbc-phy-offset = <0>).
 * The dai driver takes base/span from the dts node and only uses these values
 * as fallback when the node is absent.
 */
#define P7885_VBC_DTS_COMPATIBLE "unisoc,qogirn6pro-vbc"
#define P7885_VBC_DTS_PATH "/vbc@56510000"
#define P7885_VBC_PHY_BASE 0x56510000UL
#define P7885_VBC_PHY_SIZE 0x400U

/* AP FIFO data ports */
#define P7885_VBC_AUDPLY_FIFO_WR_0 0x0000U
#define P7885_VBC_AUDPLY_FIFO_WR_1 0x0004U
#define P7885_VBC_AUDRCD_FIFO_RD_0 0x0008U
#define P7885_VBC_AUDRCD_FIFO_RD_1 0x000cU
#define P7885_VBC_AUDPLY_FIFO_WR_2 0x0010U
#define P7885_VBC_AUDPLY_FIFO_WR_3 0x0014U
#define P7885_VBC_AUDRCD_FIFO_RD_2 0x0018U
#define P7885_VBC_AUDRCD_FIFO_RD_3 0x001cU

/* AP control / status registers */
#define P7885_VBC_AUDPLY_FIFO_CTRL 0x0020U
#define P7885_VBC_AUDRCD_FIFO_CTRL 0x0024U
#define P7885_VBC_AUD_SRC_CTRL     0x0028U
#define P7885_VBC_AUD_EN           0x002cU
#define P7885_VBC_AUD_CLR          0x0030U
#define P7885_VBC_AUDPLY_FIFO0_STS 0x0034U
#define P7885_VBC_AUDPLY_FIFO1_STS 0x0038U
#define P7885_VBC_AUDRCD_FIFO0_STS 0x003cU
#define P7885_VBC_AUDRCD_FIFO1_STS 0x0040U
#define P7885_VBC_AUD_INT_EN       0x0044U
#define P7885_VBC_AUD_INT_STS      0x0048U
#define P7885_VBC_AUD_CHNL_INT_SEL 0x004cU
#define P7885_VBC_AUD_DMA_EN       0x0050U

/*
 * AUDPLY/AUDRCD FIFO*_STS: ADDR_R/ADDR_W count fifo entries. AE_W / AF_R are
 * the almost empty / almost full watermark flags, not access errors.
 */
#define P7885_VBC_FIFO_STS_ADDR_R_SHIFT 10U
#define P7885_VBC_FIFO_STS_ADDR_R_MASK  0x000000ffU
#define P7885_VBC_FIFO_STS_ADDR_W_MASK  0x000000ffU
#define P7885_VBC_FIFO_STS_AF_R        0x00200000U /* BIT(21) almost full, read side */
#define P7885_VBC_FIFO_STS_AE_W        0x00100000U /* BIT(20) almost empty, write side */
#define P7885_VBC_FIFO_STS_FULL_R      0x00080000U /* BIT(19) */
#define P7885_VBC_FIFO_STS_EMPTY_W     0x00040000U /* BIT(18) */

/* AUDPLY/AUDRCD FIFO_CTRL: empty level [7:0], data format [10:9], full [23:16] */
#define P7885_VBC_FIFO_EMPTY_LVL_MASK  0x000000ffU
#define P7885_VBC_FIFO_FULL_LVL_SHIFT  16U
#define P7885_VBC_FIFO_FULL_LVL_MASK   0x00ff0000U
#define P7885_VBC_FIFO_DAT_FMT_SHIFT   9U
#define P7885_VBC_FIFO_DAT_FMT_MASK    0x00000600U

/* AUD_SRC_CTRL: AP01 sample rate converter mode [7:4] */
#define P7885_VBC_AUDPLY_SRC_MODE_SHIFT 4U
#define P7885_VBC_AUDPLY_SRC_MODE_MASK  0x000000f0U

/* AUD_EN */
#define P7885_VBC_AUDPLY_AP_FIFO0_EN BIT(8)
#define P7885_VBC_AUDPLY_AP_FIFO1_EN BIT(9)
#define P7885_VBC_AUDRCD_AP_FIFO0_EN BIT(12)
#define P7885_VBC_AUDRCD_AP_FIFO1_EN BIT(13)
#define P7885_VBC_AP01_RCD_SRC_EN_0  BIT(2)
#define P7885_VBC_AP01_RCD_SRC_EN_1  BIT(3)

/* AUD_CLR */
#define P7885_VBC_AUDPLY_FIFO_CLR BIT(2)
#define P7885_VBC_AUDRCD_FIFO_CLR BIT(3)

/* AUD_INT_EN / AUD_INT_STS: raw [1:0], masked [3:2], ply is bit0 / rcd bit1 */
#define P7885_VBC_INT_RAW_MASK     0x00000003U
#define P7885_VBC_INT_MSK_MASK     0x0000000cU
#define P7885_VBC_INT_MSK_SHIFT    2U
#define P7885_VBC_INT_PLY          BIT(0)
#define P7885_VBC_INT_RCD          BIT(1)

/* AUD_DMA_EN */
#define P7885_VBC_AUDPLY_DMA_DA0_EN BIT(0)
#define P7885_VBC_AUDPLY_DMA_DA1_EN BIT(1)
#define P7885_VBC_AUDRCD_DMA_AD0_EN BIT(2)
#define P7885_VBC_AUDRCD_DMA_AD1_EN BIT(3)

/* FIFO depth / watermark from vbc-phy-v4.h. The playback fifo requests dma
 * while it holds fewer entries than the empty watermark (80 of 256). The
 * capture full watermark uses the same 80 base scaled with the rate and
 * rounded down to even (12 for 8 kHz, 80 for 48 kHz).
 */
#define P7885_VBC_AUDPLAY01_FIFO_DEPTH  256U
#define P7885_VBC_AUDRECORD01_FIFO_DEPTH 256U
#define P7885_VBC_AUDPLY01_EMPTY_WATERMARK 80U
#define P7885_VBC_AUDREC01_FULL_WATERMARK  80U
#define P7885_VBC_DEFAULT_RATE          48000U

/* AP01 fragment (frames per channel) used for the DMA fragment length */
#define P7885_VBC_AUDPLY01_FRAGMENT 80U
#define P7885_VBC_AUDRCD01_FRAGMENT 80U

/* Words the write port probe pushes before reading status back: enough to
 * avoid a live read side draining them, far below the 256 entry depth.
 */
#define P7885_VBC_PROBE_WORDS 8U

/* enum VBC_DAT_FORMAT */
enum P7885VbcDataFormat {
    P7885_VBC_DAT_H24 = 0,
    P7885_VBC_DAT_L24 = 1,
    P7885_VBC_DAT_H16 = 2,
    P7885_VBC_DAT_L16 = 3,
    P7885_VBC_DAT_FMT_MAX,
};

/* enum SRC_MODE_E (only the values the dai can select are listed) */
enum P7885VbcSrcMode {
    P7885_SRC_MODE_48000 = 0,
    P7885_SRC_MODE_44100 = 1,
    P7885_SRC_MODE_32000 = 2,
    P7885_SRC_MODE_24000 = 3,
    P7885_SRC_MODE_22050 = 4,
    P7885_SRC_MODE_16000 = 5,
    P7885_SRC_MODE_12000 = 6,
    P7885_SRC_MODE_11025 = 7,
    P7885_SRC_MODE_NA = 8,
    P7885_SRC_MODE_8000 = 9,
    P7885_SRC_MODE_96000 = 10,
    P7885_SRC_MODE_192000 = 11,
};

/* ------------------------------------------------------------------------ */
/* AGCP audio access gate (p7885_uadm_gate.c)                                */
/* ------------------------------------------------------------------------ */

/*
 * The UADM card init order is dma -> dai -> codec, so any driver touching an
 * audio subsystem register must call P7885AudioAccessOpen() itself: accessing
 * while the AGCP gate or AGDSP domain is closed raises SError and panics.
 * P7885AudioPowered() only reports the AGDSP power domain wake state.
 */
int32_t P7885AudioAccessOpen(void);
bool P7885AudioPowered(void);
/*
 * Re-assert every gate bit before a stream: audcp clears aud_eb, mcdt_eb and
 * audif_ckg between streams, which stops the VBC function clock. Returns
 * HDF_FAILURE if a required bit is still clear after the write.
 */
int32_t P7885AudioGateRefresh(void);

/*
 * Bind the AGDSP external audio interface to the PMIC audif (vendor
 * "ag_iis0_ext_sel_v2"). Must run before the playback graph is instantiated,
 * otherwise the codec only gets digital silence.
 */
int32_t P7885AudioIis0ExtRoute(void);

/*
 * Capture direction bond (vendor "ag_iis1_ext_sel_v2"): bits [3:2] of
 * ext_acc_ag_sel tie AGDSP IIS1 RX to the PMIC audif. Without it the capture
 * graph has no source behind ADC0 and the record fifo never fills.
 */
int32_t P7885AudioIis1ExtRoute(void);

/*
 * Enable/disable the AP fifo dma request line. The playback graph starts only
 * once a descriptor is pending, so the dma driver asserts the request line
 * right after dma_async_issue_pending().
 */
int32_t P7885DaiDmaChannelEnable(enum AudioStreamType streamType, bool enable);

/* ------------------------------------------------------------------------ */
/* UADM route switch pseudo register (shared with hcs and pathselect)        */
/* ------------------------------------------------------------------------ */

/*
 * 0x30F0 is a software-only pseudo register inside the AP window but not
 * assigned to any hardware register; CodecDeviceRead/CodecDeviceWrite in
 * p7885_uadm_codec.c intercept it instead of touching ADI. 0xFFFF is reserved
 * by hdf_codec_driver.c as the no-op register. Keep these definitions in one
 * place so driver, hcs and pathselect stay aligned:
 *   bit0 Speaker, bit1 Headphone, bit2 Earpiece, bit3 MIC, bit4 Headset MIC
 */
#define P7885_ROUTE_SWITCH_REG          0x30F0U
#define P7885_ROUTE_SWITCH_SPEAKER      0x0001U
#define P7885_ROUTE_SWITCH_HEADPHONE    0x0002U
#define P7885_ROUTE_SWITCH_EARPIECE     0x0004U
#define P7885_ROUTE_SWITCH_CAPTURE_MIC  0x0008U
#define P7885_ROUTE_SWITCH_CAPTURE_HS   0x0010U
#define P7885_ROUTE_SWITCH_MASK         0x001FU

/* ------------------------------------------------------------------------ */
/* Stream attribute shared between dai and dma                               */
/* ------------------------------------------------------------------------ */

/*
 * Stream attributes published by the dai in HwParams and used by the dma in
 * DmaConfigHwParams, which only receives bufferSize/frameSize. One entry per
 * stream direction because render and capture may be configured concurrently.
 */
struct P7885AudioStreamAttr {
    uint32_t channels;    /* 1 or 2 */
    uint32_t rate;        /* frames per second */
    uint32_t sampleBytes; /* 2 (16 bit container) or 4 (24/32 bit container) */
    uint32_t frameSize;   /* channels * sampleBytes */
    bool valid;
};

#define P7885_AUDIO_ATTR_COUNT 2U

extern struct P7885AudioStreamAttr g_p7885AudioAttr[P7885_AUDIO_ATTR_COUNT];

static inline struct P7885AudioStreamAttr *P7885AudioAttrGet(enum AudioStreamType streamType)
{
    return &g_p7885AudioAttr[(streamType == AUDIO_CAPTURE_STREAM) ? 1U : 0U];
}

static inline void P7885AudioAttrPublish(enum AudioStreamType streamType, uint32_t channels,
    uint32_t rate, uint32_t sampleBytes)
{
    struct P7885AudioStreamAttr *attr = P7885AudioAttrGet(streamType);

    attr->channels = channels;
    attr->rate = rate;
    attr->sampleBytes = sampleBytes;
    attr->frameSize = channels * sampleBytes;
    attr->valid = (channels != 0U) && (sampleBytes != 0U);
}

static inline void P7885AudioAttrInvalidate(enum AudioStreamType streamType)
{
    P7885AudioAttrGet(streamType)->valid = false;
}

#endif /* P7885_UADM_AUDIO_H */
