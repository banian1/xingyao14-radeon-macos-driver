/*
 * phxdp_main.c — CLI & offline unit tests for USB-C DP Alt Mode (Strix Point / DCN 3.5)
 *
 * Subcommands:
 *   phxdp selftest        100% offline mock unit tests (no root, no hardware)
 *   phxdp status          safe read-only DMCUB / HPD / auto-detected USB-C port
 *   phxdp query [phy]     DMCUB QUERY_DP_ALT (default: both phy 2 & phy 3)
 *   phxdp dpcd [phy]      DMUB-proxied DPCD + EDID read (requires OUTBOX1)
 *   phxdp train [phy] --apply  DP 1.4 link training (explicit opt-in flag)
 */
#include "phxdp_common.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---------------- Live IOKit backend ---------------- */
typedef struct {
    io_connect_t conn;
} LiveCtx;

static bool read_u64_prop(io_service_t svc, CFStringRef key, uint64_t *out) {
    CFTypeRef ref = IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0);
    if (!ref) return false;
    bool ok = false;
    if (CFGetTypeID(ref) == CFNumberGetTypeID()) {
        long long v = 0;
        if (CFNumberGetValue((CFNumberRef)ref, kCFNumberLongLongType, &v)) {
            *out = (uint64_t)v;
            ok = true;
        }
    }
    CFRelease(ref);
    return ok;
}

static int live_rreg32(void *vctx, uint32_t addr, uint32_t *val) {
    LiveCtx *c = (LiveCtx *)vctx;
    uint64_t in[3] = {addr, 1, 0xFFFFFFFFull};
    size_t sz = sizeof(*val);
    return IOConnectCallMethod(c->conn, PHXN_SEL_READREGS, in, 3, NULL, 0, NULL, NULL, val, &sz);
}

static int live_wreg32(void *vctx, uint32_t addr, uint32_t val) {
    LiveCtx *c = (LiveCtx *)vctx;
    uint64_t in[2] = {addr, val}, out[1] = {0};
    uint32_t cnt = 1;
    return IOConnectCallScalarMethod(c->conn, PHXN_SEL_DBG_WRITE_REG, in, 2, out, &cnt);
}

static int live_vram_rd32(void *vctx, uint64_t off, uint32_t *val) {
    LiveCtx *c = (LiveCtx *)vctx;
    uint64_t in[2] = {off, 1};
    size_t sz = sizeof(*val);
    return IOConnectCallMethod(c->conn, PHXN_SEL_DBG_VRAM_READ, in, 2, NULL, 0, NULL, NULL, val, &sz);
}

static int live_vram_wr32(void *vctx, uint64_t off, uint32_t val) {
    LiveCtx *c = (LiveCtx *)vctx;
    uint64_t in[2] = {off, val};
    return IOConnectCallScalarMethod(c->conn, PHXN_SEL_DBG_VRAM_WRITE, in, 2, NULL, NULL);
}

static void live_delay_us(uint32_t us) {
    usleep(us);
}

static int live_open(LiveCtx *ctx, DpHwOps *ops) {
    memset(ctx, 0, sizeof(*ctx));
    memset(ops, 0, sizeof(*ops));
    ops->fb_mc_base = 0x8000000000ull;
    ops->fb_size = 0x20000000ull;

    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching("PhxBringup"));
    if (!svc) {
        fprintf(stderr, "ERROR: PhxBringup service not found\n");
        return -1;
    }
    (void)read_u64_prop(svc, CFSTR("phx-fb-mc-base"), &ops->fb_mc_base);
    (void)read_u64_prop(svc, CFSTR("phx-fb-size"), &ops->fb_size);
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), PHXN_UC_TYPE, &ctx->conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "ERROR: IOServiceOpen failed: 0x%08x\n", kr);
        return -2;
    }
    uint64_t in[2] = {1, 0}, out[4] = {0};
    uint32_t cnt = 4;
    kr = IOConnectCallScalarMethod(ctx->conn, PHXN_SEL_HELLO, in, 2, out, &cnt);
    if (kr != KERN_SUCCESS) {
        IOServiceClose(ctx->conn);
        return -3;
    }
    ops->ctx = ctx;
    ops->rreg32 = live_rreg32;
    ops->wreg32 = live_wreg32;
    ops->vram_rd32 = live_vram_rd32;
    ops->vram_wr32 = live_vram_wr32;
    ops->delay_us = live_delay_us;
    return 0;
}

/* ---------------- Offline selftest mock backend ---------------- */
typedef struct {
    uint8_t dpcd[0x800];
    uint8_t edid[128];
    uint8_t edid_off;
    uint32_t in_wptr;
    uint32_t vram[1024];
    int cr_polls;
    int eq_polls;
    uint32_t dmub_cmds;
    uint8_t last_cmd[64];
} MockSink;

