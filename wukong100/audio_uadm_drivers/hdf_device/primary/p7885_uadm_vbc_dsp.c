/*
 * Copyright (c) 2026 SwanLink (Jiangsu) Technology Development Co., LTD.
 *
 * HDF is dual licensed: you can use it either under the terms of
 * the GPL, or the BSD license, at your option.
 * See the LICENSE file in the root of this repository for complete details.
 */

/*
 * p7885_uadm_vbc_dsp.c - audcp mailbox arm for the UADM VBC AP01 path.
 *
 * The AP side of the playback path is fully programmed, yet the AUDPLY fifo
 * only drains after the NORMAL_AP01 scene is armed over the AMSG_CH_VBC_CTL
 * mailbox; in the vendor ASoC path that is done by
 * scene_normal_startup/scene_normal_trigger, which UADM bypasses.
 *
 * What is sent:
 *   open    : FUNC_STARTUP with the scene startup payload            (cmd 4)
 *   then    : ag_iis0_ext_sel_v2 = 1 (regmap, gate module)
 *             18 standalone KCTLs of the HAL "Speaker" route      (cmd 9)
 *             VBC profile SHAREMEM_SET, 1732 bytes                 (cmd 11)
 *   trigger : FUNC_HW_TRIGGER (no wait) start                      (cmd 7)
 *   close   : FUNC_SHUTDOWN                                          (cmd 5)
 * The route kctls are sent AFTER STARTUP and BEFORE trigger, which is where
 * the vendor HAL issues them; the graph latches them at run time. KCTLs the
 * vendor HAL never sends (MUX_AP01_DSP 20, MUX_DAC_OUT 11, DATAPATH 27,
 * MDG 1, CALL_MUTE 28) are not sent here either.
 *
 * Capture:
 *   before STARTUP : KCTL 3  DG ADC0 = 24 / 24                  (cmd 9)
 *                    KCTL 22 MUX_IIS_RX ADC1 -> IIS2            (cmd 9)
 *                    KCTL 31 IIS_RX_WIDTH ADC2 = 24 bit         (cmd 9)
 *                    ag_iis1_ext_sel_v2 = 1 (regmap, gate module, -> 0x5)
 *   then           : FUNC_STARTUP with the same scene payload  (cmd 4)
 *                    mic DG re-sent after STARTUP               (cmd 9)
 *   trigger        : FUNC_HW_TRIGGER stream = 1                 (cmd 7)
 *   close          : FUNC_SHUTDOWN                             (cmd 5)
 * Capture sends no profile; its STARTUP payload is the vendor kcontrol cache
 * with adc_id = VBC_AD0, dac_id = VBC_DA0.
 *
 * The startup payload mirrors the vendor kcontrol cache after the HAL applied
 * the Speaker route: dac_id = VBC_DA0, voice_record_type = 1,
 * IIS0 <-> DAC0 routing, 24 bit / RIGHT_HIGH on TX0.
 *
 * aud_send_cmd()/aud_send_cmd_no_wait() live in audio_sipc.ko. This driver is
 * built into the kernel, so the symbols are reached with __symbol_get(), which
 * only hands out EXPORT_SYMBOL_GPL entries: the p7885 kernel.patch exports the
 * two helpers as GPL, otherwise the lookup returns NULL and the arm silently
 * does nothing (the WARNING below is the tell).
 *
 * Gated by CONFIG_DRIVERS_HDF_AUDIO_UADM_P7885 (default n).
 */

#include <linux/module.h>
#include <linux/string.h>

#include "audio_driver_log.h"
#include "hdf_base.h"
#include "p7885_uadm_audio.h"
#include "p7885_uadm_vbc_dsp.h"
#include "securec.h"

#define HDF_LOG_TAG p7885_vbc_dsp_audio

/* int aud_send_cmd(u16 channel, int id, int stream, u32 cmd, void *para,
 * size_t n, int32_t timeout) */
typedef int (*P7885AudSendCmd)(uint16_t channel, int32_t id, int32_t stream,
    uint32_t cmd, void *para, size_t len, int32_t timeout);

/* int aud_send_cmd_no_wait(u16 channel, u32 cmd, u32 value0, u32 value1,
 * u32 value2, int32_t value3) */
typedef int (*P7885AudSendCmdNoWait)(uint16_t channel, uint32_t cmd,
    uint32_t value0, uint32_t value1, uint32_t value2, int32_t value3);

