// Neural Rendering VR - GPL-3.0-or-later
#include "status.hpp"
#include "settings.hpp"
#include "secattr.hpp"
#include <cstdio>
#include <cstdarg>
#include <cstring>

namespace nvr {

static const wchar_t* kMapName = L"Local\\" APP_ID_W L".Status3";

static HANDLE CreateOpenMapping(bool create) {
    if (!create) return OpenFileMappingW(FILE_MAP_READ, FALSE, kMapName);
    // Everyone + low integrity label: the control app may run unelevated while
    // a game runs elevated (or the other way round).
    return CreateFileMappingW(INVALID_HANDLE_VALUE, OpenSecurity(), PAGE_READWRITE, 0, sizeof(StatusBlock), kMapName);
}

bool StatusWriter::Open(const char* api) {
    if (slot_) return true;
    map_ = CreateOpenMapping(true);
    if (!map_) return false;
    block_ = (StatusBlock*)MapViewOfFile(map_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(StatusBlock));
    if (!block_) { CloseHandle(map_); map_ = nullptr; return false; }
    if (block_->magic != kStatusMagic) { block_->version = kStatusVersion; block_->magic = kStatusMagic; }
    const LONG pid = (LONG)GetCurrentProcessId();
    const DWORD now = GetTickCount();
    for (int pass = 0; pass < 2 && !slot_; ++pass) {
        for (auto& s : block_->slots) {
            // pass 0: our own pid or a free slot; pass 1: reclaim a stale one
            LONG cur = s.pid;
            bool stale = cur != 0 && (now - s.heartbeat) > 10000;
            if (cur == pid) { slot_ = &s; break; }
            if (cur == 0 || (pass == 1 && stale)) {
                if (InterlockedCompareExchange(&s.pid, pid, cur) == cur) { slot_ = &s; break; }
            }
        }
    }
    if (!slot_) return false;
    StatusSlot& s = *slot_;
    memset((char*)&s + sizeof(LONG), 0, sizeof(StatusSlot) - sizeof(LONG));
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    const std::wstring game = ThisProcessGame(); // a VR helper process shows the game it works for
    if (!game.empty()) name = game.c_str();
    WideCharToMultiByte(CP_UTF8, 0, name, -1, s.exe, sizeof(s.exe) - 1, nullptr, nullptr);
    strncpy(s.api, api, sizeof(s.api) - 1);
    s.heartbeat = now;
    return true;
}

void StatusWriter::SetMessage(const char* fmt, ...) {
    if (!slot_) return;
    char buf[sizeof(slot_->message)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    memcpy(slot_->message, buf, sizeof buf);
}

void StatusWriter::Touch() {
    if (slot_) slot_->heartbeat = GetTickCount();
}

void StatusWriter::Close() {
    if (slot_) { InterlockedExchange(&slot_->pid, 0); slot_ = nullptr; }
    if (block_) { UnmapViewOfFile(block_); block_ = nullptr; }
    if (map_) { CloseHandle(map_); map_ = nullptr; }
}

const StatusBlock* StatusReader::Get() {
    if (!block_) {
        map_ = CreateOpenMapping(false);
        if (!map_) return nullptr;
        block_ = (StatusBlock*)MapViewOfFile(map_, FILE_MAP_READ, 0, 0, sizeof(StatusBlock));
        if (!block_) { CloseHandle(map_); map_ = nullptr; return nullptr; }
    }
    return block_->magic == kStatusMagic ? block_ : nullptr;
}

StatusReader::~StatusReader() {
    if (block_) UnmapViewOfFile(block_);
    if (map_) CloseHandle(map_);
}

const char* NrStateText(uint32_t s) {
    switch ((NrState)s) {
    case NrState::Idle: return "Waiting for frames";
    case NrState::Running: return "DLSS 5 active";
    case NrState::Bypassed: return "Off (bypassed)";
    case NrState::MissingDll: return "nvngx_dlssnr.dll not found";
    case NrState::InitFailed: return "NGX init failed";
    case NrState::FeatureFailed: return "NR feature creation failed";
    case NrState::EvalFailed: return "NR evaluation failed";
    case NrState::Unsupported: return "Unsupported API / format";
    }
    return "?";
}

} // namespace nvr