static int mock_rreg32(void *vctx, uint32_t addr, uint32_t *val) {
    MockSink *m = (MockSink *)vctx;
    switch (addr) {
    case REG_DMCUB_CNTL:         *val = 0x001900C6u; break;
    case REG_DMCUB_SCRATCH0:     *val = 0x00000082u; break;
    case REG_DMCUB_R4_OFF:       *val = 0x1FC00000u; break;
    case REG_DMCUB_R4_OFF_HI:    *val = 0x00000080u; break;
    case REG_DMCUB_INBOX1_BASE:  *val = 0x80000000u; break;
    case REG_DMCUB_INBOX1_SIZE:  *val = 0x00001000u; break;
    case REG_DMCUB_INBOX1_WPTR:  *val = m->in_wptr; break;
    case REG_DMCUB_INBOX1_RPTR:  *val = m->in_wptr; break;
    case REG_DC_GPIO_HPD_Y:      *val = 0x00010001u; break; /* eDP + USBC0 (bit 16) */
    default:                     *val = 0u; break;
    }
    return 0;
}

static int mock_wreg32(void *vctx, uint32_t addr, uint32_t val) {
    MockSink *m = (MockSink *)vctx;
    if (addr == REG_DMCUB_INBOX1_WPTR) {
        uint32_t slot = m->in_wptr / 4u;
        for (int i = 0; i < 16; i++) phxdp_put_le32(m->last_cmd + i * 4, m->vram[slot + i]);
        /* Emulate QUERY_DP_ALT response for phy_id=2 */
        if (m->last_cmd[0] == DMUB_CMD_VBIOS && m->last_cmd[1] == DMUB_SUB_QUERY_DP_ALT) {
            uint8_t phy = m->last_cmd[4];
            uint8_t resp[4] = {phy, 1u, (uint8_t)(phy == 2u ? 0u : 1u), (uint8_t)(phy == 2u ? 1u : 0u)};
            m->vram[slot + 1] = phxdp_get_le32(resp);
        }
        m->in_wptr = val;
        m->dmub_cmds++;
    }
    return 0;
}

static int mock_vram_rd32(void *vctx, uint64_t off, uint32_t *val) {
    MockSink *m = (MockSink *)vctx;
    *val = m->vram[(off - 0x1FC00000ull) / 4u];
    return 0;
}

static int mock_vram_wr32(void *vctx, uint64_t off, uint32_t val) {
    MockSink *m = (MockSink *)vctx;
    m->vram[(off - 0x1FC00000ull) / 4u] = val;
    return 0;
}

static void mock_delay_us(uint32_t us) { (void)us; }

static int mock_aux_cb(void *vctx, uint8_t is_i2c, uint8_t action,
                       uint32_t addr, uint8_t len,
                       const uint8_t *wdata, uint8_t *rdata) {
    MockSink *m = (MockSink *)vctx;
    if (is_i2c && addr == 0x50u) {
        if ((action & 0x10u) == 0u && wdata && len == 1u) {
            m->edid_off = wdata[0];
            return 0;
        }
        if ((action & 0x10u) != 0u && rdata) {
            memcpy(rdata, &m->edid[m->edid_off], len);
            m->edid_off = (uint8_t)(m->edid_off + len);
            return 0;
        }
        return -1;
    }
    if ((action & 0x10u) != 0u && rdata) {
        if (addr == DPCD_LANE0_1_STATUS) {
            uint8_t tp = m->dpcd[DPCD_TRAINING_PATTERN_SET] & 0x0Fu;
            if (tp == DP_TRAINING_PATTERN_1) {
                m->cr_polls++;
                if (m->cr_polls == 1) {
                    /* Request swing level 1 on all lanes */
                    m->dpcd[DPCD_LANE0_1_STATUS] = 0x00u;
                    m->dpcd[DPCD_LANE2_3_STATUS] = 0x00u;
                    m->dpcd[DPCD_ADJUST_REQUEST_LANE0_1] = 0x11u;
                    m->dpcd[DPCD_ADJUST_REQUEST_LANE2_3] = 0x11u;
                } else {
                    m->dpcd[DPCD_LANE0_1_STATUS] = 0x11u;
                    m->dpcd[DPCD_LANE2_3_STATUS] = 0x11u;
                }
            } else if (tp >= DP_TRAINING_PATTERN_2) {
                m->eq_polls++;
                if (m->eq_polls >= 2) {
                    m->dpcd[DPCD_LANE0_1_STATUS] = 0x77u;
                    m->dpcd[DPCD_LANE2_3_STATUS] = 0x77u;
                    m->dpcd[DPCD_LANE_ALIGN_STATUS_UPDATED] = 0x01u;
                } else {
                    m->dpcd[DPCD_LANE0_1_STATUS] = 0x11u;
                    m->dpcd[DPCD_LANE2_3_STATUS] = 0x11u;
                    m->dpcd[DPCD_ADJUST_REQUEST_LANE0_1] = 0x22u;
                    m->dpcd[DPCD_ADJUST_REQUEST_LANE2_3] = 0x22u;
                }
            }
        }
        memcpy(rdata, &m->dpcd[addr], len);
        return 0;
    }
    if ((action & 0x10u) == 0u && wdata) {
        memcpy(&m->dpcd[addr], wdata, len);
        return 0;
    }
    return -2;
}

