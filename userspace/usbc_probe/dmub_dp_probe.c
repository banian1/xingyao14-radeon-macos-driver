/*
 * dmub_dp_probe.c — Safe DMCUB INBOX1 probe for USB-C DP Alt Mode.
 * ZERO accesses to DP_AUX1..4 MMIO registers (0x542C..0x548F).
 * Reuses the exact DMCUB INBOX1 protocol proven in userspace/phxhdmi/phxhdmi_link.c
 * and the exact struct layouts from Linux amdgpu dmub/inc/dmub_cmd.h.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PHXN_UC_TYPE            0x4E34384Eu
#define PHXN_SEL_HELLO          0u
#define PHXN_SEL_READREGS       2u
#define PHXN_SEL_DBG_VRAM_READ  102u
#define PHXN_SEL_DBG_WRITE_REG  108u
#define PHXN_SEL_DBG_VRAM_WRITE 109u

/* Verified DCN 3.5 addresses from phxhdmi_common.h & AMD dcn_3_5_0_offset.h */
#define REG_DMCUB_R4_OFF        0x3656u
#define REG_DMCUB_R4_OFF_HI     0x3657u
#define REG_DMCUB_INBOX1_BASE   0x3694u
#define REG_DMCUB_INBOX1_SIZE   0x3695u
#define REG_DMCUB_INBOX1_WPTR   0x3696u
#define REG_DMCUB_INBOX1_RPTR   0x3697u
#define REG_DMCUB_OUTBOX1_BASE  0x369Cu
#define REG_DMCUB_OUTBOX1_SIZE  0x369Du
#define REG_DMCUB_OUTBOX1_WPTR  0x369Eu
#define REG_DMCUB_OUTBOX1_RPTR  0x369Fu
#define REG_DMCUB_SCRATCH0      0x36A3u
#define REG_DMCUB_CNTL          0x36B6u
#define REG_HPD3_INT_STATUS     0x53ECu
#define REG_DC_GPIO_HPD_Y       0x5DB7u

#define DMUB_CMD_VBIOS                  128u
#define DMUB_SUB_QUERY_DP_ALT           26u
#define DMUB_HDR_RET_STATUS             (1u << 16)

struct ctx {
    io_connect_t conn;
    uint64_t fb_mc_base;
    uint64_t fb_size;
};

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

static int open_phx(struct ctx *c) {
    memset(c, 0, sizeof(*c));
    c->fb_mc_base = 0x8000000000ull;
    c->fb_size = 0x80000000ull;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching("PhxBringup"));
    if (!svc) {
        fprintf(stderr, "ERROR: PhxBringup not found\n");
        return -1;
    }
    (void)read_u64_prop(svc, CFSTR("phx-fb-mc-base"), &c->fb_mc_base);
    (void)read_u64_prop(svc, CFSTR("phx-fb-size"), &c->fb_size);
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), PHXN_UC_TYPE, &c->conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "ERROR: IOServiceOpen: 0x%08x\n", kr);
        return -2;
    }
    uint64_t in[2] = {1, 0}, out[4] = {0};
    uint32_t cnt = 4;
    kr = IOConnectCallScalarMethod(c->conn, PHXN_SEL_HELLO, in, 2, out, &cnt);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "ERROR: HELLO: 0x%08x\n", kr);
        return -3;
    }
    return 0;
}

static int rreg32(struct ctx *c, uint32_t addr, uint32_t *val) {
    uint64_t in[3] = {addr, 1, 0xFFFFFFFFull};
    size_t sz = sizeof(*val);
    kern_return_t kr = IOConnectCallMethod(c->conn, PHXN_SEL_READREGS,
                                           in, 3, NULL, 0, NULL, NULL, val, &sz);
    return (kr == KERN_SUCCESS) ? 0 : (int)kr;
}

static int wreg32(struct ctx *c, uint32_t addr, uint32_t val) {
    uint64_t in[2] = {addr, val}, out[1] = {0};
    uint32_t cnt = 1;
    kern_return_t kr = IOConnectCallScalarMethod(c->conn, PHXN_SEL_DBG_WRITE_REG,
                                                 in, 2, out, &cnt);
    return (kr == KERN_SUCCESS) ? 0 : (int)kr;
}

