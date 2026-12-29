/*
 * phxdp_aux.c — DMUB-proxied DP-AUX, DPCD, and EDID parser.
 * NEVER touches DP_AUX1..4 MMIO registers (0x542C..0x548F).
 */
#include "phxdp_common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int phxdp_aux_xfer(const DpHwOps *ops, uint8_t aux_inst,
                   bool is_i2c, uint8_t action, uint32_t addr,
                   uint8_t len, const uint8_t *wdata, uint8_t *rdata) {
    if (!ops || len > 16u) return -1;

    /* Offline unit-test mock hook */
    if (ops->mock_aux) {
        return ops->mock_aux(ops->ctx, is_i2c ? 1u : 0u, action,
                             addr, len, wdata, rdata);
    }

    /* Live path: require OUTBOX1 ring to be initialized before issuing DMUB_CMD__DP_AUX_ACCESS */
    uint32_t ob_base = 0, ob_size = 0;
    if (phxdp_dmub_check_outbox1(ops, &ob_base, &ob_size) != 0) {
        fprintf(stderr, "phxdp: DMCUB OUTBOX1 is not configured (base=0x%08x size=0x%x); "
                        "cannot receive DMUB_OUT_CMD__DP_AUX_REPLY yet.\n",
                ob_base, ob_size);
        return -20;
    }

    /* Exact layout from amdgpu drivers/gpu/drm/amd/display/dc/core/dc.c lines 6937..6981 */
    uint8_t cmd[64];
    memset(cmd, 0, sizeof(cmd));
    uint32_t hdr = (uint32_t)DMUB_CMD_DP_AUX_ACCESS; /* payload_bytes = 0 */
    phxdp_put_le32(cmd, hdr);

    uint8_t *b = cmd + 4u;
    const char *env_acq = getenv("PHXDP_ACQ");
    const char *env_dpia = getenv("PHXDP_DPIA");
    b[0] = aux_inst;
    b[1] = (env_acq && env_acq[0] == '1') ? 1u : 0u; /* manual_acq_rel_enable */
    b[2] = 0u; /* sw_crc_enabled = 0 */
    b[3] = 0u;
    b[4] = 0u; /* timeout = 0 (exact dc.c line 6947) */
    b[5] = 0u;
    phxdp_put_le32(b + 8u, (env_dpia && env_dpia[0] == '1') ? AUX_CHANNEL_DPIA : AUX_CHANNEL_LEGACY_DDC);
    b[12] = is_i2c ? 1u : 0u;
    b[13] = action;
    b[14] = len;
    b[15] = 0u;
    phxdp_put_le32(b + 16u, addr);
    if (wdata && len > 0u) {
        memcpy(b + 20u, wdata, len);
    }

    uint32_t ob_wptr_before = 0;
    ops->rreg32(ops->ctx, REG_DMCUB_OUTBOX1_WPTR, &ob_wptr_before);

    int rc = phxdp_dmub_send_cmd(ops, "DP_AUX_ACCESS", cmd, 250u, true);
    if (rc != 0) return rc;

    /* Wait for OUTBOX1 reply notification */
    uint32_t ob_wptr_after = ob_wptr_before;
    bool got_reply = false;
    for (int i = 0; i < 500; i++) {
        ops->rreg32(ops->ctx, REG_DMCUB_OUTBOX1_WPTR, &ob_wptr_after);
        if (ob_wptr_after != ob_wptr_before) {
            got_reply = true;
            break;
        }
        ops->delay_us(100u);
    }
    if (!got_reply) {
        fprintf(stderr, "phxdp: OUTBOX1 reply timeout (wptr_before=0x%x after=0x%x)\n",
                ob_wptr_before, ob_wptr_after);
        fprintf(stderr, "phxdp: INBOX1 returned slot[0..23]: ");
        for (int i = 0; i < 24; i++) fprintf(stderr, "%02x ", cmd[i]);
        fprintf(stderr, "\n");
        return -21;
    }

    uint32_t r4_lo = 0, r4_hi = 0;
    ops->rreg32(ops->ctx, REG_DMCUB_R4_OFF, &r4_lo);
    ops->rreg32(ops->ctx, REG_DMCUB_R4_OFF_HI, &r4_hi);
    uint64_t r4_mc = ((uint64_t)r4_hi << 32) | (uint64_t)r4_lo;
    if (ob_base < 0x80000000u || r4_mc < ops->fb_mc_base) return -22;

    uint64_t ob_off = (r4_mc - ops->fb_mc_base) + (uint64_t)(ob_base - 0x80000000u) + ob_wptr_before;
    if (ob_off + 64u > ops->fb_size) return -23;

    uint8_t reply[64];
    for (uint32_t i = 0; i < 16u; i++) {
        uint32_t w = 0;
        if (ops->vram_rd32(ops->ctx, ob_off + i * 4u, &w) != 0) return -24;
        phxdp_put_le32(reply + i * 4u, w);
    }
    ops->wreg32(ops->ctx, REG_DMCUB_OUTBOX1_RPTR, (ob_wptr_before + 64u) % ob_size);

    /* reply[4..11] = aux_reply_control_data, reply[12..31] = aux_reply_data */
    if (!is_i2c) {
        fprintf(stderr, "phxdp: ob wptr 0x%x->0x%x base=0x%08x vram=0x%llx\n",
                ob_wptr_before, ob_wptr_after, ob_base, (unsigned long long)ob_off);
        fprintf(stderr, "phxdp: INBOX1 returned[0..31]: ");
        for (int i = 0; i < 32; i++) fprintf(stderr, "%02x ", cmd[i]);
        fprintf(stderr, "\n");
        fprintf(stderr, "phxdp: OUTBOX1 reply[0..31]: ");
        for (int i = 0; i < 32; i++) fprintf(stderr, "%02x ", reply[i]);
        fprintf(stderr, "\n");
    }
    uint8_t result = reply[9];
    uint8_t rlen = reply[13];
    if (result != AUX_RET_SUCCESS) return -(int)(100 + result);
    if (rdata && len > 0u) {
        uint8_t n = (rlen < len) ? rlen : len;
        memcpy(rdata, reply + 16u, n);
    }
    return 0;
}

