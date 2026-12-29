/*
 * phxdp_stream.c — DCN 3.5 OTG1 + DPG1 + DIG2/DP2 color-bar test-pattern bring-up.
 *
 * Uses ONLY:
 *  - Verified OTG1 / ODM1 / OPP1 / DPG1 addresses from phxhdmi_common.h
 *  - Official DIG2 / DP2 addresses from AMD dcn_3_5_0_offset.h
 *  - Proven DMCUB_INBOX1 commands from phxhdmi_link.c
 */
#include "phxdp_common.h"

#include <stdio.h>

/* Verified DCN 3.5 segment bases */
#define DCN_SEG1 0x00C0u
#define DCN_SEG2 0x34C0u
#define DCN_SEG3 0x9000u

/* Verified pipe 1 registers (from phxhdmi_common.h) */
#define REG_OTG_PIXEL_RATE_DIV      (DCN_SEG1 + 0x006Fu)
#define REG_DCCG_GATE_DISABLE_CNTL5 (DCN_SEG1 + 0x0069u)
#define REG_DCCG_GATE_DISABLE_CNTL2 (DCN_SEG1 + 0x007Cu)
#define REG_OTG1_PIXEL_RATE_CNTL    (DCN_SEG1 + 0x0084u)
#define REG_DOMAIN1_PG_STATUS       (DCN_SEG2 + 0x0083u)
#define REG_VTG1_CONTROL            (DCN_SEG2 + 0x0538u)
#define REG_FMT1_DYNAMIC_EXP_CNTL   (DCN_SEG2 + 0x1899u)
#define REG_FMT1_CONTROL            (DCN_SEG2 + 0x189Au)
#define REG_FMT1_BIT_DEPTH_CONTROL  (DCN_SEG2 + 0x189Bu)
#define REG_FMT1_CLAMP_CNTL         (DCN_SEG2 + 0x189Fu)
#define REG_FMT1_422_CONTROL        (DCN_SEG2 + 0x18A3u)
#define REG_DPG1_CONTROL            (DCN_SEG2 + 0x18AEu)
#define REG_DPG1_RAMP_CONTROL       (DCN_SEG2 + 0x18AFu)
#define REG_DPG1_DIMENSIONS         (DCN_SEG2 + 0x18B0u)
#define REG_DPG1_COLOUR_R_CR        (DCN_SEG2 + 0x18B1u)
#define REG_DPG1_COLOUR_G_Y         (DCN_SEG2 + 0x18B2u)
#define REG_DPG1_COLOUR_B_CB        (DCN_SEG2 + 0x18B3u)
#define REG_DPG1_OFFSET_SEGMENT     (DCN_SEG2 + 0x18B4u)
#define REG_OPPBUF1_CONTROL         (DCN_SEG2 + 0x18DEu)
#define REG_OPP_PIPE1_CONTROL       (DCN_SEG2 + 0x18E6u)
#define REG_ODM1_INPUT_GLOBAL_CTRL  (DCN_SEG2 + 0x1ADAu)
#define REG_ODM1_DATA_SOURCE_SELECT (DCN_SEG2 + 0x1ADBu)
#define REG_ODM1_DATA_FORMAT_CTRL   (DCN_SEG2 + 0x1ADCu)
#define REG_ODM1_INPUT_CLOCK_CTRL   (DCN_SEG2 + 0x1ADFu)
#define REG_ODM1_MEMORY_CONFIG      (DCN_SEG2 + 0x1AE0u)
#define REG_OTG1_H_TOTAL            (DCN_SEG2 + 0x1BAAu)
#define REG_OTG1_H_BLANK_START_END  (DCN_SEG2 + 0x1BABu)
#define REG_OTG1_H_SYNC_A           (DCN_SEG2 + 0x1BACu)
#define REG_OTG1_H_SYNC_A_CNTL      (DCN_SEG2 + 0x1BADu)
#define REG_OTG1_H_TIMING_CNTL      (DCN_SEG2 + 0x1BAEu)
#define REG_OTG1_V_TOTAL            (DCN_SEG2 + 0x1BAFu)
#define REG_OTG1_V_TOTAL_MIN        (DCN_SEG2 + 0x1BB0u)
#define REG_OTG1_V_TOTAL_MAX        (DCN_SEG2 + 0x1BB1u)
#define REG_OTG1_V_TOTAL_CONTROL    (DCN_SEG2 + 0x1BB3u)
#define REG_OTG1_V_COUNT_STOP_CTRL  (DCN_SEG2 + 0x1BB4u)
#define REG_OTG1_V_COUNT_STOP_CTRL2 (DCN_SEG2 + 0x1BB5u)
#define REG_OTG1_V_BLANK_START_END  (DCN_SEG2 + 0x1BB8u)
#define REG_OTG1_V_SYNC_A           (DCN_SEG2 + 0x1BB9u)
#define REG_OTG1_V_SYNC_A_CNTL      (DCN_SEG2 + 0x1BBAu)
#define REG_OTG1_CONTROL            (DCN_SEG2 + 0x1BC3u)
#define REG_OTG1_INTERLACE_CONTROL  (DCN_SEG2 + 0x1BC5u)
#define REG_OTG1_STEREO_CONTROL     (DCN_SEG2 + 0x1BD5u)
#define REG_OTG1_STATIC_SCREEN_CTRL (DCN_SEG2 + 0x1C00u)
#define REG_OTG1_3D_STRUCTURE_CTRL  (DCN_SEG2 + 0x1C01u)
#define REG_OTG1_CLOCK_CONTROL      (DCN_SEG2 + 0x1C04u)
#define REG_OTG1_VSTARTUP_PARAM     (DCN_SEG2 + 0x1C05u)
#define REG_OTG1_VUPDATE_PARAM      (DCN_SEG2 + 0x1C06u)
#define REG_OTG1_VREADY_PARAM       (DCN_SEG2 + 0x1C07u)
#define REG_MPC_OUT1_MUX            (DCN_SEG3 + 0x03DCu)

