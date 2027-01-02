// Neural Rendering VR - DLSS 5 neural rendering for VR
// Copyright (C) 2026 Neural Rendering VR contributors. GPL-3.0-or-later (see LICENSE).
//
// Settings shared by the control app, the OpenXR layer and the per-game hook.
// Persisted as an INI file in %LOCALAPPDATA%\PSVR2Clarity\config.ini. The layers
// re-read it whenever its timestamp changes, so every change made in the
// control app applies live, inside the headset, without restarting the game.
#pragma once
#include <windows.h>
#include <cstdint>
#include <string>
#include <map>

namespace nvr {

// Per-game settings: post-processing and 3D Strength. Every game has its own
// set (config.ini [game:<exe>] sections); everything else is global.
struct GameProfile {
    bool  post = false;
    float post_sharpen = 0.30f, post_contrast = 0.0f, post_saturation = 1.0f, post_fxaa = 0.0f, post_tone = 0.0f,
          post_detail = 0.0f, post_dehaze = 0.0f;
    bool  post_smaa = false;
    int   post_smaa_quality = 2;
    float post_smaa_amount = 0.0f;
    float post_adv_sharpen = 0.0f, post_bloom = 0.0f, post_bloom_radius = 0.6f, post_bloom_threshold = 0.6f;
    bool  post_without_nr = false;
    bool  depth_boost = false;
    float depth_strength = 0.25f;
    bool  world_on = false;
    float world_scale = 1.0f;
    float depth_shift = 0.3f;   // 3D Strength: projection shift (a convergence shift), 0..1
    int   fg_aer = 0;           // frame generation AER mode for this game: 0 automatic, 1 on (alternate-eye mods)
    bool  fg_aer_swap = false;  // AER mode: the right eye is the older one of each pair
    float cam_x = 0, cam_y = 0, cam_z = 0; // Camera: the game's centre moved (metres, in the game's tracking space)
    bool  fov_off = false;      // Foveated DLSS 5 off for this game (DLSS 5 on the whole eye image)
    int   eye_width = 0;        // (before 5.0 it was set per game: read once, for the first start) the eye image width this game is asked to render (its height follows; 0 = the runtime's own)
};

enum class CenterMode : int { Fixed = 0, EyeTracking = 1 };
enum class MotionMode : int { Zero = 0, HeadRotation = 1, ResetEveryFrame = 2 };

// Global hotkey actions (see hotkeys.hpp)
enum HotkeyAction : int {
    kHkToggleNr = 0,     // DLSS 5 on/off
    kHkCycleStyle,       // standard -> natural -> cinematic
    kHkCyclePasses,      // 1 -> 2 -> 3 passes
    kHkToggleFoveation,
    kHkTogglePost,
    kHkCyclePreset,      // default -> A -> B
    kHkCycleScale,       // NR resolution 100% -> 75% -> 50%
    kHkScreenshot,       // PNG of the processed eye images
    kHkTogglePeriph,     // low-resolution DLSS 5 outside the fovea
    kHkToggleUpscale,    // NR upscaler (bicubic + native detail)
    kHkToggle3d,         // 3D Strength on/off
    kHkToggleFramegen,   // frame generation on/off
    kHkCycleFramegen,    // 2x -> 3x -> 4x -> adaptive
    kHotkeyCount
};
constexpr int kModCtrl = 1, kModAlt = 2, kModShift = 4;
struct Hotkey {
    int vk = 0;   // 0 = not bound
    int mods = 0; // kModCtrl | kModAlt | kModShift
    bool operator==(const Hotkey& o) const { return vk == o.vk && mods == o.mods; }
};

struct Settings {
    // ---- master + per-runtime toggles --------------------------------------
    bool enabled = true;        // "DLSS 5" master switch
    int  fork_rev = 0;          // which version of this program has set its starting values here
    bool update_notice = true;  // the window looks for a newer build when it opens, and asks whether to change to it
    std::wstring shortcut_for;  // the program (full path) that has already put its shortcut on the desktop
    bool openxr = true;         // OpenXR API layer (SteamVR/Oculus/Pimax/Varjo/WMR OpenXR)
    bool openvr = true;         // native OpenVR / SteamVR games (per-game hook)
    bool oculus = true;         // native Oculus LibOVR games (per-game hook)