static int vram_rd32(struct ctx *c, uint64_t off, uint32_t *val) {
    uint64_t in[2] = {off, 1};
    size_t sz = sizeof(*val);
    kern_return_t kr = IOConnectCallMethod(c->conn, PHXN_SEL_DBG_VRAM_READ,
                                           in, 2, NULL, 0, NULL, NULL, val, &sz);
    return (kr == KERN_SUCCESS) ? 0 : (int)kr;
}

static int vram_wr32(struct ctx *c, uint64_t off, uint32_t val) {
    uint64_t in[2] = {off, val};
    kern_return_t kr = IOConnectCallScalarMethod(c->conn, PHXN_SEL_DBG_VRAM_WRITE,
                                                 in, 2, NULL, NULL);
    return (kr == KERN_SUCCESS) ? 0 : (int)kr;
}

static uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static int print_status(struct ctx *c, uint64_t *out_ring_off, uint32_t *out_size,
                        uint32_t *out_wptr) {
    uint32_t cntl = 0, scratch0 = 0, r4_lo = 0, r4_hi = 0;
    uint32_t in_base = 0, in_size = 0, in_wptr = 0, in_rptr = 0;
    uint32_t ob_base = 0, ob_size = 0, ob_wptr = 0, ob_rptr = 0;
    uint32_t hpd_y = 0, hpd3 = 0;
    int err = rreg32(c, REG_DMCUB_CNTL, &cntl);
    if (err) {
        fprintf(stderr, "ERROR: root required (kr=0x%08x)\n", (unsigned)err);
        return -1;
    }
    rreg32(c, REG_DMCUB_SCRATCH0, &scratch0);
    rreg32(c, REG_DMCUB_R4_OFF, &r4_lo);
    rreg32(c, REG_DMCUB_R4_OFF_HI, &r4_hi);
    rreg32(c, REG_DMCUB_INBOX1_BASE, &in_base);
    rreg32(c, REG_DMCUB_INBOX1_SIZE, &in_size);
    rreg32(c, REG_DMCUB_INBOX1_WPTR, &in_wptr);
    rreg32(c, REG_DMCUB_INBOX1_RPTR, &in_rptr);
    rreg32(c, REG_DMCUB_OUTBOX1_BASE, &ob_base);
    rreg32(c, REG_DMCUB_OUTBOX1_SIZE, &ob_size);
    rreg32(c, REG_DMCUB_OUTBOX1_WPTR, &ob_wptr);
    rreg32(c, REG_DMCUB_OUTBOX1_RPTR, &ob_rptr);
    rreg32(c, REG_DC_GPIO_HPD_Y, &hpd_y);
    rreg32(c, REG_HPD3_INT_STATUS, &hpd3);

    uint64_t r4_mc = ((uint64_t)r4_hi << 32) | (uint64_t)r4_lo;
    printf("FB: mc_base=0x%llx size=0x%llx\n",
           (unsigned long long)c->fb_mc_base, (unsigned long long)c->fb_size);
    printf("DMCUB: CNTL=0x%08x SCRATCH0=0x%08x R4_MC=0x%llx\n",
           cntl, scratch0, (unsigned long long)r4_mc);
    printf("INBOX1 : base=0x%08x size=0x%x wptr=0x%x rptr=0x%x\n",
           in_base, in_size, in_wptr, in_rptr);
    printf("OUTBOX1: base=0x%08x size=0x%x wptr=0x%x rptr=0x%x\n",
           ob_base, ob_size, ob_wptr, ob_rptr);
    printf("HPD_Y=0x%08x (bit0_eDP=%u bit24_HPD4=%u) | HPD3_INT_STATUS=0x%08x (sense=%u)\n",
           hpd_y, (hpd_y & 1u), (hpd_y >> 24) & 1u, hpd3, (hpd3 >> 1) & 1u);

    if ((cntl & 0x00010000u) == 0 || (scratch0 & 2u) == 0) {
        fprintf(stderr, "DMCUB not ready\n");
        return -2;
    }
    if (in_size < 256u || in_size > 65536u || (in_size % 64u) != 0u ||
        in_wptr >= in_size || in_rptr >= in_size || (in_wptr % 64u) != 0u ||
        in_base < 0x80000000u || r4_mc < c->fb_mc_base) {
        fprintf(stderr, "DMCUB INBOX1 bounds invalid\n");
        return -3;
    }
    uint64_t ring_off = (r4_mc - c->fb_mc_base) + (uint64_t)(in_base - 0x80000000u);
    if (ring_off + in_size > c->fb_size) {
        fprintf(stderr, "DMCUB INBOX1 out of FB carveout (off=0x%llx)\n",
                (unsigned long long)ring_off);
        return -4;
    }
    printf("INBOX1 VRAM offset: 0x%llx (valid)\n", (unsigned long long)ring_off);
    if (out_ring_off) *out_ring_off = ring_off;
    if (out_size) *out_size = in_size;
    if (out_wptr) *out_wptr = in_wptr;
    return 0;
}

