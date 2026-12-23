/*
 * Copyright (c) 2026 SwanLink (Jiangsu) Technology Development Co., LTD.
 *
 * HDF is dual licensed: you can use it either under the terms of
 * the GPL, or the BSD license, at your option.
 * See the LICENSE file in the root of this repository for complete details.
 */

/*
 * P7885 (Unisoc wukong100) AGCP audio access gate.
 *
 * The VBC phy AP window (0x56510000) and the codec bank (0x56360000) are only
 * reachable while the AP access enable, the audcp_glb module EB bits and the
 * AGDSP power domain are all enabled. Touching a gated window raises an
 * asynchronous external abort (SError panic), so the gate is verified before
 * the first access and never discovered by probing. It stays open afterwards:
 * closing it under a running AGCP DMA channel would stall the stream.
 */

#include <linux/delay.h>
#include <linux/mfd/syscon.h>
#include <linux/of.h>
#include <linux/regmap.h>

#include "audio_common.h"
#include "audio_driver_log.h"
#include "hdf_base.h"
#include "p7885_uadm_audio.h"

#define HDF_LOG_TAG p7885_audio_gate

#define P7885_GATE_VBC_COMPAT     "unisoc,qogirn6pro-vbc"
#define P7885_GATE_PD_COMPAT      "sprd,agdsp-pd"
#define P7885_GATE_APB_CC_COMPAT  "sprd,ums9620-audcpapb-gate"
/*
 * Second gate window, audcp aon apb at 0x56390000. The audcpapb_gate regmap
 * belongs to its parent syscon@56390000. Only the audif gate matters here: the
 * vbc dac output crosses to the codec through audif, so a closed audif gate
 * leaves a fed fifo with nothing arriving at the codec.
 */
#define P7885_GATE_APB_SET_WIN    0x1000U
#define P7885_GATE_APB_STS        0x0000U
#define P7885_GATE_BIT_AUDIF_EB   0x00000008U /* bit3 audcp_audif_eb */
#define P7885_GATE_BIT_PDM_EB     0x00000002U /* bit1 audcp_pdm_eb  */
/*
 * Bank 0: module enables, shared with the audio subsystem side.
 * Bank 4: AP side access enables. A module whose AP bit is clear still answers
 * the DSP but aborts an AP access.
 */
#define P7885_GATE_GLB_SET_WIN    0x1000U
#define P7885_GATE_GLB_AP_SET_WIN 0x1004U
/* clear windows: sprd clk gates put them at twice the set offset */
#define P7885_GATE_GLB_CLR_WIN    0x2000U
#define P7885_GATE_GLB_STS        0x0000U
#define P7885_GATE_GLB_AP_STS     0x0004U
#define P7885_GATE_BIT_DMA_CP_EB  0x00000020U /* bank0 bit5  dma_cp_eb         */
#define P7885_GATE_BIT_DMA_AP_EB  0x00000040U /* bank0 bit6  dma_ap_eb         */
#define P7885_GATE_BIT_SRC48K_EB  0x00000400U /* bank0 bit10 src48k_eb         */
#define P7885_GATE_BIT_MCDT_EB    0x00001000U /* bank0 bit12 mcdt_eb           */
#define P7885_GATE_BIT_VBC_EB     0x00008000U /* bank0 bit15 vbc_eb            */
#define P7885_GATE_BIT_SPLK_EB    0x00020000U /* bank0 bit17 splk_eb           */
#define P7885_GATE_BIT_ICU_EB     0x00040000U /* bank0 bit18 icu_eb            */
#define P7885_GATE_BIT_DMA_ASHB   0x00080000U /* bank0 bit19 dma_ap_ashb_eb    */
#define P7885_GATE_BIT_DMA_CP_ASHB 0x00100000U /* bank0 bit20 dma_cp_ashb_eb   */
#define P7885_GATE_BIT_AUD_EB     0x00200000U /* bank0 bit21 aud_eb            */
#define P7885_GATE_BIT_AUDIF_CKG  0x00400000U /* bank0 bit22 audif_ckg_auto_en */
#define P7885_GATE_BIT_VBC24M_EB  0x00800000U /* bank0 bit23 vbc_24m_eb        */
#define P7885_GATE_BIT_TMR26M_EB  0x01000000U /* bank0 bit24 tmr_26m_eb        */
#define P7885_GATE_BIT_MATRIX_CFG 0x04000000U /* bank0 bit26 matrix_cfg_en     */
#define P7885_GATE_BIT_VBC_AP_EB  0x00020000U /* bank4 bit17 vbc_ap_eb         */
#define P7885_GATE_BIT_MCDT_AP_EB 0x00040000U /* bank4 bit18 mcdt_ap_eb        */
#define P7885_GATE_BIT_AUD_AP_EB  0x00080000U /* bank4 bit19 aud_ap_eb         */
/*
 * The bits the audio branch cannot lose once opened: the audcp side clears
 * aud_eb / mcdt_eb / audif_ckg when it decides the subsystem is idle, which
 * leaves a reachable window on a stopped clock (reads answer, fifo drops all
 * writes, raw playback interrupt stays asserted).
 */
