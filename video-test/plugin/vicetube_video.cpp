// ViceTube video plugin (VISE native plugin, .asi).
//
// Plays a YouTube video (or a test file) with sound. The picture goes into a
// game picture named "vicetube_frame", so a Luau script can draw it on the TV
// (picture key = mm3_64("vicetube_frame"), texture = joaat("vicetube_frame")).
// The sound plays through Windows (WASAPI, shared mode).
//
// Events (from the Luau script, vise.events.emit):
//   vicetube.play   payload: {"url":"https://www.youtube.com/watch?v=..."}
//                        or  {"file":"clip.mp4"}  (a file in plugins\vicetube\)
//   vicetube.stop
//   vicetube.pause / vicetube.resume   (the game's pause menu is open / closed)
//   vicetube.look   payload: {"bright":0.6}   picture brightness (0.1 .. 1.5)
//   vicetube.search payload: {"q":"cats","thumbs":true}   YouTube search (15 results)
//   vicetube.prepare  (cache allowed) copies Windows Segoe UI fonts into scripts/vicetube_cache
//   vicetube.pad_watch payload: {"on":true}   read the controller for the phone app
//                   (DualSense / DS4 over USB or Bluetooth, Xbox-style pads)
//   vicetube.hello  (script loaded) -> vicetube.remote {"cmd":"address","url":".."}
//   vicetube.notv   (script found no TV for a queued video)
//   vicetube.volume payload: {"v":0.5} or {"step":0.1}   ViceTube volume (saved), answered with
//                   vicetube.remote {"cmd":"volume","v":..}
//   vicetube.space  payload: {"gain":1,"pan":0,"dull":0}   where the TV is from the camera:
//                   gain 0..1, pan -1 (left) .. 1 (right), dull 0..1 (far / other room)
// The sound is mixed to one speaker (the TV), panned, filtered like a TV
// speaker in a room, and gets duller with distance.
// Events it sends:
//   vicetube.results payload: {"q":"..","items":[{"id","title","channel","dur"}],"why":".."}
//   vicetube.thumb   payload: {"id":".."}   scripts/vicetube_cache/<id>.jpg is ready
//   vicetube.ready   payload: {"fonts":2}   fonts copied (after vicetube.prepare)
//   vicetube.pad     payload: {"btn":"up"|"down"|"left"|"right"|"accept"|"back"|"alt"|"extra"}
//                    or {"held":N} (bits: up,down,left,right,accept,back,alt,extra)  (while watching)
//   vicetube.remote  payload: {"cmd":"play","item":{..}} | pause | resume | stop | {"cmd":"address","url":".."}
//                    from the queue page (http://<this PC>:8742 on the home network, see remote_server.cpp)
//   vicetube.video  payload: {"state":"loading"|"playing"|"ended"|"stopped"|"error", "w":..,"h":..,"why":".."}
//
// YouTube links are turned into a direct video link by yt-dlp.exe (with
// deno.exe next to it), both in plugins\vicetube\. If Windows can't stream
// that link, yt-dlp downloads the video to %LOCALAPPDATA%\ViceTube\ first.
// Decoding uses Windows Media Foundation (part of Windows).
//
// Privacy: the direct video link is never logged (it holds the PC's address).

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <shlobj.h>
#include <urlmon.h>

#include <algorithm>
#include <cmath>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <vise.h>
#include "vise/game_ui.hpp"
#include "pad_input.hpp"
#include "remote_server.hpp"
#include "qrcodegen.hpp"
#include <shellapi.h>

namespace {

constexpr const char* kName = "vicetube-video";
constexpr const char* kVersion = "0.8.0";
constexpr const char* kAuthor = "ViceTube";
constexpr const char* kPicture = "vicetube_frame";
constexpr uint32_t kMaxW = 1024;
constexpr uint32_t kMaxH = 576;
constexpr size_t kMaxFrames = 45;       // video frames decoded ahead (~1.5 s)
constexpr double kAudioAhead = 2.0;     // seconds of sound decoded ahead (normal)
constexpr double kAudioHardCap = 12.0;  // never more than this
constexpr float kVolume = 1.0f;  // Windows mixer level; the ViceTube volume is g.volume

vise_str_view_t view(const char* s) { return vise_str_view_t{s, std::strlen(s)}; }

struct VFrame {
    std::vector<uint8_t> rgba;
    uint32_t w = 0, h = 0;
    LONGLONG ts = 0; // 100 ns
};

struct State {
    const vise_host_api_v1* host = nullptr;
    vise_handle_t tick{};
    vise_handle_t ev_play{};
    vise_handle_t ev_stop{};
    vise_handle_t ev_more[10]{};
    std::thread search;
    std::atomic<bool> search_cancel{false};
    std::wstring thumbs; // VODKA/scripts/vicetube_cache/
    vise_gameui_api_v1 ui{};
    bool ui_ok = false;

    std::wstring folder; // plugins\vicetube\ (with trailing slash)
    std::wstring data;   // %LOCALAPPDATA%\ViceTube\ (with trailing slash)

    std::thread worker;
    std::thread audio;
    std::atomic<bool> stop{false};
    std::atomic<bool> active{false};    // a video is loading or playing
    std::atomic<bool> decoding{false};  // decoder has a source open
    std::atomic<bool> eof{false};       // decoder reached the end
    std::atomic<bool> audio_done{false};

    // video frames waiting to be shown (decoder -> tick)
    std::mutex vmu;
    std::deque<VFrame> vq;
    uint32_t vw = 0, vh = 0;

    // sound waiting to be played (decoder -> audio thread)
    std::mutex amu;
    std::deque<float> aq;
    uint32_t arate = 0, ach = 0;
    std::atomic<bool> has_audio{false};
    std::atomic<bool> audio_ok{false};      // WASAPI running
    std::atomic<LONGLONG> audio_clock{-1};  // 100 ns, -1 = not started
    LONGLONG audio_first = -1;

    // clock without sound
    LARGE_INTEGER qpf{}, wall0{};
    LONGLONG wall_first = -1;
    bool wall_started = false;

    double since_upload = 1.0;
    bool sent_playing = false;

    std::atomic<bool> paused{false};
    std::atomic<LONGLONG> last_tick{0}; // QPC of the last game tick (ticks stop in the pause menu)
    LARGE_INTEGER pause_t0{};
    std::atomic<float> bright{0.35f};
    std::atomic<float> sp_gain{1.0f}, sp_pan{0.0f}, sp_dull{0.0f};
    std::atomic<float> volume{0.5f};   // ViceTube volume 0..1 (D-pad, queue page), kept in %LOCALAPPDATA%\ViceTube\volume.txt

    std::mutex msg_mu;
    std::vector<std::string> pending_events; // sent on the next tick
};

State g;

void log(vise_log_level_t lvl, const std::string& s)
{
    if (g.host && g.host->log) g.host->log(g.host->ctx, lvl, vise_str_view_t{s.c_str(), s.size()});
}

void queue_event(const std::string& json)
{
    std::lock_guard<std::mutex> lk(g.msg_mu);
    g.pending_events.push_back(json);
}

std::string json_escape(const std::string& s)
{
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += c; }
        else if ((unsigned char)c < 0x20) o += ' ';
        else o += c;
    }
    return o;
}

void queue_error(const std::string& why)
{
    queue_event("{\"state\":\"error\",\"why\":\"" + json_escape(why) + "\"}");
}

std::wstring widen(const std::string& s)
{
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

[[maybe_unused]] std::string narrow(const std::wstring& w)
{
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

// Tiny reader for {"key":"value"} (handles \" \\ \/ escapes).
std::string json_str(const std::string& j, const char* key)
{
    std::string k = std::string("\"") + key + "\"";
    auto p = j.find(k);
    if (p == std::string::npos) return {};
    p = j.find(':', p + k.size());
    if (p == std::string::npos) return {};
    p = j.find('"', p + 1);
    if (p == std::string::npos) return {};
    std::string out;
    for (size_t i = p + 1; i < j.size(); ++i) {
        char c = j[i];
        if (c == '"') return out;
        if (c == '\\' && i + 1 < j.size()) {
            char n = j[++i];
            if (n == 'u' && i + 4 < j.size()) {
                unsigned cp = (unsigned)std::strtoul(j.substr(i + 1, 4).c_str(), nullptr, 16);
                i += 4;
                if (cp < 0x80) out += (char)cp;
                else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3F)); }
                else { out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
                continue;
            }
            out += (n == 'n' ? '\n' : n == 't' ? '\t' : n);
        } else out += c;
    }
    return {};
}

double json_num(const std::string& j, const char* key, double fallback)
{
    std::string k = std::string("\"") + key + "\"";
    auto p = j.find(k);
    if (p == std::string::npos) return fallback;
    p = j.find(':', p + k.size());
    if (p == std::string::npos) return fallback;
    char* end = nullptr;
    double v = std::strtod(j.c_str() + p + 1, &end);
    if (end == j.c_str() + p + 1 || !std::isfinite(v)) return fallback;
    return v;
}

