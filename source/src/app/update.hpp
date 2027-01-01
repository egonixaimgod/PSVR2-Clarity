// PSVR2 Clarity - GPL-3.0-or-later
// Is there a newer build on GitHub (APP_REPO's newest release, made by kiadas.sh: tag "build-008", file APP_ID.zip)?
// If the user says yes: fetched, compared with GitHub's own SHA-256 of it, unpacked next to the program, and the files
// are changed for the new ones. Windows lets a running program's files be renamed, so no helper script is needed: the
// old ones become *.regi, and the new program deletes them at its first start.
#pragma once
#include <windows.h>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace nvr::update {

enum class State : int { Idle, Checking, None, Found, Fetching, Ready, Failed };
struct View {
    State state = State::Idle;
    int build = 0;        // the newest one on GitHub
    int progress = 0;     // 0..100 while it is being fetched
    bool by_hand = false; // the user asked (the button): say it also when there is nothing new
    std::wstring error;
};

class Updater {
public:
    explicit Updater(HWND notify) : hwnd_(notify) {}
    View Get();
    void Check(bool by_hand); // these two work on a thread of their own and post kChanged to the window
    void Fetch();             // ...until the new files wait in the program's folder (State::Ready)
    bool Swap();              // on the window's thread, so that closing it cannot cut this in half. True: start the program again
private:
    HWND hwnd_;
    std::mutex m_;
    View v_;
    std::string sha_;
    std::vector<std::wstring> files_;
    void Set(const std::function<void(View&)>& f);
    void Fail(const std::wstring& why);
};
constexpr UINT kChanged = WM_APP + 32;

void CleanUp(); // what an update left behind: *.regi, the download

// ---- the parts (also used by the tests)
bool ParseRelease(const std::string& json, int& build, std::string& sha256);
bool Unzip(const std::string& zip, const std::wstring& to, std::vector<std::wstring>& files); // files: their paths under `to`
bool Complete(const std::wstring& dir, const std::vector<std::wstring>& files, int build);     // the whole program, and that build
bool SwapFiles(const std::wstring& from, const std::wstring& to, std::vector<std::wstring> files); // all of them, or none

} // namespace nvr::update
