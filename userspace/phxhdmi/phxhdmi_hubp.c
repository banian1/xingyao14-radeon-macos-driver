#include "phxhdmi_common.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define DCHUB_REFCLK_KHZ 24000u
#define FP_SCALE_ONE 0x0001F000u
#define MPC_OUT1_DISCONN 0x0000410Fu
#define MPC_OUT1_CONN_MPCC1 0x00000101u
#define MPC_OUT2_CONN_MPCC2 0x00000102u
#define HUBP1_CNTL_BLANKED 0x00001011u
#define HUBP1_CNTL_ACTIVE 0x00001010u
#define HUBP1_CNTL_CLEAR_UF 0x80001010u
static int g_odm2_hwrot = 0;   /* PHX_DP_HWROT=1: HUBP 270-degree hardware rotation */
static int g_odm2_hwrot_vpx = 0; /* PHX_DP_HWROT_VP=x: split viewport along source X (1200x3840) */
static int g_odm2_hwrot_yrev = 0; /* PHX_DP_HWROT_VP=yrev: reverse 270 viewport y split (HUBP1 y=1920, HUBP2 y=0) */
static int g_odm2_hwrot_only = 0; /* PHX_DP_HWROT_ONLY=1: rotation bits only, keep normal geometry (diagnostic) */
static int g_odm2_hwrot_tile = 0; /* PHX_DP_HWROT_TILE=N: SW_MODE for hardware rotation diagnostic */

static uint32_t infer_pclk_khz(const Otg1Timing *timing_ptr) {
    if (timing_ptr->width_px == 1920u && timing_ptr->height_px == 1080u) {
        return 148500u;
    }
    if (timing_ptr->width_px == 3840u && timing_ptr->height_px == 2160u) {
        return 594000u;
    }
    if (timing_ptr->width_px == 2560u && timing_ptr->height_px == 1440u) {
        if (timing_ptr->v_total >= 1500u) {
            return 497750u;
        }
        return 241500u;
    }
    uint64_t calc_khz = ((uint64_t)timing_ptr->h_total * (uint64_t)timing_ptr->v_total * 60ull) / 1000ull;
    if (calc_khz < 25000ull) {
        calc_khz = 148500ull;
    }
    return (uint32_t)calc_khz;
}

int phx_read_otg1_timing(const HwOps *ops_ptr, Otg1Timing *out_timing) {
    memset(out_timing, 0, sizeof(*out_timing));
    uint32_t otg_ctl = phx_safe_rd(ops_ptr, REG_OTG1_CONTROL);
    uint32_t otg_en = phx_safe_rd(ops_ptr, REG_OTG1_MASTER_EN);
    uint32_t h_tot_reg = phx_safe_rd(ops_ptr, REG_OTG1_H_TOTAL);
    uint32_t v_tot_reg = phx_safe_rd(ops_ptr, REG_OTG1_V_TOTAL);
    uint32_t h_blk_reg = phx_safe_rd(ops_ptr, REG_OTG1_H_BLANK_START_END);
    uint32_t v_blk_reg = phx_safe_rd(ops_ptr, REG_OTG1_V_BLANK_START_END);
    uint32_t vstart_reg = phx_safe_rd(ops_ptr, REG_OTG1_VSTARTUP_PARAM);
    if (otg_ctl == 0xFFFFFFFFu || h_tot_reg == 0xFFFFFFFFu || v_tot_reg == 0xFFFFFFFFu) {
        return -1;
    }
    out_timing->enabled = ((otg_ctl & 0x00010001u) == 0x00010001u) &&
                          ((otg_en == 0xFFFFFFFFu) || ((otg_en & 1u) != 0u));
    out_timing->h_total = (h_tot_reg & 0x7FFFu) + 1u;
    out_timing->v_total = (v_tot_reg & 0x7FFFu) + 1u;
    out_timing->h_blank_reg = h_blk_reg;
    out_timing->v_blank_reg = v_blk_reg;
    out_timing->h_blank_start = h_blk_reg & 0x7FFFu;
    out_timing->h_blank_end = (h_blk_reg >> 16) & 0x7FFFu;
    out_timing->v_blank_start = v_blk_reg & 0x7FFFu;
    out_timing->v_blank_end = (v_blk_reg >> 16) & 0x7FFFu;
    out_timing->vstartup = vstart_reg & 0x3FFFu;
    if (out_timing->h_blank_start > out_timing->h_blank_end) {
        out_timing->width_px = out_timing->h_blank_start - out_timing->h_blank_end;
    }
    if (out_timing->v_blank_start > out_timing->v_blank_end) {
        out_timing->height_px = out_timing->v_blank_start - out_timing->v_blank_end;
    }
    out_timing->pclk_khz = infer_pclk_khz(out_timing);
    return 0;
}

int phx_read_fb_mc_layout(const HwOps *ops_ptr, uint64_t *out_mc_base, uint64_t *out_fb_size) {
    uint32_t loc_base = phx_safe_rd(ops_ptr, REG_DCN_VM_FB_LOCATION_BASE);
    uint32_t loc_top = phx_safe_rd(ops_ptr, REG_DCN_VM_FB_LOCATION_TOP);
    if (loc_base == 0xFFFFFFFFu || loc_top == 0xFFFFFFFFu) {
        return -1;
    }
    uint32_t base_units = loc_base & 0x00FFFFFFu;
    uint32_t top_units = loc_top & 0x00FFFFFFu;
    if (base_units == 0u || top_units < base_units) {
        return -2;
    }
    *out_mc_base = ((uint64_t)base_units) << 24;
    *out_fb_size = (((uint64_t)(top_units - base_units)) + 1ull) << 24;
    return 0;
}

static int program_hubp1_dlg(const HwOps *ops_ptr, const Otg1Timing *timing_ptr, uint32_t pclk_khz) {
    uint64_t ref_khz = (uint64_t)DCHUB_REFCLK_KHZ;
    uint64_t pix_khz = (uint64_t)((pclk_khz > 0u) ? pclk_khz : timing_ptr->pclk_khz);
    uint32_t ref_to_pix = (uint32_t)((ref_khz << 19) / pix_khz);
    if (ref_to_pix == 0u) {
        ref_to_pix = 1u;
    }
    uint32_t refcyc_per_htotal = (uint32_t)(((uint64_t)timing_ptr->h_total * ref_khz * 256ull) / pix_khz);
    uint32_t refcyc_h_blank_end = (uint32_t)(((uint64_t)timing_ptr->h_blank_end * ref_khz) / pix_khz);
    if (refcyc_h_blank_end == 0u) {
        refcyc_h_blank_end = 1u;
    }
    uint32_t blank_off_0 = ((timing_ptr->v_blank_end & 0x7FFFu) << 16) | (refcyc_h_blank_end & 0x1FFFu);
    uint32_t next_start_lines = timing_ptr->v_blank_start > 4u
                                    ? (timing_ptr->v_blank_start - 4u)
                                    : timing_ptr->height_px;
    uint32_t blank_off_1 = (next_start_lines << 2) & 0x3FFFFu;

    uint32_t prefetch_lines = 10u;
    if (timing_ptr->vstartup > 6u && timing_ptr->vstartup < 14u) {
        prefetch_lines = timing_ptr->vstartup - 4u;
    }
    if ((g_odm2_hwrot && !g_odm2_hwrot_only)) {
        const char *pe = getenv("PHX_DP_HWROT_PREFETCH");
        if (pe) prefetch_lines = (uint32_t)atoi(pe);
    }
    uint32_t dst_y_prefetch = (prefetch_lines << 2) & 0xFFu;
    uint32_t prefetch_reg = (dst_y_prefetch << 24) | 0x00080000u;

    if (phx_safe_wr(ops_ptr, REG_HUBPREQ1_EXPANSION_MODE, 0x00000055u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_TTU_QOS_WM, 0x06920000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_GLOBAL_TTU_CNTL, 0xE0000A64u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_SURF0_TTU_CNTL0, 0x08000115u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_SURF0_TTU_CNTL1, 0x00000089u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_BLANK_OFFSET_0, blank_off_0) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_BLANK_OFFSET_1, blank_off_1) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_DST_DIMENSIONS, refcyc_per_htotal & 0x1FFFFFu) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_DST_AFTER_SCALER, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_PREFETCH_SETTINGS, prefetch_reg) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_PREFETCH_SETTINGS_C, 0x00080000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_VBLANK_PARAM_0, 0x00000301u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_VBLANK_PARAM_1, 0x000001A4u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_VBLANK_PARAM_2, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_VBLANK_PARAM_3, 0x000001A4u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_VBLANK_PARAM_4, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_FLIP_PARAM_0, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_FLIP_PARAM_1, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_FLIP_PARAM_2, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_NOM_PARAM_0, 0x00000200u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_NOM_PARAM_1, 0x0000D249u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_NOM_PARAM_4, 0x00000020u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_NOM_PARAM_5, 0x00000D24u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_PER_LINE_DELIV_PRE, 0x00000030u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_PER_LINE_DELIV, 0x00000061u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_CURSOR_SETTINGS, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_REF_FREQ_TO_PIX, ref_to_pix & 0x1FFFFFu) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_DST_Y_DELTA_LIMIT, 0x00003FFFu) != 0) {
        return -1;
    }
    return 0;
}

