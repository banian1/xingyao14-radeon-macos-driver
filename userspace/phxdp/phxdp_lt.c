/*
 * phxdp_lt.c — VESA DisplayPort 1.4 Link Training engine (CR + EQ)
 * Uses DMCUB_INBOX1 for PHY/transmitter control and DMUB-proxied DP-AUX for DPCD.
 */
#include "phxdp_common.h"

#include <stdio.h>
#include <string.h>

uint32_t phxdp_bw_code_to_symclk_10khz(uint8_t bw_code) {
    switch (bw_code) {
    case DP_LINK_BW_1_62: return 16200u;
    case DP_LINK_BW_2_70: return 27000u;
    case DP_LINK_BW_5_40: return 54000u;
    case DP_LINK_BW_8_10: return 81000u;
    default:              return 0u;
    }
}

uint32_t phxdp_effective_link_kbps(uint8_t bw_code, uint8_t lanes) {
    /* 8b/10b encoding: effective byte rate = (symclk_10khz * 10) kB/s per lane */
    uint32_t sym_10khz = phxdp_bw_code_to_symclk_10khz(bw_code);
    if (sym_10khz == 0u || (lanes != 1u && lanes != 2u && lanes != 4u)) return 0u;
    return sym_10khz * 10u * 8u * (uint32_t)lanes;
}

const char *phxdp_bw_name(uint8_t bw_code) {
    switch (bw_code) {
    case DP_LINK_BW_1_62: return "RBR (1.62 Gbps)";
    case DP_LINK_BW_2_70: return "HBR (2.70 Gbps)";
    case DP_LINK_BW_5_40: return "HBR2 (5.40 Gbps)";
    case DP_LINK_BW_8_10: return "HBR3 (8.10 Gbps)";
    default:              return "unknown";
    }
}

bool phxdp_select_link_config(const DpSinkCaps *caps, const DpAltStatus *alt,
                              uint32_t required_pixclk_khz, uint8_t bpc,
                              DpLinkConfig *out) {
    if (!caps || !out || caps->max_lanes == 0u || required_pixclk_khz == 0u) return false;
    if (bpc == 0u) bpc = 8u;

    uint8_t max_lanes = caps->max_lanes;
    if (alt && alt->is_usb && !alt->is_dp4 && max_lanes > 2u) {
        max_lanes = 2u; /* 2-lane USB-C DP Alt Mode */
    }
    if (max_lanes > 4u) max_lanes = 4u;

    /* Required uncompressed RGB stream bitrate in kbps = pixclk_khz * 3 * bpc */
    uint64_t req_kbps = (uint64_t)required_pixclk_khz * 3ull * (uint64_t)bpc;

    static const uint8_t kRates[] = {
        DP_LINK_BW_1_62, DP_LINK_BW_2_70, DP_LINK_BW_5_40, DP_LINK_BW_8_10
    };
    static const uint8_t kLanes[] = {1u, 2u, 4u};

    for (size_t li = 0; li < sizeof(kLanes); li++) {
        uint8_t l = kLanes[li];
        if (l > max_lanes) continue;
        for (size_t ri = 0; ri < sizeof(kRates); ri++) {
            uint8_t r = kRates[ri];
            if (r > caps->max_bw_code) continue;
            uint32_t eff = phxdp_effective_link_kbps(r, l);
            if ((uint64_t)eff >= req_kbps) {
                out->bw_code = r;
                out->lane_count = l;
                out->link_kbps = eff;
                out->symclk_10khz = phxdp_bw_code_to_symclk_10khz(r);
                return true;
            }
        }
    }
    return false;
}

static bool lanes_cr_done(const uint8_t st[2], uint8_t lanes) {
    for (uint8_t i = 0; i < lanes; i++) {
        uint8_t nib = (st[i / 2u] >> ((i & 1u) * 4u)) & 0x0Fu;
        if ((nib & DP_LANE_CR_DONE) == 0u) return false;
    }
    return true;
}

static bool lanes_eq_done(const uint8_t st[3], uint8_t lanes) {
    for (uint8_t i = 0; i < lanes; i++) {
        uint8_t nib = (st[i / 2u] >> ((i & 1u) * 4u)) & 0x0Fu;
        uint8_t need = DP_LANE_CR_DONE | DP_LANE_CHANNEL_EQ_DONE | DP_LANE_SYMBOL_LOCKED;
        if ((nib & need) != need) return false;
    }
    return (st[2] & DP_INTERLANE_ALIGN_DONE) != 0u;
}

