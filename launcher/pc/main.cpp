// The Windows launcher: choose the disc image, set up, play, make the Android game pack, settings.
// The look of the South Park launcher (SDL + Dear ImGui, design 1280x800). The work is done by
// launcher/dm2gclauncher.py, run with the bundled Python; this program only shows it.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <SDL3/SDL.h>

#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"

namespace {

constexpr ImU32 rgba(uint32_t rgb, int a = 255) { return IM_COL32(rgb >> 16, (rgb >> 8) & 255, rgb & 255, a); }
constexpr uint32_t Yellow = 0xFFC93C, Ink = 0x0C1430, White = 0xFFFFFF, Soft = 0xC3D0EC, Green = 0x58D68D;
constexpr float BODY = 22, SMALL = 18, BIG = 36, TITLE = 76;

SDL_Window* window = nullptr;
SDL_Renderer* renderer = nullptr;
ImFont* font = nullptr;
float S = 1;   // screen pixels per design unit
std::string root, data;   // the install folder (this program's), and root/userdata

enum class Screen { Home, Settings };
Screen screen = Screen::Home;
bool quit = false, back = false, advanced = false;
std::string group = "Picture";

// ---------------------------------------------------------------- text and files

std::wstring wide(const std::string& s) {
    std::wstring w(MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), (int)w.size());
    return w;
}

// launcher.ini in the data folder: disc=, volume=, scale=, cpu_tl=
std::map<std::string, std::string> config;
bool config_error = false;   // a setting could not be written: said once in a message
std::string conf(const std::string& k, const std::string& def = "") { auto i = config.find(k); return i == config.end() ? def : i->second; }

void load_config() {
    config.clear();
    FILE* f = _wfopen(wide(data + "/launcher.ini").c_str(), L"rb");
    if (!f) return;
    char line[4096];
    while (fgets(line, sizeof line, f)) {
        std::string s = line;
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        const size_t eq = s.find('=');
        if (eq != std::string::npos) config[s.substr(0, eq)] = s.substr(eq + 1);
    }
    fclose(f);
}

void save_config() {
    CreateDirectoryW(wide(data).c_str(), nullptr);
    const std::string path = data + "/launcher.ini";
    FILE* f = _wfopen(wide(path + ".new").c_str(), L"wb");
    if (!f) { config_error = true; return; }
    for (const auto& [k, v] : config) fprintf(f, "%s=%s\n", k.c_str(), v.c_str());
    if (fclose(f) != 0 || !MoveFileExW(wide(path + ".new").c_str(), wide(path).c_str(), MOVEFILE_REPLACE_EXISTING))
        config_error = true;
}

void set(const std::string& k, const std::string& v) { config[k] = v; save_config(); }

// ---------------------------------------------------------------- the message box

struct Box { std::string title, text, yes, no; std::function<void()> on_yes; };
std::optional<Box> box;
void tell(const std::string& title, const std::string& text) { box = Box{ title, text, "OK", "", {} }; }

// ---------------------------------------------------------------- slow work: dm2gclauncher.py on its own thread

struct Job {
    std::string label;
    std::thread thread;
    std::atomic<bool> finished{ false };
    std::mutex lock;
    std::string last;     // its newest line of output
    std::string output;   // all of it, for an error
    float part = -1;      // a download's done part, from "  name: 40% of 191 MB"
    int code = -1;
    std::function<void(Job&)> then;   // on the window thread
};
std::unique_ptr<Job> job;

std::wstring quote(const std::wstring& a) {   // the MSVCRT rules for one argument
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring q = L"\"";
    size_t slashes = 0;
    for (wchar_t c : a) {
        if (c == L'\\') { slashes++; continue; }
        q.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        q += c;
    }
    q.append(slashes * 2, L'\\');
    return q + L"\"";
}