int phx_hubp1_enable_dig(const HwOps *ops_ptr, const HdmiMode *mode_ptr, uint32_t surf_bar_off,
                         uint32_t dig_fifo_reg, uint32_t *out_pitch_px) {
    const char *hwrot_env = getenv("PHX_DP_HWROT");
    g_odm2_hwrot = (hwrot_env && strcmp(hwrot_env, "1") == 0);
    {
        const char *tileEnv = getenv("PHX_DP_HWROT_TILE");
        g_odm2_hwrot_tile = (g_odm2_hwrot && tileEnv) ? (int)strtol(tileEnv, NULL, 0) : 0;
    }
    {
        const char *onlyEnv = getenv("PHX_DP_HWROT_ONLY");
        g_odm2_hwrot_only = (g_odm2_hwrot && onlyEnv && strcmp(onlyEnv, "1") == 0);
    }
    const char *vpEnv = getenv("PHX_DP_HWROT_VP");
    g_odm2_hwrot_vpx = ((g_odm2_hwrot && !g_odm2_hwrot_only) && vpEnv && strcmp(vpEnv, "x") == 0);
    g_odm2_hwrot_yrev = ((g_odm2_hwrot && !g_odm2_hwrot_only) && vpEnv && strcmp(vpEnv, "yrev") == 0);
    Otg1Timing timing_info;
    if (phx_read_otg1_timing(ops_ptr, &timing_info) != 0 || !timing_info.enabled) {
        fprintf(stderr, "ERROR: OTG1 inactive before HUBP1 attach\n");
        return 2;
    }
    if (timing_info.width_px < 640u || timing_info.width_px > 4096u ||
        timing_info.height_px < 480u || timing_info.height_px > 2400u) {
        fprintf(stderr, "ERROR: unsupported OTG1 geometry %ux%u\n",
                timing_info.width_px, timing_info.height_px);
        return 3;
    }

    uint32_t pitch_px = (g_odm2_hwrot && !g_odm2_hwrot_only) ? timing_info.height_px : ((timing_info.width_px + 63u) & ~63u);
    uint64_t pitch_bytes = (uint64_t)pitch_px * 4ull;
    uint64_t frame_bytes = (g_odm2_hwrot && !g_odm2_hwrot_only)
                               ? pitch_bytes * (uint64_t)timing_info.width_px
                               : pitch_bytes * (uint64_t)timing_info.height_px;
    if ((!(g_odm2_hwrot && !g_odm2_hwrot_only) && (pitch_bytes & 255ull) != 0ull) ||
        frame_bytes > (uint64_t)VRAM_HDMI_SLOT_BYTES) {
        return 4;
    }

    uint64_t fb_mc_base = 0ull;
    uint64_t fb_size = 0ull;
    if (phx_read_fb_mc_layout(ops_ptr, &fb_mc_base, &fb_size) != 0 || fb_size < 0x10000000ull) {
        fprintf(stderr, "ERROR: invalid DCN_VM_FB_LOCATION_BASE/TOP\n");
        return 5;
    }
    uint32_t target_off = surf_bar_off;
    if ((target_off != VRAM_HDMI_STATIC_OFF && target_off != VRAM_HDMI_TRIPLE0_OFF) ||
        ((uint64_t)target_off + frame_bytes > fb_size)) {
        target_off = VRAM_HDMI_STATIC_OFF;
    }
    uint64_t surf_mc_addr = fb_mc_base + (uint64_t)target_off;
    uint32_t vm_ap_lo = (uint32_t)(fb_mc_base >> 18);
    uint32_t vm_ap_hi = (uint32_t)(((fb_mc_base + fb_size) >> 18) - 1ull);

    uint32_t compbuf_val = phx_safe_rd(ops_ptr, REG_DCHUBBUB_COMPBUF_CTRL);
    uint32_t det0_val = phx_safe_rd(ops_ptr, REG_DCHUBBUB_DET0_CTRL);
    uint32_t compbuf_segs = (compbuf_val >> 8) & 0x1Fu;
    uint32_t det0_segs = (det0_val >> 8) & 0x1Fu;
    if ((compbuf_val >> 31) != 0u || (compbuf_segs + det0_segs + DET1_TARGET_SEGS) > CRB_TOTAL_SEGS) {
        fprintf(stderr, "ERROR: CRB budget failed compbuf=%u det0=%u\n", compbuf_segs, det0_segs);
        return 7;
    }

    uint32_t hubp0_addr_cfg = phx_safe_rd(ops_ptr, REG_HUBP0_DCSURF_ADDR_CONFIG);
    uint32_t hubp0_req_cfg = phx_safe_rd(ops_ptr, REG_HUBP0_DCHUBP_REQ_SIZE_CONFIG);
    if (hubp0_req_cfg == 0u || hubp0_req_cfg == 0xFFFFFFFFu || (hubp0_req_cfg & 7u) != 0u) {
        hubp0_req_cfg = 0x055D0300u;
    }
    if (hubp0_addr_cfg == 0xFFFFFFFFu) {
        hubp0_addr_cfg = 0x00000000u;
    }

    if (phx_safe_wr(ops_ptr, REG_HUBP1_DCHUBP_CNTL, HUBP1_CNTL_BLANKED) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP1_HUBP_CLK_CNTL, 0x00000001u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_MEM_PWR_CTRL, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPRET1_MEM_PWR_CTRL, 0x00000000u) != 0) {
        return 9;
    }

    if (phx_safe_wr(ops_ptr, REG_DPPCLK1_DTO_PARAM, 0x00FF00FFu) != 0 ||
        phx_safe_rmw(ops_ptr, REG_DPPCLK_CTRL, MASK_DPPCLK_CTRL_DPP1, MASK_DPPCLK_CTRL_DPP1) != 0) {
        return 12;
    }

    if (phx_safe_wr(ops_ptr, REG_OTG1_MASTER_UPDATE_LOCK, 0x00000001u) != 0) {
        return 13;
    }

    if (phx_safe_wr(ops_ptr, REG_DCHUBBUB_DET1_CTRL, DET1_TARGET_SEGS) != 0) {
        (void)phx_safe_wr(ops_ptr, REG_OTG1_MASTER_UPDATE_LOCK, 0x00000000u);
        return 10;
    }

    uint32_t vp_dim = (g_odm2_hwrot && !g_odm2_hwrot_only)
                          ? ((timing_info.width_px & 0x3FFFu) << 16) | (timing_info.height_px & 0x3FFFu)
                          : (((timing_info.height_px & 0x3FFFu) << 16) | (timing_info.width_px & 0x3FFFu));
    uint32_t dlg_pclk = mode_ptr ? mode_ptr->pixclk_khz : timing_info.pclk_khz;
    int cfg_err = 0;
    if (phx_safe_wr(ops_ptr, REG_HUBPREQ1_VM_SYS_APERTURE_LO, vm_ap_lo) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_VM_SYS_APERTURE_HI, vm_ap_hi) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_VMID_SETTINGS_0, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP1_DCSURF_SURFACE_CONFIG, g_odm2_hwrot ? 0x0000030Au : 0x00000008u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP1_DCSURF_ADDR_CONFIG, hubp0_addr_cfg) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP1_DCSURF_TILING_CONFIG, g_odm2_hwrot ? (0x80u | (unsigned)g_odm2_hwrot_tile) : 0x80u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP1_DCSURF_PRI_VP_START, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP1_DCSURF_PRI_VP_DIM, vp_dim) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP1_DCSURF_PRI_VP_START_C, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP1_DCSURF_PRI_VP_DIM_C, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP1_DCSURF_SEC_VP_START, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP1_DCSURF_SEC_VP_DIM, vp_dim) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP1_DCHUBP_REQ_SIZE_CONFIG, hubp0_req_cfg) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP1_DCHUBP_REQ_SIZE_CONFIG_C, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP1_DCHUBP_VMPG_CONFIG, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP1_DCHUBP_MALL_CONFIG, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP1_DCHUBP_MALL_SUB_VP, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_SURFACE_PITCH, (pitch_px - 1u) & 0x3FFFu) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_SURFACE_PITCH_C, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_PRIMARY_META_ADDR, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_PRIMARY_META_ADDR_HI, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_SURFACE_CONTROL, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_FLIP_CONTROL, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_PRIMARY_SURF_ADDR_HI, (uint32_t)((surf_mc_addr >> 32) & 0xFFFFu)) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_PRIMARY_SURF_ADDR, (uint32_t)(surf_mc_addr & 0xFFFFFFFFu)) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPRET1_CONTROL, 0x00E40000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_CURSOR0_1_CONTROL, 0x00000000u) != 0 ||
        program_hubp1_dlg(ops_ptr, &timing_info, dlg_pclk) != 0) {
        cfg_err = 14;
    }

    if (cfg_err == 0) {
        if (phx_safe_wr(ops_ptr, REG_DPP_TOP1_DPP_CONTROL, 0x00000010u) != 0 ||
            phx_safe_wr(ops_ptr, REG_CNVC_CFG1_PIXEL_FORMAT, 0x00000008u) != 0 ||
            phx_safe_wr(ops_ptr, REG_CNVC_CFG1_FORMAT_CONTROL, 0x24000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_CNVC_CFG1_FP_BIAS_R, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_CNVC_CFG1_FP_BIAS_G, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_CNVC_CFG1_FP_BIAS_B, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_CNVC_CFG1_FP_SCALE_R, FP_SCALE_ONE) != 0 ||
            phx_safe_wr(ops_ptr, REG_CNVC_CFG1_FP_SCALE_G, FP_SCALE_ONE) != 0 ||
            phx_safe_wr(ops_ptr, REG_CNVC_CFG1_FP_SCALE_B, FP_SCALE_ONE) != 0 ||
            phx_safe_wr(ops_ptr, REG_CNVC_CFG1_PRE_DEALPHA, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_CNVC_CFG1_PRE_CSC_MODE, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_CNVC_CFG1_PRE_DEGAM, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_CNVC_CFG1_PRE_REALPHA, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_CNVC_CUR1_CURSOR0_CONTROL, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_DSCL1_MEM_PWR_CTRL, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_DSCL1_OBUF_MEM_PWR_CTRL, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_DSCL1_SCL_MODE, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_DSCL1_SCL_TAP_CONTROL, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_DSCL1_DSCL_CONTROL, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_DSCL1_HORZ_SCALE_RATIO, 0x01000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_DSCL1_HORZ_INIT, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_DSCL1_VERT_SCALE_RATIO, 0x01000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_DSCL1_VERT_INIT, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_DSCL1_EXT_OVERSCAN_LR, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_DSCL1_EXT_OVERSCAN_TB, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_DSCL1_OTG_H_BLANK, timing_info.h_blank_reg) != 0 ||
            phx_safe_wr(ops_ptr, REG_DSCL1_OTG_V_BLANK, timing_info.v_blank_reg) != 0 ||
            phx_safe_wr(ops_ptr, REG_DSCL1_RECOUT_START, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_DSCL1_RECOUT_SIZE, vp_dim) != 0 ||
            phx_safe_wr(ops_ptr, REG_DSCL1_MPC_SIZE, vp_dim) != 0 ||
            phx_safe_wr(ops_ptr, REG_DSCL1_LB_MEMORY_CTRL, 0x05051F00u) != 0 ||
            phx_safe_wr(ops_ptr, REG_DSCL1_OBUF_CONTROL, 0x000000E0u) != 0 ||
            phx_safe_wr(ops_ptr, REG_CM1_CM_CONTROL, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_CM1_POST_CSC_CONTROL, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_CM1_GAMUT_REMAP_CONTROL, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_CM1_GAMCOR_CONTROL, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_CM1_HDR_MULT_COEF, FP_SCALE_ONE) != 0) {
            cfg_err = 15;
        }
    }

    if (cfg_err == 0) {
        if (phx_safe_wr(ops_ptr, REG_MPCC1_MEM_PWR_CTRL, 0x00000024u) != 0 ||
            phx_safe_wr(ops_ptr, REG_MPCC1_TOP_SEL, 0x00000001u) != 0 ||
            phx_safe_wr(ops_ptr, REG_MPCC1_BOT_SEL, 0x0000000Fu) != 0 ||
            phx_safe_wr(ops_ptr, REG_MPCC1_OPP_ID, 0x00000001u) != 0 ||
            phx_safe_wr(ops_ptr, REG_MPCC1_UPDATE_LOCK_SEL, 0x00000001u) != 0 ||
            phx_safe_wr(ops_ptr, REG_MPCC1_CONTROL, 0xFFFF0422u) != 0 ||
            phx_safe_wr(ops_ptr, REG_MPCC1_SM_CONTROL, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_MPCC1_TOP_GAIN, FP_SCALE_ONE) != 0 ||
            phx_safe_wr(ops_ptr, REG_MPCC1_BOT_GAIN_INSIDE, FP_SCALE_ONE) != 0 ||
            phx_safe_wr(ops_ptr, REG_MPCC1_BOT_GAIN_OUTSIDE, FP_SCALE_ONE) != 0 ||
            phx_safe_wr(ops_ptr, REG_MPCC1_MOVABLE_CM_LOC, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_MPCC1_BG_R_CR, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_MPCC1_BG_G_Y, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_MPCC1_BG_B_CB, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_MPCC_OGAM1_CONTROL, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_MPCC_OGAM1_GAMUT_MODE, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_MPC_OUT1_DENORM_CONTROL, 0x00FFF000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_MPC_OUT1_DENORM_CLAMP_G, 0x00FFF000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_MPC_OUT1_DENORM_CLAMP_B, 0x00FFF000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_MPC_OUT1_CSC_MODE, 0x00000000u) != 0 ||
            phx_safe_wr(ops_ptr, REG_MPC_OUT1_MUX, MPC_OUT1_CONN_MPCC1) != 0 ||
            phx_safe_wr(ops_ptr, REG_HUBP1_DCHUBP_CNTL, HUBP1_CNTL_CLEAR_UF) != 0 ||
            phx_safe_wr(ops_ptr, REG_HUBP1_DCHUBP_CNTL, HUBP1_CNTL_ACTIVE) != 0 ||
            phx_safe_wr(ops_ptr, REG_DPG1_CONTROL, 0x00000000u) != 0) {
            cfg_err = 16;
        }
    }

    (void)phx_safe_wr(ops_ptr, REG_OTG1_MASTER_UPDATE_LOCK, 0x00000000u);
    if (cfg_err != 0) {
        fprintf(stderr, "ERROR: HUBP1 programming failed at step %d\n", cfg_err);
        return cfg_err;
    }

    bool det1_latched = false;
    uint32_t det1_rb = 0u;
    for (uint32_t poll_idx = 0u; poll_idx < 100u; poll_idx++) {
        det1_rb = phx_safe_rd(ops_ptr, REG_DCHUBBUB_DET1_CTRL);
        if (((det1_rb >> 8) & 0x1Fu) == DET1_TARGET_SEGS) {
            det1_latched = true;
            break;
        }
        ops_ptr->delay_us(ops_ptr->ctx_ptr, 1000u);
    }
    ops_ptr->delay_us(ops_ptr->ctx_ptr, 45000u);
    if ((phx_safe_rd(ops_ptr, REG_ODM1_INPUT_GLOBAL_CONTROL) & 0x00000400u) != 0u) {
        (void)phx_safe_rmw(ops_ptr, REG_ODM1_INPUT_GLOBAL_CONTROL, 0x00001000u, 0x00001000u);
        ops_ptr->delay_us(ops_ptr->ctx_ptr, 40000u);
    }
    det1_rb = phx_safe_rd(ops_ptr, REG_DCHUBBUB_DET1_CTRL);
    uint32_t compbuf_after = phx_safe_rd(ops_ptr, REG_DCHUBBUB_COMPBUF_CTRL);
    if (((det1_rb >> 8) & 0x1Fu) == DET1_TARGET_SEGS) {
        det1_latched = true;
    }

    uint32_t hubp1_cntl = phx_safe_rd(ops_ptr, REG_HUBP1_DCHUBP_CNTL);
    uint32_t odm1_glb = phx_safe_rd(ops_ptr, REG_ODM1_INPUT_GLOBAL_CONTROL);
    uint32_t fifo_reg = (dig_fifo_reg != 0u) ? dig_fifo_reg : REG_DIG1_FIFO_CTRL0;
    uint32_t dig1_fifo = phx_safe_rd(ops_ptr, fifo_reg);
    uint32_t hubp1_uf = (hubp1_cntl >> 28) & 7u;
    uint32_t odm1_uf = ((odm1_glb >> 10) & 1u) | ((odm1_glb >> 13) & 1u);
    uint32_t dig1_err = (dig1_fifo >> 28) & 3u;

    printf("phxhdmi: HUBP1 active %ux%u pitch=%u MC=0x%012llx DET1=cur:%u/tgt:%u UF=(%u/%u/%u)\n",
           timing_info.width_px, timing_info.height_px, pitch_px,
           (unsigned long long)surf_mc_addr,
           (det1_rb >> 8) & 0x1Fu, det1_rb & 0x1Fu,
           hubp1_uf, odm1_uf, dig1_err);

    if (out_pitch_px) {
        *out_pitch_px = pitch_px;
    }
    if (!det1_latched || (compbuf_after >> 31) != 0u) {
        fprintf(stderr, "ERROR: DET1 latch failed (det1=0x%08x compbuf=0x%08x)\n",
                det1_rb, compbuf_after);
        return 11;
    }
    if (hubp1_uf != 0u || odm1_uf != 0u || dig1_err != 0u) {
        fprintf(stderr, "WARN: Pipe 1 underflow/FIFO error detected\n");
        return 17;
    }
    return 0;
}