static int run_selftest(void) {
    MockSink m;
    memset(&m, 0, sizeof(m));
    m.dpcd[DPCD_REV] = 0x14u; /* DP 1.4 */
    m.dpcd[DPCD_MAX_LINK_RATE] = DP_LINK_BW_8_10; /* HBR3 */
    m.dpcd[DPCD_MAX_LANE_COUNT] = 0xC4u; /* 4 lanes + enhanced + TPS3 */
    m.dpcd[DPCD_MAX_DOWNSPREAD] = 0x80u; /* TPS4 */

    /* Synthetic valid EDID for 2560x1440 (241.5 MHz) named "TEST-USBC" */
    static const uint8_t hdr[8] = {0x00,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0x00};
    memcpy(m.edid, hdr, 8);
    m.edid[8] = 0x10; m.edid[9] = 0xAC; /* DEL */
    m.edid[10] = 0x34; m.edid[11] = 0x12;
    /* DTD 2560x1440 @ 241.5 MHz (24150 = 0x5E56) */
    m.edid[54] = 0x56; m.edid[55] = 0x5E;
    m.edid[56] = 0x00; m.edid[58] = 0xA0; /* 0xA00 = 2560 */
    m.edid[59] = 0xA0; m.edid[61] = 0x50; /* 0x5A0 = 1440 */
    /* Monitor name descriptor */
    m.edid[75] = 0xFC;
    memcpy(&m.edid[77], "TEST-USBC\n   ", 13);
    uint8_t sum = 0;
    for (int i = 0; i < 127; i++) sum = (uint8_t)(sum + m.edid[i]);
    m.edid[127] = (uint8_t)(0x100u - sum);

    DpHwOps ops = {
        .ctx = &m,
        .fb_mc_base = 0x8000000000ull,
        .fb_size = 0x20000000ull,
        .rreg32 = mock_rreg32,
        .wreg32 = mock_wreg32,
        .vram_rd32 = mock_vram_rd32,
        .vram_wr32 = mock_vram_wr32,
        .delay_us = mock_delay_us,
        .mock_aux = mock_aux_cb,
    };

    /* 1. Autodetect port */
    uint32_t hpd_y = 0;
    const DpPortProfile *p = phxdp_autodetect_port(&ops, &hpd_y);
    if (!p || p->phy_id != 2u) { fprintf(stderr, "FAIL: autodetect\n"); return 1; }

    /* 2. QUERY_DP_ALT via mock DMCUB */
    DpAltStatus alt = {0};
    if (phxdp_dmub_query_dp_alt(&ops, p->phy_id, &alt) != 0 ||
        !alt.is_usb || alt.is_dp_alt_disable || !alt.is_dp4) {
        fprintf(stderr, "FAIL: query_dp_alt\n");
        return 2;
    }

    /* 3. DPCD caps */
    DpSinkCaps caps;
    if (phxdp_read_sink_caps(&ops, p->phy_id, &caps) != 0 ||
        caps.rev != 0x14u || caps.max_lanes != 4u || !caps.tps4_cap) {
        fprintf(stderr, "FAIL: sink_caps\n");
        return 3;
    }

    /* 4. EDID read + parse */
    uint8_t edid[128] = {0};
    DpEdidInfo info;
    if (phxdp_read_edid_128(&ops, p->phy_id, edid) != 0 ||
        !phxdp_parse_edid(edid, &info) ||
        info.pref_width != 2560u || info.pref_height != 1440u ||
        strcmp(info.monitor_name, "TEST-USBC") != 0) {
        fprintf(stderr, "FAIL: edid parse (%ux%u %s)\n",
                info.pref_width, info.pref_height, info.monitor_name);
        return 4;
    }

    /* 5. Bandwidth selection (2560x1440@241.5MHz 8bpc = 5.796 Gbps) */
    DpLinkConfig cfg;
    if (!phxdp_select_link_config(&caps, &alt, info.pref_pixclk_khz, 8u, &cfg)) {
        fprintf(stderr, "FAIL: select_link_config\n");
        return 5;
    }

    /* 6. Full DP 1.4 CR + EQ link training */
    uint8_t trained_laneset[4] = {0};
    if (phxdp_link_train(&ops, p, &caps, &cfg, trained_laneset) != 0 ||
        m.dpcd[DPCD_TRAINING_PATTERN_SET] != 0u ||
        (trained_laneset[0] & 0x03u) != 2u) {
        fprintf(stderr, "FAIL: link_train (cr=%d eq=%d tp=0x%02x ls0=0x%02x)\n",
                m.cr_polls, m.eq_polls, m.dpcd[DPCD_TRAINING_PATTERN_SET], trained_laneset[0]);
        return 6;
    }

    /* 7. Verify DMUB packet header encoding */
    uint8_t pkt[64];
    phxdp_build_digx_encoder_dp(pkt, p, &cfg, info.pref_pixclk_khz);
    if (pkt[0] != DMUB_CMD_VBIOS || pkt[1] != DMUB_SUB_DIGX_ENCODER || pkt[6] != ATOM_MODE_DP) {
        fprintf(stderr, "FAIL: digx encoder pkt\n");
        return 7;
    }

    printf("phxdp selftest PASS!\n");
    printf("  port     : %s (phy=%u dig=%u hpd_bit=%u)\n",
           p->name, p->phy_id, p->dig_idx, p->hpd_gpio_bit);
    printf("  alt-mode : is_usb=%u disabled=%u dp4=%u\n",
           alt.is_usb, alt.is_dp_alt_disable, alt.is_dp4);
    printf("  sink     : DP %u.%u max=%s x%u (tps3=%u tps4=%u)\n",
           (caps.rev >> 4) & 0xF, caps.rev & 0xF, phxdp_bw_name(caps.max_bw_code),
           caps.max_lanes, caps.tps3_cap, caps.tps4_cap);
    printf("  edid     : %s \"%s\" %ux%u (pixclk=%u kHz)\n",
           info.mfg, info.monitor_name, info.pref_width, info.pref_height, info.pref_pixclk_khz);
    printf("  selected : %s x%u (eff=%u kbps)\n",
           phxdp_bw_name(cfg.bw_code), cfg.lane_count, cfg.link_kbps);
    printf("  training : CR=%d polls, EQ=%d polls, final_laneset=0x%02x, dmub_cmds=%u\n",
           m.cr_polls, m.eq_polls, trained_laneset[0], m.dmub_cmds);
    return 0;
}

