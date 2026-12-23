/*
 * Copyright (c) 2026 SwanLink (Jiangsu) Technology Development Co., LTD.
 *
 * HDF is dual licensed: you can use it either under the terms of
 * the GPL, or the BSD license, at your option.
 * See the LICENSE file in the root of this repository for complete details.
 */

/*
 * P7885 (Unisoc uis7885) UADM codec driver - UMP9620 PMIC codec.
 *
 * The analog block sits behind the PMIC ADI (SPI) regmap exported by
 * drivers/mfd/sprd-sc27xx-spi.c (32 bit register, 32 bit value, stride 4).
 * The analog node ("unisoc,ump9620-audio-codec") carries the ADI window in
 * its "reg" property; callers use AP window addresses (0x3000..0x30FF) and
 * P7885CodecTranslate() maps them as adiReg = apReg - 0x3000 + anaOffset.
 *
 * Volume / gain model:
 *   render  volume 0..15  -> output PGA in ANA_CDC8 (0 mute, 15 loudest):
 *                            HPL_G+HPR_G, RCV_G (inverted), AO_G
 *   render  gain   0..2   -> DAC interpolation gain DA_IG in ANA_DAC0
 *   render  route        -> ANA_DAC1 / ANA_DAC2 analog DAC output buffers
 *   capture volume 0..7   -> ADC PGA ADPGAL_G / ADPGAR_G (native 3 bit)
 *   capture gain   0..7   -> same ADC PGA stage, cached for GetGain only
 *
 * The digital (DP) block is the AGCP mmio window of the "digital-codec" node
 * (0x56360000, span 0x800), mapped separately from the pmic adi bus; the AGCP
 * clock/EB gate it depends on is opened by P7885GateEnable().
 *
 * Analog power: the vendor codec relies on the DAPM regulator tree in sc2730
 * power/sprd-audio-power.c (VREG -> VB -> BG -> BIAS -> MICBIASx, then DCL ->
 * DIG_CLK_* -> CLK_DCL_32K) plus arch_audio_codec_analog_enable() for the
 * AUDIF / 26M clocks. That sequence is replayed here through the same PMIC
 * ADI regmap.
 *
 * Guarded by CONFIG_DRIVERS_HDF_AUDIO_UADM_P7885 (default n).
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/string.h>

#include "audio_common.h"
#include "audio_driver_log.h"
#include "codec_driver_interface.h"
#include "hdf_base.h"
#include "hdf_device_desc.h"
#include "osal_mutex.h"
#include "p7885_uadm_audio.h"

#define HDF_LOG_TAG p7885_codec_audio

/* AP analog register window, see sprd-audio-common.h CODEC_AP_BASE_AGCP. */
#define P7885_CODEC_AP_BASE        0x3000U
/* SPRD_CODEC_AP_END, the last AP analog register (AUD_CFGA_RF + 0x290). */
#define P7885_CODEC_AP_END         0x3290U
/*
 * Digital (DP) bank shares the flat vendor numbering with the analog window
 * but sits on the AGCP mmio window, not the pmic adi bus: these addresses
 * must never reach the ADI translator.
 */
#define P7885_CODEC_DP_BASE        0x1000U
#define P7885_CODEC_DP_END         (P7885_CODEC_DP_BASE + 0x2F5U)
/*
 * ADie window on top of the analog block (CTL_BASE_AUD_CFGA_RF - 0x1000 + 0x100),
 * i.e. the same AP address space as the 0x3000 window shifted by 0xF00; see
 * P7885CodecTranslate().
 */
#define P7885_CODEC_TOPA_BASE      (P7885_CODEC_AP_BASE - 0x1000U + 0x100U)
#define P7885_CODEC_ADI_MAX_REG    0xFFFFU
#define P7885_CODEC_ANA_OFFSET_DEF 0x1000U
#define P7885_CODEC_RAIL_WAIT_US   500U

/*
 * ANA_GLB global block: absolute ADI addresses used as-is by the vendor
 * sci_adi_* helpers, not part of the AP analog window. UMP9620 has
 * CTL_BASE_ANA_GLB = 0x2000 (SC2730 has 0x1800).
 */
#define P7885_ANA_GLB_BASE      0x2000U
#define P7885_ANA_GLB_END       0x23FFU
#define P7885_GLB_ARM_MODULE_EN (P7885_ANA_GLB_BASE + 0x0008U)
#define P7885_GLB_ARM_CLK_EN    (P7885_ANA_GLB_BASE + 0x000CU)
#define P7885_GLB_SOFT_RST0     (P7885_ANA_GLB_BASE + 0x0014U)
#define P7885_GLB_XTL_WAIT_CTRL (P7885_ANA_GLB_BASE + 0x0378U)
#define P7885_GLB_AUDIO_CTRL0   (P7885_ANA_GLB_BASE + 0x0394U)
/* ADD0 DATA SEL (0x234C): Mic route selects ADD0_DATA_MIC13. */
#define P7885_GLB_ADD0_DATA_SEL (P7885_ANA_GLB_BASE + 0x034CU)
#define P7885_ADD0_DATA_MASK    0x0180U
#define P7885_ADD0_DATA_MIC13   0x0100U

/* ANA_REG_GLB_ARM_MODULE_EN */
#define P7885_ANA_AUD_EN            0x0010U /* BIT(4) */

/* ANA_REG_GLB_ARM_CLK_EN */
#define P7885_CLK_AUD_IF_EN         0x0001U /* BIT(0) 6.5M audio interface */
#define P7885_CLK_AUD_IF_6P5M_EN    0x0002U /* BIT(1) */
#define P7885_CLK_AUD_SCLK_EN       0x0080U /* BIT(7) */

/* ANA_REG_GLB_AUDIO_CTRL0 */
#define P7885_CLK_AUD_IF_6P5M_TX_INV_EN 0x0002U /* BIT(1) */

/* ANA_REG_GLB_XTL_WAIT_CTRL */
#define P7885_XTL_EN                0x0100U /* BIT(8) 26M reference */

/* ANA_REG_GLB_SOFT_RST0 */
#define P7885_AUD_SOFT_RST          0x0100U /* BIT(8) */
#define P7885_AUDTX_SOFT_RST        0x1000U /* BIT(12) */
#define P7885_AUDRX_SOFT_RST        0x2000U /* BIT(13) */

/* AP window addresses of the analog registers used below. */
#define P7885_ANA_PMU0  (P7885_CODEC_AP_BASE + 0x0000U)
#define P7885_ANA_PMU1  (P7885_CODEC_AP_BASE + 0x0004U)
#define P7885_ANA_CLK0  (P7885_CODEC_AP_BASE + 0x0068U)
#define P7885_ANA_DCL1  (P7885_CODEC_AP_BASE + 0x0100U)

/* Headset jack detection front-end: ANA_HDT0/HDT2 enables, ANA_STS0 status. */
#define P7885_ANA_HDT0  (P7885_CODEC_AP_BASE + 0x00D0U)
#define P7885_ANA_HDT2  (P7885_CODEC_AP_BASE + 0x00D8U)
#define P7885_ANA_STS0  (P7885_CODEC_AP_BASE + 0x0184U)

#define P7885_HEDET_VREF_EN     0x8000U /* BIT(15) */
#define P7885_HEDET_GDET_EN     0x0080U /* BIT(7)  */
#define P7885_HEDET_MDET_EN     0x8000U /* BIT(15) */
#define P7885_HEDET_LDETH_EN    0x0200U /* BIT(9)  */
#define P7885_HEDET_LDETL_EN    0x0010U /* BIT(4)  */
#define P7885_HEDET_INSERT_ALL  0x8000U /* BIT(15) */
#define P7885_ANA_CDC0  (P7885_CODEC_AP_BASE + 0x0074U)
#define P7885_ANA_CDC1  (P7885_CODEC_AP_BASE + 0x0078U)
#define P7885_ANA_CDC2  (P7885_CODEC_AP_BASE + 0x007CU)
#define P7885_ANA_CDC3  (P7885_CODEC_AP_BASE + 0x0080U)
#define P7885_ANA_CDC4  (P7885_CODEC_AP_BASE + 0x0084U)
#define P7885_ANA_CDC5  (P7885_CODEC_AP_BASE + 0x0088U)
#define P7885_ANA_CDC6  (P7885_CODEC_AP_BASE + 0x008CU)
#define P7885_ANA_CDC8  (P7885_CODEC_AP_BASE + 0x0094U)
#define P7885_ANA_CDC9  (P7885_CODEC_AP_BASE + 0x0098U)
#define P7885_ANA_CDC10 (P7885_CODEC_AP_BASE + 0x009CU)
#define P7885_ANA_CDC12 (P7885_CODEC_AP_BASE + 0x00A4U)
#define P7885_ANA_CDC14 (P7885_CODEC_AP_BASE + 0x00ACU)
#define P7885_ANA_DAC0  (P7885_CODEC_AP_BASE + 0x0050U)
#define P7885_ANA_DAC1  (P7885_CODEC_AP_BASE + 0x0054U)
#define P7885_ANA_DAC2  (P7885_CODEC_AP_BASE + 0x0058U)

/*
 * TOPA / ADie window: ADie side clock, reset and data gates of the DAC,
 * opened by sprd_codec_power_enable() and the playback DAPM switches.
 */
#define P7885_TOPA_CLK_EN         (P7885_CODEC_TOPA_BASE + 0x0000U)
#define P7885_TOPA_SOFT_RST       (P7885_CODEC_TOPA_BASE + 0x0004U)
#define P7885_TOPA_LP_MODULE_CTRL (P7885_CODEC_TOPA_BASE + 0x0008U)
#define P7885_TOPA_AUDIF_CTL0     (P7885_CODEC_TOPA_BASE + 0x0040U)

#define P7885_TOPA_CLK_6P5M_EN    0x0002U /* BIT(1) audif 6.5M of the ADie */
#define P7885_TOPA_DAC_POST_RST   0x0004U /* BIT(2) */
#define P7885_TOPA_DIG_6P5M_RST   0x0002U /* BIT(1) */
#define P7885_TOPA_DAC_EN_L       0x0004U /* BIT(2) */
#define P7885_TOPA_DAC_EN_R       0x0010U /* BIT(4) */
#define P7885_TOPA_ADC_EN_L       0x0008U /* BIT(3) "ADie Digital ADCL Switch" */
#define P7885_TOPA_ADC_EN_R       0x0020U /* BIT(5) "ADie Digital ADCR Switch" */
#define P7885_TOPA_AUDIF_5P_MODE  0x0010U /* BIT(4) */

/* ANA_CDC1 mic mixer switches. */
#define P7885_MIC1PGAL_EN   0x02U /* BIT(1) main mic -> ADCL PGA */
#define P7885_MIC2PGAR_EN   0x01U /* BIT(0) aux mic  -> ADCR PGA */
#define P7885_HMICPGAL_EN   0x08U /* BIT(3) headset mic -> ADCL PGA */
#define P7885_HMICPGAR_EN   0x04U /* BIT(2) headset mic -> ADCR PGA */

/* ANA_CDC2 ADC PGA: ADPGAL_G[5:3], ADPGAR_G[2:0] (vendor ADPGA_1_G / ADPGA_2_G). */
#define P7885_ADPGAL_SHIFT  3U
#define P7885_ADPGAR_SHIFT  0U
#define P7885_ADC_PGA_MASK  0x07U
#define P7885_ADC_PGA_MAX   0x07U
#define P7885_ADPGA3_SHIFT  6U            /* vendor ADPGA_3_G[8:6] */

/*
 * The Mic route sets ADC_1/2/3 Gain to 6; the top step (7, +21 dB) is used
 * here because the field is rewritten on every capture power on and closes
 * part of the level gap against the vendor ASoC card.
 */
#define P7885_ADC_PGA_ROUTE_GAIN 7U

/*
 * ANA_CDC3 (AP offset 0x80): vendor writes bit[15:12] = 0xC, bit[11:10] = 1,
 * bit[9:8] = 1, turning the reset value 0x050f into 0xc50f.
 */
/* masks are the unshifted field widths; P7885CodecUpdateBits() shifts them */
#define P7885_CDC3_F15_12_MASK  0xFU
#define P7885_CDC3_F15_12_SHIFT 12U
#define P7885_CDC3_F15_12_VAL   0x0CU
#define P7885_CDC3_F11_10_MASK  0x3U
#define P7885_CDC3_F11_10_SHIFT 10U
#define P7885_CDC3_F11_10_VAL   0x1U
#define P7885_CDC3_F9_8_MASK    0x3U
#define P7885_CDC3_F9_8_SHIFT   8U
#define P7885_CDC3_F9_8_VAL     0x1U

/*
 * Tail of the vendor adc power-on sequence: ANA_CDC5 BIT8, then ANA_DCL1
 * BIT14 / BIT15 / BIT13 (power-off clears the same mask).
 */
#define P7885_ADC_BUF_PWR_EN   0x0100U /* ANA_CDC5 BIT(8)  */
#define P7885_ADC_DIG_RAIL_B13 0x2000U /* ANA_DCL1 BIT(13) */
#define P7885_ADC_DIG_RAIL_B14 0x4000U /* ANA_DCL1 BIT(14) */
#define P7885_ADC_DIG_RAIL_B15 0x8000U /* ANA_DCL1 BIT(15) */

/* ANA_CDC0 ADC / ADPGA top: only the ADC1 chain used by the mics */
#define P7885_ADC_1_CLK_RST       0x0002U /* BIT(1) */
#define P7885_ADC_1_RST           0x0008U /* BIT(3) */
#define P7885_ADC_1_CLK_EN        0x0020U /* BIT(5) "ADC_1_CLK" */
#define P7885_ADC_1_EN            0x0080U /* BIT(7) "ADC_1 Switch" */
#define P7885_ADPGA_2_EN          0x0100U /* BIT(8) "ADC_2 Gain", not on the main mic route */
#define P7885_ADPGA_1_EN          0x0200U /* BIT(9) "ADC_1 Gain" */
#define P7885_PGA_ADC_VCM_VREF_BUF_EN 0x0400U /* BIT(10) "ADC_VREF_BUF" */
#define P7885_PGA_ADC_IBIAS_EN    0x0800U /* BIT(11) "ADC_IBIAS" */
/* ADC1 chain needs the VCM / VREF buffer and IBIAS: bits 11/10/9/7/5 */
#define P7885_ADC_1_CHAIN_EN \
    (P7885_ADC_1_EN | P7885_ADC_1_CLK_EN | P7885_ADPGA_1_EN | P7885_PGA_ADC_VCM_VREF_BUF_EN | \
    P7885_PGA_ADC_IBIAS_EN)
#define P7885_ADC_1_SUPPLY_EN (P7885_ADC_1_CHAIN_EN & ~P7885_ADC_1_EN)

/*
 * ANA_CDC1 mic mixer: ADC_1 Mixer <- MIC1PGA_1 <- MIC Pin, written on capture
 * power-on because no HAL UpdateRoute arrives for capture.
 */
#define P7885_MIC_MIXER_MASK \
    (P7885_MIC1PGAL_EN | P7885_MIC2PGAR_EN | P7885_HMICPGAL_EN | P7885_HMICPGAR_EN)

/* ANA_CDC4 ADC data gate. */
#define P7885_ADL_DAT_GATE_EN 0x80U /* BIT(7) */
#define P7885_ADR_DAT_GATE_EN 0x40U /* BIT(6) */

/*
 * ANA_DAC0: DAC LDO and the interpolation gain. The gain field is inverted on
 * this codec (the vendor marks the TLV as MAX_INVERT): 0 is the loudest step.
 */
#define P7885_DA_LDO_BYPASS  0x0100U /* BIT(8) DAC LDO bypassed        */
#define P7885_DA_LDO_EN      0x0200U /* BIT(9) DAC LDO enabled         */
#define P7885_DA_LDO_TRIM    0x00F0U /* BIT(7)..BIT(4) LDO trim        */
#define P7885_DA_LDO_V       0x000CU /* BIT(3)..BIT(2) LDO voltage     */
#define P7885_DA_LDO_TRIM_VAL 0x00FCU /* vendor sprd_hp_thd_n() value  */
#define P7885_DA_IG_SHIFT    0U
#define P7885_DA_IG_MASK     0x03U /* BIT(1)..BIT(0) */
#define P7885_DA_IG_MAX      0x02U

/*
 * ANA_DAC1 / ANA_DAC2 are the analog output buffers of the DAC. Nothing is
 * audible until the pair of the active route is enabled here, the digital
 * blocks alone stay silent. Layout and enable order follow the vendor DAPM
 * events daaol_en_event / daaor_en_event / daao_os_event / dahp_os_event.
 */
#define P7885_DA_BUF_ITRIM   0x0100U /* BIT(8) buffer bias trim       */
#define P7885_DA_L_EN         0x0040U /* BIT(6) ANA_DAC1/2 left buffer */
#define P7885_DA_R_EN         0x0020U /* BIT(5) ANA_DAC1/2 right buffer*/
#define P7885_DA_OS_EN        0x0010U /* BIT(4) offset stage           */
#define P7885_DA_OS_INV       0x0008U /* BIT(3) offset stage inverted  */
#define P7885_DA_OS_D_MASK    0x0007U /* BIT(2)..BIT(0) offset code    */
#define P7885_DA_OS_D_VAL     0x0005U

#define P7885_DAHP_EN_BITS    (P7885_DA_L_EN | P7885_DA_R_EN) /* headphone   */
#define P7885_DAAO_EN_BITS    (P7885_DA_L_EN | P7885_DA_R_EN) /* AO / lineout*/

/*
 * ANA_CDC5 is the DAC buffer DC calibration block, not a DAC enable: it only
 * selects how each of the four buffers is calibrated. NOT_CAL keeps them in
 * software mode, which is what the vendor programs before enabling a buffer.
 */
#define P7885_DAC_BUF_DCCAL_EN 0x0924U /* BIT(11),(8),(5),(2) */
#define P7885_DAC_BUF_CAL_SEL  0x0492U /* BIT(10),(7),(4),(1) */
#define P7885_DAC_BUF_CAL_CLR  0x024AU /* BIT(9),(6),(3),(0)  */
/* per-buffer CAL_MODE_SEL bits, selected only for the buffers actually on */
#define P7885_DAHPL_BUF_CAL_SEL 0x0400U /* BIT(10) */
#define P7885_DAHPR_BUF_CAL_SEL 0x0080U /* BIT(7)  */
#define P7885_DAAOL_BUF_CAL_SEL 0x0010U /* BIT(4)  */
#define P7885_DAAOR_BUF_CAL_SEL 0x0002U /* BIT(1)  */
/* per-buffer DCCAL_EN bits, cleared by the vendor <buf>_en_event on */
#define P7885_DAHPL_BUF_DCCAL_EN 0x0800U /* BIT(11) */
#define P7885_DAHPR_BUF_DCCAL_EN 0x0100U /* BIT(8)  */
#define P7885_DAAOL_BUF_DCCAL_EN 0x0020U /* BIT(5)  */
#define P7885_DAAOR_BUF_DCCAL_EN 0x0004U /* BIT(2)  */

/* ANA_CDC12 driver soft ramp, ANA_CDC14 AO output current. */
#define P7885_DRV_SOFT_EN     0x0008U /* BIT(3) */
#define P7885_AO_CUR_EN       0x0001U /* BIT(0) */

