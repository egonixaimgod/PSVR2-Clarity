// PSVR2 Clarity - GPL-3.0-or-later
// Build step: every shader of the engine compiled into <folder>\*.cso, named as the engine looks for them (shader_cache.hpp),
// so that nothing is compiled on the user's PC. All compute entries are found in the sources themselves.
#include <windows.h>
#include <d3dcompiler.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>
#include "../engine/shaders.hpp"
#include "../engine/fg_shaders.hpp"
#include "../engine/fx_shaders.hpp"
#include "../engine/shader_cache.hpp"

struct Job { const char* src; size_t len; std::string entry, target; };

static void Find(std::vector<Job>& jobs, const char* src, size_t len) {
    const std::string s(src, len);
    for (size_t p = s.find("[numthreads("); p != std::string::npos; p = s.find("[numthreads(", p + 1)) {
        const size_t v = s.find("void ", p), e = s.find('(', v);
        if (v != std::string::npos && e != std::string::npos) jobs.push_back({src, len, s.substr(v + 5, e - v - 5), "cs_5_0"});
    }
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) return 2;
    SetEnvironmentVariableW(L"LOCALAPPDATA", argv[1]);
    pD3DCompile compile = nvr::CompilerOf(LoadLibraryW(L"d3dcompiler_47.dll"));
    if (!compile) { printf("d3dcompiler_47.dll missing\n"); return 1; }
    std::vector<Job> jobs;
    Find(jobs, nvr::kEngineHlsl, sizeof(nvr::kEngineHlsl) - 1);
    Find(jobs, nvr::kFgHlsl, sizeof(nvr::kFgHlsl) - 1);
    Find(jobs, nvr::kFgOfHlsl, sizeof(nvr::kFgOfHlsl) - 1);
    Find(jobs, nvr::kFxHlsl, sizeof(nvr::kFxHlsl) - 1);
    jobs.push_back({nvr::kStoreHlsl, sizeof(nvr::kStoreHlsl) - 1, "StoreVS", "vs_5_0"});
    jobs.push_back({nvr::kStoreHlsl, sizeof(nvr::kStoreHlsl) - 1, "StorePS", "ps_5_0"});
    std::atomic<size_t> next{0};
    std::atomic<int> failed{0};
    std::vector<std::thread> th;
    for (unsigned t = 0; t < std::max(2u, std::min(12u, std::thread::hardware_concurrency())); ++t)
        th.emplace_back([&] {
            for (size_t i; (i = next++) < jobs.size();) {
                ID3DBlob *code = nullptr, *errors = nullptr;
                const Job& j = jobs[i];
                if (FAILED(compile(j.src, j.len, "shader", nullptr, nullptr, j.entry.c_str(), j.target.c_str(), D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors))) {
                    printf("shader %s: %s\n", j.entry.c_str(), errors ? (const char*)errors->GetBufferPointer() : "failed");
                    ++failed;
                }
                if (code) code->Release();
                if (errors) errors->Release();
            }
        });
    for (auto& t : th) t.join();
    printf("  %d shaders\n", (int)jobs.size() - failed);
    return failed ? 1 : 0;
}