/* Official DIG2 / DP2 registers (from dcn_3_5_0_offset.h) */
#define REG_SYMCLKC_CLOCK_ENABLE    (DCN_SEG1 + 0x00A2u) /* 0x0162 */
#define REG_DIG2_STREAM_MAPPER_CTL  (DCN_SEG2 + 0x1F0Fu) /* 0x53CF */
#define REG_DIG2_FE_CNTL            (DCN_SEG2 + 0x22DBu) /* 0x579B */
#define REG_DIG2_FE_CLK_CNTL        (DCN_SEG2 + 0x22DCu) /* 0x579C */
#define REG_DIG2_FE_EN_CNTL         (DCN_SEG2 + 0x22DDu) /* 0x579D */
#define REG_DIG2_FIFO_CTRL0         (DCN_SEG2 + 0x22E3u) /* 0x57A3 */
#define REG_DIG2_BE_CLK_CNTL        (DCN_SEG2 + 0x2303u) /* 0x57C3 */
#define REG_DIG2_BE_CNTL            (DCN_SEG2 + 0x2304u) /* 0x57C4 */
#define REG_DIG2_BE_EN_CNTL         (DCN_SEG2 + 0x2305u) /* 0x57C5 */
#define REG_DP2_DP_LINK_CNTL        (DCN_SEG2 + 0x2366u) /* 0x5826 */
#define REG_DP2_DP_PIXEL_FORMAT     (DCN_SEG2 + 0x2367u) /* 0x5827 */
#define REG_DP2_DP_MSA_COLORIMETRY  (DCN_SEG2 + 0x2368u) /* 0x5828 */
#define REG_DP2_DP_VID_STREAM_CNTL  (DCN_SEG2 + 0x236Au) /* 0x582A */
#define REG_DP2_DP_STEER_FIFO       (DCN_SEG2 + 0x236Bu) /* 0x582B */
#define REG_DP2_DP_MSA_MISC         (DCN_SEG2 + 0x236Cu) /* 0x582C */
#define REG_DP2_DP_VID_TIMING       (DCN_SEG2 + 0x236Eu) /* 0x582E */
#define REG_DP2_DP_VID_N            (DCN_SEG2 + 0x236Fu) /* 0x582F */
#define REG_DP2_DP_VID_M            (DCN_SEG2 + 0x2370u) /* 0x5830 */
#define REG_DP2_DP_VID_MSA_VBID     (DCN_SEG2 + 0x2373u) /* 0x5833 */
#define REG_DP2_DP_DPHY_SCRAM_CNTL  (DCN_SEG2 + 0x237Cu) /* 0x583C */
#define REG_DP2_DP_MSA_PARAM1       (DCN_SEG2 + 0x23AAu) /* 0x586A */
#define REG_DP2_DP_MSA_PARAM2       (DCN_SEG2 + 0x23ABu) /* 0x586B */
#define REG_DP2_DP_MSA_PARAM3       (DCN_SEG2 + 0x23ACu) /* 0x586C */
#define REG_DP2_DP_MSA_PARAM4       (DCN_SEG2 + 0x23ADu) /* 0x586D */

