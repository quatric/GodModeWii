/*
 * GPU stress test and RAM test. Nine patterns in turn, 8 seconds each (A: next, 2: previous, 1: stay on this one,
 * hold B: stop); the name and frame rate show on the bottom line:
 *   flat fields      full-screen black, white, red, green, blue and grey, one a second
 *   fog              64 big rotating translucent quads, depth-fogged to a drifting colour
 *   overdraw         48 full-screen translucent layers a frame
 *   gradients        smooth ramps, where dithering and banding show
 *   textures         24 full-screen layers of noise textures (RGBA8, RGB565, CMPR; 3 MB of them in main memory),
 *                    blended: the chip reading texture memory flat out
 *   textured fog     40 perspective textured quads, fogged
 *   EFB feedback     the picture copied to a texture and drawn back over itself, again and again
 *   depth fight      intersecting planes with the depth buffer on, fogged
 *   geometry         a rippling mesh of 1700 quads
 * The first version of the test drew no textures at all, which never touched what a failing chip or its memory
 * usually shows dots in. It draws through GX into the screen's own framebuffer, as the layout viewer does.
 * memtest_run is a plain RAM test (patterns written, flushed out of the cache and read back).
 */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include <malloc.h>
#include <gccore.h>
#include <ogc/lwp_watchdog.h>
#include <wiiuse/wpad.h>
#include <input_wii.h>

#include "gputest.h"
#include "media.h"
#include "input.h"
#include "ui.h"

#define T         "GPU STRESS TEST"
#define PATTERNS  9
#define SECS_EACH 8

static GXColor col(u8 r, u8 g, u8 b, u8 a)
{
    GXColor c = {r, g, b, a};
    return c;
}

/* A quad with c0 along its top edge and c1 along its bottom one. */
static void quad(float x0, float y0, float x1, float y1, float z, GXColor c0, GXColor c1)
{
    GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
    GX_Position3f32(x0, y0, z);
    GX_Color4u8(c0.r, c0.g, c0.b, c0.a);
    GX_Position3f32(x1, y0, z);
    GX_Color4u8(c0.r, c0.g, c0.b, c0.a);
    GX_Position3f32(x1, y1, z);
    GX_Color4u8(c1.r, c1.g, c1.b, c1.a);
    GX_Position3f32(x0, y1, z);
    GX_Color4u8(c1.r, c1.g, c1.b, c1.a);
    GX_End();
}

static void state(const GXRModeObj *rm)
{
    GX_SetViewport(0, 0, rm->fbWidth, rm->efbHeight, 0, 1);
    GX_SetScissor(0, 0, rm->fbWidth, rm->efbHeight);
    GX_SetClipMode(GX_CLIP_ENABLE);
    GX_ClearVtxDesc();
    GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
    GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
    GX_SetNumChans(1);
    GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX, 0, GX_DF_NONE, GX_AF_NONE);
    GX_SetNumTexGens(0);
    GX_SetNumIndStages(0);
    GX_SetNumTevStages(1);
    GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0);
    GX_SetTevOp(GX_TEVSTAGE0, GX_PASSCLR);
    GX_SetCullMode(GX_CULL_NONE);
    GX_SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
    GX_SetDither(GX_TRUE);
    GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE); /* no depth test: every layer is drawn */
    Mtx mv;
    guMtxIdentity(mv);
    GX_LoadPosMtxImm(mv, GX_PNMTX0);
}

static void ortho(const GXRModeObj *rm)
{
    Mtx44 p;
    guOrtho(p, 0, rm->efbHeight, 0, rm->fbWidth, 0, 1000);
    GX_LoadProjectionMtx(p, GX_ORTHOGRAPHIC);
    GX_SetFog(GX_FOG_NONE, 0, 0, 0, 0, col(0, 0, 0, 255));
}

static void flat(const GXRModeObj *rm, u32 ms)
{
    static const GXColor f[6] = {{0, 0, 0, 255},   {255, 255, 255, 255}, {255, 0, 0, 255},
                                 {0, 255, 0, 255}, {0, 0, 255, 255},     {128, 128, 128, 255}};
    GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
    ortho(rm);
    GXColor c = f[(ms / 1000) % 6];
    quad(0, 0, rm->fbWidth, rm->efbHeight, -10, c, c);
}