/*
 * ANA_CDC8 output PGA: AO_G[15:12], RCV_G[11:8], HPL_G[7:4], HPR_G[3:0].
 * HP / receiver stages are inverted (raw 0 = loudest, raw 0xf = mute); the AO
 * stage is straight (raw 0 = 0 dB). The speaker is driven through the HP
 * output into the external AW87xxx amplifier, so its level is HPL_G/HPR_G.
 */
#define P7885_AO_G_SHIFT     12U
#define P7885_RCV_G_SHIFT    8U
#define P7885_HPL_G_SHIFT    4U
#define P7885_HPR_G_SHIFT    0U
#define P7885_OUT_PGA_MASK   0x0FU
#define P7885_OUT_PGA_MAX    0x0FU

/* ANA_CDC9 output mixers (names and bit positions per ump9620 sprd-codec.h). */
#define P7885_SDAAOL_AO      0x20U /* BIT(5) DAC left  -> AO (speaker amp input) */
#define P7885_SDAAOR_AO      0x10U /* BIT(4) DAC right -> AO */
#define P7885_SDALHPL        0x08U /* BIT(3) DACL -> HP left */
#define P7885_SDARHPR        0x04U /* BIT(2) DACR -> HP right */
#define P7885_SDAAOL_RCV     0x02U /* BIT(1) AOL -> receiver */
#define P7885_SDAHPL_RCV     0x01U /* BIT(0) HPL -> receiver */
#define P7885_CDC9_OWN_MASK  0x3FU

/* ANA_CDC10 output driver enables. */
#define P7885_HPL_EN         0x08U /* BIT(3) */
#define P7885_HPR_EN         0x04U /* BIT(2) */
#define P7885_RCV_EN         0x02U /* BIT(1) */
#define P7885_AO_EN          0x01U /* BIT(0) AO output stage, feeds the ext PA */
#define P7885_CDC10_OWN_MASK 0x0FU

/* ANA_PMU0: analog bias / charge pump rails. */
#define P7885_VB_EN          0x2000U /* BIT(13) */
#define P7885_VB_SLEEP_EN    0x0400U /* BIT(10) */
#define P7885_BG_EN          0x0200U /* BIT(9) bandgap */
#define P7885_BIAS_EN        0x0010U /* BIT(4) */
#define P7885_CP_EN          0x0008U /* BIT(3) headphone charge pump */
#define P7885_CP_LDO_EN      0x0002U /* BIT(1) */

/* ANA_PMU1: microphone bias rails (sprd-codec.h of ump9620). */
#define P7885_MIC1_BIAS_EN        0x0001U /* BIT(0) */
#define P7885_MIC2_BIAS_EN        0x0002U /* BIT(1) */
#define P7885_HMIC_BIAS_EN        0x0008U /* BIT(3) headset mic, BIT(2) is MIC3 */
#define P7885_HMIC_BIAS_SOFT_EN   0x2000U /* BIT(13) */
#define P7885_HMIC_BIAS_VREF_SEL  0x1000U /* BIT(12) */

/* ANA_CLK0: analog clock tree. */
#define P7885_ANA_CLK_EN      0x8000U /* BIT(15) */
#define P7885_CLK_DCL_32K_EN  0x2000U /* BIT(13) */
#define P7885_CLK_DCL_6M5_EN  0x1000U /* BIT(12) */
#define P7885_CLK_DIG_6M5_EN  0x0800U /* BIT(11) */
#define P7885_CLK_ADC_EN      0x0200U /* BIT(9) */
#define P7885_CLK_DAC_EN      0x0100U /* BIT(8) */
#define P7885_CLK_CP_EN       0x0080U /* BIT(7) */

/* ANA_DCL1: digital clock distribution of the analog block. */
#define P7885_DCL_EN               0x0200U /* BIT(9) */
#define P7885_DIG_CLK_DAC_BUF_EN  0x1000U /* BIT(12) DAC buffer clock  */
#define P7885_DIG_CLK_RCV_EN      0x0800U /* BIT(11) receiver clock    */
#define P7885_DIG_CLK_INTC_EN      0x0100U /* BIT(8) */
#define P7885_DIG_CLK_HID_EN       0x0080U /* BIT(7) */
#define P7885_DIG_CLK_HPDPOP_EN    0x0010U /* BIT(4) headphone depop    */
#define P7885_DIG_CLK_DRV_SOFT_EN  0x0002U /* BIT(1) driver soft ramp   */
#define P7885_DIG_CLK_DAC_RENDER \
    (P7885_DIG_CLK_DAC_BUF_EN | P7885_DIG_CLK_DRV_SOFT_EN)

/* ------------------------------------------------------------------------ */
/* charge pump (CP) / headphone depop / audif DC offset (ump9620 sprd-codec.h) */
/* ------------------------------------------------------------------------ */
/*
 * The headphone output stage is fed by a charge pump whose negative rail is
 * powered down at reset, and the HP driver stays muted until the depop ramp
 * reports DVLD. The vendor brings both up from the CP / HP DPOP DAPM supplies;
 * UADM replays them here.
 */
#define P7885_ANA_PMU7  (P7885_CODEC_AP_BASE + 0x001CU)
#define P7885_ANA_DCL5  (P7885_CODEC_AP_BASE + 0x0110U)
#define P7885_ANA_DCL7  (P7885_CODEC_AP_BASE + 0x0118U)
#define P7885_ANA_DCL8  (P7885_CODEC_AP_BASE + 0x011CU)
#define P7885_ANA_DCL10 (P7885_CODEC_AP_BASE + 0x0124U)
#define P7885_ANA_DCL11 (P7885_CODEC_AP_BASE + 0x0128U)
#define P7885_ANA_DCL14 (P7885_CODEC_AP_BASE + 0x0134U)
#define P7885_ANA_STS1  (P7885_CODEC_AP_BASE + 0x0188U)
#define P7885_TOPA_ANA_ET1 (P7885_CODEC_TOPA_BASE + 0x000CU)

/* ANA_PMU0 CP comparator enable, ANA_PMU7 negative rail power-down. */
#define P7885_CP_AD_EN        0x0004U /* BIT(2) */
#define P7885_CP_NEG_PD_VNEG  0x0400U /* BIT(10) */
#define P7885_CP_NEG_PD_FLYP  0x0200U /* BIT(9) */
#define P7885_CP_NEG_PD_FLYN  0x0100U /* BIT(8) */
#define P7885_CP_NEG_PD_MASK \
    (P7885_CP_NEG_PD_VNEG | P7885_CP_NEG_PD_FLYP | P7885_CP_NEG_PD_FLYN)

/* ANA_CLK0 CP 32K clock (the depop / comparator time base). */
#define P7885_CLK_CP_32K_EN   0x0040U /* BIT(6) */

/* ANA_DCL10 / DCL11 / DCL14 CP soft enable, negative voltage and calibration. */
#define P7885_CP_POS_SOFT_EN         0x0800U /* BIT(11) */
#define P7885_CP_NEG_SOFT_EN         0x0020U /* BIT(5) */
#define P7885_CP_AD_CMP_CAL_EN       0x2000U /* BIT(13) */
#define P7885_CP_AD_CMP_AUTO_CAL_EN  0x1000U /* BIT(12) */
#define P7885_CP_AD_CMP_CAL_AVG_MASK  0x0003U /* BIT(15)..BIT(14) */
#define P7885_CP_AD_CMP_CAL_AVG_SHIFT 14U
#define P7885_CP_AD_CMP_AUTO_CAL_RANGE 0x8000U /* DCL11 BIT(15) */
#define P7885_CP_NEG_HV_MASK  0x00FFU /* DCL14 BIT(15)..BIT(8) */
#define P7885_CP_NEG_HV_SHIFT 8U
#define P7885_CP_NEG_HV_VAL   0x00E1U /* ASIC 1.62V suggestion */
#define P7885_CP_NEG_LV_MASK  0x00FFU /* DCL14 BIT(7)..BIT(0) */
#define P7885_CP_NEG_LV_VAL   0x009EU

/* ANA_DCL5 / DCL7 / DCL8 headphone depop ramp. */
#define P7885_HP_DPOP_EN         0x0040U /* BIT(6) */
#define P7885_HP_DPOP_AUTO_EN    0x0020U /* BIT(5) */
#define P7885_HP_DPOP_FDIN_EN    0x0010U /* BIT(4) */
#define P7885_HP_DPOP_FDOUT_EN   0x0008U /* BIT(3) */
#define P7885_HP_DPOP_CHG_OFF_PD 0x0004U /* BIT(2) */
#define P7885_HPL_DPOP_CHG       0x0002U /* BIT(1) */
#define P7885_HPR_DPOP_CHG       0x0001U /* BIT(0) */
#define P7885_HP_DCV_VAL1_MASK   0x000FU /* DCL7 BIT(3)..BIT(0) */
#define P7885_HP_DCV_VAL2_MASK   0x000FU /* DCL8 BIT(13)..BIT(10) */
#define P7885_HP_DCV_VAL2_SHIFT  10U

/* ANA_STS1 depop valid flags (hp_dpop_dvld_check polls these). */
#define P7885_HPL_DPOP_DVLD      0x0010U /* BIT(4) */
#define P7885_HPR_DPOP_DVLD      0x0008U /* BIT(3) */
#define P7885_HP_DPOP_DVLD_MASK  (P7885_HPL_DPOP_DVLD | P7885_HPR_DPOP_DVLD)
/* fdin_dvld_check_event polls BIT(0) of ANA_STS1 for the receiver path. */
#define P7885_RCV_DVLD           0x0001U /* BIT(0) */

/* audif DC offset (TOPA ANA_ET1): DA0_DC[13:7], DA1_DC[6:0], vendor offset 6. */
#define P7885_DA_DC_MASK   0x3FFFU
#define P7885_DA_DC_OS_VAL 0x0306U /* (6 << 7) | 6 */

/* Volume / gain thresholds reported to the audio service. */
#define P7885_RENDER_VOL_MIN 0U
#define P7885_RENDER_VOL_MAX 15U
#define P7885_CAPTURE_VOL_MIN 0U
#define P7885_CAPTURE_VOL_MAX 7U
#define P7885_RENDER_GAIN_MIN 0U
#define P7885_RENDER_GAIN_MAX 2U
#define P7885_CAPTURE_GAIN_MIN 0U
#define P7885_CAPTURE_GAIN_MAX 7U

/* Route switch pseudo register and bit mapping are defined in p7885_uadm_audio.h. */
struct P7885CodecState {
    struct regmap *regmap;
    struct device *pmicDev;
    void __iomem *dpBase;
    uint32_t anaOffset;
    uint32_t renderRate;
    uint32_t captureRate;
    uint32_t routeSwitchState;
    enum AudioPortPin descPins;
    enum AudioPortPin capturePins;
    enum AudioCategory category;
    uint32_t renderVolume;
    uint32_t captureVolume;
    uint32_t renderGain;
    uint32_t captureGain;
    enum AudioChannelMode channelMode;
    bool renderMuted;
    bool captureMuted;
    bool powered;
    bool renderRunning;
    bool captureRunning;
};

static struct P7885CodecState g_codecState;
static struct OsalMutex g_codecMutex;
static bool g_codecMutexReady = false;

static enum AudioPortPin P7885CodecResolveRenderPins(enum AudioPortPin descPins)
{
    const uint32_t sw = g_codecState.routeSwitchState;

    if ((sw & P7885_ROUTE_SWITCH_EARPIECE) != 0U) {
        return PIN_OUT_EARPIECE;
    }
    if ((sw & P7885_ROUTE_SWITCH_HEADPHONE) != 0U) {
        return PIN_OUT_HEADSET;
    }
    if ((sw & P7885_ROUTE_SWITCH_SPEAKER) != 0U) {
        return PIN_OUT_SPEAKER;
    }
    return descPins;
}

static enum AudioPortPin P7885CodecResolveCapturePins(enum AudioPortPin descPins)
{
    const uint32_t sw = g_codecState.routeSwitchState;

    if ((sw & P7885_ROUTE_SWITCH_CAPTURE_HS) != 0U) {
        return PIN_IN_HS_MIC;
    }
    if ((sw & P7885_ROUTE_SWITCH_CAPTURE_MIC) != 0U) {
        return PIN_IN_MIC;
    }
    return descPins;
}

/* ump9620 first: the two chips differ in the analog global page (P7885_ANA_GLB_BASE) */
static const char * const g_codecAnaCompat[] = {
    "unisoc,ump9620-audio-codec",
    "unisoc,sc2730-audio-codec",
    "sprd,sc27xx-audio-codec",
};

/*
 * Vendor address normalisation: CODEC_REG() maps every register of the AP
 * range (TOPA 0x2100.. up to the analog block end) as
 * reg - CODEC_AP_BASE_AGCP + codec_reg_offset, so the TOPA window lands below
 * anaOffset as well.
 */
static int32_t P7885CodecTranslate(const struct P7885CodecState *state, uint32_t reg, uint32_t *adiReg)
{
    uint32_t adi;

    /* The ANA_GLB page is an absolute ADI address space reached through
     * P7885CodecReadAdi()/P7885CodecWriteAdi(); it never comes through here. */
    if ((reg >= P7885_CODEC_AP_BASE) && (reg <= P7885_CODEC_AP_END)) {
        /* AP analog window. */
        adi = (reg - P7885_CODEC_AP_BASE) + state->anaOffset;
    } else if ((reg >= P7885_CODEC_TOPA_BASE) && (reg < P7885_CODEC_AP_BASE)) {
        /* TOPA window, the base sits above the register: move the analog base
         * down by the distance to it instead of underflowing the subtraction. */
        adi = state->anaOffset - (P7885_CODEC_AP_BASE - reg);
    } else if (reg < P7885_CODEC_DP_BASE) {
        /* Accept bare register offsets inside the AP window as well. */
        adi = reg + state->anaOffset;
    } else {
        /* the digital bank and anything outside the AP / TOPA windows is not on ADI */
        AUDIO_DEVICE_LOG_ERR("reg 0x%x is not an analog register (dp 0x%x..0x%x), refused.",
            reg, P7885_CODEC_DP_BASE, P7885_CODEC_DP_END);
        return HDF_ERR_INVALID_PARAM;
    }

    if (adi > P7885_CODEC_ADI_MAX_REG) {
        AUDIO_DEVICE_LOG_ERR("adi reg 0x%x out of range, ap reg 0x%x.", adi, reg);
        return HDF_ERR_INVALID_PARAM;
    }

    *adiReg = adi;
    return HDF_SUCCESS;
}

/* Raw ADI access, no translation: ANA_GLB registers are absolute addresses. */
static int32_t P7885CodecReadAdi(uint32_t adiReg, uint32_t *value)
{
    uint32_t val = 0;
    int ret;

    if (value == NULL || g_codecState.regmap == NULL) {
        return HDF_ERR_INVALID_PARAM;
    }

    ret = regmap_read(g_codecState.regmap, adiReg, &val);
    if (ret != 0) {
        AUDIO_DEVICE_LOG_ERR("read adi 0x%x failed, ret=%d.", adiReg, ret);
        return HDF_FAILURE;
    }

    *value = val;
    return HDF_SUCCESS;
}

static int32_t P7885CodecWriteAdi(uint32_t adiReg, uint32_t value)
{
    int ret;

    if (g_codecState.regmap == NULL) {
        return HDF_ERR_NOT_SUPPORT;
    }

    /* The vendor ADI helper only ever updates the low 16 bits of a PMIC word. */
    ret = regmap_update_bits(g_codecState.regmap, adiReg, 0xFFFFU, value & 0xFFFFU);
    if (ret != 0) {
        AUDIO_DEVICE_LOG_ERR("write adi 0x%x val 0x%x failed, ret=%d.", adiReg, value, ret);
        return HDF_FAILURE;
    }
    return HDF_SUCCESS;
}

/*
 * Same rule as P7885CodecSetBits below: the whole mask has to match before the
 * write is skipped, so a compound mask cannot leave one bit stuck at reset.
 */
static int32_t P7885CodecSetBitsAdi(uint32_t adiReg, uint32_t bits, bool enable)
{
    uint32_t curValue = 0;

    if (P7885CodecReadAdi(adiReg, &curValue) != HDF_SUCCESS) {
        return HDF_FAILURE;
    }
    if ((curValue & bits) == (enable ? bits : 0U)) {
        return HDF_SUCCESS;
    }

    return P7885CodecWriteAdi(adiReg, enable ? (curValue | bits) : (curValue & ~bits));
}

static int32_t P7885CodecReadReg(uint32_t reg, uint32_t *value)
{
    uint32_t adiReg = 0;

    if (P7885CodecTranslate(&g_codecState, reg, &adiReg) != HDF_SUCCESS) {
        return HDF_ERR_INVALID_PARAM;
    }
    if (P7885CodecReadAdi(adiReg, value) != HDF_SUCCESS) {
        return HDF_FAILURE;
    }
    return HDF_SUCCESS;
}

static int32_t P7885CodecWriteReg(uint32_t reg, uint32_t value)
{
    uint32_t adiReg = 0;

    if (P7885CodecTranslate(&g_codecState, reg, &adiReg) != HDF_SUCCESS) {
        return HDF_ERR_INVALID_PARAM;
    }
    if (P7885CodecWriteAdi(adiReg, value) != HDF_SUCCESS) {
        return HDF_FAILURE;
    }
    return HDF_SUCCESS;
}

static int32_t P7885CodecUpdateBits(uint32_t reg, uint32_t mask, uint32_t shift, uint32_t value)
{
    uint32_t curValue = 0;
    uint32_t fieldMask = mask << shift;
    uint32_t fieldValue = (value & mask) << shift;

    if (P7885CodecReadReg(reg, &curValue) != HDF_SUCCESS) {
        return HDF_FAILURE;
    }
    if ((curValue & fieldMask) == fieldValue) {
        return HDF_SUCCESS;
    }

    return P7885CodecWriteReg(reg, (curValue & ~fieldMask) | fieldValue);
}

/*
 * Set or clear whole bits of a register. The write is skipped only when every
 * bit of the mask already holds the wanted value.
 */
static int32_t P7885CodecSetBits(uint32_t reg, uint32_t bits, bool enable)
{
    uint32_t curValue = 0;

    if (P7885CodecReadReg(reg, &curValue) != HDF_SUCCESS) {
        return HDF_FAILURE;
    }
    if ((curValue & bits) == (enable ? bits : 0U)) {
        return HDF_SUCCESS;
    }

    return P7885CodecWriteReg(reg, enable ? (curValue | bits) : (curValue & ~bits));
}

static struct device_node *P7885CodecFindAnalogNode(void)
{
    uint32_t i;

    for (i = 0; i < ARRAY_SIZE(g_codecAnaCompat); i++) {
        struct device_node *node = of_find_compatible_node(NULL, NULL, g_codecAnaCompat[i]);
        if (node != NULL) {
            return node;
        }
    }
    return NULL;
}

static bool P7885CodecBindAnalogRegmap(struct device_node *anaNode, struct P7885CodecState *state)
{
    struct platform_device *pdev = NULL;
    struct device_node *parentNode = NULL;

    pdev = of_find_device_by_node(anaNode);
    if (pdev != NULL) {
        state->regmap = dev_get_regmap(pdev->dev.parent, NULL);
        if (state->regmap != NULL) {
            state->pmicDev = get_device(pdev->dev.parent);
        }
        put_device(&pdev->dev);
    }
    if (state->regmap == NULL) {
        parentNode = of_get_parent(anaNode);
        if (parentNode != NULL) {
            pdev = of_find_device_by_node(parentNode);
            if (pdev != NULL) {
                state->regmap = dev_get_regmap(&pdev->dev, NULL);
                if (state->regmap != NULL) {
                    state->pmicDev = get_device(&pdev->dev);
                }
                put_device(&pdev->dev);
            }
            of_node_put(parentNode);
        }
    }
    return state->regmap != NULL;
}

