/* SPDX-License-Identifier: MIT */
/* VitaTBDR - Generalized Data-Driven PowerVR SGX543 TBDR Optimizer (.suprx)
 *
 * Clean-room TaiHEN user plugin that applies per-TitleID INI rules from:
 *   1) ux0:data/VitaTBDR/default.ini (optional base profile)
 *   2) ux0:data/VitaTBDR/<TITLEID>.ini (or ur0:data/VitaTBDR/<TITLEID>.ini)
 *
 * Optional pass discovery log: ux0:data/VitaTBDR/<TITLEID>_passes.log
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
#include <taihen.h>

#define VTBDR_MAX_HOOKS    10
#define VTBDR_MAX_LOG_SIGS 48
#define VTBDR_MAX_SURFS    64

enum {
    HK_RT_MEMSIZE = 0,
    HK_CREATE_RT,
    HK_COLOR_SURF,
    HK_DEPTH_SURF,
    HK_CREATE_FP,
    HK_BEGIN_SCENE,
    HK_END_SCENE,
    HK_DRAW,
    HK_DISP_Q,
    HK_WAIT_SETFB
};

typedef struct {
    const void *ptr;
    uint16_t    w, h;
} SurfDimRec;

typedef struct {
    uint16_t w, h;
    uint8_t  fmt, msaa;
    int8_t   rule_idx;
} PassSig;

static VtbdrConfig    g_cfg;
static char           g_titleid[16];
static char           g_log_path[128];
static SceUID         g_hk_uid[VTBDR_MAX_HOOKS];
static tai_hook_ref_t g_hk_ref[VTBDR_MAX_HOOKS];

static SurfDimRec g_surfs[VTBDR_MAX_SURFS];
static uint32_t   g_surf_next = 0u;

static PassSig  g_seen[VTBDR_MAX_LOG_SIGS];
static uint32_t g_seen_count = 0u;
static bool     g_skip_active_scene = false;

static void track_surf_dim(const void *ptr, uint16_t w, uint16_t h) {
    if (!ptr) return;
    for (uint32_t i = 0; i < VTBDR_MAX_SURFS; ++i) {
        if (g_surfs[i].ptr == ptr) {
            g_surfs[i].w = w;
            g_surfs[i].h = h;
            return;
        }
    }
    uint32_t slot = g_surf_next++ % VTBDR_MAX_SURFS;
    g_surfs[slot].ptr = ptr;
    g_surfs[slot].w   = w;
    g_surfs[slot].h   = h;
}

static bool lookup_surf_dim(const void *ptr, uint16_t *w, uint16_t *h) {
    if (!ptr) return false;
    for (uint32_t i = 0; i < VTBDR_MAX_SURFS; ++i) {
        if (g_surfs[i].ptr == ptr) {
            *w = g_surfs[i].w;
            *h = g_surfs[i].h;
            return true;
        }
    }
    return false;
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

static void log_line(const char *s, int len, int trunc) {
    if (!g_cfg.log_passes || len <= 0) return;
    int flags = SCE_O_WRONLY | SCE_O_CREAT | (trunc ? SCE_O_TRUNC : SCE_O_APPEND);
    SceUID fd = sceIoOpen(g_log_path, flags, 0777);
    if (fd >= 0) {
        sceIoWrite(fd, s, (SceSize)len);
        sceIoClose(fd);
    }
}

static void record_pass_sig(const VtbdrPassDesc *desc, const VtbdrPassDecision *dec) {
    if (!g_cfg.log_passes || g_seen_count >= VTBDR_MAX_LOG_SIGS) return;
    for (uint32_t i = 0; i < g_seen_count; ++i) {
        if (g_seen[i].w == desc->width && g_seen[i].h == desc->height &&
            g_seen[i].fmt == (uint8_t)desc->format && g_seen[i].msaa == (uint8_t)desc->msaa) {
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
    log_line(line, n, 0);
}

static void load_ini_path(const char *path) {
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return;
    char buf[4096];
    int n = sceIoRead(fd, buf, sizeof(buf) - 1u);
    sceIoClose(fd);
    if (n > 0) {
        buf[n] = '\0';
        vtbdr_config_parse_ini(&g_cfg, buf, (size_t)n);
    }
}

/* --- SceGxm & SceDisplay Hooks --- */

