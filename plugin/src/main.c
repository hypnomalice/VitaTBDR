/* SPDX-License-Identifier: MIT */
/* VitaTBDR - Generalized Data-Driven PowerVR SGX543 TBDR Optimizer (.suprx)
 *
 * Clean-room TaiHEN user plugin that applies per-TitleID INI rules from:
 *   1) ur0:/ux0:data/VitaTBDR/default.ini (optional base profile)
 *   2) ur0:/ux0:data/VitaTBDR/<TITLEID>.ini
 *
 * Optional pass discovery log: ux0:data/VitaTBDR/<TITLEID>_passes.log
 * (RAM-buffered inside sceGxmBeginScene and flushed outside scene passes).
 */

#include "vitatbdr/vitatbdr_config.h"

#include <psp2/appmgr.h>
#include <psp2/display.h>
#include <psp2/gxm.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <taihen.h>

#define VTBDR_MAX_HOOKS           10
#define VTBDR_MAX_LOG_SIGS        48
#define VTBDR_SURF_CAP            256u  /* Power-of-2 lock-free surface table */
#define VTBDR_SURF_MASK           (VTBDR_SURF_CAP - 1u)
#define VTBDR_SURF_PROBE_MAX      32u
#define VTBDR_DEPTH_CAP           64u   /* Power-of-2 lock-free depth-buffer tracker */
#define VTBDR_DEPTH_MASK          (VTBDR_DEPTH_CAP - 1u)
#define VTBDR_DEPTH_WARMUP_FRAMES 60u
#define VTBDR_LOG_BUF_BYTES       4096u

enum {
    HK_RT_MEMSIZE = 0,
    HK_CREATE_RT,
    HK_COLOR_SURF,
    HK_DEPTH_SURF,
    HK_CREATE_FP,
    HK_BEGIN_SCENE,
    HK_END_SCENE,
    HK_DRAW,
    HK_SET_FRAG_TEX,
    HK_WAIT_SETFB
};

typedef struct {
    uintptr_t key;
    uint32_t  packed; /* [12:0]=w, [25:13]=h, [27:26]=msaa, [28]=valid */
} SurfDimSlot;

typedef struct {
    uintptr_t depth_ptr;
    uint32_t  first_frame;
    uint32_t  sampled;
} DepthTrackSlot;

typedef struct {
    uint16_t w, h;
    uint8_t  fmt, msaa;
    int8_t   rule_idx;
} PassSig;

static VtbdrConfig        g_cfg;
static char               g_titleid[16];
static char               g_log_path[128];
static SceUID             g_hk_uid[VTBDR_MAX_HOOKS];
static tai_hook_ref_t     g_hk_ref[VTBDR_MAX_HOOKS];

static SceKernelLwMutexWork g_lock;
static bool                 g_lock_ready = false;

static SurfDimSlot    g_surfs[VTBDR_SURF_CAP];
static DepthTrackSlot g_depths[VTBDR_DEPTH_CAP];
static uint32_t       g_frame_count = 0u;

static PassSig  g_seen[VTBDR_MAX_LOG_SIGS];
static uint32_t g_seen_count = 0u;

static char     g_log_buf[VTBDR_LOG_BUF_BYTES];
static uint32_t g_log_len = 0u;
static bool     g_log_dirty = false;
static bool     g_log_opened = false;
static uint64_t g_last_log_flush_us = 0u;

static bool     g_skip_active_scene = false;
static bool     g_stripped_msaa_rt = false;
static uint64_t g_last_present_us = 0u;

static void lock_acquire(void) {
    if (g_lock_ready) sceKernelLockLwMutex(&g_lock, 1, NULL);
}

static void lock_release(void) {
    if (g_lock_ready) sceKernelUnlockLwMutex(&g_lock, 1);
}

static inline uint32_t hash_ptr_u32(uintptr_t p) {
    return ((uint32_t)(p >> 4) * 2654435761u);
}