int phx_hubp1_enable(const HwOps *ops_ptr, const HdmiMode *mode_ptr, uint32_t surf_bar_off,
                     uint32_t *out_pitch_px) {
    return phx_hubp1_enable_dig(ops_ptr, mode_ptr, surf_bar_off, REG_DIG1_FIFO_CTRL0, out_pitch_px);
}

static int program_pipe2_odm2_half(const HwOps *ops_ptr, const Otg1Timing *timing_info,
                                   uint32_t seg_w, uint32_t x_start, uint32_t pitch_px,
                                   uint64_t surf_mc_addr, uint32_t vm_ap_lo, uint32_t vm_ap_hi,
                                   uint32_t hubp0_addr_cfg, uint32_t hubp0_req_cfg,
                                   uint32_t dlg_pclk_khz) {
    const uint32_t seg_dim = ((timing_info->height_px & 0x3FFFu) << 16) | (seg_w & 0x3FFFu);
    const uint32_t vp_dim = (g_odm2_hwrot && !g_odm2_hwrot_only)
                                ? (g_odm2_hwrot_vpx
                                       ? (((timing_info->width_px / 2u) & 0x3FFFu) << 16) | ((timing_info->height_px / 2u) & 0x3FFFu)
                                       : (((timing_info->width_px / 2u) & 0x3FFFu) << 16) | (timing_info->height_px & 0x3FFFu))
                                : seg_dim;
    const uint32_t vp_start = (g_odm2_hwrot && !g_odm2_hwrot_only)
                                  ? (g_odm2_hwrot_vpx ? ((timing_info->height_px / 2u) & 0x3FFFu)
                                                       : (g_odm2_hwrot_yrev ? 0u : ((timing_info->width_px / 2u) << 16)))
                                  : (x_start & 0x3FFFu);
    const uint64_t ref_khz = (uint64_t)DCHUB_REFCLK_KHZ;
    const uint64_t pix_khz = (uint64_t)((dlg_pclk_khz > 0u) ? dlg_pclk_khz : timing_info->pclk_khz);
    uint32_t ref_to_pix = (uint32_t)((ref_khz << 19) / pix_khz);
    if (ref_to_pix == 0u) ref_to_pix = 1u;
    uint32_t refcyc_per_htotal = (uint32_t)(((uint64_t)(timing_info->h_total / 2u) * ref_khz * 256ull) / pix_khz);
    uint32_t refcyc_h_blank_end = (uint32_t)(((uint64_t)(timing_info->h_blank_end / 2u) * ref_khz) / pix_khz);
    if (refcyc_h_blank_end == 0u) refcyc_h_blank_end = 1u;
    uint32_t blank_off_0 = ((timing_info->v_blank_end & 0x7FFFu) << 16) | (refcyc_h_blank_end & 0x1FFFu);
    uint32_t next_start_lines = timing_info->v_blank_start > 4u
                                    ? (timing_info->v_blank_start - 4u)
                                    : timing_info->height_px;
    uint32_t blank_off_1 = (next_start_lines << 2) & 0x3FFFFu;
    uint32_t prefetch_lines = 10u;
    if (timing_info->vstartup > 6u && timing_info->vstartup < 14u) {
        prefetch_lines = timing_info->vstartup - 4u;
    }
    if ((g_odm2_hwrot && !g_odm2_hwrot_only)) {
        const char *pe = getenv("PHX_DP_HWROT_PREFETCH");
        if (pe) prefetch_lines = (uint32_t)atoi(pe);
    }
    uint32_t prefetch_reg = (((prefetch_lines << 2) & 0xFFu) << 24) | 0x00080000u;

    if (phx_safe_wr(ops_ptr, REG_HUBP2_DCHUBP_CNTL, HUBP1_CNTL_BLANKED) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP2_HUBP_CLK_CNTL, 0x00000001u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_MEM_PWR_CTRL, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPRET2_MEM_PWR_CTRL, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_DPPCLK2_DTO_PARAM, 0x00FF00FFu) != 0 ||
        phx_safe_rmw(ops_ptr, REG_DPPCLK_CTRL, MASK_DPPCLK_CTRL_DPP2, MASK_DPPCLK_CTRL_DPP2) != 0 ||
        phx_safe_wr(ops_ptr, REG_DCHUBBUB_DET2_CTRL, DET1_TARGET_SEGS) != 0) {
        return 21;
    }
    if (phx_safe_wr(ops_ptr, REG_HUBPREQ2_VM_SYS_APERTURE_LO, vm_ap_lo) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_VM_SYS_APERTURE_HI, vm_ap_hi) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_VMID_SETTINGS_0, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP2_DCSURF_SURFACE_CONFIG, g_odm2_hwrot ? 0x0000030Au : 0x00000008u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP2_DCSURF_ADDR_CONFIG, hubp0_addr_cfg) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP2_DCSURF_TILING_CONFIG, g_odm2_hwrot ? (0x80u | (unsigned)g_odm2_hwrot_tile) : 0x80u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP2_DCSURF_PRI_VP_START, vp_start) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP2_DCSURF_PRI_VP_DIM, vp_dim) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP2_DCSURF_PRI_VP_START_C, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP2_DCSURF_PRI_VP_DIM_C, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP2_DCSURF_SEC_VP_START, vp_start) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP2_DCSURF_SEC_VP_DIM, vp_dim) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP2_DCHUBP_REQ_SIZE_CONFIG, hubp0_req_cfg) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP2_DCHUBP_REQ_SIZE_CONFIG_C, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP2_DCHUBP_VMPG_CONFIG, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP2_DCHUBP_MALL_CONFIG, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP2_DCHUBP_MALL_SUB_VP, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_SURFACE_PITCH, (pitch_px - 1u) & 0x3FFFu) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_SURFACE_PITCH_C, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_PRIMARY_META_ADDR, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_PRIMARY_META_ADDR_HI, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_SURFACE_CONTROL, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_FLIP_CONTROL, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_PRIMARY_SURF_ADDR_HI, (uint32_t)((surf_mc_addr >> 32) & 0xFFFFu)) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_PRIMARY_SURF_ADDR, (uint32_t)(surf_mc_addr & 0xFFFFFFFFu)) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPRET2_CONTROL, 0x00E40000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_CURSOR0_2_CONTROL, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_EXPANSION_MODE, 0x00000055u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_TTU_QOS_WM, 0x06920000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_GLOBAL_TTU_CNTL, 0xE0000A64u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_SURF0_TTU_CNTL0, 0x08000115u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_SURF0_TTU_CNTL1, 0x00000089u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_BLANK_OFFSET_0, blank_off_0) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_BLANK_OFFSET_1, blank_off_1) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_DST_DIMENSIONS, refcyc_per_htotal & 0x1FFFFFu) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_DST_AFTER_SCALER, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_PREFETCH_SETTINGS, prefetch_reg) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_PREFETCH_SETTINGS_C, 0x00080000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_VBLANK_PARAM_0, 0x00000301u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_VBLANK_PARAM_1, 0x000001A4u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_VBLANK_PARAM_2, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_VBLANK_PARAM_3, 0x000001A4u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_VBLANK_PARAM_4, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_FLIP_PARAM_0, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_FLIP_PARAM_1, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_FLIP_PARAM_2, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_NOM_PARAM_0, 0x00000200u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_NOM_PARAM_1, 0x0000D249u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_NOM_PARAM_4, 0x00000020u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_NOM_PARAM_5, 0x00000D24u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_PER_LINE_DELIV_PRE, 0x00000030u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_PER_LINE_DELIV, 0x00000061u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_CURSOR_SETTINGS, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_REF_FREQ_TO_PIX, ref_to_pix & 0x1FFFFFu) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ2_DST_Y_DELTA_LIMIT, 0x00003FFFu) != 0) {
        return 22;
    }
    if (phx_safe_wr(ops_ptr, REG_DPP_TOP2_DPP_CONTROL, 0x00000010u) != 0 ||
        phx_safe_wr(ops_ptr, REG_CNVC_CFG2_PIXEL_FORMAT, 0x00000008u) != 0 ||
        phx_safe_wr(ops_ptr, REG_CNVC_CFG2_FORMAT_CONTROL, 0x24000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_CNVC_CFG2_FP_BIAS_R, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_CNVC_CFG2_FP_BIAS_G, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_CNVC_CFG2_FP_BIAS_B, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_CNVC_CFG2_FP_SCALE_R, FP_SCALE_ONE) != 0 ||
        phx_safe_wr(ops_ptr, REG_CNVC_CFG2_FP_SCALE_G, FP_SCALE_ONE) != 0 ||
        phx_safe_wr(ops_ptr, REG_CNVC_CFG2_FP_SCALE_B, FP_SCALE_ONE) != 0 ||
        phx_safe_wr(ops_ptr, REG_CNVC_CFG2_PRE_DEALPHA, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_CNVC_CFG2_PRE_CSC_MODE, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_CNVC_CFG2_PRE_DEGAM, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_CNVC_CFG2_PRE_REALPHA, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_CNVC_CUR2_CURSOR0_CONTROL, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_DSCL2_MEM_PWR_CTRL, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_DSCL2_OBUF_MEM_PWR_CTRL, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_DSCL2_SCL_MODE, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_DSCL2_SCL_TAP_CONTROL, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_DSCL2_DSCL_CONTROL, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_DSCL2_HORZ_SCALE_RATIO, 0x01000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_DSCL2_HORZ_INIT, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_DSCL2_VERT_SCALE_RATIO, 0x01000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_DSCL2_VERT_INIT, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_DSCL2_EXT_OVERSCAN_LR, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_DSCL2_EXT_OVERSCAN_TB, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_DSCL2_OTG_H_BLANK, timing_info->h_blank_reg) != 0 ||
        phx_safe_wr(ops_ptr, REG_DSCL2_OTG_V_BLANK, timing_info->v_blank_reg) != 0 ||
        phx_safe_wr(ops_ptr, REG_DSCL2_RECOUT_START, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_DSCL2_RECOUT_SIZE, seg_dim) != 0 ||
        phx_safe_wr(ops_ptr, REG_DSCL2_MPC_SIZE, seg_dim) != 0 ||
        phx_safe_wr(ops_ptr, REG_DSCL2_LB_MEMORY_CTRL, 0x05051F00u) != 0 ||
        phx_safe_wr(ops_ptr, REG_DSCL2_OBUF_CONTROL, 0x000000E0u) != 0 ||
        phx_safe_wr(ops_ptr, REG_CM2_CM_CONTROL, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_CM2_POST_CSC_CONTROL, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_CM2_GAMUT_REMAP_CONTROL, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_CM2_GAMCOR_CONTROL, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_CM2_HDR_MULT_COEF, FP_SCALE_ONE) != 0 ||
        phx_safe_wr(ops_ptr, REG_MPCC2_MEM_PWR_CTRL, 0x00000024u) != 0 ||
        phx_safe_wr(ops_ptr, REG_MPCC2_TOP_SEL, 0x00000002u) != 0 ||
        phx_safe_wr(ops_ptr, REG_MPCC2_BOT_SEL, 0x0000000Fu) != 0 ||
        phx_safe_wr(ops_ptr, REG_MPCC2_OPP_ID, 0x00000002u) != 0 ||
        phx_safe_wr(ops_ptr, REG_MPCC2_UPDATE_LOCK_SEL, 0x00000001u) != 0 ||
        phx_safe_wr(ops_ptr, REG_MPCC2_CONTROL, 0xFFFF0422u) != 0 ||
        phx_safe_wr(ops_ptr, REG_MPCC2_SM_CONTROL, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_MPCC2_TOP_GAIN, FP_SCALE_ONE) != 0 ||
        phx_safe_wr(ops_ptr, REG_MPCC2_BOT_GAIN_INSIDE, FP_SCALE_ONE) != 0 ||
        phx_safe_wr(ops_ptr, REG_MPCC2_BOT_GAIN_OUTSIDE, FP_SCALE_ONE) != 0 ||
        phx_safe_wr(ops_ptr, REG_MPCC2_MOVABLE_CM_LOC, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_MPCC2_BG_R_CR, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_MPCC2_BG_G_Y, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_MPCC2_BG_B_CB, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_MPCC_OGAM2_CONTROL, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_MPCC_OGAM2_GAMUT_MODE, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_MPC_OUT2_DENORM_CONTROL, 0x00FFF000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_MPC_OUT2_DENORM_CLAMP_G, 0x00FFF000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_MPC_OUT2_DENORM_CLAMP_B, 0x00FFF000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_MPC_OUT2_CSC_MODE, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_MPC_OUT2_MUX, MPC_OUT2_CONN_MPCC2) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP2_DCHUBP_CNTL, HUBP1_CNTL_CLEAR_UF) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP2_DCHUBP_CNTL, HUBP1_CNTL_ACTIVE) != 0 ||
        phx_safe_wr(ops_ptr, REG_DPG2_CONTROL, 0x00000000u) != 0) {
        return 23;
    }
    return 0;
}

