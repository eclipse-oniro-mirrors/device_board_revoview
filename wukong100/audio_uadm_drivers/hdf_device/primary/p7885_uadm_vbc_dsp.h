/*
 * Copyright (c) 2026 SwanLink (Jiangsu) Technology Development Co., LTD.
 *
 * HDF is dual licensed: you can use it either under the terms of
 * the GPL, or the BSD license, at your option.
 * See the LICENSE file in the root of this repository for complete details.
 */

/*
 * P7885 (Unisoc wukong100) UADM - audcp mailbox interface for the VBC AP01 path.
 *
 * The firmware only drains the AUDPLY fifo once the NORMAL_AP01 scene has been
 * armed on the AMSG_CH_VBC_CTL mailbox (vendor vbc-dai.c: scene_normal_startup
 * -> dsp_startup, scene_normal_trigger -> dsp_trigger). UADM bypasses the ASoC
 * card, so this module sends those commands.
 *
 * The wire layout below is copied from the vendor header vbc-phy-v4.h so the
 * payload aud_send_cmd() copies matches what the firmware parses. The vendor
 * modules are built with -DCONFIG_UNISOC_AUDIO_UMS9620, which makes
 * struct snd_pcm_stream_info carry the trailing be_dai_id member; that member
 * must stay in the copy.
 *
 * Gated by CONFIG_DRIVERS_HDF_AUDIO_UADM_P7885 (default n).
 */

#ifndef P7885_UADM_VBC_DSP_H
#define P7885_UADM_VBC_DSP_H

#include <linux/types.h>

#include "audio_common.h"

/* ------------------------------------------------------------------------ */
/* sipc mailbox constants (vbc-phy-v4.h, audio-smsg.h)                       */
/* ------------------------------------------------------------------------ */

#define P7885_AMSG_CH_VBC_CTL 0U /* enum in audio-smsg.h: first channel */

/* cmds of sipc channel AMSG_CH_VBC_CTL */
#define P7885_SND_VBC_DSP_FUNC_STARTUP 4U
#define P7885_SND_VBC_DSP_FUNC_SHUTDOWN 5U
#define P7885_SND_VBC_DSP_FUNC_HW_PARAMS 6U
#define P7885_SND_VBC_DSP_FUNC_HW_TRIGGER 7U
#define P7885_SND_VBC_DSP_IO_KCTL_GET 8U
#define P7885_SND_VBC_DSP_IO_KCTL_SET 9U
#define P7885_SND_VBC_DSP_IO_SHAREMEM_GET 10U
#define P7885_SND_VBC_DSP_IO_SHAREMEM_SET 11U

/*
 * enum KCTL_TYPE, copied up to the two ids this driver uses; the values are
 * positional so the copy must not skip members.
 */