// Runs the bundled Python on dm2gclauncher.py with args, no console window; returns its exit code.
int run(Job& j, const std::vector<std::string>& args) {
    // -X utf8: its messages come back as UTF-8 whatever the system's code page
    std::wstring cmd = quote(wide(root + "/python/Dave Mirra 2 GC.exe")) + L" -I -X utf8 " + quote(wide(root + "/launcher/dm2gclauncher.py"));
    for (const auto& a : args) cmd += L" " + quote(wide(a));
    SECURITY_ATTRIBUTES sa{ sizeof sa, nullptr, TRUE };
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = si.hStdError = wr;
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, wide(root).c_str(), &si, &pi);
    CloseHandle(wr);
    CloseHandle(nul);
    if (!ok) {
        CloseHandle(rd);
        std::lock_guard<std::mutex> g(j.lock);
        j.output = "The bundled Python could not be started (" + std::to_string(GetLastError()) + "). Unpack the launcher again.";
        return -1;
    }
    std::string pending;
    char buf[4096];
    DWORD got;
    while (ReadFile(rd, buf, sizeof buf, &got, nullptr) && got) {
        pending.append(buf, got);
        size_t nl;
        while ((nl = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, nl);
            pending.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            std::lock_guard<std::mutex> g(j.lock);
            j.output += line + "\n";
            if (j.output.size() > 64 * 1024) j.output.erase(0, j.output.size() - 32 * 1024);
            const size_t pc = line.find("% of ");
            if (pc != std::string::npos) {
                size_t b = pc;
                while (b > 0 && isdigit((unsigned char)line[b - 1])) b--;
                j.part = b < pc ? atoi(line.c_str() + b) / 100.0f : -1;
            } else {
                j.part = -1;
            }
            if (!line.empty()) j.last = line;
        }
    }
    {
        std::lock_guard<std::mutex> g(j.lock);
        if (!pending.empty()) j.output += pending;
    }
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)code;
}

void start(const std::string& label, std::vector<std::string> args, std::function<void(Job&)> then) {
    if (job) return;
    job = std::make_unique<Job>();
    job->label = label;
    job->then = std::move(then);
    Job* j = job.get();
    j->thread = std::thread([j, args] { j->code = run(*j, args); j->finished = true; });
}

void finish_job() {
    if (!job || !job->finished) return;
    job->thread.join();
    std::unique_ptr<Job> done = std::move(job);
    if (done->then) done->then(*done);
}

// the last lines of a job's output, for a message
std::string tail(Job& j, int lines = 6) {
    std::lock_guard<std::mutex> g(j.lock);
    std::string t = j.output;
    while (!t.empty() && t.back() == '\n') t.pop_back();
    size_t at = t.size();
    for (int n = 0; n < lines; n++) {
        const size_t nl = at ? t.rfind('\n', at - 1) : std::string::npos;
        if (nl == std::string::npos) return t;
        at = nl;
    }
    return t.substr(at + 1);
}

// ---------------------------------------------------------------- the game's state

