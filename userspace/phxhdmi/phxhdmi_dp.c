/*
 * phxhdmi_dp.c — Native USB-C DisplayPort Alt Mode driver for Strix Point (DCN 3.5).
 *
 * Verified live hardware path on Mechrevo XingYao 14 (Radeon 880M, 1002:150E):
 *   usbc0 (UNIPHY_C): phy_id=2, dig_idx=2, pll_id=22, hpd_idx=3,
 *                     DC_GPIO_HPD_Y bit 16, DDC3_MASK (0x5D98) bit 16 (AUX_PAD3_MODE),
 *                     DP_AUX2 (0x5448..0x544E), DIG2/DP2, SYMCLKC, Pipe 1 (OTG1/HUBP1).
 *
 * Safety invariants:
 *  - Every register access goes through phx_safe_rd/wr/rmw whitelist & blacklist checks.
 *  - Never touches DP_AUX3/DIG3/DP3 (usbc1 bit 24 previously reset the APU when touched
 *    while uninitialized/power-gated). usbc1 is monitored read-only via HPD_Y/HPD3_INT_STATUS.
 *  - Never touches DP_AUX2 unless DOMAIN1_PG_STATUS is powered, QUERY_DP_ALT(2) reports
 *    DP Alt Mode enabled, and DDC3_MASK bit 16 (AUX_PAD3_MODE) is 1.
 *  - Teardown always disables HUBP1 FIRST, stops DP2_VID_STREAM_CNTL and polls
 *    DP_VID_STREAM_STATUS==0 before asserting DP_STEER_FIFO_RESET, stops DIG2/OTG1/VTG1/
 *    ODM1/OPP1/DPG1 cleanly, sends DMCUB TX_DISABLE + SET_PIXEL_CLOCK(power_down),
 *    disables SYMCLKC, and NEVER clears DCCG_GATE_DISABLE_CNTL2/5 back to 0.
 *  - Link Training parses DPCD dynamically (RBR/HBR/HBR2/HBR3, 1/2/4 lanes, enhanced
 *    framing, TPS2/TPS3/TPS4, TRAINING_AUX_RD_INTERVAL) with rate/lane fallback and
 *    full cleanup on error.
 *  - Stream MSA timing (P1..P4), sync polarities, and M_vid are computed dynamically
 *    from mode_ptr and the actually negotiated symbol clock.
 */
#include "phxhdmi_common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DP_USBC0_HPD_BIT     16u
#define DP_USBC1_HPD_BIT     24u
#define DP_CRTC_IDX          1u
#define AUX_PAD_MODE_MASK    0x00010000u

typedef struct {
    const char *name;
    const char *dig_name;
    const char *sym_name;
    uint8_t phy_id;
    uint8_t dig_idx;
    uint8_t pll_id;
    uint8_t hpd_idx;
    uint8_t hpd_bit;
    uint32_t dccg2_mask;
    uint32_t dccg5_mask;
    uint32_t symclk_en_val;
    uint32_t reg_symclk_en;
    uint32_t reg_pixclk_resync;
    uint32_t reg_ddc_mask;
    uint32_t reg_hpd_int;
    uint32_t reg_mapper;
    uint32_t reg_aux_ctl;
    uint32_t reg_aux_swc;
    uint32_t reg_aux_arb;
    uint32_t reg_aux_int;
    uint32_t reg_aux_st;
    uint32_t reg_aux_data;
    uint32_t reg_dig_fe_cntl;
    uint32_t reg_dig_fe_clk;
    uint32_t reg_dig_fe_en;
    uint32_t reg_dig_fifo0;
    uint32_t reg_dig_be_clk;
    uint32_t reg_dig_be_cntl;
    uint32_t reg_dig_be_en;
    uint32_t reg_dp_link_cntl;
    uint32_t reg_dp_pix_fmt;
    uint32_t reg_dp_msa_col;
    uint32_t reg_dp_cfg;
    uint32_t reg_dp_vid_strm;
    uint32_t reg_dp_steer;
    uint32_t reg_dp_msa_misc;
    uint32_t reg_dp_vid_tim;
    uint32_t reg_dp_vid_n;
    uint32_t reg_dp_vid_m;
    uint32_t reg_dp_framing;
    uint32_t reg_dp_tp_sel;
    uint32_t reg_dp_scram;
    uint32_t reg_dp_msa_p1;
    uint32_t reg_dp_msa_p2;
    uint32_t reg_dp_msa_p3;
    uint32_t reg_dp_msa_p4;
} DpPortHw;

static const DpPortHw kDpPorts[2] = {
    {
        .name = "usbc0", .dig_name = "DIG2", .sym_name = "SYMCLKC",
        .phy_id = 2u, .dig_idx = 2u, .pll_id = 22u, .hpd_idx = 3u, .hpd_bit = DP_USBC0_HPD_BIT,
        .dccg2_mask = MASK_DCCG_CNTL2_SYMCLKC, .dccg5_mask = MASK_DCCG_CNTL5_SYMCLKC,
        .symclk_en_val = 0x00000211u,
        .reg_symclk_en = REG_SYMCLKC_CLOCK_ENABLE, .reg_pixclk_resync = REG_PHYPLLC_PIXCLK_RESYNC_CNTL,
        .reg_ddc_mask = REG_DC_GPIO_DDC3_MASK, .reg_hpd_int = REG_HPD2_INT_STATUS,
        .reg_mapper = REG_DIG2_STREAM_MAPPER_CONTROL,
        .reg_aux_ctl = REG_DP_AUX2_AUX_CONTROL, .reg_aux_swc = REG_DP_AUX2_SW_CONTROL,
        .reg_aux_arb = REG_DP_AUX2_ARB_CONTROL, .reg_aux_int = REG_DP_AUX2_SW_INT_CTRL,
        .reg_aux_st = REG_DP_AUX2_SW_STATUS, .reg_aux_data = REG_DP_AUX2_SW_DATA,
        .reg_dig_fe_cntl = REG_DIG2_FE_CNTL, .reg_dig_fe_clk = REG_DIG2_FE_CLK_CNTL,
        .reg_dig_fe_en = REG_DIG2_FE_EN_CNTL, .reg_dig_fifo0 = REG_DIG2_FIFO_CTRL0,
        .reg_dig_be_clk = REG_DIG2_BE_CLK_CNTL, .reg_dig_be_cntl = REG_DIG2_BE_CNTL,
        .reg_dig_be_en = REG_DIG2_BE_EN_CNTL,
        .reg_dp_link_cntl = REG_DP2_LINK_CNTL, .reg_dp_pix_fmt = REG_DP2_PIXEL_FORMAT,
        .reg_dp_msa_col = REG_DP2_MSA_COLORIMETRY, .reg_dp_cfg = REG_DP2_CONFIG,
        .reg_dp_vid_strm = REG_DP2_VID_STREAM_CNTL, .reg_dp_steer = REG_DP2_STEER_FIFO,
        .reg_dp_msa_misc = REG_DP2_MSA_MISC, .reg_dp_vid_tim = REG_DP2_VID_TIMING,
        .reg_dp_vid_n = REG_DP2_VID_N, .reg_dp_vid_m = REG_DP2_VID_M,
        .reg_dp_framing = REG_DP2_LINK_FRAMING_CNTL, .reg_dp_tp_sel = REG_DP2_DPHY_TRAINING_PATTERN_SEL,
        .reg_dp_scram = REG_DP2_DPHY_SCRAM_CNTL,
        .reg_dp_msa_p1 = REG_DP2_MSA_TIMING_PARAM1, .reg_dp_msa_p2 = REG_DP2_MSA_TIMING_PARAM2,
        .reg_dp_msa_p3 = REG_DP2_MSA_TIMING_PARAM3, .reg_dp_msa_p4 = REG_DP2_MSA_TIMING_PARAM4,
    },
    {
        .name = "usbc1", .dig_name = "DIG3", .sym_name = "SYMCLKD",
        .phy_id = 3u, .dig_idx = 3u, .pll_id = 23u, .hpd_idx = 4u, .hpd_bit = DP_USBC1_HPD_BIT,
        .dccg2_mask = MASK_DCCG_CNTL2_SYMCLKD, .dccg5_mask = MASK_DCCG_CNTL5_SYMCLKD,
        .symclk_en_val = 0x00000311u,
        .reg_symclk_en = REG_SYMCLKD_CLOCK_ENABLE, .reg_pixclk_resync = REG_PHYPLLD_PIXCLK_RESYNC_CNTL,
        .reg_ddc_mask = REG_DC_GPIO_DDC4_MASK, .reg_hpd_int = REG_HPD3_INT_STATUS,
        .reg_mapper = REG_DIG3_STREAM_MAPPER_CONTROL,
        .reg_aux_ctl = REG_DP_AUX3_AUX_CONTROL, .reg_aux_swc = REG_DP_AUX3_SW_CONTROL,
        .reg_aux_arb = REG_DP_AUX3_ARB_CONTROL, .reg_aux_int = REG_DP_AUX3_SW_INT_CTRL,
        .reg_aux_st = REG_DP_AUX3_SW_STATUS, .reg_aux_data = REG_DP_AUX3_SW_DATA,
        .reg_dig_fe_cntl = REG_DIG3_FE_CNTL, .reg_dig_fe_clk = REG_DIG3_FE_CLK_CNTL,
        .reg_dig_fe_en = REG_DIG3_FE_EN_CNTL, .reg_dig_fifo0 = REG_DIG3_FIFO_CTRL0,
        .reg_dig_be_clk = REG_DIG3_BE_CLK_CNTL, .reg_dig_be_cntl = REG_DIG3_BE_CNTL,
        .reg_dig_be_en = REG_DIG3_BE_EN_CNTL,
        .reg_dp_link_cntl = REG_DP3_LINK_CNTL, .reg_dp_pix_fmt = REG_DP3_PIXEL_FORMAT,
        .reg_dp_msa_col = REG_DP3_MSA_COLORIMETRY, .reg_dp_cfg = REG_DP3_CONFIG,
        .reg_dp_vid_strm = REG_DP3_VID_STREAM_CNTL, .reg_dp_steer = REG_DP3_STEER_FIFO,
        .reg_dp_msa_misc = REG_DP3_MSA_MISC, .reg_dp_vid_tim = REG_DP3_VID_TIMING,
        .reg_dp_vid_n = REG_DP3_VID_N, .reg_dp_vid_m = REG_DP3_VID_M,
        .reg_dp_framing = REG_DP3_LINK_FRAMING_CNTL, .reg_dp_tp_sel = REG_DP3_DPHY_TRAINING_PATTERN_SEL,
        .reg_dp_scram = REG_DP3_DPHY_SCRAM_CNTL,
        .reg_dp_msa_p1 = REG_DP3_MSA_TIMING_PARAM1, .reg_dp_msa_p2 = REG_DP3_MSA_TIMING_PARAM2,
        .reg_dp_msa_p3 = REG_DP3_MSA_TIMING_PARAM3, .reg_dp_msa_p4 = REG_DP3_MSA_TIMING_PARAM4,
    },
};

static const DpPortHw *g_dp_port = &kDpPorts[0];

#define DP_PHY_ID  (g_dp_port->phy_id)
#define DP_DIG_IDX (g_dp_port->dig_idx)
#define DP_PLL_ID  (g_dp_port->pll_id)
#define DP_HPD_IDX (g_dp_port->hpd_idx)
#define AUX_PAD3_MODE_MASK AUX_PAD_MODE_MASK

/* Exact DCN 3.5 masks from dcn_3_5_0_sh_mask.h */
#define DP_AUX_EN_MASK          0x00000001u
#define DP_AUX_RESET_MASK       0x00000010u
#define DP_AUX_RESET_DONE_MASK  0x00000020u

#define DP_VID_STREAM_ENABLE_MASK    0x00000001u
#define DP_VID_STREAM_DIS_DEFER_MASK 0x00000300u
#define DP_VID_STREAM_STATUS_MASK    0x00010000u
#define DP_LINK_TRAINING_COMP_MASK   0x00000010u

#define DMUB_CMD_VBIOS               128u
#define DMUB_SUB_DIGX_ENCODER        0u
#define DMUB_SUB_DIG1_TRANSMITTER    1u
#define DMUB_SUB_SET_PIXEL_CLOCK     2u
#define DMUB_SUB_QUERY_DP_ALT        26u
#define DMUB_HDR_RET_STATUS          (1u << 16)

#define ATOM_ENC_OBJ_INTERNAL_UNIPHY 0x1Eu
#define ATOM_CONN_OBJ_DISPLAYPORT    0x13u
#define ATOM_CRTC_INVALID            0xFFu
#define ATOM_MODE_DP                 0u
#define ATOM_ENC_CMD_STREAM_SETUP    0x0Fu
/* Per drivers/gpu/drm/amd/include/atomfirmware.h enum atom_dig_transmitter_control_action:
 * 0=DISABLE, 1=ENABLE, 4=BL_BRIGHTNESS_CONTROL (NOT VSEMPH!), 11=SETUP_VSEMPH. */
#define ATOM_TX_ACTION_DISABLE       0u
#define ATOM_TX_ACTION_ENABLE        1u
#define ATOM_TX_ACTION_SETUP_VSEMPH  11u

#define DP_AUX_NATIVE_WRITE  0x80u
#define DP_AUX_NATIVE_READ   0x90u
#define DP_AUX_I2C_WRITE_MOT 0x40u
#define DP_AUX_I2C_READ_MOT  0x50u
#define DP_AUX_I2C_READ      0x10u

#define DPCD_LINK_BW_SET     0x00100u
#define DPCD_LANE_COUNT_SET  0x00101u
#define DPCD_TRAINING_PAT    0x00102u
#define DPCD_TRAINING_LANES  0x00103u
#define DPCD_DOWNSPREAD_CTRL 0x00107u
#define DPCD_CODING_SET      0x00108u
#define DPCD_LANE_STATUS     0x00202u
#define DPCD_SET_POWER       0x00600u

#define DP_BW_RBR            0x06u
#define DP_BW_HBR            0x0Au
#define DP_BW_HBR2           0x14u
#define DP_BW_HBR3           0x1Eu

#define DP_MAX_LINK_CANDS    12u
#define DP_EDID_SLAVE_ADDR   0x50u
#define DP_EDID_SEG_ADDR     0x30u
#define DP_MODE_MAX_W        4096u
#define DP_MODE_MAX_H        2400u
/* Cap DP pixel clock at DPREFCLK (600 MHz); modes > 350 MHz (e.g. 4K60 533.28 MHz)
 * automatically use 2-pipe ODM1 combine (HUBP1+HUBP2 -> OPP1+OPP2 -> ODM1 -> OTG1). */
#define DP_MODE_MAX_PCLK_KHZ 600000u
#define DP_ODM2_THRESHOLD_KHZ 350000u

typedef struct {
    uint8_t rev;
    uint8_t max_bw_code;
    uint8_t max_lanes;
    bool enhanced_frame_cap;
    bool tps3_cap;
    bool tps4_cap;
    bool downspread_cap;
    uint32_t aux_rd_interval_us;
} DpSinkCaps;

typedef struct {
    uint8_t phy_id;
    uint8_t is_usb;
    uint8_t is_dp_alt_disable;
    uint8_t is_dp4;
} DpAltInfo;

typedef struct {
    uint8_t bw_code;
    uint8_t lane_count;
    uint32_t symclk_10khz;
    uint32_t link_kbps;
} DpLinkCfg;

static uint32_t dp_bw_to_symclk_10khz(uint8_t bw_code) {
    switch (bw_code) {
    case DP_BW_RBR:  return 16200u;
    case DP_BW_HBR:  return 27000u;
    case DP_BW_HBR2: return 54000u;
    case DP_BW_HBR3: return 81000u;
    default:         return 0u;
    }
}

static const char *dp_bw_name(uint8_t bw_code) {
    switch (bw_code) {
    case DP_BW_RBR:  return "RBR";
    case DP_BW_HBR:  return "HBR";
    case DP_BW_HBR2: return "HBR2";
    case DP_BW_HBR3: return "HBR3";
    default:         return "?";
    }
}

