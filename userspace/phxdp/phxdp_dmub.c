/*
 * phxdp_dmub.c — DMCUB INBOX1 transport & DP command builders for DCN 3.5.
 * Matches the proven sequence in userspace/phxhdmi/phxhdmi_link.c and
 * the official structs in Linux amdgpu dmub/inc/dmub_cmd.h.
 */
#include "phxdp_common.h"

#include <stdio.h>
#include <string.h>

/* Verified hardware port map on Mechrevo XingYao 14 (Strix Point / Radeon 880M) */
const DpPortProfile kDpPortUsbc0 = {
    .name = "usbc0-uniphyc",
    .phy_id = 2u,
    .dig_idx = 2u,
    .pll_id = 22u,
    .hpd_idx = 3u,
    .hpd_gpio_bit = 16u,
    .crtc_idx = 1u,
};

const DpPortProfile kDpPortUsbc1 = {
    .name = "usbc1-uniphyd",
    .phy_id = 3u,
    .dig_idx = 3u,
    .pll_id = 23u,
    .hpd_idx = 4u,
    .hpd_gpio_bit = 24u,
    .crtc_idx = 1u,
};

const DpPortProfile *phxdp_profile_by_phy(uint8_t phy_id) {
    if (phy_id == 2u) return &kDpPortUsbc0;
    if (phy_id == 3u) return &kDpPortUsbc1;
    return NULL;
}

const DpPortProfile *phxdp_autodetect_port(const DpHwOps *ops, uint32_t *out_hpd_y) {
    uint32_t hpd_y = 0;
    if (!ops || ops->rreg32(ops->ctx, REG_DC_GPIO_HPD_Y, &hpd_y) != 0) {
        return NULL;
    }
    if (out_hpd_y) *out_hpd_y = hpd_y;
    if ((hpd_y >> kDpPortUsbc0.hpd_gpio_bit) & 1u) return &kDpPortUsbc0;
    if ((hpd_y >> kDpPortUsbc1.hpd_gpio_bit) & 1u) return &kDpPortUsbc1;
    return NULL;
}

int phxdp_dmub_check_outbox1(const DpHwOps *ops, uint32_t *out_base,
                             uint32_t *out_size) {
    uint32_t base = 0, size = 0;
    if (!ops) return -1;
    if (ops->rreg32(ops->ctx, REG_DMCUB_OUTBOX1_BASE, &base) != 0) return -2;
    if (ops->rreg32(ops->ctx, REG_DMCUB_OUTBOX1_SIZE, &size) != 0) return -2;
    if (out_base) *out_base = base;
    if (out_size) *out_size = size;
    if (base == 0u || size < 64u) return -3;
    return 0;
}

int phxdp_dmub_check_ring(const DpHwOps *ops, uint64_t *out_ring_off,
                          uint32_t *out_size, uint32_t *out_wptr) {
    uint32_t cntl = 0, scratch0 = 0, r4_lo = 0, r4_hi = 0;
    uint32_t in_base = 0, in_size = 0, wptr = 0, rptr = 0;

    if (!ops) return -1;
    if (ops->rreg32(ops->ctx, REG_DMCUB_CNTL, &cntl) != 0) return -2;
    ops->rreg32(ops->ctx, REG_DMCUB_SCRATCH0, &scratch0);
    if ((cntl & 0x00010000u) == 0u || (scratch0 & 2u) == 0u) {
        fprintf(stderr, "phxdp: DMCUB not ready (CNTL=0x%08x SCRATCH0=0x%08x)\n",
                cntl, scratch0);
        return -3;
    }

    ops->rreg32(ops->ctx, REG_DMCUB_R4_OFF, &r4_lo);
    ops->rreg32(ops->ctx, REG_DMCUB_R4_OFF_HI, &r4_hi);
    ops->rreg32(ops->ctx, REG_DMCUB_INBOX1_BASE, &in_base);
    ops->rreg32(ops->ctx, REG_DMCUB_INBOX1_SIZE, &in_size);
    ops->rreg32(ops->ctx, REG_DMCUB_INBOX1_WPTR, &wptr);
    ops->rreg32(ops->ctx, REG_DMCUB_INBOX1_RPTR, &rptr);

    uint64_t r4_mc = ((uint64_t)r4_hi << 32) | (uint64_t)r4_lo;
    if (in_size < 256u || in_size > 65536u || (in_size % 64u) != 0u ||
        wptr >= in_size || rptr >= in_size || (wptr % 64u) != 0u ||
        in_base < 0x80000000u || r4_mc < ops->fb_mc_base) {
        fprintf(stderr, "phxdp: invalid INBOX1 ring (base=0x%08x size=0x%x wptr=0x%x rptr=0x%x r4=0x%llx)\n",
                in_base, in_size, wptr, rptr, (unsigned long long)r4_mc);
        return -4;
    }

    uint64_t ring_off = (r4_mc - ops->fb_mc_base) + (uint64_t)(in_base - 0x80000000u);
    if (ring_off + in_size > ops->fb_size) {
        fprintf(stderr, "phxdp: INBOX1 out of FB carveout (off=0x%llx)\n",
                (unsigned long long)ring_off);
        return -5;
    }

    if (out_ring_off) *out_ring_off = ring_off;
    if (out_size) *out_size = in_size;
    if (out_wptr) *out_wptr = wptr;
    return 0;
}