enum P7885VbcKctlType {
    P7885_KCTL_TYPE_REG = 0,
    P7885_KCTL_TYPE_MDG,
    P7885_KCTL_TYPE_SRC,
    P7885_KCTL_TYPE_DG,
    P7885_KCTL_TYPE_SMTHDG,
    P7885_KCTL_TYPE_SMTHDG_STEP,
    P7885_KCTL_TYPE_MIXERDG_MAIN,
    P7885_KCTL_TYPE_MIXERDG_MIX,
    P7885_KCTL_TYPE_MIXERDG_STEP,
    P7885_KCTL_TYPE_MIXER,
    P7885_KCTL_TYPE_MUX_ADC_SOURCE,
    P7885_KCTL_TYPE_MUX_DAC_OUT,
    P7885_KCTL_TYPE_MUX_ADC,
    P7885_KCTL_TYPE_MUX_FM,
    P7885_KCTL_TYPE_MUX_ST,
    P7885_KCTL_TYPE_MUX_LOOP_DA0,
    P7885_KCTL_TYPE_MUX_LOOP_DA1,
    P7885_KCTL_TYPE_MUX_LOOP_DA0_DA1,
    P7885_KCTL_TYPE_MUX_AUDRCD,
    P7885_KCTL_TYPE_MUX_TDM_AUDRCD23,
    P7885_KCTL_TYPE_MUX_AP01_DSP,   /* 20 */
    P7885_KCTL_TYPE_MUX_IIS_TX,
    P7885_KCTL_TYPE_MUX_IIS_RX,
    P7885_KCTL_TYPE_IIS_PORT_DO,
    P7885_KCTL_TYPE_VOLUME,
    P7885_KCTL_TYPE_ADDER,
    P7885_KCTL_TYPE_LOOPBACK_TYPE,
    P7885_KCTL_TYPE_DATAPATH,       /* 27 */
    P7885_KCTL_TYPE_CALL_MUTE,      /* 28 */
    P7885_KCTL_TYPE_IIS_TX_WIDTH_SEL,    /* 29 */
    P7885_KCTL_TYPE_IIS_TX_LRMOD_SEL,    /* 30 */
    P7885_KCTL_TYPE_IIS_RX_WIDTH_SEL,    /* 31 */
    P7885_KCTL_TYPE_IIS_RX_LRMOD_SEL,    /* 32 */
    P7885_KCTL_TYPE_VBC_IIS_MASTER_START, /* 33 */
    P7885_KCTL_TYPE_SBCPARA_SET,         /* 34 */
    P7885_KCTL_TYPE_MAIN_MIC_PATH_FROM,  /* 35 */
    P7885_KCTL_TYPE_IVSENCE_FUNC,        /* 36 */
    P7885_KCTL_TYPE_EXT_INNER_IIS_MST_SEL, /* 37 */
    P7885_KCTL_TYPE_VBC_IIS_MASTER_WIDTH_SET, /* 38 */
};

/* scene / stream / be ids for the path UADM drives (vbc-phy-v4.h,
 * sprd-platform-pcm-routing.h) */
#define P7885_VBC_DAI_ID_NORMAL_AP01 0U
#define P7885_BE_DAI_ID_NORMAL_AP01_CODEC 0U
#define P7885_STREAM_PLAYBACK 0U /* SNDRV_PCM_STREAM_PLAYBACK */
#define P7885_STREAM_CAPTURE 1U  /* SNDRV_PCM_STREAM_CAPTURE */

/* enum VBC_MUX_AP01_DSP_ID_E / _VAL */
#define P7885_MUX_AP01_DSP_PLY 0U
#define P7885_MUX_AP01_DSP_RCD 1U
#define P7885_AP01_TO_DSP_DISABLE 0U
#define P7885_AP01_TO_DSP_ENABLE 1U

/* enum VBC_DATAPATH_ID_E / VBC_DA_ID_E */
#define P7885_VBC_DAC0_DP_EN 0U
#define P7885_VBC_DAC1_DP_EN 1U
#define P7885_VBC_DA0 0U

/*
 * Routing enum values used by the startup cache and the standalone KCTL replay
 * (vbc-phy-v4.h). All are positional enums starting at 0; only the members the
 * speaker route touches are named here.
 */