static uint32_t dp_effective_link_kbps(uint8_t bw_code, uint8_t lanes) {
    uint32_t sym_10khz = dp_bw_to_symclk_10khz(bw_code);
    if (sym_10khz == 0u || (lanes != 1u && lanes != 2u && lanes != 4u)) {
        return 0u;
    }
    return sym_10khz * 10u * 8u * (uint32_t)lanes;
}

static uint8_t dp_clamp_max_bw(uint8_t raw_bw) {
    if (raw_bw >= DP_BW_HBR3) return DP_BW_HBR3;
    if (raw_bw >= DP_BW_HBR2) return DP_BW_HBR2;
    if (raw_bw >= DP_BW_HBR)  return DP_BW_HBR;
    if (raw_bw >= DP_BW_RBR)  return DP_BW_RBR;
    return 0u;
}

static void dp_parse_caps(const uint8_t dpcd[16], DpSinkCaps *out_caps) {
    memset(out_caps, 0, sizeof(*out_caps));
    out_caps->rev = dpcd[0];
    out_caps->max_bw_code = dp_clamp_max_bw(dpcd[1]);
    uint8_t raw_lanes = dpcd[2] & 0x1Fu;
    if (raw_lanes >= 4u)      out_caps->max_lanes = 4u;
    else if (raw_lanes >= 2u) out_caps->max_lanes = 2u;
    else if (raw_lanes == 1u) out_caps->max_lanes = 1u;
    else                      out_caps->max_lanes = 0u;
    out_caps->enhanced_frame_cap = (dpcd[2] & 0x80u) != 0u;
    out_caps->tps3_cap = (dpcd[2] & 0x40u) != 0u;
    out_caps->tps4_cap = (dpcd[3] & 0x80u) != 0u;
    out_caps->downspread_cap = (dpcd[3] & 0x01u) != 0u;
    switch (dpcd[0x0Eu] & 0x7Fu) {
    case 1u:  out_caps->aux_rd_interval_us = 4000u;  break;
    case 2u:  out_caps->aux_rd_interval_us = 8000u;  break;
    case 3u:  out_caps->aux_rd_interval_us = 12000u; break;
    case 4u:  out_caps->aux_rd_interval_us = 16000u; break;
    default:  out_caps->aux_rd_interval_us = 0u;     break;
    }
}

static uint32_t dp_max_link_kbps(const DpSinkCaps *caps, const DpAltInfo *alt) {
    uint8_t max_lanes = caps->max_lanes;
    if (alt && alt->is_usb && !alt->is_dp4 && max_lanes > 2u) {
        max_lanes = 2u;
    }
    return dp_effective_link_kbps(caps->max_bw_code, max_lanes);
}

static size_t dp_build_link_candidates(const DpSinkCaps *caps, const DpAltInfo *alt,
                                       uint32_t pixclk_khz, DpLinkCfg out_cands[DP_MAX_LINK_CANDS]) {
    if (!caps || caps->max_bw_code == 0u || caps->max_lanes == 0u || pixclk_khz == 0u) {
        return 0u;
    }
    uint8_t max_lanes = caps->max_lanes;
    if (alt && alt->is_usb && !alt->is_dp4 && max_lanes > 2u) {
        max_lanes = 2u;
    }
    uint64_t req_kbps = (uint64_t)pixclk_khz * 24ull; /* 8bpc RGB */

    /* Prefer max available lanes and proven HBR/HBR2 before RBR/HBR3 for cable margin. */
    static const uint8_t kLaneOrder[3] = {4u, 2u, 1u};
    static const uint8_t kRateOrder[4] = {DP_BW_HBR, DP_BW_HBR2, DP_BW_RBR, DP_BW_HBR3};
    const char *force_hbr2_env = getenv("PHX_DP_FORCE_HBR2");
    bool force_hbr2 = (force_hbr2_env && strcmp(force_hbr2_env, "1") == 0);
    size_t count = 0u;
    for (size_t li = 0u; li < 3u; li++) {
        uint8_t lanes = kLaneOrder[li];
        if (lanes > max_lanes) continue;
        for (size_t ri = 0u; ri < 4u; ri++) {
            uint8_t bw = kRateOrder[ri];
            if (force_hbr2 && bw < DP_BW_HBR2) continue;
            if (bw > caps->max_bw_code) continue;
            uint32_t eff = dp_effective_link_kbps(bw, lanes);
            if ((uint64_t)eff >= req_kbps && count < DP_MAX_LINK_CANDS) {
                out_cands[count].bw_code = bw;
                out_cands[count].lane_count = lanes;
                out_cands[count].symclk_10khz = dp_bw_to_symclk_10khz(bw);
                out_cands[count].link_kbps = eff;
                count++;
            }
        }
    }
    return count;
}

static bool dp_mode_fits_pipe1(const HdmiMode *mode_ptr) {
    if (!mode_ptr) return false;
    if (mode_ptr->h_active < 640u || mode_ptr->h_active > DP_MODE_MAX_W ||
        mode_ptr->v_active < 480u || mode_ptr->v_active > DP_MODE_MAX_H) {
        return false;
    }
    if (mode_ptr->h_total <= mode_ptr->h_active + mode_ptr->h_fp ||
        mode_ptr->v_total <= mode_ptr->v_active + mode_ptr->v_fp) {
        return false;
    }
    uint32_t max_pclk = DP_MODE_MAX_PCLK_KHZ;
    const char *pclk_env = getenv("PHX_DP_MAX_PCLK_KHZ");
    if (pclk_env && pclk_env[0] != '\0') {
        uint32_t v = (uint32_t)strtoul(pclk_env, NULL, 10);
        if (v >= 50000u && v <= 600000u) max_pclk = v;
    }
    if (mode_ptr->h_sync == 0u || mode_ptr->v_sync == 0u ||
        mode_ptr->pixclk_khz == 0u || mode_ptr->pixclk_khz > max_pclk) {
        return false;
    }
    uint32_t pitch_px = (mode_ptr->h_active + 63u) & ~63u;
    uint64_t frame_bytes = (uint64_t)pitch_px * 4ull * (uint64_t)mode_ptr->v_active;
    return frame_bytes <= (uint64_t)VRAM_HDMI_SLOT_BYTES;
}

static bool dp_hubp1_active(const HwOps *ops_ptr) {
    uint32_t clk_val = phx_safe_rd(ops_ptr, REG_HUBP1_HUBP_CLK_CNTL);
    uint32_t det1_val = phx_safe_rd(ops_ptr, REG_DCHUBBUB_DET1_CTRL);
    if (clk_val != 0xFFFFFFFFu && (clk_val & 1u) != 0u) return true;
    if (det1_val != 0xFFFFFFFFu && (det1_val & 0x1F1Fu) != 0u) return true;
    return false;
}

static bool dp_domain1_powered(const HwOps *ops_ptr) {
    uint32_t dom1_pg = phx_safe_rd(ops_ptr, REG_DOMAIN1_PG_STATUS);
    return (dom1_pg != 0xFFFFFFFFu) && ((dom1_pg & 0xC0000000u) == 0u);
}

/* Never read/write DIG2 (0x579B..0x57C5), DP2 (0x5826..0x586D), or DIG2_STREAM_MAPPER
 * unless DOMAIN1 is powered AND SYMCLKC + DCCG gate-disable bits are enabled.
 * Reading unclocked DIG2/DP2 registers on DCN 3.5 resets the APU instantly. */
static bool dp_symclkc_is_ungated(const HwOps *ops_ptr) {
    if (!ops_ptr || !dp_domain1_powered(ops_ptr)) return false;
    uint32_t g2 = phx_safe_rd(ops_ptr, REG_DCCG_GATE_DISABLE_CNTL2);
    uint32_t g5 = phx_safe_rd(ops_ptr, REG_DCCG_GATE_DISABLE_CNTL5);
    uint32_t sym = phx_safe_rd(ops_ptr, g_dp_port->reg_symclk_en);
    if (g2 == 0xFFFFFFFFu || g5 == 0xFFFFFFFFu || sym == 0xFFFFFFFFu) return false;
    return ((g2 & g_dp_port->dccg2_mask) == g_dp_port->dccg2_mask) &&
           ((g5 & g_dp_port->dccg5_mask) == g_dp_port->dccg5_mask) &&
           ((sym & 0x11u) != 0u);
}

static int dp_enable_symclkc_gates(const HwOps *ops_ptr) {
    /* Ungate SYMCLKC (BE + FE + root gates) per dcn35_dccg.c before any DIG2/DP2 access. */
    if (phx_safe_rmw(ops_ptr, REG_DCCG_GATE_DISABLE_CNTL2,
                     g_dp_port->dccg2_mask, g_dp_port->dccg2_mask) != 0) return -30;
    if (phx_safe_rmw(ops_ptr, REG_DCCG_GATE_DISABLE_CNTL5,
                     g_dp_port->dccg5_mask, g_dp_port->dccg5_mask) != 0) return -30;
    if (phx_safe_rmw(ops_ptr, g_dp_port->reg_symclk_en, 0x000007F1u, g_dp_port->symclk_en_val) != 0) return -30;
    return 0;
}

static int dp_dmub_send(HwOps *ops_ptr, const char *label_str, uint8_t cmd_buf[64],
                        uint32_t timeout_ms, bool read_back) {
    if (!ops_ptr->allow_pipe_write) {
        fprintf(stderr, "phxhdmi_dp: SAFETY BLOCK dmub %s without allow_pipe_write\n", label_str);
        return -99;
    }
    uint32_t cntl_val = phx_safe_rd(ops_ptr, REG_DMCUB_CNTL);
    uint32_t s0_val = phx_safe_rd(ops_ptr, REG_DMCUB_SCRATCH0);
    if (cntl_val == 0xFFFFFFFFu || s0_val == 0xFFFFFFFFu ||
        (cntl_val & 0x00010000u) == 0u || (s0_val & 2u) == 0u) {
        fprintf(stderr, "phxhdmi_dp: DMCUB not ready (CNTL=0x%08x S0=0x%08x)\n", cntl_val, s0_val);
        return -1;
    }
    uint32_t in_base = phx_safe_rd(ops_ptr, REG_DMCUB_INBOX1_BASE);
    uint32_t in_size = phx_safe_rd(ops_ptr, REG_DMCUB_INBOX1_SIZE);
    uint32_t wptr_val = phx_safe_rd(ops_ptr, REG_DMCUB_INBOX1_WPTR);
    uint32_t rptr_val = phx_safe_rd(ops_ptr, REG_DMCUB_INBOX1_RPTR);
    uint32_t r4_lo = phx_safe_rd(ops_ptr, REG_DMCUB_R4_OFF);
    uint32_t r4_hi = phx_safe_rd(ops_ptr, REG_DMCUB_R4_OFF_HI);
    if (in_size < 256u || in_size > 65536u || (in_size % 64u) != 0u ||
        wptr_val >= in_size || rptr_val >= in_size || (wptr_val % 64u) != 0u ||
        in_base < 0x80000000u) {
        fprintf(stderr, "phxhdmi_dp: DMCUB bad ring base=0x%08x size=0x%x w=0x%x r=0x%x\n",
                in_base, in_size, wptr_val, rptr_val);
        return -3;
    }
    uint64_t r4_mc = ((uint64_t)r4_hi << 32) | (uint64_t)r4_lo;
    if (r4_mc < ops_ptr->fb_mc_base) {
        fprintf(stderr, "phxhdmi_dp: DMCUB bad r4_mc=0x%llx\n", (unsigned long long)r4_mc);
        return -4;
    }
    uint64_t ring_off = (r4_mc - ops_ptr->fb_mc_base) + (uint64_t)(in_base - 0x80000000u);
    if (ring_off + in_size > ops_ptr->fb_size) {
        fprintf(stderr, "phxhdmi_dp: DMCUB ring out of carveout off=0x%llx\n",
                (unsigned long long)ring_off);
        return -5;
    }
    if (!phx_wait_mask_eq(ops_ptr, REG_DMCUB_INBOX1_RPTR, 0xFFFFFFFFu, wptr_val, 100u, 1000u)) {
        fprintf(stderr, "phxhdmi_dp: DMCUB busy before %s\n", label_str);
        return -6;
    }
    uint64_t slot_off = ring_off + wptr_val;
    for (uint32_t i = 0u; i < 16u; i++) {
        if (ops_ptr->vram_wr(ops_ptr->ctx_ptr, slot_off + i * 4u,
                             phx_get_le32(cmd_buf + i * 4u)) != 0) {
            return -7;
        }
    }
    for (uint32_t i = 0u; i < 16u; i++) {
        uint32_t want = phx_get_le32(cmd_buf + i * 4u);
        uint32_t got = ops_ptr->vram_rd(ops_ptr->ctx_ptr, slot_off + i * 4u);
        if (got != want) {
            fprintf(stderr, "phxhdmi_dp: DMCUB VRAM flush mismatch on %s word %u\n", label_str, i);
            return -8;
        }
    }
    uint32_t next_wptr = (wptr_val + 64u) % in_size;
    if (phx_safe_wr(ops_ptr, REG_DMCUB_INBOX1_WPTR, next_wptr) != 0) {
        return -9;
    }
    uint32_t max_tries = ((timeout_ms > 0u) ? timeout_ms : 200u) * 10u;
    if (!phx_wait_mask_eq(ops_ptr, REG_DMCUB_INBOX1_RPTR, 0xFFFFFFFFu, next_wptr, 100u, max_tries)) {
        fprintf(stderr, "phxhdmi_dp: DMCUB %s timeout\n", label_str);
        return -10;
    }
    if (read_back) {
        for (uint32_t i = 0u; i < 16u; i++) {
            uint32_t w = ops_ptr->vram_rd(ops_ptr->ctx_ptr, slot_off + i * 4u);
            phx_put_le32(cmd_buf + i * 4u, w);
        }
    }
    return 0;
}

static void dp_build_tx_cmd(uint8_t cmd_buf[64], uint8_t action, uint8_t mode_or_laneset,
                            uint8_t lanes, uint32_t symclk_10khz) {
    memset(cmd_buf, 0, 64u);
    phx_put_le32(cmd_buf, (uint32_t)DMUB_CMD_VBIOS |
                              ((uint32_t)DMUB_SUB_DIG1_TRANSMITTER << 8) |
                              (60u << 24));
    cmd_buf[4] = DP_PHY_ID;
    cmd_buf[5] = action;
    cmd_buf[6] = mode_or_laneset;
    cmd_buf[7] = lanes;
    phx_put_le32(cmd_buf + 8u, symclk_10khz);
    cmd_buf[12] = DP_HPD_IDX;
    cmd_buf[13] = (action == ATOM_TX_ACTION_DISABLE) ? 0u : (uint8_t)(1u << DP_DIG_IDX);
    cmd_buf[14] = ATOM_CONN_OBJ_DISPLAYPORT;
    cmd_buf[15] = 0u;
}

static void dp_build_enc_cmd(uint8_t cmd_buf[64], uint8_t lanes, uint32_t pixclk_khz) {
    memset(cmd_buf, 0, 64u);
    phx_put_le32(cmd_buf, (uint32_t)DMUB_CMD_VBIOS |
                              ((uint32_t)DMUB_SUB_DIGX_ENCODER << 8) |
                              (12u << 24));
    cmd_buf[4] = DP_DIG_IDX;
    cmd_buf[5] = ATOM_ENC_CMD_STREAM_SETUP;
    cmd_buf[6] = ATOM_MODE_DP;
    cmd_buf[7] = lanes;
    phx_put_le32(cmd_buf + 8u, pixclk_khz / 10u);
    cmd_buf[12] = 0u;
    cmd_buf[13] = 0u;
}

