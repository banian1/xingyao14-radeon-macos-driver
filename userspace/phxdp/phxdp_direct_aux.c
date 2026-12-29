/*
 * phxdp_direct_aux.c — Direct DCN 3.5 DP_AUX2 (UNIPHY_C) helper following
 * Linux amdgpu drivers/gpu/drm/amd/display/dc/dce/dce_aux.c acquire_engine().
 *
 * SAFETY GUARD:
 *  - Refuses to touch DP_AUX2 unless explicitly opted in via CLI (`--direct-aux`).
 *  - Checks DOMAIN1_PG_STATUS (0x3543) before touching AUX2 registers.
 *  - ONLY supports aux_inst == 2 (DP_AUX2, 0x5448..0x544E) and aux_inst == 0 (eDP control).
 *  - Refuses aux_inst == 3 (DP_AUX3) which previously reset this machine when power-gated.
 */
#include "phxdp_common.h"

#include <stdio.h>
#include <string.h>

#define REG_DOMAIN1_PG_STATUS   0x3543u
#define REG_DP_AUX0_BASE        0x5410u
#define DP_AUX_STRIDE           0x001Cu

static int direct_aux_xfer(const DpHwOps *ops, uint8_t aux_inst,
                           uint8_t req_cmd, uint32_t addr,
                           const uint8_t *wdata, uint8_t len, uint8_t *rdata) {
    if (!ops || len > 16u) return -1;
    if (aux_inst != 0u && aux_inst != 2u) {
        fprintf(stderr, "phxdp: direct AUX refused for inst=%u (safety: only 0 or 2 allowed)\n",
                aux_inst);
        return -2;
    }

    uint32_t dom1_pg = 0;
    if (ops->rreg32(ops->ctx, REG_DOMAIN1_PG_STATUS, &dom1_pg) != 0) return -3;
    if ((dom1_pg & 0xC0000000u) != 0u) {
        fprintf(stderr, "phxdp: DOMAIN1 power-gated (0x%08x), refusing direct AUX%u\n",
                dom1_pg, aux_inst);
        return -4;
    }

    uint32_t base = REG_DP_AUX0_BASE + (uint32_t)aux_inst * DP_AUX_STRIDE;
    uint32_t r_ctl  = base + 0x0u; /* AUX_CONTROL */
    uint32_t r_swc  = base + 0x1u; /* AUX_SW_CONTROL */
    uint32_t r_arb  = base + 0x2u; /* AUX_ARB_CONTROL */
    uint32_t r_int  = base + 0x3u; /* AUX_SW_INTERRUPT_CONTROL */
    uint32_t r_stat = base + 0x4u; /* AUX_SW_STATUS */
    uint32_t r_data = base + 0x6u; /* AUX_SW_DATA */

    /* 1. Follow dce_aux.c acquire_engine(): ensure AUX_EN=1 and release AUX_RESET */
    uint32_t ctl = 0;
    if (ops->rreg32(ops->ctx, r_ctl, &ctl) != 0 || ctl == 0xFFFFFFFFu) {
        fprintf(stderr, "phxdp: AUX%u AUX_CONTROL unreadable (0x%08x)\n", aux_inst, ctl);
        return -5;
    }
    if ((ctl & 0x1u) == 0u) {
        uint32_t v = ctl | 0x1u | 0x80000000u; /* AUX_EN | AUX_RESET */
        ops->wreg32(ops->ctx, r_ctl, v);
        ops->delay_us(20u);
        v = (ctl | 0x1u) & ~0x80000000u;
        ops->wreg32(ops->ctx, r_ctl, v);
        ops->delay_us(20u);
    }

    /* 2. Request SW arbitration (matches StrixAMDFB.cpp auxXferLocked) */
    ops->wreg32(ops->ctx, r_arb, 0x00010000u);
    bool arb_ok = false;
    for (int i = 0; i < 400; i++) {
        uint32_t arb = 0;
        if (ops->rreg32(ops->ctx, r_arb, &arb) == 0 &&
            arb != 0xFFFFFFFFu && (arb & 0x0Cu) == 0x04u) {
            arb_ok = true;
            break;
        }
        ops->delay_us(25u);
    }
    if (!arb_ok) {
        ops->wreg32(ops->ctx, r_arb, 0x00020000u);
        return -6;
    }

    /* Clear stale SW_DONE_ACK and abort any leftover transaction */
    uint32_t ictrl = 0;
    ops->rreg32(ops->ctx, r_int, &ictrl);
    ops->wreg32(ops->ctx, r_int, ictrl | 0x2u);
    ops->wreg32(ops->ctx, r_swc, 0u);

    bool is_read = (req_cmd & 0x10u) != 0u;
    bool bare = (len == 0u);
    uint32_t tx_bytes = bare ? 3u : (is_read ? 4u : (uint32_t)(len + 4u));
    ops->wreg32(ops->ctx, r_swc, tx_bytes << 16);
    uint32_t b0 = (uint32_t)(req_cmd | ((addr >> 16) & 0x0Fu));
    ops->wreg32(ops->ctx, r_data, 0x80000000u | (b0 << 8));
    ops->wreg32(ops->ctx, r_data, addr & 0xFF00u);
    ops->wreg32(ops->ctx, r_data, (addr & 0xFFu) << 8);
    if (!bare) {
        ops->wreg32(ops->ctx, r_data, ((uint32_t)(len - 1u) & 0xFFu) << 8);
        if (!is_read && wdata) {
            for (uint8_t i = 0; i < len; i++) {
                ops->wreg32(ops->ctx, r_data, ((uint32_t)wdata[i]) << 8);
            }
        }
    }
    ops->wreg32(ops->ctx, r_swc, (tx_bytes << 16) | 0x1u);

    uint32_t status = 0;
    bool done = false;
    for (int i = 0; i < 400; i++) {
        if (ops->rreg32(ops->ctx, r_stat, &status) == 0 &&
            status != 0xFFFFFFFFu && (status & 0x1u) != 0u) {
            done = true;
            break;
        }
        ops->delay_us(25u);
    }

    int ret = -7;
    uint32_t rbytes = (status >> 24) & 0x1Fu;
    if (done && (status & 0xDE5580u) == 0u && rbytes >= 1u) {
        uint8_t rbuf[32] = {0};
        ops->wreg32(ops->ctx, r_data, 0x80000001u);
        for (uint32_t i = 0; i <= rbytes; i++) {
            uint32_t w = 0;
            ops->rreg32(ops->ctx, r_data, &w);
            uint32_t idx = (w >> 16) & 0x1Fu;
            if (idx < rbytes) rbuf[idx] = (uint8_t)((w >> 8) & 0xFFu);
        }
        ret = (int)(rbuf[0] & 0x30u);
        if (ret == 0 && is_read && rdata && rbytes >= 2u) {
            uint32_t n = rbytes - 1u;
            if (n > len) n = len;
            memcpy(rdata, &rbuf[1], n);
        }
    } else {
        /* Drain/reset RX FIFO cleanly on error */
        ops->wreg32(ops->ctx, r_data, 0x80000001u);
        ops->wreg32(ops->ctx, r_swc, 0u);
        fprintf(stderr, "phxdp: AUX%u diag: done=%d ctl=0x%08x status=0x%08x rbytes=%u\n",
                aux_inst, done ? 1 : 0, ctl, status, rbytes);
    }

    ops->rreg32(ops->ctx, r_int, &ictrl);
    ops->wreg32(ops->ctx, r_int, ictrl | 0x2u);
    ops->wreg32(ops->ctx, r_arb, 0x00020000u);
    return ret;
}

