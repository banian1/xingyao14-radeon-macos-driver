/*
 * dp_aux_probe.c — Verified DCN 3.5 DP_AUXn DPCD + EDID reader.
 * Exact register offsets from AMD dcn_3_5_0_offset.h (DCN_SEG2 = 0x34C0):
 *   DP_AUX0_SW_CONTROL = 0x5411, stride = 0x1C (28 dwords)
 *   DP_AUX3 (dig3/HPD3/bit24):
 *     AUX_CONTROL   = 0x5464
 *     SW_CONTROL    = 0x5465
 *     ARB_CONTROL   = 0x5466
 *     SW_INT_CTRL   = 0x5467
 *     SW_STATUS     = 0x5468
 *     SW_DATA       = 0x546A
 */
#include <IOKit/IOKitLib.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PHXN_UC_TYPE          0x4E34384Eu
#define PHXN_SEL_HELLO        0u
#define PHXN_SEL_READREGS     2u
#define PHXN_SEL_DBG_WRITE_REG 108u

#define REG_DC_GPIO_HPD_Y     0x5DB7u
#define REG_HPD3_INT_STATUS   0x53ECu
#define REG_DP_AUX0_BASE      0x5410u
#define DP_AUX_STRIDE         0x001Cu

struct aux_regs {
    uint32_t control;
    uint32_t sw_control;
    uint32_t arb_control;
    uint32_t sw_int_ctrl;
    uint32_t sw_status;
    uint32_t sw_data;
};

static struct aux_regs get_aux_regs(uint32_t idx) {
    uint32_t base = REG_DP_AUX0_BASE + idx * DP_AUX_STRIDE;
    struct aux_regs r = {
        .control     = base + 0x0u, /* 0x5410 for aux0, 0x5464 for aux3 */
        .sw_control  = base + 0x1u, /* 0x5411 for aux0, 0x5465 for aux3 */
        .arb_control = base + 0x2u, /* 0x5412 for aux0, 0x5466 for aux3 */
        .sw_int_ctrl = base + 0x3u, /* 0x5413 for aux0, 0x5467 for aux3 */
        .sw_status   = base + 0x4u, /* 0x5414 for aux0, 0x5468 for aux3 */
        .sw_data     = base + 0x6u, /* 0x5416 for aux0, 0x546A for aux3 */
    };
    return r;
}

static io_connect_t g_conn = MACH_PORT_NULL;

static int open_phx(void) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching("PhxBringup"));
    if (!svc) {
        fprintf(stderr, "ERROR: PhxBringup not found\n");
        return -1;
    }
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), PHXN_UC_TYPE, &g_conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "ERROR: IOServiceOpen: 0x%08x\n", kr);
        return -1;
    }
    uint64_t in[2] = {1, 0}, out[4] = {0};
    uint32_t out_cnt = 4;
    kr = IOConnectCallScalarMethod(g_conn, PHXN_SEL_HELLO, in, 2, out, &out_cnt);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "ERROR: HELLO: 0x%08x\n", kr);
        return -1;
    }
    return 0;
}

static int rreg32(uint32_t addr, uint32_t *val) {
    uint64_t in[3] = {addr, 1, 0xFFFFFFFFull};
    size_t sz = sizeof(*val);
    kern_return_t kr = IOConnectCallMethod(g_conn, PHXN_SEL_READREGS,
                                           in, 3, NULL, 0,
                                           NULL, NULL, val, &sz);
    return (kr == KERN_SUCCESS) ? 0 : (int)kr;
}

static int wreg32(uint32_t addr, uint32_t val) {
    uint64_t in[2] = {addr, val}, out[1] = {0};
    uint32_t out_cnt = 1;
    kern_return_t kr = IOConnectCallScalarMethod(g_conn, PHXN_SEL_DBG_WRITE_REG,
                                                 in, 2, out, &out_cnt);
    return (kr == KERN_SUCCESS) ? 0 : (int)kr;
}