    // ---- DLSS-NR model ----------------------------------------------------
    int   preset = 0;           // 0 default, 1 preset A (original), 2 preset B (faster, NR >= 310.9.16)
    int   style = 0;            // 0 standard, 1 natural, 2 cinematic
    float intensity = 1.0f;     // 0..1
    float local_tone = 1.0f;    // 0..2
    float local_structure = 1.0f; // 0..2
    float skin_structure = 1.0f;  // 0..2 (with auto mask)
    bool  auto_mask = false;
    bool  ui_correction = false;
    float working_scale = 1.0f; // NR resolution relative to the processed region (0.33..1); >= 0.98 is exact native (1:1 pixels)
    int   nr_upscale_filter = 2; // NR upscaler filter: 0 nearest, 1 bilinear, 2 bicubic, 3 Lanczos
    // Below 100 % NR resolution: only DLSS 5's change is scaled up and put on
    // the game's full-resolution image (the game's detail stays sharp)
    bool  nr_keep_detail = true;
    // DLSS 5 on every frame (1), every 2nd (2) or 3rd (3) frame of an eye; in
    // between, its last change is moved with the head and reused
    int   nr_cadence = 1;
    // DLSS Super Resolution (nvngx_dlss.dll, NGX feature 1) as DLAA on DLSS 5's output: temporal
    // anti-aliasing / reconstruction with DLSS 5's own motion and depth (no game jitter)
    bool  dlss_sr = false;
    int   dlss_sr_preset = 12;      // NVSDK_NGX_DLSS_Hint_Render_Preset: 0 default, 10 J, 11 K, 12 L, 13 M
    int   dlss_sr_mode = 0;         // 0 DLAA (DLSS 5 at the region's size, then DLAA), 1 Quality (DLSS 5 on 67 %, DLSS scales it up), 2 Balanced 58 %, 3 Performance 50 %, 4 Ultra Performance 33 %
    // DLSS Ray Reconstruction (nvngx_dlssd.dll, NGX feature 13) in Super Resolution's place. It is made for a game's
    // noisy ray-traced image and its G-buffer; here it gets the finished picture and guides made from it
    bool  dlss_rr = false;
    int   dlss_rr_preset = 6;       // NVSDK_NGX_RayReconstruction_Hint_Render_Preset: 0 default, 4 D, 5 E, 6 F
    std::wstring dlss_rr_dll;       // nvngx_dlssd.dll
    // Without DLSS 5: DLSS (or RR) works on the game's own picture, no DLSS 5 model runs or stays in video memory
    bool  dlss_only = false;
    // RTX Video Super Resolution (nvngx_vsr.dll, NGX feature 16) on the game's picture, before everything else:
    // 0 off, 1..4 as the "Quality" in NVIDIA's own settings; vsr_source: how large the video being watched is (0: 1:1,
    // 1 4K, 2 5.7K, 3 6K, 4 8K, 5 2K, 6 10K - the whole file's width; its picture is made that size again, then scaled up by the network)
    int   vsr = 0;
    int   vsr_source = 0;
    std::wstring vsr_dll;
    // 2 / 3 passes at about the GPU time of one: each runs on 1/2 or 1/3 of the pixels (71 / 58 % of the
    // resolution), only their change goes on the full-resolution image
    bool  nr_pass_balance = true;
    std::wstring dlss_sr_dll;       // nvngx_dlss.dll (empty: next to the layer / runtime folders)
    bool  nr_upscale = true;    // NR upscaler: bicubic (Catmull-Rom) instead of bilinear + native detail put back (any NR resolution)
    float upscale_detail = 0.35f; // 0..1 how much native fine detail the upscaler restores
    float blend = 1.0f;         // mix of NR output over the original (0..1)
    int   passes = 1;           // model passes 1..3: each pass re-runs DLSS-NR on the previous pass' output (own history)
    MotionMode motion = MotionMode::HeadRotation;

