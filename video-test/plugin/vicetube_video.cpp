// ViceTube video test plugin (VISE native plugin, .asi).
//
// Plays a video file into a game picture named "vicetube_frame", so a Luau
// script can draw it on the TV (picture key = mm3_64("vicetube_frame"),
// texture = joaat("vicetube_frame")).
//
// Events (from the Luau script, vise.events.emit):
//   vicetube.play   payload: {"file":"clip.mp4"}  (a file in plugins\vicetube\)
//   vicetube.stop
// Events it sends:
//   vicetube.video  payload: {"state":"playing"|"stopped"|"error","w":..,"h":..,"why":".."}
//
// Decoding uses Windows Media Foundation (part of Windows), on its own thread.
// The newest frame is uploaded on the script tick (picture_rgba wants the
// script thread), at most 30 times a second.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <vise.h>
#include "vise/game_ui.hpp"

namespace {

constexpr const char* kName = "vicetube-video";
constexpr const char* kVersion = "0.1.0";
constexpr const char* kAuthor = "ViceTube";
constexpr const char* kPicture = "vicetube_frame";
constexpr uint32_t kMaxW = 640;
constexpr uint32_t kMaxH = 360;

vise_str_view_t view(const char* s) { return vise_str_view_t{s, std::strlen(s)}; }

struct Frame {
    std::vector<uint8_t> rgba;
    uint32_t w = 0, h = 0;
    uint64_t seq = 0;
};

struct State {
    const vise_host_api_v1* host = nullptr;
    vise_handle_t tick{};
    vise_handle_t ev_play{};
    vise_handle_t ev_stop{};
    vise_gameui_api_v1 ui{};
    bool ui_ok = false;

    std::mutex mu;
    Frame latest;          // written by the decoder, read on the tick
    uint64_t uploaded = 0; // seq last uploaded
    double since_upload = 1.0;

    std::thread worker;
    std::atomic<bool> stop{false};
    std::atomic<bool> playing{false};
    std::wstring folder; // plugins\vicetube\ (with trailing slash)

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

std::wstring widen(const std::string& s)
{
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::string narrow(const std::wstring& w)
{
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

// Tiny reader for {"file":"..."}: only a plain file name is accepted.
std::string json_file(const std::string& j)
{
    auto k = j.find("\"file\"");
    if (k == std::string::npos) return {};
    auto q1 = j.find('"', j.find(':', k) + 1);
    if (q1 == std::string::npos) return {};
    auto q2 = j.find('"', q1 + 1);
    if (q2 == std::string::npos) return {};
    std::string f = j.substr(q1 + 1, q2 - q1 - 1);
    if (f.empty() || f.find_first_of("\\/:") != std::string::npos || f.find("..") != std::string::npos) return {};
    return f;
}

template <class T> void release(T*& p) { if (p) { p->Release(); p = nullptr; } }

// Decoder thread: plays the file in a loop until stop.
void decode_loop(std::wstring path)
{
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool co = SUCCEEDED(hr);
    hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr)) {
        queue_event("{\"state\":\"error\",\"why\":\"MFStartup failed\"}");
        if (co) CoUninitialize();
        g.playing = false;
        return;
    }

    IMFAttributes* attrs = nullptr;
    MFCreateAttributes(&attrs, 2);
    attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    attrs->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS, FALSE);

    IMFSourceReader* reader = nullptr;
    hr = MFCreateSourceReaderFromURL(path.c_str(), attrs, &reader);
    release(attrs);
    if (FAILED(hr) || !reader) {
        char b[160];
        std::snprintf(b, sizeof b, "{\"state\":\"error\",\"why\":\"cannot open the video (0x%08lX)\"}", (unsigned long)hr);
        queue_event(b);
        MFShutdown();
        if (co) CoUninitialize();
        g.playing = false;
        return;
    }
    reader->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    reader->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);