int phxdp_dmub_send_cmd(const DpHwOps *ops, const char *label,
                        uint8_t cmd_buf[64], uint32_t timeout_ms,
                        bool read_back_slot) {
    uint64_t ring_off = 0;
    uint32_t in_size = 0, wptr = 0, rptr = 0;
    int rc = phxdp_dmub_check_ring(ops, &ring_off, &in_size, &wptr);
    if (rc != 0) return rc;

    /* Wait until DMCUB is idle (RPTR == WPTR) */
    bool idle = false;
    for (uint32_t i = 0; i < 1000u; i++) {
        ops->rreg32(ops->ctx, REG_DMCUB_INBOX1_RPTR, &rptr);
        if (rptr == wptr) {
            idle = true;
            break;
        }
        ops->delay_us(100u);
    }
    if (!idle) {
        fprintf(stderr, "phxdp: DMCUB busy before %s (wptr=0x%x rptr=0x%x)\n",
                label, wptr, rptr);
        return -6;
    }

    uint64_t slot_off = ring_off + wptr;
    for (uint32_t i = 0; i < 16u; i++) {
        if (ops->vram_wr32(ops->ctx, slot_off + i * 4u, phxdp_get_le32(cmd_buf + i * 4u)) != 0) {
            return -7;
        }
    }
    for (uint32_t i = 0; i < 16u; i++) {
        uint32_t got = 0;
        if (ops->vram_rd32(ops->ctx, slot_off + i * 4u, &got) != 0 ||
            got != phxdp_get_le32(cmd_buf + i * 4u)) {
            fprintf(stderr, "phxdp: VRAM flush mismatch on %s word %u\n", label, i);
            return -8;
        }
    }

    uint32_t next_wptr = (wptr + 64u) % in_size;
    if (ops->wreg32(ops->ctx, REG_DMCUB_INBOX1_WPTR, next_wptr) != 0) {
        return -9;
    }

    uint32_t max_tries = (timeout_ms == 0u ? 200u : timeout_ms) * 10u;
    bool done = false;
    for (uint32_t i = 0; i < max_tries; i++) {
        ops->rreg32(ops->ctx, REG_DMCUB_INBOX1_RPTR, &rptr);
        if (rptr == next_wptr) {
            done = true;
            break;
        }
        ops->delay_us(100u);
    }
    if (!done) {
        fprintf(stderr, "phxdp: DMCUB %s timeout (want=0x%x got=0x%x)\n",
                label, next_wptr, rptr);
        return -10;
    }

    if (read_back_slot) {
        for (uint32_t i = 0; i < 16u; i++) {
            uint32_t w = 0;
            if (ops->vram_rd32(ops->ctx, slot_off + i * 4u, &w) != 0) return -11;
            phxdp_put_le32(cmd_buf + i * 4u, w);
        }
    }
    return 0;
}