static int32_t P7885CodecProbeAnalog(struct P7885CodecState *state)
{
    struct device_node *anaNode = NULL;
    uint32_t regOffset = P7885_CODEC_ANA_OFFSET_DEF;
    bool bound = false;

    anaNode = P7885CodecFindAnalogNode();
    if (anaNode == NULL) {
        AUDIO_DEVICE_LOG_ERR("no sc2730 analog node found, codec stays inactive.");
        return HDF_FAILURE;
    }
    if (of_property_read_u32(anaNode, "reg", &regOffset) != 0) {
        AUDIO_DEVICE_LOG_WARNING("no 'reg' in codec node, use default 0x%x.", P7885_CODEC_ANA_OFFSET_DEF);
    }
    if (regOffset > P7885_CODEC_ADI_MAX_REG) {
        AUDIO_DEVICE_LOG_WARNING("codec node reg 0x%x is not an adi window, use default 0x%x.",
            regOffset, P7885_CODEC_ANA_OFFSET_DEF);
        regOffset = P7885_CODEC_ANA_OFFSET_DEF;
    }
    bound = P7885CodecBindAnalogRegmap(anaNode, state);
    of_node_put(anaNode);
    if (!bound) {
        AUDIO_DEVICE_LOG_ERR("pmic adi regmap is not ready, codec stays inactive.");
        return HDF_FAILURE;
    }
    state->anaOffset = regOffset;
    AUDIO_DEVICE_LOG_INFO("sc2730 codec bound, adi offset 0x%x.", regOffset);
    return HDF_SUCCESS;
}

/*
 * Open the audio access gate: the DP block and the analog clock tree are only
 * reachable once it is open.
 */
static void P7885GateEnable(void)
{
    if (P7885AudioAccessOpen() != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("audio access gate is not available, dp block will be refused.");
    }
}

/* ------------------------------------------------------------------------ */
/* digital (DP) block                                                       */
/* ------------------------------------------------------------------------ */
/*
 * The DP block is the AGCP mmio window of the "digital-codec" node (reg base
 * 0x56360000, span 0x800) referenced from the analog codec node; logical
 * CODEC_DP_BASE (0x1000) maps to offset 0 of the window. The window is only
 * touched while audcp_pmu_pwr_status4 reports the AGCP awake, writing a
 * powered down AGCP window hangs the bus.
 *
 * The sequence replays sprd_codec_digital_open() and the rate part of
 * sprd_codec_sample_rate_setting():
 *   AUD_SDM_CTL0        = 0
 *   AUD_DNS_AUTOGATE_EN / AUD_DNS_SW: NOT written (this silicon is DNS_N6L)
 *   AUD_DAC_CTL.DAC_FS_MODE   = rate table value (render)
 *   AUD_DAC_CTL.DAC_MUTE_EN   cleared before DAC_EN is set
 *   AUD_ADC_CTL.ADC_SRC_N     = 48000 / 4000 (capture, fixed 48 kHz ADC)
 *   AUD_TOP_CTL.DAC_EN_L/R or ADC_EN_L/R last
 *
 * AUD_I2S_CTL.DAC_LR_SEL is forced = 1 on this board (HP L/R data swap).
 */
#define P7885_DP_PROP            "digital-codec"
/* AGCP mmio window: 0x56360000..0x563607FF */
#define P7885_DP_WIN_OFFSET      0x0U
#define P7885_DP_WIN_SIZE        0x800U
#define P7885_DP_RATE_DEF        48000U

#define P7885_DP_TOP_CTL         0x0000U
#define P7885_DP_I2S_CTL         0x0008U /* AUD_I2S_CTL = DP_BASE + 0x0008 */
#define P7885_DP_DAC_CTL         0x000CU
#define P7885_DP_SDM_CTL0        0x0010U
#define P7885_DP_DAC_SDM_L       0x0038U
#define P7885_DP_DAC_SDM_H       0x003CU
#define P7885_DP_ADC_CTL         0x0018U
#define P7885_DP_ADC1_I2S_CTL    0x0034U /* AUD_ADC1_I2S_CTL = DP_BASE + 0x0034 */
#define P7885_DP_ADC1_SRC_N_MASK 0x00F0U /* AUD_ADC_CTL bit4-7, ADC1_SRC_N */
#define P7885_DP_ADC1_SRC_N_SHIFT 4U
#define P7885_DP_ADC_LR_SEL_BIT  0x00000004U /* AUD_I2S_CTL bit2 (ADC_LR_SEL=1) */
#define P7885_DP_ADC1_LR_SEL_BIT  0x00000001U /* AUD_ADC1_I2S_CTL bit0 (ADC1_LR_SEL=1) */
#define P7885_DP_DNS_AUTOGATE_EN 0x0084U
#define P7885_DP_DNS_SW          0x0088U

#define P7885_DP_DAC_EN_L        0x00000001U /* AUD_TOP_CTL bit0  */
#define P7885_DP_ADC_EN_L        0x00000002U /* AUD_TOP_CTL bit1  */
#define P7885_DP_DAC_EN_R        0x00000004U /* AUD_TOP_CTL bit2  */
#define P7885_DP_ADC_EN_R        0x00000008U /* AUD_TOP_CTL bit3  */
#define P7885_DP_DAC_EN_MASK     (P7885_DP_DAC_EN_L | P7885_DP_DAC_EN_R)
#define P7885_DP_ADC_EN_MASK     (P7885_DP_ADC_EN_L | P7885_DP_ADC_EN_R)
#define P7885_DP_DAC_MUTE_EN     0x00008000U /* AUD_DAC_CTL bit15 */
#define P7885_DP_DAC_FS_MASK     0x0000000FU /* AUD_DAC_CTL bit0-3 */
#define P7885_DP_ADC_SRC_N_MASK  0x0000000FU /* AUD_ADC_CTL bit0-3 */
#define P7885_DP_ADC_SRC_N_MAX   13U
#define P7885_DP_DNS_AUTOGATE_VAL 0x00003303U
#define P7885_DP_DNS_SW_BIT      0x00000001U /* AUD_DNS_SW bit0 */
#define P7885_DP_DAC_SDM_L_VAL   0x0000CD9FU /* vendor sprd_codec_sdm_init() */
#define P7885_DP_DAC_LR_SEL_BIT  0x00000002U /* AUD_I2S_CTL bit1 (DAC_LR_SEL=1) */

struct P7885DpRate {
    uint32_t rate;
    uint32_t fsMode;
};

/* SPRD_CODEC_RATE_xxx, AUD_DAC_CTL.DAC_FS_MODE encoding of the vendor. */
static const struct P7885DpRate g_p7885DpRate[] = {
    {96000U, 0U},
    {48000U, 1U},
    {44100U, 2U},
    {32000U, 3U},
    {24000U, 4U},
    {22050U, 5U},
    {16000U, 6U},
    {12000U, 7U},
    {11025U, 8U},
    {9600U, 9U},
    {8000U, 10U},
};

/* Both helpers stay inside the mapped window, an access past it would abort the
 * AGCP bus instead of returning a value. */
static uint32_t P7885DpRead(uint32_t reg)
{
    if ((g_codecState.dpBase == NULL) || (reg > (P7885_DP_WIN_SIZE - 4U))) {
        AUDIO_DEVICE_LOG_ERR("dp read 0x%x is outside the mapped window.", reg);
        return 0;
    }
    return readl_relaxed(g_codecState.dpBase + reg);
}

static void P7885DpWrite(uint32_t reg, uint32_t value)
{
    if ((g_codecState.dpBase == NULL) || (reg > (P7885_DP_WIN_SIZE - 4U))) {
        AUDIO_DEVICE_LOG_ERR("dp write 0x%x is outside the mapped window.", reg);
        return;
    }
    writel_relaxed(value, g_codecState.dpBase + reg);
}

static void P7885DpUpdateBits(uint32_t reg, uint32_t mask, uint32_t value)
{
    uint32_t curValue = P7885DpRead(reg);

    P7885DpWrite(reg, (curValue & ~mask) | (value & mask));
}

static bool P7885PdAwake(void)
{
    return P7885AudioPowered();
}

static struct device_node *P7885DpFindDigitalNode(struct device_node *anaNode)
{
    struct device_node *parentNode = NULL;
    struct device_node *digNode = of_parse_phandle(anaNode, P7885_DP_PROP, 0);

    if (digNode == NULL) {
        parentNode = of_get_parent(anaNode);
        if (parentNode != NULL) {
            digNode = of_parse_phandle(parentNode, P7885_DP_PROP, 0);
            of_node_put(parentNode);
        }
    }
    return digNode;
}

static int32_t P7885DpMapWindow(struct device_node *digNode, struct resource *res, void __iomem **base)
{
    if (of_address_to_resource(digNode, 0, res) != 0) {
        AUDIO_DEVICE_LOG_ERR("digital codec node has no reg, dp block not available.");
        of_node_put(digNode);
        return HDF_FAILURE;
    }
    if (resource_size(res) < (resource_size_t)(P7885_DP_DNS_SW + 4U)) {
        AUDIO_DEVICE_LOG_ERR("digital codec reg span 0x%x does not cover the dp registers.",
            (uint32_t)resource_size(res));
        of_node_put(digNode);
        return HDF_FAILURE;
    }
    of_node_put(digNode);
    *base = ioremap(res->start + P7885_DP_WIN_OFFSET, P7885_DP_WIN_SIZE);
    if (*base == NULL) {
        AUDIO_DEVICE_LOG_ERR("dp window map at 0x%lx failed.",
            (unsigned long)(res->start + P7885_DP_WIN_OFFSET));
        return HDF_FAILURE;
    }
    return HDF_SUCCESS;
}

static int32_t P7885DpOpen(void)
{
    struct device_node *anaNode = NULL;
    struct device_node *digNode = NULL;
    struct resource res = {0};
    void __iomem *base = NULL;

    if (g_codecState.dpBase != NULL) {
        return HDF_SUCCESS;
    }
    if (P7885AudioAccessOpen() != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("audio access gate is closed, dp block left untouched.");
        return HDF_ERR_NOT_SUPPORT;
    }
    if (!P7885PdAwake()) {
        AUDIO_DEVICE_LOG_ERR("agdsp power domain is not up, dp block left untouched.");
        return HDF_ERR_NOT_SUPPORT;
    }
    anaNode = P7885CodecFindAnalogNode();
    if (anaNode == NULL) {
        AUDIO_DEVICE_LOG_ERR("no analog codec node, dp block not available.");
        return HDF_FAILURE;
    }
    digNode = P7885DpFindDigitalNode(anaNode);
    of_node_put(anaNode);
    if (digNode == NULL) {
        AUDIO_DEVICE_LOG_ERR("no 'digital-codec' phandle, dp block not available.");
        return HDF_FAILURE;
    }
    if (P7885DpMapWindow(digNode, &res, &base) != HDF_SUCCESS) {
        return HDF_FAILURE;
    }
    g_codecState.dpBase = base;
    P7885DpWrite(P7885_DP_SDM_CTL0, 0U);
    P7885DpUpdateBits(P7885_DP_I2S_CTL, P7885_DP_DAC_LR_SEL_BIT, P7885_DP_DAC_LR_SEL_BIT);
    AUDIO_DEVICE_LOG_INFO("dp block at 0x%lx, top 0x%x dac 0x%x.",
        (unsigned long)(res.start + P7885_DP_WIN_OFFSET),
        P7885DpRead(P7885_DP_TOP_CTL), P7885DpRead(P7885_DP_DAC_CTL));
    return HDF_SUCCESS;
}

static void P7885DpClose(void)
{
    if (g_codecState.dpBase == NULL) {
        return;
    }

    /* Only touch the window while the domain is still up, the unmap is safe
     * either way. */
    if (P7885PdAwake()) {
        P7885DpUpdateBits(P7885_DP_DAC_CTL, P7885_DP_DAC_MUTE_EN, P7885_DP_DAC_MUTE_EN);
        P7885DpUpdateBits(P7885_DP_TOP_CTL, P7885_DP_DAC_EN_MASK | P7885_DP_ADC_EN_MASK, 0U);
    }
    AUDIO_DEVICE_LOG_INFO("dp window unmapped.");
    iounmap(g_codecState.dpBase);
    g_codecState.dpBase = NULL;
}

static int32_t P7885DpDacFs(uint32_t rate, uint32_t *fsMode)
{
    uint32_t i;

    for (i = 0; i < ARRAY_SIZE(g_p7885DpRate); i++) {
        if (g_p7885DpRate[i].rate == rate) {
            *fsMode = g_p7885DpRate[i].fsMode;
            return HDF_SUCCESS;
        }
    }

    return HDF_ERR_NOT_SUPPORT;
}

static int32_t P7885DpAdcSrcN(uint32_t rate, uint32_t *srcN)
{
    uint32_t value = rate / 4000U; /* vendor: set = rate / 4000 */

    if ((value == 0U) || (value > P7885_DP_ADC_SRC_N_MAX)) {
        return HDF_ERR_NOT_SUPPORT;
    }
    *srcN = value;
    return HDF_SUCCESS;
}

static int32_t P7885CodecDpRenderStart(void)
{
    uint32_t fsMode = 0;
    int32_t ret;

    ret = P7885DpOpen();
    if (ret != HDF_SUCCESS) {
        return ret;
    }
    if (P7885DpDacFs(g_codecState.renderRate, &fsMode) != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("dp does not support rate %u.", g_codecState.renderRate);
        return HDF_ERR_NOT_SUPPORT;
    }

    /* Same order as sprd_codec_digital_open(): unmute first (the vendor notes
     * a clock sync bug mutes the first frames otherwise), then the rate, then
     * the DAC pair like the DAPM PMU of the digital widget. */
    P7885DpWrite(P7885_DP_DAC_SDM_L, P7885_DP_DAC_SDM_L_VAL);
    P7885DpWrite(P7885_DP_DAC_SDM_H, 0U);
    /* sdm_dc_os_event PRE_PMU/POST_PMU: audif DC offset trim of the ADie. */
    (void)P7885CodecUpdateBits(P7885_TOPA_ANA_ET1, P7885_DA_DC_MASK, 0U, P7885_DA_DC_OS_VAL);
    P7885DpUpdateBits(P7885_DP_DAC_CTL, P7885_DP_DAC_MUTE_EN, 0U);
    P7885DpUpdateBits(P7885_DP_DAC_CTL, P7885_DP_DAC_FS_MASK, fsMode);
    P7885DpUpdateBits(P7885_DP_TOP_CTL, P7885_DP_DAC_EN_MASK, P7885_DP_DAC_EN_MASK);

    AUDIO_DEVICE_LOG_INFO("dp render on, rate %u fs 0x%x dac 0x%x top 0x%x.",
        g_codecState.renderRate, fsMode, P7885DpRead(P7885_DP_DAC_CTL), P7885DpRead(P7885_DP_TOP_CTL));
    return HDF_SUCCESS;
}

static void P7885CodecDpRenderStop(void)
{
    if (g_codecState.dpBase == NULL) {
        return;
    }

    P7885DpUpdateBits(P7885_DP_DAC_CTL, P7885_DP_DAC_MUTE_EN, P7885_DP_DAC_MUTE_EN);
    P7885DpUpdateBits(P7885_DP_TOP_CTL, P7885_DP_DAC_EN_MASK, 0U);
    AUDIO_DEVICE_LOG_INFO("dp render off, dac 0x%x top 0x%x.",
        P7885DpRead(P7885_DP_DAC_CTL), P7885DpRead(P7885_DP_TOP_CTL));
}

static int32_t P7885CodecDpCaptureStart(void)
{
    uint32_t srcN = 0;
    int32_t ret;

    ret = P7885DpOpen();
    if (ret != HDF_SUCCESS) {
        return ret;
    }
    /* The ADC always runs at 48 kHz; the DAI VBC SRC handles the stream rate. */
    if (P7885DpAdcSrcN(P7885_DP_RATE_DEF, &srcN) != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("dp does not support adc rate %u.", P7885_DP_RATE_DEF);
        return HDF_ERR_NOT_SUPPORT;
    }

    /* ADC LRCLK select: AUD_I2S_CTL.ADC_LR_SEL and AUD_ADC1_I2S_CTL.ADC1_LR_SEL */
    P7885DpUpdateBits(P7885_DP_I2S_CTL, P7885_DP_ADC_LR_SEL_BIT, P7885_DP_ADC_LR_SEL_BIT);
    P7885DpUpdateBits(P7885_DP_ADC1_I2S_CTL, P7885_DP_ADC1_LR_SEL_BIT, P7885_DP_ADC1_LR_SEL_BIT);

    /* capture rate and ADC1 rate share the same SRC_N (vendor sample_rate_setting) */
    P7885DpUpdateBits(P7885_DP_ADC_CTL, P7885_DP_ADC_SRC_N_MASK | P7885_DP_ADC1_SRC_N_MASK,
        srcN | (srcN << P7885_DP_ADC1_SRC_N_SHIFT));
    P7885DpUpdateBits(P7885_DP_TOP_CTL, P7885_DP_ADC_EN_MASK, P7885_DP_ADC_EN_MASK);

    AUDIO_DEVICE_LOG_INFO("dp capture on: req_rate %u adc_rate %u src_n 0x%x i2s 0x%x adc1_i2s 0x%x "
        "adc 0x%x top 0x%x dp44 %08x dp48 %08x dp4c %08x dp50 %08x dp58 %08x.",
        g_codecState.captureRate, P7885_DP_RATE_DEF, srcN, P7885DpRead(P7885_DP_I2S_CTL),
        P7885DpRead(P7885_DP_ADC1_I2S_CTL), P7885DpRead(P7885_DP_ADC_CTL), P7885DpRead(P7885_DP_TOP_CTL),
        P7885DpRead(0x0044U), P7885DpRead(0x0048U), P7885DpRead(0x004CU), P7885DpRead(0x0050U), P7885DpRead(0x0058U));
    return HDF_SUCCESS;
}

static void P7885CodecDpCaptureStop(void)
{
    if (g_codecState.dpBase == NULL) {
        return;
    }

    P7885DpUpdateBits(P7885_DP_TOP_CTL, P7885_DP_ADC_EN_MASK, 0U);
    AUDIO_DEVICE_LOG_INFO("dp capture off, top 0x%x.", P7885DpRead(P7885_DP_TOP_CTL));
}

static int32_t P7885CodecPrepare(void)
{
    if (g_codecState.regmap != NULL) {
        return HDF_SUCCESS;
    }

    return P7885CodecProbeAnalog(&g_codecState);
}

static void P7885CodecLock(void)
{
    if (g_codecMutexReady) {
        (void)OsalMutexLock(&g_codecMutex);
    }
}

static void P7885CodecUnlock(void)
{
    if (g_codecMutexReady) {
        (void)OsalMutexUnlock(&g_codecMutex);
    }
}

