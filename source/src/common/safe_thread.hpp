// Neural Rendering VR - GPL-3.0-or-later
// Background work inside a game's process: an error there (out of memory, a thread that can't
// start) must never end the game - it is logged, `on_fail` puts the state right, the game goes on.
#pragma once
#include <exception>
#include <thread>
#include <utility>
#include "log.hpp"

namespace nvr {

template <class F, class G>
bool SafeDetach(const char* what, F&& fn, G&& on_fail) {
    try {
        std::thread([what, fn = std::forward<F>(fn), on_fail]() mutable {
            try {
                fn();
            } catch (const std::exception& e) {
                Log("%s: stopped by an error (%s) - the game goes on", what, e.what());
                try { on_fail(); } catch (...) {}
            } catch (...) {
                Log("%s: stopped by an error - the game goes on", what);
                try { on_fail(); } catch (...) {}
            }
        }).detach();
        return true;
    } catch (...) {
        Log("%s: could not start (no thread) - the game goes on", what);
        try { on_fail(); } catch (...) {}
        return false;
    }
}

template <class F>
bool SafeDetach(const char* what, F&& fn) {
    return SafeDetach(what, std::forward<F>(fn), [] {});
}

} // namespace nvr