int phxdp_dpcd_read(const DpHwOps *ops, uint8_t aux_inst,
                    uint32_t addr, uint8_t *buf, uint8_t len) {
    return phxdp_aux_xfer(ops, aux_inst, false, DP_AUX_NATIVE_READ, addr, len, NULL, buf);
}

int phxdp_dpcd_write(const DpHwOps *ops, uint8_t aux_inst,
                     uint32_t addr, const uint8_t *buf, uint8_t len) {
    return phxdp_aux_xfer(ops, aux_inst, false, DP_AUX_NATIVE_WRITE, addr, len, buf, NULL);
}

int phxdp_read_sink_caps(const DpHwOps *ops, uint8_t aux_inst, DpSinkCaps *caps) {
    if (!caps) return -1;
    memset(caps, 0, sizeof(*caps));
    uint8_t raw[16] = {0};
    int rc = phxdp_dpcd_read(ops, aux_inst, DPCD_REV, raw, sizeof(raw));
    if (rc != 0) return rc;

    caps->rev = raw[0];
    caps->max_bw_code = raw[1];
    caps->max_lanes = raw[2] & 0x1Fu;
    caps->enhanced_frame_cap = (raw[2] & 0x80u) != 0u;
    caps->tps3_cap = (raw[2] & 0x40u) != 0u;
    caps->tps4_cap = (raw[3] & 0x80u) != 0u;
    return 0;
}

int phxdp_read_edid_128(const DpHwOps *ops, uint8_t aux_inst, uint8_t edid[128]) {
    uint8_t off = 0x00u;
    int rc = phxdp_aux_xfer(ops, aux_inst, true,
                            DP_AUX_I2C_WRITE | DP_AUX_I2C_MOT,
                            0x50u, 1u, &off, NULL);
    if (rc != 0) return rc;

    for (uint32_t pos = 0; pos < 128u; pos += 16u) {
        uint8_t act = (pos + 16u < 128u) ? (DP_AUX_I2C_READ | DP_AUX_I2C_MOT) : DP_AUX_I2C_READ;
        rc = phxdp_aux_xfer(ops, aux_inst, true, act, 0x50u, 16u, NULL, edid + pos);
        if (rc != 0) return rc;
    }
    return 0;
}

bool phxdp_parse_edid(const uint8_t edid[128], DpEdidInfo *info) {
    if (!edid || !info) return false;
    memset(info, 0, sizeof(*info));
    if (edid[0] != 0x00u || edid[1] != 0xFFu || edid[2] != 0xFFu ||
        edid[3] != 0xFFu || edid[4] != 0xFFu || edid[5] != 0xFFu ||
        edid[6] != 0xFFu || edid[7] != 0x00u) {
        return false;
    }
    uint8_t sum = 0;
    for (int i = 0; i < 128; i++) sum = (uint8_t)(sum + edid[i]);
    if (sum != 0u) return false;

    uint16_t mfg = ((uint16_t)edid[8] << 8) | edid[9];
    info->mfg[0] = (char)('A' - 1 + ((mfg >> 10) & 0x1Fu));
    info->mfg[1] = (char)('A' - 1 + ((mfg >> 5) & 0x1Fu));
    info->mfg[2] = (char)('A' - 1 + (mfg & 0x1Fu));
    info->mfg[3] = '\0';
    info->product_id = (uint16_t)edid[10] | ((uint16_t)edid[11] << 8);

    uint32_t pclk_10khz = (uint32_t)edid[54] | ((uint32_t)edid[55] << 8);
    if (pclk_10khz != 0u) {
        info->pref_pixclk_khz = pclk_10khz * 10u;
        info->pref_width = (uint32_t)edid[56] | (((uint32_t)edid[58] & 0xF0u) << 4);
        info->pref_height = (uint32_t)edid[59] | (((uint32_t)edid[61] & 0xF0u) << 4);
    }

    for (int off = 54; off <= 108; off += 18) {
        if (edid[off] == 0 && edid[off + 1] == 0 && edid[off + 2] == 0 && edid[off + 3] == 0xFCu) {
            memcpy(info->monitor_name, edid + off + 5, 13);
            info->monitor_name[13] = '\0';
            for (int k = 12; k >= 0; k--) {
                char c = info->monitor_name[k];
                if (c == '\n' || c == '\r' || c == ' ' || c == '\0') {
                    info->monitor_name[k] = '\0';
                } else {
                    break;
                }
            }
        }
    }
    return true;
}