static uint32_t P7885CodecOutputShift(enum AudioPortPin descPins)
{
    switch (descPins) {
        case PIN_OUT_HEADSET:
        case PIN_OUT_HEADPHONE:
        case PIN_OUT_SPEAKER:
            /* the speaker leaves through the HP pair on this board */
            return P7885_HPL_G_SHIFT;
        case PIN_OUT_EARPIECE:
            return P7885_RCV_G_SHIFT;
        case PIN_OUT_LINEOUT:
        default:
            return P7885_AO_G_SHIFT;
    }
}

/* The HP / receiver PGA fields are inverted in hardware, the AO field is not. */
static bool P7885CodecOutputInverted(enum AudioPortPin descPins)
{
    switch (descPins) {
        case PIN_OUT_HEADSET:
        case PIN_OUT_HEADPHONE:
        case PIN_OUT_EARPIECE:
        case PIN_OUT_SPEAKER:
            return true;
        case PIN_OUT_LINEOUT:
        default:
            return false;
    }
}

static int32_t P7885CodecApplyOutputVolume(uint32_t volume)
{
    /* HP / receiver PGA are inverted (raw 0 = loudest), AO is straight. Map the
     * logical volume (0 = mute .. 15 = loudest) so a higher volume is louder on
     * every route. */
    uint32_t invRaw = P7885_OUT_PGA_MAX - (volume & P7885_OUT_PGA_MASK);
    uint32_t aoRaw = volume & P7885_OUT_PGA_MASK;
    int32_t ret;

    switch (g_codecState.descPins) {
        case PIN_OUT_HEADSET:
        case PIN_OUT_HEADPHONE:
            ret = P7885CodecUpdateBits(P7885_ANA_CDC8, P7885_OUT_PGA_MASK, P7885_HPL_G_SHIFT, invRaw);
            if (ret != HDF_SUCCESS) {
                return ret;
            }
            return P7885CodecUpdateBits(P7885_ANA_CDC8, P7885_OUT_PGA_MASK, P7885_HPR_G_SHIFT, invRaw);
        case PIN_OUT_EARPIECE:
            return P7885CodecUpdateBits(P7885_ANA_CDC8, P7885_OUT_PGA_MASK, P7885_RCV_G_SHIFT, invRaw);
        case PIN_OUT_SPEAKER:
            /* HP-only speaker: the active HP pair follows the inverted volume,
             * AO is kept straight and the unused receiver stays muted (0xf). */
            ret = P7885CodecUpdateBits(P7885_ANA_CDC8, P7885_OUT_PGA_MASK, P7885_AO_G_SHIFT, aoRaw);
            if (ret != HDF_SUCCESS) {
                return ret;
            }
            ret = P7885CodecUpdateBits(P7885_ANA_CDC8, P7885_OUT_PGA_MASK, P7885_RCV_G_SHIFT, P7885_OUT_PGA_MAX);
            if (ret != HDF_SUCCESS) {
                return ret;
            }
            ret = P7885CodecUpdateBits(P7885_ANA_CDC8, P7885_OUT_PGA_MASK, P7885_HPL_G_SHIFT, invRaw);
            if (ret != HDF_SUCCESS) {
                return ret;
            }
            return P7885CodecUpdateBits(P7885_ANA_CDC8, P7885_OUT_PGA_MASK, P7885_HPR_G_SHIFT, invRaw);
        case PIN_OUT_LINEOUT:
        default:
            /* Lineout drives AO (straight) and the HP pair (inverted) at once. */
            ret = P7885CodecUpdateBits(P7885_ANA_CDC8, P7885_OUT_PGA_MASK, P7885_AO_G_SHIFT, aoRaw);
            if (ret != HDF_SUCCESS) {
                return ret;
            }
            ret = P7885CodecUpdateBits(P7885_ANA_CDC8, P7885_OUT_PGA_MASK, P7885_HPL_G_SHIFT, invRaw);
            if (ret != HDF_SUCCESS) {
                return ret;
            }
            return P7885CodecUpdateBits(P7885_ANA_CDC8, P7885_OUT_PGA_MASK, P7885_HPR_G_SHIFT, invRaw);
    }
}

static int32_t P7885CodecApplyCaptureVolume(uint32_t volume)
{
    int32_t ret;

    ret = P7885CodecUpdateBits(P7885_ANA_CDC2, P7885_ADC_PGA_MASK, P7885_ADPGAL_SHIFT, volume);
    if (ret != HDF_SUCCESS) {
        return ret;
    }

    return P7885CodecUpdateBits(P7885_ANA_CDC2, P7885_ADC_PGA_MASK, P7885_ADPGAR_SHIFT, volume);
}

/* analog DAC buffers of the current output route (vendor DAPM events) */
static void P7885CodecDaBufMaskOf(enum AudioPortPin descPins, uint32_t *dac1, uint32_t *dac2)
{
    switch (descPins) {
        case PIN_OUT_HEADSET:
        case PIN_OUT_HEADPHONE:
            *dac1 = P7885_DAHP_EN_BITS;
            *dac2 = 0;
            break;
        case PIN_OUT_EARPIECE:
            *dac1 = P7885_DA_L_EN;
            *dac2 = P7885_DA_L_EN;
            break;
        case PIN_OUT_SPEAKER:
            /* HP-only speaker: PA input is on HPOUT, AO line-out pair is unused */
            *dac1 = P7885_DAHP_EN_BITS;
            *dac2 = 0;
            break;
        case PIN_OUT_LINEOUT:
        default:
            /* both analog output buffers, see P7885CodecApplyRenderRoute() */
            *dac1 = P7885_DAHP_EN_BITS;
            *dac2 = P7885_DAAO_EN_BITS;
            break;
    }
}

/*
 * Analog DAC output buffers per vendor DAPM event:
 *   DAHPL EN  on : ANA_CDC5 bit11 <- 0, bit10 <- 1 (HPL cal mode)
 *   DAHPR EN  on : ANA_CDC5 bit8 <- 0, bit7 <- 1, ANA_DAC1 bit5 <- 1, 20..30us
 *   DAHP OS  POST: ANA_DAC1 bit4 <- 1, bit8 <- 1, ANA_DAC0 trim <- 0xfc,
 *                  OS_INV <- 0, OS_D <- 5
 *   DAAOL EN  on : ANA_CDC5 bit5 <- 0, bit4 <- 1, ANA_DAC2 bit6 <- 1
 *   DAAOR EN  on : ANA_CDC5 bit2 <- 0, bit1 <- 1, ANA_DAC2 bit5 <- 1
 *   DAAO OS  PRE : ANA_DAC2 bit8 <- 1, bit4 <- 1, OS_INV <- 0, OS_D <- 5
 * DAHP OS also enables ANA_DAC1 bit6 (required by this codec: without it
 * ANA_STS1 DVLD times out). Power down clears the buffer enables, ANA_CDC5 and
 * the OS trim stay.
 */
static void P7885CodecDaApplyChannelMode(uint32_t *dac1Bits, uint32_t *dac2Bits)
{
    switch (g_codecState.channelMode) {
        case AUDIO_CHANNEL_LEFT_MUTE:
            *dac1Bits &= ~P7885_DA_L_EN;
            *dac2Bits &= ~P7885_DA_L_EN;
            break;
        case AUDIO_CHANNEL_RIGHT_MUTE:
            *dac1Bits &= ~P7885_DA_R_EN;
            *dac2Bits &= ~P7885_DA_R_EN;
            break;
        case AUDIO_CHANNEL_NORMAL:
        default:
            break;
    }
}

static int32_t P7885CodecDaClearMutedLeg(uint32_t routeDac1, uint32_t routeDac2, uint32_t dac2Bits)
{
    uint32_t offBits;
    int32_t ret = HDF_SUCCESS;

    if ((g_codecState.channelMode != AUDIO_CHANNEL_LEFT_MUTE) &&
        (g_codecState.channelMode != AUDIO_CHANNEL_RIGHT_MUTE)) {
        return ret;
    }
    offBits = (g_codecState.channelMode == AUDIO_CHANNEL_LEFT_MUTE) ? P7885_DA_L_EN : P7885_DA_R_EN;
    if ((routeDac1 & offBits) != 0U) {
        ret = P7885CodecUpdateBits(P7885_ANA_DAC1, offBits, 0U, 0U);
    }
    if ((ret == HDF_SUCCESS) && ((routeDac2 & offBits) != 0U)) {
        ret = P7885CodecUpdateBits(P7885_ANA_DAC2, offBits, 0U, 0U);
    }
    if ((ret == HDF_SUCCESS) && (routeDac2 != 0U) && (dac2Bits == 0U)) {
        ret = P7885CodecUpdateBits(P7885_ANA_DAC2, P7885_DA_OS_EN, 0U, 0U);
    }
    return ret;
}

static int32_t P7885CodecDaEnableHpBuffers(uint32_t dac1Bits)
{
    int32_t ret = HDF_SUCCESS;

    if ((dac1Bits & P7885_DA_L_EN) != 0U) {
        ret = P7885CodecUpdateBits(P7885_ANA_CDC5, P7885_DAHPL_BUF_DCCAL_EN, 0U, 0U);
        if (ret == HDF_SUCCESS) {
            ret = P7885CodecUpdateBits(P7885_ANA_CDC5, P7885_DAHPL_BUF_CAL_SEL, 0U, P7885_DAHPL_BUF_CAL_SEL);
        }
    }
    if ((ret == HDF_SUCCESS) && ((dac1Bits & P7885_DA_R_EN) != 0U)) {
        ret = P7885CodecUpdateBits(P7885_ANA_CDC5, P7885_DAHPR_BUF_DCCAL_EN, 0U, 0U);
        if (ret == HDF_SUCCESS) {
            ret = P7885CodecUpdateBits(P7885_ANA_CDC5, P7885_DAHPR_BUF_CAL_SEL, 0U, P7885_DAHPR_BUF_CAL_SEL);
        }
        if (ret == HDF_SUCCESS) {
            ret = P7885CodecUpdateBits(P7885_ANA_DAC1, P7885_DA_R_EN, 0U, P7885_DA_R_EN);
        }
        if (ret == HDF_SUCCESS) {
            usleep_range(20U, 30U);
        }
    }
    return ret;
}

static int32_t P7885CodecDaEnableHpOs(uint32_t dac1Bits)
{
    int32_t ret = HDF_SUCCESS;

    if ((dac1Bits & P7885_DAHP_EN_BITS) == 0U) {
        return ret;
    }
    if ((dac1Bits & P7885_DA_L_EN) != 0U) {
        ret = P7885CodecUpdateBits(P7885_ANA_DAC1, P7885_DA_L_EN, 0U, P7885_DA_L_EN);
    }
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecUpdateBits(P7885_ANA_DAC1, P7885_DA_OS_EN, 0U, P7885_DA_OS_EN);
    }
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecUpdateBits(P7885_ANA_DAC1, P7885_DA_BUF_ITRIM, 0U, P7885_DA_BUF_ITRIM);
    }
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecUpdateBits(P7885_ANA_DAC0, P7885_DA_LDO_TRIM | P7885_DA_LDO_V, 0U,
            P7885_DA_LDO_TRIM_VAL);
    }
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecUpdateBits(P7885_ANA_DAC1, P7885_DA_OS_INV, 0U, 0U);
    }
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecUpdateBits(P7885_ANA_DAC1, P7885_DA_OS_D_MASK, 0U, P7885_DA_OS_D_VAL);
    }
    return ret;
}

static int32_t P7885CodecDaEnableAoBuffers(uint32_t dac2Bits)
{
    int32_t ret = HDF_SUCCESS;

    if ((dac2Bits & P7885_DA_L_EN) != 0U) {
        ret = P7885CodecUpdateBits(P7885_ANA_CDC5, P7885_DAAOL_BUF_DCCAL_EN, 0U, 0U);
        if (ret == HDF_SUCCESS) {
            ret = P7885CodecUpdateBits(P7885_ANA_CDC5, P7885_DAAOL_BUF_CAL_SEL, 0U, P7885_DAAOL_BUF_CAL_SEL);
        }
        if (ret == HDF_SUCCESS) {
            ret = P7885CodecUpdateBits(P7885_ANA_DAC2, P7885_DA_L_EN, 0U, P7885_DA_L_EN);
        }
    }
    if ((ret == HDF_SUCCESS) && ((dac2Bits & P7885_DA_R_EN) != 0U)) {
        ret = P7885CodecUpdateBits(P7885_ANA_CDC5, P7885_DAAOR_BUF_DCCAL_EN, 0U, 0U);
        if (ret == HDF_SUCCESS) {
            ret = P7885CodecUpdateBits(P7885_ANA_CDC5, P7885_DAAOR_BUF_CAL_SEL, 0U, P7885_DAAOR_BUF_CAL_SEL);
        }
        if (ret == HDF_SUCCESS) {
            ret = P7885CodecUpdateBits(P7885_ANA_DAC2, P7885_DA_R_EN, 0U, P7885_DA_R_EN);
        }
    }
    if ((ret == HDF_SUCCESS) && (dac2Bits != 0U)) {
        ret = P7885CodecUpdateBits(P7885_ANA_DAC2, P7885_DA_BUF_ITRIM, 0U, P7885_DA_BUF_ITRIM);
        if (ret == HDF_SUCCESS) {
            ret = P7885CodecUpdateBits(P7885_ANA_DAC2, P7885_DA_OS_EN, 0U, P7885_DA_OS_EN);
        }
        if (ret == HDF_SUCCESS) {
            ret = P7885CodecUpdateBits(P7885_ANA_DAC2, P7885_DA_OS_INV, 0U, 0U);
        }
        if (ret == HDF_SUCCESS) {
            ret = P7885CodecUpdateBits(P7885_ANA_DAC2, P7885_DA_OS_D_MASK, 0U, P7885_DA_OS_D_VAL);
        }
    }
    return ret;
}

static int32_t P7885CodecDaDisable(uint32_t routeDac1, uint32_t routeDac2)
{
    int32_t ret = HDF_SUCCESS;

    if ((routeDac1 & P7885_DAHP_EN_BITS) != 0U) {
        if ((routeDac1 & P7885_DA_L_EN) != 0U) {
            ret = P7885CodecUpdateBits(P7885_ANA_DAC1, P7885_DA_L_EN, 0U, 0U);
        }
        if ((ret == HDF_SUCCESS) && ((routeDac1 & P7885_DA_R_EN) != 0U)) {
            ret = P7885CodecUpdateBits(P7885_ANA_DAC1, P7885_DA_R_EN, 0U, 0U);
        }
    }
    if ((ret == HDF_SUCCESS) && (routeDac2 != 0U)) {
        if ((routeDac2 & P7885_DA_L_EN) != 0U) {
            ret = P7885CodecUpdateBits(P7885_ANA_DAC2, P7885_DA_L_EN, 0U, 0U);
        }
        if ((ret == HDF_SUCCESS) && ((routeDac2 & P7885_DA_R_EN) != 0U)) {
            ret = P7885CodecUpdateBits(P7885_ANA_DAC2, P7885_DA_R_EN, 0U, 0U);
        }
        if (ret == HDF_SUCCESS) {
            ret = P7885CodecUpdateBits(P7885_ANA_DAC2, P7885_DA_OS_EN, 0U, 0U);
        }
    }
    return ret;
}

static int32_t P7885CodecApplyDaEnable(bool enable)
{
    uint32_t routeDac1 = 0;
    uint32_t routeDac2 = 0;
    uint32_t dac1Bits = 0;
    uint32_t dac2Bits = 0;
    bool audible = enable && !g_codecState.renderMuted;
    int32_t ret = HDF_SUCCESS;

    P7885CodecDaBufMaskOf(g_codecState.descPins, &routeDac1, &routeDac2);
    if (audible) {
        dac1Bits = routeDac1;
        dac2Bits = routeDac2;
        P7885CodecDaApplyChannelMode(&dac1Bits, &dac2Bits);
        ret = P7885CodecDaClearMutedLeg(routeDac1, routeDac2, dac2Bits);
        if (ret == HDF_SUCCESS) {
            ret = P7885CodecDaEnableHpBuffers(dac1Bits);
        }
        if (ret == HDF_SUCCESS) {
            ret = P7885CodecDaEnableHpOs(dac1Bits);
        }
        if (ret == HDF_SUCCESS) {
            ret = P7885CodecDaEnableAoBuffers(dac2Bits);
        }
    } else {
        ret = P7885CodecDaDisable(routeDac1, routeDac2);
    }
    AUDIO_DEVICE_LOG_INFO("dac buffers pin 0x%x enable %d muted %d channel mode %d -> dac1 0x%x dac2 0x%x, "
        "ret = %d.", (uint32_t)g_codecState.descPins, enable, g_codecState.renderMuted,
        g_codecState.channelMode, dac1Bits, dac2Bits, ret);
    return ret;
}

/* ANA_CDC4 ADC data gates: the capture path keeps both bits closed */
static int32_t P7885CodecApplyAdGate(bool enable)
{
    const uint32_t gate = P7885_ADL_DAT_GATE_EN | P7885_ADR_DAT_GATE_EN;

    return P7885CodecUpdateBits(P7885_ANA_CDC4, gate, 0U, enable ? gate : 0U);
}

/*
 * External speaker amplifiers: four AW87xxx on i2c6 (dev 0..3 at
 * 0x5b/0x5a/0x59/0x58), driven through aw87xxx_set_profile() resolved with
 * __symbol_get(); the kernel patch exports the helper as GPL, otherwise the
 * amplifiers stay muted.
 */
enum P7885ExtPaRoute {
    P7885_EXT_PA_NONE = 0,
    P7885_EXT_PA_SPEAKER,
    P7885_EXT_PA_RECEIVER,
};

/* dev_index 0..3 are the AW_DEV_0..3 slots of the amplifier driver, in dts
 * order: i2c address 0x5b/0x5a/0x59/0x58 on bus 6 (i2c6) */
#define P7885_EXT_PA_DEV_COUNT 4U
/*
 * Only two of the four chips are populated (0x5b and 0x5a): speaker is dev0
 * (0x5b) and receiver dev1 (0x5a), so the masks are 0x5 and 0xA.
 */
#define P7885_EXT_PA_SPK_MASK 0x05U
#define P7885_EXT_PA_RCV_MASK 0x0AU

/* int aw87xxx_set_profile(int dev_index, char *profile); 0 on success */
typedef int32_t (*P7885ExtPaSetProfile)(int32_t devIndex, char *profile);

static char g_awProfileMusic[] = "Music";
static char g_awProfileOff[] = "Off";
static P7885ExtPaSetProfile g_extPaSetProfile = NULL;
static uint32_t g_extPaSymbolWarn = 0;
static enum P7885ExtPaRoute g_extPaRoute = P7885_EXT_PA_NONE;

/* the vendor hook sleeps 22 ms after enabling the amplifier */
#define P7885_EXT_PA_SETTLE_MS 22U

/* keep the symbol reference for the driver lifetime so the module cannot unload */
static P7885ExtPaSetProfile P7885CodecExtPaHook(void)
{
    if (g_extPaSetProfile != NULL) {
        return g_extPaSetProfile;
    }

    g_extPaSetProfile = (P7885ExtPaSetProfile)__symbol_get("aw87xxx_set_profile");
    if ((g_extPaSetProfile == NULL) && (g_extPaSymbolWarn < 4U)) {
        g_extPaSymbolWarn++;
        AUDIO_DEVICE_LOG_WARNING("aw87xxx_set_profile is not exported, external pa stays muted.");
    }
    return g_extPaSetProfile;
}