/* mcdt_eb is intentionally not required: it never latches and belongs to the
 * dsp side data mover. */
#define P7885_GATE_REQUIRED_BITS  (P7885_GATE_BIT_VBC_EB | P7885_GATE_BIT_AUD_EB | \
    P7885_GATE_BIT_DMA_AP_EB | P7885_GATE_BIT_VBC24M_EB | P7885_GATE_BIT_AUDIF_CKG | \
    P7885_GATE_BIT_SRC48K_EB)
#define P7885_GATE_AON_ACCESS_REG_DEF  0x014CU
#define P7885_GATE_AON_ACCESS_MASK_DEF 0x0020U /* bit5 */
#define P7885_GATE_PMU_PD_REG_DEF      0x0544U
#define P7885_GATE_PMU_PD_MASK_DEF     0x1F00U
#define P7885_GATE_PMU_DEEP_SLP_REG_DEF 0x0850U
#define P7885_GATE_PMU_SLP_STS_REG_DEF  0x0860U
/*
 * agcp ahb ext_acc_ag_sel (+0x3c): bits[1:0] bind the AGDSP external audio
 * pins to the PMIC audif, value 1 = vendor "ag_iis0_ext_sel_v2".
 */
#define P7885_GATE_AGCP_AHB_EXT_ACC_AG_SEL 0x003CU
#define P7885_GATE_AGCP_IIS0_EXT_SEL_MASK  0x0003U
#define P7885_GATE_AGCP_IIS0_EXT_SEL_DA0   0x0001U
/* bits[3:2] are the capture twin "ag_iis1_ext_sel_v2": IIS1 RX <- PMIC audif. */
#define P7885_GATE_AGCP_IIS1_EXT_SEL_MASK  0x000CU
#define P7885_GATE_AGCP_IIS1_EXT_SEL_AD0   0x0004U

static bool g_gateOn = false;
/* Cached once the gate is open to avoid node lookups on every snapshot. */
static struct regmap *g_glbRef = NULL;
static struct regmap *g_apbRef = NULL;
static struct regmap *g_pmuRef = NULL;
static uint32_t g_pdRegRef = P7885_GATE_PMU_PD_REG_DEF;
static uint32_t g_pdMaskRef = P7885_GATE_PMU_PD_MASK_DEF;
static bool g_gateRefsReady = false;

static struct regmap *P7885GateSyscon(struct device_node *node, const char *property)
{
    struct regmap *regmap = NULL;

    if ((node == NULL) || (property == NULL)) {
        return NULL;
    }

    regmap = syscon_regmap_lookup_by_phandle(node, property);
    if (IS_ERR(regmap)) {
        return NULL;
    }
    return regmap;
}

