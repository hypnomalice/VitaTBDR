/* SPDX-License-Identifier: MIT */
#include "vitatbdr/vitatbdr_config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        return 1; \
    } \
} while (0)

int main(void) {
    VtbdrConfig cfg;
    vtbdr_config_defaults(&cfg);
    CHECK(cfg.enabled);
    CHECK(!cfg.force_strip_msaa);

    static const char kIni[] =
        "# Comment line\n"
        "[general]\n"
        "enabled = 1\n"
        "target_fps = 30 ; inline comment\n"
        "force_strip_msaa = true\n"
        "kill_redundant_depth_load = yes\n"
        "kill_redundant_depth_store = 1\n"
        "log_passes = 1\n"
        "\n"
        "[pass_0]\n"
        "match_min_w = 900\n"
        "match_max_w = 960\n"
        "match_min_h = 500\n"
        "match_max_h = 544\n"
        "match_format = rgba8\n"
        "scale_percent = 75\n"
        "force_store_depth = disable\n"
        "\n"
        "[pass_1]\n"
        "match_min_w = 512\n"
        "match_max_w = 512\n"
        "match_min_h = 512\n"
        "match_max_h = 512\n"
        "force_store_depth = enable\n"
        "\n"
        "[pass_2]\n"
        "match_format = fp16\n"
        "match_msaa = 2x\n"
        "skip_pass = 1\n";

    uint32_t n = vtbdr_config_parse_ini(&cfg, kIni, strlen(kIni));
    CHECK(n >= 18u);
    CHECK(cfg.target_fps == 30u);
    CHECK(cfg.force_strip_msaa);
    CHECK(cfg.kill_redundant_depth_load);
    CHECK(cfg.kill_redundant_depth_store);
    CHECK(cfg.log_passes);

    /* 1. Main 960x544 RGBA8 pass -> matches pass_0, 75% tile-aligned (720x400) */
    VtbdrPassDesc main_pass = { 960u, 544u, VTBDR_FMT_RGBA8, VTBDR_MSAA_2X };
    VtbdrPassDecision dec;
    vtbdr_eval_pass(&cfg, &main_pass, &dec);
    CHECK(dec.matched && dec.rule_index == 0);
    CHECK(dec.strip_msaa);
    CHECK(dec.force_load_depth == VTBDR_TRI_DISABLE);
    CHECK(dec.force_store_depth == VTBDR_TRI_DISABLE);
    CHECK(dec.scaled_width == 720u);
    CHECK((dec.scaled_height % 16u) == 0u && dec.scaled_height == 400u);
    CHECK(!dec.skip_pass);

    /* 2. 512x512 shadow pass -> matches pass_1, explicitly re-enables depth store over global kill */
    VtbdrPassDesc shadow_pass = { 512u, 512u, VTBDR_FMT_RGBA8, VTBDR_MSAA_NONE };
    vtbdr_eval_pass(&cfg, &shadow_pass, &dec);
    CHECK(dec.matched && dec.rule_index == 1);
    CHECK(dec.force_store_depth == VTBDR_TRI_ENABLE);
    CHECK(dec.scaled_width == 512u && dec.scaled_height == 512u);

    /* 3. FP16 + 2x MSAA post pass -> matches pass_2 (skip_pass) */
    VtbdrPassDesc post_pass = { 480u, 272u, VTBDR_FMT_FP16, VTBDR_MSAA_2X };
    vtbdr_eval_pass(&cfg, &post_pass, &dec);
    CHECK(dec.matched && dec.rule_index == 2);
    CHECK(dec.skip_pass);

    /* 4. Unmatched pass -> falls back to global flags cleanly */
    VtbdrPassDesc ui_pass = { 256u, 256u, VTBDR_FMT_RGB565, VTBDR_MSAA_NONE };
    vtbdr_eval_pass(&cfg, &ui_pass, &dec);
    CHECK(!dec.matched && dec.rule_index == -1);
    CHECK(dec.strip_msaa);
    CHECK(dec.scaled_width == 256u && dec.scaled_height == 256u);

    /* 5. SGX543 16px tile rounding edge cases */
    CHECK(vtbdr_align_tile_dim(1u) == 16u);
    CHECK(vtbdr_align_tile_dim(544u) == 544u);
    CHECK(vtbdr_scale_dim(960u, 40u) == 480u); /* clamped to 50% */

    /* 6. Regression: empty [pass_N] must NOT activate as wildcard; scale_percent 1..49 clamps to 50;
     *    overflowing numeric values clamp instead of wrapping to 0; ignore_format matches at RT creation. */
    VtbdrConfig cfg2;
    vtbdr_config_defaults(&cfg2);
    static const char kEdgeIni[] =
        "[pass_0]\n"
        "# empty section should stay inactive\n"
        "[pass_1]\n"
        "match_min_w = 900\n"
        "match_max_w = 999999999999999\n"
        "match_format = rgba8\n"
        "scale_percent = 25\n";
    vtbdr_config_parse_ini(&cfg2, kEdgeIni, strlen(kEdgeIni));
    CHECK(!cfg2.rules[0].active);
    CHECK(cfg2.rules[1].active);
    CHECK(cfg2.rules[1].match_max_w == 65535u);
    CHECK(cfg2.rules[1].scale_percent == 50u);

    VtbdrPassDesc rt_pass = { 960u, 544u, VTBDR_FMT_ANY, VTBDR_MSAA_NONE };
    vtbdr_eval_pass(&cfg2, &rt_pass, &dec);
    CHECK(!dec.matched); /* strict format check does not match depth-only VTBDR_FMT_ANY */
    vtbdr_eval_pass_ex(&cfg2, &rt_pass, true, &dec);
    CHECK(dec.matched && dec.rule_index == 1);
    CHECK(dec.scaled_width == 480u && dec.scaled_height == 272u);
    CHECK(!vtbdr_config_needs_draw_hook(&cfg2));
    CHECK(vtbdr_config_needs_draw_hook(&cfg));

    /* 7. Wave 2A: auto_kill_unsampled_depth_store + global & per-pass downgrade_hdr_rt */
    VtbdrConfig cfg3;
    vtbdr_config_defaults(&cfg3);
    static const char kWave2AIni[] =
        "[general]\n"
        "auto_kill_unsampled_depth_store = true\n"
        "downgrade_hdr_rt = rgba8\n"
        "[pass_0]\n"
        "match_format = fp16\n"
        "match_max_w = 480\n"
        "downgrade_hdr_rt = rgb565\n";
    CHECK(vtbdr_config_parse_ini(&cfg3, kWave2AIni, strlen(kWave2AIni)) >= 5u);
    CHECK(cfg3.auto_kill_unsampled_depth_store);
    CHECK(cfg3.downgrade_hdr_rt == VTBDR_HDR_RGBA8);
    CHECK(!vtbdr_config_needs_draw_hook(&cfg3));

    VtbdrPassDesc hdr_half = { 480u, 272u, VTBDR_FMT_FP16, VTBDR_MSAA_NONE };
    vtbdr_eval_pass(&cfg3, &hdr_half, &dec);
    CHECK(dec.matched && dec.downgrade_hdr_rt == VTBDR_HDR_RGB565);

    VtbdrPassDesc hdr_full = { 960u, 544u, VTBDR_FMT_FP16, VTBDR_MSAA_NONE };
    vtbdr_eval_pass(&cfg3, &hdr_full, &dec);
    CHECK(!dec.matched && dec.downgrade_hdr_rt == VTBDR_HDR_RGBA8);

    printf("[PASS] test_vtbdr_config (INI parser, pass rules, tile scaling, depth load/store, Wave 2A HDR & auto-depth)\n");
    return 0;
}