static void fog(const GXRModeObj *rm, u32 ms)
{
    float t = ms / 1000.0f;
    Mtx44 p;
    guPerspective(p, 60, (f32)rm->fbWidth / rm->efbHeight, 1, 1000);
    GX_LoadProjectionMtx(p, GX_PERSPECTIVE);
    GX_SetFog(GX_FOG_PERSP_LIN, 20, 900, 1, 1000,
              col((u8)(128 + 127 * sinf(t)), (u8)(128 + 127 * sinf(t * 1.3f + 2)), (u8)(128 + 127 * sinf(t * 0.7f + 4)),
                  255));
    GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
    for (int i = 0; i < 64; i++) {
        float z = -20.0f - i * 14.0f, a = t * 0.5f + i * 0.12f, r = 420.0f;
        float cs = cosf(a) * r, sn = sinf(a) * r;
        GXColor c = col((u8)(128 + 127 * sinf(i * 0.3f + t)), (u8)(128 + 127 * sinf(i * 0.5f)),
                        (u8)(128 + 127 * cosf(i * 0.2f - t)), 150);
        GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
        GX_Position3f32(-cs - sn, -sn + cs, z);
        GX_Color4u8(c.r, c.g, c.b, c.a);
        GX_Position3f32(cs - sn, sn + cs, z);
        GX_Color4u8(c.r, c.g, c.b, c.a);
        GX_Position3f32(cs + sn, sn - cs, z);
        GX_Color4u8(c.r, c.g, c.b, c.a);
        GX_Position3f32(-cs + sn, -sn - cs, z);
        GX_Color4u8(c.r, c.g, c.b, c.a);
        GX_End();
    }
}

static void overdraw(const GXRModeObj *rm, u32 ms)
{
    GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
    ortho(rm);
    for (int i = 0; i < 48; i++) {
        GXColor c = col((u8)((i * 53 + ms / 8) & 255), (u8)((i * 91 + ms / 5) & 255), (u8)((i * 29 + ms / 11) & 255),
                        60 + (i & 3) * 20);
        quad(0, 0, rm->fbWidth, rm->efbHeight, -10, c, c);
    }
}

static void gradients(const GXRModeObj *rm)
{
    GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
    ortho(rm);
    float w = rm->fbWidth, h = rm->efbHeight;
    /* one band each: grey, red, green, blue, and a rainbow-ish diagonal, each black to full left to right */
    static const u8 band[4][3] = {{255, 255, 255}, {255, 0, 0}, {0, 255, 0}, {0, 0, 255}};
    for (int b = 0; b < 4; b++) {
        float y0 = h * b / 4, y1 = h * (b + 1) / 4;
        GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
        GX_Position3f32(0, y0, -10);
        GX_Color4u8(0, 0, 0, 255);
        GX_Position3f32(w, y0, -10);
        GX_Color4u8(band[b][0], band[b][1], band[b][2], 255);
        GX_Position3f32(w, y1, -10);
        GX_Color4u8(band[b][0], band[b][1], band[b][2], 255);
        GX_Position3f32(0, y1, -10);
        GX_Color4u8(0, 0, 0, 255);
        GX_End();
    }
}

typedef struct {
    GXTexObj obj;
    void *data;
} tex_t;
static tex_t tx[4];
static void *fb_tex;
static GXTexObj fb_obj;
static u16 fb_w, fb_h;
static bool tex_ready;

static u32 rs = 0x9E3779B9;
static u32 rnd32(void)
{
    rs ^= rs << 13;
    rs ^= rs >> 17;
    rs ^= rs << 5;
    return rs;
}

