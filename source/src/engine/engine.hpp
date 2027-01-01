// Neural Rendering VR - GPL-3.0-or-later
//
// The DLSS-NR engine. One per GPU adapter, on its own D3D12 device, so the
// same code serves D3D11, D3D12 and Vulkan games. A game-side "bridge" copies
// the region of an eye image that should be processed into a shared texture,
// signals a shared fence, the engine runs DLSS-NR on it and signals back, and
// the bridge copies the result into the eye image before the VR runtime sees
// it. All waits are GPU-side; the game's CPU thread never blocks.
//
//   bridge                    engine (own D3D12 queue)
//   copy eye -> tex_in
//   Signal(fence, wait_value) Wait(fence, wait_value)
//                             prepare -> DLSS-NR -> composite (tex_in -> tex_out)
//   Wait(fence, done_value)   Signal(fence, done_value)
//   copy tex_out -> eye
#pragma once
#include "../common/failed.hpp"
#include "../common/fps_meter.hpp"
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <cstdint>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "../common/settings.hpp"
#include "../common/status.hpp"
#include "../common/vrmath.hpp"
#include "ngx.hpp"
#include "engine_api.hpp"

namespace nvr {
struct Constants;

// Descriptors an eye has in the engine's heap (its block; engine.cpp says what is where). Its render-target view
// (formats without compute writes) has the block's number in the RTV heap.
inline constexpr int kDescPerEye = 232;

// Spherical interpolation of two orientations (frame generation poses)
Quat FgSlerp(const Quat& a, const Quat& b, float t);
// Compiles the frame generation shaders on a background thread (engine start)
void FgWarmUp();
bool FgShadersReady(); // the warm-up has compiled every frame generation / scene turn shader
void FxWarmUp(); // post effects (SMAA, Advanced Sharpen, Light Bloom): shaders compiled in the background


class Engine final : public EngineApi {
public:
    static Engine* ForAdapter(LUID luid);
    // Runs prepare -> DLSS-NR -> composite once on a synthetic 1024x1024 eye on
    // the first NVIDIA GPU (no headset needed) and returns a readable report.
    // `ok` is set when the full pipeline including DLSS-NR worked.
    static std::string SelfTest(bool* ok);
    // Frame generation on two synthetic frames (head turn + a moving object):
    // the frame made in between against the true one.
    static std::string FgSelfTest(bool* ok);
    // tests: frame generation's pipelines made now on the default adapter's engine (waits up to `ms`; true when ready)
    static bool FgPrepare(int ms);
    // tests: both eyes (side by side, identical pictures) for `frames` frames, [nr] stereo_atlas = mode;
    // mode 1 reports the largest difference from the last mode 0 run's images
    static std::string PairSelfTest(int mode, int frames, bool* ok);
    // LUID of the first NVIDIA adapter (fallback when an API cannot tell us).
    static bool DefaultAdapterLuid(LUID& out);

    // Update settings (cheap; call once per frame from the layer).
    void Configure(const Settings& s) override;
    bool Lost() const override { return lost_; }

    // Decide whether/what to process for one eye and reserve fence values.
    bool Plan(const EyeInput& in, EyePlan& out) override;
    // After the bridge has submitted Signal(fence, wait_value). Returns false
    // if nothing will be signalled; the bridge must then skip the copy back.
    bool Submit(const EyeInput& in, const EyePlan& plan) override;

