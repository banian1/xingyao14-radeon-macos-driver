/*
 * phxdp_ext.c — Attach HUBP1 (VRAM 0x0E000000) to OTG1 + DIG2/DP2/UNIPHY_C
 * and publish online state via PHXN_SEL_DBG_HDMI_STATE so StrixAMDFBExt activates.
 * Register sequence matches userspace/phxhdmi/phxhdmi_hubp.c.
 */
#include "phxdp_common.h"
#include <stdio.h>
#include <string.h>

#define FP_SCALE_ONE 0x0001F000u
#define MPC_OUT1_CONN_MPCC1 0x00000101u
#define HUBP1_CNTL_BLANKED 0x00001011u
#define HUBP1_CNTL_ACTIVE 0x00001010u
#define HUBP1_CNTL_CLEAR_UF 0x80001010u
#define VRAM_STATIC_OFF 0x0E000000u
#define VRAM_SLOT_BYTES 0x02000000u
#define DET1_SEGS 6u
#define CRB_SEGS 28u
#define S1 0x00C0u
#define S2 0x34C0u
#define S3 0x9000u

#define R_DPPCLK1_DTO (S1+0x009Au)
#define R_DPPCLK_CTRL (S1+0x00A8u)
#define R_FB_BASE (S2+0x0475u)
#define R_FB_TOP (S2+0x0476u)
#define R_COMPBUF (S2+0x04BAu)
#define R_DET0 (S2+0x04BBu)
#define R_DET1 (S2+0x04BCu)
#define R_H1_SURF_CFG (S2+0x06C1u)
#define R_H1_ADDR_CFG (S2+0x06C2u)
#define R_H1_TILING (S2+0x06C3u)
#define R_H1_PRI_START (S2+0x06C5u)
#define R_H1_PRI_DIM (S2+0x06C6u)
#define R_H1_PRI_START_C (S2+0x06C7u)
#define R_H1_PRI_DIM_C (S2+0x06C8u)
#define R_H1_SEC_START (S2+0x06C9u)
#define R_H1_SEC_DIM (S2+0x06CAu)
#define R_H1_REQ_CFG (S2+0x06CDu)
#define R_H1_REQ_CFG_C (S2+0x06CEu)
#define R_H1_CNTL (S2+0x06CFu)
#define R_H1_CLK_CNTL (S2+0x06D0u)
#define R_H1_VMPG (S2+0x06D1u)
#define R_H1_MALL (S2+0x06D2u)
#define R_H1_MALL_SUB (S2+0x06D3u)
#define R_H1_PITCH (S2+0x06E3u)
#define R_H1_PITCH_C (S2+0x06E4u)
#define R_H1_VMID0 (S2+0x06E5u)
#define R_H1_SURF_ADDR (S2+0x06E6u)
#define R_H1_SURF_ADDR_HI (S2+0x06E7u)
#define R_H1_META_ADDR (S2+0x06EEu)
#define R_H1_META_ADDR_HI (S2+0x06EFu)
#define R_H1_SURF_CTRL (S2+0x06F6u)
#define R_H1_FLIP_CTRL (S2+0x06F7u)
#define R_H1_EXP_MODE (S2+0x0704u)
#define R_H1_TTU_QOS (S2+0x0705u)
#define R_H1_GLOBAL_TTU (S2+0x0706u)
#define R_H1_SURF0_TTU0 (S2+0x0707u)
#define R_H1_SURF0_TTU1 (S2+0x0708u)
#define R_H1_VM_AP_LO (S2+0x0710u)
#define R_H1_VM_AP_HI (S2+0x0711u)
#define R_H1_BLANK0 (S2+0x071Fu)
#define R_H1_BLANK1 (S2+0x0720u)
#define R_H1_DST_DIM (S2+0x0721u)
#define R_H1_DST_AFTER (S2+0x0722u)
#define R_H1_PREFETCH (S2+0x0723u)
#define R_H1_PREFETCH_C (S2+0x0724u)
#define R_H1_VBLK0 (S2+0x0725u)
#define R_H1_VBLK1 (S2+0x0726u)
#define R_H1_VBLK2 (S2+0x0727u)
#define R_H1_VBLK3 (S2+0x0728u)
#define R_H1_VBLK4 (S2+0x0729u)
#define R_H1_FLIP0 (S2+0x072Au)
#define R_H1_FLIP1 (S2+0x072Bu)
#define R_H1_FLIP2 (S2+0x072Cu)
#define R_H1_NOM0 (S2+0x072Du)
#define R_H1_NOM1 (S2+0x072Eu)
#define R_H1_NOM4 (S2+0x0731u)
#define R_H1_NOM5 (S2+0x0732u)
#define R_H1_PERLINE_PRE (S2+0x0735u)
#define R_H1_PERLINE (S2+0x0736u)
#define R_H1_CURSOR (S2+0x0737u)
#define R_H1_REF2PIX (S2+0x0738u)
#define R_H1_YD (S2+0x0739u)
#define R_H1_MEM_PWR (S2+0x073Au)
#define R_H1RET_CTRL (S2+0x0748u)
#define R_H1RET_MEM_PWR (S2+0x0749u)
#define R_CUR0_1 (S2+0x0754u)
#define R_DPP_TOP1 (S2+0x0E30u)
#define R_CNVC1_PIXFMT (S2+0x0E3Au)
#define R_CNVC1_FMTCTRL (S2+0x0E3Bu)
#define R_CNVC1_BIAS_R (S2+0x0E3Cu)
#define R_CNVC1_BIAS_G (S2+0x0E3Du)
#define R_CNVC1_BIAS_B (S2+0x0E3Eu)
#define R_CNVC1_SCALE_R (S2+0x0E3Fu)
#define R_CNVC1_SCALE_G (S2+0x0E40u)
#define R_CNVC1_SCALE_B (S2+0x0E41u)
#define R_CNVC1_DEALPHA (S2+0x0E49u)
#define R_CNVC1_CSC (S2+0x0E4Au)
#define R_CNVC1_DEGAM (S2+0x0E58u)
#define R_CNVC1_REALPHA (S2+0x0E59u)
#define R_CNVC_CUR1 (S2+0x0E5Cu)
#define R_DSCL1_MODE (S2+0x0E66u)
#define R_DSCL1_TAP (S2+0x0E67u)
#define R_DSCL1_CTRL (S2+0x0E68u)
#define R_DSCL1_HRATIO (S2+0x0E6Bu)
#define R_DSCL1_HINIT (S2+0x0E6Cu)
#define R_DSCL1_VRATIO (S2+0x0E6Fu)
#define R_DSCL1_VINIT (S2+0x0E70u)
#define R_DSCL1_OVLR (S2+0x0E78u)
#define R_DSCL1_OVTB (S2+0x0E79u)
#define R_DSCL1_HBLK (S2+0x0E7Au)
#define R_DSCL1_VBLK (S2+0x0E7Bu)
#define R_DSCL1_RECSTART (S2+0x0E7Cu)
#define R_DSCL1_RECSIZE (S2+0x0E7Du)
#define R_DSCL1_MPCSIZE (S2+0x0E7Eu)
#define R_DSCL1_LBMEM (S2+0x0E80u)
#define R_DSCL1_MEMPWR (S2+0x0E82u)
#define R_DSCL1_OBUF (S2+0x0E84u)
#define R_DSCL1_OBUF_PWR (S2+0x0E85u)
#define R_CM1_CTRL (S2+0x0E8Bu)
#define R_CM1_POSTCSC (S2+0x0E8Cu)
#define R_CM1_GAMUT (S2+0x0E99u)
#define R_CM1_GAMCOR (S2+0x0EA8u)
#define R_CM1_HDR (S2+0x0EF2u)
#define R_ODM1_GLB (S2+0x1ADAu)
#define R_OTG1_MEN (S2+0x1BDDu)
#define R_OTG1_LOCK (S2+0x1C09u)
#define R_MPCC1_TOP (S3+0x0015u)
#define R_MPCC1_BOT (S3+0x0016u)
#define R_MPCC1_OPP (S3+0x0017u)
#define R_MPCC1_CTRL (S3+0x0018u)
#define R_MPCC1_SM (S3+0x0019u)
#define R_MPCC1_LOCK (S3+0x001Au)
#define R_MPCC1_TGAIN (S3+0x001Bu)
#define R_MPCC1_BGAIN_IN (S3+0x001Cu)
#define R_MPCC1_BGAIN_OUT (S3+0x001Du)
#define R_MPCC1_CM_LOC (S3+0x001Eu)
#define R_MPCC1_BG_R (S3+0x001Fu)
#define R_MPCC1_BG_G (S3+0x0020u)
#define R_MPCC1_BG_B (S3+0x0021u)
#define R_MPCC1_PWR (S3+0x0022u)
#define R_MPCC1_ST (S3+0x0023u)
#define R_OGAM1_CTRL (S3+0x0106u)
#define R_OGAM1_GAMUT (S3+0x0151u)
#define R_MPC_OUT1_MUX (S3+0x03DCu)
#define R_MPC_OUT1_DENORM (S3+0x03DDu)
#define R_MPC_OUT1_DG (S3+0x03DEu)
#define R_MPC_OUT1_DB (S3+0x03DFu)
#define R_MPC_OUT1_CSC (S3+0x03FEu)
#define R_H0_ADDR_CFG (S2+0x05E6u)
#define R_H0_REQ_CFG (S2+0x05F1u)
#define MASK_DPPCLK_DPP1 0x00000008u

