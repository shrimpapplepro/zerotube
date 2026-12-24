/*
 * SPDX-FileCopyrightText: 2026 ZeroTube contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include "base_screen.h"
#include "media_player.h"

#include <memory>
#include <string>
#include <vector>

namespace screen {

// Full-screen playback. Asks the helper for the streams, then plays them with
// the FFmpeg player. Any key shows the controls for 3 s; they stay while
// paused, loading or at the end. Z and C skip 10 s; held, they run through the
// video, faster and faster, and letting go plays from there.
class PlayerScreen : public BaseScreen {
public:
    PlayerScreen(viewmodel::BaseViewModel& view_model, app::AssetManager& assets);
    ~PlayerScreen() override;

protected:
    void build_content(lv_obj_t* content) override;

private:
    static bool key_handler(uint32_t key, void* user_data);
    static void hold_listener(uint32_t key, bool down, void* user_data);
    static void tick_cb(lv_timer_t* timer);
    bool on_key(uint32_t key);
    void on_hold(uint32_t key, bool down);
    void run(const platform::MediaStatus& st);
    void end_run();
    void resolve();
    void open_stream();
    void tick();
    void show_osd();
    void toast(const char* text, uint32_t ms = 1200);
    void set_status(const char* title, const char* detail, bool spinner);

    std::shared_ptr<int> alive_ = std::make_shared<int>(0);
    platform::MediaPlayer player_;
    lv_timer_t* timer_ = nullptr;
    bool resolved_ = false;
    bool resolving_ = false;
    bool waiting_ = false;         // for opens_at_: it is resolved, but YouTube does not send it yet
    uint32_t opens_at_ = 0;
    std::string error_;
    std::string video_url_, audio_url_;
    double last_position_ = 0;
    uint32_t stall_since_ = 0;     // when the picture last moved (or loading began)

    int held_ = 0;                 // Z is down: -1, C is down: 1
    uint32_t held_since_ = 0;
    bool running_ = false;         // held long enough: run_at_ moves, the video waits
    bool run_plays_ = false;       // it was playing before
    double run_at_ = 0;            // seconds
    double run_seen_ = -1;         // the place last looked at
    uint32_t run_since_ = 0, run_tick_ = 0, run_looked_ = 0;
    int presses_ = 0;              // Z or C, one after the other
    uint32_t pressed_at_ = 0;

    std::vector<std::uint8_t> frame_pixels_;
    lv_image_dsc_t frame_dsc_{};
    std::uint32_t frame_seq_ = 0;
    int last_w_ = 0, last_h_ = 0;

    uint32_t osd_until_ = 0;
    uint32_t toast_until_ = 0;
    lv_obj_t* video_ = nullptr;
    lv_obj_t* status_ = nullptr;
    lv_obj_t* status_spinner_ = nullptr;
    lv_obj_t* status_title_ = nullptr;
    lv_obj_t* status_detail_ = nullptr;
    lv_obj_t* top_ = nullptr;
    lv_obj_t* bottom_ = nullptr;
    lv_obj_t* time_ = nullptr;
    lv_obj_t* track_ = nullptr;
    lv_obj_t* fill_ = nullptr;
    lv_obj_t* knob_ = nullptr;
    lv_obj_t* center_icon_ = nullptr;
    lv_obj_t* toast_ = nullptr;
    lv_obj_t* bubble_ = nullptr;       // while running: the time, above the knob
    lv_obj_t* bubble_icon_ = nullptr;
    lv_obj_t* bubble_time_ = nullptr;
    int fill_w_ = -1;
    bool osd_shown_ = true;
};

}  // namespace screen