int phx_hubp12_enable_odm2(const HwOps *ops_ptr, const HdmiMode *mode_ptr, uint32_t surf_bar_off,
                           uint32_t dig_fifo_reg, uint32_t *out_pitch_px) {
    uint32_t dom2_pg = phx_safe_rd(ops_ptr, REG_DOMAIN2_PG_STATUS);
    if (dom2_pg == 0xFFFFFFFFu || (dom2_pg & 0xC0000000u) != 0u) {
        fprintf(stderr, "ERROR: DOMAIN2 power-gated (0x%08x); refusing HUBP2 ODM2\n", dom2_pg);
        return 20;
    }
    Otg1Timing timing_info;
    if (phx_read_otg1_timing(ops_ptr, &timing_info) != 0 || !timing_info.enabled) {
        return 2;
    }
    if (timing_info.width_px < 1280u || (timing_info.width_px & 1u) != 0u ||
        timing_info.width_px > 4096u || timing_info.height_px < 480u ||
        timing_info.height_px > 2400u) {
        return 3;
    }
    const char *hwrot_env = getenv("PHX_DP_HWROT");
    g_odm2_hwrot = (hwrot_env && strcmp(hwrot_env, "1") == 0);
    {
        const char *tileEnv = getenv("PHX_DP_HWROT_TILE");
        g_odm2_hwrot_tile = (g_odm2_hwrot && tileEnv) ? (int)strtol(tileEnv, NULL, 0) : 0;
    }
    {
        const char *onlyEnv = getenv("PHX_DP_HWROT_ONLY");
        g_odm2_hwrot_only = (g_odm2_hwrot && onlyEnv && strcmp(onlyEnv, "1") == 0);
    }
    const char *vpEnv = getenv("PHX_DP_HWROT_VP");
    g_odm2_hwrot_vpx = ((g_odm2_hwrot && !g_odm2_hwrot_only) && vpEnv && strcmp(vpEnv, "x") == 0);
    g_odm2_hwrot_yrev = ((g_odm2_hwrot && !g_odm2_hwrot_only) && vpEnv && strcmp(vpEnv, "yrev") == 0);
    uint32_t seg_w = timing_info.width_px / 2u;
    uint32_t seg_dim = ((timing_info.height_px & 0x3FFFu) << 16) | (seg_w & 0x3FFFu);
    uint32_t vp_dim = (g_odm2_hwrot && !g_odm2_hwrot_only)
                          ? (g_odm2_hwrot_vpx
                                 ? (((timing_info.width_px / 2u) & 0x3FFFu) << 16) | ((timing_info.height_px / 2u) & 0x3FFFu)
                                 : (((timing_info.width_px / 2u) & 0x3FFFu) << 16) | (timing_info.height_px & 0x3FFFu))
                          : seg_dim;
    uint32_t pitch_px = (g_odm2_hwrot && !g_odm2_hwrot_only) ? timing_info.height_px
                                     : ((timing_info.width_px + 63u) & ~63u);
    if ((g_odm2_hwrot && !g_odm2_hwrot_only)) {
        const char *padEnv = getenv("PHX_DP_HWROT_PAD");
        if (padEnv && strcmp(padEnv, "1") == 0) pitch_px = (pitch_px + 63u) & ~63u;
    }
    uint64_t frame_bytes = (g_odm2_hwrot && !g_odm2_hwrot_only)
                               ? (uint64_t)pitch_px * 4ull * (uint64_t)timing_info.width_px
                               : (uint64_t)pitch_px * 4ull * (uint64_t)timing_info.height_px;
    if (frame_bytes > (uint64_t)VRAM_HDMI_SLOT_BYTES) {
        return 4;
    }
    uint64_t fb_mc_base = 0ull, fb_size = 0ull;
    if (phx_read_fb_mc_layout(ops_ptr, &fb_mc_base, &fb_size) != 0 || fb_size < 0x10000000ull) {
        return 5;
    }
    uint32_t target_off = (surf_bar_off == VRAM_HDMI_STATIC_OFF || surf_bar_off == VRAM_HDMI_TRIPLE0_OFF)
                              ? surf_bar_off : VRAM_HDMI_STATIC_OFF;
    uint64_t surf_mc_addr = fb_mc_base + (uint64_t)target_off;
    uint32_t vm_ap_lo = (uint32_t)(fb_mc_base >> 18);
    uint32_t vm_ap_hi = (uint32_t)(((fb_mc_base + fb_size) >> 18) - 1ull);

    uint32_t compbuf_val = phx_safe_rd(ops_ptr, REG_DCHUBBUB_COMPBUF_CTRL);
    uint32_t det0_val = phx_safe_rd(ops_ptr, REG_DCHUBBUB_DET0_CTRL);
    uint32_t compbuf_segs = (compbuf_val >> 8) & 0x1Fu;
    uint32_t det0_segs = (det0_val >> 8) & 0x1Fu;
    if ((compbuf_val >> 31) != 0u || (compbuf_segs + det0_segs + 2u * DET1_TARGET_SEGS) > CRB_TOTAL_SEGS) {
        fprintf(stderr, "ERROR: CRB budget failed for ODM2 compbuf=%u det0=%u\n", compbuf_segs, det0_segs);
        return 7;
    }

    uint32_t hubp0_addr_cfg = phx_safe_rd(ops_ptr, REG_HUBP0_DCSURF_ADDR_CONFIG);
    uint32_t hubp0_req_cfg = phx_safe_rd(ops_ptr, REG_HUBP0_DCHUBP_REQ_SIZE_CONFIG);
    if (hubp0_req_cfg == 0u || hubp0_req_cfg == 0xFFFFFFFFu || (hubp0_req_cfg & 7u) != 0u) {
        hubp0_req_cfg = 0x055D0300u;
    }
    if (hubp0_addr_cfg == 0xFFFFFFFFu) {
        hubp0_addr_cfg = 0u;
    }
    if (g_odm2_hwrot && !g_odm2_hwrot_only && g_odm2_hwrot_tile != 0)
        hubp0_addr_cfg = 0x00001002u;  /* Strix Point GB_ADDR_CONFIG: 4 pipes, interleave 0, max frags 2 */
    if ((g_odm2_hwrot && !g_odm2_hwrot_only)) {
        const char *cfgEnv = getenv("PHX_DP_HWROT_CFG");
        if (cfgEnv) hubp0_req_cfg = (uint32_t)strtoul(cfgEnv, NULL, 0);
        fprintf(stderr, "DBG hwrot hubp0_req_cfg=0x%08x swath=%u pte=%u chunk=%u min=%u meta=%u minmeta=%u dpte=%u mpte=%u\n",
                hubp0_req_cfg, hubp0_req_cfg & 7u, (hubp0_req_cfg >> 4) & 7u,
                (hubp0_req_cfg >> 8) & 7u, (hubp0_req_cfg >> 11) & 3u,
                (hubp0_req_cfg >> 16) & 3u, (hubp0_req_cfg >> 18) & 3u,
                (hubp0_req_cfg >> 20) & 7u, (hubp0_req_cfg >> 24) & 7u);
    }

    /* Configure Pipe 1 (left half) + Pipe 2 (right half) directly at seg_w under ONE lock
     * so HUBP1 never briefly runs at full 3840 width and triggers an underflow. */
    uint32_t half_pclk = (mode_ptr ? mode_ptr->pixclk_khz : timing_info.pclk_khz) / 2u;
    if (phx_safe_wr(ops_ptr, REG_HUBP1_DCHUBP_CNTL, HUBP1_CNTL_BLANKED) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBP1_HUBP_CLK_CNTL, 0x00000001u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPREQ1_MEM_PWR_CTRL, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_HUBPRET1_MEM_PWR_CTRL, 0x00000000u) != 0 ||
        phx_safe_wr(ops_ptr, REG_DPPCLK1_DTO_PARAM, 0x00FF00FFu) != 0 ||
        phx_safe_rmw(ops_ptr, REG_DPPCLK_CTRL, MASK_DPPCLK_CTRL_DPP1, MASK_DPPCLK_CTRL_DPP1) != 0) {
        return 9;
    }
    if (phx_safe_wr(ops_ptr, REG_OTG1_MASTER_UPDATE_LOCK, 0x00000001u) != 0) {
        return 13;
    }
    int cfg_err = 0;
    Otg1Timing half_timing = timing_info;
    half_timing.h_total = timing_info.h_total / 2u;
    half_timing.h_blank_end = timing_info.h_blank_end / 2u;
    half_timing.width_px = seg_w;
    if (phx_safe_wr(ops_ptr, REG_DCHUBBUB_DET1_CTRL, DET1_TARGET_SEGS) != 0) {
        cfg_err = 10;
    } else if (phx_safe_wr(ops_ptr, REG_HUBPREQ1_VM_SYS_APERTURE_LO, vm_ap_lo) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBPREQ1_VM_SYS_APERTURE_HI, vm_ap_hi) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBPREQ1_VMID_SETTINGS_0, 0x00000000u) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBP1_DCSURF_SURFACE_CONFIG, 0x00000008u) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBP1_DCSURF_ADDR_CONFIG, hubp0_addr_cfg) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBP1_DCSURF_TILING_CONFIG, g_odm2_hwrot ? (0x80u | (unsigned)g_odm2_hwrot_tile) : 0x80u) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBP1_DCSURF_PRI_VP_START, g_odm2_hwrot_yrev ? ((timing_info.width_px / 2u) << 16) : 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBP1_DCSURF_PRI_VP_DIM, vp_dim) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBP1_DCSURF_PRI_VP_START_C, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBP1_DCSURF_PRI_VP_DIM_C, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBP1_DCSURF_SEC_VP_START, g_odm2_hwrot_yrev ? ((timing_info.width_px / 2u) << 16) : 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBP1_DCSURF_SEC_VP_DIM, vp_dim) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBP1_DCHUBP_REQ_SIZE_CONFIG, hubp0_req_cfg) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBP1_DCHUBP_REQ_SIZE_CONFIG_C, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBP1_DCHUBP_VMPG_CONFIG, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBP1_DCHUBP_MALL_CONFIG, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBP1_DCHUBP_MALL_SUB_VP, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBPREQ1_SURFACE_PITCH, (pitch_px - 1u) & 0x3FFFu) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBPREQ1_SURFACE_PITCH_C, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBPREQ1_PRIMARY_META_ADDR, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBPREQ1_PRIMARY_META_ADDR_HI, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBPREQ1_SURFACE_CONTROL, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBPREQ1_FLIP_CONTROL, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBPREQ1_PRIMARY_SURF_ADDR_HI, (uint32_t)((surf_mc_addr >> 32) & 0xFFFFu)) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBPREQ1_PRIMARY_SURF_ADDR, (uint32_t)(surf_mc_addr & 0xFFFFFFFFu)) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBPRET1_CONTROL, 0x00E40000u) != 0 ||
               phx_safe_wr(ops_ptr, REG_CURSOR0_1_CONTROL, 0u) != 0 ||
               program_hubp1_dlg(ops_ptr, &half_timing, half_pclk) != 0 ||
               phx_safe_wr(ops_ptr, REG_DPP_TOP1_DPP_CONTROL, 0x00000010u) != 0 ||
               phx_safe_wr(ops_ptr, REG_CNVC_CFG1_PIXEL_FORMAT, 0x00000008u) != 0 ||
               phx_safe_wr(ops_ptr, REG_CNVC_CFG1_FORMAT_CONTROL, 0x24000000u) != 0 ||
               phx_safe_wr(ops_ptr, REG_CNVC_CFG1_FP_BIAS_R, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_CNVC_CFG1_FP_BIAS_G, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_CNVC_CFG1_FP_BIAS_B, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_CNVC_CFG1_FP_SCALE_R, FP_SCALE_ONE) != 0 ||
               phx_safe_wr(ops_ptr, REG_CNVC_CFG1_FP_SCALE_G, FP_SCALE_ONE) != 0 ||
               phx_safe_wr(ops_ptr, REG_CNVC_CFG1_FP_SCALE_B, FP_SCALE_ONE) != 0 ||
               phx_safe_wr(ops_ptr, REG_CNVC_CFG1_PRE_DEALPHA, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_CNVC_CFG1_PRE_CSC_MODE, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_CNVC_CFG1_PRE_DEGAM, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_CNVC_CFG1_PRE_REALPHA, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_CNVC_CUR1_CURSOR0_CONTROL, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_DSCL1_MEM_PWR_CTRL, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_DSCL1_OBUF_MEM_PWR_CTRL, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_DSCL1_SCL_MODE, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_DSCL1_SCL_TAP_CONTROL, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_DSCL1_DSCL_CONTROL, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_DSCL1_HORZ_SCALE_RATIO, 0x01000000u) != 0 ||
               phx_safe_wr(ops_ptr, REG_DSCL1_HORZ_INIT, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_DSCL1_VERT_SCALE_RATIO, 0x01000000u) != 0 ||
               phx_safe_wr(ops_ptr, REG_DSCL1_VERT_INIT, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_DSCL1_EXT_OVERSCAN_LR, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_DSCL1_EXT_OVERSCAN_TB, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_DSCL1_OTG_H_BLANK, timing_info.h_blank_reg) != 0 ||
               phx_safe_wr(ops_ptr, REG_DSCL1_OTG_V_BLANK, timing_info.v_blank_reg) != 0 ||
               phx_safe_wr(ops_ptr, REG_DSCL1_RECOUT_START, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_DSCL1_RECOUT_SIZE, seg_dim) != 0 ||
               phx_safe_wr(ops_ptr, REG_DSCL1_MPC_SIZE, seg_dim) != 0 ||
               phx_safe_wr(ops_ptr, REG_DSCL1_LB_MEMORY_CTRL, 0x05051F00u) != 0 ||
               phx_safe_wr(ops_ptr, REG_DSCL1_OBUF_CONTROL, 0x000000E0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_CM1_CM_CONTROL, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_CM1_POST_CSC_CONTROL, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_CM1_GAMUT_REMAP_CONTROL, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_CM1_GAMCOR_CONTROL, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_CM1_HDR_MULT_COEF, FP_SCALE_ONE) != 0 ||
               phx_safe_wr(ops_ptr, REG_MPCC1_MEM_PWR_CTRL, 0x00000024u) != 0 ||
               phx_safe_wr(ops_ptr, REG_MPCC1_TOP_SEL, 0x00000001u) != 0 ||
               phx_safe_wr(ops_ptr, REG_MPCC1_BOT_SEL, 0x0000000Fu) != 0 ||
               phx_safe_wr(ops_ptr, REG_MPCC1_OPP_ID, 0x00000001u) != 0 ||
               phx_safe_wr(ops_ptr, REG_MPCC1_UPDATE_LOCK_SEL, 0x00000001u) != 0 ||
               phx_safe_wr(ops_ptr, REG_MPCC1_CONTROL, 0xFFFF0422u) != 0 ||
               phx_safe_wr(ops_ptr, REG_MPCC1_SM_CONTROL, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_MPCC1_TOP_GAIN, FP_SCALE_ONE) != 0 ||
               phx_safe_wr(ops_ptr, REG_MPCC1_BOT_GAIN_INSIDE, FP_SCALE_ONE) != 0 ||
               phx_safe_wr(ops_ptr, REG_MPCC1_BOT_GAIN_OUTSIDE, FP_SCALE_ONE) != 0 ||
               phx_safe_wr(ops_ptr, REG_MPCC1_MOVABLE_CM_LOC, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_MPCC1_BG_R_CR, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_MPCC1_BG_G_Y, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_MPCC1_BG_B_CB, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_MPCC_OGAM1_CONTROL, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_MPCC_OGAM1_GAMUT_MODE, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_MPC_OUT1_DENORM_CONTROL, 0x00FFF000u) != 0 ||
               phx_safe_wr(ops_ptr, REG_MPC_OUT1_DENORM_CLAMP_G, 0x00FFF000u) != 0 ||
               phx_safe_wr(ops_ptr, REG_MPC_OUT1_DENORM_CLAMP_B, 0x00FFF000u) != 0 ||
               phx_safe_wr(ops_ptr, REG_MPC_OUT1_CSC_MODE, 0u) != 0 ||
               phx_safe_wr(ops_ptr, REG_MPC_OUT1_MUX, MPC_OUT1_CONN_MPCC1) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBP1_DCHUBP_CNTL, HUBP1_CNTL_CLEAR_UF) != 0 ||
               phx_safe_wr(ops_ptr, REG_HUBP1_DCHUBP_CNTL, HUBP1_CNTL_ACTIVE) != 0 ||
               phx_safe_wr(ops_ptr, REG_DPG1_CONTROL, 0u) != 0) {
        cfg_err = 19;
    } else {
        cfg_err = program_pipe2_odm2_half(ops_ptr, &timing_info, seg_w, seg_w, pitch_px,
                                          surf_mc_addr, vm_ap_lo, vm_ap_hi,
                                          hubp0_addr_cfg, hubp0_req_cfg, half_pclk);
    }
    (void)phx_safe_wr(ops_ptr, REG_OTG1_MASTER_UPDATE_LOCK, 0x00000000u);
    if (cfg_err != 0) {
        return cfg_err;
    }

    bool det2_latched = false;
    uint32_t det2_rb = 0u;
    for (uint32_t i = 0u; i < 100u; i++) {
        det2_rb = phx_safe_rd(ops_ptr, REG_DCHUBBUB_DET2_CTRL);
        if (((det2_rb >> 8) & 0x1Fu) == DET1_TARGET_SEGS) {
            det2_latched = true;
            break;
        }
        ops_ptr->delay_us(ops_ptr->ctx_ptr, 1000u);
    }
    ops_ptr->delay_us(ops_ptr->ctx_ptr, 45000u);
    if ((phx_safe_rd(ops_ptr, REG_ODM1_INPUT_GLOBAL_CONTROL) & 0x00000400u) != 0u) {
        (void)phx_safe_rmw(ops_ptr, REG_ODM1_INPUT_GLOBAL_CONTROL, 0x00001000u, 0x00001000u);
        ops_ptr->delay_us(ops_ptr->ctx_ptr, 40000u);
    }
    uint32_t h1 = phx_safe_rd(ops_ptr, REG_HUBP1_DCHUBP_CNTL);
    uint32_t h2 = phx_safe_rd(ops_ptr, REG_HUBP2_DCHUBP_CNTL);
    uint32_t odm1_glb = phx_safe_rd(ops_ptr, REG_ODM1_INPUT_GLOBAL_CONTROL);
    uint32_t fifo_reg = (dig_fifo_reg != 0u) ? dig_fifo_reg : REG_DIG1_FIFO_CTRL0;
    uint32_t dig_fifo = phx_safe_rd(ops_ptr, fifo_reg);
    uint32_t uf1 = (h1 >> 28) & 7u;
    uint32_t uf2 = (h2 >> 28) & 7u;
    uint32_t odm_uf = ((odm1_glb >> 10) & 1u) | ((odm1_glb >> 13) & 1u);
    uint32_t dig_err = (dig_fifo >> 28) & 3u;
    printf("phxhdmi: HUBP1+HUBP2 ODM2 active %ux%u (2x%u) pitch=%u MC=0x%012llx DET2=cur:%u/tgt:%u UF=(%u/%u/%u/%u)\n",
           timing_info.width_px, timing_info.height_px, seg_w, pitch_px,
           (unsigned long long)surf_mc_addr,
           (det2_rb >> 8) & 0x1Fu, det2_rb & 0x1Fu,
           uf1, uf2, odm_uf, dig_err);
    if (out_pitch_px) *out_pitch_px = pitch_px;
    if (!det2_latched) {
        return 11;
    }
    return 0;
}

