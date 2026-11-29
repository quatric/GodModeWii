/*
 * GPU stress test. Four patterns in turn, 8 seconds each (A: the next one now, hold B: stop):
 *   flat fields   full-screen black, white, red, green, blue and grey, one a second: stray dots show best on these
 *   fog           a stack of 64 big rotating translucent quads, depth-fogged to a colour that drifts
 *   overdraw      48 full-screen translucent layers a frame, the pixel pipeline flat out
 *   gradients     smooth grey and colour ramps, where dithering and banding show
 * It draws through GX into the screen's own framebuffer, the way the layout viewer does. Not run under a debugger
 * of any kind: the GPU is the point.
 */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <gccore.h>
#include <ogc/lwp_watchdog.h>
#include <wiiuse/wpad.h>
#include <input_wii.h>

#include "gputest.h"
#include "media.h"
#include "input.h"
#include "ui.h"

#define T "GPU STRESS TEST"
#define PATTERNS 4
#define SECS_EACH 8

static GXColor col(u8 r, u8 g, u8 b, u8 a)
{
    GXColor c = { r, g, b, a };
    return c;
}

/* A quad with c0 along its top edge and c1 along its bottom one. */
static void quad(float x0, float y0, float x1, float y1, float z, GXColor c0, GXColor c1)
{
    GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
    GX_Position3f32(x0, y0, z); GX_Color4u8(c0.r, c0.g, c0.b, c0.a);
    GX_Position3f32(x1, y0, z); GX_Color4u8(c0.r, c0.g, c0.b, c0.a);
    GX_Position3f32(x1, y1, z); GX_Color4u8(c1.r, c1.g, c1.b, c1.a);
    GX_Position3f32(x0, y1, z); GX_Color4u8(c1.r, c1.g, c1.b, c1.a);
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
    GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);         /* no depth test: every layer is drawn */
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
    static const GXColor f[6] = { { 0, 0, 0, 255 }, { 255, 255, 255, 255 }, { 255, 0, 0, 255 }, { 0, 255, 0, 255 },
                                  { 0, 0, 255, 255 }, { 128, 128, 128, 255 } };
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
    GX_SetFog(GX_FOG_PERSP_LIN, 20, 900, 1, 1000, col((u8)(128 + 127 * sinf(t)), (u8)(128 + 127 * sinf(t * 1.3f + 2)), (u8)(128 + 127 * sinf(t * 0.7f + 4)), 255));
    GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
    for (int i = 0; i < 64; i++) {
        float z = -20.0f - i * 14.0f, a = t * 0.5f + i * 0.12f, r = 420.0f;
        float cs = cosf(a) * r, sn = sinf(a) * r;
        GXColor c = col((u8)(128 + 127 * sinf(i * 0.3f + t)), (u8)(128 + 127 * sinf(i * 0.5f)), (u8)(128 + 127 * cosf(i * 0.2f - t)), 150);
        GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
        GX_Position3f32(-cs - sn, -sn + cs, z); GX_Color4u8(c.r, c.g, c.b, c.a);
        GX_Position3f32(cs - sn, sn + cs, z);   GX_Color4u8(c.r, c.g, c.b, c.a);
        GX_Position3f32(cs + sn, sn - cs, z);   GX_Color4u8(c.r, c.g, c.b, c.a);
        GX_Position3f32(-cs + sn, -sn - cs, z); GX_Color4u8(c.r, c.g, c.b, c.a);
        GX_End();
    }
}

static void overdraw(const GXRModeObj *rm, u32 ms)
{
    GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
    ortho(rm);
    for (int i = 0; i < 48; i++) {
        GXColor c = col((u8)((i * 53 + ms / 8) & 255), (u8)((i * 91 + ms / 5) & 255), (u8)((i * 29 + ms / 11) & 255), 60 + (i & 3) * 20);
        quad(0, 0, rm->fbWidth, rm->efbHeight, -10, c, c);
    }
}