    NrState State() const { return state_; }
    std::string Message() const;
    float GpuMs() const { return gpu_ms_; }
    void FillStatus(StatusSlot* slot) const override;
    ID3D12Device* Device() const { return device_; }
    LUID Luid() const { return luid_; }

private:
    struct Eye;
    explicit Engine(LUID luid);
    bool Init();
    bool InitPipelines();
    bool EnsureEye(Eye& e, uint32_t w, uint32_t h, uint32_t ww, uint32_t wh, PixelFormat f, bool post, bool d3d11_route,
                   uint32_t pw = 0, uint32_t ph = 0, uint32_t lcw = 0, uint32_t lch = 0, uint32_t vw = 0, uint32_t vh = 0,
                   uint32_t vk = 0);
    bool MakeD3D11Shared(Eye& e, uint32_t w, uint32_t h, DXGI_FORMAT f, bool rt_out);
    std::string SharingReport();
    void ReleaseEyeResources(Eye& e, bool keep_features = false);
    bool EnsureFeature(Eye& e, ID3D12GraphicsCommandList* list, int pass);
    bool EnsurePassOutput(Eye& e, int index);
    bool EnsureStab(Eye& e);
    bool EnsureStorePso(DXGI_FORMAT f);
    void LogDeviceRemoved(HRESULT reason);
    bool EnsureNgx();                   // false while the runtime is (still) loading
    void CollectUnusedEyes();
    void DropEye(Eye& e);
    // Everything switched off (or the window closed) while the game goes on: a few seconds later its video memory is the game's again
    std::atomic<bool> idle_watch_{false};
    void IdleWatch();
    void WaitIdle();
    // The GPU past `value` on the ring's fence, or false after `ms`. The fence itself is asked, never the event alone:
    // a wait that ended by the fence's value left its event signalled, and the next wait returned at once - with the
    // GPU still in the command list whose memory was then reused (black or garbage frames, a lost device).
    bool WaitRing(uint64_t value, uint32_t ms);
    // Resources / DLSS 5 features / descriptor slots that the GPU may still
    // use: freed once the engine queue has passed `value` (no queue stall on
    // a rebuild - RenoDX's "retired generations" idea)
    struct Retired {
        uint64_t value = 0;
        std::vector<IUnknown*> objs;
        std::vector<ngx::Handle*> features;
        std::vector<ngx::Params> params;
        std::vector<ngx::Handle*> dg_features; // DLSS Gen's (released through its own runtime)
        std::vector<ngx::Params> dg_params;
        std::vector<ngx::Handle*> sr_features; // DLSS Super Resolution's (its own runtime)
        std::vector<ngx::Params> sr_params;
        std::vector<ngx::Handle*> rr_features; // DLSS Ray Reconstruction's (its own runtime too)
        std::vector<ngx::Params> rr_params;
        std::vector<ngx::Handle*> vs_features; // RTX Video Super Resolution's
        std::vector<ngx::Params> vs_params;
        int desc_slot = -1;
    };
    std::vector<Retired> retired_;
    uint64_t RetireMark();
    // A model made in a frame's own command list (the self-test's DLSS 5, DLSS SR / RR): until the GPU is past that
    // list no other model is freed. Models of one runtime share buffers; one freed while another was being set up
    // left every later one with black output, or a GPU page fault in "nv.ngx.dlssnr.resource".
    bool ngx_made_open_ = false;
    uint64_t ngx_made_value_ = 0;
    void CollectRetired(bool all);
    void SetError(NrState s, const char* fmt, ...);
    std::string RunSelfTest(bool* ok);
    std::string RunFgSelfTest(bool* ok);
    // Screenshot hotkey: copy the finished eye image to a readback buffer;
    // a worker thread writes the PNG once the GPU is done.
    bool ShotWanted(const EyeInput& in);
    // src: the finished image (out), in state `state`
    void CaptureIfRequested(Eye& e, const EyeInput& in, ID3D12GraphicsCommandList* list, ID3D12Resource* src,
                            D3D12_RESOURCE_STATES state);
    void StartShotWriters(uint64_t ring_value);
    struct Shot {
        ID3D12Resource* buffer = nullptr;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        uint32_t w = 0, h = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        bool perceptual = false; // float values that are already display values (fin of an 8-bit eye)
        int eye = 0;
        std::wstring stamp, suffix;
    };
    std::vector<Shot> shots_new_;        // recorded in the current command list
    ID3D12Fence* shot_fence_ = nullptr;
    uint64_t shot_fence_value_ = 0;
    long shot_seen_ = 0;
    ULONGLONG shot_until_ = 0;
    std::vector<uint64_t> shot_keys_;
    std::vector<int> shot_eyes_;
    std::wstring shot_stamp_;
    bool selftest_ = false;
    std::string scene_turn_report_; // tests: the scene turn the self-test measured
    float test_active_ = 0.f;     // tests: the automatic performance's NR resolution factor (0 = off)
    int features_made_ = 0;       // DLSS 5 features created (tests: a resolution change must not rebuild)
    std::atomic<int> ngx_loading_{0};   // 0 idle, 1 background init running, 2 finished
    ULONGLONG next_gc_ = 0;
    uint32_t last_passes_ = 1;             // non-shared resources, no cross-device fences
    ULONGLONG eye_retry_after_ = 0;     // back-off after a resource failure