/* Noise textures in main memory (any bytes are a valid texture in these formats) and the feedback buffer. */
static bool tex_init(const GXRModeObj *rm)
{
    static const struct {
        u16 w, h;
        u32 fmt;
    } spec[4] = {{256, 256, GX_TF_RGBA8}, {512, 512, GX_TF_RGBA8}, {512, 512, GX_TF_RGB565}, {1024, 1024, GX_TF_CMPR}};
    if (tex_ready) return true;
    for (int i = 0; i < 4; i++) {
        u32 sz = GX_GetTexBufferSize(spec[i].w, spec[i].h, spec[i].fmt, GX_FALSE, 0);
        tx[i].data = memalign(32, sz);
        if (!tx[i].data) return false;
        u32 *p = tx[i].data;
        for (u32 k = 0; k < sz / 4; k++)
            p[k] = rnd32();
        DCFlushRange(tx[i].data, sz);
        GX_InitTexObj(&tx[i].obj, tx[i].data, spec[i].w, spec[i].h, spec[i].fmt, GX_REPEAT, GX_REPEAT, GX_FALSE);
        GX_InitTexObjLOD(&tx[i].obj, GX_LINEAR, GX_LINEAR, 0, 0, 0, GX_FALSE, GX_FALSE, GX_ANISO_1);
    }
    fb_w = (rm->fbWidth / 2) & ~3;
    fb_h = (rm->efbHeight / 2) & ~3;
    fb_tex = memalign(32, GX_GetTexBufferSize(fb_w, fb_h, GX_TF_RGBA8, GX_FALSE, 0));
    if (!fb_tex) return false;
    GX_InitTexObj(&fb_obj, fb_tex, fb_w, fb_h, GX_TF_RGBA8, GX_CLAMP, GX_CLAMP, GX_FALSE);
    GX_InitTexObjLOD(&fb_obj, GX_LINEAR, GX_LINEAR, 0, 0, 0, GX_FALSE, GX_FALSE, GX_ANISO_1);
    tex_ready = true;
    return true;
}

static void state_tex(void)
{
    GX_SetVtxDesc(GX_VA_TEX0, GX_DIRECT);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);
    GX_SetNumTexGens(1);
    GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);
    GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0);
    GX_SetTevOp(GX_TEVSTAGE0, GX_MODULATE);
    GX_InvalidateTexAll();
}

static void vtxt(float x, float y, float z, float s, float t, GXColor c)
{
    GX_Position3f32(x, y, z);
    GX_Color4u8(c.r, c.g, c.b, c.a);
    GX_TexCoord2f32(s, t);
}

static void quadt(float x0, float y0, float x1, float y1, float z, float s0, float t0, float s1, float t1, GXColor c)
{
    GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
    vtxt(x0, y0, z, s0, t0, c);
    vtxt(x1, y0, z, s1, t0, c);
    vtxt(x1, y1, z, s1, t1, c);
    vtxt(x0, y1, z, s0, t1, c);
    GX_End();
}

static void perspective(const GXRModeObj *rm, u32 ms, bool fogon)
{
    float t = ms / 1000.0f;
    Mtx44 p;
    guPerspective(p, 60, (f32)rm->fbWidth / rm->efbHeight, 1, 1000);
    GX_LoadProjectionMtx(p, GX_PERSPECTIVE);
    if (fogon)
        GX_SetFog(GX_FOG_PERSP_LIN, 20, 900, 1, 1000,
                  col((u8)(128 + 127 * sinf(t)), (u8)(128 + 127 * sinf(t * 1.3f + 2)),
                      (u8)(128 + 127 * sinf(t * 0.7f + 4)), 255));
    else
        GX_SetFog(GX_FOG_NONE, 0, 0, 0, 0, col(0, 0, 0, 255));
}

static void textures(const GXRModeObj *rm, u32 ms)
{
    state_tex();
    GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
    ortho(rm);
    for (int i = 0; i < 24; i++) {
        GX_LoadTexObj(&tx[i & 3].obj, GX_TEXMAP0);
        float sc = 1.0f + (i % 3), o = ms * 0.0004f * (i + 1);
        quadt(0, 0, rm->fbWidth, rm->efbHeight, -10, o, o, o + sc, o + sc * 0.75f,
              col(255, 255, 255, 70 + (i & 3) * 25));
    }
}

static void textured_fog(const GXRModeObj *rm, u32 ms)
{
    state_tex();
    GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
    perspective(rm, ms, true);
    float t = ms / 1000.0f;
    for (int i = 0; i < 40; i++) {
        GX_LoadTexObj(&tx[i & 3].obj, GX_TEXMAP0);
        float z = -20.0f - i * 22.0f, a = t * 0.4f + i * 0.15f, r = 460.0f, cs = cosf(a) * r, sn = sinf(a) * r;
        GXColor c = col(255, 255, 255, 170);
        GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
        vtxt(-cs - sn, -sn + cs, z, 0, 0, c);
        vtxt(cs - sn, sn + cs, z, 2, 0, c);
        vtxt(cs + sn, sn - cs, z, 2, 2, c);
        vtxt(-cs + sn, -sn - cs, z, 0, 2, c);
        GX_End();
    }
}