int phx_hubp1_disable(const HwOps *ops_ptr) {
    if (phx_safe_wr(ops_ptr, REG_OTG1_MASTER_UPDATE_LOCK, 0x00000001u) != 0) {
        return 1;
    }
    (void)phx_safe_wr(ops_ptr, REG_DPG1_CONTROL, 0x00000000u);
    (void)phx_safe_wr(ops_ptr, REG_MPC_OUT1_MUX, MPC_OUT1_DISCONN);
    (void)phx_safe_wr(ops_ptr, REG_MPCC1_TOP_SEL, 0x0000000Fu);
    (void)phx_safe_wr(ops_ptr, REG_MPCC1_OPP_ID, 0x0000000Fu);
    (void)phx_safe_wr(ops_ptr, REG_HUBP1_DCHUBP_CNTL, HUBP1_CNTL_BLANKED);
    uint32_t det2_chk = phx_safe_rd(ops_ptr, REG_DCHUBBUB_DET2_CTRL);
    uint32_t dom2_chk = phx_safe_rd(ops_ptr, REG_DOMAIN2_PG_STATUS);
    bool has_p2 = (det2_chk != 0xFFFFFFFFu && (det2_chk & 0x1F1Fu) != 0u) ||
                  (dom2_chk != 0xFFFFFFFFu && (dom2_chk & 0xC0000000u) == 0u &&
                   (phx_safe_rd(ops_ptr, REG_HUBP2_HUBP_CLK_CNTL) & 0x80000001u) == 1u);
    if (has_p2) {
        (void)phx_safe_wr(ops_ptr, REG_DPG2_CONTROL, 0x00000000u);
        (void)phx_safe_wr(ops_ptr, REG_MPC_OUT2_MUX, MPC_OUT1_DISCONN);
        (void)phx_safe_wr(ops_ptr, REG_MPCC2_TOP_SEL, 0x0000000Fu);
        (void)phx_safe_wr(ops_ptr, REG_MPCC2_OPP_ID, 0x0000000Fu);
        (void)phx_safe_wr(ops_ptr, REG_HUBP2_DCHUBP_CNTL, HUBP1_CNTL_BLANKED);
    }
    (void)phx_safe_wr(ops_ptr, REG_OTG1_MASTER_UPDATE_LOCK, 0x00000000u);

    for (uint32_t wait_idx = 0u; wait_idx < 50u; wait_idx++) {
        uint32_t hubp1_cntl = phx_safe_rd(ops_ptr, REG_HUBP1_DCHUBP_CNTL);
        if ((hubp1_cntl & 0x0000000Au) == 0x0000000Au) {
            break;
        }
        ops_ptr->delay_us(ops_ptr->ctx_ptr, 1000u);
    }

    if (has_p2) {
        (void)phx_safe_wr(ops_ptr, REG_HUBP2_HUBP_CLK_CNTL, 0x00000000u);
        (void)phx_safe_wr(ops_ptr, REG_DPP_TOP2_DPP_CONTROL, 0x00000000u);
        (void)phx_safe_rmw(ops_ptr, REG_DPPCLK_CTRL, MASK_DPPCLK_CTRL_DPP2, 0u);
        (void)phx_safe_wr(ops_ptr, REG_DCHUBBUB_DET2_CTRL, 0x00000000u);
    }
    (void)phx_safe_wr(ops_ptr, REG_HUBP1_HUBP_CLK_CNTL, 0x00000000u);
    (void)phx_safe_wr(ops_ptr, REG_DPP_TOP1_DPP_CONTROL, 0x00000000u);
    (void)phx_safe_rmw(ops_ptr, REG_DPPCLK_CTRL, MASK_DPPCLK_CTRL_DPP1, 0u);
    (void)phx_safe_wr(ops_ptr, REG_DCHUBBUB_DET1_CTRL, 0x00000000u);
    for (uint32_t poll_idx = 0u; poll_idx < 50u; poll_idx++) {
        uint32_t det1_rb = phx_safe_rd(ops_ptr, REG_DCHUBBUB_DET1_CTRL);
        if (((det1_rb >> 8) & 0x1Fu) == 0u) {
            break;
        }
        ops_ptr->delay_us(ops_ptr->ctx_ptr, 1000u);
    }
    return 0;
}