bool safe_file_name(const std::string& f)
{
    return !f.empty() && f.find_first_of("\\/:\"") == std::string::npos && f.find("..") == std::string::npos;
}

bool youtube_url(const std::string& u)
{
    static const char* ok[] = {"https://www.youtube.com/", "https://youtube.com/", "https://m.youtube.com/",
                               "https://music.youtube.com/", "https://youtu.be/"};
    if (u.size() > 300) return false;
    for (char c : u)
        if (c == '"' || c == ' ' || c == '\\' || (unsigned char)c < 0x21 || (unsigned char)c > 0x7E) return false;
    for (auto* p : ok)
        if (u.rfind(p, 0) == 0) return true;
    return false;
}

bool exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

template <class T> void release(T*& p) { if (p) { p->Release(); p = nullptr; } }

// ---------------------------------------------------------------------------
// Deno arrives in parts (deno.exe.part0, part1, ...); join them once.
// ---------------------------------------------------------------------------
void join_deno()
{
    std::wstring exe = g.folder + L"deno.exe";
    if (exists(exe) || !exists(g.folder + L"deno.exe.part0")) return;
    std::wstring tmp = g.folder + L"deno.exe.joining";
    HANDLE out = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) { log(VISE_LOG_WARN, "vicetube-video: can't write deno.exe"); return; }
    std::vector<char> buf(1 << 20);
    int parts = 0;
    bool good = true;
    for (int i = 0; i < 20; ++i) {
        std::wstring part = g.folder + L"deno.exe.part" + std::to_wstring(i);
        HANDLE in = CreateFileW(part.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (in == INVALID_HANDLE_VALUE) break;
        DWORD n = 0;
        while (ReadFile(in, buf.data(), (DWORD)buf.size(), &n, nullptr) && n > 0) {
            DWORD w = 0;
            if (!WriteFile(out, buf.data(), n, &w, nullptr) || w != n) { good = false; break; }
        }
        CloseHandle(in);
        ++parts;
        if (!good) break;
    }
    CloseHandle(out);
    if (!good || parts == 0 || !MoveFileExW(tmp.c_str(), exe.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        log(VISE_LOG_WARN, "vicetube-video: joining deno.exe failed");
        return;
    }
    for (int i = 0; i < parts; ++i) DeleteFileW((g.folder + L"deno.exe.part" + std::to_wstring(i)).c_str());
    log(VISE_LOG_INFO, "vicetube-video: deno.exe ready (" + std::to_string(parts) + " parts joined)");
}

// ---------------------------------------------------------------------------
// Run yt-dlp hidden, collect what it prints.
// ---------------------------------------------------------------------------
int run_ytdlp(const std::wstring& args, std::string& output, DWORD timeout_ms, const std::atomic<bool>& cancel = g.stop)
{
    std::wstring exe = g.folder + L"yt-dlp.exe";
    if (!exists(exe)) { output = "yt-dlp.exe is missing in plugins\\vicetube"; return -1; }

    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) { output = "can't start yt-dlp (pipe)"; return -1; }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);

    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = nul;
    si.hStdOutput = wr;
    si.hStdError = wr;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    std::vector<wchar_t> line(cmd.begin(), cmd.end());
    line.push_back(0);
    BOOL ok = CreateProcessW(exe.c_str(), line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                             g.folder.c_str(), &si, &pi);
    CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) { CloseHandle(rd); output = "can't start yt-dlp.exe"; return -1; }

    DWORD start = GetTickCount();
    char buf[4096];
    bool done = false;
    while (!done) {
        DWORD avail = 0;
        if (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            DWORD n = 0;
            if (ReadFile(rd, buf, std::min<DWORD>(avail, sizeof buf), &n, nullptr) && n > 0) {
                if (output.size() < 256 * 1024) output.append(buf, n);
                continue;
            }
        }
        if (WaitForSingleObject(pi.hProcess, 30) == WAIT_OBJECT_0) {
            // drain what's left
            for (;;) {
                DWORD a = 0, n = 0;
                if (!PeekNamedPipe(rd, nullptr, 0, nullptr, &a, nullptr) || a == 0) break;
                if (!ReadFile(rd, buf, std::min<DWORD>(a, sizeof buf), &n, nullptr) || n == 0) break;
                if (output.size() < 256 * 1024) output.append(buf, n);
            }
            done = true;
        } else if (cancel || GetTickCount() - start > timeout_ms) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 2000);
            output += cancel ? "\nstopped" : "\nERROR: yt-dlp took too long";
            done = true;
        }
    }
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(rd);
    return (int)code;
}

std::vector<std::string> lines_of(const std::string& s)
{
    std::vector<std::string> out;
    size_t a = 0;
    while (a < s.size()) {
        size_t b = s.find_first_of("\r\n", a);
        if (b == std::string::npos) b = s.size();
        if (b > a) out.push_back(s.substr(a, b - a));
        a = b + 1;
    }
    return out;
}

// The last "ERROR:" line (or last line), short, without links.
std::string ytdlp_problem(const std::string& out)
{
    auto ls = lines_of(out);
    std::string pick;
    for (auto& l : ls)
        if (l.rfind("ERROR:", 0) == 0) pick = l;
    if (pick.empty() && !ls.empty()) pick = ls.back();
    if (pick.find("http") != std::string::npos) pick = pick.substr(0, pick.find("http")) + "(link)";
    if (pick.size() > 160) pick.resize(160);
    return pick.empty() ? "yt-dlp gave no answer" : pick;
}

std::wstring common_args()
{
    std::wstring cache = g.data + L"cache";
    std::wstring a = L"--ignore-config --no-playlist --no-warnings --no-progress";
    if (exists(g.folder + L"deno.exe")) a += L" --js-runtimes \"deno:" + g.folder + L"deno.exe\"";
    a += L" --cache-dir \"" + cache + L"\"";
    a += L" -f \"18/best[height<=360][vcodec!=none][acodec!=none][ext=mp4]/best[height<=480][vcodec!=none][acodec!=none]\"";
    return a;
}

// YouTube page link -> direct video link (empty on failure, why = reason)
std::string resolve(const std::string& url, std::string& why)
{
    std::string out;
    int code = run_ytdlp(common_args() + L" -g -- \"" + widen(url) + L"\"", out, 90000);
    if (g.stop) return {};
    for (auto& l : lines_of(out))
        if (l.rfind("https://", 0) == 0) return l;
    why = "yt-dlp: " + ytdlp_problem(out) + " (code " + std::to_string(code) + ")";
    return {};
}

// YouTube page link -> downloaded file (empty on failure)
std::wstring download(const std::string& url, std::string& why)
{
    std::wstring file = g.data + L"current.mp4";
    DeleteFileW(file.c_str());
    std::string out;
    int code = run_ytdlp(common_args() + L" --force-overwrites -o \"" + file + L"\" -- \"" + widen(url) + L"\"", out, 300000);
    if (g.stop) return {};
    if (code == 0 && exists(file)) return file;
    why = "yt-dlp download: " + ytdlp_problem(out) + " (code " + std::to_string(code) + ")";
    return {};
}

