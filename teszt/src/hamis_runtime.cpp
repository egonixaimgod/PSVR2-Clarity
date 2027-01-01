// Minimal OpenXR runtime for the loader test: enough for the official loader
// and an API layer to create and destroy an instance.
#include <windows.h>
#include <cstring>
#define XR_USE_PLATFORM_WIN32
#include <openxr/openxr.h>
#include <openxr/openxr_loader_negotiation.h>

static int g_enum_ext_calls = 0;
extern "C" __declspec(dllexport) int FakeEnumExtCalls() { return g_enum_ext_calls; }
static XrResult XRAPI_CALL EnumExt(const char*, uint32_t cap, uint32_t* n, XrExtensionProperties* p) {
    ++g_enum_ext_calls;
    // FAKE_XR_FB_REFRESH=1 (loader_test template): the runtime has XR_FB_display_refresh_rate
    const bool fb = GetEnvironmentVariableW(L"FAKE_XR_FB_REFRESH", nullptr, 0) != 0;
    *n = fb ? 1 : 0;
    if (fb && cap >= 1 && p) strcpy(p[0].extensionName, "XR_FB_display_refresh_rate");
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL CreateInstance(const XrInstanceCreateInfo*, XrInstance* out) {
    *out = (XrInstance)(uintptr_t)0x1234;
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL DestroyInstance(XrInstance) { return XR_SUCCESS; }
static XrResult XRAPI_CALL GetProps(XrInstance, XrInstanceProperties* p) {
    p->runtimeVersion = XR_MAKE_VERSION(1, 0, 0);
    strcpy(p->runtimeName, "Fake runtime");
    return XR_SUCCESS;
}
// sessions / views / frames, for the 3D Strength test: two eyes 64 mm apart
// one session at a time, as a real runtime: a second xrCreateSession fails (a game then starts flat)
static int g_session_creates = 0, g_session_destroys = 0, g_live_sessions = 0;
extern "C" __declspec(dllexport) void FakeSessionCounts(int* creates, int* destroys, int* live) {
    *creates = g_session_creates; *destroys = g_session_destroys; *live = g_live_sessions;
}
static XrResult XRAPI_CALL CreateSession(XrInstance, const XrSessionCreateInfo*, XrSession* s) {
    ++g_session_creates;
    if (g_live_sessions > 0) return XR_ERROR_LIMIT_REACHED;
    ++g_live_sessions;
    *s = (XrSession)(uintptr_t)0x5678;
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL DestroySession(XrSession) {
    ++g_session_destroys;
    if (g_live_sessions <= 0) return XR_ERROR_HANDLE_INVALID;
    --g_live_sessions;
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL LocateViews(XrSession, const XrViewLocateInfo*, XrViewState* vs, uint32_t cap, uint32_t* n, XrView* v) {
    *n = 2;
    if (!cap) return XR_SUCCESS;
    vs->viewStateFlags = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
    for (int i = 0; i < 2; ++i) {
        v[i].pose.orientation = {0, 0, 0, 1};
        v[i].pose.position = {i == 0 ? -0.032f : 0.032f, 1.6f, 0.f};
        v[i].fov = {-0.8f, 0.8f, 0.8f, -0.8f};
    }
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL CreateRefSpace(XrSession, const XrReferenceSpaceCreateInfo* ci, XrSpace* sp) {
    static uintptr_t next = 0x9000;
    *sp = (XrSpace)(next++);
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL DestroySpace(XrSpace) { return XR_SUCCESS; }
// every space located in any other: the head 1.6 m up, facing -Z
static XrResult XRAPI_CALL LocateSpace(XrSpace, XrSpace, XrTime, XrSpaceLocation* l) {
    l->locationFlags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    l->pose.orientation = {0, 0, 0, 1};
    l->pose.position = {0, 1.6f, 0};
    return XR_SUCCESS;
}
static float g_submitted[2] = {};
static float g_submitted_z[2] = {};
static float g_fov[2][2] = {};
static XrResult XRAPI_CALL EndFrame(XrSession, const XrFrameEndInfo* fe) {
    for (uint32_t i = 0; i < fe->layerCount; ++i)
        if (fe->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            auto* p = (const XrCompositionLayerProjection*)fe->layers[i];
            for (uint32_t k = 0; k < 2 && k < p->viewCount; ++k) {
                g_submitted[k] = p->views[k].pose.position.x;
                g_submitted_z[k] = p->views[k].pose.position.z;
                g_fov[k][0] = p->views[k].fov.angleLeft; g_fov[k][1] = p->views[k].fov.angleRight;
            }
        }
    return XR_SUCCESS;
}
extern "C" __declspec(dllexport) void FakeSubmittedEyes(float* out) { out[0] = g_submitted[0]; out[1] = g_submitted[1]; }
extern "C" __declspec(dllexport) void FakeSubmittedZ(float* out) { out[0] = g_submitted_z[0]; out[1] = g_submitted_z[1]; }
// the submitted left / right angles of both eyes (3D Strength's projection shift)
extern "C" __declspec(dllexport) void FakeSubmittedFov(float* out) { out[0] = g_fov[0][0]; out[1] = g_fov[0][1]; out[2] = g_fov[1][0]; out[3] = g_fov[1][1]; }

static XrResult XRAPI_CALL Gipa(XrInstance, const char* name, PFN_xrVoidFunction* fn) {
    *fn = nullptr;
    if (!strcmp(name, "xrGetInstanceProcAddr")) *fn = (PFN_xrVoidFunction)&Gipa;
    else if (!strcmp(name, "xrEnumerateInstanceExtensionProperties")) *fn = (PFN_xrVoidFunction)&EnumExt;
    else if (!strcmp(name, "xrCreateInstance")) *fn = (PFN_xrVoidFunction)&CreateInstance;
    else if (!strcmp(name, "xrDestroyInstance")) *fn = (PFN_xrVoidFunction)&DestroyInstance;
    else if (!strcmp(name, "xrGetInstanceProperties")) *fn = (PFN_xrVoidFunction)&GetProps;
    else if (!strcmp(name, "xrCreateSession")) *fn = (PFN_xrVoidFunction)&CreateSession;
    else if (!strcmp(name, "xrDestroySession")) *fn = (PFN_xrVoidFunction)&DestroySession;
    else if (!strcmp(name, "xrLocateViews")) *fn = (PFN_xrVoidFunction)&LocateViews;
    else if (!strcmp(name, "xrEndFrame")) *fn = (PFN_xrVoidFunction)&EndFrame;
    else if (!strcmp(name, "xrCreateReferenceSpace")) *fn = (PFN_xrVoidFunction)&CreateRefSpace;
    else if (!strcmp(name, "xrDestroySpace")) *fn = (PFN_xrVoidFunction)&DestroySpace;
    else if (!strcmp(name, "xrLocateSpace")) *fn = (PFN_xrVoidFunction)&LocateSpace;
    return *fn ? XR_SUCCESS : XR_ERROR_FUNCTION_UNSUPPORTED;
}
extern "C" __declspec(dllexport) XrResult XRAPI_CALL xrNegotiateLoaderRuntimeInterface(const XrNegotiateLoaderInfo* li,
                                                                                    XrNegotiateRuntimeRequest* rr) {
    rr->runtimeInterfaceVersion = XR_CURRENT_LOADER_RUNTIME_VERSION;
    rr->runtimeApiVersion = XR_CURRENT_API_VERSION;
    rr->getInstanceProcAddr = &Gipa;
    return XR_SUCCESS;
}
