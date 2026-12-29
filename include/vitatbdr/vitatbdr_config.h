/* SPDX-License-Identifier: MIT */
#ifndef VITATBDR_CONFIG_H
#define VITATBDR_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VITATBDR_VERSION_MAJOR 1
#define VITATBDR_VERSION_MINOR 0
#define VITATBDR_VERSION_PATCH 0

#define VTBDR_MAX_PASS_RULES 16u

typedef enum {
    VTBDR_TRI_KEEP    = 0,
    VTBDR_TRI_ENABLE  = 1,
    VTBDR_TRI_DISABLE = 2
} VtbdrTriState;

typedef enum {
    VTBDR_FMT_ANY    = 0,
    VTBDR_FMT_RGBA8  = 1,
    VTBDR_FMT_RGB565 = 2,
    VTBDR_FMT_FP16   = 3
} VtbdrFormatKind;

typedef enum {
    VTBDR_MSAA_ANY  = 0,
    VTBDR_MSAA_NONE = 1,
    VTBDR_MSAA_2X   = 2,
    VTBDR_MSAA_4X   = 3
} VtbdrMsaaKind;

typedef enum {
    VTBDR_HDR_KEEP   = 0,
    VTBDR_HDR_RGBA8  = 1, /* Downgrade F16F16F16F16 -> U8U8U8U8_ABGR (32-bit) */
    VTBDR_HDR_RGB565 = 2  /* Downgrade F16F16F16F16 -> U5U6U5_RGB (16-bit) */
} VtbdrHdrDowngrade;

typedef struct {
    bool              active;
    uint16_t          match_min_w;
    uint16_t          match_max_w;   /* 0 = unbounded */
    uint16_t          match_min_h;
    uint16_t          match_max_h;   /* 0 = unbounded */
    VtbdrFormatKind   match_format;
    VtbdrMsaaKind     match_msaa;

    bool              strip_msaa;
    VtbdrTriState     force_load_depth;
    VtbdrTriState     force_store_depth;
    uint8_t           scale_percent; /* 0 or 100 = unscaled; 50..99 = downscale */
    bool              skip_pass;
    VtbdrHdrDowngrade downgrade_hdr_rt;
} VtbdrPassRule;

typedef struct {
    bool              enabled;
    uint16_t          target_fps;                /* 0 = untouched, 30 = double-vblank pace, 60 = native */
    bool              force_strip_msaa;          /* Global MSAA -> NONE */
    bool              halve_df32_depth_stride;   /* Halve redundant full-stride DF32 depth */
    bool              kill_redundant_depth_load; /* Disable FORCE_LOAD_ENABLED on depth */
    bool              kill_redundant_depth_store;/* Disable FORCE_STORE_ENABLED on depth */
    bool              auto_kill_unsampled_depth_store; /* Auto-disable depth store if never sampled as texture */
    VtbdrHdrDowngrade downgrade_hdr_rt;          /* Global F16F16F16F16 RT downgrade policy */
    bool              log_passes;                /* Emit unique pass table to <TITLEID>_passes.log */
    VtbdrPassRule     rules[VTBDR_MAX_PASS_RULES];
} VtbdrConfig;

typedef struct {
    uint16_t        width;
    uint16_t        height;
    VtbdrFormatKind format;
    VtbdrMsaaKind   msaa;
} VtbdrPassDesc;

typedef struct {
    bool              matched;
    int               rule_index;         /* -1 if only global overrides applied */
    bool              strip_msaa;
    VtbdrTriState     force_load_depth;
    VtbdrTriState     force_store_depth;
    uint16_t          scaled_width;
    uint16_t          scaled_height;
    bool              skip_pass;
    VtbdrHdrDowngrade downgrade_hdr_rt;
} VtbdrPassDecision;

/** Populate `cfg` with safe pass-through defaults (enabled=true, no destructive overrides). */
void vtbdr_config_defaults(VtbdrConfig *cfg);

/**
 * Parse a VitaTBDR INI buffer in-place (freestanding, zero heap allocations).
 * Safe to call sequentially (e.g. default.ini then <TITLEID>.ini) to layer overrides.
 * Returns number of recognized key=value assignments applied.
 */
uint32_t vtbdr_config_parse_ini(VtbdrConfig *cfg, const char *text, size_t len);

/** Round dimension `dim` down to an SGX543 16-pixel tile boundary (minimum 16). */
uint16_t vtbdr_align_tile_dim(uint32_t dim);

/** Apply percentage scale (clamped to [50, 100]) and align to SGX543 16-pixel tiles. */
uint16_t vtbdr_scale_dim(uint16_t dim, uint8_t scale_percent);

/** Evaluate global + first matching `[pass_N]` rule for a render target / scene pass. */
void vtbdr_eval_pass(const VtbdrConfig *cfg, const VtbdrPassDesc *pass,
                     VtbdrPassDecision *out);

/**
 * Evaluate global + first matching `[pass_N]` rule when format may be unknown at
 * render-target creation time (`ignore_format = true` allows format-constrained rules
 * to match so RT dimensions stay in sync with color surface creation).
 */
void vtbdr_eval_pass_ex(const VtbdrConfig *cfg, const VtbdrPassDesc *pass,
                        bool ignore_format, VtbdrPassDecision *out);

/** Return true iff `cfg` is enabled and at least one active rule sets `skip_pass = true`. */
bool vtbdr_config_needs_draw_hook(const VtbdrConfig *cfg);

#ifdef __cplusplus
}
#endif

#endif /* VITATBDR_CONFIG_H */
