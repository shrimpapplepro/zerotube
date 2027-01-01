/*
 * SPDX-FileCopyrightText: 2026 ZeroTube contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include "player_screen.h"

#include "asset_manager.h"
#include "label_util.h"
#include "linux_input.h"
#include "ui_const.h"
#include "youtube_service.h"

#include "src/misc/cache/instance/lv_image_cache.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>

namespace screen {

namespace {

constexpr int kW = 320;
constexpr int kH = 170;
constexpr uint32_t kRed = 0xff0033;
constexpr uint32_t kOsdMs = 3000;
constexpr int kTrackX = 10;
constexpr int kTrackW = kW - 20;
constexpr uint32_t kSpinnerMs = 1500;  // a hiccup shorter than this is not worth a word
constexpr uint32_t kStallMs = 8000;
constexpr uint32_t kHoldMs = 400;      // let go before that and it was a press
constexpr double kRunSpeed = 20;       // seconds of video per second at first; doubles every second...
constexpr double kRunAllIn = 12;       // ...until the whole video would take so many seconds
constexpr uint32_t kLookMs = 60;       // and a look at where it is, this often at most
constexpr const char* kSlowHint = "Slow connection. Downloaded videos play offline: Account (3) > Downloads";

// Appended to an error when it smells like the network.
std::string offline_hint(const std::string& error) {
    if (!net::looks_offline(error)) return "";
    return "\nDownloads play offline: Account (3)";
}

// Downloads play up to 720p, in any shape: 1280x720, 720x1280, a 1440x720
// panorama. 1080p has more than this, also as 1080x1080 or in cinema shape.
constexpr int kPlaysPixels = 1500 * 720;

// The folder of a file, as people write it: ~/Videos/zerotube
std::string folder_of(const std::string& path) {
    std::string folder = std::filesystem::path(path).parent_path().string();
    const char* home = std::getenv("HOME");
    if (home && *home && folder.rfind(std::string(home) + "/", 0) == 0) folder.replace(0, std::strlen(home), "~");
    return folder;
}

// Frames in the panel's own format: the CP0 renders RGB565, so a frame blits
// as a copy instead of being converted from 32-bit on every draw.
#if USE_DESKTOP
constexpr platform::FrameFormat kFrameFormat = platform::FrameFormat::XRGB8888;
constexpr lv_color_format_t kFrameCf = LV_COLOR_FORMAT_XRGB8888;
constexpr int kFrameBpp = 4;
#else
constexpr platform::FrameFormat kFrameFormat = platform::FrameFormat::RGB565;
constexpr lv_color_format_t kFrameCf = LV_COLOR_FORMAT_RGB565;
constexpr int kFrameBpp = 2;
#endif

std::string clock_text(double seconds) {
    const int s = std::max(0, static_cast<int>(seconds));
    char buf[16];
    if (s >= 3600) std::snprintf(buf, sizeof(buf), "%d:%02d:%02d", s / 3600, (s / 60) % 60, s % 60);
    else std::snprintf(buf, sizeof(buf), "%d:%02d", s / 60, s % 60);
    return buf;
}

// For all videos until the app closes: whoever turns one down means the next too.
int g_volume = 100;
bool g_knows_hold = false;  // has held Z or C, or was told

void plain(lv_obj_t* obj) {
    lv_obj_remove_style_all(obj);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
}

lv_obj_t* label(lv_obj_t* parent, const lv_font_t* font, uint32_t color, const char* text) {
    auto* l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_label_set_text(l, text);
    return l;
}

}  // namespace

PlayerScreen::PlayerScreen(viewmodel::BaseViewModel& view_model, app::AssetManager& assets)
    : BaseScreen(view_model, assets) {
    init();
    platform::set_screen_key_handler(key_handler, this);
    platform::set_key_hold_listener(hold_listener, this);
    timer_ = lv_timer_create(tick_cb, 15, this);
    resolve();
}

PlayerScreen::~PlayerScreen() {
    if (timer_) lv_timer_delete(timer_);
    platform::clear_screen_key_handler(this);
    platform::clear_key_hold_listener(this);
    net::YouTube::instance().set_playing(false);
    player_.stop();
    lv_image_cache_drop(&frame_dsc_);
}

void PlayerScreen::build_content(lv_obj_t* content) {
    const auto& req = view_model().play_request();
    auto load = [this](const char* f, uint32_t size, const lv_font_t* fb) -> const lv_font_t* {
        const lv_font_t* font = assets().load_font(f, size);
        return font ? font : fb;
    };
    const lv_font_t* f_title = load("inter-semibold.ttf", 12, &lv_font_montserrat_12);
    const lv_font_t* f_small = load("inter-regular.ttf", 10, &lv_font_montserrat_12);
    const lv_font_t* f_time = load("inter-medium.ttf", 10, &lv_font_montserrat_12);
    const lv_font_t* f_icon = load("Phosphor-Fill.ttf", 30, &lv_font_montserrat_28);
    const lv_font_t* f_status = load("inter-semibold.ttf", 13, &lv_font_montserrat_14);
    const lv_font_t* f_run = load("inter-semibold.ttf", 16, &lv_font_montserrat_16);
    const lv_font_t* f_run_icon = load("Phosphor-Fill.ttf", 16, &lv_font_montserrat_16);

    lv_obj_set_style_bg_color(content, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(content, LV_OPA_COVER, 0);

    video_ = lv_image_create(content);
    lv_obj_add_flag(video_, LV_OBJ_FLAG_HIDDEN);

    // Loading / error, centred.
    status_ = lv_obj_create(content);
    plain(status_);
    lv_obj_set_size(status_, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_align(status_, LV_ALIGN_CENTER, 0, 8);
    lv_obj_set_style_pad_all(status_, 10, 0);
    lv_obj_set_style_radius(status_, 10, 0);
    lv_obj_set_style_bg_color(status_, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(status_, LV_OPA_80, 0);  // readable over a stopped picture too
    lv_obj_set_flex_flow(status_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(status_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(status_, 6, 0);
    status_spinner_ = lv_spinner_create(status_);
    lv_obj_set_size(status_spinner_, 30, 30);
    lv_obj_set_style_arc_width(status_spinner_, 3, LV_PART_MAIN);
    lv_obj_set_style_arc_width(status_spinner_, 3, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(status_spinner_, lv_color_hex(0x303030), LV_PART_MAIN);
    lv_obj_set_style_arc_color(status_spinner_, lv_color_hex(kRed), LV_PART_INDICATOR);
    status_title_ = label(status_, f_status, 0xf1f1f1, "");
    status_detail_ = label(status_, f_small, 0xaaaaaa, "");
    lv_obj_set_width(status_detail_, kW - 50);
    lv_label_set_long_mode(status_detail_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(status_detail_, LV_TEXT_ALIGN_CENTER, 0);

    // Top: title and channel over a dark band.
    top_ = lv_obj_create(content);
    plain(top_);
    lv_obj_set_size(top_, kW, 36);
    lv_obj_set_pos(top_, 0, 0);
    lv_obj_set_style_bg_color(top_, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(top_, LV_OPA_60, 0);
    auto* t = label(top_, f_title, 0xffffff, req.title.c_str());
    lv_obj_set_pos(t, 8, 3);
    lv_obj_set_size(t, kW - 16, 16);
    lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
    auto* c = label(top_, f_small, 0xcccccc, req.channel.c_str());
    lv_obj_set_pos(c, 8, 19);
    lv_obj_set_size(c, kW - 16, 14);
    lv_label_set_long_mode(c, LV_LABEL_LONG_DOT);

    // Bottom: time and the red progress bar.
    bottom_ = lv_obj_create(content);
    plain(bottom_);
    lv_obj_set_size(bottom_, kW, 26);
    lv_obj_set_pos(bottom_, 0, kH - 26);
    lv_obj_set_style_bg_color(bottom_, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(bottom_, LV_OPA_60, 0);
    time_ = label(bottom_, f_time, 0xffffff, "");
    lv_obj_set_pos(time_, kTrackX, 2);
    track_ = lv_obj_create(bottom_);
    plain(track_);
    lv_obj_set_size(track_, kTrackW, 3);
    lv_obj_set_pos(track_, kTrackX, 18);
    lv_obj_set_style_bg_color(track_, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_bg_opa(track_, LV_OPA_30, 0);
    fill_ = lv_obj_create(bottom_);
    plain(fill_);
    lv_obj_set_size(fill_, 0, 3);
    lv_obj_set_pos(fill_, kTrackX, 18);
    lv_obj_set_style_bg_color(fill_, lv_color_hex(kRed), 0);
    lv_obj_set_style_bg_opa(fill_, LV_OPA_COVER, 0);
    knob_ = lv_obj_create(bottom_);
    plain(knob_);
    lv_obj_set_size(knob_, 9, 9);
    lv_obj_set_style_radius(knob_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(knob_, lv_color_hex(kRed), 0);
    lv_obj_set_style_bg_opa(knob_, LV_OPA_COVER, 0);
    lv_obj_set_pos(knob_, kTrackX - 4, 15);

    center_icon_ = label(content, f_icon, 0xffffff, view::ICON_PAUSE);
    lv_obj_set_style_bg_color(center_icon_, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(center_icon_, LV_OPA_50, 0);
    lv_obj_set_style_radius(center_icon_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_all(center_icon_, 8, 0);
    lv_obj_center(center_icon_);
    lv_obj_add_flag(center_icon_, LV_OBJ_FLAG_HIDDEN);

    toast_ = label(content, f_time, 0xffffff, "");
    lv_obj_set_style_bg_color(toast_, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(toast_, LV_OPA_70, 0);
    lv_obj_set_style_radius(toast_, 10, 0);
    lv_obj_set_style_pad_hor(toast_, 10, 0);
    lv_obj_set_style_pad_ver(toast_, 4, 0);
    lv_obj_align(toast_, LV_ALIGN_TOP_RIGHT, -8, 42);
    lv_obj_add_flag(toast_, LV_OBJ_FLAG_HIDDEN);

    bubble_ = lv_obj_create(content);
    plain(bubble_);
    lv_obj_set_style_bg_color(bubble_, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(bubble_, LV_OPA_80, 0);
    lv_obj_set_style_radius(bubble_, 8, 0);
    bubble_icon_ = label(bubble_, f_run_icon, 0xffffff, view::ICON_FAST_FORWARD);
    lv_obj_align(bubble_icon_, LV_ALIGN_LEFT_MID, 8, 0);
    bubble_time_ = label(bubble_, f_run, 0xffffff, "");
    lv_obj_align(bubble_time_, LV_ALIGN_LEFT_MID, 30, 0);
    lv_obj_add_flag(bubble_, LV_OBJ_FLAG_HIDDEN);

    set_status("Loading", "", true);
    lv_obj_add_flag(bottom_, LV_OBJ_FLAG_HIDDEN);
}

void PlayerScreen::set_status(const char* title, const char* detail, bool spinner) {
    view::set_visible_if_changed(status_, title != nullptr);
    if (!title) return;
    view::set_visible_if_changed(status_spinner_, spinner);
    view::set_label_text_if_changed(status_title_, title);
    view::set_label_text_if_changed(status_detail_, detail);
    view::set_visible_if_changed(status_detail_, detail && *detail);
}

void PlayerScreen::resolve() {
    const auto& req = view_model().play_request();
    stall_since_ = lv_tick_get();
    if (!req.local_path.empty()) {
        // A download: straight from the file, no helper, no network.
        std::error_code ec;
        if (!std::filesystem::exists(req.local_path, ec)) {
            error_ = "The file is gone";
            set_status("Can't play this download", "It was deleted or moved.\nEsc back", false);
            return;
        }
        resolved_ = true;
        player_.open(req.local_path, kW, kH, kFrameFormat, "", last_position_, "", kPlaysPixels);
        player_.set_volume(g_volume);
        return;
    }
    resolving_ = true;
    error_.clear();
    set_status("Loading", "", true);
    net::YouTube::instance().request(
        {{"cmd", "resolve"}, {"vid", req.id}}, alive_, [this](const net::YouTube::Json& reply) {
            if (!reply.value("ok", false)) {
                resolving_ = false;
                error_ = reply.value("error", "Cannot play this video");
                set_status("Can't play this video", (error_ + "\nR to retry   Esc back" + offline_hint(error_)).c_str(),
                           false);
                return;
            }
            video_url_ = reply.value("video", "");
            audio_url_ = reply.value("audio", "");
            net::YouTube::instance().set_playing(true);
            // Where an ad would come first, YouTube refuses the video until that is over.
            waiting_ = true;
            opens_at_ = lv_tick_get() + 1000 * static_cast<uint32_t>(reply.value("wait", 0));
            if (timer_) lv_timer_ready(timer_);
        });
}

void PlayerScreen::open_stream() {
    waiting_ = resolving_ = false;
    resolved_ = true;
    player_.open(video_url_, kW, kH, kFrameFormat, "", last_position_, audio_url_);
    player_.set_volume(g_volume);
}

void PlayerScreen::hold_listener(uint32_t key, bool down, void* user_data) {
    static_cast<PlayerScreen*>(user_data)->on_hold(key, down);
}

void PlayerScreen::on_hold(uint32_t key, bool down) {
    const int way = key == LV_KEY_RIGHT ? 1 : key == LV_KEY_LEFT ? -1 : 0;
    if (!down && way != held_) return;  // another key came up
    end_run();                          // let go, or another key went down
    held_ = down ? way : 0;
    held_since_ = lv_tick_get();
}

// Called on every tick: starts running once the key is held long enough, then
// moves along.
void PlayerScreen::run(const platform::MediaStatus& st) {
    using State = platform::MediaStatus::State;
    const uint32_t now = lv_tick_get();
    if (st.state == State::Error || !error_.empty()) running_ = false;  // it broke off: there is nowhere to go
    if (!running_) {
        const bool can = error_.empty() && (st.state == State::Playing || st.state == State::Paused) && st.seekable &&
                         st.duration > 0;
        if (!held_ || !can || now - held_since_ < kHoldMs) return;
        running_ = true;
        run_plays_ = st.state == State::Playing;
        run_at_ = st.position;
        run_seen_ = -10;
        run_since_ = run_tick_ = now;
        run_looked_ = now - kLookMs;
        g_knows_hold = true;
        player_.set_paused(true);
        lv_label_set_text(bubble_icon_, held_ > 0 ? view::ICON_FAST_FORWARD : view::ICON_REWIND);
    }
    const double top = std::max(10.0, st.duration / kRunAllIn);
    const double speed = std::min(top, kRunSpeed * std::exp2((now - run_since_) / 1000.0));
    run_at_ = std::clamp(run_at_ + held_ * speed * (now - run_tick_) / 1000.0, 0.0, st.duration);
    run_tick_ = now;
    // A file on the card is quick enough to show where it is; a stream only moves the bar.
    if (!view_model().play_request().local_path.empty() && !st.seeking && now - run_looked_ >= kLookMs &&
        std::fabs(run_at_ - run_seen_) >= 1) {
        run_looked_ = now;
        player_.glance(run_seen_ = run_at_);
    }
}

void PlayerScreen::end_run() {
    if (!running_) return;
    running_ = false;
    if (run_plays_) player_.play_from(run_at_);
    else player_.seek_to(run_at_);
    show_osd();
}

void PlayerScreen::toast(const char* text, uint32_t ms) {
    view::set_label_text_if_changed(toast_, text);
    toast_until_ = lv_tick_get() + ms;
    if (timer_) lv_timer_ready(timer_);
}

void PlayerScreen::show_osd() {
    osd_until_ = lv_tick_get() + kOsdMs;
    if (timer_) lv_timer_ready(timer_);
}

void PlayerScreen::tick_cb(lv_timer_t* timer) {
    static_cast<PlayerScreen*>(lv_timer_get_user_data(timer))->tick();
}

void PlayerScreen::tick() {
    using State = platform::MediaStatus::State;
    const int opens_in = waiting_ ? static_cast<int32_t>(opens_at_ - lv_tick_get()) : 0;  // ms
    if (waiting_ && opens_in <= 0) open_stream();
    const auto st = player_.status();
    run(st);

    int w = 0, h = 0;
    if (player_.take_frame(frame_seq_, frame_pixels_, w, h)) {
        lv_image_cache_drop(&frame_dsc_);
        frame_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
        frame_dsc_.header.cf = kFrameCf;
        frame_dsc_.header.w = static_cast<uint32_t>(w);
        frame_dsc_.header.h = static_cast<uint32_t>(h);
        frame_dsc_.header.stride = static_cast<uint32_t>(w * kFrameBpp);
        frame_dsc_.data = frame_pixels_.data();
        frame_dsc_.data_size = static_cast<uint32_t>(frame_pixels_.size());
        if (w != last_w_ || h != last_h_ || lv_obj_has_flag(video_, LV_OBJ_FLAG_HIDDEN)) {
            lv_image_set_src(video_, &frame_dsc_);
            lv_obj_set_size(video_, w, h);
            lv_obj_center(video_);
            lv_obj_remove_flag(video_, LV_OBJ_FLAG_HIDDEN);
            last_w_ = w;
            last_h_ = h;
        } else {
            lv_obj_invalidate(video_);
        }
    }

    // Waiting on the network: loading, seeking, or nothing left to play. Past
    // kStallMs, say the downloads play offline.
    const uint32_t now_ms = lv_tick_get();
    const bool streaming = view_model().play_request().local_path.empty();
    const bool waiting = streaming && (resolving_ || st.state == State::Opening || st.seeking || st.buffering);
    if (!waiting || waiting_) stall_since_ = now_ms;
    const bool stalled = waiting && now_ms - stall_since_ > kStallMs;

    // Status line in the middle.
    if (!error_.empty()) {
        // shown by resolve()
    } else if (waiting_) {
        set_status("Loading", ("YouTube lets it start in " + std::to_string((opens_in + 999) / 1000) + " s").c_str(),
                   true);
    } else if (resolving_ || st.state == State::Opening || (resolved_ && st.state == State::Idle)) {
        set_status("Loading", stalled ? kSlowHint : "", true);
    } else if (st.state == State::Error && st.too_big) {
        error_ = st.error;
        set_status("Play it on another device",
                   ("This video is " + st.error + ". ZeroTube plays up to 720p.\nThe file is in " +
                    folder_of(view_model().play_request().local_path) + "\nEsc back").c_str(), false);
    } else if (st.state == State::Error) {
        error_ = st.error;
        set_status("Playback stopped",
                   (st.error + "\nR to retry   Esc back" + (streaming ? offline_hint(st.error) : "")).c_str(), false);
    } else if (st.seeking && lv_obj_has_flag(video_, LV_OBJ_FLAG_HIDDEN)) {
        set_status("", stalled ? kSlowHint : "", true);
    } else if (waiting && st.state == State::Playing && now_ms - stall_since_ > kSpinnerMs) {
        set_status("Buffering", stalled ? kSlowHint : "", true);
    } else {
        set_status(nullptr, nullptr, false);
    }
    if (st.state == State::Playing || st.state == State::Paused) last_position_ = st.position;

    // Controls.
    const uint32_t now = lv_tick_get();
    const bool playing_ok = st.state == State::Playing || st.state == State::Paused || st.state == State::Ended;
    const bool osd = running_ || resolving_ || !error_.empty() || st.state != State::Playing || st.seeking ||
                     static_cast<int32_t>(osd_until_ - now) > 0;
    const double at = running_ ? run_at_ : st.position;
    view::set_visible_if_changed(top_, osd);
    view::set_visible_if_changed(bottom_, osd && playing_ok);
    if (osd && playing_ok) {
        std::string t = clock_text(at);
        if (st.duration > 0) t += " / " + clock_text(st.duration);
        view::set_label_text_if_changed(time_, t.c_str());
        const int fw = st.duration > 0 ? static_cast<int>(std::lround(kTrackW * std::clamp(at / st.duration, 0.0, 1.0)))
                                       : 0;
        if (fw != fill_w_) {
            fill_w_ = fw;
            lv_obj_set_width(fill_, fw);
            lv_obj_set_x(knob_, kTrackX + fw - 4);
        }
    }
    if (running_) {
        const std::string t = clock_text(at);
        view::set_label_text_if_changed(bubble_time_, t.c_str());
        const int w = 30 + 10 * static_cast<int>(t.size()) + 4;
        lv_obj_set_size(bubble_, w, 24);
        lv_obj_set_pos(bubble_, std::clamp(kTrackX + fill_w_ - w / 2, 4, kW - 4 - w), kH - 26 - 28);
    }
    view::set_visible_if_changed(bubble_, running_);
    const bool paused = st.state == State::Paused && !running_;
    const bool ended = st.state == State::Ended && !running_;
    view::set_visible_if_changed(center_icon_, (paused || ended) && error_.empty());
    if (paused || ended) {
        view::set_label_text_if_changed(center_icon_, ended ? view::ICON_ARROW_CLOCKWISE : view::ICON_PLAY);
    }
    view::set_visible_if_changed(toast_, static_cast<int32_t>(toast_until_ - now) > 0);

    // Idle (paused, ended, failed): slow the poll right down.
    const bool active = running_ || resolving_ || st.state == State::Playing || st.state == State::Opening || st.seeking ||
                        static_cast<int32_t>(osd_until_ - now) > 0 || static_cast<int32_t>(toast_until_ - now) > 0;
    lv_timer_set_period(timer_, active ? 15 : 250);
}

bool PlayerScreen::key_handler(uint32_t key, void* user_data) {
    return static_cast<PlayerScreen*>(user_data)->on_key(key);
}

bool PlayerScreen::on_key(uint32_t key) {
    using State = platform::MediaStatus::State;
    const auto st = player_.status();
    if (!error_.empty() && (key == LV_KEY_ENTER || key == ' ' || key == LV_KEY_LEFT || key == LV_KEY_RIGHT)) {
        return true;  // there is nothing to pause or skip in; R starts it again
    }
    switch (key) {
        case LV_KEY_ESC:
        case LV_KEY_BACKSPACE:
            player_.stop();
            view_model().open_page(model::AppPage::Browse);
            return true;
        case LV_KEY_ENTER:
        case ' ':
            if (st.state == State::Ended) {
                player_.seek_to(0);
                player_.set_paused(false);
            } else {
                player_.toggle_pause();
            }
            show_osd();
            return true;
        case LV_KEY_LEFT:
        case LV_KEY_RIGHT:
            if (!st.seekable) {
                toast("Live: no skipping");
            } else {
                player_.seek_by(key == LV_KEY_LEFT ? -10 : 10);
                presses_ = lv_tick_elaps(pressed_at_) < 1000 ? presses_ + 1 : 1;
                pressed_at_ = lv_tick_get();
                if (presses_ == 4 && !g_knows_hold) {
                    toast("Hold the key to go faster", 3000);
                    g_knows_hold = true;
                }
            }
            show_osd();
            return true;
        case LV_KEY_UP:
        case LV_KEY_DOWN: {
            g_volume = std::clamp(g_volume + (key == LV_KEY_UP ? 10 : -10), 0, 150);
            player_.set_volume(g_volume);
            char buf[32];
            std::snprintf(buf, sizeof(buf), "Volume %d%%", g_volume);
            toast(buf);
            return true;
        }
        case 'r':
        case 'R':
            if (!error_.empty() || st.state == State::Error) {
                player_.stop();
                resolved_ = false;
                lv_obj_add_flag(video_, LV_OBJ_FLAG_HIDDEN);
                resolve();
            }
            return true;
        default:
            show_osd();
            return true;
    }
}

}  // namespace screen
