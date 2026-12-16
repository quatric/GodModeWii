/*
 * libmilkdrop: projectM driven for GodModeWii's audio player. Based on WiiJukebox's client/source/visualizer.cpp
 * (cmyksoda, GPL-3.0-only): the same settings, the same boot preset, a random preset on every start and every 25
 * seconds with a 5-second blend. Differences: projectM draws into the EFB at the size of the player's picture and
 * the picture is copied into that part of the framebuffer (WiiJukebox shows it full screen), the presets come from
 * presets.bin as GodModeU's libpmsoft packs them, and the .milk files of a folder can be added.
 */
#include <dirent.h>
#include <malloc.h>
#include <strings.h>

#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include <gccore.h>
#include <ogc/lwp_watchdog.h>

#include <projectM.hpp>

#include "milkdrop.h"

extern "C" const unsigned char milkdrop_presets_bin[], milkdrop_presets_bin_end[];   /* presets_blob.c */

namespace {

struct Builtin { std::string name; const char *text; size_t len; };
std::vector<Builtin> builtin;
bool parsed;

projectM *engine;
int open_w, open_h;
int fail_w, fail_h;                     /* the size projectM last failed to start at */
bool failed;
long long next_change;
char status[160];
std::string name;

unsigned long be(const unsigned char *p, int n)
{
    unsigned long v = 0;
    while (n--) v = (v << 8) | *p++;
    return v;
}

/* presets.bin, big-endian: "PMB1", u32 count, then per preset u16 name length, name, u32 text length, text */
void parse_builtin(void)
{
    const unsigned char *p = milkdrop_presets_bin, *end = milkdrop_presets_bin_end;
    if (parsed) return;
    parsed = true;
    if (end - p < 8 || std::memcmp(p, "PMB1", 4) != 0) return;
    unsigned long count = be(p + 4, 4);
    p += 8;
    for (unsigned long i = 0; i < count; i++) {
        Builtin b;
        if (end - p < 2) break;
        unsigned long nl = be(p, 2);
        p += 2;
        if ((unsigned long)(end - p) < nl + 4) break;
        b.name.assign((const char *)p, nl);
        p += nl;
        unsigned long tl = be(p, 4);
        p += 4;
        if ((unsigned long)(end - p) < tl) break;
        b.text = (const char *)p;
        b.len = tl;
        p += tl;
        builtin.push_back(b);
    }
}

long long now_ms(void) { return (long long)ticks_to_millisecs(gettime()); }

void update_name(void)
{
    unsigned int idx;
    if (engine && engine->selectedPresetIndex(idx)) {
        name = engine->getPresetName(idx);
        size_t dot = name.rfind('.');
        if (dot != std::string::npos) name.erase(dot);
    } else {
        name.clear();
    }
}

/* A random preset; one that won't load is skipped (projectM throws, and keeps the one it had). */
void random_preset(bool hard)
{
    for (int tries = 0; engine && tries < 8; tries++) {
        try {
            engine->selectRandom(hard);
            break;
        } catch (...) {
        }
    }
    update_name();
    next_change = now_ms() + 25000;
}

void close_engine(void)
{
    if (engine) {
        GX_DrawDone();
        try {
            delete engine;
        } catch (...) {
        }
        engine = NULL;
    }
    open_w = open_h = 0;
    name.clear();
}

bool open_engine(int w, int h, const char *dir)
{
    close_engine();
    failed = false;
    status[0] = 0;
    parse_builtin();
    if (builtin.empty()) {
        std::snprintf(status, sizeof(status), "no presets are built in");
        failed = true;
        return false;
    }
    try {
        Settings settings = {};
        settings.meshX = 30;
        settings.meshY = 20;
        settings.fps = 60;                  /* no extra sleep inside renderFrame: the player sets the pace */
        settings.textureSize = 256;
        settings.windowWidth = w;
        settings.windowHeight = h;
        settings.smoothPresetDuration = 5;
        settings.presetDuration = 25;
        settings.beatSensitivity = 20;
        settings.aspectCorrection = true;
        settings.shuffleEnabled = true;
        settings.easterEgg = 0;
        settings.softCutRatingsEnabled = false;
        settings.presetDIR = "builtin:";
        /* WiiRadio's first preset, replaced before anything is shown */
        settings.presetURL = "Aderrasi - Agitator.milk";
        engine = new projectM(settings, projectM::FLAG_DISABLE_PLAYLIST_LOAD);
        RatingList ratings(2, 3);
        std::set<std::string> have;
        /* the folder's presets first; a built-in one with the same file name is left out */
        if (dir) {
            DIR *d = opendir(dir);
            if (d) {
                struct dirent *e;
                while ((e = readdir(d)) != NULL) {
                    size_t l = std::strlen(e->d_name);
                    if (e->d_name[0] == '.' || l < 6 || strcasecmp(e->d_name + l - 5, ".milk") != 0) continue;
                    engine->addPresetURL(std::string(dir) + "/" + e->d_name, e->d_name, ratings);
                    have.insert(e->d_name);
                }
                closedir(d);
            }
        }
        for (size_t i = 0; i < builtin.size(); i++)
            if (!have.count(builtin[i].name))
                engine->addPresetURL("builtin:/" + builtin[i].name, builtin[i].name, ratings);
        engine->setPresetLock(true);        /* the changes every 25 seconds are made here */
        open_w = w;
        open_h = h;
        random_preset(true);
        return true;
    } catch (const std::exception &e) {
        std::snprintf(status, sizeof(status), "projectM: %.140s", e.what());
    } catch (...) {
        std::snprintf(status, sizeof(status), "projectM could not load its presets");
    }
    close_engine();
    failed = true;
    return false;
}

/* The GX state projectM expects, as WiiJukebox's wj_gfx_prepare_visualizer sets it. */
void prepare(GXRModeObj *rm)
{
    GX_DrawDone();
    GX_SetViewport(0, 0, rm->fbWidth, rm->efbHeight, 0, 1);
    GX_SetScissor(0, 0, rm->fbWidth, rm->efbHeight);
    GX_SetCopyFilter(rm->aa, rm->sample_pattern, GX_TRUE, rm->vfilter);
    GX_SetFieldMode(rm->field_rendering, rm->viHeight == 2 * rm->xfbHeight ? GX_ENABLE : GX_DISABLE);
    GX_SetDispCopyGamma(GX_GM_1_0);
    GX_SetPixelFmt(GX_PF_RGBA6_Z24, GX_ZC_LINEAR);
    GX_SetCopyClear((GXColor){ 0, 0, 0, 0xff }, 0x00ffffff);
    GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
    GX_SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
    GX_SetZCompLoc(GX_TRUE);
    GX_SetZMode(GX_FALSE, GX_GEQUAL, GX_FALSE);
    GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
    GX_SetCullMode(GX_CULL_NONE);
    GX_SetTevSwapMode(GX_TEVSTAGE0, GX_TEV_SWAP0, GX_TEV_SWAP0);
    GX_SetTevDirect(GX_TEVSTAGE0);
    GX_SetNumTevStages(1);
    GX_SetNumIndStages(0);
    GX_SetNumChans(1);
    GX_SetDither(GX_TRUE);
    GX_SetColorUpdate(GX_TRUE);
    GX_SetAlphaUpdate(GX_FALSE);
    GX_InvVtxCache();
    GX_InvalidateTexAll();
}

} // namespace