    LUID luid_{};
    bool init_tried_ = false;
    bool init_ok_ = false;
    // GPU device lost (TDR / hang): this engine stops; ForAdapter makes a new one (see MarkLostLocked)
    std::atomic<bool> lost_{false};
    ULONGLONG lost_at_ = 0;
    ULONGLONG dlssg_used_at_ = 0; // DLSS Gen's last evaluation (a loss right after it bans it)
    bool CheckLostLocked();       // true if the device is gone (marks it)
    void ReleaseAfterLoss();      // frees what the lost engine held (its video memory)
    long long VramHeadroomMb();   // video memory left before the budget (MB; -1 unknown)
    long long VramUsedMb();       // ...and what this process uses (the benchmark)
    ULONGLONG vram_at_ = 0;
    long long vram_headroom_ = -1;
    bool SrSettled(const Eye& e) const;
    HMODULE d3d12_ = nullptr;
    ID3D12Device* device_ = nullptr;
    IUnknown* d3d11_ = nullptr;          // ID3D11Device on the same adapter: creates textures D3D11 games can open
    bool d3d11_tried_ = false;
    ULONGLONG d3d11_lost_at_ = 0;        // the sharing device was lost and dropped then: made anew, at most once a second
    ID3D12CommandQueue* queue_ = nullptr;
    ID3D12RootSignature* root_ = nullptr;
    ID3D12PipelineState* pso_prepare_ = nullptr;
    ID3D12PipelineState* pso_composite_ = nullptr;
    ID3D12PipelineState* pso_post_ = nullptr;
    ID3D12PipelineState* pso_residual_ = nullptr;
    ID3D12PipelineState *pso_residual_t_ = nullptr, *pso_resid_delta_ = nullptr, *pso_resid_model_ = nullptr, *pso_reuse_mask_ = nullptr; // (4.6.5: null = "1 in 2 / 3" as before)
    ID3D12PipelineState *pso_dh1_ = nullptr, *pso_dhv_ = nullptr, *pso_dh2_ = nullptr; // Dehaze blur passes
    // post effects (engine_fx.cpp): SMAA edges / weights / blend, Advanced Sharpen, Light Bloom down / up / composite
    static constexpr int kFxPsos = 7;
    ID3D12PipelineState* fx_pso_[kFxPsos] = {};
    int fx_state_ = 0;                   // 0 not built, 1 ready, -1 failed
    ID3D12Resource *smaa_area_ = nullptr, *smaa_search_ = nullptr, *smaa_upload_ = nullptr;
    bool smaa_luts_ready_ = false;
    bool smaa_luts_in_list_ = false; // the LUT copy is in the list being recorded
    bool fx_in_list_ = false;        // post effects are in the list being recorded
    bool FxReady();
    uint32_t FxWanted(const Settings& s) const;
    // the effects between the composite (`mid`) and Post; true = the result is in the eye's `fx`
    bool FxRecord(ID3D12GraphicsCommandList* list, Eye& e, const Settings& s, uint32_t perceptual, uint32_t bits, bool from_in = false);
    bool fx_wrote_ = false; // FxRecord's last call left its result in `fx` / `mid`
    bool FxEnsure(Eye& e, uint32_t bits);
    bool last_reused_ = false;
    uint64_t reused_repeats_ = 0;    // images sent again that got their last result back (EyeInput::repeat)
    uint32_t nr_runs_ = 0;         // frames DLSS 5 itself ran on (the fovea's evaluation; self-test)
    void ConfigureLocked(const Settings& s);
    // store pass for formats without typed UAV stores (render target)
    ID3D12RootSignature* root_gfx_ = nullptr;
    ID3DBlob* vs_store_ = nullptr;
    ID3DBlob* ps_store_ = nullptr;
    std::map<DXGI_FORMAT, ID3D12PipelineState*> pso_store_;
    ID3D12DescriptorHeap* rtv_heap_ = nullptr;
    UINT rtv_size_ = 0;
    bool force_rt_out_ = false; // self-test: exercise the store pass on every GPU
    // auto performance: NR resolution factor and pass limit chosen to meet the GPU budget
    ID3D12DescriptorHeap* heap_ = nullptr;
    UINT desc_size_ = 0;
    std::vector<bool> desc_used_;