// ---------------------------------------------------------------------------
// Sound: WASAPI shared mode, Windows converts the format for us.
// ---------------------------------------------------------------------------
void audio_loop(WAVEFORMATEX* wfx)
{
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool co = SUCCEEDED(hr);
    IMMDeviceEnumerator* en = nullptr;
    IMMDevice* dev = nullptr;
    IAudioClient* client = nullptr;
    IAudioRenderClient* render = nullptr;
    ISimpleAudioVolume* vol = nullptr;
    UINT32 frames = 0;
    const UINT32 ch = wfx->nChannels;
    const UINT32 rate = wfx->nSamplesPerSec;
    UINT64 written = 0;
    bool started = false;

    hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&en);
    if (SUCCEEDED(hr)) hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
    if (SUCCEEDED(hr)) hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&client);
    if (SUCCEEDED(hr))
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                1000000 /* 100 ms */, 0, wfx, nullptr);
    if (SUCCEEDED(hr)) hr = client->GetBufferSize(&frames);
    if (SUCCEEDED(hr)) hr = client->GetService(__uuidof(IAudioRenderClient), (void**)&render);
    if (SUCCEEDED(hr) && SUCCEEDED(client->GetService(__uuidof(ISimpleAudioVolume), (void**)&vol)))
        vol->SetMasterVolume(kVolume, nullptr);

    if (FAILED(hr)) {
        char b[96];
        std::snprintf(b, sizeof b, "vicetube-video: sound output failed (0x%08lX), video plays silent", (unsigned long)hr);
        log(VISE_LOG_WARN, b);
    } else {
        g.audio_ok = true;
        // wait for a little sound (or the end)
        while (!g.stop) {
            size_t have;
            { std::lock_guard<std::mutex> lk(g.amu); have = g.aq.size(); }
            if (have >= (size_t)rate * ch / 20 || g.eof) break;
            Sleep(5);
        }
        // the TV speaker: mono, low cut, high cut (duller when far), two short room echoes
        const float two_pi = 6.2831853f;
        const float a_hp = 1.0f - std::exp(-two_pi * 120.0f / rate);
        float lp_hp = 0, lp_y = 0, gl = 0, gr = 0, dull_cur = g.sp_dull;
        const size_t e1 = rate * 17 / 1000, e2 = rate * 31 / 1000;
        std::vector<float> echo(rate / 10 + 1, 0.0f);
        size_t ep = 0;
        bool was_paused = false;
        LARGE_INTEGER qf;
        QueryPerformanceFrequency(&qf);
        while (!g.stop) {
            LARGE_INTEGER qn;
            QueryPerformanceCounter(&qn);
            LONGLONG lt = g.last_tick;
            bool no_ticks = lt != 0 && (qn.QuadPart - lt) * 1000 / qf.QuadPart > 150; // game paused
            if (g.paused || no_ticks) {
                if (started && !was_paused) client->Stop();
                was_paused = true;
                Sleep(10);
                continue;
            }
            if (was_paused) {
                was_paused = false;
                if (started) client->Start();
            }
            UINT32 pad = 0;
            if (FAILED(client->GetCurrentPadding(&pad))) break;
            UINT32 space = frames - pad;
            UINT32 n = 0;
            if (space > 0) {
                std::lock_guard<std::mutex> lk(g.amu);
                n = std::min<UINT32>(space, (UINT32)(g.aq.size() / ch));
                if (n > 0) {
                    BYTE* dst = nullptr;
                    if (SUCCEEDED(render->GetBuffer(n, &dst))) {
                        float* f = (float*)dst;
                        // targets
                        float gain = std::clamp((float)g.sp_gain, 0.0f, 1.0f) * std::clamp((float)g.volume, 0.0f, 1.0f);
                        float pan = std::clamp((float)g.sp_pan, -1.0f, 1.0f);
                        float ang = (pan + 1.0f) * 0.25f * 3.14159265f; // equal power
                        float tl = gain * std::cos(ang) * 1.41f, tr = gain * std::sin(ang) * 1.41f;
                        float tdull = std::clamp((float)g.sp_dull, 0.0f, 1.0f);
                        for (UINT32 i = 0; i < n; ++i) {
                            float m = 0;
                            for (UINT32 c = 0; c < ch; ++c) { m += g.aq.front(); g.aq.pop_front(); }
                            m /= (float)ch;
                            // smooth changes (~30 ms)
                            gl += (tl - gl) * 0.0007f;
                            gr += (tr - gr) * 0.0007f;
                            dull_cur += (tdull - dull_cur) * 0.0007f;
                            float fc = 9000.0f * std::pow(1300.0f / 9000.0f, dull_cur);
                            float a_lp = 1.0f - std::exp(-two_pi * fc / rate);
                            lp_hp += a_hp * (m - lp_hp);
                            float x = m - lp_hp;           // low cut
                            lp_y += a_lp * (x - lp_y);      // high cut
                            float y = lp_y;
                            float out = y + 0.16f * echo[(ep + echo.size() - e1) % echo.size()] +
                                        0.10f * echo[(ep + echo.size() - e2) % echo.size()];
                            echo[ep] = y;
                            ep = (ep + 1) % echo.size();
                            float* fr = f + (size_t)i * ch;
                            if (ch == 1) fr[0] = out * gain;
                            else {
                                fr[0] = out * gl;
                                fr[1] = out * gr;
                                for (UINT32 c = 2; c < ch; ++c) fr[c] = 0;
                            }
                        }
                        render->ReleaseBuffer(n, 0);
                        written += n;
                    } else n = 0;
                }
            }
            if (!started && written > 0) { client->Start(); started = true; }
            if (started) {
                UINT32 p2 = 0;
                client->GetCurrentPadding(&p2);
                UINT64 played = written - p2;
                g.audio_clock = g.audio_first + (LONGLONG)(played * 10000000ULL / rate);
            }
            if (g.eof) {
                bool empty;
                { std::lock_guard<std::mutex> lk(g.amu); empty = g.aq.size() < ch; }
                UINT32 p3 = 0;
                client->GetCurrentPadding(&p3);
                if (empty && p3 == 0) break;
            }
            Sleep(5);
        }
        if (started) client->Stop();
    }
    release(vol);
    release(render);
    release(client);
    release(dev);
    release(en);
    CoTaskMemFree(wfx);
    if (co) CoUninitialize();
    g.audio_done = true;
}

// ---------------------------------------------------------------------------
// Decoder: reads video + sound from one source, keeps queues filled.
// ---------------------------------------------------------------------------
double audio_seconds()
{
    std::lock_guard<std::mutex> lk(g.amu);
    if (!g.arate || !g.ach) return 0;
    return (double)g.aq.size() / (g.arate * g.ach);
}

// Opens the source. Returns false (with why) if it can't be used.
bool open_reader(const std::wstring& src, IMFSourceReader** out, DWORD& vidx, DWORD& aidx, std::string& why)
{
    IMFAttributes* attrs = nullptr;
    MFCreateAttributes(&attrs, 2);
    attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    attrs->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS, FALSE);
    IMFSourceReader* reader = nullptr;
    HRESULT hr = MFCreateSourceReaderFromURL(src.c_str(), attrs, &reader);
    release(attrs);
    if (FAILED(hr) || !reader) {
        char b[80];
        std::snprintf(b, sizeof b, "cannot open the video (0x%08lX)", (unsigned long)hr);
        why = b;
        return false;
    }
    vidx = aidx = (DWORD)-1;
    for (DWORD i = 0; i < 16; ++i) {
        IMFMediaType* t = nullptr;
        if (FAILED(reader->GetNativeMediaType(i, 0, &t))) break;
        GUID major{};
        t->GetGUID(MF_MT_MAJOR_TYPE, &major);
        release(t);
        if (major == MFMediaType_Video && vidx == (DWORD)-1) vidx = i;
        else if (major == MFMediaType_Audio && aidx == (DWORD)-1) aidx = i;
    }
    reader->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    if (vidx == (DWORD)-1) { why = "no picture in the video"; release(reader); return false; }
    reader->SetStreamSelection(vidx, TRUE);

    IMFMediaType* want = nullptr;
    MFCreateMediaType(&want);
    want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    want->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    hr = reader->SetCurrentMediaType(vidx, nullptr, want);
    release(want);
    UINT32 w = 0, h = 0;
    IMFMediaType* got = nullptr;
    if (SUCCEEDED(hr) && SUCCEEDED(reader->GetCurrentMediaType(vidx, &got))) {
        MFGetAttributeSize(got, MF_MT_FRAME_SIZE, &w, &h);
        release(got);
    }
    if (FAILED(hr) || w == 0 || h == 0 || w > kMaxW || h > kMaxH) {
        char b[120];
        std::snprintf(b, sizeof b, "unusable picture %ux%u (0x%08lX), max %ux%u", w, h, (unsigned long)hr, kMaxW, kMaxH);
        why = b;
        release(reader);
        return false;
    }
    g.vw = w;
    g.vh = h;

    if (aidx != (DWORD)-1) {
        reader->SetStreamSelection(aidx, TRUE);
        IMFMediaType* at = nullptr;
        MFCreateMediaType(&at);
        at->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        at->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
        if (FAILED(reader->SetCurrentMediaType(aidx, nullptr, at))) {
            reader->SetStreamSelection(aidx, FALSE);
            aidx = (DWORD)-1;
        }
        release(at);
    }
    *out = reader;
    return true;
}