static void apply_adjust_request(const uint8_t adj[2], uint8_t lanes, uint8_t set[4]) {
    for (uint8_t i = 0; i < lanes; i++) {
        uint8_t nib = (adj[i / 2u] >> ((i & 1u) * 4u)) & 0x0Fu;
        uint8_t vs = nib & 0x03u;
        uint8_t pe = (nib >> 2u) & 0x03u;
        uint8_t v = (uint8_t)(vs | (pe << DP_TRAIN_PRE_EMPHASIS_SHIFT));
        if (vs == 3u) v |= DP_TRAIN_MAX_SWING_REACHED;
        if (pe == 3u) v |= DP_TRAIN_MAX_PRE_EMPH_REACHED;
        set[i] = v;
    }
}

/* Official DCN 3.5 DP2 (UNIPHY_C) training registers from dcn_3_5_0_offset.h */
#define REG_DP2_DP_LINK_CNTL                 0x5826u
#define REG_DP2_DP_DPHY_TRAINING_PATTERN_SEL 0x5836u
#define DP_LINK_TRAINING_COMPLETE_MASK       0x00000010u

static void set_hw_training_complete(const DpHwOps *ops, const DpPortProfile *port, bool done) {
    if (port->phy_id != 2u || ops->mock_aux) {
        /* Mock/non-DP2 guard */
        if (port->phy_id != 2u) return;
    }
    uint32_t v = 0;
    if (ops->rreg32(ops->ctx, REG_DP2_DP_LINK_CNTL, &v) != 0) return;
    if (done) v |= DP_LINK_TRAINING_COMPLETE_MASK;
    else      v &= ~DP_LINK_TRAINING_COMPLETE_MASK;
    (void)ops->wreg32(ops->ctx, REG_DP2_DP_LINK_CNTL, v);
}

static void set_hw_training_pattern(const DpHwOps *ops, const DpPortProfile *port, uint32_t pat_idx) {
    if (port->phy_id != 2u) return;
    /* Exact dcn10_link_encoder_set_dp_phy_pattern_training_pattern sequence */
    (void)ops->wreg32(ops->ctx, REG_DP2_DP_DPHY_TRAINING_PATTERN_SEL, pat_idx);
    set_hw_training_complete(ops, port, false);
}

static int dmub_set_vswing(const DpHwOps *ops, const DpPortProfile *port,
                           const DpLinkConfig *cfg, uint8_t laneset0) {
    uint8_t cmd[64];
    phxdp_build_tx_control_dp(cmd, port, ATOM_TX_ACTION_SETUP_VSEMPH,
                              cfg->lane_count, cfg->symclk_10khz, laneset0);
    return phxdp_dmub_send_cmd(ops, "DP_VSWING", cmd, 200u, false);
}