static void track_surf_dim(const void *ptr, uint16_t w, uint16_t h, VtbdrMsaaKind msaa) {
    if (!ptr) return;
    uintptr_t key = (uintptr_t)ptr;
    uint32_t packed = ((uint32_t)(w & 0x1FFFu))
                    | (((uint32_t)(h & 0x1FFFu)) << 13)
                    | (((uint32_t)((uint32_t)msaa & 3u)) << 26)
                    | (1u << 28);
    uint32_t base = (hash_ptr_u32(key) >> 24) & VTBDR_SURF_MASK;

    for (uint32_t step = 0; step < VTBDR_SURF_PROBE_MAX; ++step) {
        uint32_t idx = (base + step) & VTBDR_SURF_MASK;
        uintptr_t cur = __atomic_load_n(&g_surfs[idx].key, __ATOMIC_ACQUIRE);
        if (cur == key) {
            __atomic_store_n(&g_surfs[idx].packed, packed, __ATOMIC_RELEASE);
            return;
        }
        if (cur == 0u) {
            uintptr_t expected = 0u;
            if (__atomic_compare_exchange_n(&g_surfs[idx].key, &expected, key,
                                            false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED) ||
                expected == key) {
                __atomic_store_n(&g_surfs[idx].packed, packed, __ATOMIC_RELEASE);
                return;
            }
        }
    }
    /* Pathological churn fallback: replace home bucket atomically */
    __atomic_store_n(&g_surfs[base].packed, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_surfs[base].key, key, __ATOMIC_RELEASE);
    __atomic_store_n(&g_surfs[base].packed, packed, __ATOMIC_RELEASE);
}

static bool lookup_surf_dim(const void *ptr, uint16_t *w, uint16_t *h, VtbdrMsaaKind *msaa) {
    if (!ptr) return false;
    uintptr_t key = (uintptr_t)ptr;
    uint32_t base = (hash_ptr_u32(key) >> 24) & VTBDR_SURF_MASK;

    for (uint32_t step = 0; step < VTBDR_SURF_PROBE_MAX; ++step) {
        uint32_t idx = (base + step) & VTBDR_SURF_MASK;
        uintptr_t cur = __atomic_load_n(&g_surfs[idx].key, __ATOMIC_ACQUIRE);
        if (cur == 0u) return false;
        if (cur == key) {
            uint32_t p = __atomic_load_n(&g_surfs[idx].packed, __ATOMIC_ACQUIRE);
            if ((p & (1u << 28)) == 0u) return false;
            if (w)    *w    = (uint16_t)(p & 0x1FFFu);
            if (h)    *h    = (uint16_t)((p >> 13) & 0x1FFFu);
            if (msaa) *msaa = (VtbdrMsaaKind)((p >> 26) & 3u);
            return true;
        }
    }
    return false;
}