static int dp_query_dp_alt(HwOps *ops_ptr, DpAltInfo *out_alt) {
    memset(out_alt, 0, sizeof(*out_alt));
    if (!ops_ptr->allow_pipe_write) {
        /* Read-only caller (e.g. edid command): cannot submit DMCUB query safely. */
        out_alt->phy_id = DP_PHY_ID;
        out_alt->is_usb = 1u;
        out_alt->is_dp_alt_disable = 0u;
        out_alt->is_dp4 = 1u;
        return 1;
    }
    uint8_t cmd[64];
    memset(cmd, 0, sizeof(cmd));
    phx_put_le32(cmd, (uint32_t)DMUB_CMD_VBIOS |
                          ((uint32_t)DMUB_SUB_QUERY_DP_ALT << 8) |
                          DMUB_HDR_RET_STATUS |
                          (4u << 24));
    cmd[4] = DP_PHY_ID;
    int rc = dp_dmub_send(ops_ptr, "QUERY_DP_ALT2", cmd, 200u, true);
    if (rc != 0) return rc;
    out_alt->phy_id = cmd[4];
    out_alt->is_usb = cmd[5];
    out_alt->is_dp_alt_disable = cmd[6];
    out_alt->is_dp4 = cmd[7];
    return 0;
}

static bool dp_aux2_safe_to_access(HwOps *ops_ptr, DpAltInfo *out_alt) {
    if (!dp_domain1_powered(ops_ptr)) {
        fprintf(stderr, "phxhdmi_dp: DOMAIN1 power-gated; refusing DP_AUX2\n");
        return false;
    }
    if (out_alt) {
        int alt_rc = dp_query_dp_alt(ops_ptr, out_alt);
        if (alt_rc == 0 && out_alt->is_usb != 0u && out_alt->is_dp_alt_disable != 0u) {
            fprintf(stderr, "phxhdmi_dp: QUERY_DP_ALT(2) disabled (is_usb=%u dis=%u dp4=%u)\n",
                    out_alt->is_usb, out_alt->is_dp_alt_disable, out_alt->is_dp4);
            return false;
        }
        if (alt_rc < 0) {
            fprintf(stderr, "phxhdmi_dp: QUERY_DP_ALT(2) failed rc=%d\n", alt_rc);
            return false;
        }
    }
    uint32_t ddc3_mask = phx_safe_rd(ops_ptr, g_dp_port->reg_ddc_mask);
    if (ddc3_mask == 0xFFFFFFFFu) {
        fprintf(stderr, "phxhdmi_dp: DDC3_MASK unreadable; refusing DP_AUX2\n");
        return false;
    }
    if ((ddc3_mask & AUX_PAD3_MODE_MASK) == 0u) {
        /* Per AMD DC hw_ddc.c (GPIO_DDC_CONFIG_TYPE_MODE_AUX), the driver itself sets
         * AUX_PAD3_MODE=1 in DC_GPIO_DDC3_MASK when booting with usbc0 unplugged. */
        if (!ops_ptr->allow_pipe_write) {
            fprintf(stderr, "phxhdmi_dp: DDC3_MASK=0x%08x not in AUX pad mode (ro); refusing DP_AUX2\n",
                    ddc3_mask);
            return false;
        }
        if (phx_safe_rmw(ops_ptr, g_dp_port->reg_ddc_mask,
                         AUX_PAD3_MODE_MASK, AUX_PAD3_MODE_MASK) != 0) {
            fprintf(stderr, "phxhdmi_dp: failed to enable AUX_PAD3_MODE on DDC3_MASK=0x%08x\n",
                    ddc3_mask);
            return false;
        }
        ops_ptr->delay_us(ops_ptr->ctx_ptr, 2000u);
        uint32_t ddc3_after = phx_safe_rd(ops_ptr, g_dp_port->reg_ddc_mask);
        if (ddc3_after == 0xFFFFFFFFu || (ddc3_after & AUX_PAD3_MODE_MASK) == 0u) {
            fprintf(stderr, "phxhdmi_dp: AUX_PAD3_MODE did not latch (0x%08x->0x%08x)\n",
                    ddc3_mask, ddc3_after);
            return false;
        }
        printf("phxhdmi_dp: enabled AUX_PAD3_MODE (DDC3_MASK 0x%08x->0x%08x)\n",
               ddc3_mask, ddc3_after);
    }
    return true;
}

static int dp_aux2_xfer(const HwOps *ops_ptr, uint8_t req_cmd, uint32_t addr,
                        const uint8_t *wdata, uint8_t len, uint8_t *rdata) {
    if (!ops_ptr || len > 16u) return -1;
    if (!dp_domain1_powered(ops_ptr)) return -4;

    uint32_t arb = phx_safe_rd(ops_ptr, g_dp_port->reg_aux_arb);
    if (arb == 0xFFFFFFFFu || (arb & 0x0Cu) == 0x08u) {
        return -5; /* DMCU owns AUX */
    }

    uint32_t ctl = phx_safe_rd(ops_ptr, g_dp_port->reg_aux_ctl);
    if (ctl == 0xFFFFFFFFu) return -5;
    if ((ctl & DP_AUX_EN_MASK) == 0u) {
        uint32_t v = ctl | DP_AUX_EN_MASK | DP_AUX_RESET_MASK;
        if (phx_safe_wr(ops_ptr, g_dp_port->reg_aux_ctl, v) != 0) return -5;
        (void)phx_wait_mask_eq(ops_ptr, g_dp_port->reg_aux_ctl,
                               DP_AUX_RESET_DONE_MASK, DP_AUX_RESET_DONE_MASK, 1u, 15u);
        v = (ctl | DP_AUX_EN_MASK) & ~DP_AUX_RESET_MASK;
        if (phx_safe_wr(ops_ptr, g_dp_port->reg_aux_ctl, v) != 0) return -5;
        (void)phx_wait_mask_eq(ops_ptr, g_dp_port->reg_aux_ctl,
                               DP_AUX_RESET_DONE_MASK, 0u, 1u, 15u);
    }

    if (phx_safe_wr(ops_ptr, g_dp_port->reg_aux_arb, 0x00010000u) != 0) return -6;
    bool arb_ok = phx_wait_mask_eq(ops_ptr, g_dp_port->reg_aux_arb, 0x0Cu, 0x04u, 25u, 400u);
    if (!arb_ok) {
        (void)phx_safe_wr(ops_ptr, g_dp_port->reg_aux_arb, 0x00020000u);
        return -6;
    }

    uint32_t ictrl = phx_safe_rd(ops_ptr, g_dp_port->reg_aux_int);
    (void)phx_safe_wr(ops_ptr, g_dp_port->reg_aux_int, ictrl | 0x2u);
    (void)phx_safe_wr(ops_ptr, g_dp_port->reg_aux_swc, 0u);

    bool is_read = (req_cmd & 0x10u) != 0u;
    bool bare = (len == 0u);
    uint32_t tx_bytes = bare ? 3u : (is_read ? 4u : (uint32_t)(len + 4u));
    (void)phx_safe_wr(ops_ptr, g_dp_port->reg_aux_swc, tx_bytes << 16);
    uint32_t b0 = (uint32_t)(req_cmd | ((addr >> 16) & 0x0Fu));
    (void)phx_safe_wr(ops_ptr, g_dp_port->reg_aux_data, 0x80000000u | (b0 << 8));
    (void)phx_safe_wr(ops_ptr, g_dp_port->reg_aux_data, addr & 0xFF00u);
    (void)phx_safe_wr(ops_ptr, g_dp_port->reg_aux_data, (addr & 0xFFu) << 8);
    if (!bare) {
        (void)phx_safe_wr(ops_ptr, g_dp_port->reg_aux_data, ((uint32_t)(len - 1u) & 0xFFu) << 8);
        if (!is_read && wdata) {
            for (uint8_t i = 0u; i < len; i++) {
                (void)phx_safe_wr(ops_ptr, g_dp_port->reg_aux_data, ((uint32_t)wdata[i]) << 8);
            }
        }
    }
    (void)phx_safe_wr(ops_ptr, g_dp_port->reg_aux_swc, (tx_bytes << 16) | 0x1u);

    uint32_t status = 0u;
    bool done = false;
    for (int i = 0; i < 400; i++) {
        status = phx_safe_rd(ops_ptr, g_dp_port->reg_aux_st);
        if (status != 0xFFFFFFFFu && (status & 0x1u) != 0u) {
            done = true;
            break;
        }
        ops_ptr->delay_us(ops_ptr->ctx_ptr, 25u);
    }

    int ret = -7;
    uint32_t rbytes = (status >> 24) & 0x1Fu;
    if (done && (status & 0xDE5580u) == 0u && rbytes >= 1u) {
        uint8_t rbuf[32];
        memset(rbuf, 0, sizeof(rbuf));
        (void)phx_safe_wr(ops_ptr, g_dp_port->reg_aux_data, 0x80000001u);
        for (uint32_t i = 0u; i <= rbytes; i++) {
            uint32_t w = phx_safe_rd(ops_ptr, g_dp_port->reg_aux_data);
            uint32_t idx = (w >> 16) & 0x1Fu;
            if (idx < rbytes) {
                rbuf[idx] = (uint8_t)((w >> 8) & 0xFFu);
            }
        }
        ret = (int)(rbuf[0] & 0x30u);
        if (ret == 0 && is_read && len > 0u) {
            if (rbytes < (uint32_t)len + 1u) {
                ret = -8; /* short reply */
            } else if (rdata) {
                memcpy(rdata, &rbuf[1], len);
            }
        }
    } else {
        (void)phx_safe_wr(ops_ptr, g_dp_port->reg_aux_data, 0x80000001u);
        (void)phx_safe_wr(ops_ptr, g_dp_port->reg_aux_swc, 0u);
    }
    (void)phx_safe_wr(ops_ptr, g_dp_port->reg_aux_int, ictrl | 0x2u);
    (void)phx_safe_wr(ops_ptr, g_dp_port->reg_aux_arb, 0x00020000u);
    return ret;
}

static int dp_aux2_retry(const HwOps *ops_ptr, uint8_t cmd, uint32_t addr,
                         const uint8_t *wdata, uint8_t len, uint8_t *rdata) {
    int rc = -1;
    for (int tries = 0; tries < 6; tries++) {
        rc = dp_aux2_xfer(ops_ptr, cmd, addr, wdata, len, rdata);
        if (rc == 0) return 0;
        if (rc != 0x20 && rc != -7 && rc != -8) break;
        ops_ptr->delay_us(ops_ptr->ctx_ptr,
                          (rc == 0x20) ? 500u : (uint32_t)(5000u * (uint32_t)(tries + 1)));
    }
    return rc;
}

static int dp_dpcd_read(const HwOps *ops_ptr, uint32_t addr, uint8_t *buf, uint8_t len) {
    int rc = dp_aux2_retry(ops_ptr, DP_AUX_NATIVE_READ, addr, NULL, len, buf);
    if (rc == 0 || len <= 4u) return rc;
    for (uint8_t off = 0u; off < len; off = (uint8_t)(off + 4u)) {
        uint8_t chunk = (uint8_t)((len - off < 4u) ? (len - off) : 4u);
        rc = dp_aux2_retry(ops_ptr, DP_AUX_NATIVE_READ, addr + off, NULL, chunk, buf + off);
        if (rc != 0) return rc;
    }
    return 0;
}

static int dp_dpcd_write(const HwOps *ops_ptr, uint32_t addr, const uint8_t *buf, uint8_t len) {
    return dp_aux2_retry(ops_ptr, DP_AUX_NATIVE_WRITE, addr, buf, len, NULL);
}

static uint32_t dp_parse_cta_eeodb(const uint8_t *cta_blk) {
    if (!cta_blk || cta_blk[0] != 0x02u) return 0u;
    uint8_t dtd_off = cta_blk[2];
    uint32_t cur = 4u;
    while (cur < dtd_off && cur < 127u) {
        uint8_t hdr = cta_blk[cur];
        uint8_t tag = (hdr >> 5) & 0x7u;
        uint8_t len = hdr & 0x1Fu;
        if (cur + 1u + len > dtd_off) break;
        if (tag == 7u && len >= 2u && cta_blk[cur + 1u] == 0x78u) {
            return (uint32_t)cta_blk[cur + 2u];
        }
        cur += 1u + len;
    }
    return 0u;
}

static void dp_i2c_send_stop(const HwOps *ops_ptr) {
    (void)dp_aux2_xfer(ops_ptr, DP_AUX_I2C_READ, DP_EDID_SLAVE_ADDR, NULL, 0u, NULL);
}

static int dp_read_edid_block(const HwOps *ops_ptr, uint32_t blk_idx, uint8_t out_blk[128]) {
    uint8_t seg = (uint8_t)(blk_idx / 2u);
    uint8_t off = (uint8_t)((blk_idx & 1u) * 128u);
    int rc = 0;
    if (seg > 0u) {
        rc = dp_aux2_retry(ops_ptr, DP_AUX_I2C_WRITE_MOT, DP_EDID_SEG_ADDR, &seg, 1u, NULL);
        if (rc != 0) {
            dp_i2c_send_stop(ops_ptr);
            return rc;
        }
    }
    rc = dp_aux2_retry(ops_ptr, DP_AUX_I2C_WRITE_MOT, DP_EDID_SLAVE_ADDR, &off, 1u, NULL);
    if (rc != 0) {
        dp_i2c_send_stop(ops_ptr);
        return rc;
    }
    for (uint32_t pos = 0u; pos < 128u; pos += 16u) {
        uint8_t cmd = (pos + 16u < 128u) ? DP_AUX_I2C_READ_MOT : DP_AUX_I2C_READ;
        rc = dp_aux2_retry(ops_ptr, cmd, DP_EDID_SLAVE_ADDR, NULL, 16u, out_blk + pos);
        if (rc != 0) {
            dp_i2c_send_stop(ops_ptr);
            return rc;
        }
    }
    return 0;
}

static int dp_read_full_edid(const HwOps *ops_ptr, uint8_t out_raw[EDID_MAX_BYTES],
                             uint32_t *out_len) {
    memset(out_raw, 0, EDID_MAX_BYTES);
    *out_len = 0u;
    int rc = -1;
    for (int tries = 0; tries < 3; tries++) {
        rc = dp_read_edid_block(ops_ptr, 0u, out_raw);
        if (rc == 0 && phx_edid_checksum_ok(out_raw)) break;
        ops_ptr->delay_us(ops_ptr->ctx_ptr, 20000u);
    }
    if (rc != 0 || !phx_edid_checksum_ok(out_raw)) {
        return (rc != 0) ? rc : -9;
    }
    *out_len = 128u;
    uint32_t ext_blocks = (uint32_t)out_raw[126];
    if (ext_blocks == 0u) return 0;

    if (dp_read_edid_block(ops_ptr, 1u, out_raw + 128u) == 0 &&
        phx_edid_checksum_ok(out_raw + 128u)) {
        *out_len = 256u;
        uint32_t eeodb = dp_parse_cta_eeodb(out_raw + 128u);
        if (eeodb > ext_blocks) ext_blocks = eeodb;
        uint32_t want_blocks = ext_blocks + 1u;
        uint32_t max_blocks = EDID_MAX_BYTES / 128u;
        if (want_blocks > max_blocks) want_blocks = max_blocks;
        for (uint32_t blk = 2u; blk < want_blocks; blk++) {
            uint8_t *dst = out_raw + (blk * 128u);
            if (dp_read_edid_block(ops_ptr, blk, dst) == 0 && phx_edid_checksum_ok(dst)) {
                *out_len = (blk + 1u) * 128u;
            } else {
                memset(dst, 0, 128u);
                break;
            }
        }
    }
    return 0;
}

static bool dp_lanes_cr_ok(const uint8_t st[6], uint8_t lanes) {
    for (uint8_t i = 0u; i < lanes; i++) {
        uint8_t nib = (st[i / 2u] >> ((i & 1u) * 4u)) & 0x0Fu;
        if ((nib & 0x01u) == 0u) return false;
    }
    return true;
}

