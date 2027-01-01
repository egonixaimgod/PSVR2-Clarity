// Neural Rendering VR - GPL-3.0-or-later
//
// Shared-memory protocol between a 32-bit game (RemoteEngine) and its
// PSVR2Clarity_Engine.exe (64-bit, owns the D3D12 engine and DLSS-NR).
// One request at a time: the client fills the block, sets the request event
// and waits for the response event. The layout has no pointers, so it is
// identical in 32- and 64-bit code.
#pragma once
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include "engine_api.hpp"

namespace nvr::ipc {

constexpr uint32_t kMagic = 0x4E565248u; // "NVRH"
constexpr uint32_t kVersion = 8; // (6, 4.5.4: EyeInput::repeat in what was padding; 7, 4.6.0: frame generation settings changed)

enum Cmd : uint32_t { None = 0, Plan = 1, Submit = 2, Status = 3, SelfTest = 4, Hello = 5 };

#pragma pack(push, 8)
struct Block {
    uint32_t magic;
    uint32_t version;
    volatile uint32_t host_ready;     // set by the host once its loop runs
    uint32_t cmd;
    int32_t result;
    volatile uint32_t seq;            // request number (client)
    LUID luid;
    EyeInput in;
    // plan (handles are valid in the client process)
    uint32_t run, x, y, w, h;         // run: bit 0 run, bit 1 skip_in, bit 2 skip_out
    volatile uint32_t done_seq;       // request number the host finished (a late answer is recognised)
    uint64_t tex_in, tex_out, fence;
    uint64_t generation, wait_value, done_value, eye_id;
    StatusSlot status;
    wchar_t text[1024];
};
#pragma pack(pop)
// The 32-bit client and the 64-bit host must agree byte for byte.
static_assert(sizeof(EyeInput) == 128, "EyeInput layout (x86/x64)");
static_assert(sizeof(StatusSlot) == 616, "StatusSlot layout (x86/x64)");
static_assert(offsetof(Block, in) == 32 && offsetof(Block, tex_in) == 184 && offsetof(Block, status) == 240 &&
              offsetof(Block, text) == 856 && sizeof(Block) == 2904, "ipc::Block layout (x86/x64)");

// Names are derived from the client (game) process id.
inline void Name(wchar_t* out, size_t n, const wchar_t* what, DWORD client_pid) {
    _snwprintf(out, n, L"Local\\" APP_ID_W L".Host.%lu.%ls", client_pid, what);
    out[n - 1] = 0;
}

} // namespace nvr::ipc