    // (4.6.3: 24, was 8. With DLSS 5, frame generation and edge fill on, one game frame records 10 to 14 command
    // lists - both eyes' DLSS 5 runs, two captures each for frame generation and the fill, the made frames, the
    // fill. With 8 the ninth of a frame took the first one's place and had to wait until the GPU had finished
    // it - this very frame's DLSS 5 run, itself waiting behind the game's own drawing: the game's render thread
    // stood still until the GPU caught up (or gave up after 0.25 s: "a made frame could not be made"). The more
    // features were on, the more the frame rate fell - beyond what each of them costs the GPU.)
    static constexpr int kRing = 24;
    ID3D12CommandAllocator* alloc_[kRing] = {};
    ID3D12GraphicsCommandList* list_[kRing] = {};
    uint64_t ring_value_[kRing] = {};
    ID3D12Fence* ring_fence_ = nullptr;
    uint64_t ring_counter_ = 0;
    int ring_pos_ = 0;
    HANDLE ring_event_ = nullptr;
    ID3D12QueryHeap* queries_ = nullptr;
    ID3D12Resource* readback_ = nullptr;
    bool ring_has_query_[kRing] = {};
    double ts_freq_ = 0;
    float gpu_ms_ = 0;
    ULONGLONG submit_at_ = 0; // (the last picture, and what ran on it: FillStatus, for the log)
    uint32_t last_x_ = 0, last_y_ = 0, last_vsw_ = 0, last_vsh_ = 0, last_vsow_ = 0, last_vsoh_ = 0;
    int last_vsr_ = 0;
    bool last_outer_ = false;

    ngx::Runtime ngx_;
    Settings settings_;
    // Settings that reallocate an eye or rebuild its DLSS features (NR
    // resolution, fovea size, outer-pass resolution, preset): applied once
    // they stop changing for a moment, so dragging a slider (in the window or
    // the VR panel) does not rebuild everything on every step
    Settings pending_heavy_;
    ULONGLONG heavy_changed_at_ = 0;
    bool heavy_pending_ = false;
    bool configured_ = false;
    void ApplySettledLocked();
    uint32_t settings_rev_ = 0;
    NrState state_ = NrState::Idle;
    char message_[160] = {};
    char warn_[160] = {}; // (Warn)
    ULONGLONG warn_at_ = 0;
    void Warn(const char* fmt, ...);
    mutable std::mutex mutex_;
    std::vector<std::unique_ptr<Eye>> eyes_;
    uint32_t last_region_w_ = 0, last_region_h_ = 0, last_work_w_ = 0, last_work_h_ = 0;
    uint32_t last_eye_w_ = 0, last_eye_h_ = 0;