typedef struct {
    DpHwOps base_ops;
    uint8_t aux_inst;
} DirectAuxAdapter;

static int live_direct_aux_cb(void *vctx, uint8_t is_i2c, uint8_t action,
                              uint32_t addr, uint8_t len,
                              const uint8_t *wdata, uint8_t *rdata) {
    DirectAuxAdapter *a = (DirectAuxAdapter *)vctx;
    if (!is_i2c && action == DP_AUX_NATIVE_READ && rdata) {
        return phxdp_direct_dpcd_read(&a->base_ops, a->aux_inst, addr, rdata, len);
    }
    return phxdp_direct_aux_xfer(&a->base_ops, a->aux_inst, action, addr, len, wdata, rdata);
}

static int adapter_rreg32(void *vctx, uint32_t addr, uint32_t *val) {
    DirectAuxAdapter *a = (DirectAuxAdapter *)vctx;
    return a->base_ops.rreg32(a->base_ops.ctx, addr, val);
}
static int adapter_wreg32(void *vctx, uint32_t addr, uint32_t val) {
    DirectAuxAdapter *a = (DirectAuxAdapter *)vctx;
    return a->base_ops.wreg32(a->base_ops.ctx, addr, val);
}
static int adapter_vram_rd32(void *vctx, uint64_t off, uint32_t *val) {
    DirectAuxAdapter *a = (DirectAuxAdapter *)vctx;
    return a->base_ops.vram_rd32(a->base_ops.ctx, off, val);
}
static int adapter_vram_wr32(void *vctx, uint64_t off, uint32_t val) {
    DirectAuxAdapter *a = (DirectAuxAdapter *)vctx;
    return a->base_ops.vram_wr32(a->base_ops.ctx, off, val);
}

static int live_publish_hdmi_state(void *vctx, const struct phx_hdmi_state_abi *in_state) {
    LiveCtx *c = (LiveCtx *)vctx;
    size_t out_sz = sizeof(struct phx_hdmi_state_abi);
    struct phx_hdmi_state_abi out;
    memset(&out, 0, sizeof(out));
    kern_return_t kr = IOConnectCallStructMethod(c->conn, 115u,
                                                 in_state, sizeof(*in_state),
                                                 &out, &out_sz);
    if (kr == KERN_SUCCESS) {
        printf("PUBLISH  : StrixAMDFBExt online=%ux%u gen=%llu edid=%u\n",
               out.width, out.height, (unsigned long long)out.generation, out.edid_len);
    }
    return (kr == KERN_SUCCESS) ? 0 : (int)kr;
}
__attribute__((unused)) static int (*const kKeepPublishFn)(void *, const struct phx_hdmi_state_abi *) = live_publish_hdmi_state;

/* ---------------- CLI ---------------- */
static void print_status(const DpHwOps *ops) {
    uint64_t ring_off = 0;
    uint32_t in_size = 0, wptr = 0, ob_base = 0, ob_size = 0, hpd_y = 0;
    const DpPortProfile *p = phxdp_autodetect_port(ops, &hpd_y);
    printf("HPD_Y    : 0x%08x (eDP=%u usbc0_bit16=%u usbc1_bit24=%u)\n",
           hpd_y, hpd_y & 1u, (hpd_y >> 16) & 1u, (hpd_y >> 24) & 1u);
    printf("DETECTED : %s\n", p ? p->name : "none");
    if (phxdp_dmub_check_ring(ops, &ring_off, &in_size, &wptr) == 0) {
        printf("INBOX1   : OK (vram_off=0x%llx size=0x%x wptr=0x%x)\n",
               (unsigned long long)ring_off, in_size, wptr);
    }
    int ob_rc = phxdp_dmub_check_outbox1(ops, &ob_base, &ob_size);
    printf("OUTBOX1  : %s (base=0x%08x size=0x%x)\n",
           ob_rc == 0 ? "OK" : "UNCONFIGURED", ob_base, ob_size);
}