    // ---- foveated rendering -----------------------------------------------
    bool  foveated = true;
    CenterMode center = CenterMode::Fixed;
    float fovea_width = 0.50f;  // fraction of eye image width
    float fovea_height = 0.50f; // fraction of eye image height
    float roundness = 1.0f;     // 0 rectangle .. 1 ellipse
    float feather = 0.25f;      // soft edge width, fraction of radius
    float offset_x = 0.0f;      // fixed-centre offset, fraction of eye width (-0.25..0.25)
    float offset_y = 0.0f;      // fixed-centre offset, fraction of eye height
    bool  show_border = false;  // draw the fovea outline (alignment check)
    bool  quad_views = true;    // quad-view apps: run NR on the inner (foveal) views only
    bool  periph_nr = false;    // foveated: DLSS 5 also outside the fovea, at a low resolution (seamless edge)
    float gaze_hold_ms = 400.f; // keep last gaze through blinks
    // Game render foveation (variable rate shading of the game's own eye
    // rendering: real GPU savings, the game shades the outside at a lower
    // rate). D3D12 games: VRS tier 2; D3D11 games: NVIDIA RTX / GTX 16.
    bool  vrs = false;
    float outer_scale = 0.5f;   // the resolution outside the fovea: 1 full, 0.7, 0.5, 0.35, 0.25 (what the graphics card can do)

    // ---- post-processing (whole eye image, after DLSS 5) -------------------
    bool  post = false;
    float post_sharpen = 0.30f;     // 0..1 contrast-adaptive sharpening
    float post_contrast = 0.0f;     // -0.5..0.5
    float post_saturation = 1.0f;   // 0..2
    float post_fxaa = 0.0f;         // 0..1 anti-aliasing strength
    float post_tone = 0.0f;         // -1 cold .. +1 warm
    float post_detail = 0.0f;       // 0..1 fine texture-detail sharpening
    float post_dehaze = 0.0f;       // 0..1 Dehaze (large-radius local contrast on the mid-tones; method credited in THIRD_PARTY_NOTICES)
    bool  post_smaa = false;        // SMAA anti-aliasing (Jimenez et al., MIT): on = post_smaa_amount > 0
    int   post_smaa_quality = 2;    // 0 low, 1 medium, 2 high, 3 ultra (SMAA's presets; High from the app)
    float post_smaa_amount = 0.0f;  // how much of SMAA's result (0 off .. 1 all of it), a slider like FXAA
    float post_adv_sharpen = 0.0f;  // 0..1 Advanced Sharpen (local-contrast sharpening of texture detail)
    float post_bloom = 0.0f;        // 0..1 Light Bloom intensity
    float post_bloom_radius = 0.6f; // 0..1 how far the glow spreads
    float post_bloom_threshold = 0.6f; // 0..1 how bright a part must be to glow
    bool  post_without_nr = false;  // run post-processing even when DLSS 5 is off

