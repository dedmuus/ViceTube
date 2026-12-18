// pad_input.hpp -- reads controllers directly for the ViceTube phone app
// from Xbox-style pads (XInput, also Steam Input) and a DualSense / DualShock 4
// over USB or Bluetooth. Runs while the app is open (Windows sends the game its own copy).
#pragma once

#include <atomic>
#include <thread>

namespace vt {

struct MenuButtons {
    bool up = false, down = false, left = false, right = false;
    bool accept = false, back = false;
    bool alt = false, extra = false;   // square / X, triangle / Y
};

class PadReader {
public:
    PadReader() = default;
    PadReader(const PadReader&) = delete;
    PadReader& operator=(const PadReader&) = delete;
    ~PadReader() { stop(); }

    void start();
    void stop();
    MenuButtons poll();          // all pads merged
    const char* sources() const; // for the log: which pads were seen
    float right_stick();         // 0..1, how far any pad's right stick is pushed
    bool seen() const { return ds_seen_ || xi_seen_; }
    bool running() const { return run_; }
    void test_set_right_stick(float v) { ds_rs_ = static_cast<int>(v * 1000.0f); ds_seen_ = true; }   // tests only

private:
    std::atomic<bool> run_{false};
    std::atomic<unsigned> ds_bits_{0};   // DualSense / DS4 buttons, MenuButtons packed
    std::atomic<int> ds_rs_{0};          // DualSense / DS4 right stick, 0..1000
    std::atomic<bool> ds_seen_{false};
    std::atomic<bool> xi_seen_{false};
    std::thread thread_;
    void hid_loop();
};

} // namespace vt
