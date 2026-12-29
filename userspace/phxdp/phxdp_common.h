/*
 * phxdp_common.h — Modular USB-C DisplayPort Alt Mode tool for Strix Point (DCN 3.5)
 *
 * SAFETY DESIGN:
 *  - ZERO direct MMIO accesses to DP_AUX1..4 (0x542C..0x548F), which trigger hardware
 *    reset when power-gated on Strix Point.
 *  - All DP Alt Mode queries, transmitter/encoder/clock setup, and AUX transfers
 *    route strictly through DMCUB_INBOX1 (proven live on XingYao 14 / Radeon 880M).
 *  - Every subsystem is decoupled behind DpHwOps so `phxdp selftest` runs 100% offline.
 */
#ifndef PHXDP_COMMON_H
#define PHXDP_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* PhxBringup user-client ABI ('N48N') */
#define PHXN_UC_TYPE            0x4E34384Eu
#define PHXN_SEL_HELLO          0u
#define PHXN_SEL_READREGS       2u
#define PHXN_SEL_DBG_VRAM_READ  102u
#define PHXN_SEL_DBG_WRITE_REG  108u
#define PHXN_SEL_DBG_VRAM_WRITE 109u

/* Verified DCN 3.5 register addresses (from phxhdmi_common.h & dcn_3_5_0_offset.h) */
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
#define REG_HPD2_INT_STATUS     0x53E4u
#define REG_HPD3_INT_STATUS     0x53ECu
#define REG_DC_GPIO_HPD_Y       0x5DB7u

/* Verified DMUB command IDs (from amd-staging-drm-next dmub_cmd.h) */
#define DMUB_CMD_DP_AUX_ACCESS          70u
#define DMUB_CMD_VBIOS                  128u
#define DMUB_SUB_DIGX_ENCODER           0u
#define DMUB_SUB_DIG1_TRANSMITTER       1u
#define DMUB_SUB_SET_PIXEL_CLOCK        2u
#define DMUB_SUB_QUERY_DP_ALT           26u
#define DMUB_HDR_RET_STATUS             (1u << 16)

/* DMUB OUTBOX1 reply types */
#define DMUB_OUT_CMD_DP_AUX_REPLY       1u

/* AUX channel types (enum aux_channel_type) */
#define AUX_CHANNEL_LEGACY_DDC          0u
#define AUX_CHANNEL_DPIA                1u

/* DP AUX request actions */
#define DP_AUX_NATIVE_WRITE             0x80u
#define DP_AUX_NATIVE_READ              0x90u
#define DP_AUX_I2C_WRITE                0x00u
#define DP_AUX_I2C_READ                 0x10u
#define DP_AUX_I2C_MOT                  0x40u

/* AUX return codes (enum aux_return_code_type) */
#define AUX_RET_SUCCESS                 0u
#define AUX_RET_ERROR_UNKNOWN           1u
#define AUX_RET_ERROR_INVALID_REPLY     2u
#define AUX_RET_ERROR_TIMEOUT           3u
#define AUX_RET_ERROR_HPD_DISCON        4u
#define AUX_RET_ERROR_ENGINE_ACQUIRE    5u

/* ATOM encoder/transmitter constants for DisplayPort */
#define ATOM_ENC_OBJ_INTERNAL_UNIPHY    0x1Eu
#define ATOM_CONN_OBJ_DISPLAYPORT       0x13u
#define ATOM_MODE_DP                    0u
#define ATOM_ENC_CMD_STREAM_SETUP       0x0Fu
#define ATOM_TX_ACTION_DISABLE          0u
#define ATOM_TX_ACTION_ENABLE           1u
#define ATOM_TX_ACTION_ENABLE_OUTPUT    2u
#define ATOM_TX_ACTION_DISABLE_OUTPUT   3u
#define ATOM_TX_ACTION_SETUP_VSEMPH     4u
#define ATOM_CRTC_INVALID               0xFFu

/* VESA DPCD register addresses */
#define DPCD_REV                        0x00000u
#define DPCD_MAX_LINK_RATE              0x00001u
#define DPCD_MAX_LANE_COUNT             0x00002u
#define DPCD_MAX_DOWNSPREAD             0x00003u
#define DPCD_LINK_BW_SET                0x00100u
#define DPCD_LANE_COUNT_SET             0x00101u
#define DPCD_TRAINING_PATTERN_SET       0x00102u
#define DPCD_TRAINING_LANE0_SET         0x00103u
#define DPCD_LANE0_1_STATUS             0x00202u
#define DPCD_LANE2_3_STATUS             0x00203u
#define DPCD_LANE_ALIGN_STATUS_UPDATED  0x00204u
#define DPCD_ADJUST_REQUEST_LANE0_1     0x00206u
#define DPCD_ADJUST_REQUEST_LANE2_3     0x00207u
#define DPCD_SET_POWER                  0x00600u