void phx_hubp1_print_status(const HwOps *ops_ptr) {
    uint32_t compbuf_val = phx_safe_rd(ops_ptr, REG_DCHUBBUB_COMPBUF_CTRL);
    uint32_t det0_val = phx_safe_rd(ops_ptr, REG_DCHUBBUB_DET0_CTRL);
    uint32_t det1_val = phx_safe_rd(ops_ptr, REG_DCHUBBUB_DET1_CTRL);
    uint32_t hubp1_cntl = phx_safe_rd(ops_ptr, REG_HUBP1_DCHUBP_CNTL);
    uint32_t hubp1_lo = phx_safe_rd(ops_ptr, REG_HUBPREQ1_PRIMARY_SURF_ADDR);
    uint32_t hubp1_hi = phx_safe_rd(ops_ptr, REG_HUBPREQ1_PRIMARY_SURF_ADDR_HI);
    uint32_t hubp0_cntl = phx_safe_rd(ops_ptr, REG_HUBP0_DCHUBP_CNTL);
    uint32_t hubp1_addr_cfg = phx_safe_rd(ops_ptr, REG_HUBP1_DCSURF_ADDR_CONFIG);
    uint32_t hubp1_tiling_cfg = phx_safe_rd(ops_ptr, REG_HUBP1_DCSURF_TILING_CONFIG);
    uint32_t hubp0_addr_cfg = phx_safe_rd(ops_ptr, REG_HUBP0_DCSURF_ADDR_CONFIG);
    printf("== HUBP1 / CRB / Pipe 0 RO ==\n");
    printf("  HUBP0 ADDR_CONFIG=0x%08x | HUBP1 ADDR_CONFIG=0x%08x TILING_CONFIG=0x%08x\n",
           hubp0_addr_cfg, hubp1_addr_cfg, hubp1_tiling_cfg);
    printf("  COMPBUF cur=%u tgt=%u err=%u | DET0 cur=%u | DET1 cur=%u tgt=%u\n",
           (compbuf_val >> 8) & 0x1Fu, compbuf_val & 0x1Fu, (compbuf_val >> 31) & 1u,
           (det0_val >> 8) & 0x1Fu, (det1_val >> 8) & 0x1Fu, det1_val & 0x1Fu);
    printf("  HUBP1_CNTL=0x%08x (blank=%u uf=%u) ADDR=0x%04x_%08x | HUBP0_UF=%u\n",
           hubp1_cntl, hubp1_cntl & 1u, (hubp1_cntl >> 28) & 7u,
           hubp1_hi & 0xFFFFu, hubp1_lo, (hubp0_cntl >> 28) & 7u);
}