// Plays the opened source to the end. Returns the number of video frames read.
size_t decode(IMFSourceReader* reader, DWORD vidx, DWORD aidx)
{
    size_t frames_read = 0;
    // sound format
    WAVEFORMATEX* wfx = nullptr;
    if (aidx != (DWORD)-1) {
        IMFMediaType* at = nullptr;
        if (SUCCEEDED(reader->GetCurrentMediaType(aidx, &at))) {
            UINT32 sz = 0;
            if (FAILED(MFCreateWaveFormatExFromMFMediaType(at, &wfx, &sz))) wfx = nullptr;
            release(at);
        }
    }
    if (wfx) {
        g.arate = wfx->nSamplesPerSec;
        g.ach = wfx->nChannels;
        g.has_audio = true;
        g.audio = std::thread(audio_loop, wfx); // takes ownership of wfx
    } else if (aidx != (DWORD)-1) {
        reader->SetStreamSelection(aidx, FALSE);
        aidx = (DWORD)-1;
    }

    const uint32_t w = g.vw, h = g.vh;
    bool v_end = false, a_end = (aidx == (DWORD)-1);
    LONG stride = (LONG)(w * 4);
    {
        IMFMediaType* got = nullptr;
        if (SUCCEEDED(reader->GetCurrentMediaType(vidx, &got))) {
            UINT32 s = 0;
            if (SUCCEEDED(got->GetUINT32(MF_MT_DEFAULT_STRIDE, &s))) stride = (LONG)s;
            release(got);
        }
    }

    while (!g.stop && !(v_end && a_end)) {
        // keep only a little decoded ahead
        size_t vn;
        { std::lock_guard<std::mutex> lk(g.vmu); vn = g.vq.size(); }
        if (g.audio_done) { std::lock_guard<std::mutex> lk(g.amu); g.aq.clear(); } // nobody plays it
        double as = g.has_audio ? audio_seconds() : 0;
        if (vn >= kMaxFrames) {
            if (g.has_audio && as < 0.1 && !a_end) {
                std::lock_guard<std::mutex> lk(g.vmu); // sound is behind in the file: make room
                g.vq.pop_front();
            } else { Sleep(5); continue; }
        }
        if (as > kAudioHardCap || (as > kAudioAhead && vn >= 8)) { Sleep(5); continue; }

        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        IMFSample* sample = nullptr;
        HRESULT hr = reader->ReadSample((DWORD)MF_SOURCE_READER_ANY_STREAM, 0, &idx, &flags, &ts, &sample);
        if (FAILED(hr)) {
            char b[80];
            std::snprintf(b, sizeof b, "video read failed (0x%08lX)", (unsigned long)hr);
            log(VISE_LOG_WARN, std::string("vicetube-video: ") + b);
            break;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            if (idx == vidx) v_end = true;
            if (idx == aidx) a_end = true;
        }
        if (!sample) continue;

        IMFMediaBuffer* buf = nullptr;
        if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf))) {
            BYTE* p = nullptr;
            DWORD len = 0;
            if (SUCCEEDED(buf->Lock(&p, nullptr, &len))) {
                if (idx == vidx) {
                    LONG s = stride == 0 ? (LONG)(w * 4) : stride;
                    LONG abs_s = s < 0 ? -s : s;
                    if ((DWORD)abs_s * h <= len) {
                        VFrame f;
                        f.w = w;
                        f.h = h;
                        f.ts = ts;
                        f.rgba.resize((size_t)w * h * 4);
                        uint8_t lut[256];
                        {
                            float b = g.bright;
                            for (int i = 0; i < 256; ++i) lut[i] = (uint8_t)std::min(255.0f, i * b + 0.5f);
                        }
                        for (UINT32 y = 0; y < h; ++y) {
                            const BYTE* row = s > 0 ? p + (size_t)y * abs_s : p + (size_t)(h - 1 - y) * abs_s;
                            uint8_t* o = f.rgba.data() + (size_t)y * w * 4;
                            for (UINT32 x = 0; x < w; ++x) {
                                o[x * 4 + 0] = lut[row[x * 4 + 2]]; // B G R X -> R G B A
                                o[x * 4 + 1] = lut[row[x * 4 + 1]];
                                o[x * 4 + 2] = lut[row[x * 4 + 0]];
                                o[x * 4 + 3] = 255;
                            }
                        }
                        std::lock_guard<std::mutex> lk(g.vmu);
                        g.vq.push_back(std::move(f));
                        ++frames_read;
                    }
                } else if (idx == aidx) {
                    const float* f = (const float*)p;
                    size_t n = len / sizeof(float);
                    std::lock_guard<std::mutex> lk(g.amu);
                    if (g.audio_first < 0) g.audio_first = ts;
                    g.aq.insert(g.aq.end(), f, f + n);
                }
                buf->Unlock();
            }
            release(buf);
        }
        release(sample);
    }
    return frames_read;
}

// After a stream gave nothing: stop the sound thread and clear, ready for another try.
void reset_after_failed_stream()
{
    g.eof = true; // lets the sound thread finish
    if (g.audio.joinable()) g.audio.join();
    g.eof = false;
    g.audio_done = false;
    g.has_audio = false;
    g.audio_ok = false;
    g.audio_clock = -1;
    g.arate = g.ach = 0;
    { std::lock_guard<std::mutex> lk(g.amu); g.aq.clear(); g.audio_first = -1; }
    { std::lock_guard<std::mutex> lk(g.vmu); g.vq.clear(); }
}

void worker_main(std::string url, std::wstring file)
{
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool co = SUCCEEDED(hr);
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_FULL))) {
        queue_error("Media Foundation is not available");
        if (co) CoUninitialize();
        g.active = false;
        return;
    }

    IMFSourceReader* reader = nullptr;
    DWORD vidx = 0, aidx = 0;
    std::string why;
    bool opened = false;
    bool streaming = false;

    if (!url.empty()) {
        queue_event("{\"state\":\"loading\"}");
        CreateDirectoryW(g.data.c_str(), nullptr);
        join_deno();
        std::string direct = resolve(url, why);
        if (!direct.empty() && !g.stop) {
            opened = open_reader(widen(direct), &reader, vidx, aidx, why);
            streaming = opened;
            log(VISE_LOG_INFO, std::string("vicetube-video: stream ") + (opened ? "opened" : "failed: " + why));
        }
        if (!opened && !g.stop) {
            log(VISE_LOG_INFO, "vicetube-video: downloading the video instead");
            std::string why2;
            std::wstring f = download(url, why2);
            if (!f.empty()) opened = open_reader(f, &reader, vidx, aidx, why);
            else why = why2;
        }
    } else {
        opened = open_reader(file, &reader, vidx, aidx, why);
    }

    if (!opened || g.stop) {
        if (!g.stop) {
            queue_error(why);
            log(VISE_LOG_WARN, "vicetube-video: " + why);
        }
        release(reader);
        MFShutdown();
        if (co) CoUninitialize();
        g.active = false;
        return;
    }

    log(VISE_LOG_INFO, "vicetube-video: " + std::to_string(g.vw) + "x" + std::to_string(g.vh) +
                           (aidx != (DWORD)-1 ? ", with sound" : ", no sound"));
    g.decoding = true;
    size_t n = decode(reader, vidx, aidx);
    if (n == 0 && streaming && !g.stop) {
        // the link opened but gave no pictures: download instead
        release(reader);
        g.decoding = false;
        reset_after_failed_stream();
        log(VISE_LOG_INFO, "vicetube-video: stream gave nothing, downloading the video instead");
        std::string why2;
        std::wstring f = download(url, why2);
        if (!f.empty() && !g.stop && open_reader(f, &reader, vidx, aidx, why2)) {
            g.decoding = true;
            decode(reader, vidx, aidx);
        } else if (!g.stop) {
            queue_error(why2);
            log(VISE_LOG_WARN, "vicetube-video: " + why2);
            release(reader);
            MFShutdown();
            if (co) CoUninitialize();
            g.active = false;
            return;
        }
    }
    g.eof = true;
    release(reader);
    MFShutdown();
    if (co) CoUninitialize();
}

void stop_video()
{
    g.stop = true;
    if (g.worker.joinable()) g.worker.join();
    if (g.audio.joinable()) g.audio.join();
    g.stop = false;
    g.active = false;
    g.decoding = false;
    g.eof = false;
    g.audio_done = false;
    g.has_audio = false;
    g.audio_ok = false;
    g.audio_clock = -1;
    g.audio_first = -1;
    g.arate = g.ach = 0;
    g.wall_started = false;
    g.wall_first = -1;
    g.sent_playing = false;
    g.paused = false;
    { std::lock_guard<std::mutex> lk(g.vmu); g.vq.clear(); }
    { std::lock_guard<std::mutex> lk(g.amu); g.aq.clear(); }
}

void start_video(const std::string& url, const std::string& file)
{
    stop_video();
    std::wstring path;
    if (url.empty()) {
        path = g.folder + widen(file);
        if (!exists(path)) {
            queue_error("video file not found in plugins\\vicetube");
            return;
        }
        log(VISE_LOG_INFO, "vicetube-video: playing " + file);
    } else {
        log(VISE_LOG_INFO, "vicetube-video: loading a YouTube video");
    }
    g.active = true;
    g.worker = std::thread(worker_main, url, path);
}

void note_play(const std::string& j, const std::string& url); // the queue page

void VISE_CALL on_play(void*, vise_str_view_t, vise_str_view_t payload)
{
    std::string j(payload.data ? payload.data : "", payload.len);
    std::string url = json_str(j, "url");
    std::string file = json_str(j, "file");
    if (!url.empty()) {
        if (!youtube_url(url)) { queue_error("only YouTube links can be played"); return; }
        note_play(j, url);
        start_video(url, "");
        return;
    }
    if (file.empty()) file = "clip.mp4";
    if (!safe_file_name(file)) { queue_error("bad file name"); return; }
    start_video("", file);
}


// ---------------------------------------------------------------------------
// Search: yt-dlp lists results; thumbnails are saved for the phone app.
// ---------------------------------------------------------------------------
bool video_id_ok(const std::string& id)
{
    if (id.size() != 11) return false;
    for (char c : id)
        if (!(isalnum((unsigned char)c) || c == '-' || c == '_')) return false;
    return true;
}