/* DP link rate codes (270 Mbps units) */
#define DP_LINK_BW_1_62                 0x06u /* RBR  */
#define DP_LINK_BW_2_70                 0x0Au /* HBR  */
#define DP_LINK_BW_5_40                 0x14u /* HBR2 */
#define DP_LINK_BW_8_10                 0x1Eu /* HBR3 */

/* DP training patterns */
#define DP_TRAINING_PATTERN_DISABLE     0x00u
#define DP_TRAINING_PATTERN_1           0x01u /* Clock Recovery */
#define DP_TRAINING_PATTERN_2           0x02u /* Channel EQ */
#define DP_TRAINING_PATTERN_3           0x03u /* HBR2 EQ */
#define DP_TRAINING_PATTERN_4           0x07u /* HBR3 EQ */
#define DP_LINK_SCRAMBLING_DISABLE      0x20u

/* DP lane status bit masks (per nibble) */
#define DP_LANE_CR_DONE                 0x01u
#define DP_LANE_CHANNEL_EQ_DONE         0x02u
#define DP_LANE_SYMBOL_LOCKED           0x04u
#define DP_INTERLANE_ALIGN_DONE         0x01u

/* DP voltage swing / pre-emphasis helpers */
#define DP_TRAIN_MAX_SWING_REACHED      0x04u
#define DP_TRAIN_PRE_EMPHASIS_SHIFT     3u
#define DP_TRAIN_MAX_PRE_EMPH_REACHED   0x20u

typedef struct {
    const char *name;
    uint8_t phy_id;       /* 2 = UNIPHY_C, 3 = UNIPHY_D */
    uint8_t dig_idx;      /* 2 = DIG2,     3 = DIG3     */
    uint8_t pll_id;       /* 22,           23           */
    uint8_t hpd_idx;      /* 3 = HPD3,     4 = HPD4     */
    uint8_t hpd_gpio_bit; /* 16,           24           */
    uint8_t crtc_idx;     /* 1 = second pipe            */
} DpPortProfile;

typedef struct {
    uint8_t phy_id;
    uint8_t is_usb;
    uint8_t is_dp_alt_disable;
    uint8_t is_dp4;
} DpAltStatus;

typedef struct {
    uint8_t bw_code;       /* DP_LINK_BW_* */
    uint8_t lane_count;    /* 1, 2, or 4 */
    uint32_t link_kbps;    /* effective payload bandwidth in kbps */
    uint32_t symclk_10khz; /* symbol clock in 10 kHz units */
} DpLinkConfig;

typedef struct {
    uint8_t rev;
    uint8_t max_bw_code;
    uint8_t max_lanes;
    bool enhanced_frame_cap;
    bool tps3_cap;
    bool tps4_cap;
} DpSinkCaps;

typedef struct {
    char mfg[4];
    uint16_t product_id;
    char monitor_name[14];
    uint32_t pref_width;
    uint32_t pref_height;
    uint32_t pref_pixclk_khz;
} DpEdidInfo;

typedef struct DpHwOps {
    void *ctx;
    uint64_t fb_mc_base;
    uint64_t fb_size;
    int (*rreg32)(void *ctx, uint32_t addr, uint32_t *val);
    int (*wreg32)(void *ctx, uint32_t addr, uint32_t val);
    int (*vram_rd32)(void *ctx, uint64_t off, uint32_t *val);
    int (*vram_wr32)(void *ctx, uint64_t off, uint32_t val);
    void (*delay_us)(uint32_t us);
    /* Optional direct AUX hook for offline mock testing */
    int (*mock_aux)(void *ctx, uint8_t is_i2c, uint8_t action,
                    uint32_t addr, uint8_t len,
                    const uint8_t *wdata, uint8_t *rdata);
} DpHwOps;

/* Little-endian helpers */
static inline uint32_t phxdp_get_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline void phxdp_put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* Port profiles (phxdp_dmub.c) */
extern const DpPortProfile kDpPortUsbc0; /* UNIPHY_C, phy_id=2, bit 16 */
extern const DpPortProfile kDpPortUsbc1; /* UNIPHY_D, phy_id=3, bit 24 */
const DpPortProfile *phxdp_profile_by_phy(uint8_t phy_id);
const DpPortProfile *phxdp_autodetect_port(const DpHwOps *ops, uint32_t *out_hpd_y);