static bool dp_lanes_eq_ok(const uint8_t st[6], uint8_t lanes) {
    for (uint8_t i = 0u; i < lanes; i++) {
        uint8_t nib = (st[i / 2u] >> ((i & 1u) * 4u)) & 0x0Fu;
        if ((nib & 0x07u) != 0x07u) return false;
    }
    return (st[2] & 0x01u) != 0u;
}

static void dp_apply_adjust(const uint8_t adj[2], uint8_t lanes, uint8_t set[4]) {
    for (uint8_t i = 0u; i < lanes; i++) {
        uint8_t nib = (adj[i / 2u] >> ((i & 1u) * 4u)) & 0x0Fu;
        uint8_t vs = nib & 0x03u;
        uint8_t pe = (nib >> 2u) & 0x03u;
        uint8_t v = (uint8_t)(vs | (pe << 3u));
        if (vs == 3u) v |= 0x04u;
        if (pe == 3u) v |= 0x20u;
        set[i] = v;
    }
}

static void dp_set_hw_pattern(const HwOps *ops_ptr, uint32_t idx) {
    (void)phx_safe_wr(ops_ptr, g_dp_port->reg_dp_tp_sel, idx);
    (void)phx_safe_rmw(ops_ptr, g_dp_port->reg_dp_link_cntl, DP_LINK_TRAINING_COMP_MASK, 0u);
}

static void dp_set_hw_training_complete(const HwOps *ops_ptr, bool done) {
    (void)phx_safe_rmw(ops_ptr, g_dp_port->reg_dp_link_cntl, DP_LINK_TRAINING_COMP_MASK,
                       done ? DP_LINK_TRAINING_COMP_MASK : 0u);
}

static void dp_abort_tx(HwOps *ops_ptr, bool send_tp_off) {
    if (send_tp_off) {
        uint8_t tp_off = 0u;
        (void)dp_dpcd_write(ops_ptr, DPCD_TRAINING_PAT, &tp_off, 1u);
    }
    if (dp_symclkc_is_ungated(ops_ptr)) {
        dp_set_hw_training_complete(ops_ptr, false);
    }
    uint8_t tx_off[64];
    dp_build_tx_cmd(tx_off, ATOM_TX_ACTION_DISABLE, ATOM_MODE_DP, 0u, 0u);
    (void)dp_dmub_send(ops_ptr, "DP_TX_DISABLE_ABORT", tx_off, 500u, false);
    ops_ptr->delay_us(ops_ptr->ctx_ptr, 5000u);
}

static int dp_train_single_cfg(HwOps *ops_ptr, const DpSinkCaps *caps, const DpLinkCfg *cfg) {
    uint8_t pwr = 0x01u;
    int rc = dp_dpcd_write(ops_ptr, DPCD_SET_POWER, &pwr, 1u);
    if (rc != 0) return rc;

    uint8_t tx_cmd[64];
    dp_build_tx_cmd(tx_cmd, ATOM_TX_ACTION_ENABLE, ATOM_MODE_DP,
                    cfg->lane_count, cfg->symclk_10khz);
    if (dp_dmub_send(ops_ptr, "DP_TX_ENABLE", tx_cmd, 500u, false) != 0) {
        return -20;
    }

    if (dp_enable_symclkc_gates(ops_ptr) != 0) {
        dp_abort_tx(ops_ptr, false);
        return -20;
    }
    (void)phx_safe_rmw(ops_ptr, g_dp_port->reg_dp_cfg, 0x3u, (uint32_t)(cfg->lane_count - 1u));
    ops_ptr->delay_us(ops_ptr->ctx_ptr, 1000u);

    /* Per AMD DC dpcd_set_link_settings(): program DOWNSPREAD_CTRL (0x107) and ANSI 8b/10b (0x108). */
    uint8_t ds_coding[2] = {
        caps->downspread_cap ? 0x10u : 0x00u,
        0x01u, /* ANSI 8b/10b */
    };
    (void)dp_dpcd_write(ops_ptr, DPCD_DOWNSPREAD_CTRL, ds_coding, 2u);

    uint8_t link_cfg[2] = {
        cfg->bw_code,
        (uint8_t)(cfg->lane_count | (caps->enhanced_frame_cap ? 0x80u : 0x00u)),
    };
    if (dp_dpcd_write(ops_ptr, DPCD_LINK_BW_SET, link_cfg, 2u) != 0) {
        dp_abort_tx(ops_ptr, false);
        return -21;
    }

    /* CR: TPS1 */
    dp_set_hw_pattern(ops_ptr, 0u);
    uint8_t tp1 = 0x21u; /* TPS1 | scrambling disable */
    if (dp_dpcd_write(ops_ptr, DPCD_TRAINING_PAT, &tp1, 1u) != 0) {
        dp_abort_tx(ops_ptr, true);
        return -22;
    }

    uint32_t cr_delay = (caps->aux_rd_interval_us > 100u) ? caps->aux_rd_interval_us : 100u;
    uint32_t eq_delay = (caps->aux_rd_interval_us > 400u) ? caps->aux_rd_interval_us : 400u;
    uint8_t set[4] = {0u, 0u, 0u, 0u};
    uint8_t last_st[6] = {0u};
    bool cr_ok = false;
    uint8_t prev_vs = 0xFFu;
    int same_vs_tries = 0;

    const char *vs_env = getenv("PHX_DP_VSEMPH_ACT");
    uint8_t vs_act = (vs_env && strcmp(vs_env, "4") == 0) ? 4u : ATOM_TX_ACTION_SETUP_VSEMPH;
    uint8_t vs_val_mask = (vs_act == 4u) ? 0xFFu : 0x1Bu;
    for (int iter = 0; iter < 10; iter++) {
        uint8_t vs_cmd[64];
        /* atomfirmware.h dplaneset uses bits[1:0]=VS and bits[4:3]=PE (mask 0x1B, without DPCD MAX_REACHED bits 2/5). */
        dp_build_tx_cmd(vs_cmd, vs_act, (uint8_t)(set[0] & vs_val_mask),
                        cfg->lane_count, cfg->symclk_10khz);
        if (dp_dmub_send(ops_ptr, "DP_VSEMPH_CR", vs_cmd, 200u, false) != 0) {
            dp_abort_tx(ops_ptr, true);
            return -23;
        }
        if (dp_dpcd_write(ops_ptr, DPCD_TRAINING_LANES, set, cfg->lane_count) != 0) {
            dp_abort_tx(ops_ptr, true);
            return -24;
        }
        ops_ptr->delay_us(ops_ptr->ctx_ptr, cr_delay);
        uint8_t st[6] = {0};
        if (dp_dpcd_read(ops_ptr, DPCD_LANE_STATUS, st, 6u) != 0) {
            dp_abort_tx(ops_ptr, true);
            return -25;
        }
        memcpy(last_st, st, sizeof(last_st));
        if (dp_lanes_cr_ok(st, cfg->lane_count)) {
            cr_ok = true;
            break;
        }
        uint8_t cur_vs = set[0] & 0x03u;
        if (cur_vs == 3u) break;
        if (cur_vs == prev_vs) {
            same_vs_tries++;
            if (same_vs_tries >= 5) break;
        } else {
            prev_vs = cur_vs;
            same_vs_tries = 1;
        }
        dp_apply_adjust(&st[4], cfg->lane_count, set);
    }
    if (!cr_ok) {
        fprintf(stderr, "phxhdmi_dp: CR failed (st=%02x %02x %02x %02x adj=%02x %02x set0=0x%02x)\n",
                last_st[0], last_st[1], last_st[2], last_st[3],
                last_st[4], last_st[5], set[0]);
        dp_abort_tx(ops_ptr, true);
        return -26;
    }

    /* EQ: TPS4 (HBR3+cap) > TPS3 (>=HBR2+cap) > TPS2 (universal) */
    uint32_t hw_eq_idx = 1u;
    uint8_t dpcd_eq = 0x22u; /* TPS2 | scrambling disable */
    if (caps->tps4_cap && cfg->bw_code >= DP_BW_HBR3) {
        hw_eq_idx = 3u;
        dpcd_eq = 0x07u; /* TPS4 (scrambling stays enabled) */
    } else if (caps->tps3_cap && cfg->bw_code >= DP_BW_HBR2) {
        hw_eq_idx = 2u;
        dpcd_eq = 0x23u; /* TPS3 | scrambling disable */
    }
    dp_set_hw_pattern(ops_ptr, hw_eq_idx);
    if (dp_dpcd_write(ops_ptr, DPCD_TRAINING_PAT, &dpcd_eq, 1u) != 0) {
        dp_abort_tx(ops_ptr, true);
        return -27;
    }

    bool eq_ok = false;
    for (int iter = 0; iter < 5; iter++) {
        uint8_t vs_cmd[64];
        /* atomfirmware.h dplaneset uses bits[1:0]=VS and bits[4:3]=PE (mask 0x1B, without DPCD MAX_REACHED bits 2/5). */
        dp_build_tx_cmd(vs_cmd, vs_act, (uint8_t)(set[0] & vs_val_mask),
                        cfg->lane_count, cfg->symclk_10khz);
        if (dp_dmub_send(ops_ptr, "DP_VSEMPH_EQ", vs_cmd, 200u, false) != 0) {
            dp_abort_tx(ops_ptr, true);
            return -28;
        }
        if (dp_dpcd_write(ops_ptr, DPCD_TRAINING_LANES, set, cfg->lane_count) != 0) {
            dp_abort_tx(ops_ptr, true);
            return -29;
        }
        ops_ptr->delay_us(ops_ptr->ctx_ptr, eq_delay);
        uint8_t st[6] = {0};
        if (dp_dpcd_read(ops_ptr, DPCD_LANE_STATUS, st, 6u) != 0) {
            dp_abort_tx(ops_ptr, true);
            return -30;
        }
        memcpy(last_st, st, sizeof(last_st));
        if (!dp_lanes_cr_ok(st, cfg->lane_count)) {
            break;
        }
        if (dp_lanes_eq_ok(st, cfg->lane_count)) {
            eq_ok = true;
            break;
        }
        dp_apply_adjust(&st[4], cfg->lane_count, set);
    }

    uint8_t tp_off = 0u;
    (void)dp_dpcd_write(ops_ptr, DPCD_TRAINING_PAT, &tp_off, 1u);
    if (!eq_ok) {
        fprintf(stderr, "phxhdmi_dp: EQ failed (st=%02x %02x %02x %02x adj=%02x %02x set0=0x%02x)\n",
                last_st[0], last_st[1], last_st[2], last_st[3],
                last_st[4], last_st[5], set[0]);
        dp_abort_tx(ops_ptr, false);
        return -31;
    }
    dp_set_hw_training_complete(ops_ptr, true);
    printf("phxhdmi_dp: LT OK (%s x%u eq_pat=0x%02x set=%02x/%02x/%02x/%02x)\n",
           dp_bw_name(cfg->bw_code), cfg->lane_count, dpcd_eq,
           set[0], set[1], set[2], set[3]);
    return 0;
}