static void P7885GateWindow(struct device_node *node, const char *property,
    uint32_t *reg, uint32_t *mask)
{
    uint32_t values[3] = {0};

    if ((node == NULL) || (property == NULL) || (reg == NULL) || (mask == NULL)) {
        return;
    }

    /* <&syscon offset mask>: the phandle is looked up by P7885GateSyscon(). */
    if (of_property_read_u32_array(node, property, values, 3) != 0) {
        return;
    }
    *reg = values[1];
    *mask = values[2];
}

static uint32_t P7885GateShift(uint32_t mask)
{
    uint32_t shift = 0;

    while ((mask != 0U) && ((mask & 1U) == 0U)) {
        mask >>= 1;
        shift++;
    }
    return shift;
}

/*
 * True only when the AGDSP power domain is definitely awake: the PMU status
 * window is reliable, whereas pm_runtime_get_sync() can succeed with no power
 * domain attached.
 */
static bool P7885AgdspAwake(void)
{
    uint32_t status = 0;

    if ((g_pmuRef == NULL) || (g_pdMaskRef == 0U)) {
        return false;
    }
    if (regmap_read(g_pmuRef, g_pdRegRef, &status) != 0) {
        return false;
    }
    return ((status & g_pdMaskRef) == 0U);
}

bool P7885AudioPowered(void)
{
    struct device_node *pdNode = NULL;
    struct regmap *pmu = NULL;
    uint32_t pdReg = P7885_GATE_PMU_PD_REG_DEF;
    uint32_t pdMask = P7885_GATE_PMU_PD_MASK_DEF;
    uint32_t status = 0;

    if (g_gateRefsReady) {
        return P7885AgdspAwake();
    }

    pdNode = of_find_compatible_node(NULL, NULL, P7885_GATE_PD_COMPAT);
    pmu = P7885GateSyscon(pdNode, "audcp_pmu_pwr_status4");
    P7885GateWindow(pdNode, "audcp_pmu_pwr_status4", &pdReg, &pdMask);
    of_node_put(pdNode);

    if ((pmu == NULL) || (pdMask == 0U)) {
        /* Without the status window the access is unsafe, stay away. */
        return false;
    }
    if (regmap_read(pmu, pdReg, &status) != 0) {
        return false;
    }

    return ((status & pdMask) == 0U);
}

/*
 * Set every gate bit, one write per bit as the set window latches a single bit
 * per write (same as the vendor clock driver).
 */
static void P7885GateWriteAll(struct regmap *glb, struct regmap *apb)
{
    if (glb == NULL) {
        return;
    }
    (void)regmap_write(glb, P7885_GATE_GLB_SET_WIN, P7885_GATE_BIT_DMA_AP_EB);
    (void)regmap_write(glb, P7885_GATE_GLB_SET_WIN, P7885_GATE_BIT_DMA_CP_EB);
    (void)regmap_write(glb, P7885_GATE_GLB_SET_WIN, P7885_GATE_BIT_SRC48K_EB);
    (void)regmap_write(glb, P7885_GATE_GLB_SET_WIN, P7885_GATE_BIT_MCDT_EB);
    (void)regmap_write(glb, P7885_GATE_GLB_SET_WIN, P7885_GATE_BIT_VBC_EB);
    (void)regmap_write(glb, P7885_GATE_GLB_SET_WIN, P7885_GATE_BIT_SPLK_EB);
    (void)regmap_write(glb, P7885_GATE_GLB_SET_WIN, P7885_GATE_BIT_ICU_EB);
    (void)regmap_write(glb, P7885_GATE_GLB_SET_WIN, P7885_GATE_BIT_DMA_ASHB);
    (void)regmap_write(glb, P7885_GATE_GLB_SET_WIN, P7885_GATE_BIT_DMA_CP_ASHB);
    (void)regmap_write(glb, P7885_GATE_GLB_SET_WIN, P7885_GATE_BIT_AUDIF_CKG);
    (void)regmap_write(glb, P7885_GATE_GLB_SET_WIN, P7885_GATE_BIT_AUD_EB);
    (void)regmap_write(glb, P7885_GATE_GLB_SET_WIN, P7885_GATE_BIT_VBC24M_EB);
    (void)regmap_write(glb, P7885_GATE_GLB_SET_WIN, P7885_GATE_BIT_TMR26M_EB);
    (void)regmap_write(glb, P7885_GATE_GLB_SET_WIN, P7885_GATE_BIT_MATRIX_CFG);
    /* Bank 4: AP access enables; without them AP access aborts asynchronously. */
    (void)regmap_write(glb, P7885_GATE_GLB_AP_SET_WIN, P7885_GATE_BIT_VBC_AP_EB);
    (void)regmap_write(glb, P7885_GATE_GLB_AP_SET_WIN, P7885_GATE_BIT_MCDT_AP_EB);
    (void)regmap_write(glb, P7885_GATE_GLB_AP_SET_WIN, P7885_GATE_BIT_AUD_AP_EB);
    /* The audif gate lives in the second window at 0x56390000. */
    if (!IS_ERR_OR_NULL(apb)) {
        (void)regmap_write(apb, P7885_GATE_APB_SET_WIN, P7885_GATE_BIT_AUDIF_EB);
    }
}