/* DMCUB transport (phxdp_dmub.c) */
int phxdp_dmub_check_ring(const DpHwOps *ops, uint64_t *out_ring_off,
                          uint32_t *out_size, uint32_t *out_wptr);
int phxdp_dmub_send_cmd(const DpHwOps *ops, const char *label,
                        uint8_t cmd_buf[64], uint32_t timeout_ms,
                        bool read_back_slot);
int phxdp_dmub_query_dp_alt(const DpHwOps *ops, uint8_t phy_id, DpAltStatus *out);
void phxdp_build_set_pixel_clock_dp(uint8_t cmd[64], const DpPortProfile *p,
                                    uint32_t pixclk_khz, bool power_down);
void phxdp_build_digx_encoder_dp(uint8_t cmd[64], const DpPortProfile *p,
                                 const DpLinkConfig *cfg, uint32_t pixclk_khz);
void phxdp_build_tx_control_dp(uint8_t cmd[64], const DpPortProfile *p,
                               uint8_t action, uint8_t lanes,
                               uint32_t symclk_10khz, uint8_t dp_laneset);
int phxdp_dmub_check_outbox1(const DpHwOps *ops, uint32_t *out_base,
                             uint32_t *out_size);

/* DMUB-proxied DP-AUX + DPCD + EDID (phxdp_aux.c) */
int phxdp_aux_xfer(const DpHwOps *ops, uint8_t aux_inst,
                   bool is_i2c, uint8_t action, uint32_t addr,
                   uint8_t len, const uint8_t *wdata, uint8_t *rdata);
int phxdp_dpcd_read(const DpHwOps *ops, uint8_t aux_inst,
                    uint32_t addr, uint8_t *buf, uint8_t len);
int phxdp_dpcd_write(const DpHwOps *ops, uint8_t aux_inst,
                     uint32_t addr, const uint8_t *buf, uint8_t len);
int phxdp_read_sink_caps(const DpHwOps *ops, uint8_t aux_inst, DpSinkCaps *caps);
int phxdp_read_edid_128(const DpHwOps *ops, uint8_t aux_inst, uint8_t edid[128]);
bool phxdp_parse_edid(const uint8_t edid[128], DpEdidInfo *info);

int phxdp_direct_aux_xfer(const DpHwOps *ops, uint8_t aux_inst,
                          uint8_t action, uint32_t addr,
                          uint8_t len, const uint8_t *wdata, uint8_t *rdata);
int phxdp_direct_dpcd_read(const DpHwOps *ops, uint8_t aux_inst,
                           uint32_t addr, uint8_t *buf, uint8_t len);

/* DisplayPort 1.4 Link Training engine (phxdp_lt.c) */
uint32_t phxdp_bw_code_to_symclk_10khz(uint8_t bw_code);
uint32_t phxdp_effective_link_kbps(uint8_t bw_code, uint8_t lanes);
const char *phxdp_bw_name(uint8_t bw_code);
bool phxdp_select_link_config(const DpSinkCaps *caps, const DpAltStatus *alt,
                              uint32_t required_pixclk_khz, uint8_t bpc,
                              DpLinkConfig *out);
int phxdp_link_train(const DpHwOps *ops, const DpPortProfile *port,
                     const DpSinkCaps *caps, const DpLinkConfig *cfg,
                     uint8_t out_laneset[4]);
int phxdp_enable_colorbar_1080p60(const DpHwOps *ops, const DpPortProfile *port,
                                  const DpLinkConfig *cfg);

struct phx_hdmi_state_abi {
    uint32_t version, flags, width, height, refresh_mhz, h_total, v_total;
    uint32_t h_sync_off, h_sync_width, v_sync_off, v_sync_width, pitch_px;
    uint32_t fb_bar_off, edid_len;
    uint64_t generation;
    uint8_t edid[512];
};
typedef int (*PublishStateFn)(void *ctx, const struct phx_hdmi_state_abi *in_state);
int phxdp_attach_hubp1_1080p60(const DpHwOps *ops, const DpPortProfile *port,
                               const uint8_t edid[128], uint32_t edid_len,
                               PublishStateFn publish_fn);

#endif /* PHXDP_COMMON_H */