/* int aud_send_block_param(u16 channel, int id, int stream, u32 cmd,
 * int type, void *buf, size_t n, int32_t timeout) */
typedef int (*P7885AudSendBlockParam)(uint16_t channel, int32_t id, int32_t stream,
    uint32_t cmd, int32_t type, void *buf, size_t len, int32_t timeout);

static P7885AudSendCmd g_audSendCmd = NULL;
static P7885AudSendCmdNoWait g_audSendCmdNoWait = NULL;
static P7885AudSendBlockParam g_audSendBlockParam = NULL;
static uint32_t g_symbolWarn = 0;

/* one armed flag per direction, mirrors the vendor startup refcount */
static bool g_armed[P7885_AUDIO_ATTR_COUNT] = {false, false};

/*
 * Resolve the mailbox helpers on first use and keep the reference for the
 * lifetime of the driver: audio_sipc.ko is insmoded by init before the audio
 * service can open a stream, and dropping the reference would let the module
 * unload and leave the cached pointers dangling.
 */
static bool P7885VbcDspSymbolsReady(void)
{
    if ((g_audSendCmd != NULL) && (g_audSendCmdNoWait != NULL) && (g_audSendBlockParam != NULL)) {
        return true;
    }

    if (g_audSendCmd == NULL) {
        g_audSendCmd = (P7885AudSendCmd)__symbol_get("aud_send_cmd");
    }
    if (g_audSendCmdNoWait == NULL) {
        g_audSendCmdNoWait = (P7885AudSendCmdNoWait)__symbol_get("aud_send_cmd_no_wait");
    }
    if (g_audSendBlockParam == NULL) {
        g_audSendBlockParam = (P7885AudSendBlockParam)__symbol_get("aud_send_block_param");
    }
    if ((g_audSendCmd == NULL) || (g_audSendCmdNoWait == NULL) || (g_audSendBlockParam == NULL)) {
        if (g_symbolWarn < 4U) {
            g_symbolWarn++;
            AUDIO_DEVICE_LOG_WARNING("audcp mailbox symbols not available (audio_sipc loaded and GPL exported?).");
        }
        return false;
    }

    AUDIO_DEVICE_LOG_INFO("audcp mailbox helpers bound.");
    return true;
}

static uint32_t P7885VbcDspStreamId(enum AudioStreamType streamType)
{
    return (streamType == AUDIO_CAPTURE_STREAM) ? P7885_STREAM_CAPTURE : P7885_STREAM_PLAYBACK;
}

static void P7885VbcDspFillStartupInput(struct P7885VbcStartupPara *p)
{
    uint32_t i;

    for (i = 0; i < 4U; i++) {
        p->adcSource[i].id = (int32_t)i;
        p->adcSource[i].val = P7885_ADC_SOURCE_IIS;
        p->muxRx[i].id = (int32_t)i;
        p->rxLrMod[i].id = (int32_t)i;
        p->rxLrMod[i].val = P7885_LEFT_HIGH;
        p->mstSel[i].id = (int32_t)i;
        p->mstSel[i].val = P7885_VBC_MASTER_EXTERNAL;
    }
    p->muxRx[0].val = P7885_VBC_IIS_PORT_IIS1;
    p->muxRx[1].val = P7885_VBC_IIS_PORT_IIS1;
    p->muxRx[2].val = P7885_VBC_IIS_PORT_IIS1;
    p->muxRx[3].val = P7885_VBC_IIS_PORT_IIS3;
    p->rxWd[0].id = 0;
    p->rxWd[0].val = P7885_WD_24BIT;
    p->rxWd[1].id = 1;
    p->rxWd[1].val = P7885_WD_24BIT;
    p->rxWd[2].id = 2;
    p->rxWd[2].val = P7885_WD_16BIT;
    p->rxWd[3].id = 3;
    p->rxWd[3].val = P7885_WD_16BIT;
}