    // ---- runtime ----------------------------------------------------------
    std::wstring nr_dll;        // full path of nvngx_dlssnr.dll (user supplied)
    bool  hotkeys_on = true;    // global hotkeys (work in games and in the headset)
    bool  hotkey_sound = true;  // short beep when a hotkey fires (heard in the headset)
    bool  toggle_sound = true;  // the same chime when a switch in the app is turned on / off
    Hotkey hotkeys[kHotkeyCount] = {
        {VK_F9, kModCtrl},  // toggle DLSS 5
        {VK_F10, kModCtrl}, // cycle style
        {VK_F11, kModCtrl}, // cycle passes
        {VK_F8, kModCtrl},  // toggle foveation
        {VK_F7, kModCtrl},  // toggle post-processing
        {},                 // cycle preset
        {},                 // cycle NR resolution
        {VK_F12, kModCtrl}, // screenshot
        {},                 // toggle peripheral NR
        {},                 // toggle NR upscaler
        {},                 // 3D Strength on/off
        {VK_F6, kModCtrl},  // frame generation on/off
        {},                 // frame generation multiplier
    };
    // ---- 3D Strength: stronger stereo depth ---------------------------------
    // The eye distance the game renders with is widened (the runtime still gets
    // the real eye poses back with the frame, so it does not undo it). Not a
    // DLSS feature: works with DLSS 5 off too.
    bool  depth_boost = false;
    float depth_strength = 0.25f; // 0..3: eye distance x (1 + strength)
    // ---- World Scale (as OpenXR Toolkit does it) ----------------------------
    // How big the world looks: 200 % = twice as big (the game renders with
    // half the eye distance), 50 % = half as big. Only the eye distance
    // changes, never the head's or the hands' movement, so controllers stay
    // where they are. Like 3D Strength, the runtime gets the real eye poses
    // back with the frame, and it works with DLSS 5 off.
    bool  world_on = false;
    float world_scale = 1.0f;     // 0.25..2.5
    // ---- Depth boost (a convergence shift) --
    // Each eye's image is shown shifted outwards by a small angle (the runtime is
    // told a projection shifted the other way): the zero-parallax plane moves, so
    // near things gain depth without changing the world's size. Per game. 0..1
    // (1 = 0.05 in tangent space per eye).
    float depth_shift = 0.3f;     // 3D Strength 0..1 (1 = 0.05 in tangent space per eye), with depth_boost on
    // ---- frame generation AER mode (per game) --------------------------------
    // Alternate-eye mods (Luke Ross R.E.A.L. VR, vrframework AER) render the two
    // eyes half a game frame apart. Off: automatic (the stale-eye detection).
    // On: every frame shown is made with both eyes at one moment - the newer eye
    // as rendered, the other made between its own two frames (as OFXR-Bridge's
    // AER framegen does), so the eyes never flash back and forth.
    int   fg_aer = 0;
    bool  fg_aer_swap = false;
    // ---- Camera (VR panel "Camera" tab; per game) ----------------------------
    // The game's centre moved: every pose the game gets (head, eyes, hands) is shifted by
    // (cam_x, cam_y, cam_z) metres in its tracking space and the runtime gets the real ones
    // back with each frame - a recentre to a place of your choice, in any game. x right,
    // y up, z back (OpenXR / OpenVR axes). cam_step: one button press.
    float cam_x = 0, cam_y = 0, cam_z = 0;
    float cam_step = 0.25f;
    // ---- Foveated DLSS 5 off for one game (VR panel; per game, never shared) --
    // The global "Foveated DLSS 5" stays as it is for every other game: this game gets
    // DLSS 5 on the whole eye image (for a game whose foveation looks wrong to you)
    bool  fov_game_off = false;
    // The eye image width games are asked to render, its height in proportion
    // (4096: one eye of an 8K side-by-side VR video). 0 = the headset's own. Read when a game starts
    int   eye_width = 0;
    // "Same for all games": one set of values instead of a profile per game
    // (the [post] / [stereo] values, which new games also start from)
    bool  post_global = false;
    bool  depth_global = false;
    bool  world_global = false;   // World Scale the same for all games
    // ---- frame generation (OpenXR; any graphics API) -------------------------
    // Frames made between the game's frames and shown in between, so the
    // headset gets its refresh rate from a game running at half, a third or a
    // quarter of it. No motion vectors or depth from the game: the motion is
    // the head's rotation (known exactly from the eye poses) plus what the
    // generator measures in the images.
    bool  fg_on = false;
    int   fg_method = 0;          // OFXR-Bridge's backends (4.6.0): 0 FidelityFX (optical flow in shaders, any GPU), 1 NVIDIA
                                  // Optical Flow (the hardware engine, RTX 20 and newer), 2 DLSS Gen (NVIDIA DLSS Frame
                                  // Generation: RTX 40 / 50, the user's nvngx_dlssg.dll). Frames in between are made the way
                                  // OFXR-Bridge makes them (FgOfxr). (1 was RIFE until 4.5.2.)
    bool  fg_uevr_presenter = true;  // the presenter thread beside UEVR too ([framegen] uevr_presenter; 4.7.2 off, 4.7.3 on; 0: the game's loop)
    int   fg_presenter_copies = 2;   // (4.7.3) the presenter's own copies of the game's other layers: 0 never, 1 always, 2 with UEVR
    int   fg_nv_preset = 1;       // NVIDIA Optical Flow: 0 Fast, 1 Medium, 2 Slow (OFXR's presets; its suggested start: Medium)
    int   fg_nv_scale = 50;       // NVIDIA Optical Flow: calculation scale, 100 / 75 / 50 % of the eye (OFXR's; suggested 50)
    bool  fg_bidir = true;        // keep the flow only where the forward flow leads back (OFXR's "bidirectional")
    std::wstring dlssg_dll;       // nvngx_dlssg.dll (found next to PSVR2Clarity.exe by the app; user supplied)
    // Edge fill (VR panel): the black area around the game's image when the runtime turns an
    // older frame with the head (low fps) is filled: 0 off, 1 edge stretch, 2 mirror, 3 rim repeat
    int   fill_mode = 0;
    float fill_margin = 25.f;     // degrees added on each side
    int   fg_mode = 0;            // 0 2x, 1 3x, 2 4x, 3 adaptive (up to 6x: any game frame rate up to the headset's refresh rate)
    int   fg_quality = 1;         // 0 performance, 1 balanced, 2 quality, 3 ultra: resolution of the motion search (25/33/50/67 %)
    int   fg_latency = 0;         // 0 interpolation (made between the last two frames), 1 extrapolation (made ahead of the newest; both methods)
    // the game runs on its own while a thread of ours gives the headset a frame every refresh
    // (made, or the game's own) - OpenXR D3D11 / D3D12 games; off: frames made in the game's loop
    bool  fg_presenter = true;
    // OpenXR: the game's released images are processed at its xrEndFrame, with the exact camera it
    // submits them with (DLSS 5's motion); off: at the release, with the guessed camera
    bool  xr_defer_release = true;
    bool  fg_max_refresh = false; // ask the headset for its highest refresh rate (runtimes with XR_FB_display_refresh_rate)
    bool  fg_fill = true;         // 2x/3x/4x are minimums: raised when the game can't keep up, so the headset always gets its refresh rate
    // "Only when needed" (4.4, default on): 2x / 3x / 4x are the most, not a fixed setting - a game
    // that reaches the headset's refresh rate on its own keeps its full frame rate (no frames made),
    // one that can't gets frames made up to that multiplier. Off: the old fixed multipliers (the
    // game held at 1/2, 1/3, 1/4 of the refresh rate - less GPU work, but half the real frames)
    bool  fg_upto = true;
    // made frames drawn for the camera at the moment they are shown (the runtime's pose for that
    // display time) instead of the game's interpolated one (advanced; 4.4)
    bool  fg_display_pose = true;
    bool  fg_hud_protect = true;  // keep still parts of the image (HUD, cockpit) from being moved by the head's rotation
    int screenshot_eyes = 0;     // 0 both eyes (two PNGs), 1 left eye only, 2 right eye only
    std::wstring screenshot_dir; // empty: "Screenshots" next to PSVR2Clarity.exe (or %LOCALAPPDATA%)
    bool  log = true;