enum class State { NoDisc, Checking, NotBuilt, Ready, BadDisc };
State state = State::Checking;
std::string state_note;
bool pack_here() {   // the Android game pack's zip is in the game folder (one file check a frame)
    const DWORD a = GetFileAttributesW(wide(data + "\\game\\Dave Mirra 2 GC - Android game pack.zip").c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

std::vector<std::string> base() { return { "--root", data, "--disc", conf("disc") }; }

void check() {
    if (conf("disc").empty()) { state = State::NoDisc; return; }
    state = State::Checking;
    std::vector<std::string> a = { "status" };
    for (auto& x : base()) a.push_back(x);
    start("Checking your disc image", a, [](Job& j) {
        state = j.code == 0 ? State::Ready : j.code == 4 ? State::NotBuilt : State::BadDisc;
        state_note = j.code == 0 || j.code == 4 ? "" : tail(j, 3);    });
}

void open_folder(const std::string& path) { ShellExecuteW(nullptr, L"open", wide(path).c_str(), nullptr, nullptr, SW_SHOWNORMAL); }

void failed(const std::string& what, Job& j) {
    std::string t = tail(j);
    box = Box{ what, t.empty() ? "It stopped with code " + std::to_string(j.code) + "." : t, "OK", "", {} };
}

void set_up() {
    std::vector<std::string> a = { "prepare" };
    for (auto& x : base()) a.push_back(x);
    a.push_back("--accept-downloads");
    start("Setting up the game", a, [](Job& j) {
        if (j.code != 0) failed("Not set up", j);
        check();
    });
}

void ask_set_up() {
    box = Box{ "Set up the game",
               "The game's code is translated from your disc and built on this PC, in about a minute. The first time, "
               "the build tools are downloaded from GitHub: the llvm-mingw C compiler and SDL3 (about 200 MB).",
               "Set up", "Cancel", set_up };
}

void play() {
    std::vector<std::string> a = { "run" };
    for (auto& x : base()) a.push_back(x);
    a.insert(a.end(), { "--", "--volume", conf("volume", "2"), "--scale", conf("scale", "2") });
    if (conf("cpu_tl") == "1") a.push_back("--cpu-tl");
    SDL_HideWindow(window);
    start("Playing", a, [](Job& j) {
        SDL_ShowWindow(window);
        SDL_RaiseWindow(window);
        if (j.code == 1) box = Box{ "The game stopped with an error", "The reason is at the end of last-run.log.", "Open the folder", "OK", [] { open_folder(data); } };
        else if (j.code == 4) { tell("Set the game up again", "The game is not built for this disc yet."); check(); }
        else if (j.code != 0) failed("The game could not start", j);
    });
}

void make_pack(bool download) {
    std::vector<std::string> a = { "android-pack" };
    for (auto& x : base()) a.push_back(x);
    if (download) a.push_back("--accept-downloads");   // only after a yes in ask_pack: a broken NDK then fails, never downloads unasked
    start("Making the Android game pack", a, [](Job& j) {
        if (j.code != 0) { failed("No game pack made", j); return; }        box = Box{ "Android game pack made",
                   "\"Dave Mirra 2 GC - Android game pack.zip\" is in the game folder. Press Install on phone to put it on a phone "
                   "plugged in by USB, or copy it to your phone and import it in the app. "
                   "It holds your game: never share it.",
                   "Open the folder", "OK", [] { open_folder(data + "/game"); } };
    });
}

// The first pack downloads the Android NDK: Google's terms come with it, so ask first.
// dm2gclauncher.py's NDK_SHA256: a new pin is a new download, asked for again (test_launcher.py checks they match)
constexpr const char* NDK_SHA256 = "b830098aaf18b67a42eb831c404e15e5f2990a474f054ac145b0bc957ac6d729";

bool ndk_here() {
    FILE* f = _wfopen(wide(data + "\\tools\\ndk\\pin.txt").c_str(), L"rb");
    if (!f) return false;
    char pin[80] = {};
    fread(pin, 1, sizeof pin - 1, f);
    fclose(f);
    return std::string(pin) == NDK_SHA256 &&   // the same three files install_ndk checks
           GetFileAttributesW(wide(data + "\\tools\\ndk\\source.properties").c_str()) != INVALID_FILE_ATTRIBUTES &&
           GetFileAttributesW(wide(data + "\\tools\\ndk\\toolchains\\llvm\\prebuilt\\windows-x86_64\\bin\\clang.exe").c_str()) != INVALID_FILE_ATTRIBUTES;
}

void ask_pack() {
    if (ndk_here()) { make_pack(false); return; }
    box = Box{ "Make the Android game pack",
               "The game is built for phones and packed with your disc image (a 1.4 GB zip). The first time, the Android NDK's "
               "compiler is downloaded from Google (about 730 MB, 2 GB unpacked). Downloading it means you accept the Android "
               "Software Development Kit License Agreement: developer.android.com/studio/terms",
               "Download and make", "Cancel", [] { make_pack(true); } };
}

// Install on phone: the app and the game pack over USB with Google's adb, downloaded the first time after a yes.
constexpr const char* ADB_SHA256 = "89d108360a3bf2924d3bea837239edaccc22fd6ff5befd3787c4348a9fe4f09d";   // dm2gclauncher.py's
bool phone_done = false;   // installed on a phone since the launcher started

bool adb_here() {   // the files install_adb checks
    FILE* f = _wfopen(wide(data + "\\tools\\platform-tools\\pin.txt").c_str(), L"rb");
    if (!f) return false;
    char pin[80] = {};
    fread(pin, 1, sizeof pin - 1, f);
    fclose(f);
    if (std::string(pin) != ADB_SHA256) return false;
    for (const char* n : { "adb.exe", "AdbWinApi.dll", "AdbWinUsbApi.dll", "NOTICE.txt", "source.properties" }) {
        const DWORD a = GetFileAttributesW(wide(data + "\\tools\\platform-tools\\" + n).c_str());
        if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_DIRECTORY)) return false;
    }
    return true;
}

void install_phone(bool download) {
    std::vector<std::string> a = { "install-phone", "--root", data };
    if (download) a.push_back("--accept-downloads");   // only after a yes in ask_phone
    start("Installing on your phone", a, [](Job& j) {
        if (j.code != 0) { failed("Not installed on the phone", j); return; }
        phone_done = true;
        tell("Installed on your phone", "The app on the phone is importing the game pack now. Keep the phone unlocked "
                                        "until it says the pack is imported, then you can unplug it and play.");
    });
}

void ask_phone() {
    const bool dl = !adb_here();
    std::string text = "Plug the phone in with a USB cable. On the phone: Settings > About phone, tap Build number 7 times; "
                       "then Settings > System > Developer options, turn on USB debugging. Tap Allow when the phone asks. "
                       "Copying the game pack takes about 2 minutes; the phone needs about 3 GB free.";
    if (dl) text += " The first time, Google's adb tool is downloaded (8 MB). Downloading it means you accept the Android "
                    "Software Development Kit License Agreement: developer.android.com/studio/terms";
    box = Box{ "Install on your phone", text, dl ? "Download and install" : "Install", "Cancel", [dl] { install_phone(dl); } };
}