// Lists up to 15 YouTube results: JSON objects joined with commas (no brackets).
std::string search_items(const std::string& q, const std::atomic<bool>& cancel, std::vector<std::string>& ids, int& code,
                         std::string& out)
{
    join_deno();
    std::wstring args = L"--ignore-config --no-warnings --encoding utf-8 --flat-playlist --cache-dir \"" + g.data +
                        L"cache\" --print \"%(id)s\t%(duration)s\t%(channel)s\t%(title)s\" -- \"ytsearch15:" + widen(q) + L"\"";
    code = run_ytdlp(args, out, 60000, cancel);
    std::string items;
    for (auto& l : lines_of(out)) {
        std::vector<std::string> f;
        size_t a = 0;
        for (int i = 0; i < 3; ++i) {
            size_t b = l.find('\t', a);
            if (b == std::string::npos) break;
            f.push_back(l.substr(a, b - a));
            a = b + 1;
        }
        if (f.size() != 3 || !video_id_ok(f[0])) continue;
        f.push_back(l.substr(a));
        double dur = std::atof(f[1].c_str());
        if (!items.empty()) items += ",";
        char d[32];
        std::snprintf(d, sizeof d, "%d", (int)dur);
        items += "{\"id\":\"" + f[0] + "\",\"dur\":" + d + ",\"channel\":\"" + json_escape(f[2] == "NA" ? "" : f[2]) +
                 "\",\"title\":\"" + json_escape(f[3]) + "\"}";
        ids.push_back(f[0]);
    }
    return items;
}

void search_main(std::string q, bool thumbs)
{
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool co = SUCCEEDED(hr);
    CreateDirectoryW(g.data.c_str(), nullptr);
    std::vector<std::string> ids;
    int code = 0;
    std::string out;
    std::string items = search_items(q, g.search_cancel, ids, code, out);
    if (g.search_cancel) { if (co) CoUninitialize(); return; }
    std::string ev = "{\"q\":\"" + json_escape(q) + "\",\"items\":[" + items + "]";
    if (ids.empty()) ev += ",\"why\":\"" + json_escape(code == 0 ? "nothing found" : ytdlp_problem(out)) + "\"";
    ev += "}";
    {
        std::lock_guard<std::mutex> lk(g.msg_mu);
        g.pending_events.push_back("R" + ev);
    }
    log(VISE_LOG_INFO, "vicetube-video: search found " + std::to_string(ids.size()) + " videos");
    if (thumbs && !g.thumbs.empty()) {
        CreateDirectoryW(g.thumbs.c_str(), nullptr);
        for (auto& id : ids) {
            if (g.search_cancel) break;
            std::wstring file = g.thumbs + widen(id) + L".jpg";
            if (!exists(file)) {
                std::wstring url = L"https://i.ytimg.com/vi/" + widen(id) + L"/mqdefault.jpg";
                std::wstring tmp = file + L".part";
                if (FAILED(URLDownloadToFileW(nullptr, url.c_str(), tmp.c_str(), 0, nullptr)) ||
                    !MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                    DeleteFileW(tmp.c_str());
                    continue;
                }
            }
            std::lock_guard<std::mutex> lk(g.msg_mu);
            g.pending_events.push_back("T{\"id\":\"" + id + "\"}");
        }
    }
    if (co) CoUninitialize();
}

// Keeps the thumbnail folder small: removes the oldest beyond 300 files.
void trim_thumbs()
{
    if (g.thumbs.empty()) return;
    struct F { FILETIME t; std::wstring n; };
    std::vector<F> files;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g.thumbs + L"*.jpg").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do files.push_back({fd.ftLastWriteTime, fd.cFileName}); while (FindNextFileW(h, &fd));
    FindClose(h);
    if (files.size() <= 300) return;
    std::sort(files.begin(), files.end(), [](const F& a, const F& b) { return CompareFileTime(&a.t, &b.t) < 0; });
    for (size_t i = 0; i + 300 < files.size(); ++i) DeleteFileW((g.thumbs + files[i].n).c_str());
}

void VISE_CALL on_search(void*, vise_str_view_t, vise_str_view_t payload)
{
    std::string j(payload.data ? payload.data : "", payload.len);
    std::string q = json_str(j, "q");
    bool thumbs = j.find("\"thumbs\":true") != std::string::npos;
    std::string clean;
    for (char c : q)
        if ((unsigned char)c >= 0x20 && c != '"' && c != '\\') clean += c;
    if (clean.size() > 80) clean.resize(80);
    g.search_cancel = true;
    if (g.search.joinable()) g.search.join();
    g.search_cancel = false;
    if (clean.empty()) return;
    log(VISE_LOG_INFO, "vicetube-video: searching");
    g.search = std::thread(search_main, clean, thumbs);
}

void VISE_CALL on_prepare(void*, vise_str_view_t, vise_str_view_t)
{
    if (g.thumbs.empty()) return;
    CreateDirectoryW(g.thumbs.c_str(), nullptr);
    wchar_t win[MAX_PATH] = {};
    if (!GetWindowsDirectoryW(win, MAX_PATH)) return;
    const wchar_t* fonts[][2] = {{L"segoeui.ttf", L"ui.ttf"}, {L"segoeuib.ttf", L"ui_bold.ttf"}};
    int copied = 0;
    for (auto& f : fonts) {
        std::wstring dst = g.thumbs + f[1];
        if (exists(dst)) { ++copied; continue; }
        if (CopyFileW((std::wstring(win) + L"\\Fonts\\" + f[0]).c_str(), dst.c_str(), TRUE)) ++copied;
    }
    std::string ev = "P{\"fonts\":" + std::to_string(copied) + "}";
    std::lock_guard<std::mutex> lk(g.msg_mu);
    g.pending_events.push_back(ev);
}

void VISE_CALL on_stop(void*, vise_str_view_t, vise_str_view_t)
{
    stop_video();
    queue_event("{\"state\":\"stopped\"}");
}

void get_ui()
{
    if (g.ui_ok) return;
    typedef int(VISE_CALL * get_fn)(void*, uint32_t);
    HMODULE core = GetModuleHandleW(L"vise_core.dll");
    if (!core) return;
    auto get = (get_fn)GetProcAddress(core, "vise_core_get_gameui_api");
    if (!get) return;
    vise_gameui_api_v1 ui{};
    if (!get(&ui, sizeof ui) || !ui.available) return;
    if (ui.size < offsetof(vise_gameui_api_v1, picture_rgba) + sizeof ui.picture_rgba || !ui.picture_rgba) return;
    g.ui = ui;
    g.ui_ok = true;
    log(VISE_LOG_INFO, "vicetube-video: game picture upload ready");
}

// The time of the picture that should be on screen now (100 ns), -1 = not yet.
LONGLONG play_clock()
{
    // with sound: the sound card's position is the clock
    if (g.has_audio && !g.audio_done) return g.audio_ok ? (LONGLONG)g.audio_clock : -1;
    // no sound (or the sound ended / failed): wall clock
    std::lock_guard<std::mutex> lk(g.vmu);
    if (!g.wall_started) {
        if (g.vq.empty()) return -1;
        QueryPerformanceFrequency(&g.qpf);
        QueryPerformanceCounter(&g.wall0);
        LONGLONG ac = g.audio_clock;
        g.wall_first = ac >= 0 ? ac : g.vq.front().ts;
        g.wall_started = true;
    }
    LARGE_INTEGER now;
    if (g.paused) now = g.pause_t0; // frozen while paused
    else QueryPerformanceCounter(&now);
    return g.wall_first + (now.QuadPart - g.wall0.QuadPart) * 10000000LL / g.qpf.QuadPart;
}

void set_paused(bool p)
{
    if (p == g.paused) return;
    if (p) {
        QueryPerformanceCounter(&g.pause_t0);
        g.paused = true;
    } else {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        { std::lock_guard<std::mutex> lk(g.vmu); g.wall0.QuadPart += now.QuadPart - g.pause_t0.QuadPart; }
        g.paused = false;
    }
    log(VISE_LOG_INFO, p ? "vicetube-video: paused" : "vicetube-video: resumed");
}

void VISE_CALL on_pause(void*, vise_str_view_t, vise_str_view_t) { set_paused(true); }
void VISE_CALL on_resume(void*, vise_str_view_t, vise_str_view_t) { set_paused(false); }

void VISE_CALL on_look(void*, vise_str_view_t, vise_str_view_t payload)
{
    std::string j(payload.data ? payload.data : "", payload.len);
    g.bright = (float)std::clamp(json_num(j, "bright", g.bright), 0.1, 1.5);
}