int phxdp_dmub_query_dp_alt(const DpHwOps *ops, uint8_t phy_id, DpAltStatus *out) {
    uint8_t cmd[64];
    memset(cmd, 0, sizeof(cmd));
    uint32_t hdr = (uint32_t)DMUB_CMD_VBIOS |
                   ((uint32_t)DMUB_SUB_QUERY_DP_ALT << 8) |
                   DMUB_HDR_RET_STATUS |
                   (4u << 24);
    phxdp_put_le32(cmd, hdr);
    cmd[4] = phy_id;

    int rc = phxdp_dmub_send_cmd(ops, "QUERY_DP_ALT", cmd, 200u, true);
    if (rc != 0) return rc;

    if (out) {
        out->phy_id = cmd[4];
        out->is_usb = cmd[5];
        out->is_dp_alt_disable = cmd[6];
        out->is_dp4 = cmd[7];
    }
    return 0;
}

void phxdp_build_set_pixel_clock_dp(uint8_t cmd[64], const DpPortProfile *p,
                                    uint32_t pixclk_khz, bool power_down) {
    memset(cmd, 0, 64u);
    uint32_t hdr = (uint32_t)DMUB_CMD_VBIOS |
                   ((uint32_t)DMUB_SUB_SET_PIXEL_CLOCK << 8) |
                   (16u << 24);
    phxdp_put_le32(cmd, hdr);
    uint8_t *b = cmd + 4u;
    if (power_down) {
        phxdp_put_le32(b + 0u, 0u);
        b[4] = p->pll_id;
        b[7] = 0x01u;
        b[8] = ATOM_CRTC_INVALID;
    } else {
        phxdp_put_le32(b + 0u, pixclk_khz * 10u);
        b[4] = p->pll_id;
        b[5] = ATOM_ENC_OBJ_INTERNAL_UNIPHY;
        b[6] = ATOM_MODE_DP;
        b[7] = 0x00u;
        b[8] = p->crtc_idx;
    }
}

void phxdp_build_digx_encoder_dp(uint8_t cmd[64], const DpPortProfile *p,
                                 const DpLinkConfig *cfg, uint32_t pixclk_khz) {
    memset(cmd, 0, 64u);
    uint32_t hdr = (uint32_t)DMUB_CMD_VBIOS |
                   ((uint32_t)DMUB_SUB_DIGX_ENCODER << 8) |
                   (12u << 24);
    phxdp_put_le32(cmd, hdr);
    uint8_t *b = cmd + 4u;
    b[0] = p->dig_idx;
    b[1] = ATOM_ENC_CMD_STREAM_SETUP;
    b[2] = ATOM_MODE_DP;
    b[3] = cfg->lane_count;
    phxdp_put_le32(b + 4u, pixclk_khz / 10u);
    b[8] = 0u; /* color depth 8bpc default */
    b[9] = 0u;
}

void phxdp_build_tx_control_dp(uint8_t cmd[64], const DpPortProfile *p,
                               uint8_t action, uint8_t lanes,
                               uint32_t symclk_10khz, uint8_t dp_laneset) {
    memset(cmd, 0, 64u);
    /* Matches struct dmub_dig_transmitter_control_data_v1_7 (60 bytes payload) */
    uint32_t hdr = (uint32_t)DMUB_CMD_VBIOS |
                   ((uint32_t)DMUB_SUB_DIG1_TRANSMITTER << 8) |
                   (60u << 24);
    phxdp_put_le32(cmd, hdr);
    uint8_t *b = cmd + 4u;
    b[0] = p->phy_id;
    b[1] = action;
    b[2] = (action == ATOM_TX_ACTION_SETUP_VSEMPH) ? dp_laneset : ATOM_MODE_DP;
    b[3] = lanes;
    phxdp_put_le32(b + 4u, symclk_10khz);
    b[8] = p->hpd_idx;
    b[9] = (uint8_t)(1u << p->dig_idx);
    b[10] = ATOM_CONN_OBJ_DISPLAYPORT;
    b[11] = 0u; /* HPO instance 0 for DP 8b/10b */
}