#define DPG1_COLORBAR_CONTROL       0x00661001u

static int rmw32(const DpHwOps *ops, uint32_t addr, uint32_t mask, uint32_t val) {
    uint32_t cur = 0;
    if (ops->rreg32(ops->ctx, addr, &cur) != 0) return -1;
    return ops->wreg32(ops->ctx, addr, (cur & ~mask) | (val & mask));
}

int phxdp_enable_colorbar_1080p60(const DpHwOps *ops, const DpPortProfile *port,
                                  const DpLinkConfig *cfg) {
    if (!ops || !port || !cfg || port->phy_id != 2u) {
        fprintf(stderr, "phxdp: colorbar currently supports phy_id=2 (UNIPHY_C) only\n");
        return -1;
    }

    uint32_t dom1_pg = 0;
    if (ops->rreg32(ops->ctx, REG_DOMAIN1_PG_STATUS, &dom1_pg) != 0 ||
        (dom1_pg & 0xC0000000u) != 0u) {
        fprintf(stderr, "phxdp: DOMAIN1 not powered (0x%08x)\n", dom1_pg);
        return -2;
    }

    /* Standard CTA-861 1080p60 timing (148.5 MHz, universally accepted by 3840x2400 DP sinks) */
    const uint32_t pixclk_khz = 148500u;
    const uint32_t h_act = 1920u, h_fp = 88u, h_sync = 44u, h_tot = 2200u;
    const uint32_t v_act = 1080u, v_fp = 4u,  v_sync = 5u,  v_tot = 1125u;
    const uint32_t vstartup = 44u, vupdate_off = 550u, vupdate_w = 247u, vready = 328u;

    uint32_t h_blank_start = h_tot - h_fp;
    uint32_t h_blank_end   = h_blank_start - h_act;
    uint32_t v_blank_start = v_tot - v_fp;
    uint32_t v_blank_end   = v_blank_start - v_act;
    uint32_t v_fp2 = (vstartup > v_blank_end + 1u) ? (vstartup - v_blank_end - 1u) : 0u;

    /* 0. Disable DP2 stream before reconfiguring */
    (void)rmw32(ops, REG_DP2_DP_VID_STREAM_CNTL, 1u, 0u);
    ops->delay_us(2000u);

    /* 1. Clocks + DMUB SET_PIXEL_CLOCK (DP mode) */
    /* Ungate SYMCLKC (BE + FE + root gates) per dcn35_dccg.c */
    (void)rmw32(ops, REG_DCCG_GATE_DISABLE_CNTL2, 0x00040004u, 0x00040004u);
    (void)rmw32(ops, REG_DCCG_GATE_DISABLE_CNTL5, 0x04100000u, 0x04100000u);
    /* SYMCLKC: CLOCK_ENABLE=1(bit0), FE_EN=1(bit4), SRC_SEL=0(PHYCLK), FE_SRC_SEL=2(SYMCLK_C, bits8-10) */
    (void)rmw32(ops, REG_SYMCLKC_CLOCK_ENABLE, 0x000007F1u, 0x00000211u);
    (void)rmw32(ops, REG_OTG_PIXEL_RATE_DIV, 0x00000038u, (3u << 4));
    (void)rmw32(ops, REG_ODM1_INPUT_CLOCK_CTRL, 0x3u, 0x3u);
    (void)rmw32(ops, REG_OTG1_CLOCK_CONTROL, 0x3u, 0x3u);
    (void)rmw32(ops, REG_OTG1_PIXEL_RATE_CNTL, 0x00003018u, 0u);

    uint8_t cmd[64];
    phxdp_build_set_pixel_clock_dp(cmd, port, pixclk_khz, false);
    if (phxdp_dmub_send_cmd(ops, "DP_SET_PIXEL_CLOCK", cmd, 500u, false) != 0) {
        return -3;
    }

    /* 2. Program OTG1 + ODM1 + OPP1 + DPG1 (rainbow color bars!) */
    ops->wreg32(ops->ctx, REG_OTG1_H_TOTAL, h_tot - 1u);
    (void)rmw32(ops, REG_OTG1_H_SYNC_A, 0x7FFF7FFFu, h_sync << 16);
    (void)rmw32(ops, REG_OTG1_H_BLANK_START_END, 0x7FFF7FFFu, h_blank_start | (h_blank_end << 16));
    (void)rmw32(ops, REG_OTG1_H_SYNC_A_CNTL, 1u, 0u);

    ops->wreg32(ops->ctx, REG_OTG1_V_TOTAL, v_tot - 1u);
    ops->wreg32(ops->ctx, REG_OTG1_V_TOTAL_MAX, v_tot - 1u);
    ops->wreg32(ops->ctx, REG_OTG1_V_TOTAL_MIN, v_tot - 1u);
    (void)rmw32(ops, REG_OTG1_V_SYNC_A, 0x7FFF7FFFu, v_sync << 16);
    (void)rmw32(ops, REG_OTG1_V_BLANK_START_END, 0x7FFF7FFFu, v_blank_start | (v_blank_end << 16));
    (void)rmw32(ops, REG_OTG1_V_SYNC_A_CNTL, 1u, 0u);

    (void)rmw32(ops, REG_OTG1_INTERLACE_CONTROL, 1u, 0u);
    ops->wreg32(ops->ctx, REG_OTG1_STEREO_CONTROL, 0u);
    ops->wreg32(ops->ctx, REG_OTG1_3D_STRUCTURE_CTRL, 0u);
    (void)rmw32(ops, REG_VTG1_CONTROL, 0x80000000u, 0u);
    (void)rmw32(ops, REG_OTG1_CONTROL, 0x00003000u, 0u);
    ops->wreg32(ops->ctx, REG_OTG1_VSTARTUP_PARAM, vstartup);
    ops->wreg32(ops->ctx, REG_OTG1_VUPDATE_PARAM, vupdate_off | (vupdate_w << 16));
    ops->wreg32(ops->ctx, REG_OTG1_VREADY_PARAM, vready);
    (void)rmw32(ops, REG_VTG1_CONTROL, 0x7FFF7FFFu, (v_blank_start << 16) | (v_fp2 & 0x7FFFu));
    (void)rmw32(ops, REG_ODM1_DATA_FORMAT_CTRL, 0x33u, 0u);
    (void)rmw32(ops, REG_OTG1_H_TIMING_CNTL, 0x3u, 0u);
    ops->wreg32(ops->ctx, REG_ODM1_MEMORY_CONFIG, 0u);
    ops->wreg32(ops->ctx, REG_ODM1_DATA_SOURCE_SELECT, 0xFFF10000u);

    (void)rmw32(ops, REG_MPC_OUT1_MUX, 0x300u, 0x100u);
    (void)rmw32(ops, REG_OPP_PIPE1_CONTROL, 1u, 1u);
    ops->wreg32(ops->ctx, REG_FMT1_DYNAMIC_EXP_CNTL, 0u);
    ops->wreg32(ops->ctx, REG_FMT1_BIT_DEPTH_CONTROL, 0u);
    ops->wreg32(ops->ctx, REG_FMT1_CONTROL, 0u);
    ops->wreg32(ops->ctx, REG_FMT1_CLAMP_CNTL, 1u);
    ops->wreg32(ops->ctx, REG_FMT1_422_CONTROL, 0u);
    (void)rmw32(ops, REG_OPPBUF1_CONTROL, 0x0FFF3FFFu, h_act);

    ops->wreg32(ops->ctx, REG_DPG1_DIMENSIONS, ((h_act & 0x3FFFu) << 16) | (v_act & 0x3FFFu));
    ops->wreg32(ops->ctx, REG_DPG1_OFFSET_SEGMENT, 0u);
    ops->wreg32(ops->ctx, REG_DPG1_RAMP_CONTROL, 0u);
    ops->wreg32(ops->ctx, REG_DPG1_COLOUR_R_CR, 0u);
    ops->wreg32(ops->ctx, REG_DPG1_COLOUR_G_Y, 0u);
    ops->wreg32(ops->ctx, REG_DPG1_COLOUR_B_CB, 0u);
    ops->wreg32(ops->ctx, REG_DPG1_CONTROL, DPG1_COLORBAR_CONTROL);

    (void)rmw32(ops, REG_VTG1_CONTROL, 0x80000000u, 0x80000000u);
    (void)rmw32(ops, REG_OTG1_CONTROL, 0x00300301u, 0x00000201u);
    ops->delay_us(20000u);
    (void)rmw32(ops, REG_OTG1_V_TOTAL_CONTROL, 0xFFFF0013u, 0u);
    ops->wreg32(ops->ctx, REG_OTG1_V_TOTAL_MAX, 0u);
    ops->wreg32(ops->ctx, REG_OTG1_V_TOTAL_MIN, 0u);
    ops->wreg32(ops->ctx, REG_OTG1_V_COUNT_STOP_CTRL, 0x7FFFu);
    ops->wreg32(ops->ctx, REG_OTG1_V_COUNT_STOP_CTRL2, 0u);
    ops->wreg32(ops->ctx, REG_OTG1_STATIC_SCREEN_CTRL, 0x00020000u);
    ops->delay_us(20000u);

    /* 3. Route OTG1 -> DIG2 -> UNIPHY_C(link_enc=2) + DP2 MSA1..4 + M/N + enable stream */
    (void)rmw32(ops, REG_DIG2_STREAM_MAPPER_CTL, 0x7u, 2u); /* target = UNIPHY_C (link enc 2) */
    (void)rmw32(ops, REG_DIG2_FE_CNTL, 0x7u, 1u); /* DIG_SOURCE_SELECT = OTG1 */
    (void)rmw32(ops, REG_DIG2_BE_CNTL, 0x70007F00u,
                ((uint32_t)port->hpd_idx << 28) | (0x04u << 8)); /* HPD_SEL=3, FE_SRC=1<<dig2 */
    phxdp_build_digx_encoder_dp(cmd, port, cfg, pixclk_khz);
    if (phxdp_dmub_send_cmd(ops, "DP_DIG2_ENC", cmd, 500u, false) != 0) {
        return -4;
    }

    uint32_t m_vid = (uint32_t)(((uint64_t)pixclk_khz * 0x8000ull) / ((uint64_t)cfg->symclk_10khz * 10ull));
    ops->wreg32(ops->ctx, REG_DP2_DP_VID_TIMING, 0u);
    ops->wreg32(ops->ctx, REG_DP2_DP_VID_N, 0x8000u);
    ops->wreg32(ops->ctx, REG_DP2_DP_VID_M, m_vid);
    (void)rmw32(ops, REG_DP2_DP_VID_TIMING, 0x100u, 0x100u); /* DP_VID_M_N_GEN_EN=1 */
    ops->wreg32(ops->ctx, REG_DP2_DP_PIXEL_FORMAT, 0x01000000u); /* 8bpc RGB (depth=1 << 24) */
    ops->wreg32(ops->ctx, REG_DP2_DP_MSA_COLORIMETRY, 0x20000000u); /* MISC0: 8bpc RGB (1<<5) << 24 */
    ops->wreg32(ops->ctx, REG_DP2_DP_MSA_PARAM1, (h_tot << 16) | v_tot);
    ops->wreg32(ops->ctx, REG_DP2_DP_MSA_PARAM2, (192u << 16) | 41u); /* HSTART=hsync+hbp, VSTART=vtot-vact-vfp */
    ops->wreg32(ops->ctx, REG_DP2_DP_MSA_PARAM3, (h_sync << 16) | v_sync); /* widths; pol bits 15/31 = 0 */
    ops->wreg32(ops->ctx, REG_DP2_DP_MSA_PARAM4, (h_act << 16) | v_act);
    ops->wreg32(ops->ctx, REG_DP2_DP_MSA_MISC, 0u);

    /* Enable DIG2 front-end & back-end in DP SST mode (mode=0, CLK_EN=bit4) */
    (void)rmw32(ops, REG_DIG2_FE_CLK_CNTL, 0x17u, 0x10u);
    (void)rmw32(ops, REG_DIG2_FE_EN_CNTL, 0x1u, 0x1u);
    (void)rmw32(ops, REG_DIG2_BE_CLK_CNTL, 0x17u, 0x10u);
    (void)rmw32(ops, REG_DIG2_BE_EN_CNTL, 0x1u, 0x1u);

    /* FIFO: READ_START_LEVEL=7, reset pulse, wait RESET_DONE(bit20)==0 */
    (void)rmw32(ops, REG_DIG2_FIFO_CTRL0, 0x7Cu, 7u << 2);
    (void)rmw32(ops, REG_DIG2_FIFO_CTRL0, 0x2u, 0x2u);
    ops->delay_us(10u);
    (void)rmw32(ops, REG_DIG2_FIFO_CTRL0, 0x2u, 0x0u);
    for (int i = 0; i < 50; i++) {
        uint32_t f = 0;
        ops->rreg32(ops->ctx, REG_DIG2_FIFO_CTRL0, &f);
        if ((f & 0x00100000u) == 0u) break;
        ops->delay_us(100u);
    }

    /* DCN 3.5 removed DIG_START from DIG_FE_CNTL spec; clear SCRAMBLER_DIS and reset steer FIFO */
    (void)rmw32(ops, REG_DP2_DP_DPHY_SCRAM_CNTL, 0x1u, 0x0u);
    ops->wreg32(ops->ctx, REG_DP2_DP_STEER_FIFO, 0x1u);
    ops->delay_us(10u);
    ops->wreg32(ops->ctx, REG_DP2_DP_STEER_FIFO, 0x0u);
    ops->delay_us(100u);
    (void)rmw32(ops, REG_DP2_DP_LINK_CNTL, 0x10u, 0x10u); /* TRAINING_COMPLETE=1 */
    (void)rmw32(ops, REG_DP2_DP_VID_STREAM_CNTL, 0x1u, 0x1u); /* VID_STREAM_ENABLE=1 */
    ops->delay_us(200u);
    /* Enable DIG2 FIFO after DP_VID_STREAM_ENABLE per dcn35 docs */
    (void)rmw32(ops, REG_DIG2_FIFO_CTRL0, 0x1u, 0x1u);
    ops->delay_us(10000u);

    uint32_t rb_map = 0, rb_fe = 0, rb_be = 0, rb_vs = 0, rb_otg = 0;
    ops->rreg32(ops->ctx, REG_DIG2_STREAM_MAPPER_CTL, &rb_map);
    ops->rreg32(ops->ctx, REG_DIG2_FE_EN_CNTL, &rb_fe);
    ops->rreg32(ops->ctx, REG_DIG2_BE_EN_CNTL, &rb_be);
    ops->rreg32(ops->ctx, REG_DP2_DP_VID_STREAM_CNTL, &rb_vs);
    ops->rreg32(ops->ctx, REG_OTG1_CONTROL, &rb_otg);
    printf("COLORBAR : OTG1(1920x1080@60) -> DPG1 -> DIG2/DP2 (M=%u N=32768) ACTIVE!\n", m_vid);
    printf("READBACK : MAP=0x%x FE=0x%x BE=0x%x VID_STRM=0x%08x OTG1=0x%08x\n",
           rb_map, rb_fe, rb_be, rb_vs, rb_otg);
    return 0;
}
