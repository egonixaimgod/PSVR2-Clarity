// runst.exe <NeuralRenderingVR_XR.dll>: a beepitett onteszt / meres futtatasa
#include <windows.h>
#include <cstdio>
int wmain(int c, wchar_t** a) { HMODULE m = c > 1 ? LoadLibraryW(a[1]) : nullptr; auto st = m ? (int (*)(wchar_t*, int))GetProcAddress(m, "Nvr_SelfTest") : nullptr; if (!st) return 2;
    static wchar_t r[8192]; int ok = st(r, 8192); printf("%d\n%ls\n", ok, r); fflush(stdout); TerminateProcess(GetCurrentProcess(), 0); return 0; }