/* HDF_SUCCESS written, HDF_ERR_NOT_SUPPORT for an unpopulated slot */
static int32_t P7885CodecSetPaProfile(int32_t devIndex, bool on)
{
    P7885ExtPaSetProfile setProfile = P7885CodecExtPaHook();
    const char *profile = on ? g_awProfileMusic : g_awProfileOff;
    int32_t ret;

    if ((devIndex < 0) || ((uint32_t)devIndex >= P7885_EXT_PA_DEV_COUNT)) {
        return HDF_ERR_INVALID_PARAM;
    }
    if (setProfile == NULL) {
        return HDF_ERR_NOT_SUPPORT;
    }

    ret = setProfile(devIndex, (char *)profile);
    if (ret == -EINVAL) {
        /* no struct aw87xxx for this dev_index: the chip is not populated */
        AUDIO_DEVICE_LOG_INFO("ext pa dev %d absent, skipped.", devIndex);
        return HDF_ERR_NOT_SUPPORT;
    }
    if (ret != 0) {
        AUDIO_DEVICE_LOG_WARNING("ext pa dev %d %s: profile \"%s\" failed, ret = %d.", devIndex,
            on ? "on" : "off", profile, ret);
        return ret;
    }
    return HDF_SUCCESS;
}

static void P7885CodecSelectExtPa(enum P7885ExtPaRoute route)
{
    const bool on = (route != P7885_EXT_PA_NONE);
    /* switching off has to reach the dev pair of the route that is active;
     * deriving the mask from route == NONE used to pick the speaker pair. */
    const enum P7885ExtPaRoute maskRoute = (route == P7885_EXT_PA_NONE) ? g_extPaRoute : route;
    const uint32_t mask = (maskRoute == P7885_EXT_PA_RECEIVER) ?
        P7885_EXT_PA_RCV_MASK : P7885_EXT_PA_SPK_MASK;
    uint32_t applied = 0;
    uint32_t absent = 0;
    uint32_t failed = 0;
    uint32_t i;

    if (route == g_extPaRoute) {
        return;
    }

    for (i = 0; i < P7885_EXT_PA_DEV_COUNT; i++) {
        int32_t ret;

        if ((mask & BIT(i)) == 0U) {
            continue;
        }
        ret = P7885CodecSetPaProfile((int32_t)i, on);
        if (ret == HDF_SUCCESS) {
            applied++;
        } else if (ret == HDF_ERR_NOT_SUPPORT) {
            absent++;
        } else {
            failed++;
        }
    }

    if (applied == 0U) {
        /* nothing was applied: keep the old route so the next start retries
         * instead of short-circuiting on an unapplied configuration */
        AUDIO_DEVICE_LOG_WARNING("ext pa route %d %s: no amplifier profile applied (%u absent, %u failed), "
            "retry on next start.", route, on ? "on" : "off", absent, failed);
        return;
    }

    g_extPaRoute = route;
    if (on) {
        msleep(P7885_EXT_PA_SETTLE_MS);
    }
    if (failed != 0U) {
        AUDIO_DEVICE_LOG_WARNING("ext pa route %d %s: %u node(s) updated, %u failed.", route,
            on ? "on" : "off", applied, failed);
    } else {
        AUDIO_DEVICE_LOG_INFO("ext pa route %d %s: %u node(s) updated.", route, on ? "on" : "off", applied);
    }
}

static enum P7885ExtPaRoute P7885CodecExtPaRouteOf(enum AudioPortPin descPins)
{
    switch (descPins) {
        case PIN_OUT_EARPIECE:
            return P7885_EXT_PA_RECEIVER;
        case PIN_OUT_SPEAKER:
        case PIN_OUT_LINEOUT:
            return P7885_EXT_PA_SPEAKER;
        default:
            /* headset / headphone are driven by the codec itself */
            return P7885_EXT_PA_NONE;
    }
}

/*
 * Output mixer / driver / DVLD flags of a route: CDC9 mixer selection, CDC10
 * output driver enables and the ANA_STS1 valid bits.
 */
static void P7885CodecRouteCdc(enum AudioPortPin descPins, uint32_t *mixer, uint32_t *driver,
    uint32_t *dvldMask)
{
    switch (descPins) {
        case PIN_OUT_HEADSET:
        case PIN_OUT_HEADPHONE:
            *mixer = P7885_SDALHPL | P7885_SDARHPR;
            *driver = P7885_HPL_EN | P7885_HPR_EN;
            *dvldMask = P7885_HP_DPOP_DVLD_MASK;
            break;
        case PIN_OUT_EARPIECE:
            *mixer = P7885_SDAAOL_RCV | P7885_SDAHPL_RCV;
            *driver = P7885_RCV_EN;
            *dvldMask = P7885_RCV_DVLD;
            break;
        case PIN_OUT_SPEAKER:
            /* HP-only speaker: PA input is on HPOUT, only SDALHPL/SDARHPR carry the signal */
            *mixer = P7885_SDALHPL | P7885_SDARHPR;
            *driver = P7885_HPL_EN | P7885_HPR_EN;
            *dvldMask = P7885_HP_DPOP_DVLD_MASK;
            break;
        case PIN_OUT_LINEOUT:
        default:
            /* lineout keeps both pairs so AO wiring keeps working */
            *mixer = P7885_SDALHPL | P7885_SDARHPR | P7885_SDAAOL_AO | P7885_SDAAOR_AO;
            *driver = P7885_HPL_EN | P7885_HPR_EN | P7885_AO_EN;
            *dvldMask = P7885_HP_DPOP_DVLD_MASK;
            break;
    }
}

/*
 * Wait for the output driver valid flags in ANA_STS1: 20 x 10 ms poll, on (all
 * bits set) or off (all bits clear).
 */
static void P7885CodecWaitDvld(uint32_t mask, bool on)
{
    uint32_t state = 0;
    uint32_t i;
    bool valid;

    if (mask == 0U) {
        return;
    }
    for (i = 0; i < 20U; i++) {
        if (P7885CodecReadReg(P7885_ANA_STS1, &state) != HDF_SUCCESS) {
            break;
        }
        if (on ? ((state & mask) == mask) : ((state & mask) == 0U)) {
            break;
        }
        msleep(10);
    }
    valid = on ? ((state & mask) == mask) : ((state & mask) == 0U);
    AUDIO_DEVICE_LOG_INFO("output dvld mask 0x%x %s: sts1 0x%x %s.", mask, on ? "on" : "off", state,
        valid ? "valid" : "timeout");
}

static int32_t P7885CodecRestorePmu0(uint32_t pmu0)
{
    int32_t ret = HDF_SUCCESS;

    (void)P7885CodecSetBits(P7885_ANA_PMU0, P7885_VB_SLEEP_EN, false);
    if ((pmu0 & P7885_VB_EN) == 0U) {
        ret = P7885CodecSetBits(P7885_ANA_PMU0, P7885_VB_EN, true);
        if (ret != HDF_SUCCESS) {
            return ret;
        }
        udelay(P7885_CODEC_RAIL_WAIT_US);
    }
    if ((pmu0 & P7885_BG_EN) == 0U) {
        ret = P7885CodecSetBits(P7885_ANA_PMU0, P7885_BG_EN, true);
        if (ret != HDF_SUCCESS) {
            return ret;
        }
        udelay(P7885_CODEC_RAIL_WAIT_US);
    }
    if ((pmu0 & P7885_BIAS_EN) == 0U) {
        ret = P7885CodecSetBits(P7885_ANA_PMU0, P7885_BIAS_EN, true);
    }
    return ret;
}

/* Restore the DCL1 and ANA_CLK0 shared bits when they were cleared. */
static int32_t P7885CodecRestoreDclAndClock(uint32_t *dcl1, uint32_t *clk0, bool *restored)
{
    int32_t ret;

    ret = P7885CodecReadReg(P7885_ANA_DCL1, dcl1);
    if (ret != HDF_SUCCESS) {
        return ret;
    }
    if ((*dcl1 & (P7885_DCL_EN | P7885_DIG_CLK_INTC_EN | P7885_DIG_CLK_HID_EN)) !=
        (P7885_DCL_EN | P7885_DIG_CLK_INTC_EN | P7885_DIG_CLK_HID_EN)) {
        *restored = true;
        ret = P7885CodecSetBits(P7885_ANA_DCL1,
            P7885_DCL_EN | P7885_DIG_CLK_INTC_EN | P7885_DIG_CLK_HID_EN, true);
        if (ret != HDF_SUCCESS) {
            return ret;
        }
    }
    ret = P7885CodecReadReg(P7885_ANA_CLK0, clk0);
    if (ret != HDF_SUCCESS) {
        return ret;
    }
    if ((*clk0 & (P7885_ANA_CLK_EN | P7885_CLK_DCL_32K_EN)) !=
        (P7885_ANA_CLK_EN | P7885_CLK_DCL_32K_EN)) {
        *restored = true;
        ret = P7885CodecSetBits(P7885_ANA_CLK0, P7885_ANA_CLK_EN | P7885_CLK_DCL_32K_EN, true);
    }
    return ret;
}

/*
 * Re-assert the shared analog supply bits (VB/BG/BIAS, DCL and its clock
 * gates, ANA_CLK master): the vendor ASoC regulators disable them behind
 * UADM's back (headset unplug, regulator late cleanup), which would leave the
 * codec half powered. Only bits that are really off are written, in VB -> BG
 * -> BIAS -> DCL order.
 */
static int32_t P7885CodecEnsureAnalogPower(void)
{
    uint32_t pmu0 = 0;
    uint32_t dcl1 = 0;
    uint32_t clk0 = 0;
    bool restored = false;
    int32_t ret;

    ret = P7885CodecReadReg(P7885_ANA_PMU0, &pmu0);
    if (ret != HDF_SUCCESS) {
        return ret;
    }
    if (((pmu0 & (P7885_VB_EN | P7885_BG_EN | P7885_BIAS_EN)) !=
        (P7885_VB_EN | P7885_BG_EN | P7885_BIAS_EN)) ||
        ((pmu0 & P7885_VB_SLEEP_EN) != 0U)) {
        restored = true;
        ret = P7885CodecRestorePmu0(pmu0);
        if (ret != HDF_SUCCESS) {
            return ret;
        }
    }
    ret = P7885CodecRestoreDclAndClock(&dcl1, &clk0, &restored);
    if (ret != HDF_SUCCESS) {
        return ret;
    }
    if (restored) {
        udelay(P7885_CODEC_RAIL_WAIT_US);
        AUDIO_DEVICE_LOG_WARNING("shared analog rails were off (pmu0 0x%x dcl1 0x%x clk0 0x%x), restored.",
            pmu0, dcl1, clk0);
    }
    return HDF_SUCCESS;
}

/*
 * Route switch while the render stream is already running (HAL UpdateRoute);
 * start/stop use the same pieces inline.
 */
static int32_t P7885CodecApplyRenderRoute(enum AudioPortPin descPins)
{
    uint32_t mixer = 0;
    uint32_t driver = 0;
    uint32_t dvld = 0;
    int32_t ret;

    P7885CodecRouteCdc(descPins, &mixer, &driver, &dvld);
    AUDIO_DEVICE_LOG_INFO("render route pins 0x%x mixer 0x%x driver 0x%x dvld 0x%x.",
        (uint32_t)descPins, mixer, driver, dvld);

    /* shared analog rails may have been cleared, restore them first */
    ret = P7885CodecEnsureAnalogPower();
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("restore shared analog rails failed, ret = %d.", ret);
        return ret;
    }
    /* re-apply the DAC buffers of the new route */
    ret = P7885CodecApplyDaEnable(true);
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("apply dac buffers failed, ret = %d.", ret);
        return ret;
    }

    ret = P7885CodecUpdateBits(P7885_ANA_CDC9, P7885_CDC9_OWN_MASK, 0U, mixer);
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("select cdc9 mixer 0x%x failed, ret = %d.", mixer, ret);
        return ret;
    }
    /* AO output current stage tracks the route: on only when the driver has
     * AO_EN, cleared for every other route (vendor "AO CUR" widget). */
    ret = P7885CodecSetBits(P7885_ANA_CDC14, P7885_AO_CUR_EN, (driver & P7885_AO_EN) != 0U);
    if (ret != HDF_SUCCESS) {
        return ret;
    }
    ret = P7885CodecUpdateBits(P7885_ANA_CDC10, P7885_CDC10_OWN_MASK, 0U, driver);
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("select cdc10 driver 0x%x failed, ret = %d.", driver, ret);
        return ret;
    }

    P7885CodecWaitDvld(dvld, true);
    /* AO alone is not audible: the external amplifier sits behind it. */
    P7885CodecSelectExtPa(P7885CodecExtPaRouteOf(descPins));
    return ret;
}

static int32_t P7885CodecApplyCaptureRoute(enum AudioPortPin descPins)
{
    /* main mic goes through PGA1 only; same switch as the capture power-on */
    uint32_t mixer = P7885_MIC1PGAL_EN;
    int32_t ret;

    if (descPins == PIN_IN_HS_MIC) {
        mixer = P7885_HMICPGAL_EN | P7885_HMICPGAR_EN;
    }

    AUDIO_DEVICE_LOG_INFO("capture route pins 0x%x mixer 0x%x.", (uint32_t)descPins, mixer);
    if (g_codecState.captureRunning) {
        /* Vendor HDST9620 unplug turns off DIG_CLK_HID and HEADMICBIAS->BG/BIAS;
         * restore the shared analog rails before switching back to the main mic. */
        ret = P7885CodecEnsureAnalogPower();
        if (ret != HDF_SUCCESS) {
            AUDIO_DEVICE_LOG_ERR("restore shared analog rails failed, ret = %d.", ret);
            return ret;
        }
    }
    return P7885CodecUpdateBits(P7885_ANA_CDC1, P7885_MIC_MIXER_MASK, 0U, mixer);
}

static void P7885CodecRestoreDefaults(void)
{
    g_codecState.routeSwitchState = 0U;
    g_codecState.descPins = PIN_OUT_SPEAKER;
    g_codecState.capturePins = PIN_IN_MIC;
    g_codecState.category = AUDIO_IN_MEDIA;
    g_codecState.renderVolume = P7885_RENDER_VOL_MAX;
    /* start at the route gain so a HAL SetCaptureVolume uses the same step */
    g_codecState.captureVolume = P7885_ADC_PGA_ROUTE_GAIN;
    g_codecState.renderGain = P7885_RENDER_GAIN_MIN;
    g_codecState.captureGain = P7885_CAPTURE_GAIN_MIN;
    g_codecState.channelMode = AUDIO_CHANNEL_NORMAL;
    g_codecState.renderRate = P7885_DP_RATE_DEF;
    g_codecState.captureRate = P7885_DP_RATE_DEF;
    g_codecState.renderMuted = false;
    g_codecState.captureMuted = false;
    g_codecState.powered = false;
    g_codecState.renderRunning = false;
    g_codecState.captureRunning = false;
}

/* ------------------------------------------------------------------------ */
/* analog power / clock                                                      */
/* ------------------------------------------------------------------------ */

/*
 * VREG rail: audio module enable, one soft reset pulse and the AUDIF / 26M
 * reference clocks (vendor vreg_enable() and sprd_codec_power_enable()).
 */
static int32_t P7885CodecAnalogRefOn(void)
{
    const uint32_t rstMask = P7885_AUD_SOFT_RST | P7885_AUDTX_SOFT_RST | P7885_AUDRX_SOFT_RST;
    int32_t ret;

    ret = P7885CodecSetBitsAdi(P7885_GLB_ARM_MODULE_EN, P7885_ANA_AUD_EN, true);
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("enable audio analog module failed, ret = %d.", ret);
        return ret;
    }

    /* release the analog block from reset before switching any clock on */
    (void)P7885CodecSetBitsAdi(P7885_GLB_SOFT_RST0, rstMask, true);
    udelay(10);
    (void)P7885CodecSetBitsAdi(P7885_GLB_SOFT_RST0, rstMask, false);

    ret = P7885CodecSetBitsAdi(P7885_GLB_ARM_CLK_EN,
        P7885_CLK_AUD_IF_EN | P7885_CLK_AUD_IF_6P5M_EN | P7885_CLK_AUD_SCLK_EN, true);
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecSetBitsAdi(P7885_GLB_AUDIO_CTRL0, P7885_CLK_AUD_IF_6P5M_TX_INV_EN, true);
    }
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecSetBitsAdi(P7885_GLB_XTL_WAIT_CTRL, P7885_XTL_EN, true);
    }
    if (ret != HDF_SUCCESS) {
        /* not fatal: a missing reference clock shows up as silence, but the
         * rails are still worth powering so the snapshot shows the full state */
        AUDIO_DEVICE_LOG_WARNING("audif / 26m reference clock setup failed, ret = %d.", ret);
    }
    AUDIO_DEVICE_LOG_INFO("audif reference on, soft reset pulsed.");
    return HDF_SUCCESS;
}

/*
 * ADie (TOPA) side: 6.5M clock, post DAC soft reset pulse and 5P mode clear
 * (vendor sprd_codec_power_enable()); without it the ADie DAC stays in reset.
 */
static int32_t P7885CodecTopaOn(void)
{
    const uint32_t rstMask = P7885_TOPA_DAC_POST_RST | P7885_TOPA_DIG_6P5M_RST;
    int32_t ret;

    ret = P7885CodecSetBits(P7885_TOPA_CLK_EN, P7885_TOPA_CLK_6P5M_EN, true);
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("topa 6.5m clock failed, ret = %d.", ret);
        return ret;
    }

    (void)P7885CodecSetBits(P7885_TOPA_SOFT_RST, rstMask, true);
    udelay(10);
    ret = P7885CodecSetBits(P7885_TOPA_SOFT_RST, rstMask, false);
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("topa post dac reset failed, ret = %d.", ret);
        return ret;
    }

    ret = P7885CodecSetBits(P7885_TOPA_AUDIF_CTL0, P7885_TOPA_AUDIF_5P_MODE, false);
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("topa audif mode failed, ret = %d.", ret);
    }
    return ret;
}

/* Enable the headset jack detection front-end (VREF/LDETL/LDETH/GDET/MDET). */
int32_t P7885CodecHeadsetDetectEnable(void)
{
    (void)P7885CodecSetBits(P7885_ANA_HDT0, P7885_HEDET_VREF_EN, true);
    (void)P7885CodecSetBits(P7885_ANA_HDT2, P7885_HEDET_LDETL_EN, true);
    (void)P7885CodecSetBits(P7885_ANA_HDT2, P7885_HEDET_LDETH_EN, true);
    (void)P7885CodecSetBits(P7885_ANA_HDT0, P7885_HEDET_GDET_EN, true);
    (void)P7885CodecSetBits(P7885_ANA_HDT2, P7885_HEDET_MDET_EN, true);
    return HDF_SUCCESS;
}

/*
 * Shared analog rails: VB -> BG -> BIAS -> DCL -> DIG_CLK_* -> ANA_CLK, in the
 * vendor DAPM order with settle delays between stages. Idempotent.
 */