// The disc picker runs on its own thread; its answer comes back here.
std::mutex picked_lock;
std::optional<std::string> picked;

void choose_disc() {
    static const SDL_DialogFileFilter filters[] = { { "GameCube disc image", "iso" } };
    SDL_ShowOpenFileDialog([](void*, const char* const* files, int) {
        if (files && files[0]) { std::lock_guard<std::mutex> g(picked_lock); picked = files[0]; }
    }, nullptr, window, filters, 1, nullptr, false);
}

// ---------------------------------------------------------------- drawing

float noise(int i) { const float v = std::sin(i * 127.1f) * 43758.547f; return v - std::floor(v); }

// As the Android app's: a night sky, twinkling stars, a moon, two rows of hills, darker on the left.
void draw_background(ImDrawList* d, ImVec2 size) {
    const float w = size.x, h = size.y, t = SDL_GetTicks() / 1000.0f;
    d->AddRectFilledMultiColor({ 0, 0 }, size, rgba(0x0B1334), rgba(0x101B47), rgba(0x4A78BE), rgba(0x35609F));
    for (int i = 0; i < 70; i++)
        d->AddCircleFilled({ noise(i) * w, noise(i + 500) * h * 0.5f }, (0.7f + noise(i + 900)) * S, rgba(White, 60 + int(60 * (1 + std::sin(t * 1.3f + i)))));
    const ImVec2 moon{ w * 0.80f, h * 0.20f };
    for (int i = 24; i > 0; i--) d->AddCircleFilled(moon, (44 + i * 5) * S, rgba(0xFFE9A8, 4), 64);
    d->AddCircleFilled(moon, 44 * S, rgba(0xFFEFC2), 64);
    const auto hill = [&](float base, float swing, float phase, ImU32 color) {
        const int steps = 48;
        const auto y = [&](int i) { return h * base + std::sin(i * 6.5f / steps + phase) * swing * S; };
        d->Flags &= ~ImDrawListFlags_AntiAliasedFill;   // no seams between the slices
        for (int i = 0; i < steps; i++) {
            const float a = w * i / steps, b = w * (i + 1) / steps;
            d->AddQuadFilled({ a, y(i) }, { b + 1, y(i + 1) }, { b + 1, h }, { a, h }, color);
        }
        d->Flags |= ImDrawListFlags_AntiAliasedFill;
    };
    hill(0.78f, 26, 0.6f, rgba(0x2C4F8E));
    hill(0.88f, 18, 3.4f, rgba(0x1C3A6E));
    d->AddRectFilledMultiColor({ 0, 0 }, { w * 0.72f, h }, rgba(0x081030, 240), rgba(0x081030, 0), rgba(0x081030, 0), rgba(0x081030, 240));
}

ImVec2 text_size(float size, const std::string& text, float wrap = 0) { return font->CalcTextSizeA(size * S, FLT_MAX, wrap, text.c_str()); }

// A shape that reacts to mouse, keys and gamepad. "strong": the yellow one.
bool button(const char* id, const std::string& text, ImVec2 size, float fsize, bool strong = false, bool on = false, bool enabled = true) {
    ImGui::BeginDisabled(!enabled);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton(id, size, ImGuiButtonFlags_EnableNav);   // keys and gamepad reach it
    const bool hot = ImGui::IsItemHovered(), held = ImGui::IsItemActive();
    ImGui::EndDisabled();
    ImDrawList* d = ImGui::GetWindowDrawList();
    const ImVec2 end{ at.x + size.x, at.y + size.y };
    const float round = std::min(size.y * 0.32f, 18 * S);
    const bool filled = strong || on;
    const int alpha = enabled ? 255 : 90;
    d->AddRectFilled(at, end, filled ? rgba(held ? 0xE5AE1F : hot ? 0xFFD766 : Yellow, alpha) : rgba(White, held ? 70 : hot ? 52 : 30), round);
    if (!filled) d->AddRect(at, end, rgba(White, 46), round, 0, S);
    if (ImGui::IsItemFocused() && GImGui->NavCursorVisible)   // where the gamepad or the keys are
        d->AddRect({ at.x - 4 * S, at.y - 4 * S }, { end.x + 4 * S, end.y + 4 * S }, rgba(0x8FD3FF), round + 4 * S, 0, 3 * S);
    const ImVec2 t = text_size(fsize, text);
    d->PushClipRect(at, end, true);
    d->AddText(font, fsize * S, { std::max(at.x + 10 * S, at.x + (size.x - t.x) / 2), at.y + (size.y - t.y) / 2 },
               filled ? rgba(Ink, enabled ? 255 : 160) : rgba(White, alpha), text.c_str());
    d->PopClipRect();
    return pressed && enabled;
}