static uint32_t rr(const DpHwOps *o, uint32_t a) {
    uint32_t v = 0;
    return (o->rreg32(o->ctx, a, &v) == 0) ? v : 0xFFFFFFFFu;
}
static int ww(const DpHwOps *o, uint32_t a, uint32_t v) { return o->wreg32(o->ctx, a, v); }
static int rmw(const DpHwOps *o, uint32_t a, uint32_t m, uint32_t v) {
    uint32_t c = rr(o, a);
    if (c == 0xFFFFFFFFu) return -1;
    return ww(o, a, (c & ~m) | (v & m));
}

#define PHXN_SEL_DBG_HDMI_STATE 115u
#define PHX_HDMI_STATE_VER 2u
#define PHX_HDMI_F_ONLINE (1u << 0)
#define PHX_HDMI_F_HUBP_READY (1u << 2)
#define PHX_HDMI_F_HSYNC_POS (1u << 3)
#define PHX_HDMI_F_VSYNC_POS (1u << 4)

static int program_dlg(const DpHwOps *ops, uint32_t ht, uint32_t hbe,
                       uint32_t vbs, uint32_t vbe,
                       uint32_t vstartup, uint32_t v_px, uint32_t pclk_khz) {
    uint64_t ref_khz = 24000ull;
    uint32_t ref_to_pix = (uint32_t)((ref_khz << 19) / pclk_khz);
    if (ref_to_pix == 0u) ref_to_pix = 1u;
    uint32_t refcyc_htot = (uint32_t)(((uint64_t)ht * ref_khz * 256ull) / pclk_khz);
    uint32_t refcyc_hbe = (uint32_t)(((uint64_t)hbe * ref_khz) / pclk_khz);
    if (refcyc_hbe == 0u) refcyc_hbe = 1u;
    uint32_t blank0 = ((vbe & 0x7FFFu) << 16) | (refcyc_hbe & 0x1FFFu);
    uint32_t next_start = (vbs > 4u) ? (vbs - 4u) : v_px;
    uint32_t blank1 = (next_start << 2) & 0x3FFFFu;
    uint32_t pf_lines = 10u;
    if (vstartup > 6u && vstartup < 14u) pf_lines = vstartup - 4u;
    uint32_t prefetch_reg = (((pf_lines << 2) & 0xFFu) << 24) | 0x00080000u;

    if (ww(ops, R_H1_EXP_MODE, 0x00000055u) != 0 ||
        ww(ops, R_H1_TTU_QOS, 0x06920000u) != 0 ||
        ww(ops, R_H1_GLOBAL_TTU, 0xE0000A64u) != 0 ||
        ww(ops, R_H1_SURF0_TTU0, 0x08000115u) != 0 ||
        ww(ops, R_H1_SURF0_TTU1, 0x00000089u) != 0 ||
        ww(ops, R_H1_BLANK0, blank0) != 0 ||
        ww(ops, R_H1_BLANK1, blank1) != 0 ||
        ww(ops, R_H1_DST_DIM, refcyc_htot & 0x1FFFFFu) != 0 ||
        ww(ops, R_H1_DST_AFTER, 0u) != 0 ||
        ww(ops, R_H1_PREFETCH, prefetch_reg) != 0 ||
        ww(ops, R_H1_PREFETCH_C, 0x00080000u) != 0 ||
        ww(ops, R_H1_VBLK0, 0x00000301u) != 0 ||
        ww(ops, R_H1_VBLK1, 0x000001A4u) != 0 ||
        ww(ops, R_H1_VBLK2, 0u) != 0 ||
        ww(ops, R_H1_VBLK3, 0x000001A4u) != 0 ||
        ww(ops, R_H1_VBLK4, 0u) != 0 ||
        ww(ops, R_H1_FLIP0, 0u) != 0 ||
        ww(ops, R_H1_FLIP1, 0u) != 0 ||
        ww(ops, R_H1_FLIP2, 0u) != 0 ||
        ww(ops, R_H1_NOM0, 0x00000200u) != 0 ||
        ww(ops, R_H1_NOM1, 0x0000D249u) != 0 ||
        ww(ops, R_H1_NOM4, 0x00000020u) != 0 ||
        ww(ops, R_H1_NOM5, 0x00000D24u) != 0 ||
        ww(ops, R_H1_PERLINE_PRE, 0x00000030u) != 0 ||
        ww(ops, R_H1_PERLINE, 0x00000061u) != 0 ||
        ww(ops, R_H1_CURSOR, 0u) != 0 ||
        ww(ops, R_H1_REF2PIX, ref_to_pix & 0x1FFFFFu) != 0 ||
        ww(ops, R_H1_YD, 0x00003FFFu) != 0) {
        return -1;
    }
    return 0;
}