static int32_t P7885CodecAnalogRailOn(void)
{
    int32_t ret;

    if (g_codecState.powered) {
        /* The vendor regulator consumers can power down shared rails at any
         * time (headset unplug); verify the bits instead of trusting the
         * cached flag alone. */
        return P7885CodecEnsureAnalogPower();
    }

    AUDIO_DEVICE_LOG_INFO("analog rails on: output pin 0x%x, capture pin 0x%x.",
        (uint32_t)g_codecState.descPins, (uint32_t)g_codecState.capturePins);

    ret = P7885CodecAnalogRefOn();
    if (ret != HDF_SUCCESS) {
        return ret;
    }

    /* ADie side clock / post reset, same place as the vendor power_enable() */
    (void)P7885CodecTopaOn();

    /* VB: leave the sleep mode first, otherwise the enable is ignored */
    (void)P7885CodecSetBits(P7885_ANA_PMU0, P7885_VB_SLEEP_EN, false);
    (void)P7885CodecSetBits(P7885_ANA_PMU0, P7885_VB_EN, true);
    udelay(P7885_CODEC_RAIL_WAIT_US);

    /* BG: bandgap reference, then the bias current of the whole analog block */
    (void)P7885CodecSetBits(P7885_ANA_PMU0, P7885_BG_EN, true);
    udelay(P7885_CODEC_RAIL_WAIT_US);
    (void)P7885CodecSetBits(P7885_ANA_PMU0, P7885_BIAS_EN, true);

    /* DCL: digital clock level shifter and its two distributions */
    (void)P7885CodecSetBits(P7885_ANA_DCL1, P7885_DCL_EN, true);
    (void)P7885CodecSetBits(P7885_ANA_DCL1, P7885_DIG_CLK_INTC_EN, true);
    (void)P7885CodecSetBits(P7885_ANA_DCL1, P7885_DIG_CLK_HID_EN, true);
    (void)P7885CodecSetBits(P7885_ANA_CLK0, P7885_ANA_CLK_EN | P7885_CLK_DCL_32K_EN, true);
    udelay(P7885_CODEC_RAIL_WAIT_US);

    (void)P7885CodecHeadsetDetectEnable();

    g_codecState.powered = true;
    AUDIO_DEVICE_LOG_INFO("analog rails up, vb/bg/bias/dcl on.");
    return HDF_SUCCESS;
}

/*
 * Headset jack detection hook: headset_monitor polls this and reports the
 * state to the audio service, which drives the route through the HAL.
 */
int32_t P7885CodecHeadsetGetState(bool *inserted)
{
    uint32_t adiReg = 0;
    uint32_t sts0 = 0;

    if ((inserted == NULL) || (g_codecState.regmap == NULL)) {
        return HDF_ERR_INVALID_PARAM;
    }

    P7885CodecLock();
    /* keep the detection front-end alive even when no stream is running */
    if (!g_codecState.powered) {
        (void)P7885CodecAnalogRailOn();
    } else {
        (void)P7885CodecHeadsetDetectEnable();
    }

    if ((P7885CodecTranslate(&g_codecState, P7885_ANA_STS0, &adiReg) != HDF_SUCCESS) ||
        (P7885CodecReadAdi(adiReg, &sts0) != HDF_SUCCESS)) {
        P7885CodecUnlock();
        return HDF_FAILURE;
    }
    P7885CodecUnlock();

    *inserted = (sts0 & P7885_HEDET_INSERT_ALL) != 0U;
    return HDF_SUCCESS;
}
EXPORT_SYMBOL_GPL(P7885CodecHeadsetGetState);

/*
 * Charge pump bring-up, replay of vendor cp_event() PRE_PMU; order and the
 * 100us / 50us / 1ms waits are the vendor's.
 */
static void P7885CodecCpEventOn(void)
{
    /* CP positive soft enable, then the negative rail voltage (HV/LV). */
    (void)P7885CodecUpdateBits(P7885_ANA_DCL10, P7885_CP_POS_SOFT_EN, 0U, P7885_CP_POS_SOFT_EN);
    (void)P7885CodecUpdateBits(P7885_ANA_DCL14, P7885_CP_NEG_HV_MASK, P7885_CP_NEG_HV_SHIFT, P7885_CP_NEG_HV_VAL);
    (void)P7885CodecUpdateBits(P7885_ANA_DCL14, P7885_CP_NEG_LV_MASK, 0U, P7885_CP_NEG_LV_VAL);
    (void)P7885CodecUpdateBits(P7885_ANA_DCL10, P7885_CP_NEG_SOFT_EN, 0U, P7885_CP_NEG_SOFT_EN);
    udelay(100);
    /* release the negative rail power-down, enable the comparator, then CP. */
    (void)P7885CodecUpdateBits(P7885_ANA_PMU7, P7885_CP_NEG_PD_MASK, 0U, 0U);
    (void)P7885CodecUpdateBits(P7885_ANA_PMU0, P7885_CP_AD_EN, 0U, P7885_CP_AD_EN);
    udelay(50);
    (void)P7885CodecUpdateBits(P7885_ANA_PMU0, P7885_CP_EN, 0U, P7885_CP_EN);
    msleep(1);
}

/* CP comparator auto calibration, replay of cp_ad_cmp_cali_event() PRE_PMU. */
static void P7885CodecCpCaliOn(void)
{
    (void)P7885CodecUpdateBits(P7885_ANA_DCL10, P7885_CP_AD_CMP_CAL_AVG_MASK,
        P7885_CP_AD_CMP_CAL_AVG_SHIFT, 1U);
    (void)P7885CodecUpdateBits(P7885_ANA_DCL10, P7885_CP_AD_CMP_AUTO_CAL_EN, 0U, P7885_CP_AD_CMP_AUTO_CAL_EN);
    (void)P7885CodecUpdateBits(P7885_ANA_DCL11, P7885_CP_AD_CMP_AUTO_CAL_RANGE, 0U, 0U);
    (void)P7885CodecUpdateBits(P7885_ANA_PMU0, P7885_CP_AD_EN, 0U, P7885_CP_AD_EN);
    (void)P7885CodecUpdateBits(P7885_ANA_DCL10, P7885_CP_AD_CMP_CAL_EN, 0U, P7885_CP_AD_CMP_CAL_EN);
    msleep(3);
}

/*
 * Headphone depop ramp, replay of hp_depop_event(): DCL5 enable + charge off,
 * DCL7 DC value 1, DCL8 DC value 6, then the FDIN/FDOUT switches. The vendor
 * has no action on power down, so the ramp registers are not torn down.
 */
static void P7885CodecHpDepopOn(void)
{
    (void)P7885CodecUpdateBits(P7885_ANA_DCL5, P7885_HP_DPOP_EN | P7885_HP_DPOP_AUTO_EN, 0U,
        P7885_HP_DPOP_EN | P7885_HP_DPOP_AUTO_EN);
    (void)P7885CodecUpdateBits(P7885_ANA_DCL5,
        P7885_HP_DPOP_CHG_OFF_PD | P7885_HPL_DPOP_CHG | P7885_HPR_DPOP_CHG, 0U, 0U);
    (void)P7885CodecUpdateBits(P7885_ANA_DCL7, P7885_HP_DCV_VAL1_MASK, 0U, 1U);
    (void)P7885CodecUpdateBits(P7885_ANA_DCL8, P7885_HP_DCV_VAL2_MASK, P7885_HP_DCV_VAL2_SHIFT, 6U);
    (void)P7885CodecUpdateBits(P7885_ANA_DCL5, P7885_HP_DPOP_FDIN_EN | P7885_HP_DPOP_FDOUT_EN, 0U,
        P7885_HP_DPOP_FDIN_EN | P7885_HP_DPOP_FDOUT_EN);
}

/* Per stream clock / bias on top of the shared rails. */
static int32_t P7885CodecRenderPowerOn(void)
{
    /* speaker goes through the headphone pair too, so it needs the CP and depop clock */
    const bool headphone = (g_codecState.descPins == PIN_OUT_HEADSET) ||
        (g_codecState.descPins == PIN_OUT_HEADPHONE) ||
        (g_codecState.descPins == PIN_OUT_SPEAKER) ||
        (g_codecState.descPins == PIN_OUT_LINEOUT);
    const bool receiver = (g_codecState.descPins == PIN_OUT_EARPIECE);
    uint32_t clk = P7885_CLK_DAC_EN | P7885_CLK_DIG_6M5_EN | P7885_CLK_DCL_6M5_EN;
    uint32_t digClk = P7885_DIG_CLK_DAC_RENDER;

    if (headphone) {
        clk |= P7885_CLK_CP_EN;
        clk |= P7885_CLK_CP_32K_EN;
        digClk |= P7885_DIG_CLK_HPDPOP_EN;
    }
    if (receiver) {
        digClk |= P7885_DIG_CLK_RCV_EN;
    }
    (void)P7885CodecSetBits(P7885_ANA_CLK0, clk, true);

    /* the DAC buffers and their soft ramp need their own clock */
    (void)P7885CodecSetBits(P7885_ANA_DCL1, digClk, true);

    /* ADie side DAC data gates of the active route. */
    (void)P7885CodecSetBits(P7885_TOPA_LP_MODULE_CTRL,
        P7885_TOPA_DAC_EN_L | P7885_TOPA_DAC_EN_R, true);

    /* DAC LDO (daldo_en_event): bypass on, LDO enable cleared, then 600us settle */
    (void)P7885CodecUpdateBits(P7885_ANA_DAC0, P7885_DA_LDO_BYPASS | P7885_DA_LDO_EN, 0U,
        P7885_DA_LDO_BYPASS);
    usleep_range(600U, 610U);

    if (headphone) {
        /* CP LDO, then the charge pump bring-up and calibration */
        (void)P7885CodecSetBits(P7885_ANA_PMU0, P7885_CP_LDO_EN, true);
        P7885CodecCpEventOn();
        P7885CodecCpCaliOn();
    }

    AUDIO_DEVICE_LOG_INFO("render power on: headphone %d receiver %d clk 0x%x dcl1 0x%x.",
        headphone, receiver, clk, digClk);
    return HDF_SUCCESS;
}

/*
 * Per stream clocks / bias / ADC chain on top of the shared rails, replay of
 * the vendor capture DAPM sequence of the Mic route: ADC clock reset pulse,
 * ADC_1 reset 0-1-0 (4 us each), ADC_1 clock / PGA / enable, then the ADie
 * ADCL/ADCR switches.
 */
static int32_t P7885CodecCaptureClocksOn(uint32_t micBias, uint32_t micMixer)
{
    uint32_t add0 = 0;
    int32_t ret;

    ret = P7885CodecUpdateBits(P7885_ANA_CDC1, P7885_MIC_MIXER_MASK, 0U, micMixer);

    /* Select MIC13 as the ADD0 input source before enabling the ADC. */
    if (P7885CodecReadAdi(P7885_GLB_ADD0_DATA_SEL, &add0) != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_WARNING("add0 data sel read failed, continuing.");
    } else if ((add0 & P7885_ADD0_DATA_MASK) != P7885_ADD0_DATA_MIC13) {
        add0 = (add0 & ~P7885_ADD0_DATA_MASK) | P7885_ADD0_DATA_MIC13;
        if (P7885CodecWriteAdi(P7885_GLB_ADD0_DATA_SEL, add0) != HDF_SUCCESS) {
            AUDIO_DEVICE_LOG_WARNING("add0 data sel write failed, continuing.");
        }
    }

    (void)P7885CodecSetBits(P7885_ANA_PMU0, P7885_BIAS_EN, true);
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecSetBits(P7885_ANA_PMU1, micBias, true);
    }
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecSetBits(P7885_ANA_CLK0,
            P7885_CLK_DCL_6M5_EN | P7885_CLK_DIG_6M5_EN | P7885_CLK_ADC_EN, true);
    }
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecSetBits(P7885_ANA_DCL1, P7885_DIG_CLK_DRV_SOFT_EN, true);
    }
    (void)P7885CodecSetBits(P7885_ANA_DCL1, P7885_DIG_CLK_HID_EN, false);
    if (ret == HDF_SUCCESS) {
        udelay(P7885_CODEC_RAIL_WAIT_US);
    }
    return ret;
}

static int32_t P7885CodecCaptureResetAdc(void)
{
    int32_t ret;

    (void)P7885CodecSetBits(P7885_ANA_CDC0, P7885_ADC_1_CLK_RST, true);
    (void)P7885CodecSetBits(P7885_ANA_CDC0, P7885_ADC_1_CLK_RST, false);
    (void)P7885CodecSetBits(P7885_ANA_CDC0, P7885_ADC_1_RST, false);
    udelay(4);
    (void)P7885CodecSetBits(P7885_ANA_CDC0, P7885_ADC_1_RST, true);
    udelay(4);
    ret = P7885CodecSetBits(P7885_ANA_CDC0, P7885_ADC_1_SUPPLY_EN, true);
    return ret;
}

static int32_t P7885CodecCaptureConfigureCdc3(void)
{
    int32_t ret;

    ret = P7885CodecUpdateBits(P7885_ANA_CDC3, P7885_CDC3_F15_12_MASK,
        P7885_CDC3_F15_12_SHIFT, P7885_CDC3_F15_12_VAL);
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecUpdateBits(P7885_ANA_CDC3, P7885_CDC3_F11_10_MASK,
            P7885_CDC3_F11_10_SHIFT, P7885_CDC3_F11_10_VAL);
    }
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecUpdateBits(P7885_ANA_CDC3, P7885_CDC3_F9_8_MASK,
            P7885_CDC3_F9_8_SHIFT, P7885_CDC3_F9_8_VAL);
    }
    return ret;
}

static int32_t P7885CodecCaptureConfigureAdcRails(void)
{
    int32_t ret;

    ret = P7885CodecSetBits(P7885_ANA_CDC5, P7885_ADC_BUF_PWR_EN, true);
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecSetBits(P7885_ANA_DCL1, P7885_ADC_DIG_RAIL_B13, true);
    }
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecSetBits(P7885_ANA_DCL1, P7885_ADC_DIG_RAIL_B14, true);
    }
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecSetBits(P7885_ANA_DCL1, P7885_ADC_DIG_RAIL_B15, true);
    }
    return ret;
}

static int32_t P7885CodecCaptureConfigureAdcGain(void)
{
    int32_t ret;

    ret = P7885CodecUpdateBits(P7885_ANA_CDC2, P7885_ADC_PGA_MASK, P7885_ADPGA3_SHIFT,
        P7885_ADC_PGA_ROUTE_GAIN);
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecUpdateBits(P7885_ANA_CDC2, P7885_ADC_PGA_MASK, P7885_ADPGAL_SHIFT,
            P7885_ADC_PGA_ROUTE_GAIN);
    }
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecUpdateBits(P7885_ANA_CDC2, P7885_ADC_PGA_MASK, P7885_ADPGAR_SHIFT,
            P7885_ADC_PGA_ROUTE_GAIN);
    }
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecSetBits(P7885_ANA_CDC0, P7885_ADC_1_EN, true);
    }
    return ret;
}

static int32_t P7885CodecCaptureAdcChainOn(void)
{
    int32_t ret;

    ret = P7885CodecCaptureResetAdc();
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecCaptureConfigureCdc3();
    }
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecCaptureConfigureAdcRails();
    }
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecCaptureConfigureAdcGain();
    }
    return ret;
}

static int32_t P7885CodecCapturePowerOn(void)
{
    const bool headsetText = (g_codecState.capturePins == PIN_IN_HS_MIC);
    const uint32_t micBias = headsetText ?
        (P7885_HMIC_BIAS_VREF_SEL | P7885_HMIC_BIAS_SOFT_EN | P7885_HMIC_BIAS_EN) :
        P7885_MIC1_BIAS_EN; /* "MIC Pin -> MICBIAS1": the main mic uses MIC1 only */
    const uint32_t micMixer = headsetText ? (P7885_HMICPGAL_EN | P7885_HMICPGAR_EN) : P7885_MIC1PGAL_EN;
    uint32_t cdc0 = 0;
    uint32_t cdc1 = 0;
    uint32_t cdc2 = 0;
    uint32_t dcl1 = 0;
    uint32_t cdc5 = 0;
    int32_t ret;

    ret = P7885CodecCaptureClocksOn(micBias, micMixer);
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("capture clocks / bias failed, ret = %d.", ret);
        return ret;
    }
    ret = P7885CodecCaptureAdcChainOn();
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("adc chain power on failed, ret = %d.", ret);
        return ret;
    }
    /* 'ADC_1 Switch' POST_PMU: release the reset, the POP lasts about 70 ms */
    (void)P7885CodecSetBits(P7885_ANA_CDC0, P7885_ADC_1_RST, false);
    msleep(60);
    /* Single mic uses the left ADC only (TOPA_ADC_EN_L); DmaInterleave mirrors
     * it to the right channel. */
    ret = P7885CodecUpdateBits(P7885_TOPA_LP_MODULE_CTRL,
        P7885_TOPA_ADC_EN_L | P7885_TOPA_ADC_EN_R, 0U, P7885_TOPA_ADC_EN_L);
    (void)P7885CodecReadReg(P7885_ANA_CDC0, &cdc0);
    (void)P7885CodecReadReg(P7885_ANA_CDC1, &cdc1);
    (void)P7885CodecReadReg(P7885_ANA_CDC2, &cdc2);
    (void)P7885CodecReadReg(P7885_ANA_DCL1, &dcl1);
    (void)P7885CodecReadReg(P7885_ANA_CDC5, &cdc5);
    AUDIO_DEVICE_LOG_INFO("capture power on: pin 0x%x mic bias 0x%x mixer 0x%x adc chain 0x%x -> cdc0 0x%x "
        "cdc1 0x%x cdc2 0x%x dcl1 0x%x cdc5 0x%x, ret = %d.", (uint32_t)g_codecState.capturePins, micBias,
        micMixer, P7885_ADC_1_CHAIN_EN, cdc0, cdc1, cdc2, dcl1, cdc5, ret);
    return ret;
}