void label(float size, const std::string& text, ImU32 color, float wrap = 0) {
    ImGui::PushFont(font, size * S);
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    if (wrap > 0) ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap);
    ImGui::TextUnformatted(text.c_str());
    if (wrap > 0) ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

void begin(const char* name) {
    ImGui::SetNextWindowPos({ 0, 0 });
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
    ImGui::Begin(name, nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground |
                                    ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollWithMouse);
}

// ---------------------------------------------------------------- screens

// How it all goes, beside the buttons; the step the player is on is yellow.
void steps() {
    static const char* const text[] = {
        "Choose your disc image: your own .iso of the USA GameCube release.",
        "Press Set up. The game is built on this PC in about a minute.",
        "Press Play to play here, or Make Android game pack for a phone.",
        "Press Install on phone with the phone plugged in (USB debugging on). Or copy the zip to the phone yourself.",
        "The app imports the pack. A zip you copied yourself: press Import in the app and pick it.",
        "Play on your phone.",
    };
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    const float wide_ = 520 * S, x = size.x - wide_ - 64 * S, top = size.y * 0.5f - 56 * S;
    if (x < 680 * S) return;   // no room beside the buttons
    // ticked: what the launcher can see done. Step 4 only by Install on phone; the import and play happen on the phone, never ticked.
    const bool disc_ok = state == State::NotBuilt || state == State::Ready;   // checked, not only picked
    const bool done[6] = { disc_ok, state == State::Ready, disc_ok && pack_here(), phone_done, false, false };
    int now = state == State::Checking ? -1 : 0;
    while (now >= 0 && now < 4 && done[now]) now++;
    ImDrawList* d = ImGui::GetWindowDrawList();
    d->ChannelsSplit(2);   // the panel goes behind, sized to its text once that is laid out
    d->ChannelsSetCurrent(1);
    ImGui::SetCursorPos({ x + 28 * S, top + 22 * S });
    label(BODY, "How it works", rgba(White));
    float y = top + 70 * S;
    for (int i = 0; i < 6; i++) {
        const ImVec2 c{ x + 44 * S, y + 13 * S };
        if (done[i]) {
            d->AddCircleFilled(c, 14 * S, rgba(Green));
            const ImVec2 tick[] = { { c.x - 6 * S, c.y }, { c.x - 2 * S, c.y + 5 * S }, { c.x + 6 * S, c.y - 5 * S } };
            d->AddPolyline(tick, 3, rgba(Ink), ImDrawFlags_None, 3 * S);
        } else {
            d->AddCircleFilled(c, 14 * S, rgba(i == now ? Yellow : Soft, i == now ? 255 : 60));
            const std::string n = std::to_string(i + 1);
            d->AddText(font, SMALL * S, { c.x - text_size(SMALL, n).x / 2, c.y - text_size(SMALL, n).y / 2 }, rgba(i == now ? Ink : White), n.c_str());
        }
        ImGui::SetCursorPos({ x + 72 * S, y });
        label(SMALL, text[i], rgba(i == now ? White : Soft), wide_ - 100 * S);
        y = std::max(y + 36 * S, ImGui::GetCursorPosY() + 10 * S);
    }
    d->ChannelsSetCurrent(0);
    d->AddRectFilled({ x, top }, { x + wide_, y + 12 * S }, rgba(Ink, 150), 16 * S);
    d->ChannelsMerge();
}