    // ---- frame generation (engine_fg.cpp) ----------------------------------
    struct FgView;
    std::vector<FgView*> fg_views_; // owned (raw: FgView is defined in engine_fg.cpp)
    // frame generation's pipelines (also edge fill's): made on a thread of their own, never in a game
    // frame - 0 not started, 1 being made, 2 ready, -1 unavailable (4.5.1: compiling them in the frame
    // froze the headset's view for half a minute in XRBridge32 games)
    std::atomic<int> fg_init_state_{0};
    bool FgInitNow();
    ID3D12RootSignature* fg_root_ = nullptr;
    ID3D12PipelineState *fg_ingest_ = nullptr, *fg_luma_ = nullptr, *fg_down_ = nullptr, *fg_flow_ = nullptr,
                        *fg_median_ = nullptr, *fg_generate_ = nullptr;
    // scene turn (DLSS 5's motion in stick turns): shaders in fg_shaders.hpp, on the FG root / heap
    ID3D12PipelineState *st_luma_ = nullptr, *st_search_ = nullptr, *st_pick_ = nullptr, *st_motion_ = nullptr;
    // DLSS Gen: NVIDIA DLSS Frame Generation (the user's nvngx_dlssg.dll), one feature per view
    ID3D12PipelineState *dg_in_ = nullptr, *dg_mv_ = nullptr, *dg_out_ = nullptr, *fg_gain_ = nullptr;
    ngx::Runtime dlssg_;
    std::atomic<int> dlssg_state_{0}; // 0 not tried, 1 ready, 2 loading, -1 unavailable (FidelityFX then),
                                      // -3 paused (video memory / a failed frame): ready again at dlssg_retry_at_
    ULONGLONG dlssg_retry_at_ = 0;
    Failed dlssg_missing_, dlss_sr_missing_, dlss_rr_missing_, vsr_missing_, vsr_failed_; // its DLL did not load: looked for again in a moment
    static constexpr uint32_t kHangMs = 10000; // a GPU this long without an answer is stuck, not slow
    std::wstring dlssg_tried_path_;
    bool DlssgReady();
    // DLSS Super Resolution (nvngx_dlss.dll) as DLAA on DLSS 5's output, one feature per eye
    ngx::Runtime dlss_sr_;
    std::atomic<int> dlss_sr_state_{0}; // 0 not tried, 1 ready, 2 loading, -1 unavailable
    std::wstring dlss_sr_tried_path_;
    bool DlssSrReady();
    bool RunDlssSr(ID3D12GraphicsCommandList* list, Eye& e, bool reset);
    bool RunOuterSr(ID3D12GraphicsCommandList* list, Eye& e, bool reset);
    // DLSS Ray Reconstruction (nvngx_dlssd.dll) in its place
    ngx::Runtime dlss_rr_;
    std::atomic<int> dlss_rr_state_{0};
    std::wstring dlss_rr_tried_path_;
    bool DlssRrReady();
    bool RunDlssRr(ID3D12GraphicsCommandList* list, Eye& e, bool reset);
    // RTX Video Super Resolution (nvngx_vsr.dll) on the game's picture, before everything else. Its network keeps no
    // history of the frames before: one model serves both eyes. Made on a thread of its own, the picture is the game's until then
    struct VsrModel {
        uint32_t w = 0, h = 0, ow = 0, oh = 0;
        int level = 0;
        ngx::Params p;
        ngx::Handle* f = nullptr;
        std::atomic<int> state{1}; // 1 being made, 2 ready, -1 did not start
        ngx::Result r = 0;
        uint64_t used = 0;
        ULONGLONG since = 0;
    };
    ngx::Runtime vsr_;
    std::atomic<int> vsr_state_{0};
    std::wstring vsr_tried_path_;
    std::vector<std::shared_ptr<VsrModel>> vsr_models_;
    std::mutex vsr_mx_; // its NGX calls
    uint64_t vsr_tick_ = 0;
    ID3D12PipelineState *pso_vsr_in_ = nullptr, *pso_vsr_out_ = nullptr;
    bool VsrReady();
    std::shared_ptr<VsrModel> VsrFor(uint32_t w, uint32_t h, uint32_t ow, uint32_t oh, int level);
    void MakeVsrModel(VsrModel& m);
    void VsrTrim(bool all);
    void RunVsr(ID3D12GraphicsCommandList* list, Eye& e, const Constants& c);
    int last_sr_ = 0; // DLSS after DLSS 5's last run: 0 none, 1 Super Resolution, 2 Ray Reconstruction
    ID3D12PipelineState *pso_lo_up_ = nullptr, *pso_rr_in_ = nullptr, *pso_rr_alb_ = nullptr, *pso_rr_const_ = nullptr, *pso_rr_out_ = nullptr;
    struct SceneTurnIn {
        uint32_t region_w = 0, region_h = 0, work_w = 0, work_h = 0;
        float cur_tan[4], prev_tan[4], cur_rect[4], prev_rect[4], eye_sizes[4], rot[12], nr_rect[4];
        bool native = false, perceptual = false;
    };
    // measures the turn left after the head's rotation and makes the eye's motion again with it
    bool SceneTurnRecord(ID3D12GraphicsCommandList* list, Eye& e, const SceneTurnIn& in, bool motion_valid);
    ID3D12DescriptorHeap* fg_heap_ = nullptr;
    uint64_t fg_captures_ = 0, fg_generated_ = 0, fill_made_ = 0;
    int fg_last_mode_ = -1;       // 0 rotation only, 1 optical flow, 3 DLSS Gen
    char fg_message_[96] = {};
    bool FgInit();
    D3D12_GPU_DESCRIPTOR_HANDLE FgTable(ID3D12Resource* const srv[7], const DXGI_FORMAT srv_fmt[7], ID3D12Resource* const uav[2],
                                        const DXGI_FORMAT uav_fmt[2]);
    FgView* FgFind(uint32_t view, bool create);
    void FgRelease(FgView& v, bool history);
    static void FgDelete(FgView* v); // (4.6.8: engine.cpp sees FgView incomplete - its destructor runs in engine_fg.cpp)
    bool FgEnsure(FgView& v, uint32_t w, uint32_t h, PixelFormat fmt, bool encoded, int quality);
    // the made frames' own queue: a high-priority one, so that they do not stand behind DLSS 5's long run
    static constexpr int kFgRing = 16;
    ID3D12CommandQueue* fg_queue_ = nullptr;
    ID3D12CommandAllocator* fg_alloc_[kFgRing] = {};
    ID3D12GraphicsCommandList* fg_list_[kFgRing] = {};
    uint64_t fg_ring_value_[kFgRing] = {};
    ID3D12Fence* fg_fence_ = nullptr;
    uint64_t fg_counter_ = 0, fg_synced_ = 0; // its last list; the last one queue_ was told to wait for
    int fg_ring_pos_ = 0;
    bool fg_own_ = false;                     // the list being recorded goes on it
    bool MakeFgQueue();
    void SyncFgQueue();                       // queue_'s next work comes after everything on it so far
    bool WaitFence(ID3D12Fence* f, uint64_t value, uint32_t ms);
    // the descriptors of the passes, a ring for each of the two queues, in halves: one is written again only when the
    // GPU is done with everything that read it
    struct FgDescRing { int base = 0, size = 0, pos = 0; uint64_t mark[2] = {}; } fg_desc_[2];
    int dlssg_multi_ = 0;                     // DLSS Gen's 3x / 4x: 0 not tried, 1 works, -1 not on this card (RTX 50 has it)
    bool FgChainReady(uint32_t view, uint32_t w, uint32_t h);
    bool SubmitLocked(const EyeInput& in, const EyePlan& plan);
    bool FgPlanLocked(const EyeInput& in, EyePlan& out);
    bool FgSubmitLocked(const EyeInput& in, const EyePlan& plan);
    void FgCollect();
    // ---- NVIDIA hardware optical flow (engine_nvof.cpp) ------------------------
    // The optical flow engine of RTX GPUs (nvofapi64.dll, part of the driver) makes frame
    // generation's motion instead of the shaders: the game keeps those shader cores. Checked
    // against the shader flow before it is trusted, and timed against it.
    struct HwFlowView;
    HMODULE nvof_dll_ = nullptr;
    void* nvof_api_ = nullptr;           // NV_OF_D3D12_API_FUNCTION_LIST
    int nvof_state_ = 0;                 // 0 not loaded, 1 loaded, -1 unavailable
    int nvof_trust_ = 0;                 // 0 being checked, 1 trusted, -1 disagreed with the shader flow, -2 slower here
    float nvof_scale_ = 1.f;             // the check's calibration (sign / unit; 1 = as documented)
    int nvof_checks_ok_ = 0, nvof_checks_bad_ = 0, nvof_pairs_ = 0;
    ID3D12Fence *nvof_ready_ = nullptr, *nvof_done_ = nullptr;
    uint64_t nvof_ready_v_ = 0, nvof_done_v_ = 0;
    ID3D12CommandAllocator* alloc2_[kRing] = {};
    ID3D12GraphicsCommandList* list2_[kRing] = {};
    ID3D12PipelineState *fg_ofin_ = nullptr, *fg_ofout_ = nullptr, *fg_ofcheck_ = nullptr;
    ID3D12PipelineState *fg_xgather_ = nullptr, *fg_extrap_ = nullptr; // extrapolation: what arrives where, and the frames (optional)
    ID3D12PipelineState *fg_fill_ = nullptr, *fg_filldown_ = nullptr; // edge fill's own pass and its blurred copies (optional)
    ID3D12PipelineState* fg_copy_ = nullptr;                          // a captured frame as it is (optional)
    ID3D12PipelineState* fg_cutq_ = nullptr;                          // (4.6.5) a cut the pictures show (optional)
    ID3D12PipelineState* fg_turn_ = nullptr;                          // (4.6.6) the whole view's turn, once a pair (optional)
    ID3D12PipelineState *fg_ofxr_ = nullptr, *fg_ofluma_ = nullptr, *fg_ofxrg_ = nullptr;    // OFXR-Bridge's frame in between; NVIDIA Optical Flow's input
    // For the log: the GPU time of a made frame's parts (its own queue): motion, the network on the whole eye, on the sharp area,
    // the two put together, the turn to the headset's camera
    static constexpr int kFgParts = 6;
    ID3D12QueryHeap* fg_parts_ = nullptr;
    ID3D12Resource* fg_parts_rb_ = nullptr;
    uint32_t fg_parts_used_[64] = {};
    double fg_parts_ms_[kFgParts] = {};
    uint32_t fg_parts_n_ = 0;
    ULONGLONG fg_parts_at_ = 0;
    ID3D12QueryHeap* fg_ts_ = nullptr;   // flow timing: 4 per ring slot
    ID3D12Resource* fg_ts_rb_ = nullptr;
    uint8_t fg_ts_kind_[kRing] = {};     // 0 none, 1 shader flow, 2 hardware flow, 3 both (a check)
    float flow_ms_sh_ = 0, flow_ms_hw_ = 0;
    int flow_n_sh_ = 0, flow_n_hw_ = 0;
    char nvof_message_[120] = {};
    bool NvofLoad();
    HwFlowView* NvofEnsure(FgView& v, int quality);
    bool NvofExecute(HwFlowView* hv);     // the inputs are written and nvof_ready_ signalled: the flows, then the queue waits
    void NvofRelease(FgView& v);
    // (4.6.1) NVIDIA Optical Flow contexts let go of: destroyed once our queue passed `mark` and the flow engine's
    // own runs up to `done` finished - a run can still be queued then, waiting for a frame not submitted yet
    struct NvofZombie { void* hv; uint64_t mark, done; };
    std::vector<NvofZombie> nvof_zombies_;
    void NvofCollect(bool all);
    void NvofDestroy(HwFlowView* hv);
    void NvofReadCheck(FgView& v);        // a finished check's numbers (non-blocking)
    void FgReadTimes(int slot);
    bool NvofWanted(FgView& v) const;
    // ---- both eyes in one DLSS 5 run (engine_atlas.inc) ------------------------
    // The left and right eye side by side in one image (a 32-pixel gutter between): DLSS 5's
    // first pass runs once for the pair instead of once per eye. The left eye's work is held
    // back (`park_`) until the right one comes; its lists then run before / after the right
    // eye's. Timed against two runs and kept only when it is faster.
    struct PairPark {
        bool on = false;
        Eye* e = nullptr;
        int slot = 0;
        ID3D12GraphicsCommandList *front = nullptr, *back = nullptr;
        bool front_ok = false, back_ok = false;
        ID3D12Resource* target = nullptr;  // where pass 1's result goes (pass_out[0] or nrout)
        uint32_t ww = 0, wh = 0, cw = 0, ch = 0;
        bool reset = false;
        uint64_t done_value = 0;
        uint8_t trial = 0;
    };
    PairPark park_;
    ID3D12CommandAllocator* pair_alloc_[kRing][2] = {};
    ID3D12GraphicsCommandList* pair_list_[kRing][2] = {};
    ID3D12Resource *at_color_ = nullptr, *at_motion_ = nullptr, *at_depth_ = nullptr, *at_out_ = nullptr;
    uint32_t at_cw_ = 0, at_ch_ = 0;
    ngx::Handle* at_feature_ = nullptr;
    ngx::Params at_params_;
    uint32_t at_kw_ = 0, at_kh_ = 0, at_preset_ = 0xFFFFFFFFu, at_flags_ = 0;
    bool at_need_reset_ = true;
    bool at_failed_ = false;
    int pair_phase_ = 0;                 // 0 off, 1 trial: two runs, 2 trial: one run, 3 kept: two runs, 4 kept: one run
    int pair_round_ = 0;
    ULONGLONG pair_phase_at_ = 0, pair_next_trial_ = 0;
    double pair_sum_[2] = {};
    int pair_n_[2] = {};
    uint32_t pair_w_ = 0, pair_h_ = 0;   // the NR size the trial was for
    uint8_t ring_role_[kRing] = {};      // 0 an eye, 1 a pair (its first eye's slot times both), 2 a pair's second eye
    uint8_t ring_trial_[kRing] = {};     // the trial phase this slot's time counts for (0 none)
    char pair_message_[120] = {};
    bool pair_test_ = false;             // the pair self-test: pairs under selftest_
    std::string RunPairSelfTest(int mode, int frames, bool* ok);
    bool PairActive() const { return pair_phase_ == 2 || pair_phase_ == 4; }
    void PairTick(const Settings& s, uint32_t ww, uint32_t wh);
    void PairSample(int slot, float ms);
    void PairSetPhase(int phase);
    bool PairListsMade(int slot);
    ID3D12GraphicsCommandList* PairList(int slot, int which); // reset and open; nullptr if it can't be made
    void PairListFailed(int slot, int which);
    bool AtlasEnsure(ID3D12GraphicsCommandList* list, uint32_t cw, uint32_t ch);
    void AtlasRelease();
    bool AtlasRecord(ID3D12GraphicsCommandList* list, Eye& l, ID3D12Resource* l_out, Eye* r, ID3D12Resource* r_out, bool reset);
    void FlushPairLocked();
    // one DLSS-NR feature W x H (creation parameters as every feature of this engine)
    bool CreateNr(ID3D12GraphicsCommandList* list, uint32_t w, uint32_t h, ngx::Params& p_out, ngx::Handle*& h_out, const char* what);
    // DLSS 5's models (NGX features) are made on a thread of their own, never in a game frame (4.5.2: making
    // one took 0.2-1.3 s per eye - a frozen view each time DLSS 5 started or an eye's size changed). Every
    // NGX call goes through ngx_mx_; a game frame only tries it - busy, that frame shows the game's image.
public:
    struct NrJob {
        std::atomic<int> state{0}; // 1 being made, 2 done
        uint32_t w = 0, h = 0;
        uint32_t preset = 0, flags = 0;
        Settings s;
        std::string what;
        ngx::Params p;
        ngx::Handle* h_out = nullptr;
        bool ok = false;
        std::string err;
    };
private:
    std::recursive_mutex ngx_mx_;
    ID3D12CommandAllocator* bg_alloc_ = nullptr;
    ID3D12GraphicsCommandList* bg_list_ = nullptr;
    ID3D12Fence* bg_fence_ = nullptr;
    uint64_t bg_value_ = 0;
    std::vector<std::shared_ptr<NrJob>> nr_orphans_; // jobs of eyes released meanwhile (their models freed when done)
    bool nr_async_told_ = false;
    bool async_test_ = false; // tests (NVR_TEST_ASYNC_MODELS): the self-test makes models as a game frame does
    bool CreateNrWith(const Settings& s, ID3D12GraphicsCommandList* list, uint32_t w, uint32_t h, ngx::Params& p_out, ngx::Handle*& h_out,
                      std::string* err);
    void RunNrJob(NrJob& j);
    // one DLSS-NR evaluation over the top-left w x h of the textures; motion in units of mx x my pixels
    ngx::Result EvalNr(ID3D12GraphicsCommandList* list, ngx::Handle* f, const ngx::Params& p, ID3D12Resource* color, ID3D12Resource* out,
                       ID3D12Resource* motion, ID3D12Resource* depth, uint32_t w, uint32_t h, float mx, float my, bool reset, int pass);
public:
    void FlushPair() override;
    const char* PairMessage() const { return pair_message_; }
    const char* NvofMessage() const { return nvof_message_; }
    int NvofTrust() const { return nvof_trust_; }
    // tests: frames captured / generated, what the last generated frame used
    uint64_t FgGenerated() const { return fg_generated_; }
    int FgLastMode() const { return fg_last_mode_; }
};

} // namespace nvr