/* enum VBC_MUX_ADC_SOURCE_ID_E / ADC_SOURCE_VAL */
#define P7885_ADC_SOURCE_IIS 0U
/* enum VBC_MUX_DAC_OUT_ID_E / VBC_DAC_OUT_MUX_VAL */
#define P7885_VBC_MUX_DAC0_OUT_SEL 0
#define P7885_VBC_MUX_DAC1_OUT_SEL 1
#define P7885_DAC_OUT_FROM_IIS 0
/* enum VBC_MUX_IIS_TX_ID_E */
#define P7885_VBC_MUX_IIS_TX_DAC0 0
#define P7885_VBC_MUX_IIS_TX_DAC1 1
#define P7885_VBC_MUX_IIS_TX_DAC2 2
/* enum VBC_MUX_IIS_RX_ID_E */
#define P7885_VBC_MUX_IIS_RX_ADC0 0
#define P7885_VBC_MUX_IIS_RX_ADC1 1
#define P7885_VBC_MUX_IIS_RX_ADC2 2
#define P7885_VBC_MUX_IIS_RX_ADC3 3
/* enum VBC_MUX_IIS_PORT_ID_E */
#define P7885_VBC_IIS_PORT_IIS0 0
#define P7885_VBC_IIS_PORT_IIS1 1
#define P7885_VBC_IIS_PORT_IIS2 2
#define P7885_VBC_IIS_PORT_IIS3 3
#define P7885_VBC_IIS_PORT_MST_IIS0 4
/* enum VBC_IIS_PORT_DO_VAL */
#define P7885_IIS_DO_VAL_DAC0 0
#define P7885_IIS_DO_VAL_DAC1 1
#define P7885_IIS_DO_VAL_DAC2 2
/* enum IIS_TX_RX_WD_VAL / IIS_TX_RX_LR_MOD_VAL */
#define P7885_WD_16BIT 0
#define P7885_WD_24BIT 1
#define P7885_LEFT_HIGH 0
#define P7885_RIGHT_HIGH 1
/* enum VBC_IIS_MST_SEL_ID / VBC_MASTER_TYPE_VAL */
#define P7885_VBC_MASTER_EXTERNAL 0
/* enum VBC_MIXER_ID_E / MIXER_OPS_TYPE */
#define P7885_VBC_MIXER0_DAC0 0
#define P7885_VBC_MIXER1_DAC0 1
#define P7885_VBC_MIXER0_DAC1 2
#define P7885_VBC_MIXER_ST 3
#define P7885_VBC_MIXER_FM 4
#define P7885_NOT_MIX 0
/* enum VBC_ADDER_ID_E / VBC_ADDER_MODE_E */
#define P7885_VBC_ADDER_OFLD 0
#define P7885_VBC_ADDER_FM_DAC0 1
#define P7885_VBC_ADDER_ST_DAC0 2
#define P7885_ADDER_MOD_IGNORE 0
/* enum VBC_SRC_ID_E / SRC_MODE_E (vbc-phy-v4.h: DAC0 0, DAC1 1, ADC0 2, ADC1 3,
 * ADC2 4, ADC3 5, BT_DAC 6, BT_ADC 7) */
#define P7885_VBC_SRC_DAC0 0
#define P7885_VBC_SRC_DAC1 1
#define P7885_VBC_SRC_ADC0 2
#define P7885_VBC_SRC_ADC1 3
#define P7885_VBC_SRC_BT_DAC 6
#define P7885_VBC_SRC_BT_ADC 7
#define P7885_SRC_MODE_48000 0
/* enum VBC_IIS_MST_SEL_ID: IIS_MST_SEL_0 (SND_KCTL_TYPE_EXT_INNER_IIS_MST_SEL) */
#define P7885_IIS_MST_SEL_0 0
/* enum VBC_DG_ID_E; the Speaker route uses DAC0 DG = 27 */
#define P7885_VBC_DG_DAC0 0
#define P7885_VBC_CTRL_DG_0DB 27U
/* enum VBC_DG_ID_E { DAC0, DAC1, ADC0, ... }. The DG is an attenuator (larger
 * value = quieter); 18 is the capture gain for ADC0. */
#define P7885_VBC_DG_ADC0 2
#define P7885_VBC_CTRL_DG_MIC 18U

/*
 * Force-write targets (vbc-phy-v4.h REG_VBC_IIS_CTRL / REG_VBC_IIS_IF_IN_SEL,
 * VBC_DSP_ADDR_BASE 0x01700000). The standalone route KCTL only updates the DSP
 * para struct, so these two graph bits are forced after STARTUP.
 */
#define P7885_REG_VBC_IIS_CTRL 0x01700EBCU
#define P7885_REG_VBC_IIS_IF_IN_SEL 0x01700EC0U
#define P7885_VBC_IIS_CTRL_GOLDEN 0x0C403000U
#define P7885_VBC_IIS_IF_IN_SEL_GOLDEN 0x14880041U