void home() {
    begin("home");
    const float h = ImGui::GetIO().DisplaySize.y, left = 72 * S, wide_ = 560 * S;
    float y = h * 0.5f - 270 * S;
    ImGui::SetCursorPos({ left, y });
    label(TITLE, "Dave Mirra Freestyle BMX 2", rgba(White), 900 * S);
    y = ImGui::GetCursorPosY();
    ImGui::SetCursorPos({ left + 4 * S, y });
    label(BIG, "GameCube", rgba(Yellow));
    y += 70 * S;

    const bool busy = job != nullptr;
    std::string line, detail;
    uint32_t dot = Yellow;
    float part = -1;
    if (busy) {
        std::lock_guard<std::mutex> g(job->lock);
        line = job->label + "...";
        detail = job->last;
        part = job->part;
        dot = Soft;
    } else if (state == State::NoDisc) {
        line = "First step: choose your disc image";
        detail = "Your own copy of the USA GameCube release (GBXE51), as a full .iso dump.";
    } else if (state == State::NotBuilt) {
        line = "Set it up: the game is built from your disc";
    } else if (state == State::Ready) {
        line = "Ready to play";
        dot = Green;
    } else if (state == State::BadDisc) {
        line = "This disc image cannot be used";
        detail = state_note;
    } else {
        line = "Checking...";
        dot = Soft;
    }
    ImGui::GetWindowDrawList()->AddCircleFilled({ left + 12 * S, y + 14 * S }, 7 * S, rgba(dot));
    ImGui::SetCursorPos({ left + 32 * S, y });
    label(BODY, line, rgba(White));
    y += 36 * S;
    if (!detail.empty()) {
        ImGui::SetCursorPos({ left, y });
        label(SMALL, detail, rgba(Soft), wide_);
        y = ImGui::GetCursorPosY();
    }
    y += 16 * S;

    ImGui::SetCursorPos({ left, y });
    const char* main = state == State::Ready ? "Play" : state == State::NotBuilt ? "Set up" : "Choose disc image";
    if (button("main", main, { wide_, 92 * S }, BIG, true, false, !busy && state != State::Checking)) {
        if (state == State::Ready) play();
        else if (state == State::NotBuilt) ask_set_up();
        else choose_disc();
    }
    ImGui::SetItemDefaultFocus();
    if (ImGuiContext& g = *GImGui; g.NavId == 0 && g.OpenPopupStack.empty()) ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
    const float half = (wide_ - 16 * S) / 2, tall = 60 * S;
    y += 110 * S;
    ImGui::SetCursorPos({ left, y });
    if (button("settings", "Settings", { wide_, tall }, BODY, false, false, !busy)) screen = Screen::Settings;
    y += tall + 16 * S;
    ImGui::SetCursorPos({ left, y });
    if (button("pack", "Make Android game pack", { half, tall }, BODY, false, false, !busy && state == State::Ready)) ask_pack();
    ImGui::SameLine(0, 16 * S);
    if (button("disc", "Change disc image", { half, tall }, BODY, false, false, !busy && state != State::NoDisc)) choose_disc();
    y += tall + 16 * S;
    ImGui::SetCursorPos({ left, y });
    if (button("phone", "Install on phone (USB)", { wide_, tall }, BODY, false, false, !busy && state == State::Ready && pack_here())) ask_phone();
    y += tall + 24 * S;
    if (busy) {   // a bar: the download's part, or a moving piece
        const ImVec2 a{ left, y }, b{ left + wide_, y + 8 * S };
        ImDrawList* d = ImGui::GetWindowDrawList();
        d->AddRectFilled(a, b, rgba(White, 40), 4 * S);
        float from = 0, to = part;
        if (part < 0) { from = 0.75f * (0.5f + 0.5f * std::sin(SDL_GetTicks() / 500.0f)); to = from + 0.25f; }
        d->AddRectFilled({ a.x + wide_ * from, a.y }, { a.x + wide_ * std::min(1.0f, to), b.y }, rgba(Yellow), 4 * S);
    }
    steps();
    ImGui::SetCursorPos({ left, h - 52 * S });
    label(SMALL, "Fan project. No game data included.", rgba(White, 235));
    ImGui::SetCursorPos({ ImGui::GetIO().DisplaySize.x - 174 * S, 36 * S });
    if (button("quit", "Quit", { 110 * S, 52 * S }, BODY, false, false, !busy)) quit = true;
    ImGui::End();
}

void heading(const char* text) {
    ImGui::SetCursorPos({ 64 * S, 44 * S });
    if (button("back", "Back", { 110 * S, 52 * S }, BODY)) back = true;
    ImGui::SetCursorPos({ 200 * S, 47 * S });
    label(BIG, text, rgba(White));
}

// a setting's name and help, then its choices side by side (the chosen one yellow)
void choices(const char* id, const std::string& name, const std::string& help, const std::vector<std::pair<std::string, std::string>>& list,
             const std::string& key, const std::string& def, float wide_) {
    ImGui::PushID(id);
    label(BODY, name, rgba(White));
    label(SMALL, help, rgba(Soft), wide_);
    ImGui::Dummy({ 1, 6 * S });
    const std::string now = conf(key, def);
    for (size_t i = 0; i < list.size(); i++) {
        ImGui::PushID((int)i);
        if (i > 0) ImGui::SameLine(0, 8 * S);
        if (button("c", list[i].first, { text_size(BODY, list[i].first).x + 36 * S, 48 * S }, BODY, false, now == list[i].second)) set(key, list[i].second);
        ImGui::PopID();
    }
    ImGui::Dummy({ 1, 20 * S });
    ImGui::PopID();
}