static void P7885VbcDspFillStartupOutput(struct P7885VbcStartupPara *p)
{
    uint32_t i;

    for (i = 0; i < 2U; i++) {
        p->dacOut[i].id = (int32_t)i;
        p->dacOut[i].val = P7885_DAC_OUT_FROM_IIS;
    }
    for (i = 0; i < 3U; i++) {
        p->muxTx[i].id = (int32_t)i;
        p->txWd[i].id = (int32_t)i;
        p->txLrMod[i].id = (int32_t)i;
        p->txLrMod[i].val = P7885_LEFT_HIGH;
    }
    p->txLrMod[0].val = P7885_RIGHT_HIGH;
    p->muxTx[0].val = P7885_VBC_IIS_PORT_IIS0;
    p->muxTx[1].val = P7885_VBC_IIS_PORT_IIS0;
    p->muxTx[2].val = P7885_VBC_IIS_PORT_IIS2;
    p->txWd[0].val = P7885_WD_24BIT;
    p->txWd[1].val = P7885_WD_24BIT;
    p->txWd[2].val = P7885_WD_16BIT;
    for (i = 0; i < 5U; i++) {
        p->iisDo[i].id = (int32_t)i;
    }
    p->iisDo[0].val = P7885_IIS_DO_VAL_DAC0;
    p->iisDo[1].val = P7885_IIS_DO_VAL_DAC1;
    p->iisDo[2].val = P7885_IIS_DO_VAL_DAC2;
    p->iisDo[3].val = P7885_IIS_DO_VAL_DAC2;
    p->iisDo[4].val = P7885_IIS_DO_VAL_DAC0;
}

static void P7885VbcDspFillStartupMixer(struct P7885VbcStartupPara *p)
{
    uint32_t i;

    for (i = 0; i < 5U; i++) {
        p->mixer[i].mixerId = (int32_t)i;
        p->mixer[i].type = P7885_NOT_MIX;
    }
    p->iisMaster.startupReload = 1U;
    p->iisMaster.enable = 0U;
}

static void P7885VbcDspFillStartup(enum AudioStreamType streamType, struct P7885VbcStartupInfo *info)
{
    struct P7885VbcStartupPara *p;
    uint32_t stream = P7885VbcDspStreamId(streamType);

    (void)memset_s(info, sizeof(*info), 0, sizeof(*info));
    info->streamInfo.id = P7885_VBC_DAI_ID_NORMAL_AP01;
    info->streamInfo.stream = (int32_t)stream;
    info->streamInfo.beDaiId = P7885_BE_DAI_ID_NORMAL_AP01_CODEC;
    p = &info->startupPara;
    p->dacId = P7885_VBC_DA0;
    p->voiceRecordType = 1U;
    P7885VbcDspFillStartupInput(p);
    P7885VbcDspFillStartupOutput(p);
    P7885VbcDspFillStartupMixer(p);
}

/*
 * VBC DSP profile mode0 block from the dsp_vbc firmware image: a 24-byte
 * header (num_mode 72, len_mode 1732) then 72 per-mode blocks. mode0 is
 * 1732 bytes = 433 little-endian u32 words of which only the 17 below are
 * non-zero, so the C99 designated initialiser reproduces the block.
 */
static const uint32_t g_p7885VbcProfileMode0[P7885_VBC_PROFILE_LEN_MODE / 4U] = {
    [0x600 / 4U] = 0x11110333U,
    [0x604 / 4U] = 0x18188800U,
    [0x608 / 4U] = 0x00002000U,
    [0x60c / 4U] = 0x000004fdU,
    [0x614 / 4U] = 0xffffffe2U,
    [0x618 / 4U] = 0x00006666U,
    [0x61c / 4U] = 0x000000a3U,
    [0x620 / 4U] = 0x000066c8U,
    [0x624 / 4U] = 0x00003364U,
    [0x628 / 4U] = 0x00000960U,
    [0x62c / 4U] = 0x00000106U,
    [0x630 / 4U] = 0x00000020U,
    [0x634 / 4U] = 0xfffffda8U,
    [0x638 / 4U] = 0xfffffe70U,
    [0x63c / 4U] = 0x00001000U,
    [0x640 / 4U] = 0xfffff830U,
    [0x644 / 4U] = 0x000000e5U,
};

/*
 * Profile download sent in the Speaker open right after the DG kctl:
 *   sharemem_info.id = 0x0fffffff (now_mode, mode_offset 15), type = 1,
 *   phy_iram_addr = 0xaf881210, size = 0x6c4
 * The firmware block at mode offset 15 equals the mode0 table below.
 * Set to 0 only for an explicit A/B.
 */
#define P7885_VBC_SEND_PROFILE_SHAREMEM 1