/*
 * Re-open the gate before every stream: the set window is shared with
 * sprd-audcp-dvfs and the audcp side. Returns HDF_FAILURE if a required bit is
 * still clear after the write.
 */
int32_t P7885AudioGateRefresh(void)
{
    uint32_t glbSts = 0;
    uint32_t probeSts = 0;
    uint32_t missing;

    if (!g_gateRefsReady) {
        return P7885AudioAccessOpen();
    }

    P7885GateWriteAll(g_glbRef, g_apbRef);
    /* the gates latch asynchronously; a read straight after the write can still
     * report the previous state and would be mistaken for a refusal */
    udelay(50);

    /*
     * Verify the window is writable with a clear-probe on splk_eb, which no
     * audio path in this image uses and clearing does not disturb. If the clear
     * does not latch, the window drops writes from the AP.
     */
    (void)regmap_write(g_glbRef, P7885_GATE_GLB_CLR_WIN, P7885_GATE_BIT_SPLK_EB);
    udelay(20);
    if (regmap_read(g_glbRef, P7885_GATE_GLB_STS, &probeSts) == 0) {
        if ((probeSts & P7885_GATE_BIT_SPLK_EB) != 0U) {
            AUDIO_DEVICE_LOG_ERR("gate window inert, clearing splk_eb did not latch "
                "(glb sts 0x%08x): the audcp set and clear windows drop writes from the AP.",
                probeSts);
        } else {
            AUDIO_DEVICE_LOG_INFO("gate window writable, splk_eb cleared and restored "
                "(glb sts 0x%08x).", probeSts);
        }
    }
    (void)regmap_write(g_glbRef, P7885_GATE_GLB_SET_WIN, P7885_GATE_BIT_SPLK_EB);
    udelay(20);

    if (regmap_read(g_glbRef, P7885_GATE_GLB_STS, &glbSts) != 0) {
        AUDIO_DEVICE_LOG_ERR("gate refresh readback failed.");
        return HDF_FAILURE;
    }
    missing = P7885_GATE_REQUIRED_BITS & (~glbSts);
    if (missing != 0U) {
        AUDIO_DEVICE_LOG_ERR("gate refresh incomplete, glb sts 0x%08x missing 0x%08x, "
            "the audcp side is clearing the branch behind this driver.", glbSts, missing);
        return HDF_FAILURE;
    }

    AUDIO_DEVICE_LOG_INFO("audio gate refreshed, glb sts 0x%08x.", glbSts);
    return HDF_SUCCESS;
}

/*
 * Bond the AGDSP external audio interface to the PMIC audif (vendor
 * "ag_iis0_ext_sel_v2"). Idempotent; readback makes a refused write visible.
 */
