/* SPDX-License-Identifier: MIT */
#include "vitatbdr/vitatbdr_config.h"

static void mem_zero(void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) p[i] = 0u;
}

static char to_lower_ascii(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static bool eq_ci_slice(const char *s, size_t len, const char *lit) {
    size_t i = 0u;
    while (i < len && lit[i] != '\0') {
        if (to_lower_ascii(s[i]) != to_lower_ascii(lit[i])) return false;
        i++;
    }
    return i == len && lit[i] == '\0';
}

static bool parse_u32_slice(const char *s, size_t len, uint32_t *out) {
    if (len == 0u) return false;
    uint32_t v = 0u;
    for (size_t i = 0; i < len; ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
        uint32_t d = (uint32_t)(s[i] - '0');
        if (v > (UINT32_MAX - d) / 10u) {
            v = UINT32_MAX;
        } else {
            v = v * 10u + d;
        }
    }
    *out = v;
    return true;
}

static uint16_t clamp_u16(uint32_t v) {
    return (v > 65535u) ? 65535u : (uint16_t)v;
}

static bool parse_bool_slice(const char *s, size_t len) {
    if (eq_ci_slice(s, len, "1") || eq_ci_slice(s, len, "true") ||
        eq_ci_slice(s, len, "yes") || eq_ci_slice(s, len, "on")) {
        return true;
    }
    return false;
}

static VtbdrTriState parse_tristate_slice(const char *s, size_t len) {
    if (eq_ci_slice(s, len, "enable") || eq_ci_slice(s, len, "on") || eq_ci_slice(s, len, "1")) {
        return VTBDR_TRI_ENABLE;
    }
    if (eq_ci_slice(s, len, "disable") || eq_ci_slice(s, len, "off") || eq_ci_slice(s, len, "0")) {
        return VTBDR_TRI_DISABLE;
    }
    return VTBDR_TRI_KEEP;
}

static VtbdrFormatKind parse_fmt_slice(const char *s, size_t len) {
    if (eq_ci_slice(s, len, "rgba8"))  return VTBDR_FMT_RGBA8;
    if (eq_ci_slice(s, len, "rgb565")) return VTBDR_FMT_RGB565;
    if (eq_ci_slice(s, len, "fp16"))   return VTBDR_FMT_FP16;
    return VTBDR_FMT_ANY;
}

static VtbdrMsaaKind parse_msaa_slice(const char *s, size_t len) {
    if (eq_ci_slice(s, len, "none") || eq_ci_slice(s, len, "1x")) return VTBDR_MSAA_NONE;
    if (eq_ci_slice(s, len, "2x")) return VTBDR_MSAA_2X;
    if (eq_ci_slice(s, len, "4x")) return VTBDR_MSAA_4X;
    return VTBDR_MSAA_ANY;
}

static VtbdrHdrDowngrade parse_hdr_downgrade_slice(const char *s, size_t len) {
    if (eq_ci_slice(s, len, "rgb565") || eq_ci_slice(s, len, "u5u6u5") || eq_ci_slice(s, len, "16")) {
        return VTBDR_HDR_RGB565;
    }
    if (eq_ci_slice(s, len, "rgba8") || eq_ci_slice(s, len, "u8u8u8u8") ||
        eq_ci_slice(s, len, "32") || eq_ci_slice(s, len, "1") ||
        eq_ci_slice(s, len, "true") || eq_ci_slice(s, len, "yes") || eq_ci_slice(s, len, "on")) {
        return VTBDR_HDR_RGBA8;
    }
    return VTBDR_HDR_KEEP;
}

void vtbdr_config_defaults(VtbdrConfig *cfg) {
    if (!cfg) return;
    mem_zero(cfg, sizeof(*cfg));
    cfg->enabled = true;
}

uint16_t vtbdr_align_tile_dim(uint32_t dim) {
    if (dim <= 16u) return 16u;
    uint32_t aligned = dim & ~15u;
    if (aligned < 16u) aligned = 16u;
    if (aligned > 4096u) aligned = 4096u;
    return (uint16_t)aligned;
}

uint16_t vtbdr_scale_dim(uint16_t dim, uint8_t scale_percent) {
    if (scale_percent == 0u || scale_percent >= 100u) return dim;
    uint32_t pct = (scale_percent < 50u) ? 50u : (uint32_t)scale_percent;
    uint32_t scaled = ((uint32_t)dim * pct + 50u) / 100u;
    return vtbdr_align_tile_dim(scaled);
}

uint32_t vtbdr_config_parse_ini(VtbdrConfig *cfg, const char *text, size_t len) {
    if (!cfg || !text || len == 0u) return 0u;

    /* section: -1 = [general], 0..15 = [pass_N], -2 = unknown */
    int section = -1;
    uint32_t applied = 0u;
    size_t pos = 0u;

    while (pos < len) {
        size_t line_start = pos;
        while (pos < len && text[pos] != '\n') pos++;
        size_t line_end = pos;
        if (pos < len && text[pos] == '\n') pos++;

        /* Strip inline comments (# or ;) */
        for (size_t i = line_start; i < line_end; ++i) {
            if (text[i] == '#' || text[i] == ';') {
                line_end = i;
                break;
            }
        }
        while (line_start < line_end && is_space(text[line_start])) line_start++;
        while (line_end > line_start && is_space(text[line_end - 1u])) line_end--;
        if (line_start >= line_end) continue;

        /* Section header */
        if (text[line_start] == '[' && text[line_end - 1u] == ']') {
            const char *sname = text + line_start + 1u;
            size_t slen = (line_end - line_start) - 2u;
            if (eq_ci_slice(sname, slen, "general")) {
                section = -1;
            } else if (slen >= 6u && eq_ci_slice(sname, 5u, "pass_")) {
                uint32_t idx = 0u;
                if (parse_u32_slice(sname + 5u, slen - 5u, &idx) && idx < VTBDR_MAX_PASS_RULES) {
                    section = (int)idx;
                } else {
                    section = -2;
                }
            } else {
                section = -2;
            }
            continue;
        }

        if (section == -2) continue;

        /* Find '=' separator */
        size_t eq = line_start;
        while (eq < line_end && text[eq] != '=') eq++;
        if (eq >= line_end) continue;

        size_t k_s = line_start, k_e = eq;
        while (k_e > k_s && is_space(text[k_e - 1u])) k_e--;
        size_t v_s = eq + 1u, v_e = line_end;
        while (v_s < v_e && is_space(text[v_s])) v_s++;
        if (k_s >= k_e || v_s >= v_e) continue;

        const char *k = text + k_s;
        size_t kl = k_e - k_s;
        const char *v = text + v_s;
        size_t vl = v_e - v_s;
        uint32_t num = 0u;

        if (section == -1) {
            if (eq_ci_slice(k, kl, "enabled")) {
                cfg->enabled = parse_bool_slice(v, vl);
                applied++;
            } else if (eq_ci_slice(k, kl, "target_fps") && parse_u32_slice(v, vl, &num)) {
                cfg->target_fps = clamp_u16(num);
                applied++;
            } else if (eq_ci_slice(k, kl, "force_strip_msaa")) {
                cfg->force_strip_msaa = parse_bool_slice(v, vl);
                applied++;
            } else if (eq_ci_slice(k, kl, "halve_df32_depth_stride")) {
                cfg->halve_df32_depth_stride = parse_bool_slice(v, vl);
                applied++;
            } else if (eq_ci_slice(k, kl, "kill_redundant_depth_load")) {
                cfg->kill_redundant_depth_load = parse_bool_slice(v, vl);
                applied++;
            } else if (eq_ci_slice(k, kl, "kill_redundant_depth_store")) {
                cfg->kill_redundant_depth_store = parse_bool_slice(v, vl);
                applied++;
            } else if (eq_ci_slice(k, kl, "auto_kill_unsampled_depth_store")) {
                cfg->auto_kill_unsampled_depth_store = parse_bool_slice(v, vl);
                applied++;
            } else if (eq_ci_slice(k, kl, "downgrade_hdr_rt")) {
                cfg->downgrade_hdr_rt = parse_hdr_downgrade_slice(v, vl);
                applied++;
            } else if (eq_ci_slice(k, kl, "log_passes")) {
                cfg->log_passes = parse_bool_slice(v, vl);
                applied++;
            }
        } else {
            VtbdrPassRule *r = &cfg->rules[section];
            bool matched_key = true;
            if (eq_ci_slice(k, kl, "match_min_w") && parse_u32_slice(v, vl, &num)) {
                r->match_min_w = clamp_u16(num);
            } else if (eq_ci_slice(k, kl, "match_max_w") && parse_u32_slice(v, vl, &num)) {
                r->match_max_w = clamp_u16(num);
            } else if (eq_ci_slice(k, kl, "match_min_h") && parse_u32_slice(v, vl, &num)) {
                r->match_min_h = clamp_u16(num);
            } else if (eq_ci_slice(k, kl, "match_max_h") && parse_u32_slice(v, vl, &num)) {
                r->match_max_h = clamp_u16(num);
            } else if (eq_ci_slice(k, kl, "match_format")) {
                r->match_format = parse_fmt_slice(v, vl);
            } else if (eq_ci_slice(k, kl, "match_msaa")) {
                r->match_msaa = parse_msaa_slice(v, vl);
            } else if (eq_ci_slice(k, kl, "strip_msaa")) {
                r->strip_msaa = parse_bool_slice(v, vl);
            } else if (eq_ci_slice(k, kl, "force_load_depth")) {
                r->force_load_depth = parse_tristate_slice(v, vl);
            } else if (eq_ci_slice(k, kl, "force_store_depth")) {
                r->force_store_depth = parse_tristate_slice(v, vl);
            } else if (eq_ci_slice(k, kl, "scale_percent") && parse_u32_slice(v, vl, &num)) {
                if (num == 0u)       r->scale_percent = 0u;
                else if (num < 50u)  r->scale_percent = 50u;
                else if (num > 100u) r->scale_percent = 100u;
                else                 r->scale_percent = (uint8_t)num;
            } else if (eq_ci_slice(k, kl, "skip_pass")) {
                r->skip_pass = parse_bool_slice(v, vl);
            } else if (eq_ci_slice(k, kl, "downgrade_hdr_rt")) {
                r->downgrade_hdr_rt = parse_hdr_downgrade_slice(v, vl);
            } else {
                matched_key = false;
            }
            if (matched_key) {
                r->active = true;
                applied++;
            }
        }
    }
    return applied;
}

void vtbdr_eval_pass_ex(const VtbdrConfig *cfg, const VtbdrPassDesc *pass,
                        bool ignore_format, VtbdrPassDecision *out) {
    if (!out) return;
    mem_zero(out, sizeof(*out));
    out->rule_index = -1;
    if (pass) {
        out->scaled_width  = pass->width;
        out->scaled_height = pass->height;
    }
    if (!cfg || !pass || !cfg->enabled) return;

    /* Apply global defaults first */
    out->strip_msaa = cfg->force_strip_msaa;
    out->downgrade_hdr_rt = cfg->downgrade_hdr_rt;
    if (cfg->kill_redundant_depth_load)  out->force_load_depth  = VTBDR_TRI_DISABLE;
    if (cfg->kill_redundant_depth_store) out->force_store_depth = VTBDR_TRI_DISABLE;

    /* First matching [pass_N] rule refines or overrides global policy */
    for (uint32_t i = 0; i < VTBDR_MAX_PASS_RULES; ++i) {
        const VtbdrPassRule *r = &cfg->rules[i];
        if (!r->active) continue;
        if (pass->width < r->match_min_w) continue;
        if (r->match_max_w > 0u && pass->width > r->match_max_w) continue;
        if (pass->height < r->match_min_h) continue;
        if (r->match_max_h > 0u && pass->height > r->match_max_h) continue;
        if (!ignore_format && r->match_format != VTBDR_FMT_ANY && pass->format != r->match_format) continue;
        if (r->match_msaa != VTBDR_MSAA_ANY && pass->msaa != r->match_msaa) continue;

        out->matched    = true;
        out->rule_index = (int)i;
        if (r->strip_msaa) out->strip_msaa = true;
        if (r->force_load_depth != VTBDR_TRI_KEEP)  out->force_load_depth  = r->force_load_depth;
        if (r->force_store_depth != VTBDR_TRI_KEEP) out->force_store_depth = r->force_store_depth;
        if (r->downgrade_hdr_rt != VTBDR_HDR_KEEP)  out->downgrade_hdr_rt  = r->downgrade_hdr_rt;
        if (r->scale_percent > 0u && r->scale_percent < 100u) {
            out->scaled_width  = vtbdr_scale_dim(pass->width, r->scale_percent);
            out->scaled_height = vtbdr_scale_dim(pass->height, r->scale_percent);
        }
        out->skip_pass = r->skip_pass;
        return;
    }
}

void vtbdr_eval_pass(const VtbdrConfig *cfg, const VtbdrPassDesc *pass,
                     VtbdrPassDecision *out) {
    vtbdr_eval_pass_ex(cfg, pass, false, out);
}

bool vtbdr_config_needs_draw_hook(const VtbdrConfig *cfg) {
    if (!cfg || !cfg->enabled) return false;
    for (uint32_t i = 0; i < VTBDR_MAX_PASS_RULES; ++i) {
        if (cfg->rules[i].active && cfg->rules[i].skip_pass) return true;
    }
    return false;
}