#if P7885_VBC_SEND_PROFILE_SHAREMEM
static int32_t P7885VbcDspDownloadProfile(void)
#else
static int32_t __attribute__((unused)) P7885VbcDspDownloadProfile(void)
#endif
{
    int32_t ret;

    ret = (int32_t)g_audSendBlockParam(P7885_AMSG_CH_VBC_CTL,
        (int32_t)P7885_VBC_PROFILE_NOW_MODE, -1, P7885_SND_VBC_DSP_IO_SHAREMEM_SET,
        (int32_t)P7885_SND_VBC_PROFILE_DSP, (void *)g_p7885VbcProfileMode0,
        P7885_VBC_PROFILE_LEN_MODE, P7885_AUDIO_SIPC_WAIT_FOREVER);
    if (ret < 0) {
        AUDIO_DEVICE_LOG_ERR("vbc profile download failed, ret %d.", ret);
        return HDF_FAILURE;
    }
    AUDIO_DEVICE_LOG_INFO("vbc profile mode0 downloaded (now_mode 0x%x, %u bytes).",
        P7885_VBC_PROFILE_NOW_MODE, P7885_VBC_PROFILE_LEN_MODE);
    return HDF_SUCCESS;
}

/* fire one KCTL_SET on the VBC ctl channel, id = -1 (vendor convention) */
static void P7885VbcDspKctlSend(uint32_t type, void *para, size_t len)
{
    int32_t ret = (int32_t)g_audSendCmd(P7885_AMSG_CH_VBC_CTL, (int32_t)type, -1,
        P7885_SND_VBC_DSP_IO_KCTL_SET, para, len, P7885_AUDIO_SIPC_WAIT_FOREVER);
    if (ret < 0) {
        AUDIO_DEVICE_LOG_WARNING("route kctl %u failed, ret %d.", type, ret);
    }
}

/* every {id, val} route kctl shares the 8-byte vbc_mux_* layout */
static void P7885VbcDspKctlMux(uint32_t type, int32_t id, int32_t val)
{
    struct P7885VbcMux2 para;

    para.id = id;
    para.val = val;
    P7885VbcDspKctlSend(type, &para, sizeof(para));
}

/*
 * KCTL 33 wire layout: struct vbc_iis_master_para {startup_reload, enable}
 * (vendor dsp_vbc_iis_master_start sends 8 bytes with only enable set).
 */
static void P7885VbcDspKctlIisMasterStart(uint32_t enable)
{
    struct P7885VbcIisMasterPara para;

    (void)memset_s(&para, sizeof(para), 0, sizeof(para));
    para.startupReload = 0U;
    para.enable = enable;
    P7885VbcDspKctlSend(P7885_KCTL_TYPE_VBC_IIS_MASTER_START, &para, sizeof(para));
}

/* struct vbc_src_para {src_id, fs} */
static void P7885VbcDspKctlSrc(int32_t srcId, int32_t fs)
{
    struct P7885VbcSrcPara para;

    (void)memset_s(&para, sizeof(para), 0, sizeof(para));
    para.srcId = srcId;
    para.fs = fs;
    P7885VbcDspKctlSend(P7885_KCTL_TYPE_SRC, &para, sizeof(para));
}

/*
 * Standalone KCTLs of the vendor ALSA HAL "Mic" route, in vendor order before
 * the capture STARTUP:
 *   vbc_dg_put               VBC_DG_ADC0 l:24 r:24          -> cmd 9 id 3
 *   vbc_mux_iis_rx_put       VBC_MUX_IIS_RX_ADC1 to IIS2    -> cmd 9 id 22
 *   vbc_put_iis_rx_width_sel VBC_MUX_IIS_RX_ADC2 = WD_24BIT -> cmd 9 id 31
 * Every kctl is 8 bytes except DG (16), stream = -1, same as the vendor put
 * handlers. The remaining Mic controls (agdsp_access, iis1 ext sel, codec
 * lrclk / add0 / mic switch / gains) are regmap or codec registers and belong
 * to the gate and codec drivers.
 */
static void P7885VbcDspReplayMicRoute(void)
{
    struct P7885VbcDgPara dg;

    (void)memset_s(&dg, sizeof(dg), 0, sizeof(dg));
    dg.dgId = P7885_VBC_DG_ADC0;
    dg.dgLeft = P7885_VBC_CTRL_DG_MIC;
    dg.dgRight = P7885_VBC_CTRL_DG_MIC;
    P7885VbcDspKctlSend(P7885_KCTL_TYPE_DG, &dg, sizeof(dg));

    P7885VbcDspKctlMux(P7885_KCTL_TYPE_MUX_IIS_RX, P7885_VBC_MUX_IIS_RX_ADC1, P7885_VBC_IIS_PORT_IIS2);
    P7885VbcDspKctlMux(P7885_KCTL_TYPE_IIS_RX_WIDTH_SEL, P7885_VBC_MUX_IIS_RX_ADC2, P7885_WD_24BIT);

    AUDIO_DEVICE_LOG_INFO("mic route: capture kctls sent (dg adc0 %u/%u, rx adc1 -> iis2, rx2 24bit).",
        P7885_VBC_CTRL_DG_MIC, P7885_VBC_CTRL_DG_MIC);
}