int32_t P7885AudioIis0ExtRoute(void)
{
    struct device_node *vbcNode = NULL;
    struct regmap *glb = g_glbRef;
    uint32_t before = 0;
    uint32_t after = 0;

    if (glb == NULL) {
        vbcNode = of_find_compatible_node(NULL, NULL, P7885_GATE_VBC_COMPAT);
        glb = P7885GateSyscon(vbcNode, "sprd,syscon-agcp-ahb");
        of_node_put(vbcNode);
        if (glb == NULL) {
            AUDIO_DEVICE_LOG_WARNING("agcp ahb syscon not found, ag_iis0_ext_sel_v2 left untouched.");
            return HDF_FAILURE;
        }
    }

    (void)regmap_read(glb, P7885_GATE_AGCP_AHB_EXT_ACC_AG_SEL, &before);
    if (regmap_update_bits(glb, P7885_GATE_AGCP_AHB_EXT_ACC_AG_SEL,
        P7885_GATE_AGCP_IIS0_EXT_SEL_MASK, P7885_GATE_AGCP_IIS0_EXT_SEL_DA0) != 0) {
        AUDIO_DEVICE_LOG_ERR("ag_iis0_ext_sel_v2 write failed.");
        return HDF_FAILURE;
    }
    (void)regmap_read(glb, P7885_GATE_AGCP_AHB_EXT_ACC_AG_SEL, &after);
    if ((after & P7885_GATE_AGCP_IIS0_EXT_SEL_MASK) != P7885_GATE_AGCP_IIS0_EXT_SEL_DA0) {
        AUDIO_DEVICE_LOG_ERR("ag_iis0_ext_sel_v2 did not latch: ext_acc_ag_sel 0x%x -> 0x%x.",
            before, after);
        return HDF_FAILURE;
    }

    AUDIO_DEVICE_LOG_INFO("ag_iis0_ext_sel_v2 ready, ext_acc_ag_sel 0x%x -> 0x%x.", before, after);
    return HDF_SUCCESS;
}

/* Bond the AGDSP IIS1 RX pins to the PMIC audif for capture (vendor
 * "ag_iis1_ext_sel_v2"). The IIS0 bit is left untouched. */
int32_t P7885AudioIis1ExtRoute(void)
{
    struct device_node *vbcNode = NULL;
    struct regmap *glb = g_glbRef;
    uint32_t before = 0;
    uint32_t after = 0;

    if (glb == NULL) {
        vbcNode = of_find_compatible_node(NULL, NULL, P7885_GATE_VBC_COMPAT);
        glb = P7885GateSyscon(vbcNode, "sprd,syscon-agcp-ahb");
        of_node_put(vbcNode);
        if (glb == NULL) {
            AUDIO_DEVICE_LOG_WARNING("agcp ahb syscon not found, ag_iis1_ext_sel_v2 left untouched.");
            return HDF_FAILURE;
        }
    }

    (void)regmap_read(glb, P7885_GATE_AGCP_AHB_EXT_ACC_AG_SEL, &before);
    if (regmap_update_bits(glb, P7885_GATE_AGCP_AHB_EXT_ACC_AG_SEL,
        P7885_GATE_AGCP_IIS1_EXT_SEL_MASK, P7885_GATE_AGCP_IIS1_EXT_SEL_AD0) != 0) {
        AUDIO_DEVICE_LOG_ERR("ag_iis1_ext_sel_v2 write failed.");
        return HDF_FAILURE;
    }
    (void)regmap_read(glb, P7885_GATE_AGCP_AHB_EXT_ACC_AG_SEL, &after);
    if ((after & P7885_GATE_AGCP_IIS1_EXT_SEL_MASK) != P7885_GATE_AGCP_IIS1_EXT_SEL_AD0) {
        AUDIO_DEVICE_LOG_ERR("ag_iis1_ext_sel_v2 did not latch: ext_acc_ag_sel 0x%x -> 0x%x.",
            before, after);
        return HDF_FAILURE;
    }

    AUDIO_DEVICE_LOG_INFO("ag_iis1_ext_sel_v2 ready, ext_acc_ag_sel 0x%x -> 0x%x.", before, after);
    return HDF_SUCCESS;
}

/*
 * Open the audio access gate and prove that it latched. Any error means the
 * caller must not touch the audio register windows.
 */