static int cmd_query_dp_alt(struct ctx *c, uint8_t phy_id) {
    uint64_t ring_off = 0;
    uint32_t in_size = 0, wptr = 0;
    if (print_status(c, &ring_off, &in_size, &wptr) != 0) return 2;

    uint32_t rptr = 0;
    rreg32(c, REG_DMCUB_INBOX1_RPTR, &rptr);
    if (rptr != wptr) {
        fprintf(stderr, "DMCUB busy (wptr=0x%x rptr=0x%x)\n", wptr, rptr);
        return 3;
    }

    uint8_t cmd[64];
    memset(cmd, 0, sizeof(cmd));
    uint32_t hdr = (uint32_t)DMUB_CMD_VBIOS |
                   ((uint32_t)DMUB_SUB_QUERY_DP_ALT << 8) |
                   DMUB_HDR_RET_STATUS |
                   (4u << 24); /* payload_bytes = 4 */
    put_le32(cmd, hdr);
    cmd[4] = phy_id;

    uint64_t slot_off = ring_off + wptr;
    for (uint32_t i = 0; i < 16u; i++) {
        if (vram_wr32(c, slot_off + i * 4u, get_le32(cmd + i * 4u)) != 0) {
            fprintf(stderr, "VRAM write failed at word %u\n", i);
            return 4;
        }
    }
    for (uint32_t i = 0; i < 16u; i++) {
        uint32_t got = 0;
        vram_rd32(c, slot_off + i * 4u, &got);
        if (got != get_le32(cmd + i * 4u)) {
            fprintf(stderr, "VRAM flush mismatch at word %u\n", i);
            return 5;
        }
    }

    uint32_t next_wptr = (wptr + 64u) % in_size;
    printf("Sending QUERY_DP_ALT(phy_id=%u) at slot 0x%x -> next_wptr=0x%x ...\n",
           phy_id, wptr, next_wptr);
    if (wreg32(c, REG_DMCUB_INBOX1_WPTR, next_wptr) != 0) {
        fprintf(stderr, "WPTR write failed\n");
        return 6;
    }

    bool ok = false;
    for (int i = 0; i < 2000; i++) {
        rreg32(c, REG_DMCUB_INBOX1_RPTR, &rptr);
        if (rptr == next_wptr) {
            ok = true;
            break;
        }
        usleep(100);
    }
    if (!ok) {
        fprintf(stderr, "TIMEOUT waiting for DMCUB RPTR (want=0x%x got=0x%x)\n",
                next_wptr, rptr);
        return 7;
    }

    /* Read back returned slot */
    uint8_t resp[64];
    for (uint32_t i = 0; i < 16u; i++) {
        uint32_t w = 0;
        vram_rd32(c, slot_off + i * 4u, &w);
        put_le32(resp + i * 4u, w);
    }
    printf("OK! Returned slot[0..15]: ");
    for (int i = 0; i < 16; i++) printf("%02x ", resp[i]);
    printf("\n");
    printf("  phy_id=%u  is_usb=%u  is_dp_alt_disable=%u  is_dp4=%u\n",
           resp[4], resp[5], resp[6], resp[7]);
    return 0;
}

int main(int argc, char **argv) {
    struct ctx c;
    if (open_phx(&c) != 0) return 1;

    if (argc >= 2 && strcmp(argv[1], "query-dp-alt") == 0) {
        uint8_t phy_id = (argc >= 3) ? (uint8_t)strtoul(argv[2], NULL, 0) : 3u;
        return cmd_query_dp_alt(&c, phy_id);
    }
    return print_status(&c, NULL, NULL, NULL) == 0 ? 0 : 2;
}
