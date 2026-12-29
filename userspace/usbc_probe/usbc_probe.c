/*
 * usbc_probe.c — SAFE, allow-listed read-only DCN 3.5 probe.
 * ONLY reads exact verified register addresses from phxhdmi_common.h and PhxAMDFB_Layout.h.
 * NO blind range sweeps (sweeping power-gated DCN addresses can trigger a hardware reset).
 */
#include <IOKit/IOKitLib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define PHXN_UC_TYPE       0x4E34384Eu
#define PHXN_SEL_HELLO     0u
#define PHXN_SEL_READREGS  2u

struct named_reg {
    const char *name;
    uint32_t addr;
};

/* Every address below is verbatim from phxhdmi_common.h / PhxAMDFB_Layout.h / kReadOnlyRegs[] */
static const struct named_reg kSafeRegs[] = {
    {"DMCUB_INBOX1_BASE",  0x3694u},
    {"DMCUB_INBOX1_SIZE",  0x3695u},
    {"DMCUB_INBOX1_WPTR",  0x3696u},
    {"DMCUB_INBOX1_RPTR",  0x3697u},
    {"DMCUB_SCRATCH0",     0x36A3u},
    {"DMCUB_SCRATCH1",     0x36A4u},
    {"DMCUB_CNTL",         0x36B6u},
    {"HPD0_INT_STATUS",    0x53D4u},
    {"HPD1_INT_STATUS",    0x53DCu},
    {"HPD2_INT_STATUS",    0x53E4u},
    {"HPD3_INT_STATUS",    0x53ECu},
    {"DP_AUX0_SW_CTRL",    0x5411u},
    {"DP_AUX0_ARB_CTRL",   0x5412u},
    {"DP_AUX0_SW_STATUS",  0x5414u},
    {"DIG1_FE_EN_CNTL",    0x5679u},
    {"DIG1_BE_EN_CNTL",    0x56A1u},
    {"DC_GPIO_DDC1_Y",     0x5D93u},
    {"DC_GPIO_DDC2_Y",     0x5D97u},
    {"DC_GPIO_DDC3_Y",     0x5D9Bu},
    {"DC_GPIO_DDC4_Y",     0x5D9Fu},
    {"DC_GPIO_HPD_Y",      0x5DB7u},
};

static io_connect_t g_conn = MACH_PORT_NULL;

static int open_phx(void) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching("PhxBringup"));
    if (!svc) {
        fprintf(stderr, "ERROR: PhxBringup service not found\n");
        return -1;
    }
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), PHXN_UC_TYPE, &g_conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "ERROR: IOServiceOpen failed: 0x%08x\n", kr);
        return -1;
    }
    uint64_t in[2] = {1, 0}, out[4] = {0};
    uint32_t out_cnt = 4;
    kr = IOConnectCallScalarMethod(g_conn, PHXN_SEL_HELLO, in, 2, out, &out_cnt);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "ERROR: HELLO failed: 0x%08x\n", kr);
        return -1;
    }
    return 0;
}

static int read_reg(uint32_t addr, uint32_t *val) {
    uint64_t in[3] = {addr, 1, 0xFFFFFFFFull};
    size_t sz = sizeof(*val);
    kern_return_t kr = IOConnectCallMethod(g_conn, PHXN_SEL_READREGS,
                                           in, 3, NULL, 0,
                                           NULL, NULL, val, &sz);
    return (kr == KERN_SUCCESS) ? 0 : (int)kr;
}

int main(int argc, char **argv) {
    const char *out_path = NULL;
    if (argc >= 3 && strcmp(argv[1], "-o") == 0) {
        out_path = argv[2];
    }
    if (open_phx() != 0) return 2;
    FILE *fp = out_path ? fopen(out_path, "w") : stdout;
    if (!fp) return 3;

    for (size_t i = 0; i < sizeof(kSafeRegs) / sizeof(kSafeRegs[0]); i++) {
        uint32_t v = 0;
        int err = read_reg(kSafeRegs[i].addr, &v);
        if (err) {
            fprintf(fp, "%-20s 0x%05x ERR=0x%08x\n",
                    kSafeRegs[i].name, kSafeRegs[i].addr, (unsigned)err);
            if (err == (int)0xe00002c1) {
                fprintf(stderr, "ERROR: root required (kr=0xe00002c1)\n");
                if (out_path) fclose(fp);
                return 4;
            }
        } else {
            fprintf(fp, "%-20s 0x%05x = 0x%08x\n",
                    kSafeRegs[i].name, kSafeRegs[i].addr, v);
        }
    }
    if (out_path) fclose(fp);
    return 0;
}