/* The picture so far is copied to a texture, half size, and drawn back over itself, six times a frame. */
static void feedback(const GXRModeObj *rm, u32 ms)
{
    state_tex();
    GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
    ortho(rm);
    float w = rm->fbWidth, h = rm->efbHeight, t = ms / 1000.0f;
    GX_LoadTexObj(&tx[1].obj, GX_TEXMAP0);
    quadt(0, 0, w, h, -10, t, t, t + 2, t + 1.5f, col(255, 255, 255, 255));
    for (int k = 0; k < 6; k++) {
        GX_DrawDone();
        GX_SetTexCopySrc(0, 0, rm->fbWidth, rm->efbHeight);
        GX_SetTexCopyDst(fb_w, fb_h, GX_TF_RGBA8, GX_TRUE);
        GX_CopyTex(fb_tex, GX_FALSE);
        GX_PixModeSync();
        GX_InvalidateTexAll();
        GX_LoadTexObj(&fb_obj, GX_TEXMAP0);
        float j = 14.0f * sinf(t * 2 + k), z = 0.06f * sinf(t + k);
        quadt(j, -j, w - j, h + j, -10, z, z, 1 - z, 1 - z, col(255, 255, 255, 200));
    }
}

static void depth_fight(const GXRModeObj *rm, u32 ms)
{
    perspective(rm, ms, true);
    GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
    GX_SetZMode(GX_TRUE, GX_LEQUAL, GX_TRUE);
    float t = ms / 1000.0f;
    for (int i = 0; i < 40; i++) {
        float base = -260.0f - i * 1.5f, sx = 0.35f * sinf(t + i), sy = 0.35f * cosf(t * 1.1f + i * 0.7f);
        GXColor c = col((u8)(60 + (i * 37) % 196), (u8)(60 + (i * 91) % 196), (u8)(60 + (i * 53) % 196), 255);
        GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
        for (int v = 0; v < 4; v++) {
            float x = (v == 0 || v == 3) ? -260.0f : 260.0f, y = v < 2 ? -200.0f : 200.0f;
            GX_Position3f32(x, y, base + sx * x + sy * y);
            GX_Color4u8(c.r, c.g, c.b, c.a);
        }
        GX_End();
    }
}

static void geometry(const GXRModeObj *rm, u32 ms)
{
    perspective(rm, ms, true);
    GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
    float t = ms / 600.0f;
    const int nx = 48, ny = 36;
    GX_Begin(GX_QUADS, GX_VTXFMT0, nx * ny * 4);
    for (int j = 0; j < ny; j++)
        for (int i = 0; i < nx; i++)
            for (int v = 0; v < 4; v++) {
                int ii = i + (v == 1 || v == 2), jj = j + (v >= 2);
                float x = (ii - nx / 2) * 16.0f, y = (jj - ny / 2) * 16.0f;
                float z = -300.0f + 40.0f * sinf(ii * 0.4f + t) * cosf(jj * 0.35f - t);
                GX_Position3f32(x, y, z);
                GX_Color4u8((u8)(128 + 127 * sinf(ii * 0.2f + t)), (u8)(128 + 127 * sinf(jj * 0.25f)),
                            (u8)(128 + 127 * cosf((ii + jj) * 0.1f - t)), 190);
            }
    GX_End();
}

static const char *const NAMES[PATTERNS] = {"flat fields",  "fog and blending", "overdraw",    "gradients", "textures",
                                            "textured fog", "EFB feedback",     "depth fight", "geometry"};

