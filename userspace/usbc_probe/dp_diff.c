/* Read-only comparison of working DP0/DIG0 (eDP) vs active DP2/DIG2 (usbc0). */
#include <IOKit/IOKitLib.h>
#include <stdint.h>
#include <stdio.h>

#define PHXN_UC_TYPE       0x4E34384Eu
#define PHXN_SEL_HELLO     0u
#define PHXN_SEL_READREGS  2u

static io_connect_t g_conn = MACH_PORT_NULL;

static int open_phx(void) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PhxBringup"));
    if (!svc) return -1;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), PHXN_UC_TYPE, &g_conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) return -1;
    uint64_t in[2] = {1, 0}, out[4] = {0};
    uint32_t out_cnt = 4;
    return (IOConnectCallScalarMethod(g_conn, PHXN_SEL_HELLO, in, 2, out, &out_cnt) == KERN_SUCCESS) ? 0 : -1;
}

static uint32_t rd(uint32_t addr) {
    uint64_t in[3] = {addr, 1, 0xFFFFFFFFull};
    uint32_t val = 0xFFFFFFFFu;
    size_t sz = sizeof(val);
    if (IOConnectCallMethod(g_conn, PHXN_SEL_READREGS, in, 3, NULL, 0, NULL, NULL, &val, &sz) != KERN_SUCCESS) {
        return 0xFFFFFFFFu;
    }
    return val;
}

int main(void) {
    if (open_phx() != 0) {
        fprintf(stderr, "open PhxBringup failed\n");
        return 1;
    }
    uint32_t symc = rd(0x0162u);
    if ((symc & 0x11u) == 0u) {
        fprintf(stderr, "SYMCLKC=0x%08x (off); refusing DIG2/DP2 read\n", symc);
        return 2;
    }
    static const struct { const char *name; uint32_t r0; uint32_t r2; } kPairs[] = {
        {"STREAM_MAPPER",      0x53CDu, 0x53CFu},
        {"DIG_FE_CNTL",        0x5553u, 0x579Bu},
        {"DIG_FE_CLK_CNTL",    0x5554u, 0x579Cu},
        {"DIG_FE_EN_CNTL",     0x5555u, 0x579Du},
        {"DIG_FIFO_CTRL0",     0x555Bu, 0x57A3u},
        {"DIG_BE_CLK_CNTL",    0x557Bu, 0x57C3u},
        {"DIG_BE_CNTL",        0x557Cu, 0x57C4u},
        {"DIG_BE_EN_CNTL",     0x557Du, 0x57C5u},
        {"DP_LINK_CNTL",       0x55DEu, 0x5826u},
        {"DP_PIXEL_FORMAT",    0x55DFu, 0x5827u},
        {"DP_MSA_COLORIMETRY", 0x55E0u, 0x5828u},
        {"DP_CONFIG",          0x55E1u, 0x5829u},
        {"DP_VID_STREAM_CNTL", 0x55E2u, 0x582Au},
        {"DP_STEER_FIFO",      0x55E3u, 0x582Bu},
        {"DP_MSA_MISC",        0x55E4u, 0x582Cu},
        {"DP_VID_TIMING",      0x55E6u, 0x582Eu},
        {"DP_VID_N",           0x55E7u, 0x582Fu},
        {"DP_VID_M",           0x55E8u, 0x5830u},
        {"DP_LINK_FRAMING",    0x55E9u, 0x5831u},
        {"DP_VID_MSA_VBID",    0x55EBu, 0x5833u},
        {"DP_DPHY_CNTL",       0x55EDu, 0x5835u},
        {"DP_DPHY_SCRAM_CNTL", 0x55F4u, 0x583Cu},
        {"DP_SEC_CNTL",        0x5601u, 0x5849u},
        {"DP_MSA_PARAM1",      0x5622u, 0x586Au},
        {"DP_MSA_PARAM2",      0x5623u, 0x586Bu},
        {"DP_MSA_PARAM3",      0x5624u, 0x586Cu},
        {"DP_MSA_PARAM4",      0x5625u, 0x586Du},
    };
    printf("CLOCKS: DENTIST_DISPCLK=0x%08x OTG_DIV=0x%08x DTO0_CTL=0x%08x DTO0_MOD=%u DTO1_CTL=0x%08x DTO1_PH=%u DTO1_MOD=%u\n",
           rd(0x0124u), rd(0x012Fu), rd(0x0140u), rd(0x0142u), rd(0x0144u), rd(0x0145u), rd(0x0146u));
    printf("%-20s  %-10s  %-10s\n", "REGISTER", "DP0(eDP)", "DP2(usbc0)");
    for (size_t i = 0; i < sizeof(kPairs) / sizeof(kPairs[0]); i++) {
        uint32_t v0 = rd(kPairs[i].r0);
        uint32_t v2 = rd(kPairs[i].r2);
        printf("%-20s  0x%08x  0x%08x%s\n", kPairs[i].name, v0, v2, (v0 != v2) ? "  <--" : "");
    }
    return 0;
}