int phxdp_link_train(const DpHwOps *ops, const DpPortProfile *port,
                     const DpSinkCaps *caps, const DpLinkConfig *cfg,
                     uint8_t out_laneset[4]) {
    if (!ops || !port || !caps || !cfg) return -1;
    uint8_t aux_inst = port->phy_id;
    uint8_t lanes = cfg->lane_count;
    uint8_t laneset[4] = {0, 0, 0, 0};

    /* 1. Wake sink (DPCD 0x600 = D0) */
    uint8_t pwr = 0x01u;
    int rc = phxdp_dpcd_write(ops, aux_inst, DPCD_SET_POWER, &pwr, 1u);
    if (rc != 0) return rc;

    /* 2. Enable transmitter via DMCUB */
    uint8_t cmd[64];
    phxdp_build_tx_control_dp(cmd, port, ATOM_TX_ACTION_ENABLE,
                              lanes, cfg->symclk_10khz, 0u);
    rc = phxdp_dmub_send_cmd(ops, "DP_TX_ENABLE", cmd, 300u, false);
    if (rc != 0) return rc;

    /* 3. Program LINK_BW_SET and LANE_COUNT_SET (enhanced framing if supported) */
    uint8_t link_cfg[2] = {
        cfg->bw_code,
        (uint8_t)(lanes | (caps->enhanced_frame_cap ? 0x80u : 0x00u)),
    };
    rc = phxdp_dpcd_write(ops, aux_inst, DPCD_LINK_BW_SET, link_cfg, 2u);
    if (rc != 0) return rc;

    /* 4. Clock Recovery (TPS1) — drive GPU DP2 HW pattern AND notify sink */
    set_hw_training_pattern(ops, port, 0u); /* TPS1 = index 0 */
    uint8_t tp1 = DP_TRAINING_PATTERN_1 | DP_LINK_SCRAMBLING_DISABLE;
    rc = phxdp_dpcd_write(ops, aux_inst, DPCD_TRAINING_PATTERN_SET, &tp1, 1u);
    if (rc != 0) return rc;

    bool cr_ok = false;
    uint8_t prev_vs = 0xFFu;
    int same_vs_tries = 0;

    for (int iter = 0; iter < 10; iter++) {
        rc = dmub_set_vswing(ops, port, cfg, laneset[0]);
        if (rc != 0) return rc;
        rc = phxdp_dpcd_write(ops, aux_inst, DPCD_TRAINING_LANE0_SET, laneset, lanes);
        if (rc != 0) return rc;

        ops->delay_us(100u);
        uint8_t st[6] = {0}; /* 0x202..0x207 */
        rc = phxdp_dpcd_read(ops, aux_inst, DPCD_LANE0_1_STATUS, st, sizeof(st));
        if (rc != 0) return rc;

        if (lanes_cr_done(st, lanes)) {
            cr_ok = true;
            break;
        }
        uint8_t cur_vs = laneset[0] & 0x03u;
        if (cur_vs == 3u) break;
        if (cur_vs == prev_vs) {
            same_vs_tries++;
            if (same_vs_tries >= 5) break;
        } else {
            prev_vs = cur_vs;
            same_vs_tries = 1;
        }
        apply_adjust_request(&st[4], lanes, laneset);
    }
    if (!cr_ok) {
        uint8_t off = DP_TRAINING_PATTERN_DISABLE;
        (void)phxdp_dpcd_write(ops, aux_inst, DPCD_TRAINING_PATTERN_SET, &off, 1u);
        return -50;
    }

    /* 5. Channel Equalization (TPS4 > TPS3 > TPS2) — drive GPU DP2 HW pattern AND notify sink */
    uint8_t eq_pat = DP_TRAINING_PATTERN_2;
    uint32_t hw_eq_idx = 1u; /* TPS2 = index 1 */
    if (caps->tps4_cap && cfg->bw_code >= DP_LINK_BW_8_10) {
        eq_pat = DP_TRAINING_PATTERN_4;
        hw_eq_idx = 3u;
    } else if (caps->tps3_cap && cfg->bw_code >= DP_LINK_BW_5_40) {
        eq_pat = DP_TRAINING_PATTERN_3;
        hw_eq_idx = 2u;
    }
    set_hw_training_pattern(ops, port, hw_eq_idx);
    uint8_t eq_byte = (eq_pat == DP_TRAINING_PATTERN_4)
                          ? eq_pat
                          : (uint8_t)(eq_pat | DP_LINK_SCRAMBLING_DISABLE);
    rc = phxdp_dpcd_write(ops, aux_inst, DPCD_TRAINING_PATTERN_SET, &eq_byte, 1u);
    if (rc != 0) return rc;

    bool eq_ok = false;
    uint8_t last_st[6] = {0};
    for (int iter = 0; iter < 5; iter++) {
        rc = dmub_set_vswing(ops, port, cfg, laneset[0]);
        if (rc != 0) return rc;
        rc = phxdp_dpcd_write(ops, aux_inst, DPCD_TRAINING_LANE0_SET, laneset, lanes);
        if (rc != 0) return rc;

        ops->delay_us(400u);
        uint8_t st[6] = {0};
        rc = phxdp_dpcd_read(ops, aux_inst, DPCD_LANE0_1_STATUS, st, sizeof(st));
        if (rc != 0) return rc;
        memcpy(last_st, st, sizeof(last_st));

        if (!lanes_cr_done(st, lanes)) break;
        if (lanes_eq_done(st, lanes)) {
            eq_ok = true;
            break;
        }
        apply_adjust_request(&st[4], lanes, laneset);
    }

    /* Always clear training pattern at the end and mark HW training complete on success */
    uint8_t tp_off = DP_TRAINING_PATTERN_DISABLE;
    (void)phxdp_dpcd_write(ops, aux_inst, DPCD_TRAINING_PATTERN_SET, &tp_off, 1u);
    if (!eq_ok) {
        fprintf(stderr, "phxdp: EQ failed (CR=OK pat=TPS%u last_st=%02x %02x %02x adj=%02x %02x)\n",
                (unsigned)eq_pat, last_st[0], last_st[1], last_st[2], last_st[4], last_st[5]);
        return -51;
    }
    set_hw_training_complete(ops, port, true);

    if (out_laneset) memcpy(out_laneset, laneset, 4u);
    return 0;
}