void gputest_run(void)
{
    if (!ui_confirm(
            T, C_YELLOW,
            ui_spell(
                "Draws full-screen patterns with the graphics chip flat out: flat colors, fog and blending, overdraw, "
                "gradients, big textures read from main memory, the picture fed back into itself, intersecting planes "
                "and a heavy mesh, 8 seconds each in turn. Watch the whole screen for dots, specks, flicker or lines "
                "that aren't part of the pattern: on some old consoles they show up under load, often only on the "
                "texture and feedback patterns. The patterns can flash fast: not for anyone sensitive to that.\n\n"
                "A: next   2: previous   1: stay on this one   Hold B: stop")))
        return;
    model_gx_setup();
    int fw, fh;
    void *xfb = ui_framebuffer(&fw, &fh);
    GXRModeObj *rm = VIDEO_GetPreferredMode(NULL);
    GX_SetCopyClear(col(0, 0, 0, 255), GX_MAX_Z24);
    if (!tex_init(rm)) {
        ui_message(T, C_RED, "Out of memory for the test textures.");
        return;
    }
    state(rm);

    u64 began = ticks_to_millisecs(gettime()), pat_began = began, fps_at = began;
    int pat = 0;
    u32 frames[PATTERNS] = {0}, fps_frames = 0, fps = 0;
    u64 spent[PATTERNS] = {0};
    bool hold = false;

    while (!input_cancel_held()) {
        u64 now = ticks_to_millisecs(gettime());
        u32 down = INPUT_ButtonsDown();
        if (down & WPAD_BUTTON_1) hold = !hold;
        int step = (down & WPAD_BUTTON_A) ? 1 : (down & WPAD_BUTTON_2) ? PATTERNS - 1 : 0;
        if (!step && !hold && now - pat_began >= SECS_EACH * 1000) step = 1;
        if (step) {
            spent[pat] += now - pat_began;
            pat = (pat + step) % PATTERNS;
            pat_began = now;
        }

        u32 ms = (u32)(now - pat_began);
        state(rm);
        if (pat == 0)
            flat(rm, ms);
        else if (pat == 1)
            fog(rm, ms);
        else if (pat == 2)
            overdraw(rm, ms);
        else if (pat == 3)
            gradients(rm);
        else if (pat == 4)
            textures(rm, ms);
        else if (pat == 5)
            textured_fog(rm, ms);
        else if (pat == 6)
            feedback(rm, ms);
        else if (pat == 7)
            depth_fight(rm, ms);
        else
            geometry(rm, ms);

        GX_DrawDone();
        GX_CopyDisp(xfb, GX_TRUE);
        GX_Flush();
        GX_DrawDone();
        frames[pat]++;
        fps_frames++;
        if (now - fps_at >= 1000) {
            fps = (u32)((u64)fps_frames * 1000 / (now - fps_at));
            fps_frames = 0;
            fps_at = now;
        }

        ui_color(C_WHITE, true);
        ui_field(ui_rows() - 1, 0, ui_cols() - 1, " %d/%d %s   %u fps   %s", pat + 1, PATTERNS, NAMES[pat],
                 (unsigned)fps, hold ? "held (1 to go on)" : "");
        ui_reset();
        if (pat == 0 || pat == 3) VIDEO_WaitVSync(); /* the light patterns: no tearing, no need to race */
    }

    spent[pat] += ticks_to_millisecs(gettime()) - pat_began;
    GX_SetFog(GX_FOG_NONE, 0, 0, 0, 0, col(0, 0, 0, 255));
    GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
    GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);

    u64 total = ticks_to_millisecs(gettime()) - began;
    char msg[700] = "";
    int len = snprintf(msg, sizeof(msg), "Ran %u:%02u.\n\n", (unsigned)(total / 60000), (unsigned)(total / 1000 % 60));
    for (int i = 0; i < PATTERNS && len < (int)sizeof(msg) - 60; i++)
        if (spent[i])
            len += snprintf(msg + len, sizeof(msg) - len, "%s: %u fps\n", NAMES[i],
                            (unsigned)((u64)frames[i] * 1000 / spent[i]));
    /* The patterns cover the whole screen, but clearing the text only clears the console's area: the bands above
     * and below it kept the last pattern (#64). Wipe all of it, in the theme's background. */
    ui_wipe();
    ui_message(T, C_CYAN, msg);
}

/* ---------------------------------------------------------------- RAM test */

#define MT_CHUNK (64u * 1024)