void VISE_CALL on_space(void*, vise_str_view_t, vise_str_view_t payload)
{
    std::string j(payload.data ? payload.data : "", payload.len);
    g.sp_gain = (float)std::clamp(json_num(j, "gain", g.sp_gain), 0.0, 1.0);
    g.sp_pan = (float)std::clamp(json_num(j, "pan", g.sp_pan), -1.0, 1.0);
    g.sp_dull = (float)std::clamp(json_num(j, "dull", g.sp_dull), 0.0, 1.0);
}


// ---- the queue page (remote_server) ----
struct QItem { std::string id, title, channel; int dur = 0; };
std::mutex g_qmu;
std::deque<QItem> g_queue;
QItem g_now;
std::string g_now_state = "none";   // none loading playing paused ended stopped error

std::string id_from_url(const std::string& u)
{
    for (const char* k : {"v=", "youtu.be/", "shorts/", "embed/"}) {
        auto p = u.find(k);
        if (p != std::string::npos) {
            std::string id = u.substr(p + std::strlen(k), 11);
            if (video_id_ok(id)) return id;
        }
    }
    return {};
}

QItem item_from(const std::string& j)
{
    QItem it;
    it.id = json_str(j, "id");
    it.title = json_str(j, "title");
    it.channel = json_str(j, "channel");
    it.dur = (int)json_num(j, "dur", 0);
    if (it.title.size() > 200) it.title.resize(200);
    if (it.channel.size() > 100) it.channel.resize(100);
    return it;
}

std::string item_json(const QItem& it)
{
    return "{\"id\":\"" + it.id + "\",\"title\":\"" + json_escape(it.title) + "\",\"channel\":\"" + json_escape(it.channel) +
           "\",\"dur\":" + std::to_string(it.dur) + "}";
}

// Sends a command to the Luau script (on the next tick).
void to_script(const std::string& json)
{
    std::lock_guard<std::mutex> lk(g.msg_mu);
    g.pending_events.push_back("X" + json);
}

// caller holds g_qmu
void play_item_locked(const QItem& it)
{
    g_now = it;
    g_now_state = "loading";
    to_script("{\"cmd\":\"play\",\"item\":" + item_json(it) + "}");
}

// caller holds g_qmu: the video finished or failed, play the next one
void advance_locked()
{
    if (g_queue.empty()) return;
    QItem it = g_queue.front();
    g_queue.pop_front();
    play_item_locked(it);
}

bool idle_locked()
{
    return g_now.id.empty() || g_now_state == "none" || g_now_state == "ended" || g_now_state == "stopped" ||
           g_now_state == "error" || g_now_state == "notv";
}

std::string remote_state()
{
    std::lock_guard<std::mutex> lk(g_qmu);
    std::string q;
    for (auto& it : g_queue) {
        if (!q.empty()) q += ",";
        q += item_json(it);
    }
    std::string now = g_now.id.empty() ? "null" : item_json(g_now);
    char vol[32];
    std::snprintf(vol, sizeof vol, "%.2f", (double)g.volume);
    return "{\"now\":" + now + ",\"state\":\"" + g_now_state + "\",\"volume\":" + vol + ",\"queue\":[" + q + "]}";
}

std::string remote_search(const std::string& q)
{
    std::string clean;
    for (char c : q)
        if ((unsigned char)c >= 0x20 && c != '"' && c != '\\') clean += c;
    if (clean.size() > 80) clean.resize(80);
    if (clean.empty()) return "{\"items\":[]}";
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool co = SUCCEEDED(hr);
    std::atomic<bool> never{false};
    std::vector<std::string> ids;
    int code = 0;
    std::string out;
    std::string items = search_items(clean, never, ids, code, out);
    if (co) CoUninitialize();
    std::string r = "{\"items\":[" + items + "]";
    if (ids.empty()) r += ",\"why\":\"" + json_escape(code == 0 ? "nothing found" : ytdlp_problem(out)) + "\"";
    return r + "}";
}

void set_volume_from(const std::string& j);

std::string remote_command(const std::string& cmd, const std::string& body)
{
    std::lock_guard<std::mutex> lk(g_qmu);
    auto msg = [](const char* m) { return std::string("{\"msg\":\"") + m + "\"}"; };
    int i = (int)json_num(body, "i", -1);
    if (cmd == "add" || cmd == "playnow") {
        QItem it = item_from(body);
        if (it.id.empty()) it.id = id_from_url(json_str(body, "url"));
        if (!video_id_ok(it.id)) return msg("That isn't a YouTube video");
        if (it.title.empty()) it.title = "YouTube video";
        if (cmd == "playnow" || idle_locked()) {
            play_item_locked(it);
            return msg("Playing on your TV");
        }
        if (g_queue.size() >= 100) return msg("The queue is full");
        g_queue.push_back(it);
        return msg("Added to the queue");
    }
    if (cmd == "remove" && i >= 0 && i < (int)g_queue.size()) { g_queue.erase(g_queue.begin() + i); return "{}"; }
    if (cmd == "up" && i > 0 && i < (int)g_queue.size()) { std::swap(g_queue[i], g_queue[i - 1]); return "{}"; }
    if (cmd == "down" && i >= 0 && i + 1 < (int)g_queue.size()) { std::swap(g_queue[i], g_queue[i + 1]); return "{}"; }
    if (cmd == "clear") { g_queue.clear(); return "{}"; }
    if (cmd == "skip") {
        if (g_queue.empty()) {
            g_now = QItem{};
            g_now_state = "none";
            to_script("{\"cmd\":\"stop\"}");
            return msg("Nothing left in the queue");
        }
        advance_locked();
        return "{}";
    }
    if (cmd == "pause") { if (!g_now.id.empty()) g_now_state = "paused"; to_script("{\"cmd\":\"pause\"}"); return "{}"; }
    if (cmd == "resume") { if (!g_now.id.empty()) g_now_state = "playing"; to_script("{\"cmd\":\"resume\"}"); return "{}"; }
    if (cmd == "stop") {
        g_now = QItem{};
        g_now_state = "none";
        to_script("{\"cmd\":\"stop\"}");
        return "{}";
    }
    if (cmd == "volume") { set_volume_from(body); return "{}"; }
    return msg("Unknown command");
}

// The script started a video (from the in-game app or the queue page).
void note_play(const std::string& j, const std::string& url)
{
    std::lock_guard<std::mutex> lk(g_qmu);
    std::string id = id_from_url(url);
    if (id != g_now.id) {
        g_now = item_from(j);
        g_now.id = id;
        if (g_now.title.empty()) g_now.title = "YouTube video";
    }
    g_now_state = "loading";
}

// A vicetube.video state went out to the script: keep the page's view and the queue moving.
void note_video_state(const std::string& ev)
{
    std::string st = json_str(ev, "state");
    if (st.empty()) return;
    std::lock_guard<std::mutex> lk(g_qmu);
    if (st == "stopped" && g_now_state == "loading") return; // a new video replaced the old one
    if (st == "playing" && g_now_state == "paused") return;
    g_now_state = st;
    if (st == "ended" || st == "error") advance_locked();
}

void save_volume()
{
    CreateDirectoryW(g.data.c_str(), nullptr);
    FILE* f = _wfopen((g.data + L"volume.txt").c_str(), L"w");
    if (f) { std::fprintf(f, "%.2f\n", (double)g.volume); std::fclose(f); }
}

void load_volume()
{
    FILE* f = _wfopen((g.data + L"volume.txt").c_str(), L"r");
    if (!f) return;
    double v = -1;
    if (std::fscanf(f, "%lf", &v) == 1 && v >= 0 && v <= 1) g.volume = (float)v;
    std::fclose(f);
}

// {"v":0.4} sets, {"step":0.1} changes. Tells the script so it can show the level.
void set_volume_from(const std::string& j)
{
    double v = json_num(j, "v", -1);
    double step = json_num(j, "step", 0);
    float nv = v >= 0 ? (float)v : (float)g.volume + (float)step;
    nv = std::round(std::clamp(nv, 0.0f, 1.0f) * 20.0f) / 20.0f;
    g.volume = nv;
    save_volume();
    to_script("{\"cmd\":\"volume\",\"v\":" + std::to_string(nv) + "}");
}

void VISE_CALL on_volume(void*, vise_str_view_t, vise_str_view_t payload)
{
    set_volume_from(std::string(payload.data ? payload.data : "", payload.len));
}

// ---- settings: %LOCALAPPDATA%\ViceTube\settings.txt ----
struct Settings { bool copy_links = true; bool open_page = true; } g_set;

void load_settings()
{
    std::wstring path = g.data + L"settings.txt";
    FILE* f = _wfopen(path.c_str(), L"r");
    if (!f) {
        CreateDirectoryW(g.data.c_str(), nullptr);
        f = _wfopen(path.c_str(), L"w");
        if (f) {
            std::fputs("# ViceTube settings. 1 = on, 0 = off. Restart the game after a change.\n"
                       "# Copy a YouTube link anywhere = it goes on your TV in the game\n"
                       "copy_links=1\n"
                       "# Open the queue page in your browser when the game starts\n"
                       "open_page=1\n", f);
            std::fclose(f);
        }
        return;
    }
    char line[256];
    while (std::fgets(line, sizeof line, f)) {
        std::string l(line);
        auto eq = l.find('=');
        if (l.empty() || l[0] == '#' || eq == std::string::npos) continue;
        std::string k = l.substr(0, eq);
        bool on = l.find('1', eq) != std::string::npos;
        if (k == "copy_links") g_set.copy_links = on;
        else if (k == "open_page") g_set.open_page = on;
    }
    std::fclose(f);
}

