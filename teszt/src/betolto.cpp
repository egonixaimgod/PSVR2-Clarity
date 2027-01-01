#include <windows.h>
#include <cstdio>
#include <cstring>
#include <openxr/openxr.h>
int main() {
    HMODULE l = LoadLibraryW(L"openxr_loader.dll"); if (!l) { puts("nincs betolto"); return 2; }
    auto gipa = (PFN_xrGetInstanceProcAddr)GetProcAddress(l, "xrGetInstanceProcAddr"); PFN_xrCreateInstance ci = nullptr; gipa(XR_NULL_HANDLE, "xrCreateInstance", (PFN_xrVoidFunction*)&ci);
    XrInstanceCreateInfo c{XR_TYPE_INSTANCE_CREATE_INFO}; strcpy(c.applicationInfo.applicationName, "Betolto proba"); c.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    XrInstance in = XR_NULL_HANDLE; const XrResult r = ci(&c, &in); PFN_xrDestroyInstance di = nullptr; if (in) gipa(in, "xrDestroyInstance", (PFN_xrVoidFunction*)&di);
    printf("xrCreateInstance %d, a retegunk %s\n", (int)r, GetModuleHandleW(L"PSVR2Clarity_XR.dll") ? "BENT van" : "nincs bent"); if (di) di(in); return 0;
}