static u32 mt_word(int pass, u32 *addr, u32 *lfsr)
{
    static const u32 fixed[4] = {0x00000000, 0xFFFFFFFF, 0x55555555, 0xAAAAAAAA};
    if (pass < 4) return fixed[pass];
    if (pass == 4) return (u32)(uintptr_t)addr; /* each word holds its own address */
    *lfsr ^= *lfsr << 13;
    *lfsr ^= *lfsr >> 17;
    *lfsr ^= *lfsr << 5;
    return *lfsr;
}

void memtest_run(void)
{
    const char *M = "RAM TEST";
    if (!ui_confirm(
            M, C_YELLOW,
            "Writes patterns (all zeros, all ones, 55 / AA, each word's own address and random data) over as much "
            "free memory as it can get, flushes them out of the cache and reads them back, 6 passes. Bad memory (a "
            "failing chip or a bad solder joint) shows as words that read back wrong: dots on the screen, crashes "
            "and corrupted textures come from it. It tests the memory the program can get, not all of it.\n\n"
            "Hold B to stop."))
        return;

    u32 sz = 0;
    u32 *buf = NULL;
    for (sz = 56u << 20; sz >= (4u << 20) && !buf; sz -= 4u << 20)
        buf = memalign(32, sz);
    if (!buf) {
        ui_message(M, C_RED, "Couldn't get any memory to test.");
        return;
    }
    /* the loop took one step past the size that worked */
    sz += 4u << 20;

    u32 errs = 0, first[8], nfirst = 0;
    bool stopped = false;
    u32 words = sz / 4, chunk_words = MT_CHUNK / 4;

    for (int pass = 0; pass < 6 && !stopped; pass++) {
        u32 lfsr = 0x2545F491;
        for (u32 w = 0; w < words; w += chunk_words) {
            u32 n = words - w < chunk_words ? words - w : chunk_words;
            for (u32 k = 0; k < n; k++)
                buf[w + k] = mt_word(pass, &buf[w + k], &lfsr);
            DCFlushRange(&buf[w], n * 4);
        }

        lfsr = 0x2545F491;
        for (u32 w = 0; w < words; w += chunk_words) {
            u32 n = words - w < chunk_words ? words - w : chunk_words;
            DCInvalidateRange(&buf[w], n * 4);
            for (u32 k = 0; k < n; k++) {
                u32 want = mt_word(pass, &buf[w + k], &lfsr);
                if (buf[w + k] != want) {
                    if (nfirst < 8) first[nfirst++] = (u32)(uintptr_t)&buf[w + k];
                    errs++;
                }
            }
            if (!(w & 0x3FFFF) || w + n >= words) {
                char l[80];
                snprintf(l, sizeof(l), "pass %d of 6   %u MB   %u errors   (hold B to stop)", pass + 1,
                         (unsigned)(sz >> 20), (unsigned)errs);
                int r = ui_rows() / 2 + 1, cols = ui_cols();
                ui_splash(M);
                ui_field(r, 0, cols - 1, "%*s%s", (cols - (int)strlen(l)) / 2, "", l);
                ui_bar(r + 1, (cols - 50) / 2, 50, (int)((pass * 100 + (u64)(w + n) * 100 / words) / 6),
                       errs ? C_RED : C_GREEN);
            }
            if (input_cancel_held()) {
                stopped = true;
                break;
            }
        }
    }

    u32 lo = (u32)(uintptr_t)buf, hi = lo + sz;
    free(buf);
    char msg[600];
    int len = snprintf(msg, sizeof(msg), "%s\n\nTested %u MB at %08X-%08X (%s).\nErrors: %u words.\n",
                       stopped ? "STOPPED\n" : "Finished.", (unsigned)(sz >> 20), (unsigned)lo, (unsigned)hi,
                       lo < 0x81800000 ? "MEM1" : "MEM2", (unsigned)errs);
    for (u32 i = 0; i < nfirst && len < (int)sizeof(msg) - 24; i++)
        len += snprintf(msg + len, sizeof(msg) - len, "  at %08X\n", (unsigned)first[i]);
    if (!errs) snprintf(msg + len, sizeof(msg) - len, "\nNo bad words in what could be tested.");
    ui_message(M, errs ? C_RED : C_GREEN, msg);
}