int32_t P7885AudioAccessOpen(void)
{
    struct device_node *vbcNode = NULL;
    struct device_node *pdNode = NULL;
    struct regmap *glb = NULL;
    struct regmap *apb = NULL;
    struct regmap *aon = NULL;
    struct regmap *pmu = NULL;
    struct device_node *apbNode = NULL;
    uint32_t apbStatus = 0;
    uint32_t accessReg = P7885_GATE_AON_ACCESS_REG_DEF;
    uint32_t accessMask = P7885_GATE_AON_ACCESS_MASK_DEF;
    uint32_t pdReg = P7885_GATE_PMU_PD_REG_DEF;
    uint32_t pdMask = P7885_GATE_PMU_PD_MASK_DEF;
    uint32_t status = 0;
    uint32_t apStatus = 0;

    if (g_gateOn) {
        return HDF_SUCCESS;
    }

    vbcNode = of_find_compatible_node(NULL, NULL, P7885_GATE_VBC_COMPAT);
    glb = P7885GateSyscon(vbcNode, "sprd,syscon-agcp-ahb");
    of_node_put(vbcNode);
    if (glb == NULL) {
        AUDIO_DEVICE_LOG_ERR("agcp glb syscon not found, audio registers stay untouched.");
        return HDF_FAILURE;
    }

    pdNode = of_find_compatible_node(NULL, NULL, P7885_GATE_PD_COMPAT);
    aon = P7885GateSyscon(pdNode, "ap_access_ena");
    pmu = P7885GateSyscon(pdNode, "audcp_pmu_pwr_status4");
    P7885GateWindow(pdNode, "ap_access_ena", &accessReg, &accessMask);
    P7885GateWindow(pdNode, "audcp_pmu_pwr_status4", &pdReg, &pdMask);
    of_node_put(pdNode);

    /* The access enable must be set before any agcp gate bit is written. */
    if ((aon != NULL) && (accessMask != 0U)) {
        if (regmap_update_bits(aon, accessReg, accessMask, accessMask) != 0) {
            AUDIO_DEVICE_LOG_ERR("aud access enable 0x%x failed.", accessReg);
            return HDF_FAILURE;
        }
    } else {
        AUDIO_DEVICE_LOG_WARNING("aud access enable syscon not found.");
    }

    /* The audif gate sits in the second window; resolve it before the write
     * sequence. A missing window is not fatal. */
    apbNode = of_find_compatible_node(NULL, NULL, P7885_GATE_APB_CC_COMPAT);
    if ((apbNode != NULL) && (apbNode->parent != NULL)) {
        apb = syscon_node_to_regmap(apbNode->parent);
    }
    of_node_put(apbNode);

    /* Write-one-to-set window, one module bit per write. The whole audio branch
     * is enabled because the vbc fifo write port is clocked from the audcp tree
     * (vbc_24m_eb); a clockless fifo silently drops writes. */
    P7885GateWriteAll(glb, apb);

    if (!IS_ERR_OR_NULL(apb)) {
        if (regmap_read(apb, P7885_GATE_APB_STS, &apbStatus) == 0) {
            AUDIO_DEVICE_LOG_INFO("audcp apb gate sts 0x%x (audif %u pdm %u).", apbStatus,
                (apbStatus & P7885_GATE_BIT_AUDIF_EB) ? 1U : 0U,
                (apbStatus & P7885_GATE_BIT_PDM_EB) ? 1U : 0U);
            if ((apbStatus & P7885_GATE_BIT_AUDIF_EB) == 0U) {
                AUDIO_DEVICE_LOG_WARNING("audif gate did not latch, apb sts 0x%x (want 0x%x).",
                    apbStatus, P7885_GATE_BIT_AUDIF_EB);
            }
        } else {
            AUDIO_DEVICE_LOG_WARNING("audcp apb status read failed.");
        }
    } else {
        AUDIO_DEVICE_LOG_WARNING("audcp apb gate window not found, audif left as bootloader set it.");
    }

    /* Read back before trusting the gate: report whether the fifo clock bits
     * really latched. */
    if (regmap_read(glb, P7885_GATE_GLB_STS, &status) != 0) {
        AUDIO_DEVICE_LOG_ERR("agcp glb status read failed, audio registers stay untouched.");
        return HDF_FAILURE;
    }
    if ((status & P7885_GATE_BIT_VBC_EB) == 0U) {
        AUDIO_DEVICE_LOG_ERR("vbc clock gate not latched, glb sts 0x%x (want vbc 0x%x), "
            "audio registers stay untouched.", status, P7885_GATE_BIT_VBC_EB);
        return HDF_FAILURE;
    }
    if ((status & P7885_GATE_BIT_VBC24M_EB) == 0U) {
        /* 24M reference missing: keep going so register diagnostics still run. */
        AUDIO_DEVICE_LOG_WARNING("vbc 24m gate did not latch, glb sts 0x%x (want 0x%x).",
            status, P7885_GATE_BIT_VBC24M_EB);
    }
    if ((status & (P7885_GATE_BIT_AUD_EB | P7885_GATE_BIT_DMA_AP_EB)) !=
        (P7885_GATE_BIT_AUD_EB | P7885_GATE_BIT_DMA_AP_EB)) {
        AUDIO_DEVICE_LOG_ERR("audio gate not latched, glb sts 0x%x, audio registers stay untouched.",
            status);
        return HDF_FAILURE;
    }

    if (regmap_read(glb, P7885_GATE_GLB_AP_STS, &apStatus) != 0) {
        AUDIO_DEVICE_LOG_ERR("agcp ap status read failed, audio registers stay untouched.");
        return HDF_FAILURE;
    }
    if ((apStatus & (P7885_GATE_BIT_VBC_AP_EB | P7885_GATE_BIT_AUD_AP_EB)) !=
        (P7885_GATE_BIT_VBC_AP_EB | P7885_GATE_BIT_AUD_AP_EB)) {
        AUDIO_DEVICE_LOG_ERR("audio ap access not enabled, glb ap sts 0x%x, audio registers stay untouched.",
            apStatus);
        return HDF_FAILURE;
    }

    if ((pmu != NULL) && (pdMask != 0U)) {
        if ((regmap_read(pmu, pdReg, &status) == 0) && ((status & pdMask) != 0U)) {
            AUDIO_DEVICE_LOG_ERR("agdsp power state %u, domain not awake, audio registers stay untouched.",
                (status & pdMask) >> P7885GateShift(pdMask));
            return HDF_FAILURE;
        }
    } else {
        AUDIO_DEVICE_LOG_WARNING("agdsp power status window not found, gate trusted on readback only.");
    }

    g_gateOn = true;
    g_glbRef = glb;
    g_apbRef = IS_ERR_OR_NULL(apb) ? NULL : apb;
    g_pmuRef = pmu;
    g_pdRegRef = pdReg;
    g_pdMaskRef = pdMask;
    g_gateRefsReady = true;
    if (regmap_read(glb, P7885_GATE_GLB_STS, &status) == 0) {
        AUDIO_DEVICE_LOG_INFO("audio clock gate open, glb sts 0x%x ap sts 0x%x.",
            status, apStatus);
    }
    if (pmu != NULL) {
        /* Log the full words: the masked field alone cannot tell a powered down
         * island from a wrong mask. */
        (void)regmap_read(pmu, P7885_GATE_PMU_PD_REG_DEF, &status);
        AUDIO_DEVICE_LOG_INFO("pmu pwr dbg21 0x%x (pd audio 0x%x ceva 0x%x).", status,
            (status >> 8) & 0x1FU, (status >> 16) & 0x1FU);
        (void)regmap_read(pmu, P7885_GATE_PMU_DEEP_SLP_REG_DEF, &status);
        (void)regmap_read(pmu, P7885_GATE_PMU_SLP_STS_REG_DEF, &apStatus);
        AUDIO_DEVICE_LOG_INFO("pmu deep slp mon0 0x%x slp sts0 0x%x.", status, apStatus);
    }
    return HDF_SUCCESS;
}