static int aux_xfer(const struct aux_regs *r, uint8_t req_cmd, uint32_t addr,
                    const uint8_t *wdata, uint32_t len, uint8_t *rdata,
                    uint32_t *out_status) {
    if (len > 16) return -1;
    uint32_t v = 0;

    if (wreg32(r->arb_control, 0x00010000u) != 0) return -10;
    bool arb_ok = false;
    for (int i = 0; i < 400; i++) {
        if (rreg32(r->arb_control, &v) == 0 && v != 0xFFFFFFFFu && (v & 0x0Cu) == 0x04u) {
            arb_ok = true;
            break;
        }
        usleep(25);
    }
    if (!arb_ok) {
        wreg32(r->arb_control, 0x00020000u);
        return -1;
    }

    uint32_t ictrl = 0;
    rreg32(r->sw_int_ctrl, &ictrl);
    wreg32(r->sw_int_ctrl, ictrl | 0x2u);

    bool is_read = (req_cmd & 0x10u) != 0;
    bool is_i2c_bare = (len == 0);
    uint32_t tx_bytes = is_i2c_bare ? 3u : (is_read ? 4u : (len + 4u));
    wreg32(r->sw_control, tx_bytes << 16);

    uint32_t b0 = (uint32_t)(req_cmd | ((addr >> 16) & 0x0Fu));
    wreg32(r->sw_data, 0x80000000u | (b0 << 8));
    wreg32(r->sw_data, addr & 0xFF00u);
    wreg32(r->sw_data, (addr & 0xFFu) << 8);
    if (!is_i2c_bare) {
        wreg32(r->sw_data, ((len - 1u) & 0xFFu) << 8);
        if (!is_read && wdata) {
            for (uint32_t i = 0; i < len; i++) {
                wreg32(r->sw_data, ((uint32_t)wdata[i]) << 8);
            }
        }
    }

    wreg32(r->sw_control, (tx_bytes << 16) | 0x1u);

    uint32_t status = 0;
    bool done = false;
    for (int i = 0; i < 400; i++) {
        if (rreg32(r->sw_status, &status) == 0 && status != 0xFFFFFFFFu && (status & 0x1u) != 0) {
            done = true;
            break;
        }
        usleep(25);
    }
    if (out_status) *out_status = status;
    if (!done) {
        wreg32(r->arb_control, 0x00020000u);
        return -2;
    }

    int ret = -3;
    if ((status & 0xDE5580u) == 0) {
        uint32_t reply_bytes = (status >> 24) & 0x1Fu;
        if (reply_bytes > 0) {
            uint8_t rbuf[32] = {0};
            wreg32(r->sw_data, 0x80000001u);
            for (uint32_t i = 0; i <= reply_bytes; i++) {
                uint32_t w = 0;
                rreg32(r->sw_data, &w);
                uint32_t idx = (w >> 16) & 0x1Fu;
                if (idx < reply_bytes) {
                    rbuf[idx] = (uint8_t)((w >> 8) & 0xFFu);
                }
            }
            ret = (int)(rbuf[0] & 0x30u);
            if (ret == 0 && is_read && rdata && reply_bytes >= 2u) {
                uint32_t ncopy = reply_bytes - 1u;
                if (ncopy > len) ncopy = len;
                memcpy(rdata, &rbuf[1], ncopy);
            }
        } else {
            ret = -2;
        }
    }

    rreg32(r->sw_int_ctrl, &ictrl);
    wreg32(r->sw_int_ctrl, ictrl | 0x2u);
    wreg32(r->arb_control, 0x00020000u);
    return ret;
}

static int dpcd_read(const struct aux_regs *r, uint32_t addr, uint8_t *buf, uint32_t len, uint32_t *st) {
    int rc = -1;
    for (int tries = 0; tries < 5; tries++) {
        rc = aux_xfer(r, 0x90u, addr, NULL, len, buf, st);
        if (rc == 0) return 0;
        if (rc != 0x20) break; /* retry only on DEFER */
        usleep(400);
    }
    return rc;
}

static int edid_read_128(const struct aux_regs *r, uint8_t edid[128]) {
    uint8_t off = 0x00;
    uint32_t st = 0;
    int rc = aux_xfer(r, 0x40u, 0x50u, &off, 1, NULL, &st); /* I2C write offset 0, MOT=1 */
    if (rc != 0) return rc;
    for (uint32_t pos = 0; pos < 128; pos += 16) {
        uint8_t cmd = (pos + 16 < 128) ? 0x50u : 0x10u; /* I2C read MOT=1, last MOT=0 */
        rc = aux_xfer(r, cmd, 0x50u, NULL, 16, &edid[pos], &st);
        if (rc != 0) return rc;
    }
    return 0;
}

static const char *link_rate_name(uint8_t code) {
    switch (code) {
    case 0x06: return "1.62 Gbps (RBR)";
    case 0x0A: return "2.70 Gbps (HBR)";
    case 0x14: return "5.40 Gbps (HBR2)";
    case 0x1E: return "8.10 Gbps (HBR3)";
    default:   return "unknown";
    }
}