static int dp_program_stream(HwOps *ops_ptr, const HdmiMode *mode_ptr, const DpLinkCfg *cfg,
                             bool enhanced_frame) {
    const uint32_t pix = mode_ptr->pixclk_khz;
    const uint32_t ha = mode_ptr->h_active;
    const uint32_t hfp = mode_ptr->h_fp;
    const uint32_t hs = mode_ptr->h_sync;
    const uint32_t ht = mode_ptr->h_total;
    const uint32_t va = mode_ptr->v_active;
    const uint32_t vfp = mode_ptr->v_fp;
    const uint32_t vs = mode_ptr->v_sync;
    const uint32_t vt = mode_ptr->v_total;
    const uint32_t hbs = ht - hfp;
    const uint32_t hbe = hbs - ha; /* == h_start = ht - ha - hfp */
    const uint32_t vbs = vt - vfp;
    const uint32_t vbe = vbs - va; /* == v_start = vt - va - vfp */
    const uint32_t vfp2 = (mode_ptr->vstartup > vbe + 1u) ? (mode_ptr->vstartup - vbe - 1u) : 0u;
    const uint32_t h_pol = mode_ptr->h_pol & 1u;
    const uint32_t v_pol = mode_ptr->v_pol & 1u;

    /* Enable SYMCLKC + DCCG gate-disable FIRST before reading/writing any DP2/DIG2 register. */
    if (dp_enable_symclkc_gates(ops_ptr) != 0) return -30;

    /* Ensure DP2 video stream is cleanly idle before programming clocks/timing. */
    if ((phx_safe_rd(ops_ptr, g_dp_port->reg_dp_vid_strm) & DP_VID_STREAM_ENABLE_MASK) != 0u) {
        (void)phx_safe_rmw(ops_ptr, g_dp_port->reg_dp_vid_strm,
                           DP_VID_STREAM_DIS_DEFER_MASK | DP_VID_STREAM_ENABLE_MASK, 0x200u);
        (void)phx_wait_mask_eq(ops_ptr, g_dp_port->reg_dp_vid_strm,
                               DP_VID_STREAM_STATUS_MASK, 0u, 100u, 1100u);
    }
    const char *odm2_env = getenv("PHX_DP_ODM2");
    bool force_odm2 = (odm2_env && strcmp(odm2_env, "1") == 0);
    bool disable_odm2 = (odm2_env && strcmp(odm2_env, "0") == 0);
    bool odm2 = (!disable_odm2) && (force_odm2 || pix > DP_ODM2_THRESHOLD_KHZ) &&
                ha >= 1280u && (ha & 1u) == 0u;
    const char *two_px_env = getenv("PHX_DP_2PX");
    bool two_px = odm2 || (two_px_env && strcmp(two_px_env, "1") == 0);
    if (odm2) {
        uint32_t dom2_pg = phx_safe_rd(ops_ptr, REG_DOMAIN2_PG_STATUS);
        if (dom2_pg == 0xFFFFFFFFu || (dom2_pg & 0xC0000000u) != 0u) {
            fprintf(stderr, "phxhdmi_dp: DOMAIN2 power-gated (0x%08x); refusing ODM2\n", dom2_pg);
            return -30;
        }
        printf("phxhdmi_dp: ODM2 combine enabled (DOMAIN2=0x%08x seg_w=%u -> %ux%u)\n",
               dom2_pg, ha / 2u, ha, va);
    }
    /* K2=1 (div 2) when 2px/cycle (matches eDP OTG0), K2=3 (div 1) otherwise. */
    uint32_t otg_div_val = two_px ? (1u << 4) : (3u << 4);
    if (phx_safe_rmw(ops_ptr, REG_OTG_PIXEL_RATE_DIV, MASK_OTG_PIXEL_RATE_DIV_OTG1, otg_div_val) != 0) return -30;
    if (phx_safe_rmw(ops_ptr, REG_ODM1_INPUT_CLOCK_CONTROL, 3u, 3u) != 0) return -30;
    (void)phx_wait_mask_eq(ops_ptr, REG_ODM1_INPUT_CLOCK_CONTROL, 4u, 4u, 10u, 200u);
    if (phx_safe_rmw(ops_ptr, REG_OTG1_CLOCK_CONTROL, 3u, 3u) != 0) return -30;
    (void)phx_wait_mask_eq(ops_ptr, REG_OTG1_CLOCK_CONTROL, 0x100u, 0x100u, 10u, 200u);

    /* Per AMD DC dcn3_program_pix_clk(): for DisplayPort, program DP_DTO1 directly
     * from DPREFCLK (read from eDP Pipe 0 DP_DTO0_MODULO) WITHOUT calling VBIOS
     * SET_PIXEL_CLOCK(PHYPLLC), which would corrupt the DP link symbol clock PLL! */
    uint32_t dprefclk_hz = phx_safe_rd(ops_ptr, REG_DP_DTO0_MODULO);
    if (dprefclk_hz == 0xFFFFFFFFu || dprefclk_hz < 100000000u || dprefclk_hz > 2000000000u) {
        dprefclk_hz = 600000000u; /* safe DCN 3.5 DPREFCLK fallback (600 MHz) */
    }
    /* In 2px/cycle ODM2 mode, DP_VID_N_MUL=1 doubles the measured rate inside DP2,
     * so DP_DTO1 runs at half pixel clock (266.64 MHz for 4K60 -> M_vid=0x7E68 exact!). */
    uint32_t dto_phase_hz = two_px ? (pix * 500u) : (pix * 1000u);
    if (phx_safe_wr(ops_ptr, REG_DP_DTO1_PHASE, dto_phase_hz) != 0) return -31;
    if (phx_safe_wr(ops_ptr, REG_DP_DTO1_MODULO, dprefclk_hz) != 0) return -31;
    /* DP_DTO1_ENABLE=1 (bit4), PIPE1_DTO_SRC_SEL=1 (bit12), DTBCLK_DTO1_ENABLE=0 (bit3), SRC=0 (bits1:0) */
    if (phx_safe_rmw(ops_ptr, REG_OTG1_PIXEL_RATE_CNTL, 0x0000301Bu, 0x00001010u) != 0) return -31;
    uint8_t cmd[64];

    if (phx_safe_wr(ops_ptr, REG_OTG1_H_TOTAL, ht - 1u) != 0) return -32;
    if (phx_safe_rmw(ops_ptr, REG_OTG1_H_SYNC_A, 0x7FFF7FFFu, hs << 16) != 0) return -32;
    if (phx_safe_rmw(ops_ptr, REG_OTG1_H_BLANK_START_END, 0x7FFF7FFFu, hbs | (hbe << 16)) != 0) return -32;
    if (phx_safe_rmw(ops_ptr, REG_OTG1_H_SYNC_A_CNTL, 1u, h_pol) != 0) return -32;
    if (phx_safe_wr(ops_ptr, REG_OTG1_V_TOTAL, vt - 1u) != 0) return -32;
    if (phx_safe_wr(ops_ptr, REG_OTG1_V_TOTAL_MAX, vt - 1u) != 0) return -32;
    if (phx_safe_wr(ops_ptr, REG_OTG1_V_TOTAL_MIN, vt - 1u) != 0) return -32;
    if (phx_safe_rmw(ops_ptr, REG_OTG1_V_SYNC_A, 0x7FFF7FFFu, vs << 16) != 0) return -32;
    if (phx_safe_rmw(ops_ptr, REG_OTG1_V_BLANK_START_END, 0x7FFF7FFFu, vbs | (vbe << 16)) != 0) return -32;
    if (phx_safe_rmw(ops_ptr, REG_OTG1_V_SYNC_A_CNTL, 1u, v_pol) != 0) return -32;
    if (phx_safe_rmw(ops_ptr, REG_OTG1_INTERLACE_CONTROL, 1u, 0u) != 0) return -32;
    if (phx_safe_wr(ops_ptr, REG_OTG1_STEREO_CONTROL, 0u) != 0) return -32;
    if (phx_safe_wr(ops_ptr, REG_OTG1_3D_STRUCTURE_CONTROL, 0u) != 0) return -32;
    if (phx_safe_rmw(ops_ptr, REG_VTG1_CONTROL, 0x80000000u, 0u) != 0) return -32;
    if (phx_safe_rmw(ops_ptr, REG_OTG1_CONTROL, 0x00003000u, 0u) != 0) return -32;
    if (phx_safe_wr(ops_ptr, REG_OTG1_VSTARTUP_PARAM, mode_ptr->vstartup) != 0) return -32;
    if (phx_safe_wr(ops_ptr, REG_OTG1_VUPDATE_PARAM,
                    mode_ptr->vupdate_off | (mode_ptr->vupdate_width << 16)) != 0) return -32;
    if (phx_safe_wr(ops_ptr, REG_OTG1_VREADY_PARAM, mode_ptr->vready_off) != 0) return -32;
    if (phx_safe_rmw(ops_ptr, REG_VTG1_CONTROL, 0x7FFF7FFFu, (vbs << 16) | (vfp2 & 0x7FFFu)) != 0) return -32;
    if (phx_safe_rmw(ops_ptr, REG_ODM1_DATA_FORMAT_CONTROL, 0x33u, 0u) != 0) return -32;
    if (phx_safe_rmw(ops_ptr, REG_OTG1_H_TIMING_CNTL, 3u, two_px ? 1u : 0u) != 0) return -32;
    if (odm2) {
        uint32_t seg_w = ha / 2u;
        uint32_t seg_dims = ((seg_w & 0x3FFFu) << 16) | (va & 0x3FFFu);
        /* Per dcn35_optc.c optc35_set_odm_combine(): OPP1+OPP2 only (bits 2 & 4 = 0x14, NEVER OPP0!). */
        if (phx_safe_wr(ops_ptr, REG_ODM1_MEMORY_CONFIG, 0x14u) != 0) return -32;
        if (phx_safe_rmw(ops_ptr, REG_ODM1_WIDTH_CONTROL, 0x1FFFu, seg_w) != 0) return -32;
        /* NUM_IN=1 (bits1:0), SEG0=OPP1 (bits19:16), SEG1=OPP2 (bits23:20), SEG2/3=0xF. */
        if (phx_safe_wr(ops_ptr, REG_ODM1_DATA_SOURCE_SELECT, 0xFF210001u) != 0) return -32;

        if (phx_safe_rmw(ops_ptr, REG_MPC_OUT1_MUX, 0x300u, 0x100u) != 0) return -33;
        if (phx_safe_rmw(ops_ptr, REG_OPP_PIPE1_CONTROL, 1u, 1u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_FMT1_DYNAMIC_EXP_CNTL, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_FMT1_BIT_DEPTH_CONTROL, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_FMT1_CONTROL, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_FMT1_CLAMP_CNTL, 1u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_FMT1_422_CONTROL, 0u) != 0) return -33;
        if (phx_safe_rmw(ops_ptr, REG_OPPBUF1_CONTROL, 0x0FFF3FFFu, seg_w) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_DPG1_DIMENSIONS, seg_dims) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_DPG1_OFFSET_SEGMENT, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_DPG1_RAMP_CONTROL, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_DPG1_COLOUR_R_CR, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_DPG1_COLOUR_G_Y, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_DPG1_COLOUR_B_CB, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_DPG1_CONTROL, 0u) != 0) return -33;

        if (phx_safe_rmw(ops_ptr, REG_MPC_OUT2_MUX, 0x300u, 0x100u) != 0) return -33;
        if (phx_safe_rmw(ops_ptr, REG_OPP_PIPE2_CONTROL, 1u, 1u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_FMT2_DYNAMIC_EXP_CNTL, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_FMT2_CONTROL, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_FMT2_BIT_DEPTH_CONTROL, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_FMT2_CLAMP_CNTL, 1u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_FMT2_422_CONTROL, 0u) != 0) return -33;
        if (phx_safe_rmw(ops_ptr, REG_OPPBUF2_CONTROL, 0x0FFF3FFFu, seg_w) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_DPG2_DIMENSIONS, seg_dims) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_DPG2_OFFSET_SEGMENT, 1u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_DPG2_RAMP_CONTROL, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_DPG2_COLOUR_R_CR, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_DPG2_COLOUR_G_Y, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_DPG2_COLOUR_B_CB, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_DPG2_CONTROL, 0u) != 0) return -33;
    } else {
        if (phx_safe_wr(ops_ptr, REG_ODM1_MEMORY_CONFIG, 0u) != 0) return -32;
        if (phx_safe_wr(ops_ptr, REG_ODM1_DATA_SOURCE_SELECT, 0xFFF10000u) != 0) return -32;

        if (phx_safe_rmw(ops_ptr, REG_MPC_OUT1_MUX, 0x300u, 0x100u) != 0) return -33;
        if (phx_safe_rmw(ops_ptr, REG_OPP_PIPE1_CONTROL, 1u, 1u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_FMT1_DYNAMIC_EXP_CNTL, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_FMT1_BIT_DEPTH_CONTROL, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_FMT1_CONTROL, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_FMT1_CLAMP_CNTL, 1u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_FMT1_422_CONTROL, 0u) != 0) return -33;
        if (phx_safe_rmw(ops_ptr, REG_OPPBUF1_CONTROL, 0x0FFF3FFFu, ha) != 0) return -33;

        if (phx_safe_wr(ops_ptr, REG_DPG1_DIMENSIONS, ((ha & 0x3FFFu) << 16) | (va & 0x3FFFu)) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_DPG1_OFFSET_SEGMENT, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_DPG1_RAMP_CONTROL, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_DPG1_COLOUR_R_CR, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_DPG1_COLOUR_G_Y, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_DPG1_COLOUR_B_CB, 0u) != 0) return -33;
        if (phx_safe_wr(ops_ptr, REG_DPG1_CONTROL, 0u) != 0) return -33;
    }

    if (phx_safe_rmw(ops_ptr, REG_VTG1_CONTROL, 0x80000000u, 0x80000000u) != 0) return -34;
    if (phx_safe_rmw(ops_ptr, REG_OTG1_CONTROL, 0x00300301u, 0x00000201u) != 0) return -34;
    ops_ptr->delay_us(ops_ptr->ctx_ptr, 20000u);
    if (phx_safe_rmw(ops_ptr, REG_OTG1_V_TOTAL_CONTROL, 0xFFFF0013u, 0u) != 0) return -34;
    if (phx_safe_wr(ops_ptr, REG_OTG1_V_TOTAL_MAX, 0u) != 0) return -34;
    if (phx_safe_wr(ops_ptr, REG_OTG1_V_TOTAL_MIN, 0u) != 0) return -34;
    if (phx_safe_wr(ops_ptr, REG_OTG1_V_COUNT_STOP_CONTROL, 0x7FFFu) != 0) return -34;
    if (phx_safe_wr(ops_ptr, REG_OTG1_V_COUNT_STOP_CONTROL2, 0u) != 0) return -34;
    if (phx_safe_wr(ops_ptr, REG_OTG1_STATIC_SCREEN_CONTROL, 0x00020000u) != 0) return -34;
    ops_ptr->delay_us(ops_ptr->ctx_ptr, 50000u);

    if (phx_safe_rmw(ops_ptr, g_dp_port->reg_mapper, 7u, DP_DIG_IDX) != 0) return -35;
    if (phx_safe_rmw(ops_ptr, g_dp_port->reg_dig_fe_cntl, 7u, DP_CRTC_IDX) != 0) return -35;
    if (phx_safe_rmw(ops_ptr, g_dp_port->reg_dig_be_cntl, 0x70007F00u,
                     ((uint32_t)DP_HPD_IDX << 28) | (((uint32_t)1u << DP_DIG_IDX) << 8)) != 0) {
        return -35;
    }

    dp_build_enc_cmd(cmd, cfg->lane_count, pix);
    if (dp_dmub_send(ops_ptr, "DP_DIG2_ENC", cmd, 500u, false) != 0) return -36;

    uint32_t m_vid = (uint32_t)(((uint64_t)pix * 0x8000ull) /
                                ((uint64_t)cfg->symclk_10khz * 10ull));
    if (phx_safe_wr(ops_ptr, g_dp_port->reg_dp_vid_tim, 0u) != 0) return -37;
    if (phx_safe_wr(ops_ptr, g_dp_port->reg_dp_vid_n, 0x8000u) != 0) return -37;
    if (phx_safe_wr(ops_ptr, g_dp_port->reg_dp_vid_m, m_vid) != 0) return -37;
    uint32_t vid_tim_val = two_px ? 0x500u : 0x100u; /* bit10=DP_VID_N_MUL(2x) | bit8=M_N_GEN_EN */
    if (phx_safe_rmw(ops_ptr, g_dp_port->reg_dp_vid_tim, 0xD00u, vid_tim_val) != 0) return -37;
    const char *sync_env = getenv("PHX_DP_SYNC_CLK");
    uint32_t msa_misc0 = (sync_env && strcmp(sync_env, "1") == 0) ? 0x21000000u : 0x20000000u;
    uint32_t pix_fmt_val = two_px ? 0x41000000u : 0x01000000u; /* bit30=DP_PIXEL_PER_CYCLE_PROCESSING_MODE */
    if (phx_safe_wr(ops_ptr, g_dp_port->reg_dp_pix_fmt, pix_fmt_val) != 0) return -37;
    if (phx_safe_wr(ops_ptr, g_dp_port->reg_dp_msa_col, msa_misc0) != 0) return -37;
    if (phx_safe_wr(ops_ptr, g_dp_port->reg_dp_msa_p1, (ht << 16) | vt) != 0) return -37;
    if (phx_safe_wr(ops_ptr, g_dp_port->reg_dp_msa_p2, (hbe << 16) | vbe) != 0) return -37;
    if (phx_safe_wr(ops_ptr, g_dp_port->reg_dp_msa_p3,
                    (h_pol << 31) | ((hs & 0x7FFFu) << 16) | (v_pol << 15) | (vs & 0x7FFFu)) != 0) {
        return -37;
    }
    if (phx_safe_wr(ops_ptr, g_dp_port->reg_dp_msa_p4, (ha << 16) | va) != 0) return -37;
    if (phx_safe_wr(ops_ptr, g_dp_port->reg_dp_msa_misc, 0u) != 0) return -37;

    if (phx_safe_rmw(ops_ptr, g_dp_port->reg_dig_fe_clk, 0x17u, 0x10u) != 0) return -38;
    if (phx_safe_rmw(ops_ptr, g_dp_port->reg_dig_fe_en, 1u, 1u) != 0) return -38;
    if (phx_safe_rmw(ops_ptr, g_dp_port->reg_dig_be_clk, 0x17u, 0x10u) != 0) return -38;

    if (phx_safe_rmw(ops_ptr, g_dp_port->reg_dig_fifo0, 0x17Cu,
                     (7u << 2) | (two_px ? 0x100u : 0u)) != 0) return -39;
    if (phx_safe_rmw(ops_ptr, g_dp_port->reg_dig_fifo0, 2u, 2u) != 0) return -39;
    ops_ptr->delay_us(ops_ptr->ctx_ptr, 10u);
    if (phx_safe_rmw(ops_ptr, g_dp_port->reg_dig_fifo0, 2u, 0u) != 0) return -39;
    (void)phx_wait_mask_eq(ops_ptr, g_dp_port->reg_dig_fifo0, 0x00100000u, 0u, 100u, 50u);

    /* Per dcn10_link_encoder.c: set DP_UDI_LANES and DP_VID_ENHANCED_FRAME_MODE to match DPCD 0x101! */
    if (phx_safe_rmw(ops_ptr, g_dp_port->reg_dp_cfg, 0x3u, (uint32_t)(cfg->lane_count - 1u)) != 0) return -40;
    /* Per dcn_3_5_0_sh_mask.h & DP0(eDP)=0x10102000:
     * bit28=ENHANCED_FRAME, bit20=BACK_TO_BACK_BS_AVOIDANCE_EN, bit13=VID_STREAM_DELAY=2. */
    uint32_t framing_val = 0x00102000u | (enhanced_frame ? 0x10000000u : 0u);
    if (phx_safe_wr(ops_ptr, g_dp_port->reg_dp_framing, framing_val) != 0) return -40;
    /* Per dcn10_link_encoder.c: DPHY_SCRAMBLER_DIS=0, ADVANCE=1(bit4), BS_COUNT=0x1FF(bits17:8). */
    if (phx_safe_rmw(ops_ptr, g_dp_port->reg_dp_scram, 0x0003FF11u, 0x0001FF10u) != 0) return -40;
    /* Per dcn_3_5_0_sh_mask.h: DP_STEER_FIFO bits[29:24] = DP_TU_SIZE (0x3F = 64 symbols).
     * NEVER write 1u/0u full-word or DP_TU_SIZE is wiped to 0 -> DP_TU_OVERFLOW_FLAG (bit8)!
     * Pulse RESET(bit0) + ack STEER/TU overflow flags (bit6|bit12), then release with TU_SIZE=0x3F. */
    if (phx_safe_wr(ops_ptr, g_dp_port->reg_dp_steer, 0x3F001041u) != 0) return -40;
    ops_ptr->delay_us(ops_ptr->ctx_ptr, 10u);
    if (phx_safe_wr(ops_ptr, g_dp_port->reg_dp_steer, 0x3F000000u) != 0) return -40;
    ops_ptr->delay_us(ops_ptr->ctx_ptr, 100u);
    if (phx_safe_rmw(ops_ptr, g_dp_port->reg_dp_link_cntl, DP_LINK_TRAINING_COMP_MASK,
                     DP_LINK_TRAINING_COMP_MASK) != 0) return -40;
    if (phx_safe_rmw(ops_ptr, g_dp_port->reg_dp_vid_strm,
                     DP_VID_STREAM_DIS_DEFER_MASK | DP_VID_STREAM_ENABLE_MASK, 0x201u) != 0) return -40;
    ops_ptr->delay_us(ops_ptr->ctx_ptr, 200u);
    if (phx_safe_rmw(ops_ptr, g_dp_port->reg_dig_fifo0, 1u, 1u) != 0) return -40;
    ops_ptr->delay_us(ops_ptr->ctx_ptr, 10000u);
    return 0;
}