/* MilkdropPreset::loadPresetFile asks here for "builtin:/<file name>" paths. */
extern "C" const char *milkdrop_builtin_preset(const char *path, size_t *len)
{
    if (!path || std::strncmp(path, "builtin:/", 9) != 0) return NULL;
    parse_builtin();
    for (size_t i = 0; i < builtin.size(); i++)
        if (builtin[i].name == path + 9) {
            *len = builtin[i].len;
            return builtin[i].text;
        }
    return NULL;
}

extern "C" bool milkdrop_frame(const s16 *stereo, int frames, void *xfb, int fb_w, int x, int y, int w, int h,
                               const char *preset_dir)
{
    GXRModeObj *rm = VIDEO_GetPreferredMode(NULL);
    if (!xfb || !rm) return false;
    /* the copy goes to 32-byte addresses, so x and w are whole 16-pixel steps */
    int x1 = (x + w) & ~15;
    x = (x + 15) & ~15;
    w = x1 - x;
    if (x + w > fb_w) w = (fb_w - x) & ~15;
    f32 ys = GX_GetYScaleFactor(rm->efbHeight, rm->xfbHeight);
    int eh = (int)(h / ys) & ~1;            /* the picture's height in the EFB */
    if (eh > rm->efbHeight) eh = rm->efbHeight;
    if (w < 64 || eh < 32 || w > rm->fbWidth) return false;

    if (!engine || w != open_w || eh != open_h) {
        if (failed && w == fail_w && eh == fail_h) return false;   /* tried already at this size */
        unsigned keep = 0;
        bool had = engine && engine->selectedPresetIndex(keep);
        prepare(rm);
        if (!open_engine(w, eh, preset_dir)) {
            fail_w = w;
            fail_h = eh;
            return false;
        }
        if (had) {                          /* a new size (full screen and back) keeps the picture's preset */
            try {
                engine->selectPreset(keep, true);
            } catch (...) {
            }
            update_name();
        }
    }
    try {
        prepare(rm);
        if (now_ms() >= next_change) random_preset(false);
        if (stereo && frames > 0) {
            if (frames > 2048) {
                stereo += (frames - 2048) * 2;
                frames = 2048;
            }
            engine->pcm()->addPCM16Data(stereo, (short)frames);
        }
        engine->renderFrame();
        update_name();
    } catch (...) {
        std::snprintf(status, sizeof(status), "a preset failed");
        random_preset(true);
        return true;
    }
    GX_DrawDone();
    GX_SetDispCopySrc(0, 0, w, eh);
    u32 lines = GX_SetDispCopyYScale(ys);
    GX_SetDispCopyDst(fb_w, lines);
    GX_CopyDisp((u8 *)xfb + ((size_t)y * fb_w + x) * VI_DISPLAY_PIX_SZ, GX_TRUE);
    GX_Flush();
    GX_DrawDone();
    return true;
}

extern "C" void milkdrop_next(void)
{
    if (engine) random_preset(true);
}

extern "C" void milkdrop_status(char *out, int n)
{
    if (!out || n <= 0) return;
    std::snprintf(out, n, "%s", engine && !name.empty() ? name.c_str() : status);
}

extern "C" void milkdrop_stop(void)
{
    close_engine();
    failed = false;
    status[0] = 0;
}