int main(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "selftest") == 0) {
        return run_selftest();
    }
    LiveCtx ctx;
    DpHwOps ops;
    if (live_open(&ctx, &ops) != 0) return 1;

    if (strcmp(argv[1], "status") == 0) {
        print_status(&ops);
        return 0;
    }
    if (strcmp(argv[1], "tx-init") == 0) {
        uint8_t phy = (argc >= 3) ? (uint8_t)strtoul(argv[2], NULL, 0) : 2u;
        const DpPortProfile *p = phxdp_profile_by_phy(phy);
        if (!p) { fprintf(stderr, "Invalid phy_id=%u (use 2 or 3)\n", phy); return 1; }
        uint8_t cmd[64];
        phxdp_build_tx_control_dp(cmd, p, ATOM_TX_ACTION_ENABLE, 4u, 16200u, 0u);
        int rc = phxdp_dmub_send_cmd(&ops, "DP_TX_ENABLE", cmd, 500u, true);
        printf("DP_TX_ENABLE(phy=%u %s) -> rc=%d hdr=0x%08x\n",
               phy, p->name, rc, phxdp_get_le32(cmd));
        /* Read AUX2 DPHY TX/RX status (exact dcn_3_5_0_offset.h) */
        if (phy == 2u) {
            uint32_t tx_st = 0, rx_st = 0, ctl = 0;
            ops.rreg32(ops.ctx, 0x5448u, &ctl);
            ops.rreg32(ops.ctx, 0x5454u, &tx_st);
            ops.rreg32(ops.ctx, 0x5455u, &rx_st);
            printf("AUX2 CTL=0x%08x TX_ST=0x%08x RX_ST=0x%08x\n", ctl, tx_st, rx_st);
        }
        return rc == 0 ? 0 : 2;
    }
    if (strcmp(argv[1], "aux-test") == 0) {
        /* Try DPCD len=1 and len=4 on AUX2 + print DPHY TX/RX status */
        uint32_t tx_st = 0, rx_st = 0;
        ops.rreg32(ops.ctx, 0x5454u, &tx_st);
        ops.rreg32(ops.ctx, 0x5455u, &rx_st);
        printf("AUX2 before: TX_ST=0x%08x RX_ST=0x%08x\n", tx_st, rx_st);
        static const uint8_t kLens[] = {1u, 4u, 16u};
        for (size_t i = 0; i < sizeof(kLens); i++) {
            uint8_t buf[16] = {0};
            int rc = phxdp_direct_dpcd_read(&ops, 2u, DPCD_REV, buf, kLens[i]);
            printf("AUX2 len=%2u -> rc=%d", kLens[i], rc);
            if (rc == 0) {
                printf(" data=");
                for (uint8_t j = 0; j < kLens[i]; j++) printf("%02x ", buf[j]);
            }
            printf("\n");
        }
        return 0;
    }
    if (strcmp(argv[1], "compare-aux") == 0) {
        /* Safe read-only compare: AUX0 (eDP) vs AUX2 (UNIPHY_C) + DDC1..4 MASK */
        uint32_t v = 0;
        static const struct { const char *n; uint32_t a; } kCmp[] = {
            {"AUX0_CTL",          0x5410u},
            {"AUX0_DPHY_TX_REF",  0x5418u},
            {"AUX0_DPHY_TX_CTL",  0x5419u},
            {"AUX0_DPHY_RX_CTL0", 0x541Au},
            {"AUX0_DPHY_RX_CTL1", 0x541Bu},
            {"AUX2_CTL",          0x5448u},
            {"AUX2_DPHY_TX_REF",  0x5450u},
            {"AUX2_DPHY_TX_CTL",  0x5451u},
            {"AUX2_DPHY_RX_CTL0", 0x5452u},
            {"AUX2_DPHY_RX_CTL1", 0x5453u},
            {"DDC1_MASK",         0x5D90u},
            {"DDC2_MASK",         0x5D94u},
            {"DDC3_MASK",         0x5D98u},
            {"DDC4_MASK",         0x5D9Cu},
            {"DDC3_EN",           0x5D9Au},
            {"DDC3_Y",            0x5D9Bu},
        };
        for (size_t i = 0; i < sizeof(kCmp) / sizeof(kCmp[0]); i++) {
            v = 0;
            int rc = ops.rreg32(ops.ctx, kCmp[i].a, &v);
            printf("%-18s 0x%05x = 0x%08x (rc=%d)\n", kCmp[i].n, kCmp[i].a, v, rc);
        }
        return 0;
    }
    if (strcmp(argv[1], "check-ob") == 0) {
        uint64_t ring_off = 0;
        uint32_t in_size = 0, wptr = 0;
        print_status(&ops);
        if (phxdp_dmub_check_ring(&ops, &ring_off, &in_size, &wptr) != 0) return 2;
        uint32_t cw4_base = 0, cw4_top = 0, cw5_base = 0, cw5_top = 0, cw5_lo = 0, cw5_hi = 0;
        ops.rreg32(ops.ctx, 0x34C0u + 0x01A9u, &cw4_base);
        ops.rreg32(ops.ctx, 0x34C0u + 0x01B1u, &cw4_top);
        ops.rreg32(ops.ctx, 0x34C0u + 0x01AAu, &cw5_base);
        ops.rreg32(ops.ctx, 0x34C0u + 0x01B2u, &cw5_top);
        ops.rreg32(ops.ctx, 0x34C0u + 0x01BFu, &cw5_lo);
        ops.rreg32(ops.ctx, 0x34C0u + 0x01C0u, &cw5_hi);
        printf("CW4      : base=0x%08x top=0x%08x\n", cw4_base, cw4_top);
        printf("CW5      : base=0x%08x top=0x%08x off=0x%08x_%08x\n",
               cw5_base, cw5_top, cw5_hi, cw5_lo);
        /* Scan INSIDE CW4 (0x1fc02000..0x1fc0ffff) in 1KB chunks */
        uint64_t cw4_limit = ring_off + 0x10000ull; /* CW4 top = +64 KB */
        if (cw4_limit > ops.fb_size) cw4_limit = ops.fb_size;
        uint32_t found = 0;
        for (uint64_t blk = ring_off + in_size; blk + 0x400ull <= cw4_limit; blk += 0x400ull) {
            uint32_t nz = 0;
            for (uint32_t off = 0; off < 0x400u; off += 4u) {
                uint32_t v = 0;
                if (ops.vram_rd32(ops.ctx, blk + off, &v) != 0) {
                    printf("VRAM read error at 0x%llx\n", (unsigned long long)(blk + off));
                    return 4;
                }
                if (v != 0u) nz++;
            }
            if (nz == 0u) {
                uint64_t r4_addr = 0x80000000ull + (blk - ring_off);
                printf("FREE 1KB IN CW4: vram_off=0x%llx  DMCUB_R4_ADDR=0x%08llx\n",
                       (unsigned long long)blk, (unsigned long long)r4_addr);
                found++;
                if (found >= 8u) break;
            }
        }
        if (found == 0u) {
            printf("No all-zero 1KB block inside CW4 (0x%llx..0x%llx)\n",
                   (unsigned long long)(ring_off + in_size), (unsigned long long)cw4_limit);
        }
        return 0;
    }
    if (strcmp(argv[1], "query") == 0) {
        uint8_t phys[2] = {2u, 3u};
        int n = 2;
        if (argc >= 3) {
            phys[0] = (uint8_t)strtoul(argv[2], NULL, 0);
            n = 1;
        }
        print_status(&ops);
        for (int i = 0; i < n; i++) {
            DpAltStatus alt = {0};
            int rc = phxdp_dmub_query_dp_alt(&ops, phys[i], &alt);
            if (rc == 0) {
                printf("PHY%u     : is_usb=%u is_dp_alt_disable=%u is_dp4=%u\n",
                       alt.phy_id, alt.is_usb, alt.is_dp_alt_disable, alt.is_dp4);
            } else {
                printf("PHY%u     : ERROR rc=%d\n", phys[i], rc);
            }
        }
        return 0;
    }
    if (strcmp(argv[1], "edid-direct") == 0 ||
        strcmp(argv[1], "train-direct") == 0 ||
        strcmp(argv[1], "colorbar") == 0 ||
        strcmp(argv[1], "hubp-static") == 0) {
        bool do_train = (strcmp(argv[1], "train-direct") == 0 ||
                         strcmp(argv[1], "colorbar") == 0 ||
                         strcmp(argv[1], "hubp-static") == 0);
        bool do_colorbar = (strcmp(argv[1], "colorbar") == 0 ||
                            strcmp(argv[1], "hubp-static") == 0);
        bool do_hubp_static = (strcmp(argv[1], "hubp-static") == 0);
        uint8_t phy = (argc >= 3 && argv[2][0] != '-') ? (uint8_t)strtoul(argv[2], NULL, 0) : 2u;
        const DpPortProfile *p = phxdp_profile_by_phy(phy);
        if (!p) { fprintf(stderr, "Invalid phy_id=%u (use 2)\n", phy); return 1; }
        DirectAuxAdapter adapter = { .base_ops = ops, .aux_inst = phy };
        DpHwOps dops = ops;
        dops.ctx = &adapter;
        dops.rreg32 = adapter_rreg32;
        dops.wreg32 = adapter_wreg32;
        dops.vram_rd32 = adapter_vram_rd32;
        dops.vram_wr32 = adapter_vram_wr32;
        dops.mock_aux = live_direct_aux_cb;

        DpAltStatus alt = {0};
        if (phxdp_dmub_query_dp_alt(&dops, phy, &alt) != 0) return 2;
        printf("PORT     : %s (is_usb=%u disabled=%u dp4=%u)\n",
               p->name, alt.is_usb, alt.is_dp_alt_disable, alt.is_dp4);
        if (alt.is_dp_alt_disable != 0u) {
            fprintf(stderr, "USB-C port is NOT in DP Alt Mode right now (cable unplugged / reversed / monitor off).\n");
            return 2;
        }

        /* Retry DPCD read until sink wakes (avoid false DP 0.0) */
        DpSinkCaps caps;
        memset(&caps, 0, sizeof(caps));
        int rc = -1;
        for (int attempt = 0; attempt < 4; attempt++) {
            uint8_t wake_rev = 0;
            (void)phxdp_direct_dpcd_read(&ops, phy, DPCD_REV, &wake_rev, 1u);
            ops.delay_us(10000u);
            rc = phxdp_read_sink_caps(&dops, phy, &caps);
            if (rc == 0 && caps.rev >= 0x10u && caps.max_lanes > 0u) break;
            ops.delay_us(50000u);
        }
        if (rc != 0 || caps.rev < 0x10u) {
            fprintf(stderr, "DPCD read failed: rc=%d rev=0x%02x\n", rc, caps.rev);
            return 3;
        }
        printf("SINK     : DP %u.%u max=%s x%u (enhanced=%u tps3=%u tps4=%u)\n",
               (caps.rev >> 4) & 0xF, caps.rev & 0xF, phxdp_bw_name(caps.max_bw_code),
               caps.max_lanes, caps.enhanced_frame_cap, caps.tps3_cap, caps.tps4_cap);

        uint8_t edid[128] = {0};
        DpEdidInfo info = {0};
        int erc = phxdp_read_edid_128(&dops, phy, edid);
        if (erc == 0 && phxdp_parse_edid(edid, &info)) {
            printf("EDID     : %s (0x%04x) \"%s\" %ux%u (pixclk=%u kHz)\n",
                   info.mfg, info.product_id, info.monitor_name,
                   info.pref_width, info.pref_height, info.pref_pixclk_khz);
        } else {
            printf("EDID     : read rc=%d (hdr=%02x %02x)\n", erc, edid[0], edid[1]);
        }

        if (!do_train) return 0;

        uint32_t pixclk = info.pref_pixclk_khz ? info.pref_pixclk_khz : 148500u;
        DpLinkConfig cfg;
        if (!phxdp_select_link_config(&caps, &alt, pixclk, 8u, &cfg)) {
            fprintf(stderr, "No link config satisfies pixclk=%u kHz\n", pixclk);
            return 4;
        }
        printf("TRAINING : %s x%u (eff=%u kbps) ...\n",
               phxdp_bw_name(cfg.bw_code), cfg.lane_count, cfg.link_kbps);
        uint8_t ls[4] = {0};
        int trc = phxdp_link_train(&dops, p, &caps, &cfg, ls);
        printf("RESULT   : rc=%d (%s) final_laneset=0x%02x/0x%02x/0x%02x/0x%02x\n",
               trc, trc == 0 ? "LINK TRAINED OK!" : "FAILED", ls[0], ls[1], ls[2], ls[3]);
        if (trc != 0) return 5;
        if (do_colorbar) {
            int crc = phxdp_enable_colorbar_1080p60(&dops, p, &cfg);
            if (crc != 0) return 6;
            if (do_hubp_static) {
                /* Attach HUBP1 to scan VRAM 0x0E000000 WITHOUT publishing selector 115,
                 * so StrixAMDFBExt / WindowServer stay offline and cannot race eDP. */
                int drc = phxdp_attach_hubp1_1080p60(&dops, p, NULL, 0u, NULL);
                printf("HUBP1    : static scanout attach (no publish) -> rc=%d\n", drc);
                return drc == 0 ? 0 : 7;
            }
            return 0;
        }
        return 0;
    }
    if (strcmp(argv[1], "desktop") == 0) {
        fprintf(stderr,
                "phxdp: 'desktop' disabled for safety: publishing online state to "
                "StrixAMDFBExt while directly driving OTG1/HUBP1/DIG2 races with "
                "WindowServer/scanoutResetPipe and resets the internal display.\n");
        return 9;
    }
    if (strcmp(argv[1], "dpcd") == 0) {
        uint8_t phy = (argc >= 3 && argv[2][0] != '-') ? (uint8_t)strtoul(argv[2], NULL, 0) : 2u;
        bool use_direct = false;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--direct-aux") == 0) use_direct = true;
        }
        if (use_direct) {
            uint8_t raw[16] = {0};
            int rc = phxdp_direct_dpcd_read(&ops, phy, DPCD_REV, raw, sizeof(raw));
            if (rc != 0) {
                fprintf(stderr, "phxdp direct dpcd(%u) failed: rc=%d\n", phy, rc);
                return 2;
            }
            printf("DIRECT AUX%u DPCD[0..15]: ", phy);
            for (int i = 0; i < 16; i++) printf("%02x ", raw[i]);
            printf("\n");
            printf("DP %u.%u max=%s x%u (enhanced=%u tps3=%u tps4=%u)\n",
                   (raw[0] >> 4) & 0xF, raw[0] & 0xF, phxdp_bw_name(raw[1]),
                   raw[2] & 0x1Fu, (raw[2] >> 7) & 1u, (raw[2] >> 6) & 1u, (raw[3] >> 7) & 1u);
            return 0;
        }
        DpSinkCaps caps;
        int rc = phxdp_read_sink_caps(&ops, phy, &caps);
        if (rc != 0) {
            fprintf(stderr, "phxdp dpcd failed: rc=%d\n", rc);
            return 2;
        }
        printf("DP %u.%u max=%s x%u (enhanced=%u tps3=%u tps4=%u)\n",
               (caps.rev >> 4) & 0xF, caps.rev & 0xF, phxdp_bw_name(caps.max_bw_code),
               caps.max_lanes, caps.enhanced_frame_cap, caps.tps3_cap, caps.tps4_cap);
        uint8_t edid[128] = {0};
        DpEdidInfo info;
        if (phxdp_read_edid_128(&ops, phy, edid) == 0 && phxdp_parse_edid(edid, &info)) {
            printf("EDID: %s \"%s\" %ux%u (pixclk=%u kHz)\n",
                   info.mfg, info.monitor_name, info.pref_width, info.pref_height, info.pref_pixclk_khz);
        }
        return 0;
    }
    if (strcmp(argv[1], "init-outbox") == 0) {
        uint64_t ring_off = 0;
        uint32_t in_size = 0, wptr = 0, ob_base = 0, ob_size = 0;
        if (phxdp_dmub_check_ring(&ops, &ring_off, &in_size, &wptr) != 0) return 2;
        const uint32_t target_r4 = 0x80008400u; /* verified all-zero 1KB strictly inside CW4 */
        const uint32_t target_sz = 0x400u;
        const uint64_t target_vram = ring_off + (uint64_t)(target_r4 - 0x80000000u);
        (void)phxdp_dmub_check_outbox1(&ops, &ob_base, &ob_size);
        if (ob_base != target_r4 || ob_size != target_sz) {
            for (uint32_t off = 0; off < target_sz; off += 4u) {
                uint32_t v = 0;
                if (ops.vram_rd32(ops.ctx, target_vram + off, &v) != 0 || v != 0u) {
                    fprintf(stderr, "Refusing init-outbox: 0x%llx not all-zero (off=0x%x val=0x%08x)\n",
                            (unsigned long long)target_vram, off, v);
                    return 3;
                }
            }
            ops.wreg32(ops.ctx, REG_DMCUB_OUTBOX1_WPTR, 0u);
            ops.wreg32(ops.ctx, REG_DMCUB_OUTBOX1_RPTR, 0u);
            ops.wreg32(ops.ctx, REG_DMCUB_OUTBOX1_BASE, target_r4);
            ops.wreg32(ops.ctx, REG_DMCUB_OUTBOX1_SIZE, target_sz);
            phxdp_dmub_check_outbox1(&ops, &ob_base, &ob_size);
            printf("OUTBOX1 moved inside CW4: base=0x%08x size=0x%x (vram_off=0x%llx)\n",
                   ob_base, ob_size, (unsigned long long)target_vram);
        } else {
            printf("OUTBOX1 already inside CW4: base=0x%08x size=0x%x\n", ob_base, ob_size);
        }
        /* Always send DMUB_CMD__OUTBOX1_ENABLE (type=71, enable=1) */
        uint8_t en_cmd[64];
        memset(en_cmd, 0, sizeof(en_cmd));
        phxdp_put_le32(en_cmd, 71u | (4u << 24));
        phxdp_put_le32(en_cmd + 4u, 1u);
        int en_rc = phxdp_dmub_send_cmd(&ops, "OUTBOX1_ENABLE", en_cmd, 200u, true);
        printf("OUTBOX1_ENABLE -> rc=%d hdr=0x%08x\n", en_rc, phxdp_get_le32(en_cmd));
        return en_rc == 0 ? 0 : 4;
    }
    if (strcmp(argv[1], "train") == 0) {
        bool apply = (argc >= 3 && strcmp(argv[argc - 1], "--apply") == 0);
        if (!apply) {
            fprintf(stderr, "Refusing live link training without explicit --apply flag.\n");
            return 3;
        }
        uint8_t phy = (argc >= 4) ? (uint8_t)strtoul(argv[2], NULL, 0) : 2u;
        const DpPortProfile *p = phxdp_profile_by_phy(phy);
        if (!p) { fprintf(stderr, "Invalid phy_id=%u (use 2 or 3)\n", phy); return 4; }
        DpAltStatus alt = {0};
        DpSinkCaps caps;
        DpEdidInfo info = {0};
        if (phxdp_dmub_query_dp_alt(&ops, phy, &alt) != 0) return 5;
        if (phxdp_read_sink_caps(&ops, phy, &caps) != 0) return 6;
        uint8_t edid[128] = {0};
        uint32_t pixclk = 148500u; /* 1080p60 fallback */
        if (phxdp_read_edid_128(&ops, phy, edid) == 0 && phxdp_parse_edid(edid, &info) && info.pref_pixclk_khz) {
            pixclk = info.pref_pixclk_khz;
        }
        DpLinkConfig cfg;
        if (!phxdp_select_link_config(&caps, &alt, pixclk, 8u, &cfg)) return 7;
        uint8_t ls[4] = {0};
        int rc = phxdp_link_train(&ops, p, &caps, &cfg, ls);
        printf("link_train(%s, %s x%u) -> rc=%d laneset0=0x%02x\n",
               p->name, phxdp_bw_name(cfg.bw_code), cfg.lane_count, rc, ls[0]);
        return rc == 0 ? 0 : 8;
    }

    fprintf(stderr, "Usage: %s selftest | status | query [phy] | dpcd [phy] | train [phy] --apply\n", argv[0]);
    return 1;
}