// ---- copy a YouTube link anywhere -> it goes on the TV ----
std::thread g_clip;
std::atomic<bool> g_clip_run{false};

std::string to_utf8(const std::wstring& w)
{
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::string clipboard_text()
{
    std::string out;
    if (!OpenClipboard(nullptr)) return out;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (h) {
        const wchar_t* p = (const wchar_t*)GlobalLock(h);
        if (p) {
            std::wstring w(p, wcsnlen(p, 600));
            GlobalUnlock(h);
            out = to_utf8(w);
        }
    }
    CloseClipboard();
    return out;
}

// The video's name and channel from YouTube's public oEmbed (no sign-in)
void oembed(const std::string& id, std::string& title, std::string& channel)
{
    std::wstring url = L"https://www.youtube.com/oembed?format=json&url=https://www.youtube.com/watch?v=" +
                       std::wstring(id.begin(), id.end());
    IStream* st = nullptr;
    if (FAILED(URLOpenBlockingStreamW(nullptr, url.c_str(), &st, 0, nullptr)) || !st) return;
    std::string body;
    char buf[4096];
    ULONG got = 0;
    while (body.size() < 65536 && SUCCEEDED(st->Read(buf, sizeof buf, &got)) && got > 0) body.append(buf, got);
    st->Release();
    title = json_str(body, "title");
    channel = json_str(body, "author_name");
}

std::string remote_command(const std::string& cmd, const std::string& body);
void to_script(const std::string& json);
std::string id_from_url(const std::string& u);

void clip_main()
{
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD seen = GetClipboardSequenceNumber();   // what was copied before the game started is left alone
    std::string last_id;
    ULONGLONG last_at = 0;
    while (g_clip_run) {
        Sleep(500);
        DWORD seq = GetClipboardSequenceNumber();
        if (seq == seen) continue;
        seen = seq;
        std::string t = clipboard_text();
        while (!t.empty() && (unsigned char)t.back() <= ' ') t.pop_back();
        size_t a = 0;
        while (a < t.size() && (unsigned char)t[a] <= ' ') ++a;
        t = t.substr(a);
        if (t.size() > 300 || t.find(' ') != std::string::npos) continue;
        if (t.find("youtube.com/") == std::string::npos && t.find("youtu.be/") == std::string::npos) continue;
        std::string id = id_from_url(t);
        if (id.empty()) continue;
        ULONGLONG now = GetTickCount64();
        if (id == last_id && now - last_at < 15000) continue;   // copied twice
        last_id = id;
        last_at = now;
        std::string title, channel;
        oembed(id, title, channel);
        std::string item = "{\"id\":\"" + id + "\",\"title\":\"" + json_escape(title) + "\",\"channel\":\"" +
                           json_escape(channel) + "\"}";
        std::string r = remote_command("add", item);
        std::string msg = json_str(r, "msg");
        log(VISE_LOG_INFO, "vicetube-video: a copied YouTube link: " + msg);   // never the link itself
        to_script("{\"cmd\":\"copied\",\"msg\":\"" + json_escape(msg) + "\",\"title\":\"" + json_escape(title) + "\"}");
    }
    if (SUCCEEDED(hr)) CoUninitialize();
}

// ---- QR code of the queue page, as a game picture (scan it with your phone) ----
constexpr const char* kQrPicture = "vicetube_qr";
bool g_qr_done = false;

void qr_step()
{
    if (g_qr_done) return;
    std::string a = vt::remote_address();
    if (a.empty()) return;
    get_ui();
    if (!g.ui_ok) return;
    g_qr_done = true;
    try {
        auto qr = qrcodegen::QrCode::encodeText(a.c_str(), qrcodegen::QrCode::Ecc::MEDIUM);
        const int n = qr.getSize(), border = 3, sc = 8;
        const unsigned side = (unsigned)((n + border * 2) * sc);
        std::vector<uint8_t> px((size_t)side * side * 4, 255);
        for (unsigned y = 0; y < side; ++y)
            for (unsigned x = 0; x < side; ++x) {
                int mx = (int)(x / sc) - border, my = (int)(y / sc) - border;
                if (mx >= 0 && my >= 0 && mx < n && my < n && qr.getModule(mx, my)) {
                    uint8_t* p = &px[((size_t)y * side + x) * 4];
                    p[0] = p[1] = p[2] = 0;
                }
            }
        uint64_t key = 0;
        vise_status_t st = g.ui.picture_rgba(g.ui.ctx, kQrPicture, side, side, px.data(), px.size(), &key);
        if (st == VISE_OK) {
            to_script(std::string("{\"cmd\":\"qr\",\"name\":\"") + kQrPicture + "\"}");
            log(VISE_LOG_INFO, "vicetube-video: QR code for the queue page ready");
        } else {
            log(VISE_LOG_WARN, std::string("vicetube-video: QR picture failed: ") + vise_status_name(st));
        }
    } catch (...) {
        log(VISE_LOG_WARN, "vicetube-video: QR code failed");
    }
}

bool g_page_opened = false;

void VISE_CALL on_notv(void*, vise_str_view_t, vise_str_view_t)
{
    std::lock_guard<std::mutex> lk(g_qmu);
    g_now_state = "notv";
}

void VISE_CALL on_hello(void*, vise_str_view_t, vise_str_view_t)
{
    std::string a = vt::remote_address();
    if (!a.empty()) to_script("{\"cmd\":\"address\",\"url\":\"" + a + "\"}");
    if (g_qr_done) to_script(std::string("{\"cmd\":\"qr\",\"name\":\"") + kQrPicture + "\"}");
}

// The script says hello once the game world is up: open the queue page then (minimised, so the
// game keeps the screen; it waits in the taskbar for when you Alt+Tab).
void VISE_CALL on_script_hello(void* u, vise_str_view_t n, vise_str_view_t p)
{
    on_hello(u, n, p);
    if (g_set.open_page && !g_page_opened && vt::remote_port() > 0) {
        g_page_opened = true;
        std::wstring url = L"http://localhost:" + std::to_wstring(vt::remote_port()) + L"/";
        ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWMINNOACTIVE);
        log(VISE_LOG_INFO, "vicetube-video: opened the queue page in your browser");
    }
}


// ---- controller for the phone app ----
vt::PadReader g_pad;
bool g_pad_watch = false;
constexpr int kPadN = 8;
bool g_pad_prev[kPadN] = {};
double g_pad_hold[kPadN] = {};
double g_pad_quiet = 0;   // ignore buttons held when watching starts
bool g_pad_said = false;
unsigned g_pad_held_sent = 0;

void VISE_CALL on_pad_watch(void*, vise_str_view_t, vise_str_view_t payload)
{
    std::string j(payload.data ? payload.data : "", payload.len);
    bool on = j.find("true") != std::string::npos;
    if (on && !g_pad_watch) {
        g_pad.start();
        g_pad_quiet = 0.15;
        for (int i = 0; i < kPadN; ++i) { g_pad_prev[i] = true; g_pad_hold[i] = 0; }
        g_pad_held_sent = 0;
        log(VISE_LOG_INFO, "vicetube-video: reading the controller for the app");
    }
    g_pad_watch = on;
}

// Sends {"btn":"up"} on each press (directions repeat while held) and
// {"held":N} when the set of held buttons changes (bit i = names[i]).
void pad_tick(double dt)
{
    if (!g_pad_watch) return;
    vt::MenuButtons m = g_pad.poll();
    const bool now[kPadN] = {m.up, m.down, m.left, m.right, m.accept, m.back, m.alt, m.extra};
    static const char* names[kPadN] = {"up", "down", "left", "right", "accept", "back", "alt", "extra"};
    if (g_pad_quiet > 0) {
        g_pad_quiet -= dt;
        for (int i = 0; i < kPadN; ++i) g_pad_prev[i] = g_pad_prev[i] && now[i];
        return;
    }
    if (!g_pad_said && g_pad.seen()) {
        g_pad_said = true;
        log(VISE_LOG_INFO, std::string("vicetube-video: controller: ") + g_pad.sources());
    }
    auto send = [](const std::string& b) {
        if (g.host->emit_event)
            g.host->emit_event(g.host->ctx, view("vicetube.pad"), vise_str_view_t{b.c_str(), b.size()}, 0);
    };
    unsigned held = 0;
    for (int i = 0; i < kPadN; ++i) {
        if (now[i]) held |= 1u << i;
        bool fire = false;
        if (now[i] && !g_pad_prev[i]) { fire = true; g_pad_hold[i] = 0; }
        else if (now[i] && i < 4) {
            g_pad_hold[i] += dt;
            if (g_pad_hold[i] > 0.45) { fire = true; g_pad_hold[i] = 0.45 - 0.12; }
        }
        g_pad_prev[i] = now[i];
        if (fire) send(std::string("{\"btn\":\"") + names[i] + "\"}");
    }
    if (held != g_pad_held_sent) {
        g_pad_held_sent = held;
        send("{\"held\":" + std::to_string(held) + "}");
    }
}