static int hk_rt_memsize(const SceGxmRenderTargetParams *params, uint32_t *hostMemSize) {
    if (g_cfg.enabled && params) {
        VtbdrPassDesc pd = {
            (uint16_t)params->width, (uint16_t)params->height,
            VTBDR_FMT_ANY, map_msaa(params->multisampleMode)
        };
        VtbdrPassDecision dec;
        vtbdr_eval_pass(&g_cfg, &pd, &dec);
        if (dec.strip_msaa || dec.scaled_width != pd.width || dec.scaled_height != pd.height) {
            SceGxmRenderTargetParams mod = *params;
            if (dec.strip_msaa) mod.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
            mod.width  = dec.scaled_width;
            mod.height = dec.scaled_height;
            return TAI_CONTINUE(int, g_hk_ref[HK_RT_MEMSIZE], &mod, hostMemSize);
        }
    }
    return TAI_CONTINUE(int, g_hk_ref[HK_RT_MEMSIZE], params, hostMemSize);
}

static int hk_create_rt(const SceGxmRenderTargetParams *params, SceGxmRenderTarget **rt) {
    int r;
    uint16_t eff_w = params ? (uint16_t)params->width : 0u;
    uint16_t eff_h = params ? (uint16_t)params->height : 0u;
    if (g_cfg.enabled && params) {
        VtbdrPassDesc pd = {
            (uint16_t)params->width, (uint16_t)params->height,
            VTBDR_FMT_ANY, map_msaa(params->multisampleMode)
        };
        VtbdrPassDecision dec;
        vtbdr_eval_pass(&g_cfg, &pd, &dec);
        if (dec.strip_msaa || dec.scaled_width != pd.width || dec.scaled_height != pd.height) {
            SceGxmRenderTargetParams mod = *params;
            if (dec.strip_msaa) mod.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
            mod.width  = dec.scaled_width;
            mod.height = dec.scaled_height;
            eff_w = dec.scaled_width;
            eff_h = dec.scaled_height;
            r = TAI_CONTINUE(int, g_hk_ref[HK_CREATE_RT], &mod, rt);
            if (r == 0 && rt && *rt) track_surf_dim(*rt, eff_w, eff_h);
            return r;
        }
    }
    r = TAI_CONTINUE(int, g_hk_ref[HK_CREATE_RT], params, rt);
    if (r == 0 && rt && *rt) track_surf_dim(*rt, eff_w, eff_h);
    return r;
}

static int hk_color_surf(SceGxmColorSurface *surface, SceGxmColorFormat colorFormat,
                         SceGxmColorSurfaceType surfaceType,
                         SceGxmColorSurfaceScaleMode scaleMode,
                         SceGxmOutputRegisterSize outputRegisterSize,
                         uint32_t width, uint32_t height, uint32_t strideInPixels, void *data) {
    if (g_cfg.enabled) {
        VtbdrPassDesc pd = {
            (uint16_t)width, (uint16_t)height,
            map_color_fmt(colorFormat),
            (scaleMode == SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE) ? VTBDR_MSAA_2X : VTBDR_MSAA_NONE
        };
        VtbdrPassDecision dec;
        vtbdr_eval_pass(&g_cfg, &pd, &dec);
        if (dec.strip_msaa && scaleMode == SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE) {
            scaleMode = SCE_GXM_COLOR_SURFACE_SCALE_NONE;
        }
    }
    int r = TAI_CONTINUE(int, g_hk_ref[HK_COLOR_SURF], surface, colorFormat, surfaceType,
                         scaleMode, outputRegisterSize, width, height, strideInPixels, data);
    if (r == 0 && surface) track_surf_dim(surface, (uint16_t)width, (uint16_t)height);
    return r;
}