void settings_screen() {
    begin("settings");
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    heading("Settings");
    ImGui::SetCursorPos({ 64 * S, 124 * S });
    for (const char* g : { "Picture", "Game" }) {
        ImGui::PushID(g);
        if (button("page", g, { text_size(BODY, g).x + 56 * S, 52 * S }, BODY, false, group == g)) group = g;
        if (std::string(g) == "Picture") ImGui::SetItemDefaultFocus();
        ImGui::PopID();
        ImGui::SameLine(0, 10 * S);
    }
    const std::string more = advanced ? "Fewer options" : "More options";
    const float more_wide = text_size(BODY, more).x + 44 * S;
    ImGui::SetCursorPos({ size.x - 64 * S - more_wide, 124 * S });
    if (button("more", more, { more_wide, 52 * S }, BODY)) advanced = !advanced;

    ImGui::SetCursorPos({ 64 * S, 194 * S });
    ImGui::PushStyleColor(ImGuiCol_ChildBg, rgba(0x081030, 170));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 16 * S);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, { 28 * S, 24 * S });
    ImGui::BeginChild(("page" + group).c_str(), { size.x - 128 * S, size.y - 194 * S - 40 * S }, ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened);
    const float wide_ = ImGui::GetContentRegionAvail().x;
    if (group == "Picture") {
        choices("scale", "Internal resolution", "How sharp the 3D is drawn. 1x is the GameCube's own (640x448). Higher is sharper and needs a faster graphics card.",
                { { "1x (original)", "1" }, { "2x (default)", "2" }, { "3x", "3" }, { "4x", "4" } }, "scale", "2", wide_);
        if (advanced)
            choices("tl", "3D transform and lighting", "Graphics card: the default, lighter on the processor. Processor: the older path, for comparing a picture problem.",
                    { { "Graphics card", "0" }, { "Processor", "1" } }, "cpu_tl", "0", wide_);
    } else {
        label(BODY, "Volume", rgba(White));
        label(SMALL, "The game's sound, from 0 to 10.", rgba(Soft), wide_);
        ImGui::Dummy({ 1, 6 * S });
        int place = std::clamp(atoi(conf("volume", "2").c_str()), 0, 10);
        ImGui::PushFont(font, BODY * S);
        ImGui::SetNextItemWidth(std::min(wide_, 460 * S));
        if (ImGui::SliderInt("##volume", &place, 0, 10, "%d", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput)) set("volume", std::to_string(place));
        ImGui::PopFont();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    ImGui::End();
}

void message_box() {
    static std::optional<Box> shown;
    if (box) {
        shown = std::move(box);
        box.reset();
        ImGui::OpenPopup("message");
    }
    if (!shown) return;
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    const float wide_ = 680 * S;
    ImGui::SetNextWindowPos({ size.x / 2, size.y / 2 }, ImGuiCond_Always, { 0.5f, 0.5f });
    ImGui::SetNextWindowSize({ wide_, 0 });
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, { 36 * S, 32 * S });
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, { 12 * S, 18 * S });
    std::function<void()> act;
    if (ImGui::BeginPopupModal("message", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings)) {
        label(BIG, shown->title, rgba(White), wide_ - 72 * S);
        label(BODY, shown->text, rgba(Soft), wide_ - 72 * S);
        bool shut = back;
        back = false;
        const float yes_wide = std::max(220 * S, text_size(BODY, shown->yes).x + 48 * S);
        if (button("yes", shown->yes, { yes_wide, 58 * S }, BODY, true)) {
            act = shown->on_yes;
            shut = true;
        }
        ImGui::SetItemDefaultFocus();
        if (!shown->no.empty()) {
            ImGui::SameLine(0, 14 * S);
            if (button("no", shown->no, { 160 * S, 58 * S }, BODY)) shut = true;
        }
        if (shut) {
            ImGui::CloseCurrentPopup();
            shown.reset();
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar(2);
    if (act) act();
}

void style() {
    ImGuiStyle& st = ImGui::GetStyle() = ImGuiStyle();
    st.FrameRounding = st.PopupRounding = st.GrabRounding = 12 * S;
    st.WindowRounding = 22 * S;
    st.FramePadding = { 14 * S, 12 * S };
    st.ItemSpacing = { 8 * S, 8 * S };
    st.WindowBorderSize = st.ChildBorderSize = 0;
    st.PopupBorderSize = S;
    st.GrabMinSize = 28 * S;
    const auto color = [&](ImGuiCol c, ImU32 v) { st.Colors[c] = ImGui::ColorConvertU32ToFloat4(v); };
    color(ImGuiCol_Text, rgba(White));
    color(ImGuiCol_PopupBg, rgba(0x14204A, 250));
    color(ImGuiCol_Border, rgba(White, 50));
    color(ImGuiCol_ModalWindowDimBg, rgba(0x050A1E, 170));
    color(ImGuiCol_FrameBg, rgba(White, 28)); color(ImGuiCol_FrameBgHovered, rgba(White, 48)); color(ImGuiCol_FrameBgActive, rgba(White, 60));
    color(ImGuiCol_SliderGrab, rgba(Yellow)); color(ImGuiCol_SliderGrabActive, rgba(0xFFD766));
    color(ImGuiCol_NavCursor, rgba(0x8FD3FF));
}

void set_scale() {
    int w = 0, h = 0;
    SDL_GetRenderOutputSize(renderer, &w, &h);
    const float next = std::clamp(std::min(w / 1280.0f, h / 800.0f), 0.5f, 4.0f);
    if (std::fabs(next - S) < 0.01f && font) return;
    S = next;
    style();
}

}  // namespace