/*
 * STARTUP re-instantiates the DSP graph and resets the runtime DG to the
 * firmware default, so the mic DG is re-sent after STARTUP. The DG is an
 * attenuator (larger value = quieter).
 */
static void P7885VbcDspResendMicDg(void)
{
    struct P7885VbcDgPara dg;

    (void)memset_s(&dg, sizeof(dg), 0, sizeof(dg));
    dg.dgId = P7885_VBC_DG_ADC0;
    dg.dgLeft = P7885_VBC_CTRL_DG_MIC;
    dg.dgRight = P7885_VBC_CTRL_DG_MIC;
    P7885VbcDspKctlSend(P7885_KCTL_TYPE_DG, &dg, sizeof(dg));

    AUDIO_DEVICE_LOG_INFO("mic dg re-sent after startup (adc0 %u/%u).",
        P7885_VBC_CTRL_DG_MIC, P7885_VBC_CTRL_DG_MIC);
}

/*
 * Replay the standalone KCTL sequence of the vendor ALSA HAL "Speaker" route
 * in vendor order. Every kctl goes out as cmd 9 with stream = -1, exactly
 * like the vendor handlers; ids are the positional SND_KCTL_TYPE_ enum.
 * "Inter PA Config = 0x12f" of the same table is a codec register and belongs
 * to p7885_uadm_codec.c, not to this mailbox sequence.
 */
