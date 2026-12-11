// VR layers (docs/VR_DESIGN.md, step 4): where the game's 2D and its cutscenes and menus go in a
// headset. All in meters, in the seated space (x right, y up, -z ahead of the seated head).
//   HUD panel     the HUD (and the game's other laid-out 2D: text) on a panel in front of the head:
//                 by default it follows the head lazily (it stays put until the head looks more than
//                 20 degrees away from it, then eases back in front of it); or fixed to the seat
//   sight plane   what the game places where its camera puts a point (aim reticles, engine glows)
//                 at the game's own field of view, far ahead: it stays over what it marks
//   screen        cutscenes, movies, menus, the pause screen: the game's picture, flat, on a large
//                 screen further away, fixed to the seat
// The HUD panel's size, distance and follow are settings (Settings > Controls > VR; settings.ini
// vr_hud_follow, vr_hud_size, vr_hud_dist); environment variables override them (read once):
//   R2_VR_HUD_DIST=<m> (1.5)  R2_VR_HUD_SIZE=<m wide> (1.6)  R2_VR_HUD_Y=<m up> (0)
//   R2_VR_HUD_FOLLOW=0|1 (1: follows the head)  R2_VR_HUD_DEADZONE=<degrees> (20)
//   R2_VR_SIGHT_DIST=<m> (60)
//   R2_VR_SCREEN_DIST=<m> (3.0)  R2_VR_SCREEN_SIZE=<m wide> (3.0)  R2_VR_SCREEN_Y=<m up> (0)
//   R2_VR_SCREEN=0  never the screen (the cutscenes in stereo, as before); 1 always (tests)
//   R2_VR_CUTSCENES=3d|flat  in-engine cutscenes in 3D around the player or on the screen
//                 (settings.ini vr_cutscenes_3d, Settings > Controls > VR; default 3D). Movies,
//                 menus, briefings and the pause screen are on the screen either way.
//   R2_VR_CUTSCENE_SCREEN=1  in-engine cutscenes (every cinematic the skip's own test sees:
//                 letterboxed scenes, deaths, scripted cameras, real-time cutscenes) on the screen,
//                 whatever the setting and R2_VR_CUTSCENES say (a test switch; 0 or unset: as they say)
//   R2_VR_SCREEN_CURVE=<radius m>  the screen in the headset as part of a cylinder of that radius
//                 around a point on the screen's axis (XR_KHR_composition_layer_cylinder, when the
//                 runtime offers it; else the flat quad as before): its middle stays at the screen's
//                 distance, its width along the curve is the screen's width. Unset or 0: flat.
//                 (The window and the stereo preview still draw it flat.)
//   R2_VR_LAYERS=0  none of it: the 2D over each whole eye, as before
#pragma once
#include <cstdlib>

#include "../settings.h"

namespace rt::vr {

struct Layers {
    bool on = true;
    int screen = -1;  // -1 automatic, 0 never, 1 always
    float hudDist = 1.5f, hudWidth = 1.6f, hudY = 0.f;
    bool hudFollow = true;
    float hudDeadZone = 20.f;  // degrees
    float sightDist = 60.f;
    float screenDist = 3.0f, screenWidth = 3.0f, screenY = 0.f;
    bool cutscenes3D = true;  // in-engine cutscenes in 3D (false: on the screen)
    bool cutsceneScreen = false;  // R2_VR_CUTSCENE_SCREEN=1: in-engine cutscenes on the screen, whatever cutscenes3D says
    float screenCurve = 0.f;      // R2_VR_SCREEN_CURVE: the curved screen's radius (m; 0: flat)
};

inline Layers layers() {
    struct Env {
        Layers l;
        bool dist = false, width = false, follow = false, cutscenes = false;
    };
    static const Env env = [] {
        Env r;
        const auto num = [](const char* name, float& v, float lo, float hi) {
            if (const char* e = std::getenv(name); e && *e) {
                const float f = float(std::atof(e));
                if (f >= lo && f <= hi) {
                    v = f;
                    return true;
                }
            }
            return false;
        };
        if (const char* e = std::getenv("R2_VR_LAYERS"); e && *e == '0') r.l.on = false;
        if (const char* e = std::getenv("R2_VR_SCREEN"); e && *e) r.l.screen = *e == '0' ? 0 : 1;
        r.dist = num("R2_VR_HUD_DIST", r.l.hudDist, 0.1f, 100.f);
        r.width = num("R2_VR_HUD_SIZE", r.l.hudWidth, 0.05f, 100.f);
        num("R2_VR_HUD_Y", r.l.hudY, -10.f, 10.f);
        if (const char* e = std::getenv("R2_VR_HUD_FOLLOW"); e && *e) r.follow = true, r.l.hudFollow = *e != '0';
        num("R2_VR_HUD_DEADZONE", r.l.hudDeadZone, 0.f, 90.f);
        if (const char* e = std::getenv("R2_VR_CUTSCENES"); e && *e)
            r.cutscenes = true, r.l.cutscenes3D = !(*e == 'f' || *e == 'F' || *e == '0');
        num("R2_VR_SIGHT_DIST", r.l.sightDist, 1.f, 10000.f);
        num("R2_VR_SCREEN_DIST", r.l.screenDist, 0.3f, 1000.f);
        num("R2_VR_SCREEN_SIZE", r.l.screenWidth, 0.1f, 1000.f);
        num("R2_VR_SCREEN_Y", r.l.screenY, -100.f, 100.f);
        if (const char* e = std::getenv("R2_VR_CUTSCENE_SCREEN"); e && *e) r.l.cutsceneScreen = *e != '0';
        num("R2_VR_SCREEN_CURVE", r.l.screenCurve, 0.f, 1000.f);
        return r;
    }();
    Layers l = env.l;
    const auto& s = settings::get();
    if (!env.dist && s.vrHudDist >= 30 && s.vrHudDist <= 1000) l.hudDist = float(s.vrHudDist) / 100.f;
    if (!env.width && s.vrHudSize >= 20 && s.vrHudSize <= 1000) l.hudWidth = float(s.vrHudSize) / 100.f;
    if (!env.follow) l.hudFollow = s.vrHudFollow;
    if (!env.cutscenes) l.cutscenes3D = s.vrCutscenes3D;
    return l;
}

}  // namespace rt::vr