bool phx_hdmi_link_is_active(const HwOps *ops_ptr) {
    if (!ops_ptr) return false;
    uint32_t be_en = phx_safe_rd(ops_ptr, REG_DIG1_BE_EN_CNTL);
    uint32_t fe_en = phx_safe_rd(ops_ptr, REG_DIG1_FE_EN_CNTL);
    uint32_t sym_en = phx_safe_rd(ops_ptr, REG_SYMCLKB_CLOCK_ENABLE);
    if (be_en != 0xFFFFFFFFu && (be_en & 1u) != 0u) return true;
    if (fe_en != 0xFFFFFFFFu && (fe_en & 1u) != 0u) return true;
    if (sym_en != 0xFFFFFFFFu && (sym_en & 0x11u) != 0u) return true;
    return false;
}

static const DpPortHw *dp_select_connected_port(const HwOps *ops_ptr) {
    if (!ops_ptr) return NULL;
    uint32_t hpd_y = phx_safe_rd(ops_ptr, REG_DC_GPIO_HPD_Y);
    if (hpd_y == 0xFFFFFFFFu) return NULL;
    if (((hpd_y >> DP_USBC0_HPD_BIT) & 1u) != 0u) return &kDpPorts[0];
    if (((hpd_y >> DP_USBC1_HPD_BIT) & 1u) != 0u) return &kDpPorts[1];
    return NULL;
}

bool phx_dp_usbc_connected(const HwOps *ops_ptr) {
    return dp_select_connected_port(ops_ptr) != NULL;
}

bool phx_dp_usbc1_connected(const HwOps *ops_ptr) {
    if (!ops_ptr) return false;
    uint32_t hpd_y = phx_safe_rd(ops_ptr, REG_DC_GPIO_HPD_Y);
    if (hpd_y == 0xFFFFFFFFu) return false;
    return ((hpd_y >> DP_USBC1_HPD_BIT) & 1u) != 0u;
}

static bool dp_port_link_is_active(const HwOps *ops_ptr, const DpPortHw *port) {
    const DpPortHw *saved = g_dp_port;
    g_dp_port = port;
    bool active = false;
    if (dp_symclkc_is_ungated(ops_ptr)) {
        uint32_t be_en = phx_safe_rd(ops_ptr, g_dp_port->reg_dig_be_en);
        uint32_t fe_en = phx_safe_rd(ops_ptr, g_dp_port->reg_dig_fe_en);
        uint32_t vid_st = phx_safe_rd(ops_ptr, g_dp_port->reg_dp_vid_strm);
        uint32_t mapper = phx_safe_rd(ops_ptr, g_dp_port->reg_mapper);
        if ((be_en != 0xFFFFFFFFu && (be_en & 1u) != 0u) ||
            (fe_en != 0xFFFFFFFFu && (fe_en & 1u) != 0u) ||
            (vid_st != 0xFFFFFFFFu && (vid_st & (DP_VID_STREAM_ENABLE_MASK | DP_VID_STREAM_STATUS_MASK)) != 0u) ||
            (mapper != 0xFFFFFFFFu && (mapper & 7u) == DP_DIG_IDX)) {
            active = true;
        }
    }
    g_dp_port = saved;
    return active;
}

bool phx_dp_usbc_link_is_active(const HwOps *ops_ptr) {
    return dp_port_link_is_active(ops_ptr, &kDpPorts[0]) ||
           dp_port_link_is_active(ops_ptr, &kDpPorts[1]);
}

PhxActivePort phx_detect_connected_port(const HwOps *ops_ptr) {
    if (!ops_ptr) return PHX_PORT_NONE;
    uint32_t hpd_y = phx_safe_rd(ops_ptr, REG_DC_GPIO_HPD_Y);
    if (hpd_y == 0xFFFFFFFFu) return PHX_PORT_NONE;
    const HDMI_PORT_PROFILE *hdmi_prof = phx_get_hdmi_port_profile();
    if (((hpd_y >> hdmi_prof->hpd_gpio_bit) & 1u) != 0u) {
        return PHX_PORT_HDMI;
    }
    if (((hpd_y >> DP_USBC0_HPD_BIT) & 1u) != 0u) {
        return PHX_PORT_USBC0;
    }
    if (((hpd_y >> DP_USBC1_HPD_BIT) & 1u) != 0u) {
        return PHX_PORT_USBC1;
    }
    return PHX_PORT_NONE;
}

static bool dp_refresh_close(uint32_t a, uint32_t b) {
    uint32_t d = (a >= b) ? (a - b) : (b - a);
    return d <= PHX_HDMI_REFRESH_TOL_MHZ;
}

bool phx_dp_usbc_find_mode_for_req(const EdidInfo *edid_ptr, uint32_t width, uint32_t height,
                                   uint32_t refresh_mhz, HdmiMode *out_mode) {
    if (!out_mode) return false;
    if (edid_ptr && edid_ptr->valid) {
        for (uint32_t i = 0u; i < edid_ptr->dtd_count; i++) {
            const HdmiMode *cand = &edid_ptr->dtds[i];
            if (cand->h_active == width && cand->v_active == height &&
                dp_refresh_close(cand->refresh_mhz, refresh_mhz) &&
                dp_mode_fits_pipe1(cand)) {
                *out_mode = *cand;
                return true;
            }
        }
    }
    const char *preset_name = phx_match_mode_name(width, height, refresh_mhz);
    if (!preset_name) return false;
    const HdmiMode *preset = phx_find_preset_mode(preset_name);
    if (!preset || !dp_mode_fits_pipe1(preset)) return false;
    *out_mode = *preset;
    return true;
}

static bool dp_select_auto_mode(const EdidInfo *edid_ptr, uint32_t max_link_kbps,
                                HdmiMode *out_mode) {
    const char *pk4k60 = getenv("PHX_DP_FORCE_KMODE4K60");
    if (pk4k60 && strcmp(pk4k60, "1") == 0) {
        if ((uint64_t)kMode4k60.pixclk_khz * 24ull <= (uint64_t)max_link_kbps) {
            *out_mode = kMode4k60;
            return true;
        }
    }
    const char *p4k30 = getenv("PHX_DP_PREFER_4K30");
    bool prefer_4k30 = (p4k30 && strcmp(p4k30, "1") == 0);
    if (edid_ptr && edid_ptr->valid) {
        if (prefer_4k30) {
            for (uint32_t i = 0u; i < edid_ptr->dtd_count; i++) {
                const HdmiMode *cand = &edid_ptr->dtds[i];
                if (cand->h_active == 3840u && cand->v_active == 2160u &&
                    cand->refresh_mhz <= 35000u && dp_mode_fits_pipe1(cand) &&
                    (uint64_t)cand->pixclk_khz * 24ull <= (uint64_t)max_link_kbps) {
                    *out_mode = *cand;
                    return true;
                }
            }
        }
        const HdmiMode *pref = (edid_ptr->dtd_count > 0u) ? &edid_ptr->dtds[0] : NULL;
        /* If preferred DTD[0] fits Pipe 1 & link bandwidth, always use it directly. */
        if (pref && dp_mode_fits_pipe1(pref) &&
            (uint64_t)pref->pixclk_khz * 24ull <= (uint64_t)max_link_kbps) {
            *out_mode = *pref;
            return true;
        }
        /* Otherwise (e.g. 3840x2400 exceeds 32MB aperture), prefer the highest-resolution
         * DTD matching DTD[0]'s native aspect ratio (e.g. 2560x1600 for 16:10), then highest overall. */
        const HdmiMode *best_aspect = NULL;
        uint64_t best_aspect_px = 0ull;
        const HdmiMode *best_any = NULL;
        uint64_t best_any_px = 0ull;
        for (uint32_t i = 0u; i < edid_ptr->dtd_count; i++) {
            const HdmiMode *cand = &edid_ptr->dtds[i];
            if (!dp_mode_fits_pipe1(cand) ||
                (uint64_t)cand->pixclk_khz * 24ull > (uint64_t)max_link_kbps) {
                continue;
            }
            uint64_t px = (uint64_t)cand->h_active * (uint64_t)cand->v_active;
            if (px > best_any_px) {
                best_any = cand;
                best_any_px = px;
            }
            if (pref && pref->h_active > 0u && pref->v_active > 0u) {
                uint64_t lhs = (uint64_t)cand->h_active * (uint64_t)pref->v_active;
                uint64_t rhs = (uint64_t)cand->v_active * (uint64_t)pref->h_active;
                uint64_t diff = (lhs >= rhs) ? (lhs - rhs) : (rhs - lhs);
                if (diff * 50ull <= lhs && px > best_aspect_px) {
                    best_aspect = cand;
                    best_aspect_px = px;
                }
            }
        }
        if (best_aspect) {
            *out_mode = *best_aspect;
            return true;
        }
        if (best_any) {
            *out_mode = *best_any;
            return true;
        }
    }
    if (dp_mode_fits_pipe1(&kMode1080p60) &&
        (uint64_t)kMode1080p60.pixclk_khz * 24ull <= (uint64_t)max_link_kbps) {
        *out_mode = kMode1080p60;
        return true;
    }
    return false;
}

int phx_dp_usbc_read_edid(HwOps *ops_ptr, EdidInfo *out_edid) {
    if (!ops_ptr || !out_edid) return -1;
    memset(out_edid, 0, sizeof(*out_edid));
    const DpPortHw *port = dp_select_connected_port(ops_ptr);
    if (!port) return -2;
    g_dp_port = port;
    DpAltInfo alt;
    if (!dp_aux2_safe_to_access(ops_ptr, &alt)) return -3;
    uint8_t raw[EDID_MAX_BYTES];
    uint32_t len = 0u;
    int rc = dp_read_full_edid(ops_ptr, raw, &len);
    if (rc != 0 || len < 128u) return (rc != 0) ? rc : -4;
    if (!phx_edid_parse(raw, len, out_edid)) return -5;
    return 0;
}

static int dp_read_sink_caps(HwOps *ops_ptr, DpSinkCaps *out_caps) {
    uint8_t dpcd[16];
    memset(dpcd, 0, sizeof(dpcd));
    int rc = -1;
    for (int a = 0; a < 15; a++) {
        uint8_t pwr = 0x01u;
        (void)dp_dpcd_write(ops_ptr, DPCD_SET_POWER, &pwr, 1u);
        uint8_t wake_byte = 0u;
        (void)dp_dpcd_read(ops_ptr, 0u, &wake_byte, 1u);
        ops_ptr->delay_us(ops_ptr->ctx_ptr, 15000u);
        rc = dp_dpcd_read(ops_ptr, 0u, dpcd, sizeof(dpcd));
        if (rc == 0 && dpcd[0] >= 0x10u && (dpcd[2] & 0x1Fu) > 0u) {
            break;
        }
        ops_ptr->delay_us(ops_ptr->ctx_ptr, 200000u);
    }
    if (rc != 0 || dpcd[0] < 0x10u) {
        fprintf(stderr, "phxhdmi_dp: DPCD invalid (rc=%d dpcd=%02x %02x %02x %02x)\n",
                rc, dpcd[0], dpcd[1], dpcd[2], dpcd[3]);
        return (rc != 0) ? rc : -2;
    }
    dp_parse_caps(dpcd, out_caps);
    if (out_caps->max_bw_code == 0u || out_caps->max_lanes == 0u) {
        fprintf(stderr, "phxhdmi_dp: DPCD unsupported caps (dpcd=%02x %02x %02x %02x)\n",
                dpcd[0], dpcd[1], dpcd[2], dpcd[3]);
        return -3;
    }
    return 0;
}

static int dp_bringup_with_caps(HwOps *ops_ptr, const DpSinkCaps *caps, const DpAltInfo *alt,
                                const HdmiMode *mode_ptr, uint32_t surf_bar_off,
                                uint32_t *out_pitch_px, DpLinkCfg *out_cfg) {
    DpLinkCfg cands[DP_MAX_LINK_CANDS];
    size_t cand_cnt = dp_build_link_candidates(caps, alt, mode_ptr->pixclk_khz, cands);
    if (cand_cnt == 0u) {
        fprintf(stderr, "phxhdmi_dp: no DP link config fits %ux%u (pclk=%ukHz, sink=%s x%u)\n",
                mode_ptr->h_active, mode_ptr->v_active, mode_ptr->pixclk_khz,
                dp_bw_name(caps->max_bw_code), caps->max_lanes);
        return 4;
    }

    bool trained = false;
    DpLinkCfg chosen;
    memset(&chosen, 0, sizeof(chosen));
    int last_rc = -1;
    for (size_t ci = 0u; ci < cand_cnt; ci++) {
        printf("phxhdmi_dp: trying LT %s x%u (%u kbps) for %ux%u@%uHz\n",
               dp_bw_name(cands[ci].bw_code), cands[ci].lane_count, cands[ci].link_kbps,
               mode_ptr->h_active, mode_ptr->v_active,
               (mode_ptr->refresh_mhz + 500u) / 1000u);
        last_rc = dp_train_single_cfg(ops_ptr, caps, &cands[ci]);
        if (last_rc == 0) {
            chosen = cands[ci];
            trained = true;
            break;
        }
        fprintf(stderr, "phxhdmi_dp: LT %s x%u failed rc=%d\n",
                dp_bw_name(cands[ci].bw_code), cands[ci].lane_count, last_rc);
    }
    if (!trained) {
        phx_dp_usbc_teardown(ops_ptr);
        return 4;
    }

    int rc = dp_program_stream(ops_ptr, mode_ptr, &chosen, caps->enhanced_frame_cap);
    if (rc != 0) {
        fprintf(stderr, "phxhdmi_dp: stream program failed rc=%d\n", rc);
        phx_dp_usbc_teardown(ops_ptr);
        return 5;
    }
    const char *odm2_env = getenv("PHX_DP_ODM2");
    bool force_odm2 = (odm2_env && strcmp(odm2_env, "1") == 0);
    bool disable_odm2 = (odm2_env && strcmp(odm2_env, "0") == 0);
    bool want_odm2 = (!disable_odm2) &&
                     (force_odm2 || mode_ptr->pixclk_khz > DP_ODM2_THRESHOLD_KHZ) &&
                     mode_ptr->h_active >= 1280u && (mode_ptr->h_active & 1u) == 0u;
    const char *dbg_cb = getenv("PHX_HDMI_DEBUG_COLORBAR");
    bool want_cb = (dbg_cb && strcmp(dbg_cb, "1") == 0);
    if (want_odm2 && want_cb) {
        /* Pure DPG1+DPG2 -> OPP1+OPP2 -> ODM1 -> OTG1 -> DP2 colorbar test (skips HUBP1/2 entirely). */
        (void)phx_safe_wr(ops_ptr, REG_DPG1_CONTROL, 0x00661001u);
        (void)phx_safe_wr(ops_ptr, REG_DPG2_CONTROL, 0x00661001u);
        if (out_pitch_px) *out_pitch_px = (mode_ptr->h_active + 63u) & ~63u;
        if (out_cfg) *out_cfg = chosen;
        printf("phxhdmi_dp: PHX_DP_ODM2=1 COLORBAR=1 -> enabled DPG1+DPG2 2-pipe ODM1 colorbars (%ux%u)\n",
               mode_ptr->h_active, mode_ptr->v_active);
    } else if (want_odm2) {
        rc = phx_hubp12_enable_odm2(ops_ptr, mode_ptr, surf_bar_off, g_dp_port->reg_dig_fifo0, out_pitch_px);
        if (rc != 0) {
            fprintf(stderr, "phxhdmi_dp: HUBP1+HUBP2 ODM2 attach failed rc=%d\n", rc);
            (void)phx_hubp1_disable(ops_ptr);
            phx_dp_usbc_teardown(ops_ptr);
            return 6;
        }
        if (out_cfg) *out_cfg = chosen;
    } else {
        rc = phx_hubp1_enable_dig(ops_ptr, mode_ptr, surf_bar_off, g_dp_port->reg_dig_fifo0, out_pitch_px);
        if (rc != 0 && !(want_cb && rc == 17)) {
            fprintf(stderr, "phxhdmi_dp: HUBP1 attach failed rc=%d\n", rc);
            (void)phx_hubp1_disable(ops_ptr);
            phx_dp_usbc_teardown(ops_ptr);
            return 6;
        }
        if (out_cfg) *out_cfg = chosen;
        if (want_cb) {
            (void)phx_safe_wr(ops_ptr, REG_DPG1_CONTROL, 0x00661001u);
            printf("phxhdmi_dp: PHX_HDMI_DEBUG_COLORBAR=1 -> enabled DPG1 colorbars (hubp_rc=%d)\n", rc);
        }
    }
    uint8_t post_st[6] = {0};
    if (dp_dpcd_read(ops_ptr, 0x00200u, post_st, 6u) == 0) {
        printf("phxhdmi_dp: post-bringup DPCD 0x200..0x205 = %02x %02x %02x %02x %02x %02x\n",
               post_st[0], post_st[1], post_st[2], post_st[3], post_st[4], post_st[5]);
    }
    return 0;
}