static void P7885VbcDspReplayGoldenRoute(void)
{
    struct P7885VbcDgPara dg;
    int32_t volume = P7885_VBC_CTRL_VOLUME;
    int32_t ret;

    /* VBC_IIS_TX0_WD_SEL / VBC_IIS_TX1_WD_SEL = WD_24BIT */
    P7885VbcDspKctlMux(P7885_KCTL_TYPE_IIS_TX_WIDTH_SEL, P7885_VBC_MUX_IIS_TX_DAC0, P7885_WD_24BIT);
    P7885VbcDspKctlMux(P7885_KCTL_TYPE_IIS_TX_WIDTH_SEL, P7885_VBC_MUX_IIS_TX_DAC1, P7885_WD_24BIT);
    /* VBC_IIS_TX0_LRMOD_SEL = RIGHT_HIGH */
    P7885VbcDspKctlMux(P7885_KCTL_TYPE_IIS_TX_LRMOD_SEL, P7885_VBC_MUX_IIS_TX_DAC0, P7885_RIGHT_HIGH);
    /* VBC_MUX_DAC0_IIS_PORT_SEL / VBC_MUX_DAC1_IIS_PORT_SEL = IIS0 */
    P7885VbcDspKctlMux(P7885_KCTL_TYPE_MUX_IIS_TX, P7885_VBC_MUX_IIS_TX_DAC0, P7885_VBC_IIS_PORT_IIS0);
    P7885VbcDspKctlMux(P7885_KCTL_TYPE_MUX_IIS_TX, P7885_VBC_MUX_IIS_TX_DAC1, P7885_VBC_IIS_PORT_IIS0);
    /* VBC_MUX_IIS0_PORT_DO_SEL = DAC0, IIS2 -> DAC2, IIS3 -> DAC2 */
    P7885VbcDspKctlMux(P7885_KCTL_TYPE_IIS_PORT_DO, P7885_VBC_IIS_PORT_IIS0, P7885_IIS_DO_VAL_DAC0);
    P7885VbcDspKctlMux(P7885_KCTL_TYPE_IIS_PORT_DO, P7885_VBC_IIS_PORT_IIS2, P7885_IIS_DO_VAL_DAC2);
    P7885VbcDspKctlMux(P7885_KCTL_TYPE_IIS_PORT_DO, P7885_VBC_IIS_PORT_IIS3, P7885_IIS_DO_VAL_DAC2);

    /* "VBC DAC0 DG Set = 27 27" (16-byte vbc_dg_para, reload 0) */
    (void)memset_s(&dg, sizeof(dg), 0, sizeof(dg));
    dg.dgId = P7885_VBC_DG_DAC0;
    dg.dgLeft = P7885_VBC_CTRL_DG_0DB;
    dg.dgRight = P7885_VBC_CTRL_DG_0DB;
    P7885VbcDspKctlSend(P7885_KCTL_TYPE_DG, &dg, sizeof(dg));

#if P7885_VBC_SEND_PROFILE_SHAREMEM
    /* "DSP VBC Profile Select" -> vbc_profile_try_apply -> SHAREMEM_SET */
    (void)P7885VbcDspDownloadProfile();
#else
    AUDIO_DEVICE_LOG_INFO("profile sharemem skipped.");
#endif

    /* VBC_VOLUME = -1: value is both the id argument and the 4-byte payload
     * (vendor dsp_vbc_set_volume). */
    ret = (int32_t)g_audSendCmd(P7885_AMSG_CH_VBC_CTL, P7885_KCTL_TYPE_VOLUME, volume,
        P7885_SND_VBC_DSP_IO_KCTL_SET, &volume, sizeof(volume), P7885_AUDIO_SIPC_WAIT_FOREVER);
    if (ret < 0) {
        AUDIO_DEVICE_LOG_WARNING("route kctl volume %d failed, ret %d.", volume, ret);
    }

    /* VBC_IIS_MASTER_ENALBE = 0, VBC_IIS_MST_SEL_0_TYPE = EXTERNAL */
    P7885VbcDspKctlIisMasterStart(0U);
    P7885VbcDspKctlMux(P7885_KCTL_TYPE_EXT_INNER_IIS_MST_SEL, P7885_IIS_MST_SEL_0,
        P7885_VBC_MASTER_EXTERNAL);

    /* VBC_IIS_RX0_WD_SEL / VBC_IIS_RX1_WD_SEL = WD_24BIT */
    P7885VbcDspKctlMux(P7885_KCTL_TYPE_IIS_RX_WIDTH_SEL, P7885_VBC_MUX_IIS_RX_ADC0, P7885_WD_24BIT);
    P7885VbcDspKctlMux(P7885_KCTL_TYPE_IIS_RX_WIDTH_SEL, P7885_VBC_MUX_IIS_RX_ADC1, P7885_WD_24BIT);
    /* VBC_MUX_ADC0_IIS_PORT_SEL / VBC_MUX_ADC2_IIS_PORT_SEL = IIS1 */
    P7885VbcDspKctlMux(P7885_KCTL_TYPE_MUX_IIS_RX, P7885_VBC_MUX_IIS_RX_ADC0, P7885_VBC_IIS_PORT_IIS1);
    P7885VbcDspKctlMux(P7885_KCTL_TYPE_MUX_IIS_RX, P7885_VBC_MUX_IIS_RX_ADC2, P7885_VBC_IIS_PORT_IIS1);

    /* VBC_SRC_BT_ADC = 0, VBC_SRC_BT_DAC = 0 */
    P7885VbcDspKctlSrc(P7885_VBC_SRC_BT_ADC, 0);
    P7885VbcDspKctlSrc(P7885_VBC_SRC_BT_DAC, 0);

    AUDIO_DEVICE_LOG_INFO("speaker route: kctls + profile(%d) sent after startup.",
        P7885_VBC_SEND_PROFILE_SHAREMEM);
}

/*
 * SND_KCTL_TYPE_MUX_AP01_DSP is not part of the vendor HAL "Speaker" route
 * and is not sent. Set to 1 only for an explicit A/B.
 */
#define P7885_VBC_SEND_MUX_AP01_KCTL 0

static void P7885VbcDspArmCapturePre(void)
{
    int32_t ret;

    P7885VbcDspReplayMicRoute();
    ret = P7885AudioIis1ExtRoute();
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_WARNING("arm step1b WARN: ag_iis1_ext_sel_v2 not asserted (%d).", ret);
    } else {
        AUDIO_DEVICE_LOG_INFO("arm step1b ok: ag_iis1_ext_sel_v2 = 1.");
    }
}

