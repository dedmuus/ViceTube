// pad_input.cpp -- see pad_input.hpp.
#include "pad_input.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <setupapi.h>
extern "C" {
#include <hidsdi.h>
}
#include <xinput.h>

#include <chrono>
#include <cmath>
#include <string>
#include <vector>
#endif

namespace vt {

namespace {
enum : unsigned { kUp = 1, kDown = 2, kLeft = 4, kRight = 8, kAccept = 16, kBack = 32, kAlt = 64, kExtra = 128 };

MenuButtons unpack(unsigned b)
{
    MenuButtons m;
    m.up = b & kUp; m.down = b & kDown; m.left = b & kLeft; m.right = b & kRight;
    m.accept = b & kAccept; m.back = b & kBack;
    m.alt = b & kAlt; m.extra = b & kExtra;
    return m;
}

// Sony layout: hat (low nibble, 0 = up, clockwise, 8 = none), square 0x10, cross 0x20,
// circle 0x40, triangle 0x80; sticks 0..255, 128 = middle, y down = bigger.
unsigned sony_bits(unsigned char buttons, unsigned char lx, unsigned char ly)
{
    unsigned b = 0;
    const unsigned hat = buttons & 0x0F;
    if (hat == 7 || hat == 0 || hat == 1) b |= kUp;
    if (hat >= 1 && hat <= 3) b |= kRight;
    if (hat >= 3 && hat <= 5) b |= kDown;
    if (hat >= 5 && hat <= 7) b |= kLeft;
    if (buttons & 0x20) b |= kAccept;   // cross
    if (buttons & 0x40) b |= kBack;     // circle
    if (buttons & 0x10) b |= kAlt;      // square
    if (buttons & 0x80) b |= kExtra;    // triangle
    if (lx < 40) b |= kLeft;
    if (lx > 215) b |= kRight;
    if (ly < 40) b |= kUp;
    if (ly > 215) b |= kDown;
    return b;
}
} // namespace

#ifdef _WIN32

namespace {
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
XInputGetStateFn xinput()
{
    static XInputGetStateFn fn = [] {
        for (const wchar_t* n : {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"})
            if (HMODULE m = LoadLibraryW(n))
                if (auto f = reinterpret_cast<XInputGetStateFn>(reinterpret_cast<void*>(GetProcAddress(m, "XInputGetState")))) return f;
        return static_cast<XInputGetStateFn>(nullptr);
    }();
    return fn;
}

bool is_sony_pad(USHORT vid, USHORT pid)
{
    return vid == 0x054C && (pid == 0x0CE6 || pid == 0x0DF2 || pid == 0x05C4 || pid == 0x09CC || pid == 0x0BA0);
}

// Finds and opens the first Sony pad. Returns INVALID_HANDLE_VALUE if none.
HANDLE open_sony(bool* dualsense)
{
    GUID hid{};
    HidD_GetHidGuid(&hid);
    HDEVINFO set = SetupDiGetClassDevsW(&hid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
    HANDLE found = INVALID_HANDLE_VALUE;
    SP_DEVICE_INTERFACE_DATA ifd{};
    ifd.cbSize = sizeof ifd;
    for (DWORD i = 0; found == INVALID_HANDLE_VALUE && SetupDiEnumDeviceInterfaces(set, nullptr, &hid, i, &ifd); ++i) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &ifd, nullptr, 0, &need, nullptr);
        if (!need) continue;
        std::vector<unsigned char> buf(need);
        auto* det = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
        det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &ifd, det, need, nullptr, nullptr)) continue;
        HANDLE h = CreateFileW(det->DevicePath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        HIDD_ATTRIBUTES a{};
        a.Size = sizeof a;
        if (HidD_GetAttributes(h, &a) && is_sony_pad(a.VendorID, a.ProductID)) {
            found = h;
            *dualsense = a.ProductID == 0x0CE6 || a.ProductID == 0x0DF2;
        } else {
            CloseHandle(h);
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

int stick_amount(unsigned char x, unsigned char y)
{
    const float dx = (static_cast<float>(x) - 128.0f) / 127.0f, dy = (static_cast<float>(y) - 128.0f) / 127.0f;
    const float m = std::fmin(1.0f, std::sqrt(dx * dx + dy * dy));
    return static_cast<int>(m * 1000.0f);
}

// Right stick from a Sony report (same layouts as below), or -1.
int parse_sony_rs(const unsigned char* r, DWORD n, bool dualsense)
{
    if (n < 10) return -1;
    if (dualsense) {
        if (r[0] == 0x01 && n >= 64) return stick_amount(r[3], r[4]);
        if (r[0] == 0x31 && n >= 12) return stick_amount(r[4], r[5]);
        if (r[0] == 0x01) return stick_amount(r[3], r[4]);
        return -1;
    }
    if (r[0] == 0x01) return stick_amount(r[3], r[4]);
    if (r[0] == 0x11) return stick_amount(r[5], r[6]);
    return -1;
}

unsigned parse_sony(const unsigned char* r, DWORD n, bool dualsense)
{
    if (n < 10) return 0;
    if (dualsense) {
        if (r[0] == 0x01 && n >= 64) return sony_bits(r[8], r[1], r[2]);    // USB
        if (r[0] == 0x31 && n >= 12) return sony_bits(r[9], r[2], r[3]);    // Bluetooth (full)
        if (r[0] == 0x01) return sony_bits(r[5], r[1], r[2]);               // Bluetooth (basic)
        return 0;
    }
    if (r[0] == 0x01) return sony_bits(r[5], r[1], r[2]);                   // DS4 USB / BT basic
    if (r[0] == 0x11 && n >= 10) return sony_bits(r[7], r[3], r[4]);        // DS4 Bluetooth
    return 0;
}
} // namespace

void PadReader::start()
{
    if (run_.exchange(true)) return;
    ds_bits_ = 0;
    thread_ = std::thread([this] { hid_loop(); });
}

void PadReader::stop()
{
    if (!run_.exchange(false)) return;
    if (thread_.joinable()) thread_.join();
    ds_bits_ = 0;
}

void PadReader::hid_loop()
{
    auto next_try = std::chrono::steady_clock::now();
    while (run_) {
        if (std::chrono::steady_clock::now() < next_try) { Sleep(50); continue; }
        bool dualsense = false;
        HANDLE h = open_sony(&dualsense);
        if (h == INVALID_HANDLE_VALUE) {
            next_try = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            continue;
        }
        ds_seen_ = true;
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        unsigned char rep[128];
        while (run_) {
            DWORD got = 0;
            ResetEvent(ov.hEvent);
            if (!ReadFile(h, rep, sizeof rep, &got, &ov)) {
                if (GetLastError() != ERROR_IO_PENDING) break;
                const DWORD w = WaitForSingleObject(ov.hEvent, 200);
                if (w == WAIT_TIMEOUT) {
                    CancelIo(h);
                    GetOverlappedResult(h, &ov, &got, TRUE);
                    continue;
                }
                if (!GetOverlappedResult(h, &ov, &got, FALSE)) break;
            }
            ds_bits_ = parse_sony(rep, got, dualsense);
            const int rs = parse_sony_rs(rep, got, dualsense);
            if (rs >= 0) ds_rs_ = rs;
        }
        CancelIo(h);
        CloseHandle(ov.hEvent);
        CloseHandle(h);
        ds_bits_ = 0;
        ds_rs_ = 0;
        next_try = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    }
}

float PadReader::right_stick()
{
    float m = static_cast<float>(ds_rs_.load()) / 1000.0f;
    if (auto get = xinput()) {
        for (DWORD i = 0; i < 4; ++i) {
            XINPUT_STATE st{};
            if (get(i, &st) != ERROR_SUCCESS) continue;
            xi_seen_ = true;
            const float x = st.Gamepad.sThumbRX / 32767.0f, y = st.Gamepad.sThumbRY / 32767.0f;
            m = std::fmax(m, std::fmin(1.0f, std::sqrt(x * x + y * y)));
        }
    }
    return m;
}

MenuButtons PadReader::poll()
{
    unsigned b = ds_bits_.load();
    if (auto get = xinput()) {
        for (DWORD i = 0; i < 4; ++i) {
            XINPUT_STATE st{};
            if (get(i, &st) != ERROR_SUCCESS) continue;
            xi_seen_ = true;
            const auto& p = st.Gamepad;
            if (p.wButtons & XINPUT_GAMEPAD_DPAD_UP || p.sThumbLY > 20000) b |= kUp;
            if (p.wButtons & XINPUT_GAMEPAD_DPAD_DOWN || p.sThumbLY < -20000) b |= kDown;
            if (p.wButtons & XINPUT_GAMEPAD_DPAD_LEFT || p.sThumbLX < -20000) b |= kLeft;
            if (p.wButtons & XINPUT_GAMEPAD_DPAD_RIGHT || p.sThumbLX > 20000) b |= kRight;
            if (p.wButtons & XINPUT_GAMEPAD_A) b |= kAccept;
            if (p.wButtons & XINPUT_GAMEPAD_B) b |= kBack;
            if (p.wButtons & XINPUT_GAMEPAD_X) b |= kAlt;
            if (p.wButtons & XINPUT_GAMEPAD_Y) b |= kExtra;
        }
    }
    return unpack(b);
}

#else

void PadReader::start() {}
void PadReader::stop() {}
void PadReader::hid_loop() {}
float PadReader::right_stick() { return static_cast<float>(ds_rs_.load()) / 1000.0f; }
MenuButtons PadReader::poll() { return unpack(ds_bits_.load()); }

#endif

const char* PadReader::sources() const
{
    if (ds_seen_ && xi_seen_) return "PlayStation pad + Xbox-style pad";
    if (ds_seen_) return "PlayStation pad";
    if (xi_seen_) return "Xbox-style pad";
    return "no pad seen";
}

} // namespace vt