static void gradients(const GXRModeObj *rm)
{
    GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
    ortho(rm);
    float w = rm->fbWidth, h = rm->efbHeight;
    /* one band each: grey, red, green, blue, and a rainbow-ish diagonal, each black to full left to right */
    static const u8 band[4][3] = { { 255, 255, 255 }, { 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 } };
    for (int b = 0; b < 4; b++) {
        float y0 = h * b / 4, y1 = h * (b + 1) / 4;
        GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
        GX_Position3f32(0, y0, -10); GX_Color4u8(0, 0, 0, 255);
        GX_Position3f32(w, y0, -10); GX_Color4u8(band[b][0], band[b][1], band[b][2], 255);
        GX_Position3f32(w, y1, -10); GX_Color4u8(band[b][0], band[b][1], band[b][2], 255);
        GX_Position3f32(0, y1, -10); GX_Color4u8(0, 0, 0, 255);
        GX_End();
    }
}

void gputest_run(void)
{
    if (!ui_confirm(T, C_YELLOW,
                    "Draws full-screen patterns with the graphics chip flat out: flat colours, depth fog with blending, "
                    "heavy overdraw and smooth gradients, 8 seconds each in turn. Watch the whole screen for dots, "
                    "specks, flicker or lines that aren't part of the pattern: on some old consoles they show up under "
                    "load (and on flat colours most). The patterns can flash fast: not for anyone sensitive to that.\n\n"
                    "A: next pattern   Hold B: stop")) return;
    model_gx_setup();
    int fw, fh;
    void *xfb = ui_framebuffer(&fw, &fh);
    GXRModeObj *rm = VIDEO_GetPreferredMode(NULL);
    GX_SetCopyClear(col(0, 0, 0, 255), GX_MAX_Z24);
    state(rm);

    u64 began = ticks_to_millisecs(gettime()), pat_began = began;
    int pat = 0;
    u32 frames[PATTERNS] = { 0 };
    u64 spent[PATTERNS] = { 0 };
    while (!input_cancel_held()) {
        u64 now = ticks_to_millisecs(gettime());
        bool next = INPUT_ButtonsDown() & WPAD_BUTTON_A;
        if (next || now - pat_began >= SECS_EACH * 1000) {
            spent[pat] += now - pat_began;
            pat = (pat + 1) % PATTERNS;
            pat_began = now;
        }
        u32 ms = (u32)(now - pat_began);
        GX_InvalidateTexAll();
        state(rm);
        if (pat == 0) flat(rm, ms);
        else if (pat == 1) fog(rm, ms);
        else if (pat == 2) overdraw(rm, ms);
        else gradients(rm);
        GX_DrawDone();
        GX_CopyDisp(xfb, GX_TRUE);
        GX_Flush();
        GX_DrawDone();
        frames[pat]++;
        if (pat == 0 || pat == 3) VIDEO_WaitVSync();        /* the light patterns: no tearing, no need to race */
    }
    spent[pat] += ticks_to_millisecs(gettime()) - pat_began;
    GX_SetFog(GX_FOG_NONE, 0, 0, 0, 0, col(0, 0, 0, 255));
    GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
    u64 total = ticks_to_millisecs(gettime()) - began;
    static const char *const names[PATTERNS] = { "flat fields", "fog and blending", "overdraw", "gradients" };
    char msg[400] = "";
    int len = snprintf(msg, sizeof(msg), "Ran %u:%02u.\n\n", (unsigned)(total / 60000), (unsigned)(total / 1000 % 60));
    for (int i = 0; i < PATTERNS && len < (int)sizeof(msg) - 60; i++)
        if (spent[i])
            len += snprintf(msg + len, sizeof(msg) - len, "%s: %u frames, %u.%u fps\n", names[i], (unsigned)frames[i],
                            (unsigned)(frames[i] * 1000 / spent[i]), (unsigned)(frames[i] * 10000 / spent[i] % 10));
    ui_clear();
    ui_message(T, C_CYAN, msg);
}