    // ---- advanced (INI only) ----------------------------------------------
    uint64_t ngx_app_id = 0x0876232cULL;
    uint32_t ngx_create_flags = 0x2;    // MVLowRes
    float    depth_value = 1.0f;        // flat depth fed to the model
    int      d3d12_state_openxr = 0x4;  // D3D12_RESOURCE_STATE_RENDER_TARGET
    int      d3d12_state_openvr = 0x80; // D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
    int      d3d12_state_oculus = 0x4;
    int      vk_layout_openxr = 2;      // VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
    int      vk_layout_openvr = 6;      // VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
    int      vk_layout_oculus = 6;
    bool     arch_spoof = false;        // RTX 20/30/40: tell (only) NVIDIA's NR runtime the GPU is Blackwell. Opt-in.
    bool     yield_to_other_nr = true;
    bool     keep_layer_switch_off = false; // a mod switched our OpenXR layer off in its process (environment): leave it off
    bool     auto_openxr_loader = true; // a game that loads the OpenXR runtime without the loader (NieR VR...): place openxr_loader.dll next to it  // another DLSS-NR mod in the game (OFXR, OptiScaler DLSS-NR, Cheeky): stand aside
    int      engine_host = 2;           // 0 in the game process, 1 always PSVR2Clarity_Engine.exe, 2 auto (host if the game runs NGX)
    bool     dred = true;               // record GPU breadcrumbs so a GPU hang can be explained in the log
    bool     ignore_scene_turn = false; // DLSS 5's motion from the head alone (no stick-turn measurement)
    bool     ignore_app_camera = false; // OpenXR: use the runtime's eye, not the camera the app submits (old behaviour)
    float    fovea_guard = 0.05f;       // foveated: margin DLSS 5 gets around the fovea (fraction of the eye per side), never shown
    bool     nr_stereo_atlas = false;   // both eyes in one DLSS 5 run (one evaluation over both eyes side by side); timed, kept only when faster
    bool     xr_quad_screens = true;    // OpenXR frames without a projection layer: process large quad layers
                                        // (virtual screens of flat-to-VR mods). Motion is static.