static void P7885CodecStreamPowerOff(enum AudioStreamType streamType)
{
    AUDIO_DEVICE_LOG_INFO("stream %d clock / bias off.", streamType);

    if (streamType == AUDIO_RENDER_STREAM) {
        /*
         * The 6.5M clock pair and DCL1 BIT(1) DRV_SOFT_EN are shared with
         * capture; clearing them while capture runs froze the ADC output to a
         * constant code (dcl1 0xe702 -> 0xe700), so mirror the capture branch
         * and only drop them when nothing captures.
         */
        uint32_t clk0 = P7885_CLK_DAC_EN;
        uint32_t dcl1 = P7885_DIG_CLK_DAC_BUF_EN | P7885_DIG_CLK_HPDPOP_EN | P7885_DIG_CLK_RCV_EN;

        if (!g_codecState.captureRunning) {
            clk0 |= P7885_CLK_DIG_6M5_EN | P7885_CLK_DCL_6M5_EN;
            dcl1 |= P7885_DIG_CLK_DRV_SOFT_EN;
        }
        /*
         * Reverse of the vendor DAPM power down: the output stage is already
         * off. CDC8, CDC5, DCL5 and the DAC offset trim are left as they are,
         * like the vendor power-down events do.
         */
        (void)P7885CodecSetBits(P7885_ANA_CLK0, clk0, false);
        (void)P7885CodecSetBits(P7885_ANA_CLK0, P7885_CLK_CP_EN | P7885_CLK_CP_32K_EN, false);
        (void)P7885CodecSetBits(P7885_ANA_PMU0, P7885_CP_LDO_EN | P7885_CP_EN | P7885_CP_AD_EN, false);
        /* cp_event POST_PMD: put the negative rail back into power-down. */
        (void)P7885CodecUpdateBits(P7885_ANA_PMU7, P7885_CP_NEG_PD_MASK, 0U, P7885_CP_NEG_PD_MASK);
        (void)P7885CodecSetBits(P7885_ANA_DCL1, dcl1, false);
        /* daldo_en_event off (event 4/8): mask 0x300 cleared to 0. */
        (void)P7885CodecUpdateBits(P7885_ANA_DAC0, P7885_DA_LDO_BYPASS | P7885_DA_LDO_EN, 0U, 0U);
        (void)P7885CodecSetBits(P7885_TOPA_LP_MODULE_CTRL,
            P7885_TOPA_DAC_EN_L | P7885_TOPA_DAC_EN_R, false);
    } else {
        /*
         * Reverse of P7885CodecCapturePowerOn() in vendor close order; the 6.5M
         * clocks are shared with render and only go off when nothing plays.
         */
        const bool headsetText = (g_codecState.capturePins == PIN_IN_HS_MIC);
        const uint32_t micBias = headsetText ?
            (P7885_HMIC_BIAS_VREF_SEL | P7885_HMIC_BIAS_SOFT_EN | P7885_HMIC_BIAS_EN) :
            P7885_MIC1_BIAS_EN;
        const uint32_t sharedClk = P7885_CLK_DCL_6M5_EN | P7885_CLK_DIG_6M5_EN;

        (void)P7885CodecSetBits(P7885_TOPA_LP_MODULE_CTRL, P7885_TOPA_ADC_EN_L | P7885_TOPA_ADC_EN_R, false);
        (void)P7885CodecSetBits(P7885_ANA_CDC0, P7885_ADC_1_CHAIN_EN, false);
        /* reverse of the four extra adc_power_on writes */
        (void)P7885CodecSetBits(P7885_ANA_DCL1,
            P7885_ADC_DIG_RAIL_B13 | P7885_ADC_DIG_RAIL_B14 | P7885_ADC_DIG_RAIL_B15, false);
        (void)P7885CodecSetBits(P7885_ANA_CDC5, P7885_ADC_BUF_PWR_EN, false);
        (void)P7885CodecUpdateBits(P7885_ANA_CDC1, P7885_MIC_MIXER_MASK, 0U, 0U);
        (void)P7885CodecSetBits(P7885_ANA_CLK0, P7885_CLK_ADC_EN, false);
        if (!g_codecState.renderRunning) {
            (void)P7885CodecSetBits(P7885_ANA_CLK0, sharedClk, false);
            (void)P7885CodecSetBits(P7885_ANA_DCL1, P7885_DIG_CLK_DRV_SOFT_EN, false);
        }
        (void)P7885CodecSetBits(P7885_ANA_PMU1, micBias, false);
        /* DCL1 BIT7 belongs to the render route, restore it if playing. */
        if (g_codecState.renderRunning) {
            (void)P7885CodecSetBits(P7885_ANA_DCL1, P7885_DIG_CLK_HID_EN, true);
        }
    }
}

/* Tear the rails down in the reverse order, only when nothing else runs. */
static void P7885CodecAnalogRailOff(void)
{
    if (!g_codecState.powered || g_codecState.renderRunning || g_codecState.captureRunning) {
        AUDIO_DEVICE_LOG_INFO("rails kept: powered %d render %d capture %d.",
            g_codecState.powered, g_codecState.renderRunning, g_codecState.captureRunning);
        return;
    }

    (void)P7885CodecSetBits(P7885_ANA_CLK0, P7885_ANA_CLK_EN | P7885_CLK_DCL_32K_EN, false);
    (void)P7885CodecSetBits(P7885_ANA_DCL1,
        P7885_DCL_EN | P7885_DIG_CLK_INTC_EN | P7885_DIG_CLK_HID_EN, false);
    (void)P7885CodecSetBits(P7885_ANA_PMU0, P7885_BIAS_EN, false);
    (void)P7885CodecSetBits(P7885_ANA_PMU0, P7885_BG_EN, false);
    (void)P7885CodecSetBits(P7885_ANA_PMU0, P7885_VB_EN, false);
    (void)P7885CodecSetBits(P7885_ANA_PMU0, P7885_VB_SLEEP_EN, true);

    (void)P7885CodecSetBitsAdi(P7885_GLB_ARM_CLK_EN,
        P7885_CLK_AUD_IF_EN | P7885_CLK_AUD_IF_6P5M_EN | P7885_CLK_AUD_SCLK_EN, false);
    (void)P7885CodecSetBitsAdi(P7885_GLB_AUDIO_CTRL0, P7885_CLK_AUD_IF_6P5M_TX_INV_EN, false);

    g_codecState.powered = false;
    AUDIO_DEVICE_LOG_INFO("analog rails down, analog clocks off.");
}

/* Force everything off, used when the whole codec is released. */
static void P7885CodecPowerOffAll(void)
{
    g_codecState.renderRunning = false;
    g_codecState.captureRunning = false;
    P7885CodecStreamPowerOff(AUDIO_RENDER_STREAM);
    P7885CodecStreamPowerOff(AUDIO_CAPTURE_STREAM);
    P7885CodecAnalogRailOff();
}

static int32_t CodecDeviceInit(char *serviceName)
{
    (void)serviceName;

    P7885CodecLock();
    P7885CodecRestoreDefaults();
    if (P7885CodecPrepare() != HDF_SUCCESS) {
        P7885CodecUnlock();
        AUDIO_DEVICE_LOG_WARNING("codec analog probe deferred, control ops return no support.");
        return HDF_SUCCESS;
    }

    /* The agcp audio gate has no clock provider in this kernel, open it here
     * so the DMA channels and the codec clock tree can be used later. */
    P7885GateEnable();

    /* Keep the DAC interpolation gain at its loudest step until a caller sets it. */
    (void)P7885CodecUpdateBits(P7885_ANA_DAC0, P7885_DA_IG_MASK, P7885_DA_IG_SHIFT, P7885_RENDER_GAIN_MIN);
    P7885CodecUnlock();

    AUDIO_DEVICE_LOG_INFO("sc2730 codec ready.");
    return HDF_SUCCESS;
}

static int32_t CodecDeviceRead(uint32_t reg, uint32_t *value)
{
    int32_t ret;

    if (value == NULL) {
        AUDIO_DEVICE_LOG_ERR("value is NULL.");
        return HDF_ERR_INVALID_PARAM;
    }

    P7885CodecLock();
    if (reg == P7885_ROUTE_SWITCH_REG) {
        *value = g_codecState.routeSwitchState;
        P7885CodecUnlock();
        return HDF_SUCCESS;
    }
    ret = (P7885CodecPrepare() == HDF_SUCCESS) ? P7885CodecReadReg(reg, value) : HDF_ERR_NOT_SUPPORT;
    P7885CodecUnlock();
    return ret;
}

static int32_t CodecDeviceWrite(uint32_t reg, uint32_t value)
{
    int32_t ret;

    P7885CodecLock();
    if (reg == P7885_ROUTE_SWITCH_REG) {
        const uint32_t newState = value & P7885_ROUTE_SWITCH_MASK;
        if (g_codecState.routeSwitchState != newState) {
            g_codecState.routeSwitchState = newState;
            AUDIO_DEVICE_LOG_INFO("route switch config state 0x%x.", newState);
        }
        P7885CodecUnlock();
        return HDF_SUCCESS;
    }
    ret = (P7885CodecPrepare() == HDF_SUCCESS) ? P7885CodecWriteReg(reg, value) : HDF_ERR_NOT_SUPPORT;
    P7885CodecUnlock();
    return ret;
}

static int32_t CodecDeviceStartup(enum AudioStreamType streamType)
{
    if (streamType != AUDIO_RENDER_STREAM && streamType != AUDIO_CAPTURE_STREAM) {
        AUDIO_DEVICE_LOG_ERR("invalid stream type %d.", streamType);
        return HDF_ERR_INVALID_PARAM;
    }

    AUDIO_DEVICE_LOG_INFO("stream %d startup.", streamType);
    return HDF_SUCCESS;
}

static int32_t CodecDeviceSceneSelect(enum AudioStreamType streamType, enum AudioCategory type)
{
    P7885CodecLock();
    g_codecState.category = type;
    P7885CodecUnlock();

    AUDIO_DEVICE_LOG_INFO("stream %d category %d cached, no hardware write.", streamType, type);
    return HDF_SUCCESS;
}

static int32_t CodecDeviceUpdateRoute(enum AudioStreamType streamType, enum AudioPortPin descPins)
{
    int32_t ret = HDF_SUCCESS;
    enum AudioPortPin effectivePins = descPins;

    P7885CodecLock();
    if (P7885CodecPrepare() != HDF_SUCCESS) {
        P7885CodecUnlock();
        return HDF_ERR_NOT_SUPPORT;
    }

    if (streamType == AUDIO_RENDER_STREAM) {
        enum AudioPortPin oldPins = g_codecState.descPins;
        effectivePins = P7885CodecResolveRenderPins(descPins);
        g_codecState.descPins = effectivePins;
        if (g_codecState.renderRunning) {
            ret = P7885CodecApplyRenderRoute(effectivePins);
            if (ret == HDF_SUCCESS) {
                ret = P7885CodecApplyOutputVolume(g_codecState.renderVolume);
            }
            if (ret != HDF_SUCCESS) {
                g_codecState.descPins = oldPins;
            }
        } else {
            /* only cache the pin while idle, the stream start applies the route */
            ret = HDF_SUCCESS;
        }
    } else if (streamType == AUDIO_CAPTURE_STREAM) {
        effectivePins = P7885CodecResolveCapturePins(descPins);
        ret = P7885CodecApplyCaptureRoute(effectivePins);
        if (ret == HDF_SUCCESS) {
            g_codecState.capturePins = effectivePins;
            ret = P7885CodecApplyCaptureVolume(g_codecState.captureVolume);
        }
    } else {
        ret = HDF_ERR_INVALID_PARAM;
    }
    P7885CodecUnlock();

    AUDIO_DEVICE_LOG_INFO("stream %d pin 0x%x effective 0x%x switch 0x%x ret %d.", streamType,
        (uint32_t)descPins, (uint32_t)effectivePins, g_codecState.routeSwitchState, ret);
    return ret;
}

static int32_t CodecDeviceHwParams(enum AudioStreamType streamType, uint32_t channels, uint32_t rate, uint32_t format)
{
    uint32_t dpValue = 0;

    /* the rate selector is written on start; reject what the block cannot encode */
    if ((streamType != AUDIO_RENDER_STREAM) && (streamType != AUDIO_CAPTURE_STREAM)) {
        AUDIO_DEVICE_LOG_ERR("invalid stream type %d.", streamType);
        return HDF_ERR_INVALID_PARAM;
    }
    if ((channels == 0U) || (channels > 2U)) {
        AUDIO_DEVICE_LOG_ERR("unsupported channels %u.", channels);
        return HDF_ERR_NOT_SUPPORT;
    }
    if (rate == 0U) {
        AUDIO_DEVICE_LOG_ERR("unsupported rate %u.", rate);
        return HDF_ERR_NOT_SUPPORT;
    }
    /* 16 bit samples run in a 16 bit word, 32 bit samples in a 24 bit DAC word */
    if ((format != AUDIO_FORMAT_TYPE_PCM_16_BIT) && (format != AUDIO_FORMAT_TYPE_PCM_32_BIT)) {
        AUDIO_DEVICE_LOG_ERR("unsupported format %u, use 16 or 32 bit.", format);
        return HDF_ERR_NOT_SUPPORT;
    }

    P7885CodecLock();
    if (streamType == AUDIO_RENDER_STREAM) {
        if (P7885DpDacFs(rate, &dpValue) != HDF_SUCCESS) {
            P7885CodecUnlock();
            AUDIO_DEVICE_LOG_ERR("dp cannot encode render rate %u.", rate);
            return HDF_ERR_NOT_SUPPORT;
        }
        g_codecState.renderRate = rate;
    } else {
        if (P7885DpAdcSrcN(rate, &dpValue) != HDF_SUCCESS) {
            P7885CodecUnlock();
            AUDIO_DEVICE_LOG_ERR("dp cannot encode capture rate %u.", rate);
            return HDF_ERR_NOT_SUPPORT;
        }
        g_codecState.captureRate = rate;
    }
    P7885CodecUnlock();

    AUDIO_DEVICE_LOG_INFO("stream %d channels %u rate %u format %u.", streamType, channels, rate, format);
    return HDF_SUCCESS;
}

/*
 * SAPM component bits from audio_codec_path_config.hcs can be written before
 * CodecDeviceStart(); clear the stage bits SAPM owns so the startup sequence
 * below still runs in vendor DAPM order.
 */
static void P7885CodecClearSapmStageBits(enum AudioStreamType streamType)
{
    if (streamType == AUDIO_RENDER_STREAM) {
        (void)P7885CodecUpdateBits(P7885_ANA_CDC9, P7885_CDC9_OWN_MASK, 0U, 0U);
        (void)P7885CodecUpdateBits(P7885_ANA_CDC10, P7885_CDC10_OWN_MASK, 0U, 0U);
        (void)P7885CodecUpdateBits(P7885_ANA_DAC1, P7885_DA_L_EN | P7885_DA_R_EN, 0U, 0U);
        (void)P7885CodecUpdateBits(P7885_ANA_DAC2, P7885_DA_L_EN | P7885_DA_R_EN, 0U, 0U);
    } else {
        (void)P7885CodecUpdateBits(P7885_ANA_CDC1, P7885_MIC_MIXER_MASK, 0U, 0U);
        (void)P7885CodecUpdateBits(P7885_ANA_CDC0, P7885_ADC_1_EN, 0U, 0U);
        (void)P7885CodecUpdateBits(P7885_ANA_PMU1,
            P7885_MIC1_BIAS_EN | P7885_HMIC_BIAS_EN | P7885_HMIC_BIAS_SOFT_EN | P7885_HMIC_BIAS_VREF_SEL,
            0U, 0U);
    }
}

static int32_t P7885CodecRenderPowerOnStages(const char **stage)
{
    int32_t ret;

    *stage = "analog rails";
    ret = P7885CodecAnalogRailOn();
    if (ret == HDF_SUCCESS) {
        *stage = "render clock/bias";
        ret = P7885CodecRenderPowerOn();
    }
    if (ret == HDF_SUCCESS) {
        *stage = "dp render";
        ret = P7885CodecDpRenderStart();
    }
    if (ret == HDF_SUCCESS) {
        *stage = "hp depop";
        if ((g_codecState.descPins == PIN_OUT_HEADSET) || (g_codecState.descPins == PIN_OUT_HEADPHONE) ||
            (g_codecState.descPins == PIN_OUT_SPEAKER) || (g_codecState.descPins == PIN_OUT_LINEOUT)) {
            P7885CodecHpDepopOn();
        }
    }
    if (ret == HDF_SUCCESS) {
        *stage = "driver soft ramp";
        ret = P7885CodecSetBits(P7885_ANA_CDC12, P7885_DRV_SOFT_EN, true);
    }
    if (ret == HDF_SUCCESS) {
        *stage = "output gain";
        ret = P7885CodecApplyOutputVolume(g_codecState.renderVolume);
    }
    if (ret == HDF_SUCCESS) {
        *stage = "dac pair";
        ret = P7885CodecApplyDaEnable(true);
    }
    return ret;
}

static int32_t P7885CodecRenderOutputOn(const char **stage)
{
    uint32_t mixer = 0;
    uint32_t driver = 0;
    uint32_t dvld = 0;
    int32_t ret;

    P7885CodecRouteCdc(g_codecState.descPins, &mixer, &driver, &dvld);
    *stage = "output mixer";
    ret = P7885CodecUpdateBits(P7885_ANA_CDC9, P7885_CDC9_OWN_MASK, 0U, mixer);
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecSetBits(P7885_ANA_CDC14, P7885_AO_CUR_EN, (driver & P7885_AO_EN) != 0U);
    }
    if (ret == HDF_SUCCESS) {
        *stage = "output driver";
        ret = P7885CodecUpdateBits(P7885_ANA_CDC10, P7885_CDC10_OWN_MASK, 0U, driver);
    }
    if (ret == HDF_SUCCESS) {
        *stage = "output dvld";
        P7885CodecWaitDvld(dvld, true);
    }
    if (ret == HDF_SUCCESS) {
        *stage = "ext pa";
        P7885CodecSelectExtPa(P7885CodecExtPaRouteOf(g_codecState.descPins));
    }
    if (ret == HDF_SUCCESS) {
        g_codecState.renderRunning = true;
    }
    return ret;
}

static int32_t P7885CodecStartRender(const char **stage)
{
    int32_t ret = P7885CodecRenderPowerOnStages(stage);
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecRenderOutputOn(stage);
    }
    return ret;
}

static int32_t P7885CodecStartCapture(const char **stage)
{
    int32_t ret;

    *stage = "analog rails";
    ret = P7885CodecAnalogRailOn();
    if (ret == HDF_SUCCESS) {
        *stage = "capture clock/bias";
        ret = P7885CodecCapturePowerOn();
    }
    if (ret == HDF_SUCCESS) {
        *stage = "dp capture";
        ret = P7885CodecDpCaptureStart();
    }
    if (ret == HDF_SUCCESS) {
        *stage = "adc mute";
        ret = P7885CodecApplyAdGate(false);
        if ((ret == HDF_SUCCESS) && g_codecState.captureMuted) {
            P7885DpUpdateBits(P7885_DP_TOP_CTL, P7885_DP_ADC_EN_MASK, 0U);
        }
    }
    if (ret == HDF_SUCCESS) {
        g_codecState.captureRunning = true;
    }
    return ret;
}

static int32_t CodecDeviceStart(enum AudioStreamType streamType)
{
    const char *stage = "analog rails";
    int32_t ret;

    if (streamType != AUDIO_RENDER_STREAM && streamType != AUDIO_CAPTURE_STREAM) {
        AUDIO_DEVICE_LOG_ERR("invalid stream type %d.", streamType);
        return HDF_ERR_INVALID_PARAM;
    }
    P7885CodecLock();
    if (P7885CodecPrepare() != HDF_SUCCESS) {
        P7885CodecUnlock();
        return HDF_ERR_NOT_SUPPORT;
    }
    if (streamType == AUDIO_RENDER_STREAM) {
        g_codecState.descPins = P7885CodecResolveRenderPins(g_codecState.descPins);
        P7885CodecClearSapmStageBits(streamType);
        ret = P7885CodecStartRender(&stage);
    } else {
        g_codecState.capturePins = P7885CodecResolveCapturePins(g_codecState.capturePins);
        P7885CodecClearSapmStageBits(streamType);
        ret = P7885CodecStartCapture(&stage);
    }
    P7885CodecUnlock();
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("stream %d start failed at stage '%s', ret = %d.", streamType, stage, ret);
        return ret;
    }
    AUDIO_DEVICE_LOG_INFO("stream %d start done: pin 0x%x category %d rate %u muted %d.",
        streamType, (streamType == AUDIO_RENDER_STREAM) ? (uint32_t)g_codecState.descPins :
        (uint32_t)g_codecState.capturePins, g_codecState.category,
        (streamType == AUDIO_RENDER_STREAM) ? g_codecState.renderRate : g_codecState.captureRate,
        (streamType == AUDIO_RENDER_STREAM) ? g_codecState.renderMuted : g_codecState.captureMuted);
    return ret;
}