/* enum VBC_MDG_ID_E / CALL_MUTE_ID (vbc-phy-v4.h) */
#define P7885_VBC_MDG_DAC0_DSP 0U
#define P7885_VBC_DL_MUTE 1U /* VBC_UL_MUTE = 0, VBC_DL_MUTE = 1 */

/*
 * Master playback volume re-sent with the route kctls (vendor dsp_vbc_set_volume
 * passes the value both as the id argument and as the 4-byte payload). The HAL
 * sends KCTL 24 with value -1 at run time; value is the firmware volume index.
 */
#define P7885_VBC_CTRL_VOLUME (-1)

/*
 * VBC DSP profile download (vbc-dai.c vbc_profile_set / vbc_profile_try_apply).
 * mode_offset (bits 31:24) is 15, whose firmware block is identical to the
 * embedded mode0 block. profile_type is SND_VBC_PROFILE_DSP and len_mode is
 * the firmware header's per-mode length.
 */
#define P7885_SND_VBC_PROFILE_DSP 1U
#define P7885_VBC_PROFILE_NOW_MODE 0x0FFFFFFFU
#define P7885_VBC_PROFILE_LEN_MODE 1732U

#define P7885_AUDIO_SIPC_WAIT_FOREVER (-1)

/* ------------------------------------------------------------------------ */
/* mailbox payload layouts (vbc-phy-v4.h)                                    */
/* ------------------------------------------------------------------------ */

/*
 * struct snd_pcm_stream_info with CONFIG_UNISOC_AUDIO_UMS9620 enabled, which
 * is how the shipped modules are built. 44 bytes.
 */
struct P7885VbcStreamInfo {
    char name[32];
    int32_t id;
    int32_t stream;
    int32_t beDaiId;
};

/* every mux pair in the vendor startup payload is {enum, enum} = 2 x int32 */
struct P7885VbcMux2 {
    int32_t id;
    int32_t val;
};

/* struct vbc_loopback_para */
struct P7885VbcLoopbackPara {
    int32_t loopbackType;
    int32_t voiceFmt;
    int32_t amrRate;
    int32_t loopMode;
};

/* struct vbc_iis_master_para */
struct P7885VbcIisMasterPara {
    uint32_t startupReload;
    uint32_t enable;
};

/* struct vbc_mute_dg_para */
struct P7885VbcMuteDgPara {
    uint32_t startupReload;
    int32_t mdgId;
    uint32_t mdgMute;
    uint32_t mdgStep;
};

/* struct vbc_smthdg_module = { reload, {id, l, r}, {id, step} } */
struct P7885VbcSmthdgPara {
    int32_t smthdgId;
    uint32_t smthdgLeft;
    uint32_t smthdgRight;
};

struct P7885VbcSmthdgStepPara {
    int32_t smthdgId;
    uint32_t step;
};

struct P7885VbcSmthdgModule {
    uint32_t startupReload;
    struct P7885VbcSmthdgPara smthdgDg;
    struct P7885VbcSmthdgStepPara smthdgStep;
};

/* struct vbc_mixerdg_para = { reload, id, {id,l,r}, {id,l,r} } */
struct P7885VbcMixerdgPath {
    int32_t mixerdgId;
    uint32_t left;
    uint32_t right;
};

struct P7885VbcMixerdgPara {
    uint32_t startupReload;
    int32_t mixerdgId;
    struct P7885VbcMixerdgPath mainPath;
    struct P7885VbcMixerdgPath mixPath;
};

/* struct vbc_mixer_para */
struct P7885VbcMixerPara {
    uint32_t startupReload;
    int32_t mixerId;
    int32_t type;
};

/* struct sbcenc_param_t */
struct P7885SbcencPara {
    int32_t param[7];
};

/* struct ivsense_smartpa_t */
struct P7885IvsenseSmtpa {
    int32_t enable;
    int32_t ivAdcId;
};