int main(int, char**) {
    const char* basep = SDL_GetBasePath();   // ends in a separator
    root = basep ? basep : ".\\";
    while (!root.empty() && (root.back() == '\\' || root.back() == '/')) root.pop_back();
    data = root + "\\userdata";
    load_config();

    SDL_SetHint(SDL_HINT_APP_NAME, "Dave Mirra 2 GC");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        MessageBoxW(nullptr, wide(SDL_GetError()).c_str(), L"Dave Mirra 2 GC", MB_ICONERROR);
        return 1;
    }
    const float ds = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    window = SDL_CreateWindow("Dave Mirra Freestyle BMX 2 (GameCube)", int(1280 * (ds > 0 ? ds : 1)), int(800 * (ds > 0 ? ds : 1)),
                              SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    renderer = window ? SDL_CreateRenderer(window, nullptr) : nullptr;
    if (!renderer) {
        MessageBoxW(nullptr, wide(SDL_GetError()).c_str(), L"Dave Mirra 2 GC", MB_ICONERROR);
        return 1;
    }
    SDL_SetRenderVSync(renderer, 1);
    SDL_SetWindowMinimumSize(window, 800, 500);

    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    font = io.Fonts->AddFontFromFileTTF((root + "\\launcher\\Roboto-Medium.ttf").c_str(), 22.0f);
    if (!font) font = io.Fonts->AddFontDefault();
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);
    set_scale();
    check();

    while (!quit) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            ImGui_ImplSDL3_ProcessEvent(&e);
            if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
                if (job) tell("Please wait", "The launcher is still working. Close it when it is done.");
                else quit = true;
            }
            if (e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_ESCAPE) back = true;
            if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e.gbutton.button == SDL_GAMEPAD_BUTTON_EAST) back = true;
        }
        finish_job();
        if (config_error) {
            config_error = false;
            tell("A setting was not saved", "launcher.ini in " + data + " could not be written. Check that the folder can be written to.");
        }
        if (!job && !quit) {   // a disc picked while a job runs waits for it: its check must be of the new disc
            std::lock_guard<std::mutex> g(picked_lock);
            if (picked) {
                set("disc", *picked);
                picked.reset();
                check();
            }
        }
        if (SDL_GetWindowFlags(window) & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED)) { SDL_Delay(50); continue; }
        set_scale();
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        draw_background(ImGui::GetBackgroundDrawList(), io.DisplaySize);
        if (screen == Screen::Settings) ImGui::GetBackgroundDrawList()->AddRectFilled({ 0, 0 }, io.DisplaySize, rgba(0x0A1236, 165));
        if (screen == Screen::Home) home(); else settings_screen();
        const bool in_box = ImGui::IsPopupOpen("message");
        message_box();
        if (back && !in_box && screen == Screen::Settings) screen = Screen::Home;
        if (!in_box) back = false;
        ImGui::Render();
        SDL_SetRenderDrawColor(renderer, 11, 19, 52, 255);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        SDL_RenderPresent(renderer);
    }
    if (job) job->thread.join();   // quit is refused while a job runs; this is the safety net
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