static int hk_depth_surf(SceGxmDepthStencilSurface *surface, SceGxmDepthStencilFormat fmt,
                         SceGxmDepthStencilSurfaceType surfaceType, uint32_t strideInSamples,
                         void *depthData, void *stencilData) {
    if (g_cfg.enabled && g_cfg.halve_df32_depth_stride &&
        (fmt == SCE_GXM_DEPTH_STENCIL_FORMAT_DF32 || fmt == SCE_GXM_DEPTH_STENCIL_FORMAT_DF32M) &&
        strideInSamples >= 1024u) {
        strideInSamples >>= 1;
    }
    int r = TAI_CONTINUE(int, g_hk_ref[HK_DEPTH_SURF], surface, fmt, surfaceType,
                         strideInSamples, depthData, stencilData);
    if (r == 0 && surface && g_cfg.enabled) {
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
    if (g_cfg.enabled && g_cfg.force_strip_msaa && msaa != SCE_GXM_MULTISAMPLE_NONE) {
        msaa = SCE_GXM_MULTISAMPLE_NONE;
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
    if (g_cfg.enabled && colorSurface) {
        VtbdrPassDesc pd;
        pd.width  = 960u;
        pd.height = 544u;
        if (!lookup_surf_dim(colorSurface, &pd.width, &pd.height)) {
            lookup_surf_dim(rt, &pd.width, &pd.height);
        }
        pd.format = map_color_fmt(sceGxmColorSurfaceGetFormat(colorSurface));
        pd.msaa   = (sceGxmColorSurfaceGetScaleMode(colorSurface) == SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE)
                    ? VTBDR_MSAA_2X : VTBDR_MSAA_NONE;

        VtbdrPassDecision dec;
        vtbdr_eval_pass(&g_cfg, &pd, &dec);
        record_pass_sig(&pd, &dec);

        if (depthStencil) {
            SceGxmDepthStencilSurface *ds = (SceGxmDepthStencilSurface *)depthStencil;
            if (dec.force_load_depth == VTBDR_TRI_DISABLE) {
                sceGxmDepthStencilSurfaceSetForceLoadMode(ds, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_DISABLED);
            } else if (dec.force_load_depth == VTBDR_TRI_ENABLE) {
                sceGxmDepthStencilSurfaceSetForceLoadMode(ds, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED);
            }
            if (dec.force_store_depth == VTBDR_TRI_DISABLE) {
                sceGxmDepthStencilSurfaceSetForceStoreMode(ds, SCE_GXM_DEPTH_STENCIL_FORCE_STORE_DISABLED);
            } else if (dec.force_store_depth == VTBDR_TRI_ENABLE) {
                sceGxmDepthStencilSurfaceSetForceStoreMode(ds, SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED);
            }
        }
        g_skip_active_scene = dec.skip_pass;
    }
    return TAI_CONTINUE(int, g_hk_ref[HK_BEGIN_SCENE], ctx, flags, rt, validRegion,
                        vertexSyncObject, fragmentSyncObject, colorSurface, depthStencil);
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

static int hk_disp_q(SceGxmSyncObject *old_s, SceGxmSyncObject *new_s, const void *cb_data) {
    return TAI_CONTINUE(int, g_hk_ref[HK_DISP_Q], old_s, new_s, cb_data);
}

static int hk_wait_setfb(void) {
    int r = TAI_CONTINUE(int, g_hk_ref[HK_WAIT_SETFB]);
    if (g_cfg.enabled && g_cfg.target_fps == 30u) {
        r = TAI_CONTINUE(int, g_hk_ref[HK_WAIT_SETFB]);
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
        log_line(hdr, n, 1);
    }

    for (int i = 0; i < VTBDR_MAX_HOOKS; ++i) g_hk_uid[i] = -1;
    add_hk(HK_RT_MEMSIZE,  0xb291c959, hk_rt_memsize);
    add_hk(HK_CREATE_RT,   0x207af96b, hk_create_rt);
    add_hk(HK_COLOR_SURF,  0xed0f6e25, hk_color_surf);
    add_hk(HK_DEPTH_SURF,  0xca9d41d1, hk_depth_surf);
    add_hk(HK_CREATE_FP,   0x4ed2e49d, hk_create_fp);
    add_hk(HK_BEGIN_SCENE, 0x8734ff4e, hk_begin_scene);
    add_hk(HK_END_SCENE,   0xfe300e2f, hk_end_scene);
    add_hk(HK_DRAW,        0xbc059afc, hk_draw);
    add_hk(HK_DISP_Q,      0xec5c26b5, hk_disp_q);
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
    return SCE_KERNEL_STOP_SUCCESS;
}