/*
 * struct snd_pcm_startup_paras. Array lengths are the vendor MAX enum values:
 * adc_source 4, dac_out 2, iis tx 3, iis rx 4, iis ports 5, mdg 4, smthdg 1,
 * mixerdg 2, mixer 5, mst_sel 4.
 */
struct P7885VbcStartupPara {
    int32_t dacId;
    int32_t adcId;
    int32_t refAdcId;
    struct P7885VbcMux2 adcSource[4];
    struct P7885VbcMux2 dacOut[2];
    struct P7885VbcMux2 muxTx[3];
    struct P7885VbcMux2 muxRx[4];
    struct P7885VbcMux2 iisDo[5];
    struct P7885VbcMux2 txWd[3];
    struct P7885VbcMux2 txLrMod[3];
    struct P7885VbcMux2 rxWd[4];
    struct P7885VbcMux2 rxLrMod[4];
    struct P7885VbcLoopbackPara loopback;
    struct P7885VbcIisMasterPara iisMaster;
    struct P7885VbcMuteDgPara mdg[4];
    struct P7885VbcSmthdgModule smthdg[1];
    struct P7885VbcMixerdgPara mixerdg[2];
    uint32_t mixerdgStep;
    struct P7885VbcMixerPara mixer[5];
    struct P7885SbcencPara sbcenc;
    struct P7885IvsenseSmtpa ivsSmtpa;
    struct P7885VbcMux2 mstSel[4];
    uint16_t voiceRecordType;
};

/* struct sprd_vbc_stream_startup_shutdown */
struct P7885VbcStartupInfo {
    struct P7885VbcStreamInfo streamInfo;
    struct P7885VbcStartupPara startupPara;
};

/* struct vbc_mux_ap01_dsp */
struct P7885VbcMuxAp01Dsp {
    int32_t id;
    int32_t val;
};

/* struct vbc_dp_en_para */
struct P7885VbcDpEnPara {
    int32_t id;
    uint16_t enable;
};

/* struct call_mute_para */
struct P7885VbcCallMutePara {
    int32_t id;
    uint32_t mute;
};

/* struct vbc_adder_para = {adder_id, adder_mode_l, adder_mode_r} */
struct P7885VbcAdderPara {
    int32_t adderId;
    int32_t modeL;
    int32_t modeR;
};

/* struct vbc_src_para = {src_id, fs} */
struct P7885VbcSrcPara {
    int32_t srcId;
    int32_t fs;
};

/* struct sprd_vbc_kcontrol = {reg, mask, value} (note: mask before value) */
struct P7885VbcRegPara {
    uint32_t reg;
    uint32_t mask;
    uint32_t value;
};

/* struct vbc_dg_para = {reload, dg_id, dg_left, dg_right} */
struct P7885VbcDgPara {
    uint32_t startupReload;
    int32_t dgId;
    uint32_t dgLeft;
    uint32_t dgRight;
};

/* ------------------------------------------------------------------------ */
/* API                                                                      */
/* ------------------------------------------------------------------------ */

/*
 * Arm the audcp read side of the AP01 path for one stream direction: the scene
 * STARTUP command, then (playback only) the ag_iis0_ext_sel_v2 route bit and
 * the standalone KCTL sequence the vendor ALSA HAL issues for the Speaker
 * route, including the VBC profile SHAREMEM_SET. Idempotent per direction; a
 * failure is reported but the caller may still continue.
 */
int32_t P7885VbcDspArm(enum AudioStreamType streamType);

/*
 * SND_VBC_DSP_FUNC_HW_TRIGGER for one direction (start = 1 when the fifo and
 * the dma request are about to be enabled, 0 when the dma request is off).
 * Fire and forget on the vendor side, so this cannot block.
 */
int32_t P7885VbcDspTrigger(enum AudioStreamType streamType, bool start);

/*
 * Teardown of one direction: scene SHUTDOWN. The route kctls and the profile
 * stay latched for the next open.
 */
void P7885VbcDspDisarm(enum AudioStreamType streamType);

#endif /* P7885_UADM_VBC_DSP_H */