static int32_t P7885VbcDspArmStartup(enum AudioStreamType streamType, struct P7885VbcStartupInfo *info)
{
    int32_t ret;

    P7885VbcDspFillStartup(streamType, info);
    ret = (int32_t)g_audSendCmd(P7885_AMSG_CH_VBC_CTL, P7885_VBC_DAI_ID_NORMAL_AP01,
        (int32_t)P7885VbcDspStreamId(streamType), P7885_SND_VBC_DSP_FUNC_STARTUP,
        info, sizeof(*info), P7885_AUDIO_SIPC_WAIT_FOREVER);
    if (ret < 0) {
        AUDIO_DEVICE_LOG_ERR("arm step2 FAIL: scene startup mailbox ret %d.", ret);
        return HDF_FAILURE;
    }
    AUDIO_DEVICE_LOG_INFO("arm step2 ok: scene startup ret 0, graph instantiated.");
    return HDF_SUCCESS;
}

static void P7885VbcDspArmRenderRoute(void)
{
    int32_t ret = P7885AudioIis0ExtRoute();

    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_WARNING("arm step3a WARN: ag_iis0_ext_sel_v2 not asserted (%d).", ret);
    } else {
        AUDIO_DEVICE_LOG_INFO("arm step3a ok: ag_iis0_ext_sel_v2 = 1.");
    }
    P7885VbcDspReplayGoldenRoute();
    AUDIO_DEVICE_LOG_INFO("arm step3b ok: speaker route sent after startup.");
}

int32_t P7885VbcDspArm(enum AudioStreamType streamType)
{
    struct P7885VbcStartupInfo info;
#if P7885_VBC_SEND_MUX_AP01_KCTL
    struct P7885VbcMuxAp01Dsp mux;
#endif
    uint32_t slot = (streamType == AUDIO_CAPTURE_STREAM) ? 1U : 0U;
#if P7885_VBC_SEND_MUX_AP01_KCTL
    int32_t ret;
#endif

    AUDIO_DEVICE_LOG_INFO("arm begin: stream %d slot %u (was %d).",
        streamType, slot, g_armed[slot] ? 1 : 0);
    if (!P7885VbcDspSymbolsReady()) {
        AUDIO_DEVICE_LOG_ERR("arm abort: mailbox symbols not ready (audio_sipc.ko loaded?).");
        return HDF_FAILURE;
    }
#if P7885_VBC_SEND_MUX_AP01_KCTL
    mux.id = (streamType == AUDIO_CAPTURE_STREAM) ?
        (int32_t)P7885_MUX_AP01_DSP_RCD : (int32_t)P7885_MUX_AP01_DSP_PLY;
    mux.val = P7885_AP01_TO_DSP_ENABLE;
    ret = (int32_t)g_audSendCmd(P7885_AMSG_CH_VBC_CTL, P7885_KCTL_TYPE_MUX_AP01_DSP, -1,
        P7885_SND_VBC_DSP_IO_KCTL_SET, &mux, sizeof(mux), P7885_AUDIO_SIPC_WAIT_FOREVER);
    if (ret < 0) {
        AUDIO_DEVICE_LOG_ERR("arm step1 FAIL: mux_ap01->dsp kctl ret %d.", ret);
        return HDF_FAILURE;
    }
    AUDIO_DEVICE_LOG_INFO("arm step1 ok: mux_ap01->dsp enabled.");
#else
    AUDIO_DEVICE_LOG_INFO("arm step1 ok: mux_ap01->dsp kctl skipped.");
#endif
    if (streamType == AUDIO_CAPTURE_STREAM) {
        P7885VbcDspArmCapturePre();
    }
    if (P7885VbcDspArmStartup(streamType, &info) != HDF_SUCCESS) {
        return HDF_FAILURE;
    }
    if (streamType == AUDIO_CAPTURE_STREAM) {
        P7885VbcDspResendMicDg();
    }
    if (streamType == AUDIO_RENDER_STREAM) {
        P7885VbcDspArmRenderRoute();
    }
    g_armed[slot] = true;
    AUDIO_DEVICE_LOG_INFO("arm step4 ok: stream %d armed on audcp (scene %u be_dai_id %u).",
        streamType, P7885_VBC_DAI_ID_NORMAL_AP01, P7885_BE_DAI_ID_NORMAL_AP01_CODEC);
    return HDF_SUCCESS;
}