int phxdp_direct_aux_xfer(const DpHwOps *ops, uint8_t aux_inst,
                          uint8_t action, uint32_t addr,
                          uint8_t len, const uint8_t *wdata, uint8_t *rdata) {
    int rc = -1;
    for (int tries = 0; tries < 6; tries++) {
        rc = direct_aux_xfer(ops, aux_inst, action, addr, wdata, len, rdata);
        if (rc == 0) return 0;
        if (rc != 0x20 && rc != -7) break;
        /* Progressive backoff (DP 1.2 sink wake timing) */
        ops->delay_us(rc == 0x20 ? 500u : (uint32_t)(5000u * (tries + 1)));
    }
    return rc;
}

int phxdp_direct_dpcd_read(const DpHwOps *ops, uint8_t aux_inst,
                           uint32_t addr, uint8_t *buf, uint8_t len) {
    int rc = phxdp_direct_aux_xfer(ops, aux_inst, DP_AUX_NATIVE_READ, addr, len, NULL, buf);
    if (rc == 0 || len <= 4u) return rc;
    /* Fallback to 4-byte chunks if full burst fails due to marginal AUX timing */
    for (uint8_t off = 0u; off < len; off = (uint8_t)(off + 4u)) {
        uint8_t chunk = (uint8_t)((len - off < 4u) ? (len - off) : 4u);
        rc = phxdp_direct_aux_xfer(ops, aux_inst, DP_AUX_NATIVE_READ,
                                   addr + off, chunk, NULL, buf + off);
        if (rc != 0) return rc;
    }
    return 0;
}