static int32_t P7885CodecStopRender(void)
{
    uint32_t mixer = 0;
    uint32_t driver = 0;
    uint32_t dvld = 0;
    int32_t ret;

    P7885CodecRouteCdc(g_codecState.descPins, &mixer, &driver, &dvld);
    P7885CodecSelectExtPa(P7885_EXT_PA_NONE);
    ret = P7885CodecUpdateBits(P7885_ANA_CDC9, mixer, 0U, 0U);
    if (ret == HDF_SUCCESS) {
        P7885CodecWaitDvld(dvld, false);
        ret = P7885CodecUpdateBits(P7885_ANA_CDC10, driver, 0U, 0U);
    }
    if ((ret == HDF_SUCCESS) && ((driver & P7885_AO_EN) != 0U)) {
        ret = P7885CodecSetBits(P7885_ANA_CDC14, P7885_AO_CUR_EN, false);
    }
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecApplyDaEnable(false);
    }
    if (ret == HDF_SUCCESS) {
        ret = P7885CodecSetBits(P7885_ANA_CDC12, P7885_DRV_SOFT_EN, false);
    }
    P7885CodecDpRenderStop();
    g_codecState.renderRunning = false;
    return ret;
}

static int32_t P7885CodecStopCapture(void)
{
    int32_t ret = P7885CodecApplyAdGate(false);

    P7885CodecDpCaptureStop();
    g_codecState.captureRunning = false;
    return ret;
}

static int32_t CodecDeviceStop(enum AudioStreamType streamType)
{
    int32_t ret;

    if (streamType != AUDIO_RENDER_STREAM && streamType != AUDIO_CAPTURE_STREAM) {
        AUDIO_DEVICE_LOG_ERR("invalid stream type %d.", streamType);
        return HDF_ERR_INVALID_PARAM;
    }
    P7885CodecLock();
    if (P7885CodecPrepare() != HDF_SUCCESS) {
        P7885CodecUnlock();
        return HDF_ERR_NOT_SUPPORT;
    }
    if (streamType == AUDIO_RENDER_STREAM) {
        ret = P7885CodecStopRender();
    } else {
        ret = P7885CodecStopCapture();
    }
    P7885CodecStreamPowerOff(streamType);
    P7885CodecAnalogRailOff();
    P7885CodecUnlock();
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("stream %d stop failed, ret = %d.", streamType, ret);
    } else {
        AUDIO_DEVICE_LOG_INFO("stream %d stopped, render running %d capture running %d.",
            streamType, g_codecState.renderRunning, g_codecState.captureRunning);
    }
    return ret;
}

static int32_t CodecDevicePause(enum AudioStreamType streamType)
{
    /* Analog stages stay powered, the VBC/DMA side freezes the data flow. */
    AUDIO_DEVICE_LOG_INFO("stream %d paused, analog untouched.", streamType);
    return HDF_SUCCESS;
}

static int32_t CodecDeviceResume(enum AudioStreamType streamType)
{
    AUDIO_DEVICE_LOG_INFO("stream %d resumed, analog untouched.", streamType);
    return HDF_SUCCESS;
}

static int32_t CodecDeviceSetVolume(enum AudioStreamType streamType, uint32_t value)
{
    int32_t ret;

    P7885CodecLock();
    if (P7885CodecPrepare() != HDF_SUCCESS) {
        P7885CodecUnlock();
        return HDF_ERR_NOT_SUPPORT;
    }

    if (streamType == AUDIO_RENDER_STREAM) {
        if (value > P7885_RENDER_VOL_MAX) {
            P7885CodecUnlock();
            AUDIO_DEVICE_LOG_ERR("render volume %u exceeds max %u.", value, P7885_RENDER_VOL_MAX);
            return HDF_ERR_INVALID_PARAM;
        }
        g_codecState.renderVolume = value;
        ret = P7885CodecApplyOutputVolume(value);
    } else {
        if (value > P7885_CAPTURE_VOL_MAX) {
            P7885CodecUnlock();
            AUDIO_DEVICE_LOG_ERR("capture volume %u exceeds max %u.", value, P7885_CAPTURE_VOL_MAX);
            return HDF_ERR_INVALID_PARAM;
        }
        g_codecState.captureVolume = value;
        ret = P7885CodecApplyCaptureVolume(value);
    }
    P7885CodecUnlock();

    AUDIO_DEVICE_LOG_INFO("stream %d volume %u ret %d.", streamType, value, ret);
    return ret;
}

static int32_t CodecDeviceGetVolume(enum AudioStreamType streamType, uint32_t *value)
{
    uint32_t curValue = 0;
    int32_t ret;

    if (value == NULL) {
        AUDIO_DEVICE_LOG_ERR("value is NULL.");
        return HDF_ERR_INVALID_PARAM;
    }

    P7885CodecLock();
    if (P7885CodecPrepare() != HDF_SUCCESS) {
        P7885CodecUnlock();
        return HDF_ERR_NOT_SUPPORT;
    }

    if (streamType == AUDIO_RENDER_STREAM) {
        ret = P7885CodecReadReg(P7885_ANA_CDC8, &curValue);
        if (ret == HDF_SUCCESS) {
            uint32_t raw = (curValue >> P7885CodecOutputShift(g_codecState.descPins)) & P7885_OUT_PGA_MASK;
            /* reverse the hardware inversion so GetVolume returns the logical
             * volume (0 = mute .. 15 = loudest) that SetVolume took */
            *value = P7885CodecOutputInverted(g_codecState.descPins) ?
                (P7885_OUT_PGA_MAX - raw) : raw;
        }
    } else {
        ret = P7885CodecReadReg(P7885_ANA_CDC2, &curValue);
        if (ret == HDF_SUCCESS) {
            *value = (curValue >> P7885_ADPGAL_SHIFT) & P7885_ADC_PGA_MASK;
        }
    }
    P7885CodecUnlock();
    return ret;
}

static int32_t CodecDeviceSetMute(enum AudioStreamType streamType, bool value)
{
    int32_t ret;

    P7885CodecLock();
    if (P7885CodecPrepare() != HDF_SUCCESS) {
        P7885CodecUnlock();
        return HDF_ERR_NOT_SUPPORT;
    }

    if (streamType == AUDIO_RENDER_STREAM) {
        /* Analog mute folds into the DAC output buffers, see ApplyDaEnable. */
        g_codecState.renderMuted = value;
        ret = P7885CodecApplyDaEnable(g_codecState.renderRunning);
    } else if (streamType == AUDIO_CAPTURE_STREAM) {
        /* capture mute is AUD_TOP_CTL ADC_EN_L/R, the PGA volume is untouched */
        g_codecState.captureMuted = value;
        ret = P7885CodecApplyAdGate(false);
        if ((ret == HDF_SUCCESS) && g_codecState.captureRunning && (g_codecState.dpBase != NULL)) {
            P7885DpUpdateBits(P7885_DP_TOP_CTL, P7885_DP_ADC_EN_MASK,
                value ? 0U : (uint32_t)P7885_DP_ADC_EN_MASK);
        }
    } else {
        ret = HDF_ERR_NOT_SUPPORT;
    }
    P7885CodecUnlock();

    AUDIO_DEVICE_LOG_INFO("stream %d mute %d ret %d.", streamType, value, ret);
    return ret;
}

static int32_t CodecDeviceGetMute(enum AudioStreamType streamType, bool *value)
{
    uint32_t curValue = 0;
    int32_t ret;

    if (value == NULL) {
        AUDIO_DEVICE_LOG_ERR("value is NULL.");
        return HDF_ERR_INVALID_PARAM;
    }

    P7885CodecLock();
    if (P7885CodecPrepare() != HDF_SUCCESS) {
        P7885CodecUnlock();
        return HDF_ERR_NOT_SUPPORT;
    }

    if (streamType == AUDIO_RENDER_STREAM) {
        /* Muted when the buffers of the current route are not enabled. */
        uint32_t dac1Mask = 0;
        uint32_t dac2Mask = 0;
        bool muted = false;

        P7885CodecDaBufMaskOf(g_codecState.descPins, &dac1Mask, &dac2Mask);
        ret = HDF_SUCCESS;
        if (dac1Mask != 0U) {
            ret = P7885CodecReadReg(P7885_ANA_DAC1, &curValue);
            muted = (ret == HDF_SUCCESS) && ((curValue & dac1Mask) != dac1Mask);
        }
        if ((ret == HDF_SUCCESS) && (dac2Mask != 0U)) {
            ret = P7885CodecReadReg(P7885_ANA_DAC2, &curValue);
            muted = muted || ((curValue & dac2Mask) != dac2Mask);
        }
        if (ret == HDF_SUCCESS) {
            *value = muted;
        }
    } else {
        ret = P7885CodecReadReg(P7885_ANA_CDC4, &curValue);
        if (ret == HDF_SUCCESS) {
            *value = (curValue & (P7885_ADL_DAT_GATE_EN | P7885_ADR_DAT_GATE_EN)) == 0U;
        }
    }
    P7885CodecUnlock();
    return ret;
}

static int32_t CodecDeviceSetGain(enum AudioStreamType streamType, uint32_t value)
{
    int32_t ret = HDF_SUCCESS;

    P7885CodecLock();
    if (P7885CodecPrepare() == HDF_SUCCESS) {
        if (streamType == AUDIO_RENDER_STREAM) {
            if (value > P7885_RENDER_GAIN_MAX) {
                P7885CodecUnlock();
                AUDIO_DEVICE_LOG_ERR("render gain %u exceeds max %u.", value, P7885_RENDER_GAIN_MAX);
                return HDF_ERR_INVALID_PARAM;
            }
            g_codecState.renderGain = value;
            ret = P7885CodecUpdateBits(P7885_ANA_DAC0, P7885_DA_IG_MASK, P7885_DA_IG_SHIFT, value);
        } else {
            if (value > P7885_CAPTURE_GAIN_MAX) {
                P7885CodecUnlock();
                AUDIO_DEVICE_LOG_ERR("capture gain %u exceeds max %u.", value, P7885_CAPTURE_GAIN_MAX);
                return HDF_ERR_INVALID_PARAM;
            }
            /* No dedicated digital capture gain in sc2730: the ADC PGA is shared. */
            g_codecState.captureGain = value;
            g_codecState.captureVolume = value;
            ret = P7885CodecApplyCaptureVolume(value);
        }
    } else {
        ret = HDF_ERR_NOT_SUPPORT;
    }
    P7885CodecUnlock();

    AUDIO_DEVICE_LOG_INFO("stream %d gain %u ret %d.", streamType, value, ret);
    return ret;
}

static int32_t CodecDeviceGetGain(enum AudioStreamType streamType, uint32_t *value)
{
    if (value == NULL) {
        AUDIO_DEVICE_LOG_ERR("value is NULL.");
        return HDF_ERR_INVALID_PARAM;
    }

    P7885CodecLock();
    *value = (streamType == AUDIO_RENDER_STREAM) ? g_codecState.renderGain : g_codecState.captureGain;
    P7885CodecUnlock();

    return HDF_SUCCESS;
}

static int32_t CodecDeviceSetChannelMode(enum AudioStreamType streamType, enum AudioChannelMode value)
{
    int32_t ret;

    /*
     * Each DAC leg can be disabled on its own, so single channel mute and both
     * muted are real hardware states; the others fall back to software.
     */
    if ((value != AUDIO_CHANNEL_NORMAL) && (value != AUDIO_CHANNEL_LEFT_MUTE) &&
        (value != AUDIO_CHANNEL_RIGHT_MUTE) && (value != AUDIO_CHANNEL_BOTH_MUTE)) {
        AUDIO_DEVICE_LOG_WARNING("stream %d channel mode %d is not supported by the analog stage.",
            streamType, value);
        return HDF_ERR_NOT_SUPPORT;
    }

    P7885CodecLock();
    if (P7885CodecPrepare() != HDF_SUCCESS) {
        P7885CodecUnlock();
        return HDF_ERR_NOT_SUPPORT;
    }

    if (streamType == AUDIO_RENDER_STREAM) {
        g_codecState.channelMode = value;
        if (value == AUDIO_CHANNEL_BOTH_MUTE) {
            g_codecState.renderMuted = true;
        } else if (g_codecState.renderMuted && (value == AUDIO_CHANNEL_NORMAL)) {
            /* an explicit NORMAL request also lifts a previous mute */
            g_codecState.renderMuted = false;
        }
        ret = P7885CodecApplyDaEnable(g_codecState.renderRunning);
    } else if (streamType == AUDIO_CAPTURE_STREAM) {
        if ((value == AUDIO_CHANNEL_NORMAL) || (value == AUDIO_CHANNEL_BOTH_MUTE)) {
            /* same digital ADC switch as the capture mute, see CodecDeviceSetMute */
            g_codecState.captureMuted = (value == AUDIO_CHANNEL_BOTH_MUTE);
            ret = P7885CodecApplyAdGate(false);
            if ((ret == HDF_SUCCESS) && g_codecState.captureRunning && (g_codecState.dpBase != NULL)) {
                P7885DpUpdateBits(P7885_DP_TOP_CTL, P7885_DP_ADC_EN_MASK,
                    g_codecState.captureMuted ? 0U : (uint32_t)P7885_DP_ADC_EN_MASK);
            }
        } else {
            AUDIO_DEVICE_LOG_WARNING("capture has no per channel gate, mode %d rejected.", value);
            ret = HDF_ERR_NOT_SUPPORT;
        }
    } else {
        ret = HDF_ERR_INVALID_PARAM;
    }
    P7885CodecUnlock();

    AUDIO_DEVICE_LOG_INFO("stream %d channel mode %d ret %d.", streamType, value, ret);
    return ret;
}

static int32_t CodecDeviceGetChannelMode(enum AudioStreamType streamType, enum AudioChannelMode *value)
{
    if (value == NULL) {
        AUDIO_DEVICE_LOG_ERR("value is NULL.");
        return HDF_ERR_INVALID_PARAM;
    }

    P7885CodecLock();
    *value = (streamType == AUDIO_RENDER_STREAM) ? g_codecState.channelMode : AUDIO_CHANNEL_NORMAL;
    P7885CodecUnlock();
    return HDF_SUCCESS;
}

static int32_t CodecDeviceGetVolumeThreshold(enum AudioStreamType streamType, uint32_t *min, uint32_t *max)
{
    if (min == NULL || max == NULL) {
        AUDIO_DEVICE_LOG_ERR("min or max is NULL.");
        return HDF_ERR_INVALID_PARAM;
    }

    if (streamType == AUDIO_RENDER_STREAM) {
        *min = P7885_RENDER_VOL_MIN;
        *max = P7885_RENDER_VOL_MAX;
    } else {
        *min = P7885_CAPTURE_VOL_MIN;
        *max = P7885_CAPTURE_VOL_MAX;
    }
    return HDF_SUCCESS;
}

static int32_t CodecDeviceGetGainThreshold(enum AudioStreamType streamType, uint32_t *min, uint32_t *max)
{
    if (min == NULL || max == NULL) {
        AUDIO_DEVICE_LOG_ERR("min or max is NULL.");
        return HDF_ERR_INVALID_PARAM;
    }

    if (streamType == AUDIO_RENDER_STREAM) {
        *min = P7885_RENDER_GAIN_MIN;
        *max = P7885_RENDER_GAIN_MAX;
    } else {
        *min = P7885_CAPTURE_GAIN_MIN;
        *max = P7885_CAPTURE_GAIN_MAX;
    }
    return HDF_SUCCESS;
}

static int32_t CodecDeviceShutDown(enum AudioStreamType streamType)
{
    int32_t ret;

    AUDIO_DEVICE_LOG_INFO("stream %d shutdown.", streamType);
    ret = CodecDeviceStop(streamType);
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_WARNING("shutdown while stream %d is not ready.", streamType);
    }
    return HDF_SUCCESS;
}

static int32_t CodecDeviceRelease(void)
{
    P7885CodecLock();
    /* drop every rail before the analog defaults are restored */
    P7885CodecPowerOffAll();
    /* the dp window is mapped separately from the pmic regmap, unmap it while
     * it is still reachable and leave no mute / enable bit set */
    P7885DpClose();
    /* restore the analog defaults while the pmic regmap is still usable */
    P7885CodecRestoreDefaults();
    /* the amplifier symbol reference is kept until the driver is released, see
     * P7885CodecExtPaHook() */
    g_codecState.regmap = NULL;
    if (g_codecState.pmicDev != NULL) {
        put_device(g_codecState.pmicDev);
        g_codecState.pmicDev = NULL;
    }
    P7885CodecUnlock();

    if (g_codecMutexReady) {
        (void)OsalMutexDestroy(&g_codecMutex);
        g_codecMutexReady = false;
    }

    AUDIO_DEVICE_LOG_INFO("released.");
    return HDF_SUCCESS;
}

static struct CodecDeviceOps g_p7885CodecOps = {
    .Init = CodecDeviceInit,
    .Read = CodecDeviceRead,
    .Write = CodecDeviceWrite,
    .Startup = CodecDeviceStartup,
    .SceneSelect = CodecDeviceSceneSelect,
    .UpdateRoute = CodecDeviceUpdateRoute,
    .HwParams = CodecDeviceHwParams,
    .Start = CodecDeviceStart,
    .Stop = CodecDeviceStop,
    .Pause = CodecDevicePause,
    .Resume = CodecDeviceResume,
    .SetVolume = CodecDeviceSetVolume,
    .GetVolume = CodecDeviceGetVolume,
    .SetMute = CodecDeviceSetMute,
    .GetMute = CodecDeviceGetMute,
    .SetGain = CodecDeviceSetGain,
    .GetGain = CodecDeviceGetGain,
    .SetChannelMode = CodecDeviceSetChannelMode,
    .GetChannelMode = CodecDeviceGetChannelMode,
    .GetVolumeThreshold = CodecDeviceGetVolumeThreshold,
    .GetGainThreshold = CodecDeviceGetGainThreshold,
    .ShutDown = CodecDeviceShutDown,
    .Release = CodecDeviceRelease,
};

static struct CodecDevice g_p7885CodecDevice = {
    .ops = &g_p7885CodecOps,
};

static int32_t CodecDriverInit(struct HdfDeviceObject *device)
{
    int32_t ret;

    if (device == NULL) {
        AUDIO_DEVICE_LOG_ERR("device is NULL.");
        return HDF_ERR_INVALID_PARAM;
    }

    ret = OsalMutexInit(&g_codecMutex);
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("init codec mutex failed, ret=%d.", ret);
        return ret;
    }
    g_codecMutexReady = true;

    P7885CodecLock();
    P7885CodecPowerOffAll();
    P7885CodecRestoreDefaults();
    (void)P7885CodecPrepare();
    P7885CodecUnlock();

    device->priv = (void *)&g_p7885CodecDevice;
    AUDIO_DEVICE_LOG_INFO("sc2730 codec driver init done.");
    return HDF_SUCCESS;
}

struct HdfDriverEntry g_p7885CodecDriverEntry = {
    .moduleVersion = 1,
    .moduleName = "P7885_CODEC_PRIMARY",
    .Bind = AudioCodecDriverBind,
    .Init = CodecDriverInit,
    .Release = AudioCodecDriverRelease,
};
HDF_INIT(g_p7885CodecDriverEntry);
