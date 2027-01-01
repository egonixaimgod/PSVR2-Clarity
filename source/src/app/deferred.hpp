// Neural Rendering VR - GPL-3.0-or-later
//
// The panels are immediate-mode: a button reports its click while the window
// paints. Anything that opens a window or runs its own message loop - a file
// dialog, Explorer, the installer, a UAC prompt - must not run there: its
// message loop would paint the panel again in the middle of a paint, which
// crashed the app. Such actions are queued and run right after the paint.
#pragma once
#include <windows.h>
#include <functional>
#include <vector>

namespace nvr::ui {

constexpr UINT kRunDeferred = WM_APP + 9;

class Deferred {
public:
    void Later(std::function<void()> fn) { queue_.push_back(std::move(fn)); }
    // after EndPaint: ask the window to run the queue outside WM_PAINT
    void Schedule(HWND hwnd) {
        if (!queue_.empty() && !posted_) { posted_ = PostMessageW(hwnd, kRunDeferred, 0, 0) != 0; }
    }
    void Run() {
        posted_ = false;
        std::vector<std::function<void()>> now;
        now.swap(queue_);
        for (auto& fn : now) fn();
    }
private:
    std::vector<std::function<void()>> queue_;
    bool posted_ = false;
};

} // namespace nvr::ui