    // ---- per-game profiles ------------------------------------------------
    // The post-processing and 3D Strength fields above hold the profile of
    // `profile_game` (lower-case .exe name; empty = the starting values for
    // games that have no profile yet, [post] / [stereo]).
    std::wstring profile_game;
    GameProfile new_game;                         // [post] + [stereo]
    std::map<std::wstring, GameProfile> profiles; // [game:<exe>]
};

GameProfile ProfileOf(const Settings& s);              // the live post / 3D fields
void SetProfileFields(Settings& s, const GameProfile& p);
// Puts `game`'s profile (or, without one, the new-game values) into the live
// fields and makes it the profile that SaveSettings writes them to.
void UseProfile(Settings& s, const std::wstring& game);
// Copies the live fields into s.profiles / s.new_game.
void StoreProfile(Settings& s);
std::wstring ProfileKey(const std::wstring& exe_or_path); // "nierautomata.exe"
// The game this process works for: the engine host's client (NVR_GAME),
// else this .exe; empty for PSVR2 Clarity's own programs.
std::wstring ThisProcessGame();
// The VR game running right now (the most recent status slot), or empty.
std::wstring ActiveVrGame();

// %LOCALAPPDATA%\PSVR2 Clarity (created on demand)
std::wstring DataDir();
std::wstring ConfigPath();
std::wstring LogDir();

bool LoadSettings(Settings& s, const std::wstring& path = ConfigPath());
bool SaveSettings(const Settings& s, const std::wstring& path = ConfigPath());
// Into the log: all the settings, or (with `before`) what changed
void LogSettings(const Settings& now, const Settings* before = nullptr);

// Live reloading helper used inside the game process: cheap to call every
// frame, touches the file system at most every 500 ms.
class SettingsWatcher {
public:
    // Returns true when `out` was (re)loaded.
    bool Poll(Settings& out);
private:
    FILETIME last_{};
    ULONGLONG next_check_ = 0;
    bool loaded_ = false;
};

std::wstring Utf8ToWide(const std::string& s);
std::string WideToUtf8(const std::wstring& s);

} // namespace nvr