static DepthTrackSlot *depth_track_get_or_insert(const void *depth_ptr) {
    if (!depth_ptr) return NULL;
    uintptr_t key = (uintptr_t)depth_ptr;
    uint32_t base = (hash_ptr_u32(key) >> 26) & VTBDR_DEPTH_MASK;
    uint32_t now_frame = __atomic_load_n(&g_frame_count, __ATOMIC_RELAXED);

    for (uint32_t step = 0; step < VTBDR_DEPTH_CAP; ++step) {
        uint32_t idx = (base + step) & VTBDR_DEPTH_MASK;
        uintptr_t cur = __atomic_load_n(&g_depths[idx].depth_ptr, __ATOMIC_ACQUIRE);
        if (cur == key) return &g_depths[idx];
        if (cur == 0u) {
            uintptr_t expected = 0u;
            if (__atomic_compare_exchange_n(&g_depths[idx].depth_ptr, &expected, key,
                                            false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                __atomic_store_n(&g_depths[idx].first_frame, now_frame, __ATOMIC_RELEASE);
                return &g_depths[idx];
            }
            if (expected == key) return &g_depths[idx];
        }
    }
    return NULL;
}

static void depth_track_mark_sampled(const void *tex_data_ptr) {
    if (!tex_data_ptr) return;
    uintptr_t key = (uintptr_t)tex_data_ptr;
    uint32_t base = (hash_ptr_u32(key) >> 26) & VTBDR_DEPTH_MASK;
    for (uint32_t step = 0; step < VTBDR_DEPTH_CAP; ++step) {
        uint32_t idx = (base + step) & VTBDR_DEPTH_MASK;
        uintptr_t cur = __atomic_load_n(&g_depths[idx].depth_ptr, __ATOMIC_ACQUIRE);
        if (cur == 0u) return;
        if (cur == key) {
            __atomic_store_n(&g_depths[idx].sampled, 1u, __ATOMIC_RELEASE);
            return;
        }
    }
}

static bool is_f16_hdr_color_format(SceGxmColorFormat f) {
    return f == SCE_GXM_COLOR_FORMAT_F16F16F16F16_ABGR ||
           f == SCE_GXM_COLOR_FORMAT_F16F16F16F16_ARGB ||
           f == SCE_GXM_COLOR_FORMAT_F16F16F16F16_RGBA ||
           f == SCE_GXM_COLOR_FORMAT_F16F16F16F16_BGRA;
}

static SceGxmColorFormat downgrade_hdr_format(SceGxmColorFormat orig, VtbdrHdrDowngrade mode) {
    if (mode == VTBDR_HDR_RGB565) return SCE_GXM_COLOR_FORMAT_U5U6U5_RGB;
    switch (orig) {
    case SCE_GXM_COLOR_FORMAT_F16F16F16F16_ARGB: return SCE_GXM_COLOR_FORMAT_U8U8U8U8_ARGB;
    case SCE_GXM_COLOR_FORMAT_F16F16F16F16_RGBA: return SCE_GXM_COLOR_FORMAT_U8U8U8U8_RGBA;
    case SCE_GXM_COLOR_FORMAT_F16F16F16F16_BGRA: return SCE_GXM_COLOR_FORMAT_U8U8U8U8_BGRA;
    case SCE_GXM_COLOR_FORMAT_F16F16F16F16_ABGR:
    default:                                     return SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR;
    }
}

static VtbdrMsaaKind map_msaa(SceGxmMultisampleMode m) {
    if (m == SCE_GXM_MULTISAMPLE_2X) return VTBDR_MSAA_2X;
    if (m == SCE_GXM_MULTISAMPLE_4X) return VTBDR_MSAA_4X;
    return VTBDR_MSAA_NONE;
}

static VtbdrFormatKind map_color_fmt(SceGxmColorFormat f) {
    if (f == SCE_GXM_COLOR_FORMAT_U5U6U5_RGB || f == SCE_GXM_COLOR_FORMAT_U5U6U5_BGR) {
        return VTBDR_FMT_RGB565;
    }
    if (f == SCE_GXM_COLOR_FORMAT_F16F16F16F16_ABGR || f == SCE_GXM_COLOR_FORMAT_F16F16_GR ||
        f == SCE_GXM_COLOR_FORMAT_F16_R) {
        return VTBDR_FMT_FP16;
    }
    return VTBDR_FMT_RGBA8;
}

/* Safe MSAA stripping gate: in SceGxm, RT + colorSurface + FragmentProgram MSAA must match.
 * Because sceGxmColorSurfaceInit only reports MSAA_DOWNSCALE (not 2x vs 4x) and
 * sceGxmShaderPatcherCreateFragmentProgram does not know pass dimensions/format,
 * only strip MSAA when global force_strip_msaa is active OR an unconditional
 * strip_msaa rule applies across all dimensions, formats, and MSAA modes. */
static bool should_strip_msaa_for_mode(VtbdrMsaaKind msaa) {
    if (!g_cfg.enabled || msaa == VTBDR_MSAA_NONE) return false;
    if (g_cfg.force_strip_msaa) return true;
    for (uint32_t i = 0; i < VTBDR_MAX_PASS_RULES; ++i) {
        const VtbdrPassRule *r = &g_cfg.rules[i];
        if (!r->active || !r->strip_msaa) continue;
        if (r->match_min_w == 0u && r->match_max_w == 0u &&
            r->match_min_h == 0u && r->match_max_h == 0u &&
            r->match_format == VTBDR_FMT_ANY &&
            r->match_msaa == VTBDR_MSAA_ANY) {
            return true;
        }
    }
    return false;
}

/* Compute render-target / color-surface scaled dimensions identically across
 * hk_rt_memsize, hk_create_rt, and hk_color_surf so RT and colorSurface never mismatch. */
static void eval_rt_surface_scale(uint16_t width, uint16_t height, VtbdrMsaaKind msaa,
                                  uint16_t *out_w, uint16_t *out_h) {
    *out_w = width;
    *out_h = height;
    if (!g_cfg.enabled) return;

    VtbdrPassDesc pd = { width, height, VTBDR_FMT_ANY, msaa };
    VtbdrPassDecision dec;
    vtbdr_eval_pass_ex(&g_cfg, &pd, true, &dec);
    if (!dec.matched || (dec.scaled_width == width && dec.scaled_height == height)) return;

    /* Guard against conflicting scale_percent across different format-constrained rules at same dims */
    for (uint32_t i = 0; i < VTBDR_MAX_PASS_RULES; ++i) {
        const VtbdrPassRule *r = &g_cfg.rules[i];
        if (!r->active) continue;
        if (width < r->match_min_w || (r->match_max_w > 0u && width > r->match_max_w)) continue;
        if (height < r->match_min_h || (r->match_max_h > 0u && height > r->match_max_h)) continue;
        if (r->match_msaa != VTBDR_MSAA_ANY && msaa != r->match_msaa) continue;
        uint16_t rw = (r->scale_percent > 0u && r->scale_percent < 100u)
                      ? vtbdr_scale_dim(width, r->scale_percent) : width;
        uint16_t rh = (r->scale_percent > 0u && r->scale_percent < 100u)
                      ? vtbdr_scale_dim(height, r->scale_percent) : height;
        if (rw != dec.scaled_width || rh != dec.scaled_height) {
            return;
        }
    }

    *out_w = dec.scaled_width;
    *out_h = dec.scaled_height;
}

static void log_append_ram_locked(const char *s, int len) {
    if (!g_cfg.log_passes || len <= 0) return;
    uint32_t n = (uint32_t)len;
    if (g_log_len + n > VTBDR_LOG_BUF_BYTES) {
        if (g_log_len >= VTBDR_LOG_BUF_BYTES) return;
        n = VTBDR_LOG_BUF_BYTES - g_log_len;
    }
    sceClibMemcpy(g_log_buf + g_log_len, s, n);
    g_log_len += n;
    g_log_dirty = true;
}

static void log_flush_to_disk(bool force) {
    if (!g_cfg.log_passes) return;
    uint64_t now = sceKernelGetProcessTimeWide();
    if (!force && (!g_log_dirty || (now - g_last_log_flush_us) < 2000000ull)) {
        return;
    }

    char snap[VTBDR_LOG_BUF_BYTES];
    uint32_t snap_len = 0u;
    int trunc = 0;

    lock_acquire();
    if (g_log_dirty && g_log_len > 0u) {
        snap_len = g_log_len;
        sceClibMemcpy(snap, g_log_buf, snap_len);
        g_log_len = 0u;
        g_log_dirty = false;
        trunc = g_log_opened ? 0 : 1;
        g_log_opened = true;
        g_last_log_flush_us = now;
    }
    lock_release();

    if (snap_len == 0u) return;
    int flags = SCE_O_WRONLY | SCE_O_CREAT | (trunc ? SCE_O_TRUNC : SCE_O_APPEND);
    SceUID fd = sceIoOpen(g_log_path, flags, 0777);
    if (fd >= 0) {
        uint32_t off = 0u;
        while (off < snap_len) {
            int w = sceIoWrite(fd, snap + off, snap_len - off);
            if (w <= 0) break;
            off += (uint32_t)w;
        }
        sceIoClose(fd);
    }
}

static void record_pass_sig(const VtbdrPassDesc *desc, const VtbdrPassDecision *dec) {
    if (!g_cfg.log_passes) return;
    lock_acquire();
    if (g_seen_count >= VTBDR_MAX_LOG_SIGS) {
        lock_release();
        return;
    }
    for (uint32_t i = 0; i < g_seen_count; ++i) {
        if (g_seen[i].w == desc->width && g_seen[i].h == desc->height &&
            g_seen[i].fmt == (uint8_t)desc->format && g_seen[i].msaa == (uint8_t)desc->msaa) {
            lock_release();
            return;
        }
    }
    g_seen[g_seen_count].w        = desc->width;
    g_seen[g_seen_count].h        = desc->height;
    g_seen[g_seen_count].fmt      = (uint8_t)desc->format;
    g_seen[g_seen_count].msaa     = (uint8_t)desc->msaa;
    g_seen[g_seen_count].rule_idx = (int8_t)dec->rule_index;
    g_seen_count++;

    char line[192];
    int n = sceClibSnprintf(line, sizeof(line),
        "PASS w=%u h=%u fmt=%u msaa=%u -> rule=%d strip_msaa=%d dload=%d dstore=%d skip=%d\n",
        (unsigned)desc->width, (unsigned)desc->height,
        (unsigned)desc->format, (unsigned)desc->msaa,
        dec->rule_index, dec->strip_msaa ? 1 : 0,
        (int)dec->force_load_depth, (int)dec->force_store_depth,
        dec->skip_pass ? 1 : 0);
    log_append_ram_locked(line, n);
    lock_release();
}

static void load_ini_path(const char *path) {
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return;
    char buf[4096];
    size_t total = 0u;
    while (total < sizeof(buf) - 1u) {
        int n = sceIoRead(fd, buf + total, (SceSize)(sizeof(buf) - 1u - total));
        if (n <= 0) break;
        total += (size_t)n;
    }
    sceIoClose(fd);
    if (total > 0u) {
        buf[total] = '\0';
        vtbdr_config_parse_ini(&g_cfg, buf, total);
    }
}

/* --- SceGxm & SceDisplay Hooks --- */

static int hk_rt_memsize(const SceGxmRenderTargetParams *params, uint32_t *hostMemSize) {
    if (g_cfg.enabled && params) {
        VtbdrMsaaKind mk = map_msaa(params->multisampleMode);
        bool strip = should_strip_msaa_for_mode(mk);
        uint16_t sw = (uint16_t)params->width;
        uint16_t sh = (uint16_t)params->height;
        eval_rt_surface_scale(sw, sh, mk, &sw, &sh);
        if (strip || sw != params->width || sh != params->height) {
            SceGxmRenderTargetParams mod = *params;
            if (strip) mod.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
            mod.width  = sw;
            mod.height = sh;
            return TAI_CONTINUE(int, g_hk_ref[HK_RT_MEMSIZE], &mod, hostMemSize);
        }
    }
    return TAI_CONTINUE(int, g_hk_ref[HK_RT_MEMSIZE], params, hostMemSize);
}

static int hk_create_rt(const SceGxmRenderTargetParams *params, SceGxmRenderTarget **rt) {
    int r;
    uint16_t eff_w = params ? (uint16_t)params->width : 0u;
    uint16_t eff_h = params ? (uint16_t)params->height : 0u;
    VtbdrMsaaKind eff_msaa = params ? map_msaa(params->multisampleMode) : VTBDR_MSAA_NONE;

    if (g_cfg.enabled && params) {
        VtbdrMsaaKind mk = eff_msaa;
        bool strip = should_strip_msaa_for_mode(mk);
        uint16_t sw = eff_w, sh = eff_h;
        eval_rt_surface_scale(sw, sh, mk, &sw, &sh);
        if (strip || sw != eff_w || sh != eff_h) {
            SceGxmRenderTargetParams mod = *params;
            if (strip) {
                mod.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
                eff_msaa = VTBDR_MSAA_NONE;
                g_stripped_msaa_rt = true;
            }
            mod.width  = sw;
            mod.height = sh;
            eff_w = sw;
            eff_h = sh;
            r = TAI_CONTINUE(int, g_hk_ref[HK_CREATE_RT], &mod, rt);
            if (r == 0 && rt && *rt) track_surf_dim(*rt, eff_w, eff_h, eff_msaa);
            return r;
        }
    }
    r = TAI_CONTINUE(int, g_hk_ref[HK_CREATE_RT], params, rt);
    if (r == 0 && rt && *rt) track_surf_dim(*rt, eff_w, eff_h, eff_msaa);
    return r;
}

static int hk_color_surf(SceGxmColorSurface *surface, SceGxmColorFormat colorFormat,
                         SceGxmColorSurfaceType surfaceType,
                         SceGxmColorSurfaceScaleMode scaleMode,
                         SceGxmOutputRegisterSize outputRegisterSize,
                         uint32_t width, uint32_t height, uint32_t strideInPixels, void *data) {
    VtbdrMsaaKind orig_mk = (scaleMode == SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE)
                            ? VTBDR_MSAA_2X : VTBDR_MSAA_NONE;
    VtbdrMsaaKind eff_mk = orig_mk;
    if (g_cfg.enabled) {
        if (is_f16_hdr_color_format(colorFormat)) {
            VtbdrPassDesc hpd = { (uint16_t)width, (uint16_t)height, VTBDR_FMT_FP16, orig_mk };
            VtbdrPassDecision hdec;
            vtbdr_eval_pass(&g_cfg, &hpd, &hdec);
            if (hdec.downgrade_hdr_rt != VTBDR_HDR_KEEP) {
                colorFormat = downgrade_hdr_format(colorFormat, hdec.downgrade_hdr_rt);
                if (g_cfg.downgrade_hdr_rt != VTBDR_HDR_KEEP) {
                    outputRegisterSize = SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT;
                }
            }
        }
        uint16_t sw = (uint16_t)width;
        uint16_t sh = (uint16_t)height;
        eval_rt_surface_scale(sw, sh, orig_mk, &sw, &sh);
        if (sw != width || sh != height) {
            width  = sw;
            height = sh;
        }
        if (scaleMode == SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE &&
            should_strip_msaa_for_mode(orig_mk)) {
            scaleMode = SCE_GXM_COLOR_SURFACE_SCALE_NONE;
            eff_mk = VTBDR_MSAA_NONE;
        }
    }
    int r = TAI_CONTINUE(int, g_hk_ref[HK_COLOR_SURF], surface, colorFormat, surfaceType,
                         scaleMode, outputRegisterSize, width, height, strideInPixels, data);
    if (r == 0 && surface) track_surf_dim(surface, (uint16_t)width, (uint16_t)height, eff_mk);
    return r;
}

static int hk_depth_surf(SceGxmDepthStencilSurface *surface, SceGxmDepthStencilFormat fmt,
                         SceGxmDepthStencilSurfaceType surfaceType, uint32_t strideInSamples,
                         void *depthData, void *stencilData) {
    /* Only halve DF32 depth stride when an MSAA 2x/4x render target was actually stripped
     * on a tiled depth surface; never halve non-MSAA 1024px shadow maps! */
    if (g_cfg.enabled && g_cfg.halve_df32_depth_stride && g_stripped_msaa_rt &&
        surfaceType == SCE_GXM_DEPTH_STENCIL_SURFACE_TILED &&
        (fmt == SCE_GXM_DEPTH_STENCIL_FORMAT_DF32 || fmt == SCE_GXM_DEPTH_STENCIL_FORMAT_DF32M) &&
        strideInSamples >= 1024u && ((strideInSamples >> 1) % SCE_GXM_TILE_SIZEX) == 0u) {
        strideInSamples >>= 1;
    }
    int r = TAI_CONTINUE(int, g_hk_ref[HK_DEPTH_SURF], surface, fmt, surfaceType,
                         strideInSamples, depthData, stencilData);
    if (r == 0 && surface && g_cfg.enabled) {
        if (g_cfg.auto_kill_unsampled_depth_store && depthData) {
            depth_track_get_or_insert(depthData);
        }
        if (g_cfg.kill_redundant_depth_load) {
            sceGxmDepthStencilSurfaceSetForceLoadMode(surface, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_DISABLED);
        }
        if (g_cfg.kill_redundant_depth_store) {
            sceGxmDepthStencilSurfaceSetForceStoreMode(surface, SCE_GXM_DEPTH_STENCIL_FORCE_STORE_DISABLED);
        }
    }
    return r;
}

static int hk_create_fp(SceGxmShaderPatcher *patcher, SceGxmShaderPatcherId programId,
                        SceGxmOutputRegisterFormat outputFormat, SceGxmMultisampleMode msaa,
                        const SceGxmBlendInfo *blendInfo, const SceGxmProgram *vertexProgram,
                        SceGxmFragmentProgram **fragmentProgram) {
    if (g_cfg.enabled) {
        if (msaa != SCE_GXM_MULTISAMPLE_NONE && should_strip_msaa_for_mode(map_msaa(msaa))) {
            msaa = SCE_GXM_MULTISAMPLE_NONE;
        }
        if (g_cfg.downgrade_hdr_rt != VTBDR_HDR_KEEP &&
            outputFormat == SCE_GXM_OUTPUT_REGISTER_FORMAT_HALF4) {
            outputFormat = SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4;
        }
    }
    return TAI_CONTINUE(int, g_hk_ref[HK_CREATE_FP], patcher, programId, outputFormat,
                        msaa, blendInfo, vertexProgram, fragmentProgram);
}

static int hk_begin_scene(SceGxmContext *ctx, uint32_t flags,
                          const SceGxmRenderTarget *rt,
                          const SceGxmValidRegion *validRegion,
                          SceGxmSyncObject *vertexSyncObject,
                          SceGxmSyncObject *fragmentSyncObject,
                          const SceGxmColorSurface *colorSurface,
                          const SceGxmDepthStencilSurface *depthStencil) {
    g_skip_active_scene = false;
    SceGxmDepthStencilSurface ds_local;
    const SceGxmDepthStencilSurface *ds_arg = depthStencil;

    if (g_cfg.enabled && (colorSurface || depthStencil)) {
        VtbdrPassDesc pd;
        pd.width  = 960u;
        pd.height = 544u;
        pd.format = VTBDR_FMT_ANY;
        pd.msaa   = VTBDR_MSAA_NONE;

        if (colorSurface) {
            if (!lookup_surf_dim(colorSurface, &pd.width, &pd.height, &pd.msaa)) {
                lookup_surf_dim(rt, &pd.width, &pd.height, &pd.msaa);
            }
            pd.format = map_color_fmt(sceGxmColorSurfaceGetFormat(colorSurface));
            if (sceGxmColorSurfaceGetScaleMode(colorSurface) == SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE) {
                pd.msaa = VTBDR_MSAA_2X;
            }
        } else {
            /* Depth-only pass (e.g. shadow map): look up dimensions & MSAA from render target */
            lookup_surf_dim(rt, &pd.width, &pd.height, &pd.msaa);
        }

        VtbdrPassDecision dec;
        vtbdr_eval_pass(&g_cfg, &pd, &dec);
        record_pass_sig(&pd, &dec);

        VtbdrTriState eff_store = dec.force_store_depth;
        if (depthStencil && g_cfg.auto_kill_unsampled_depth_store &&
            eff_store == VTBDR_TRI_KEEP && depthStencil->depthData) {
            DepthTrackSlot *ds = depth_track_get_or_insert(depthStencil->depthData);
            if (ds) {
                uint32_t sampled = __atomic_load_n(&ds->sampled, __ATOMIC_ACQUIRE);
                uint32_t first_f = __atomic_load_n(&ds->first_frame, __ATOMIC_ACQUIRE);
                uint32_t cur_f   = __atomic_load_n(&g_frame_count, __ATOMIC_RELAXED);
                if (!sampled && (cur_f - first_f) >= VTBDR_DEPTH_WARMUP_FRAMES &&
                    sceGxmDepthStencilSurfaceGetForceStoreMode(depthStencil) == SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED) {
                    eff_store = VTBDR_TRI_DISABLE;
                }
            }
        }

        /* Never mutate caller's const SceGxmDepthStencilSurface in place; modify a stack copy */
        if (depthStencil && (dec.force_load_depth != VTBDR_TRI_KEEP ||
                             eff_store != VTBDR_TRI_KEEP)) {
            ds_local = *depthStencil;
            if (dec.force_load_depth == VTBDR_TRI_DISABLE) {
                sceGxmDepthStencilSurfaceSetForceLoadMode(&ds_local, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_DISABLED);
            } else if (dec.force_load_depth == VTBDR_TRI_ENABLE) {
                sceGxmDepthStencilSurfaceSetForceLoadMode(&ds_local, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED);
            }
            if (eff_store == VTBDR_TRI_DISABLE) {
                sceGxmDepthStencilSurfaceSetForceStoreMode(&ds_local, SCE_GXM_DEPTH_STENCIL_FORCE_STORE_DISABLED);
            } else if (eff_store == VTBDR_TRI_ENABLE) {
                sceGxmDepthStencilSurfaceSetForceStoreMode(&ds_local, SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED);
            }
            ds_arg = &ds_local;
        }
        g_skip_active_scene = dec.skip_pass;
    }
    return TAI_CONTINUE(int, g_hk_ref[HK_BEGIN_SCENE], ctx, flags, rt, validRegion,
                        vertexSyncObject, fragmentSyncObject, colorSurface, ds_arg);
}

static int hk_set_frag_tex(SceGxmContext *ctx, unsigned int texIndex, const SceGxmTexture *texture) {
    if (texture) {
        void *data = sceGxmTextureGetData(texture);
        if (data) depth_track_mark_sampled(data);
    }
    return TAI_CONTINUE(int, g_hk_ref[HK_SET_FRAG_TEX], ctx, texIndex, texture);
}

static int hk_draw(SceGxmContext *ctx, SceGxmPrimitiveType primType, SceGxmIndexFormat indexType,
                   const void *indexData, uint32_t indexCount) {
    if (g_skip_active_scene) return 0;
    return TAI_CONTINUE(int, g_hk_ref[HK_DRAW], ctx, primType, indexType, indexData, indexCount);
}

static int hk_end_scene(SceGxmContext *ctx, const SceGxmNotification *vNotify,
                        const SceGxmNotification *fNotify) {
    g_skip_active_scene = false;
    return TAI_CONTINUE(int, g_hk_ref[HK_END_SCENE], ctx, vNotify, fNotify);
}

static int hk_wait_setfb(void) {
    int r = TAI_CONTINUE(int, g_hk_ref[HK_WAIT_SETFB]);
    __atomic_fetch_add(&g_frame_count, 1u, __ATOMIC_RELAXED);
    if (g_cfg.enabled) {
        if (g_cfg.target_fps > 0u && g_cfg.target_fps < 60u) {
            uint64_t target_us = 1000000ull / (uint64_t)g_cfg.target_fps;
            uint64_t thresh_us = (target_us > 2000ull) ? (target_us - 2000ull) : target_us;
            uint64_t now = sceKernelGetProcessTimeWide();
            if (g_last_present_us != 0u && (now - g_last_present_us) < thresh_us) {
                r = TAI_CONTINUE(int, g_hk_ref[HK_WAIT_SETFB]);
                now = sceKernelGetProcessTimeWide();
            }
            g_last_present_us = now;
        }
        log_flush_to_disk(false);
    }
    return r;
}

static void add_hk(int slot, uint32_t nid, const void *fn) {
    g_hk_uid[slot] = taiHookFunctionImport(&g_hk_ref[slot], TAI_MAIN_MODULE, TAI_ANY_LIBRARY, nid, fn);
}

void _start() __attribute__((weak, alias("module_start")));

int module_start(SceSize argc, const void *args) {
    (void)argc; (void)args;
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/VitaTBDR", 0777);

    if (sceKernelCreateLwMutex(&g_lock, "vtbdr_lock", 0, 0, NULL) >= 0) {
        g_lock_ready = true;
    }

    sceClibMemset(g_titleid, 0, sizeof(g_titleid));
    if (sceAppMgrAppParamGetString(0, 12, g_titleid, sizeof(g_titleid)) < 0 || !g_titleid[0]) {
        sceClibSnprintf(g_titleid, sizeof(g_titleid), "DEFAULT");
    }

    vtbdr_config_defaults(&g_cfg);
    load_ini_path("ur0:data/VitaTBDR/default.ini");
    load_ini_path("ux0:data/VitaTBDR/default.ini");

    char path[128];
    sceClibSnprintf(path, sizeof(path), "ur0:data/VitaTBDR/%s.ini", g_titleid);
    load_ini_path(path);
    sceClibSnprintf(path, sizeof(path), "ux0:data/VitaTBDR/%s.ini", g_titleid);
    load_ini_path(path);

    sceClibSnprintf(g_log_path, sizeof(g_log_path), "ux0:data/VitaTBDR/%s_passes.log", g_titleid);
    if (g_cfg.log_passes) {
        char hdr[192];
        int n = sceClibSnprintf(hdr, sizeof(hdr),
            "VITATBDR v1.0.0 title=%s enabled=%d fps=%u strip_msaa=%d kill_dload=%d kill_dstore=%d\n",
            g_titleid, g_cfg.enabled ? 1 : 0, (unsigned)g_cfg.target_fps,
            g_cfg.force_strip_msaa ? 1 : 0,
            g_cfg.kill_redundant_depth_load ? 1 : 0,
            g_cfg.kill_redundant_depth_store ? 1 : 0);
        lock_acquire();
        log_append_ram_locked(hdr, n);
        lock_release();
        log_flush_to_disk(true);
    }

    for (int i = 0; i < VTBDR_MAX_HOOKS; ++i) g_hk_uid[i] = -1;
    add_hk(HK_RT_MEMSIZE,  0xb291c959, hk_rt_memsize);
    add_hk(HK_CREATE_RT,   0x207af96b, hk_create_rt);
    add_hk(HK_COLOR_SURF,  0xed0f6e25, hk_color_surf);
    add_hk(HK_DEPTH_SURF,  0xca9d41d1, hk_depth_surf);
    add_hk(HK_CREATE_FP,   0x4ed2e49d, hk_create_fp);
    add_hk(HK_BEGIN_SCENE, 0x8734ff4e, hk_begin_scene);
    add_hk(HK_END_SCENE,   0xfe300e2f, hk_end_scene);
    if (vtbdr_config_needs_draw_hook(&g_cfg)) {
        add_hk(HK_DRAW,    0xbc059afc, hk_draw);
    }
    if (g_cfg.enabled && g_cfg.auto_kill_unsampled_depth_store) {
        add_hk(HK_SET_FRAG_TEX, 0x29c34df5, hk_set_frag_tex);
    }
    add_hk(HK_WAIT_SETFB,  0x814c90af, hk_wait_setfb);
    return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize argc, const void *args) {
    (void)argc; (void)args;
    for (int i = 0; i < VTBDR_MAX_HOOKS; ++i) {
        if (g_hk_uid[i] >= 0) {
            taiHookRelease(g_hk_uid[i], g_hk_ref[i]);
            g_hk_uid[i] = -1;
        }
    }
    log_flush_to_disk(true);
    if (g_lock_ready) {
        sceKernelDeleteLwMutex(&g_lock);
        g_lock_ready = false;
    }
    return SCE_KERNEL_STOP_SUCCESS;
}