int32_t P7885VbcDspTrigger(enum AudioStreamType streamType, bool start)
{
    int32_t ret;
    uint32_t slot = (streamType == AUDIO_CAPTURE_STREAM) ? 1U : 0U;

    AUDIO_DEVICE_LOG_INFO("trigger enter: stream %d start=%d armed=%d.",
        streamType, start ? 1 : 0, g_armed[slot] ? 1 : 0);

    if (!g_armed[slot]) {
        /* the dma may still be wanted unarmed on a future direct path, this is
         * a notice, not an error */
        AUDIO_DEVICE_LOG_WARNING("stream %d trigger without arm, skipping.", streamType);
        return HDF_SUCCESS;
    }
    if (!P7885VbcDspSymbolsReady()) {
        return HDF_FAILURE;
    }

    /* STARTUP, the ag_iis0 route bit and the Speaker kctls + profile are all
     * programmed in Arm (playback); capture sends its Mic kctls and the
     * ag_iis1 route bit before STARTUP. The vendor trigger sends exactly this
     * one command after fifo_enable / dma_chn_en:
     *   command=7, dai=0, stream=<0 play | 1 capture>, up_down=1, be_dai_id=0
     *   (no wait). */

    ret = (int32_t)g_audSendCmdNoWait(P7885_AMSG_CH_VBC_CTL, P7885_SND_VBC_DSP_FUNC_HW_TRIGGER,
        P7885_VBC_DAI_ID_NORMAL_AP01, P7885VbcDspStreamId(streamType),
        start ? 1U : 0U, P7885_BE_DAI_ID_NORMAL_AP01_CODEC);
    if (ret < 0) {
        AUDIO_DEVICE_LOG_ERR("stream %d hw trigger %d failed, ret %d.", streamType, start, ret);
        return HDF_FAILURE;
    }
    AUDIO_DEVICE_LOG_INFO("trigger done: stream %d hw_trigger %d sent (dai=0 stream=%u be=0).",
        streamType, start ? 1 : 0, P7885VbcDspStreamId(streamType));
    return HDF_SUCCESS;
}

void P7885VbcDspDisarm(enum AudioStreamType streamType)
{
    struct P7885VbcStartupInfo info;
#if P7885_VBC_SEND_MUX_AP01_KCTL
    struct P7885VbcMuxAp01Dsp mux;
#endif
    uint32_t slot = (streamType == AUDIO_CAPTURE_STREAM) ? 1U : 0U;
    int32_t ret;

    AUDIO_DEVICE_LOG_INFO("disarm enter: stream %d slot %u armed=%d.",
        streamType, slot, g_armed[slot] ? 1 : 0);

    if (!g_armed[slot]) {
        AUDIO_DEVICE_LOG_INFO("disarm skip: stream %d not armed.", streamType);
        return;
    }
    if (!P7885VbcDspSymbolsReady()) {
        AUDIO_DEVICE_LOG_WARNING("disarm force-off: mailbox symbols gone, clearing armed flag.");
        g_armed[slot] = false;
        return;
    }

    P7885VbcDspFillStartup(streamType, &info);
    ret = (int32_t)g_audSendCmd(P7885_AMSG_CH_VBC_CTL, P7885_VBC_DAI_ID_NORMAL_AP01,
        (int32_t)P7885VbcDspStreamId(streamType), P7885_SND_VBC_DSP_FUNC_SHUTDOWN,
        &info, sizeof(info), P7885_AUDIO_SIPC_WAIT_FOREVER);
    if (ret < 0) {
        AUDIO_DEVICE_LOG_WARNING("scene shutdown mailbox failed, ret %d.", ret);
    } else {
        AUDIO_DEVICE_LOG_INFO("disarm step1 ok: scene shutdown ret 0.");
    }

#if P7885_VBC_SEND_MUX_AP01_KCTL
    mux.id = (streamType == AUDIO_CAPTURE_STREAM) ?
        (int32_t)P7885_MUX_AP01_DSP_RCD : (int32_t)P7885_MUX_AP01_DSP_PLY;
    mux.val = P7885_AP01_TO_DSP_DISABLE;
    ret = (int32_t)g_audSendCmd(P7885_AMSG_CH_VBC_CTL, P7885_KCTL_TYPE_MUX_AP01_DSP, -1,
        P7885_SND_VBC_DSP_IO_KCTL_SET, &mux, sizeof(mux), P7885_AUDIO_SIPC_WAIT_FOREVER);
    if (ret < 0) {
        AUDIO_DEVICE_LOG_WARNING("mux ap01 -> dsp disable failed, ret %d.", ret);
    }
#else
    /* the matching DISABLE is skipped together with the ENABLE in Arm. */
    AUDIO_DEVICE_LOG_INFO("disarm step2 ok: mux_ap01->dsp kctl skipped.");
#endif

    g_armed[slot] = false;
    AUDIO_DEVICE_LOG_INFO("disarm done: stream %d disarmed on audcp.", streamType);
}