int phxdp_attach_hubp1_1080p60(const DpHwOps *ops, const DpPortProfile *port,
                               const uint8_t edid[128], uint32_t edid_len,
                               PublishStateFn publish_fn) {
    if (!ops || !port) return -1;
    (void)edid_len;
    const uint32_t pix = 148500u;
    const uint32_t ha = 1920u, hfp = 88u, hs = 44u, ht = 2200u;
    const uint32_t va = 1080u, vfp = 4u,  vs = 5u,  vt = 1125u;
    const uint32_t hbs = ht - hfp, hbe = hbs - ha;
    const uint32_t vbs = vt - vfp, vbe = vbs - va;
    const uint32_t pitch_px = (ha + 63u) & ~63u;
    if ((uint64_t)pitch_px * 4ull * (uint64_t)va > VRAM_SLOT_BYTES) return -2;

    uint32_t fb_base_reg = rr(ops, R_FB_BASE) & 0x00FFFFFFu;
    uint32_t fb_top_reg  = rr(ops, R_FB_TOP) & 0x00FFFFFFu;
    if (fb_base_reg == 0u || fb_top_reg < fb_base_reg) return -3;
    uint64_t fb_mc_base = ((uint64_t)fb_base_reg) << 24;
    uint64_t fb_size = (((uint64_t)(fb_top_reg - fb_base_reg)) + 1ull) << 24;
    if (fb_size < 0x10000000ull) return -3;
    uint64_t surf_mc = fb_mc_base + VRAM_STATIC_OFF;
    uint32_t vm_ap_lo = (uint32_t)(fb_mc_base >> 18);
    uint32_t vm_ap_hi = (uint32_t)(((fb_mc_base + fb_size) >> 18) - 1ull);

    uint32_t compbuf = rr(ops, R_COMPBUF);
    uint32_t det0 = rr(ops, R_DET0);
    if ((compbuf >> 31) != 0u ||
        (((compbuf >> 8) & 0x1Fu) + ((det0 >> 8) & 0x1Fu) + DET1_SEGS) > CRB_SEGS) return -4;

    uint32_t h0_addr = rr(ops, R_H0_ADDR_CFG);
    uint32_t h0_req  = rr(ops, R_H0_REQ_CFG);
    if (h0_req == 0u || h0_req == 0xFFFFFFFFu || (h0_req & 7u) != 0u) h0_req = 0x055D0300u;
    if (h0_addr == 0xFFFFFFFFu) h0_addr = 0u;

    if (ww(ops, R_H1_CNTL, HUBP1_CNTL_BLANKED) != 0 ||
        ww(ops, R_H1_CLK_CNTL, 1u) != 0 ||
        ww(ops, R_H1_MEM_PWR, 0u) != 0 ||
        ww(ops, R_H1RET_MEM_PWR, 0u) != 0) return -5;
    if (ww(ops, R_DPPCLK1_DTO, 0x00FF00FFu) != 0 ||
        rmw(ops, R_DPPCLK_CTRL, MASK_DPPCLK_DPP1, MASK_DPPCLK_DPP1) != 0) return -6;
    if (ww(ops, R_OTG1_LOCK, 1u) != 0) return -7;
    if (ww(ops, R_DET1, DET1_SEGS) != 0) {
        (void)ww(ops, R_OTG1_LOCK, 0u);
        return -8;
    }

    uint32_t vp_dim = ((va & 0x3FFFu) << 16) | (ha & 0x3FFFu);
    if (ww(ops, R_H1_VM_AP_LO, vm_ap_lo) != 0 ||
        ww(ops, R_H1_VM_AP_HI, vm_ap_hi) != 0 ||
        ww(ops, R_H1_VMID0, 0u) != 0 ||
        ww(ops, R_H1_SURF_CFG, 8u) != 0 ||
        ww(ops, R_H1_ADDR_CFG, h0_addr) != 0 ||
        ww(ops, R_H1_TILING, 0x80u) != 0 ||
        ww(ops, R_H1_PRI_START, 0u) != 0 ||
        ww(ops, R_H1_PRI_DIM, vp_dim) != 0 ||
        ww(ops, R_H1_PRI_START_C, 0u) != 0 ||
        ww(ops, R_H1_PRI_DIM_C, 0u) != 0 ||
        ww(ops, R_H1_SEC_START, 0u) != 0 ||
        ww(ops, R_H1_SEC_DIM, vp_dim) != 0 ||
        ww(ops, R_H1_REQ_CFG, h0_req) != 0 ||
        ww(ops, R_H1_REQ_CFG_C, 0u) != 0 ||
        ww(ops, R_H1_VMPG, 0u) != 0 ||
        ww(ops, R_H1_MALL, 0u) != 0 ||
        ww(ops, R_H1_MALL_SUB, 0u) != 0 ||
        ww(ops, R_H1_PITCH, (pitch_px - 1u) & 0x3FFFu) != 0 ||
        ww(ops, R_H1_PITCH_C, 0u) != 0 ||
        ww(ops, R_H1_META_ADDR, 0u) != 0 ||
        ww(ops, R_H1_META_ADDR_HI, 0u) != 0 ||
        ww(ops, R_H1_SURF_CTRL, 0u) != 0 ||
        ww(ops, R_H1_FLIP_CTRL, 0u) != 0 ||
        ww(ops, R_H1_SURF_ADDR_HI, (uint32_t)((surf_mc >> 32) & 0xFFFFu)) != 0 ||
        ww(ops, R_H1_SURF_ADDR, (uint32_t)(surf_mc & 0xFFFFFFFFu)) != 0 ||
        ww(ops, R_H1RET_CTRL, 0x00E40000u) != 0 ||
        ww(ops, R_CUR0_1, 0u) != 0 ||
        program_dlg(ops, ht, hbe, vbs, vbe, 44u, va, pix) != 0) {
        (void)ww(ops, R_OTG1_LOCK, 0u);
        return -9;
    }

    if (ww(ops, R_DPP_TOP1, 0x00000010u) != 0 ||
        ww(ops, R_CNVC1_PIXFMT, 0x00000008u) != 0 ||
        ww(ops, R_CNVC1_FMTCTRL, 0x24000000u) != 0 ||
        ww(ops, R_CNVC1_BIAS_R, 0u) != 0 || ww(ops, R_CNVC1_BIAS_G, 0u) != 0 ||
        ww(ops, R_CNVC1_BIAS_B, 0u) != 0 ||
        ww(ops, R_CNVC1_SCALE_R, FP_SCALE_ONE) != 0 ||
        ww(ops, R_CNVC1_SCALE_G, FP_SCALE_ONE) != 0 ||
        ww(ops, R_CNVC1_SCALE_B, FP_SCALE_ONE) != 0 ||
        ww(ops, R_CNVC1_DEALPHA, 0u) != 0 || ww(ops, R_CNVC1_CSC, 0u) != 0 ||
        ww(ops, R_CNVC1_DEGAM, 0u) != 0 || ww(ops, R_CNVC1_REALPHA, 0u) != 0 ||
        ww(ops, R_CNVC_CUR1, 0u) != 0 || ww(ops, R_DSCL1_MEMPWR, 0u) != 0 ||
        ww(ops, R_DSCL1_OBUF_PWR, 0u) != 0 || ww(ops, R_DSCL1_MODE, 0u) != 0 ||
        ww(ops, R_DSCL1_TAP, 0u) != 0 || ww(ops, R_DSCL1_CTRL, 0u) != 0 ||
        ww(ops, R_DSCL1_HRATIO, 0x01000000u) != 0 || ww(ops, R_DSCL1_HINIT, 0u) != 0 ||
        ww(ops, R_DSCL1_VRATIO, 0x01000000u) != 0 || ww(ops, R_DSCL1_VINIT, 0u) != 0 ||
        ww(ops, R_DSCL1_OVLR, 0u) != 0 || ww(ops, R_DSCL1_OVTB, 0u) != 0 ||
        ww(ops, R_DSCL1_HBLK, hbs | (hbe << 16)) != 0 ||
        ww(ops, R_DSCL1_VBLK, vbs | (vbe << 16)) != 0 ||
        ww(ops, R_DSCL1_RECSTART, 0u) != 0 || ww(ops, R_DSCL1_RECSIZE, vp_dim) != 0 ||
        ww(ops, R_DSCL1_MPCSIZE, vp_dim) != 0 || ww(ops, R_DSCL1_LBMEM, 0x05051F00u) != 0 ||
        ww(ops, R_DSCL1_OBUF, 0x000000E0u) != 0 || ww(ops, R_CM1_CTRL, 0u) != 0 ||
        ww(ops, R_CM1_POSTCSC, 0u) != 0 || ww(ops, R_CM1_GAMUT, 0u) != 0 ||
        ww(ops, R_CM1_GAMCOR, 0u) != 0 || ww(ops, R_CM1_HDR, FP_SCALE_ONE) != 0) {
        (void)ww(ops, R_OTG1_LOCK, 0u);
        return -10;
    }

    if (ww(ops, R_MPCC1_PWR, 0x00000024u) != 0 ||
        ww(ops, R_MPCC1_TOP, 1u) != 0 || ww(ops, R_MPCC1_BOT, 0x0Fu) != 0 ||
        ww(ops, R_MPCC1_OPP, 1u) != 0 || ww(ops, R_MPCC1_LOCK, 1u) != 0 ||
        ww(ops, R_MPCC1_CTRL, 0xFFFF0422u) != 0 || ww(ops, R_MPCC1_SM, 0u) != 0 ||
        ww(ops, R_MPCC1_TGAIN, FP_SCALE_ONE) != 0 ||
        ww(ops, R_MPCC1_BGAIN_IN, FP_SCALE_ONE) != 0 ||
        ww(ops, R_MPCC1_BGAIN_OUT, FP_SCALE_ONE) != 0 ||
        ww(ops, R_MPCC1_CM_LOC, 0u) != 0 ||
        ww(ops, R_MPCC1_BG_R, 0u) != 0 || ww(ops, R_MPCC1_BG_G, 0u) != 0 ||
        ww(ops, R_MPCC1_BG_B, 0u) != 0 || ww(ops, R_OGAM1_CTRL, 0u) != 0 ||
        ww(ops, R_OGAM1_GAMUT, 0u) != 0 ||
        ww(ops, R_MPC_OUT1_DENORM, 0x00FFF000u) != 0 ||
        ww(ops, R_MPC_OUT1_DG, 0x00FFF000u) != 0 ||
        ww(ops, R_MPC_OUT1_DB, 0x00FFF000u) != 0 ||
        ww(ops, R_MPC_OUT1_CSC, 0u) != 0 ||
        ww(ops, R_MPC_OUT1_MUX, MPC_OUT1_CONN_MPCC1) != 0 ||
        ww(ops, S2 + 0x18AEu, 0u) != 0 || /* DPG1_CONTROL = 0 */
        ww(ops, R_H1_CNTL, HUBP1_CNTL_CLEAR_UF) != 0 ||
        ww(ops, R_H1_CNTL, HUBP1_CNTL_ACTIVE) != 0) {
        (void)ww(ops, R_OTG1_LOCK, 0u);
        return -11;
    }
    (void)ww(ops, R_OTG1_LOCK, 0u);

    /* Wait for DET1 latch */
    for (uint32_t i = 0; i < 100u; i++) {
        uint32_t d = rr(ops, R_DET1);
        if (((d >> 8) & 0x1Fu) == DET1_SEGS) break;
        ops->delay_us(1000u);
    }
    ops->delay_us(45000u);
    if ((rr(ops, R_ODM1_GLB) & 0x400u) != 0u) {
        (void)rmw(ops, R_ODM1_GLB, 0x1000u, 0x1000u);
        ops->delay_us(40000u);
    }

    /* Publish online state so StrixAMDFBExt connects and displays the desktop */
    if (publish_fn) {
        struct phx_hdmi_state_abi st;
        memset(&st, 0, sizeof(st));
        st.version = PHX_HDMI_STATE_VER;
        st.flags = PHX_HDMI_F_ONLINE | PHX_HDMI_F_HUBP_READY |
                   PHX_HDMI_F_HSYNC_POS | PHX_HDMI_F_VSYNC_POS;
        st.width = ha;
        st.height = va;
        st.refresh_mhz = 60000u;
        st.h_total = ht;
        st.v_total = vt;
        st.h_sync_off = hfp;
        st.h_sync_width = hs;
        st.v_sync_off = vfp;
        st.v_sync_width = vs;
        st.pitch_px = pitch_px;
        st.fb_bar_off = VRAM_STATIC_OFF;
        if (edid) {
            memcpy(st.edid, edid, 128u);
            st.edid_len = 128u;
        }
        int prc = publish_fn(ops->ctx, &st);
        if (prc != 0) return -12;
    }
    return 0;
}