static void probe_aux(uint32_t idx, bool do_xfer) {
    struct aux_regs r = get_aux_regs(idx);
    uint32_t ctl = 0, swc = 0, arb = 0, st = 0;
    rreg32(r.control, &ctl);
    rreg32(r.sw_control, &swc);
    rreg32(r.arb_control, &arb);
    rreg32(r.sw_status, &st);
    printf("\n=== DP_AUX%u (CTL=0x%05x SWC=0x%05x ARB=0x%05x ST=0x%05x DATA=0x%05x) ===\n",
           idx, r.control, r.sw_control, r.arb_control, r.sw_status, r.sw_data);
    printf("  regs: CTL=0x%08x SWC=0x%08x ARB=0x%08x ST=0x%08x\n", ctl, swc, arb, st);
    if (!do_xfer) return;

    uint8_t dpcd[16] = {0};
    uint32_t xst = 0;
    int rc = dpcd_read(&r, 0x00000u, dpcd, 16, &xst);
    if (rc != 0) {
        printf("  DPCD read failed: rc=%d (sw_status=0x%08x)\n", rc, xst);
        return;
    }
    printf("  DPCD[0..15]: ");
    for (int i = 0; i < 16; i++) printf("%02x ", dpcd[i]);
    printf("\n");
    printf("  REV=%u.%u  MAX_RATE=0x%02x (%s)  MAX_LANES=%u  TPS3=%u  TPS4=%u\n",
           (dpcd[0] >> 4) & 0xF, dpcd[0] & 0xF,
           dpcd[1], link_rate_name(dpcd[1]),
           dpcd[2] & 0x1F,
           (dpcd[2] >> 6) & 1,
           (dpcd[3] >> 7) & 1);

    uint8_t edid[128] = {0};
    int erc = edid_read_128(&r, edid);
    if (erc == 0 && edid[0] == 0x00 && edid[1] == 0xFF && edid[7] == 0x00) {
        uint16_t mfg = ((uint16_t)edid[8] << 8) | edid[9];
        char mname[4] = {
            (char)('A' - 1 + ((mfg >> 10) & 0x1F)),
            (char)('A' - 1 + ((mfg >> 5) & 0x1F)),
            (char)('A' - 1 + (mfg & 0x1F)),
            '\0'
        };
        uint16_t pid = (uint16_t)edid[10] | ((uint16_t)edid[11] << 8);
        printf("  EDID OK! MFG=%s PID=0x%04x\n", mname, pid);
        /* Print monitor name descriptor (tag 0xFC) if present */
        for (int off = 54; off <= 108; off += 18) {
            if (edid[off] == 0 && edid[off+1] == 0 && edid[off+2] == 0 && edid[off+3] == 0xFC) {
                char name[14] = {0};
                memcpy(name, &edid[off+5], 13);
                for (int k = 12; k >= 0 && (name[k] == '\n' || name[k] == ' ' || name[k] == '\0'); k--)
                    name[k] = '\0';
                printf("  MONITOR NAME: \"%s\"\n", name);
            }
        }
        /* Preferred DTD */
        uint32_t pclk_10khz = (uint32_t)edid[54] | ((uint32_t)edid[55] << 8);
        uint32_t hact = (uint32_t)edid[56] | (((uint32_t)edid[58] & 0xF0u) << 4);
        uint32_t vact = (uint32_t)edid[59] | (((uint32_t)edid[61] & 0xF0u) << 4);
        if (pclk_10khz) {
            printf("  PREFERRED DTD: %ux%u (pixclk=%u kHz)\n", hact, vact, pclk_10khz * 10u);
        }
    } else {
        printf("  EDID read rc=%d (hdr=%02x %02x)\n", erc, edid[0], edid[1]);
    }
}

int main(int argc, char **argv) {
    if (open_phx() != 0) return 2;
    uint32_t hpd_y = 0, hpd3 = 0;
    int err = rreg32(REG_DC_GPIO_HPD_Y, &hpd_y);
    if (err) {
        fprintf(stderr, "ERROR: root required (kr=0x%08x)\n", (unsigned)err);
        return 3;
    }
    rreg32(REG_HPD3_INT_STATUS, &hpd3);
    printf("HPD_Y=0x%08x (bit0_eDP=%u bit8_HPD2=%u bit16_HPD3=%u bit24_HPD4=%u)\n",
           hpd_y, (hpd_y>>0)&1, (hpd_y>>8)&1, (hpd_y>>16)&1, (hpd_y>>24)&1);
    printf("HPD3_INT_STATUS=0x%08x (sense=%u)\n", hpd3, (hpd3>>1)&1);

    if (argc >= 2) {
        uint32_t idx = (uint32_t)strtoul(argv[1], NULL, 0);
        if (idx > 4) {
            fprintf(stderr, "ERROR: aux_idx must be 0..4\n");
            return 1;
        }
        probe_aux(idx, true);
    } else {
        /* Safe default: check DP_AUX3 (dig3/HPD3/bit24) only */
        probe_aux(3, true);
    }
    return 0;
}