void VISE_CALL on_tick(void*, double dt)
{
    pad_tick(dt);
    // the game stops ticking in the pause menu: move the wall clock past the gap
    {
        LARGE_INTEGER qn, qf;
        QueryPerformanceCounter(&qn);
        QueryPerformanceFrequency(&qf);
        LONGLONG lt = g.last_tick;
        if (lt != 0 && (qn.QuadPart - lt) * 1000 / qf.QuadPart > 150) {
            std::lock_guard<std::mutex> lk(g.vmu);
            if (g.wall_started && !g.paused) g.wall0.QuadPart += qn.QuadPart - lt;
            log(VISE_LOG_INFO, "vicetube-video: game was paused, video waited");
        }
        g.last_tick = qn.QuadPart;
    }
    // send queued events (from the worker threads)
    std::vector<std::string> evs;
    {
        std::lock_guard<std::mutex> lk(g.msg_mu);
        evs.swap(g.pending_events);
    }
    for (auto& e : evs) {
        const char* name = "vicetube.video";
        std::string body = e;
        if (!e.empty() && e[0] == 'R') { name = "vicetube.results"; body = e.substr(1); }
        else if (!e.empty() && e[0] == 'T') { name = "vicetube.thumb"; body = e.substr(1); }
        else if (!e.empty() && e[0] == 'P') { name = "vicetube.ready"; body = e.substr(1); }
        else if (!e.empty() && e[0] == 'X') { name = "vicetube.remote"; body = e.substr(1); }
        else { log(VISE_LOG_INFO, "vicetube-video: " + e); note_video_state(e); }
        if (g.host->emit_event)
            g.host->emit_event(g.host->ctx, view(name), vise_str_view_t{body.c_str(), body.size()}, 0);
    }

    qr_step();
    if (!g.active || !g.decoding) return;

    // finished?
    if (g.eof) {
        bool vempty;
        { std::lock_guard<std::mutex> lk(g.vmu); vempty = g.vq.empty(); }
        bool sound_left = g.has_audio && g.audio_ok && !g.audio_done;
        if (vempty && !sound_left) {
            if (g.worker.joinable()) g.worker.join();
            if (g.audio.joinable()) g.audio.join();
            g.active = false;
            g.decoding = false;
            log(VISE_LOG_INFO, "vicetube-video: video ended");
            const char* e = "{\"state\":\"ended\"}";
            note_video_state(e);
            if (g.host->emit_event) g.host->emit_event(g.host->ctx, view("vicetube.video"), view(e), 0);
            return;
        }
    }

    g.since_upload += dt;
    if (g.paused || g.since_upload < 1.0 / 30.0) return;
    LONGLONG now = play_clock();
    if (now < 0) return;

    VFrame f;
    bool have = false;
    {
        std::lock_guard<std::mutex> lk(g.vmu);
        while (!g.vq.empty() && g.vq.front().ts <= now) {
            f = std::move(g.vq.front());
            g.vq.pop_front();
            have = true;
        }
    }
    if (!have) return;
    get_ui();
    if (!g.ui_ok) return;

    uint64_t key = 0;
    vise_status_t st = g.ui.picture_rgba(g.ui.ctx, kPicture, f.w, f.h, f.rgba.data(), f.rgba.size(), &key);
    g.since_upload = 0;
    static int fails = 0;
    if (st != VISE_OK && fails < 5) {
        ++fails;
        log(VISE_LOG_WARN, std::string("vicetube-video: picture upload failed: ") + vise_status_name(st));
    }
    if (st == VISE_OK && !g.sent_playing) {
        g.sent_playing = true;
        char b[160];
        std::snprintf(b, sizeof b, "{\"state\":\"playing\",\"w\":%u,\"h\":%u,\"sound\":%s}", f.w, f.h,
                      g.has_audio && g.audio_ok ? "true" : "false");
        log(VISE_LOG_INFO, std::string("vicetube-video: ") + b);
        note_video_state(b);
        if (g.host->emit_event) g.host->emit_event(g.host->ctx, view("vicetube.video"), view(b), 0);
    }
}

std::wstring plugin_folder()
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)&plugin_folder, &self);
    wchar_t buf[MAX_PATH * 2] = {};
    GetModuleFileNameW(self, buf, MAX_PATH * 2);
    std::wstring p(buf);
    auto slash = p.find_last_of(L"\\/");
    if (slash != std::wstring::npos) p.resize(slash + 1);
    return p + L"vicetube\\";
}

std::wstring data_folder()
{
    wchar_t buf[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, buf))) return std::wstring(buf) + L"\\ViceTube\\";
    return g.folder + L"data\\";
}

} // namespace

VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info)
{
    if (!vise_host_compatible(host)) return VISE_ERR_ABI_MISMATCH;
    if (!info || !host->register_tick || !host->subscribe_event) return VISE_ERR_INVALID_ARG;
    info->size = sizeof(vise_plugin_info_v1);
    info->abi_major = VISE_ABI_MAJOR;
    info->abi_minor = VISE_ABI_MINOR;
    info->name = view(kName);
    info->version = view(kVersion);
    info->author = view(kAuthor);
    g.host = host;
    g.folder = plugin_folder();
    g.data = data_folder();
    g.thumbs = g.folder + L"..\\..\\scripts\\vicetube_cache\\";
    trim_thumbs();

    vise_status_t st = host->register_tick(host->ctx, &on_tick, nullptr, &g.tick);
    if (st != VISE_OK) return st;
    host->subscribe_event(host->ctx, view("vicetube.play"), &on_play, nullptr, &g.ev_play);
    host->subscribe_event(host->ctx, view("vicetube.stop"), &on_stop, nullptr, &g.ev_stop);
    host->subscribe_event(host->ctx, view("vicetube.pause"), &on_pause, nullptr, &g.ev_more[0]);
    host->subscribe_event(host->ctx, view("vicetube.resume"), &on_resume, nullptr, &g.ev_more[1]);
    host->subscribe_event(host->ctx, view("vicetube.look"), &on_look, nullptr, &g.ev_more[2]);
    host->subscribe_event(host->ctx, view("vicetube.space"), &on_space, nullptr, &g.ev_more[3]);
    host->subscribe_event(host->ctx, view("vicetube.search"), &on_search, nullptr, &g.ev_more[4]);
    host->subscribe_event(host->ctx, view("vicetube.prepare"), &on_prepare, nullptr, &g.ev_more[5]);
    host->subscribe_event(host->ctx, view("vicetube.pad_watch"), &on_pad_watch, nullptr, &g.ev_more[6]);
    host->subscribe_event(host->ctx, view("vicetube.hello"), &on_script_hello, nullptr, &g.ev_more[7]);
    host->subscribe_event(host->ctx, view("vicetube.notv"), &on_notv, nullptr, &g.ev_more[8]);
    host->subscribe_event(host->ctx, view("vicetube.volume"), &on_volume, nullptr, &g.ev_more[9]);
    load_volume();
    load_settings();
    {
        vt::RemoteHooks h;
        h.search = remote_search;
        h.command = remote_command;
        h.state = remote_state;
        int port = vt::remote_start(h);
        if (port) log(VISE_LOG_INFO, "vicetube-video: queue page ready on port " + std::to_string(port));
        else log(VISE_LOG_WARN, "vicetube-video: the queue page could not start");
        on_hello(nullptr, view(""), view(""));
    }
    if (g_set.copy_links) {
        g_clip_run = true;
        g_clip = std::thread(clip_main);
        log(VISE_LOG_INFO, "vicetube-video: copy a YouTube link = it goes on your TV (settings.txt: copy_links)");
    }
    log(VISE_LOG_INFO, "vicetube-video " + std::string(kVersion) + " loaded");
    return VISE_OK;
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* host)
{
    stop_video();
    vt::remote_stop();
    g_pad.stop();
    g_clip_run = false;
    if (g_clip.joinable()) g_clip.join();
    g.search_cancel = true;
    if (g.search.joinable()) g.search.join();
    if (host && host->unregister_tick) host->unregister_tick(host->ctx, g.tick);
    if (host && host->unsubscribe_event) {
        host->unsubscribe_event(host->ctx, g.ev_play);
        host->unsubscribe_event(host->ctx, g.ev_stop);
        for (auto& h : g.ev_more) host->unsubscribe_event(host->ctx, h);
    }
    g.host = nullptr;
}