    IMFMediaType* want = nullptr;
    MFCreateMediaType(&want);
    want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    want->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    hr = reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, want);
    release(want);

    UINT32 w = 0, h = 0;
    LONG stride = 0;
    IMFMediaType* got = nullptr;
    if (SUCCEEDED(hr) && SUCCEEDED(reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &got))) {
        MFGetAttributeSize(got, MF_MT_FRAME_SIZE, &w, &h);
        UINT32 s = 0;
        if (SUCCEEDED(got->GetUINT32(MF_MT_DEFAULT_STRIDE, &s))) stride = (LONG)s;
        else stride = (LONG)(w * 4);
        release(got);
    }
    if (FAILED(hr) || w == 0 || h == 0 || w > kMaxW || h > kMaxH) {
        char b[200];
        std::snprintf(b, sizeof b, "{\"state\":\"error\",\"why\":\"unusable video format %ux%u (0x%08lX), max %ux%u\"}",
                      w, h, (unsigned long)hr, kMaxW, kMaxH);
        queue_event(b);
        release(reader);
        MFShutdown();
        if (co) CoUninitialize();
        g.playing = false;
        return;
    }

    {
        char b[160];
        std::snprintf(b, sizeof b, "{\"state\":\"playing\",\"w\":%u,\"h\":%u}", w, h);
        queue_event(b);
    }

    std::vector<uint8_t> rgba((size_t)w * h * 4);
    LARGE_INTEGER freq, t0, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    LONGLONG loop_base = 0; // 100 ns units added after each loop
    LONGLONG last_ts = 0;

    while (!g.stop) {
        DWORD flags = 0;
        LONGLONG ts = 0;
        IMFSample* sample = nullptr;
        hr = reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &sample);
        if (FAILED(hr)) break;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            release(sample);
            // loop: back to the start
            loop_base += last_ts + 400000;
            PROPVARIANT pos;
            PropVariantInit(&pos);
            pos.vt = VT_I8;
            pos.hVal.QuadPart = 0;
            reader->SetCurrentPosition(GUID_NULL, pos);
            PropVariantClear(&pos);
            continue;
        }
        if (!sample) continue;
        last_ts = ts;

        // wait until this frame's time
        LONGLONG due = loop_base + ts; // 100 ns
        for (;;) {
            if (g.stop) break;
            QueryPerformanceCounter(&now);
            LONGLONG el = (now.QuadPart - t0.QuadPart) * 10000000LL / freq.QuadPart;
            LONGLONG wait = due - el;
            if (wait <= 0) break;
            Sleep((DWORD)std::min<LONGLONG>(wait / 10000 + 1, 20));
        }
        if (g.stop) { release(sample); break; }

        IMFMediaBuffer* buf = nullptr;
        if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf))) {
            BYTE* p = nullptr;
            DWORD len = 0;
            if (SUCCEEDED(buf->Lock(&p, nullptr, &len))) {
                LONG s = stride == 0 ? (LONG)(w * 4) : stride;
                LONG as = s < 0 ? -s : s;
                if ((DWORD)as * h <= len) {
                    for (UINT32 y = 0; y < h; ++y) {
                        const BYTE* row = s > 0 ? p + (size_t)y * as : p + (size_t)(h - 1 - y) * as;
                        uint8_t* out = rgba.data() + (size_t)y * w * 4;
                        for (UINT32 x = 0; x < w; ++x) {
                            out[x * 4 + 0] = row[x * 4 + 2]; // B G R X -> R G B A
                            out[x * 4 + 1] = row[x * 4 + 1];
                            out[x * 4 + 2] = row[x * 4 + 0];
                            out[x * 4 + 3] = 255;
                        }
                    }
                    std::lock_guard<std::mutex> lk(g.mu);
                    g.latest.rgba = rgba;
                    g.latest.w = w;
                    g.latest.h = h;
                    g.latest.seq++;
                }
                buf->Unlock();
            }
            release(buf);
        }
        release(sample);
    }

    release(reader);
    MFShutdown();
    if (co) CoUninitialize();
    g.playing = false;
}

void stop_video()
{
    g.stop = true;
    if (g.worker.joinable()) g.worker.join();
    g.stop = false;
    g.playing = false;
}

void start_video(const std::string& file)
{
    stop_video();
    std::wstring path = g.folder + widen(file);
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        queue_event("{\"state\":\"error\",\"why\":\"video file not found in plugins\\\\vicetube\"}");
        return;
    }
    log(VISE_LOG_INFO, "vicetube-video: playing " + file);
    g.playing = true;
    g.worker = std::thread(decode_loop, path);
}

void VISE_CALL on_play(void*, vise_str_view_t, vise_str_view_t payload)
{
    std::string j(payload.data ? payload.data : "", payload.len);
    std::string f = json_file(j);
    if (f.empty()) f = "clip.mp4";
    start_video(f);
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

void VISE_CALL on_tick(void*, double dt)
{
    // send queued events (from the decoder thread)
    std::vector<std::string> evs;
    {
        std::lock_guard<std::mutex> lk(g.msg_mu);
        evs.swap(g.pending_events);
    }
    for (auto& e : evs) {
        log(VISE_LOG_INFO, "vicetube-video: " + e);
        if (g.host->emit_event)
            g.host->emit_event(g.host->ctx, view("vicetube.video"), vise_str_view_t{e.c_str(), e.size()}, 0);
    }

    g.since_upload += dt;
    if (!g.playing || g.since_upload < 1.0 / 30.0) return;
    get_ui();
    if (!g.ui_ok) return;

    Frame f;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        if (g.latest.seq == g.uploaded) return;
        f.rgba = g.latest.rgba;
        f.w = g.latest.w;
        f.h = g.latest.h;
        f.seq = g.latest.seq;
    }
    uint64_t key = 0;
    vise_status_t st = g.ui.picture_rgba(g.ui.ctx, kPicture, f.w, f.h, f.rgba.data(), f.rgba.size(), &key);
    g.uploaded = f.seq;
    g.since_upload = 0;
    static int fails = 0;
    if (st != VISE_OK && fails < 5) {
        ++fails;
        log(VISE_LOG_WARN, std::string("vicetube-video: picture upload failed: ") + vise_status_name(st));
    }
    static bool first = true;
    if (st == VISE_OK && first) {
        first = false;
        char b[64];
        std::snprintf(b, sizeof b, "vicetube-video: first frame up, key 0x%016llX", (unsigned long long)key);
        log(VISE_LOG_INFO, b);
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

    vise_status_t st = host->register_tick(host->ctx, &on_tick, nullptr, &g.tick);
    if (st != VISE_OK) return st;
    host->subscribe_event(host->ctx, view("vicetube.play"), &on_play, nullptr, &g.ev_play);
    host->subscribe_event(host->ctx, view("vicetube.stop"), &on_stop, nullptr, &g.ev_stop);
    log(VISE_LOG_INFO, "vicetube-video " + std::string(kVersion) + " loaded, videos from " + narrow(g.folder));
    return VISE_OK;
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* host)
{
    stop_video();
    if (host && host->unregister_tick) host->unregister_tick(host->ctx, g.tick);
    if (host && host->unsubscribe_event) {
        host->unsubscribe_event(host->ctx, g.ev_play);
        host->unsubscribe_event(host->ctx, g.ev_stop);
    }
    g.host = nullptr;
}