static void dp_encode_dtd(const HdmiMode *m, uint8_t dtd[18], uint16_t h_mm, uint16_t v_mm) {
    memset(dtd, 0, 18u);
    uint32_t pclk_10khz = (m->pixclk_khz + 5u) / 10u;
    if (pclk_10khz == 0u) pclk_10khz = 14850u;
    if (pclk_10khz > 65535u) pclk_10khz = 65535u;
    uint32_t h_active = m->h_active;
    uint32_t h_blank = (m->h_total > m->h_active) ? (m->h_total - m->h_active) : 160u;
    uint32_t v_active = m->v_active;
    uint32_t v_blank = (m->v_total > m->v_active) ? (m->v_total - m->v_active) : 45u;
    uint32_t h_fp = m->h_fp;
    uint32_t h_sync = m->h_sync;
    uint32_t v_fp = m->v_fp;
    uint32_t v_sync = m->v_sync;

    dtd[0] = (uint8_t)(pclk_10khz & 0xFFu);
    dtd[1] = (uint8_t)((pclk_10khz >> 8) & 0xFFu);
    dtd[2] = (uint8_t)(h_active & 0xFFu);
    dtd[3] = (uint8_t)(h_blank & 0xFFu);
    dtd[4] = (uint8_t)(((h_active >> 4) & 0xF0u) | ((h_blank >> 8) & 0x0Fu));
    dtd[5] = (uint8_t)(v_active & 0xFFu);
    dtd[6] = (uint8_t)(v_blank & 0xFFu);
    dtd[7] = (uint8_t)(((v_active >> 4) & 0xF0u) | ((v_blank >> 8) & 0x0Fu));
    dtd[8] = (uint8_t)(h_fp & 0xFFu);
    dtd[9] = (uint8_t)(h_sync & 0xFFu);
    dtd[10] = (uint8_t)(((v_fp & 0x0Fu) << 4) | (v_sync & 0x0Fu));
    dtd[11] = (uint8_t)((((h_fp >> 8) & 0x03u) << 6) |
                        (((h_sync >> 8) & 0x03u) << 4) |
                        (((v_fp >> 4) & 0x03u) << 2) |
                        ((v_sync >> 4) & 0x03u));
    dtd[12] = (uint8_t)(h_mm & 0xFFu);
    dtd[13] = (uint8_t)(v_mm & 0xFFu);
    dtd[14] = (uint8_t)(((h_mm >> 4) & 0xF0u) | ((v_mm >> 8) & 0x0Fu));
    dtd[15] = 0u;
    dtd[16] = 0u;
    uint8_t flags = 0x18u; /* digital separate sync */
    if (m->v_pol == 0u) flags |= 0x04u;
    if (m->h_pol == 0u) flags |= 0x02u;
    dtd[17] = flags;
}

static void dp_sanitize_edid_for_mode(EdidInfo *edid_ptr, const HdmiMode *active_mode) {
    if (!edid_ptr || !active_mode) return;
    uint8_t blk[128];
    uint16_t h_mm = 600u;
    uint16_t v_mm = 340u;

    if (edid_ptr->valid && edid_ptr->edid_len >= 128u) {
        memcpy(blk, edid_ptr->raw, 128u);
        if (blk[54] != 0u || blk[55] != 0u) {
            uint16_t parsed_h = (uint16_t)blk[66] | (uint16_t)(((uint16_t)blk[68] & 0xF0u) << 4);
            uint16_t parsed_v = (uint16_t)blk[67] | (uint16_t)(((uint16_t)blk[68] & 0x0Fu) << 8);
            if (parsed_h >= 100u && parsed_v >= 100u) {
                h_mm = parsed_h;
                v_mm = parsed_v;
            }
        } else if (blk[21] > 0u && blk[22] > 0u) {
            h_mm = (uint16_t)blk[21] * 10u;
            v_mm = (uint16_t)blk[22] * 10u;
        }
        /* Replace DTD[0] with active_mode so macOS uses it as preferred mode. */
        dp_encode_dtd(active_mode, blk + 54u, h_mm, v_mm);
        /* Drop any secondary DTDs that exceed Pipe 1 / DP limits; keep monitor descriptors. */
        for (uint32_t slot = 1u; slot < 4u; slot++) {
            uint8_t *desc = blk + 54u + slot * 18u;
            if (desc[0] != 0u || desc[1] != 0u) {
                uint32_t pclk_khz = ((uint32_t)desc[0] | ((uint32_t)desc[1] << 8)) * 10u;
                uint32_t ha = (uint32_t)desc[2] | (((uint32_t)desc[4] & 0xF0u) << 4);
                uint32_t va = (uint32_t)desc[5] | (((uint32_t)desc[7] & 0xF0u) << 4);
                HdmiMode tmp_mode;
                memset(&tmp_mode, 0, sizeof(tmp_mode));
                tmp_mode.h_active = ha;
                tmp_mode.v_active = va;
                tmp_mode.pixclk_khz = pclk_khz;
                if (pclk_khz > DP_MODE_MAX_PCLK_KHZ || !dp_mode_fits_pipe1(&tmp_mode)) {
                    memset(desc, 0, 18u);
                    desc[3] = 0x10u; /* dummy descriptor */
                }
            }
        }
        blk[126] = 0u; /* strip extension blocks so CTA/DisplayID cannot inject oversized modes */
    } else {
        /* Synthesize a minimal valid 128-byte external DisplayPort EDID so macOS
         * never falls back to unkn-717 ("AMD Radeon Internal Display", which hides Rotation). */
        memset(blk, 0, sizeof(blk));
        blk[0] = 0x00u; blk[1] = 0xFFu; blk[2] = 0xFFu; blk[3] = 0xFFu;
        blk[4] = 0xFFu; blk[5] = 0xFFu; blk[6] = 0xFFu; blk[7] = 0x00u;
        /* Manufacturer ID "PHX" (P=16, H=8, X=24 -> 0x4118) */
        blk[8] = 0x41u; blk[9] = 0x18u;
        blk[10] = 0x01u; blk[11] = 0x10u; /* product code 0x1001 */
        blk[12] = 0x01u; /* serial */
        blk[16] = 0x01u; blk[17] = 0x24u; /* week 1, year 2026 */
        blk[18] = 0x01u; blk[19] = 0x04u; /* EDID 1.4 */
        blk[20] = 0xA5u; /* digital input, 8-bit, DisplayPort */
        blk[21] = 60u; blk[22] = 34u; /* 60x34 cm */
        blk[23] = 120u; /* gamma 2.2 */
        blk[24] = 0x06u; /* RGB 4:4:4, sRGB, preferred timing in DTD[0] */
        /* Standard sRGB chromaticity coordinates */
        blk[25] = 0xEEu; blk[26] = 0x91u; blk[27] = 0xA3u; blk[28] = 0x54u;
        blk[29] = 0x4Cu; blk[30] = 0x99u; blk[31] = 0x26u; blk[32] = 0x0Fu;
        blk[33] = 0x50u; blk[34] = 0x54u;
        for (uint32_t i = 38u; i < 54u; i++) blk[i] = 0x01u; /* unused standard timings */
        dp_encode_dtd(active_mode, blk + 54u, h_mm, v_mm);
        /* Monitor Name descriptor (0xFC): "USB-C Display" */
        uint8_t *name_desc = blk + 72u;
        name_desc[3] = 0xFCu;
        memcpy(name_desc + 5u, "USB-C Display", 13u);
        /* Dummy descriptors in slots 2 & 3 */
        blk[90u + 3u] = 0x10u;
        blk[108u + 3u] = 0x10u;
        blk[126] = 0u;
    }

    uint32_t sum = 0u;
    for (uint32_t i = 0u; i < 127u; i++) sum += blk[i];
    blk[127] = (uint8_t)((256u - (sum & 0xFFu)) & 0xFFu);

    EdidInfo parsed;
    memset(&parsed, 0, sizeof(parsed));
    if (phx_edid_parse(blk, 128u, &parsed)) {
        *edid_ptr = parsed;
        printf("phxhdmi_dp: sanitized 128 B EDID for %ux%u@%uHz (mfg=%s name=\"%s\")\n",
               active_mode->h_active, active_mode->v_active,
               (active_mode->refresh_mhz + 500u) / 1000u,
               edid_ptr->mfg, edid_ptr->mon_name);
    }
}

static int dp_bringup_common(HwOps *ops_ptr, const HdmiMode *explicit_mode,
                             const char *req_mode_name, bool allow_fallback,
                             const struct phx_hdmi_state *prev_state,
                             uint32_t surf_bar_off, HdmiMode *out_mode,
                             uint32_t *out_pitch_px, EdidInfo *out_edid) {
    if (!ops_ptr) return 1;
    const DpPortHw *port = dp_select_connected_port(ops_ptr);
    if (!port) return 2;
    g_dp_port = port;

    DpAltInfo alt;
    if (!dp_aux2_safe_to_access(ops_ptr, &alt)) return 2;

    DpSinkCaps caps;
    int cap_rc = dp_read_sink_caps(ops_ptr, &caps);
    if (cap_rc != 0) {
        fprintf(stderr, "phxhdmi_dp: DPCD read failed rc=%d\n", cap_rc);
        return 3;
    }
    uint32_t max_kbps = dp_max_link_kbps(&caps, &alt);
    printf("phxhdmi_dp: sink rev=%u.%u max=%s x%u (%u kbps) enh=%u tps3=%u tps4=%u rd_int=%uus\n",
           (caps.rev >> 4) & 0xFu, caps.rev & 0xFu,
           dp_bw_name(caps.max_bw_code), caps.max_lanes, max_kbps,
           caps.enhanced_frame_cap ? 1u : 0u,
           caps.tps3_cap ? 1u : 0u,
           caps.tps4_cap ? 1u : 0u,
           caps.aux_rd_interval_us);

    EdidInfo local_edid;
    memset(&local_edid, 0, sizeof(local_edid));
    uint8_t raw_edid[EDID_MAX_BYTES];
    uint32_t edid_len = 0u;
    if (dp_read_full_edid(ops_ptr, raw_edid, &edid_len) == 0 &&
        phx_edid_parse(raw_edid, edid_len, &local_edid)) {
        printf("phxhdmi_dp: EDID %u B mfg=%s name=\"%s\" dtds=%u\n",
               local_edid.edid_len, local_edid.mfg, local_edid.mon_name, local_edid.dtd_count);
        for (uint32_t di = 0u; di < local_edid.dtd_count && di < 4u; di++) {
            const HdmiMode *dm = &local_edid.dtds[di];
            printf("phxhdmi_dp:   dtd[%u]: %ux%u@%uHz pclk=%ukHz\n",
                   di, dm->h_active, dm->v_active, (dm->refresh_mhz + 500u) / 1000u, dm->pixclk_khz);
        }
    } else if (prev_state && prev_state->edid_len >= 128u && prev_state->edid_len <= EDID_MAX_BYTES &&
               (prev_state->edid_len % 128u) == 0u &&
               phx_edid_parse(prev_state->edid, prev_state->edid_len, &local_edid)) {
        printf("phxhdmi_dp: AUX2 EDID read failed; reused cached %u B EDID\n", local_edid.edid_len);
    } else {
        printf("phxhdmi_dp: AUX2 EDID unavailable; using fallback timing\n");
    }

    HdmiMode target_mode;
    memset(&target_mode, 0, sizeof(target_mode));
    if (explicit_mode != NULL) {
        if (!dp_mode_fits_pipe1(explicit_mode) ||
            (uint64_t)explicit_mode->pixclk_khz * 24ull > (uint64_t)max_kbps) {
            fprintf(stderr, "phxhdmi_dp: requested mode %ux%u@%uHz exceeds DP/Pipe1 limits\n",
                    explicit_mode->h_active, explicit_mode->v_active,
                    (explicit_mode->refresh_mhz + 500u) / 1000u);
            return 4;
        }
        target_mode = *explicit_mode;
    } else if (req_mode_name != NULL && strcmp(req_mode_name, "auto") != 0) {
        bool selected = false;
        /* A saved preset (4k60/2k120/...) is an explicit user preference.  On hotplug
         * allow_fallback is true, but looking only for a DTD whose *name* equals the
         * preset fails: this panel's DTD[0] is 3840x2400 and is rejected by the 32 MiB
         * pipe-1 check, while the 3840x2160 EDID preset is not listed by the sink.
         * Resolve the saved preset through the normal selector (which falls back to
         * phx_find_preset_mode), then still apply the bandwidth/fit validation below. */
        selected = phx_edid_select_mode(&local_edid, req_mode_name, &target_mode);
        if (!selected || !dp_mode_fits_pipe1(&target_mode) ||
            (uint64_t)target_mode.pixclk_khz * 24ull > (uint64_t)max_kbps) {
            if (!allow_fallback) {
                fprintf(stderr, "phxhdmi_dp: mode %s unsupported on current DP sink\n", req_mode_name);
                return 4;
            }
            if (!dp_select_auto_mode(&local_edid, max_kbps, &target_mode)) {
                return 4;
            }
        }
    } else if (!dp_select_auto_mode(&local_edid, max_kbps, &target_mode)) {
        fprintf(stderr, "phxhdmi_dp: no mode fits sink bandwidth (%u kbps)\n", max_kbps);
        return 4;
    }

    /* Always start from a clean inactive DP2/HUBP1 state before training a monitor. */
    if (dp_hubp1_active(ops_ptr)) {
        (void)phx_hubp1_disable(ops_ptr);
    }
    phx_dp_usbc_teardown(ops_ptr);

    DpLinkCfg chosen;
    memset(&chosen, 0, sizeof(chosen));
    bool need_sanitize_edid = false;
    int rc = dp_bringup_with_caps(ops_ptr, &caps, &alt, &target_mode,
                                   surf_bar_off, out_pitch_px, &chosen);
    if (rc != 0 && allow_fallback) {
        /* Try lower-pclk DTDs from the sink's EDID (e.g. 2560x1440@60) before 1080p60. */
        for (uint32_t fi = 0u; rc != 0 && local_edid.valid && fi < local_edid.dtd_count; fi++) {
            const HdmiMode *cand = &local_edid.dtds[fi];
            if (cand->pixclk_khz >= target_mode.pixclk_khz) continue;
            if (!dp_mode_fits_pipe1(cand) ||
                (uint64_t)cand->pixclk_khz * 24ull > (uint64_t)max_kbps) {
                continue;
            }
            printf("phxhdmi_dp: %ux%u@%uHz failed rc=%d; falling back to DTD %ux%u@%uHz\n",
                   target_mode.h_active, target_mode.v_active,
                   (target_mode.refresh_mhz + 500u) / 1000u, rc,
                   cand->h_active, cand->v_active,
                   (cand->refresh_mhz + 500u) / 1000u);
            target_mode = *cand;
            rc = dp_bringup_with_caps(ops_ptr, &caps, &alt, &target_mode,
                                      surf_bar_off, out_pitch_px, &chosen);
            if (rc == 0) {
                need_sanitize_edid = true;
            }
        }
        if (rc != 0 &&
            !(target_mode.h_active == 1920u && target_mode.v_active == 1080u &&
              dp_refresh_close(target_mode.refresh_mhz, 60000u)) &&
            (uint64_t)kMode1080p60.pixclk_khz * 24ull <= (uint64_t)max_kbps) {
            printf("phxhdmi_dp: %ux%u@%uHz failed rc=%d; falling back to 1080p60\n",
                   target_mode.h_active, target_mode.v_active,
                   (target_mode.refresh_mhz + 500u) / 1000u, rc);
            target_mode = kMode1080p60;
            rc = dp_bringup_with_caps(ops_ptr, &caps, &alt, &target_mode,
                                      surf_bar_off, out_pitch_px, &chosen);
            if (rc == 0) {
                need_sanitize_edid = true;
            }
        }
    }
    if (rc != 0) {
        return rc;
    }
    const char *no_edid_env = getenv("PHX_DP_NO_EDID");
    if (no_edid_env && strcmp(no_edid_env, "1") == 0) {
        memset(&local_edid, 0, sizeof(local_edid));
    } else if (need_sanitize_edid || !local_edid.valid ||
               (local_edid.dtd_count > 0u &&
                (local_edid.dtds[0].pixclk_khz > DP_MODE_MAX_PCLK_KHZ ||
                 !dp_mode_fits_pipe1(&local_edid.dtds[0])))) {
        /* Preserve real monitor identity while clamping DTD[0] to the active safe mode
         * (or synthesize a minimal external EDID if AUX2 EDID read failed), so macOS
         * never falls back to unkn-717 ("AMD Radeon Internal Display") and keeps Rotation. */
        dp_sanitize_edid_for_mode(&local_edid, &target_mode);
    }
    if (out_mode) *out_mode = target_mode;
    if (out_edid) *out_edid = local_edid;
    printf("phxhdmi_dp: USB-C DP (%s) bringup OK (%ux%u@%uHz, %s x%u, HUBP1 active)\n",
           g_dp_port->name,
           target_mode.h_active, target_mode.v_active,
           (target_mode.refresh_mhz + 500u) / 1000u,
           dp_bw_name(chosen.bw_code), chosen.lane_count);
    return 0;
}

int phx_dp_usbc_bringup(HwOps *ops_ptr, const char *req_mode_name, bool allow_fallback,
                        const struct phx_hdmi_state *prev_state, uint32_t surf_bar_off,
                        HdmiMode *out_mode, uint32_t *out_pitch_px, EdidInfo *out_edid) {
    return dp_bringup_common(ops_ptr, NULL, req_mode_name, allow_fallback, prev_state,
                             surf_bar_off, out_mode, out_pitch_px, out_edid);
}

int phx_dp_usbc_bringup_exact_mode(HwOps *ops_ptr, const HdmiMode *mode_ptr,
                                   uint32_t surf_bar_off, uint32_t *out_pitch_px,
                                   const struct phx_hdmi_state *prev_state, EdidInfo *out_edid) {
    return dp_bringup_common(ops_ptr, mode_ptr, NULL, false, prev_state,
                             surf_bar_off, NULL, out_pitch_px, out_edid);
}

static void dp_port_teardown(HwOps *ops_ptr, const DpPortHw *port) {
    const DpPortHw *saved = g_dp_port;
    g_dp_port = port;

    if (!dp_symclkc_is_ungated(ops_ptr)) {
        g_dp_port = saved;
        return;
    }

    uint32_t vid_st = phx_safe_rd(ops_ptr, g_dp_port->reg_dp_vid_strm);
    uint32_t fe_en = phx_safe_rd(ops_ptr, g_dp_port->reg_dig_fe_en);
    uint32_t be_en = phx_safe_rd(ops_ptr, g_dp_port->reg_dig_be_en);
    uint32_t be_clk = phx_safe_rd(ops_ptr, g_dp_port->reg_dig_be_clk);
    uint32_t mapper = phx_safe_rd(ops_ptr, g_dp_port->reg_mapper);

    bool vid_active = (vid_st != 0xFFFFFFFFu) &&
                      ((vid_st & (DP_VID_STREAM_ENABLE_MASK | DP_VID_STREAM_STATUS_MASK)) != 0u);
    bool fe_active = (fe_en != 0xFFFFFFFFu) && ((fe_en & 1u) != 0u);
    bool be_active = ((be_en != 0xFFFFFFFFu) && ((be_en & 1u) != 0u)) ||
                     ((be_clk != 0xFFFFFFFFu) && ((be_clk & 0x10u) != 0u));
    bool map_active = (mapper != 0xFFFFFFFFu) && ((mapper & 7u) == DP_DIG_IDX);
    bool dp_was_active = vid_active || fe_active || be_active || map_active;

    if (!dp_was_active) {
        g_dp_port = saved;
        return;
    }

    /* 1. Per enc1_stream_encoder_dp_blank: disable stream deferred to VBLANK,
     *    poll DP_VID_STREAM_STATUS==0, THEN assert DP_STEER_FIFO_RESET. */
    if (vid_active) {
        (void)phx_safe_rmw(ops_ptr, g_dp_port->reg_dp_vid_strm,
                           DP_VID_STREAM_DIS_DEFER_MASK | DP_VID_STREAM_ENABLE_MASK, 0x200u);
        (void)phx_wait_mask_eq(ops_ptr, g_dp_port->reg_dp_vid_strm,
                               DP_VID_STREAM_STATUS_MASK, 0u, 100u, 1100u);
    }
    (void)phx_safe_rmw(ops_ptr, g_dp_port->reg_dp_steer, 0x1u, 0x1u);
    (void)phx_safe_rmw(ops_ptr, g_dp_port->reg_dp_link_cntl, DP_LINK_TRAINING_COMP_MASK, 0u);

    /* 2. Disable DIG FIFO / front-end before stopping OTG1. */
    (void)phx_safe_rmw(ops_ptr, g_dp_port->reg_dig_fifo0, 1u, 0u);
    (void)phx_safe_rmw(ops_ptr, g_dp_port->reg_dig_fe_en, 1u, 0u);
    (void)phx_safe_rmw(ops_ptr, g_dp_port->reg_dig_fe_clk, 0x10u, 0u);
    (void)phx_safe_rmw(ops_ptr, g_dp_port->reg_dig_be_cntl, 0x00007F00u, 0u);

    /* 3. Stop Pipe 1 OTG1/VTG1/ODM1/DPG1/OPP1 only if HDMI does NOT currently own Pipe 1. */
    if (!phx_hdmi_link_is_active(ops_ptr)) {
        if ((phx_safe_rd(ops_ptr, REG_ODM1_DATA_SOURCE_SELECT) & 3u) != 0u) {
            (void)phx_safe_wr(ops_ptr, REG_DPG2_CONTROL, 0u);
            (void)phx_safe_rmw(ops_ptr, REG_OPP_PIPE2_CONTROL, 1u, 0u);
            (void)phx_safe_rmw(ops_ptr, REG_ODM1_WIDTH_CONTROL, 0x1FFFu, 0u);
            (void)phx_safe_rmw(ops_ptr, REG_OTG1_H_TIMING_CNTL, 3u, 0u);
            (void)phx_safe_rmw(ops_ptr, REG_OTG_PIXEL_RATE_DIV, MASK_OTG_PIXEL_RATE_DIV_OTG1, 3u << 4);
        }
        (void)phx_safe_wr(ops_ptr, REG_ODM1_DATA_SOURCE_SELECT, 0xFFFF0000u);
        (void)phx_safe_wr(ops_ptr, REG_ODM1_MEMORY_CONFIG, 0u);
        (void)phx_safe_rmw(ops_ptr, REG_OTG1_CONTROL, 1u, 0u);
        (void)phx_safe_rmw(ops_ptr, REG_VTG1_CONTROL, 0x80000000u, 0u);
        (void)phx_wait_mask_eq(ops_ptr, REG_OTG1_CLOCK_CONTROL, 0x00010000u, 0u, 10u, 10000u);
        if ((phx_safe_rd(ops_ptr, REG_ODM1_INPUT_GLOBAL_CONTROL) & 0x00000400u) != 0u) {
            (void)phx_safe_rmw(ops_ptr, REG_ODM1_INPUT_GLOBAL_CONTROL, 0x00001000u, 0x00001000u);
        }
        (void)phx_safe_rmw(ops_ptr, REG_OTG1_CLOCK_CONTROL, 3u, 0u);
        (void)phx_safe_rmw(ops_ptr, REG_ODM1_INPUT_CLOCK_CONTROL, 3u, 0u);
        (void)phx_safe_wr(ops_ptr, REG_DPG1_CONTROL, 0u);
        (void)phx_safe_wr(ops_ptr, REG_DPG1_COLOUR_R_CR, 0u);
        (void)phx_safe_wr(ops_ptr, REG_DPG1_COLOUR_G_Y, 0u);
        (void)phx_safe_wr(ops_ptr, REG_DPG1_COLOUR_B_CB, 0u);
        (void)phx_safe_wr(ops_ptr, REG_DPG1_RAMP_CONTROL, 0u);
        (void)phx_safe_rmw(ops_ptr, REG_OPP_PIPE1_CONTROL, 1u, 0u);
    }

    /* 4. Disable UNIPHY transmitter via DMCUB before disabling BE/SYMCLK. */
    if (be_active) {
        uint8_t cmd_tx_off[64];
        dp_build_tx_cmd(cmd_tx_off, ATOM_TX_ACTION_DISABLE, ATOM_MODE_DP, 0u, 0u);
        (void)dp_dmub_send(ops_ptr, "DP_TX_DISABLE", cmd_tx_off, 500u, false);
    }
    (void)phx_safe_rmw(ops_ptr, g_dp_port->reg_dig_be_clk, 0x10u, 0u);
    (void)phx_safe_rmw(ops_ptr, g_dp_port->reg_mapper, 7u, 0u);
    (void)phx_safe_rmw(ops_ptr, g_dp_port->reg_symclk_en, 0x00000711u, 0u);

    /* 5. Disable DP_DTO1 when HDMI is not active. Never clear DCCG_GATE_DISABLE_CNTL2/5 back to 0! */
    if (!phx_hdmi_link_is_active(ops_ptr)) {
        (void)phx_safe_rmw(ops_ptr, REG_OTG1_PIXEL_RATE_CNTL, 0x00003018u, 0u);
    }
    ops_ptr->delay_us(ops_ptr->ctx_ptr, 10000u);
    g_dp_port = saved;
}

void phx_dp_usbc_teardown(HwOps *ops_ptr) {
    if (!ops_ptr) return;

    /* Invariant: NEVER stop DP/DIG/OTG1/SYMCLK while HUBP1 is still scanning out. */
    if (dp_hubp1_active(ops_ptr)) {
        (void)phx_hubp1_disable(ops_ptr);
    }
    dp_port_teardown(ops_ptr, &kDpPorts[0]);
    dp_port_teardown(ops_ptr, &kDpPorts[1]);
}

void phx_dp_usbc_print_status(const HwOps *ops_ptr) {
    if (!ops_ptr) return;
    uint32_t hpd_y = phx_safe_rd(ops_ptr, REG_DC_GPIO_HPD_Y);
    printf("== USB-C DP Alt Mode (usbc0 + usbc1 active) ==\n");
    printf("  DTO0(ctl=0x%08x mod=%u) DTO1(ctl=0x%08x ph=%u mod=%u)\n",
           phx_safe_rd(ops_ptr, REG_OTG0_PIXEL_RATE_CNTL),
           phx_safe_rd(ops_ptr, REG_DP_DTO0_MODULO),
           phx_safe_rd(ops_ptr, REG_OTG1_PIXEL_RATE_CNTL),
           phx_safe_rd(ops_ptr, REG_DP_DTO1_PHASE),
           phx_safe_rd(ops_ptr, REG_DP_DTO1_MODULO));
    const DpPortHw *saved = g_dp_port;
    for (size_t i = 0u; i < 2u; i++) {
        g_dp_port = &kDpPorts[i];
        uint32_t hpd_st = phx_safe_rd(ops_ptr, g_dp_port->reg_hpd_int);
        uint32_t ddc_mask = phx_safe_rd(ops_ptr, g_dp_port->reg_ddc_mask);
        printf("  %s(bit%u)=%u HPD_INT=0x%08x DDC_MASK=0x%08x(aux=%u)\n",
               g_dp_port->name, g_dp_port->hpd_bit,
               (hpd_y != 0xFFFFFFFFu) ? ((hpd_y >> g_dp_port->hpd_bit) & 1u) : 0u,
               hpd_st, ddc_mask,
               (ddc_mask != 0xFFFFFFFFu && (ddc_mask & AUX_PAD_MODE_MASK) != 0u) ? 1u : 0u);
        if (dp_symclkc_is_ungated(ops_ptr)) {
            uint32_t fifo0 = phx_safe_rd(ops_ptr, g_dp_port->reg_dig_fifo0);
            printf("    %s MAP=%u FE_EN=%u BE_EN=%u VID_STRM=0x%08x LINK=0x%08x CFG=0x%x FRM=0x%08x SCR=0x%08x STR=0x%08x M=0x%x %s=0x%08x FIFO0=0x%08x(err=%u)\n",
                   g_dp_port->dig_name,
                   phx_safe_rd(ops_ptr, g_dp_port->reg_mapper) & 7u,
                   phx_safe_rd(ops_ptr, g_dp_port->reg_dig_fe_en) & 1u,
                   phx_safe_rd(ops_ptr, g_dp_port->reg_dig_be_en) & 1u,
                   phx_safe_rd(ops_ptr, g_dp_port->reg_dp_vid_strm),
                   phx_safe_rd(ops_ptr, g_dp_port->reg_dp_link_cntl),
                   phx_safe_rd(ops_ptr, g_dp_port->reg_dp_cfg),
                   phx_safe_rd(ops_ptr, g_dp_port->reg_dp_framing),
                   phx_safe_rd(ops_ptr, g_dp_port->reg_dp_scram),
                   phx_safe_rd(ops_ptr, g_dp_port->reg_dp_steer),
                   phx_safe_rd(ops_ptr, g_dp_port->reg_dp_vid_m) & 0xFFFFFFu,
                   g_dp_port->sym_name,
                   phx_safe_rd(ops_ptr, g_dp_port->reg_symclk_en),
                   fifo0, (fifo0 >> 28) & 3u);
        } else {
            uint32_t sym_en = phx_safe_rd(ops_ptr, g_dp_port->reg_symclk_en);
            printf("    %s=0x%08x (gated/off); skipped %s readback safely\n",
                   g_dp_port->sym_name, sym_en, g_dp_port->dig_name);
        }
    }
    g_dp_port = saved;
}

