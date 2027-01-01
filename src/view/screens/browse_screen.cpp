/*
 * SPDX-FileCopyrightText: 2026 ZeroTube contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include "browse_screen.h"

#ifndef APP_LAUNCHER_NAME
#define APP_LAUNCHER_NAME "ZeroTube"
#endif

#include "asset_manager.h"
#include "label_util.h"
#include "linux_input.h"
#include "theme.h"
#include "ui_const.h"
#include "youtube_service.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <set>

namespace screen {

namespace {

// ---- YouTube dark palette ---------------------------------------------------
constexpr uint32_t kBg = 0x0f0f0f;
constexpr uint32_t kRed = 0xff0033;
constexpr uint32_t kText = 0xf1f1f1;
constexpr uint32_t kMuted = 0xaaaaaa;
constexpr uint32_t kChip = 0x272727;
constexpr uint32_t kChipActive = 0xf1f1f1;
// The selected row: a lighter fill plus a red bar on its left edge. The fill
// alone (0x272727 on 0x0f0f0f) was too faint to find on the LCD.
constexpr uint32_t kSelected = 0x3f3f3f;
constexpr int kSelectedBarW = 3;
constexpr uint32_t kPlaceholder = 0x222222;
constexpr uint32_t kSearchBg = 0x121212;
constexpr uint32_t kSearchBorder = 0x303030;
constexpr uint32_t kLink = 0x3ea6ff;
// The key hint line: near-white, so it reads on the LCD (was 0xaaaaaa).
constexpr uint32_t kHintText = 0xe6e6e6;

void style_selectable(lv_obj_t* row) {
    lv_obj_set_style_bg_color(row, lv_color_hex(kSelected), 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_LEFT, 0);
    lv_obj_set_style_border_width(row, kSelectedBarW, 0);
    lv_obj_set_style_border_color(row, lv_color_hex(kRed), 0);
}

void set_selected(lv_obj_t* row, bool selected) {
    const lv_opa_t opa = selected ? LV_OPA_COVER : LV_OPA_TRANSP;
    lv_obj_set_style_bg_opa(row, opa, 0);
    lv_obj_set_style_border_opa(row, opa, 0);
}

// ---- layout (320x170) -----------------------------------------------------
constexpr int kW = 320;
constexpr int kHeaderH = 28;
constexpr int kHintH = 15;
constexpr int kBodyH = 170 - kHeaderH - kHintH;
constexpr int kRowH = 42;
constexpr int kNoteH = 30;  // "no sign-in needed" note above the signed-out home list
constexpr int kThumbW = 64;
constexpr int kThumbH = 36;
constexpr int kCardH = 36;     // Account: profile card, then up to 5 menu rows
constexpr int kMenuRowH = 18;

enum List { kHome = 0, kSubs = 1, kAccountList = 2, kSearch = 3, kDownloads = 4, kListCount = 5 };

struct AccountFeed {
    const char* label;
    const char* icon;
    const char* feed;
};
constexpr AccountFeed kAccountFeeds[] = {
    {"History", view::ICON_CLOCK_COUNTER, "history"},
    {"Watch later", view::ICON_CLOCK_COUNTER, "watchlater"},
    {"Liked videos", view::ICON_THUMBS_UP, "liked"},
};
constexpr int kAccountFeedCount = 3;

enum class MenuAction { Feed0, Feed1, Feed2, SignIn, SignOut, Engine, Downloads };

struct ListState {
    std::vector<net::Video> items;
    bool loaded = false;
    bool loading = false;
    bool needs_signin = false;
    bool popular = false;  // signed-out home: popular near you, not personal picks
    bool expired = false;  // signed in, but YouTube no longer accepts the cookies
    std::string error;
    int selected = 0;
};

// The quality choice that D opens over a list.
struct Picker {
    bool open = false;
    bool loading = false;
    bool downloaded = false;  // a file for this video already exists
    std::string error;
    net::Video video;
    std::vector<std::pair<int, long long>> options;  // height (0 = best there is), bytes
    int selected = 0;
};
constexpr int kPickerRows = 4;  // in each of its two columns: up to 480p on the left, 720p and more on the right
constexpr int kPickerMax = 2 * kPickerRows;
constexpr int kScreenPlays = 240;  // what the player shows on the 320x170 panel
constexpr int kPlaysUpTo = 720;    // bigger downloads are for another device (kPlaysPixels in player_screen.cpp)

}  // namespace

struct BrowseState {
    int tab = 0;  // 0 For you, 1 Subs, 2 Account
    bool typing = false;
    std::string draft;
    std::string query;
    bool in_search = false;
    ListState lists[kListCount];
    int requests[kListCount] = {};  // the newest request for each list; older answers are dropped
    int account_feed = -1;  // which of kAccountFeeds is open in the Account tab; -1 = the menu
    int menu_selected = 0;
    // account
    int account_request = 0;
    bool account_loaded = false;
    bool account_loading = false;
    std::string name, handle, account_error;
    bool expired = false;
    // sign-in page
    bool signin = false;
    bool signin_loading = false;
    std::vector<std::string> signin_urls;
    // engine
    std::string engine_step;
    bool engine_tried = false;   // set up by itself once in this run
    std::string engine_error;    // why there is still none, for the page that offers it again
    bool last_signed_in = false;  // what the lists were loaded under
    lv_timer_t* hold_timer = nullptr;
    // downloads
    bool in_downloads = false;  // the Downloads list is open in the Account tab
    int downloads_run = 0;      // the helper run the list came from: a new one starts over
    std::set<std::string> deleting;  // progress still on its way for these is ignored
    Picker picker;
    std::string confirm_delete;  // vid that one more X deletes
    std::string flash;           // a short note in the hint line
    uint32_t flash_until = 0;
    // reminders about new versions
    std::string reminder;        // the one N answers, as long as it is what `flash` says
    bool reminders = true;
    std::function<bool(bool on)> reminders_changed;

    BrowseScreen* live = nullptr;
    // Requests made for the state (not a screen) are owned by this, which
    // never expires: a feed that finishes while the player is open is kept.
    std::shared_ptr<int> owner = std::make_shared<int>(0);
};

namespace {

BrowseState& S() {
    static BrowseState state;
    return state;
}

void notify() {
    if (S().live) S().live->refresh();
}

int current_list() {
    auto& s = S();
    if (s.in_search) return kSearch;
    if (s.tab == 0) return kHome;
    if (s.tab == 1) return kSubs;
    if (s.in_downloads) return kDownloads;
    return s.account_feed >= 0 ? kAccountList : -1;
}

std::string format_duration(int seconds) {
    if (seconds <= 0) return "";
    char buf[16];
    const int h = seconds / 3600, m = (seconds / 60) % 60, sec = seconds % 60;
    if (h > 0) std::snprintf(buf, sizeof(buf), "%d:%02d:%02d", h, m, sec);
    else std::snprintf(buf, sizeof(buf), "%d:%02d", m, sec);
    return buf;
}

std::string format_views(long long views) {
    if (views <= 0) return "";
    char buf[32];
    if (views >= 1000000000LL) std::snprintf(buf, sizeof(buf), "%.1fB views", views / 1e9);
    else if (views >= 1000000) std::snprintf(buf, sizeof(buf), "%.1fM views", views / 1e6);
    else if (views >= 1000) std::snprintf(buf, sizeof(buf), "%.0fK views", views / 1e3);
    else std::snprintf(buf, sizeof(buf), "%lld views", views);
    std::string out = buf;
    const auto dot0 = out.find(".0");
    if (dot0 != std::string::npos && dot0 + 2 < out.size() && !std::isdigit(static_cast<unsigned char>(out[dot0 + 2]))) {
        out.erase(dot0, 2);  // "1.0M" -> "1M"
    }
    return out;
}

// Empties a list; an answer still on its way for it will not fill it again.
void reset_list(int list) {
    ++S().requests[list];
    S().lists[list] = ListState{};
}

// Another account, or none: what was loaded so far belongs to the old one.
void reset_account() {
    auto& s = S();
    for (int i = 0; i < kListCount; ++i) {
        if (i != kDownloads) reset_list(i);  // files on the device stay what they are
    }
    ++s.account_request;
    s.account_loading = false;
    s.account_loaded = false;
    s.name.clear();
    s.handle.clear();
    s.expired = false;
    s.account_feed = -1;
    s.menu_selected = 0;
}

void load_list(int list, const std::string& feed_or_query) {
    auto& s = S();
    auto& l = s.lists[list];
    const int number = ++s.requests[list];
    l.loading = true;
    l.error.clear();
    l.needs_signin = false;
    l.expired = false;
    net::YouTube::Json req;
    if (list == kSearch) {
        req = {{"cmd", "search"}, {"q", feed_or_query}, {"limit", 25}};
    } else if (list == kDownloads) {
        req = {{"cmd", "downloads"}};
    } else {
        req = {{"cmd", "feed"}, {"feed", feed_or_query}, {"limit", 30}};
    }
    net::YouTube::instance().request(req, s.owner, [list, number](const net::YouTube::Json& reply) {
        if (S().requests[list] != number) return;  // the list is for something else by now
        auto& l = S().lists[list];
        if (list == kDownloads) S().downloads_run = net::YouTube::instance().run();
        l.loading = false;
        l.loaded = true;
        if (!reply.value("ok", false)) {
            l.error = reply.value("error", "Something went wrong");
        } else {
            l.items = net::parse_videos(reply);
            l.needs_signin = reply.value("needs_signin", false);
            l.popular = reply.value("popular", false);
            l.expired = reply.value("expired", false);
            if (l.expired) S().expired = true;  // the Account tab says so too
            if (list != kDownloads) l.selected = 0;  // a refresh keeps the place in Downloads
            std::vector<std::string> ids;
            for (const auto& v : l.items) ids.push_back(v.id);
            net::YouTube::instance().prefetch_thumbnails(ids);
        }
        notify();
    });
    notify();
}

const char* feed_for_list(int list) {
    if (list == kHome) return "home";
    if (list == kSubs) return "subs";
    if (list == kAccountList && S().account_feed >= 0) return kAccountFeeds[S().account_feed].feed;
    return "";
}

void load_account() {
    auto& s = S();
    if (s.account_loading) return;
    s.account_loading = true;
    const int number = ++s.account_request;
    net::YouTube::instance().request({{"cmd", "account"}}, s.owner, [number](const net::YouTube::Json& reply) {
        auto& s = S();
        if (s.account_request != number) return;  // signed out, or in as someone else, meanwhile
        s.account_loading = false;
        s.account_loaded = true;
        s.account_error = reply.value("ok", false) ? reply.value("error", "") : reply.value("error", "Failed");
        s.name = reply.value("name", "");
        s.handle = reply.value("handle", "");
        s.expired = reply.value("expired", false);
        if (reply.contains("signed_in")) net::YouTube::instance().set_signed_in(reply.value("signed_in", false));
        net::YouTube::instance().load_avatar(reply.value("avatar", ""));
        notify();
    });
}

// What a fresh look at the current tab needs.
void ensure_loaded() {
    auto& s = S();
    auto& yt = net::YouTube::instance();
    // Downloads need no engine and no network; the Account menu shows their count.
    const auto& dl = s.lists[kDownloads];
    if (s.tab == 2 && !dl.loading && (!dl.loaded || s.downloads_run != yt.run())) load_list(kDownloads, "");
    if (!yt.engine_installed()) return;
    const int list = current_list();
    if (list >= 0 && list != kSearch && list != kDownloads) {
        auto& l = s.lists[list];
        if (!l.loaded && !l.loading) load_list(list, feed_for_list(list));
    }
    if (s.tab == 2 && yt.signed_in() && !s.account_loaded) load_account();
}

std::vector<MenuAction> menu_actions() {
    auto& yt = net::YouTube::instance();
    // Downloads first: it is what works when the internet does not.
    std::vector<MenuAction> out{MenuAction::Downloads};
    if (!yt.engine_installed()) {
        out.push_back(MenuAction::Engine);
    } else if (yt.signed_in() && S().expired) {
        // History, Watch later and Liked need a working sign-in too.
        out.insert(out.end(), {MenuAction::SignIn, MenuAction::SignOut});
    } else if (yt.signed_in()) {
        out.insert(out.end(), {MenuAction::Feed0, MenuAction::Feed1, MenuAction::Feed2, MenuAction::SignOut});
    } else {
        out.push_back(MenuAction::SignIn);
    }
    return out;
}

void style_plain(lv_obj_t* obj) {
    lv_obj_remove_style_all(obj);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
}

lv_obj_t* make_label(lv_obj_t* parent, const lv_font_t* font, uint32_t color, const char* text) {
    auto* l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_label_set_text(l, text);
    return l;
}

std::string format_size(long long bytes) {
    if (bytes <= 0) return "";
    char buf[24];
    const double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
    if (mb >= 1024) std::snprintf(buf, sizeof(buf), "%.1f GB", mb / 1024);
    else if (mb >= 10) std::snprintf(buf, sizeof(buf), "%.0f MB", mb);
    else std::snprintf(buf, sizeof(buf), "%.1f MB", std::max(mb, 0.1));
    return buf;
}

std::string quality_name(int height) {
    return height > 0 ? std::to_string(height) + "p" : "Best";
}

// What the picker says about the highlighted quality (two lines at most).
const char* picker_note(int height) {
    if (height == 0) return "The best YouTube has for this video. Above 720p it only plays on another device.";
    if (height < kScreenPlays) return "The quickest to download, but a little blurry on this screen.";
    if (height == kScreenPlays) return "The size for this screen. Bigger ones hardly look better here.";
    if (height <= kPlaysUpTo) return "Plays here too, but hardly looks better than 240p.";
    return "Doesn't play here, only on another device: copy the file from Videos/zerotube.";
}

// The second line of a Downloads row, and its colour.
std::string download_meta(const net::Video& v, uint32_t& color) {
    color = kMuted;
    const std::string q = quality_name(v.height);
    const std::string size = format_size(v.size);
    std::string out;
    if (v.state == "downloading" && v.offline) {
        color = kRed;
        out = "No connection, trying again  \xC2\xB7  " + std::to_string(v.pct) + "%";
    } else if (v.state == "downloading") {
        color = kLink;
        out = "Downloading " + std::to_string(v.pct) + "%  \xC2\xB7  " + q;
        if (!size.empty()) out += "  \xC2\xB7  " + size;
    } else if (v.state == "queued") {
        color = kLink;
        out = "Waiting to download  \xC2\xB7  " + q;
    } else if (v.state == "saving") {
        color = kLink;
        out = "Saving  \xC2\xB7  " + q;
    } else if (v.state == "failed") {
        color = kRed;
        out = "Failed: " + (v.error.empty() ? std::string("no connection?") : v.error) + "  \xC2\xB7  D retry";
    } else if (v.state == "stopped") {
        color = kRed;
        out = "Stopped  \xC2\xB7  D to resume  \xC2\xB7  " + q;
    } else {
        out = v.channel;
        if (v.height > 0) out += (out.empty() ? "" : "  \xC2\xB7  ") + q;
        if (!size.empty()) out += (out.empty() ? "" : "  \xC2\xB7  ") + size;
    }
    return out;
}

// The highlighted download plays here; a bigger one is for another device.
bool selected_plays(const ListState& l) {
    return l.selected < 0 || l.selected >= static_cast<int>(l.items.size()) ||
           l.items[static_cast<std::size_t>(l.selected)].height <= kPlaysUpTo;
}

// Something is said in the hint line right now.
bool flashing() {
    return !S().flash.empty() && static_cast<int32_t>(S().flash_until - lv_tick_get()) > 0;
}

void flash(const std::string& text, uint32_t ms = 4000) {
    auto& s = S();
    s.flash = text;
    s.flash_until = lv_tick_get() + ms;
    if (s.live) s.live->refresh_hint();
    lv_timer_t* t = lv_timer_create(
        [](lv_timer_t*) {
            if (S().live) S().live->refresh_hint();
        },
        ms + 50, nullptr);
    lv_timer_set_repeat_count(t, 1);
}

void start_download(const net::Video& v, int height) {
    auto& s = S();
    net::YouTube::instance().request(
        {{"cmd", "download"}, {"vid", v.id}, {"height", height}, {"title", v.title}, {"channel", v.channel},
         {"duration", v.duration}},
        s.owner, [](const net::YouTube::Json& reply) {
            if (!reply.value("ok", false)) flash("Can't download: " + reply.value("error", std::string("failed")));
        });
    flash("Downloading " + quality_name(height) + ": see Account (3) > Downloads");
}

void open_picker(const net::Video& v) {
    auto& p = S().picker;
    p = Picker{};
    p.open = true;
    p.video = v;
    if (v.live) {
        p.error = "Live streams can't be downloaded.";
        notify();
        return;
    }
    p.loading = true;
    const std::string vid = v.id;
    net::YouTube::instance().request({{"cmd", "dl_formats"}, {"vid", vid}}, S().owner,
                                     [vid](const net::YouTube::Json& reply) {
        auto& p = S().picker;
        if (!p.open || p.video.id != vid) return;  // closed or another video meanwhile
        p.loading = false;
        if (!reply.value("ok", false)) {
            p.error = reply.value("error", std::string("Couldn't check this video"));
            notify();
            return;
        }
        p.downloaded = reply.value("downloaded", false);
        if (p.video.title.empty()) p.video.title = reply.value("title", "");
        if (p.video.duration <= 0) p.video.duration = reply.value("duration", 0);
        for (const auto& o : reply.value("options", net::YouTube::Json::array())) {
            if (static_cast<int>(p.options.size()) >= kPickerMax) break;
            p.options.emplace_back(o.value("height", 0), o.value("size", 0LL));
        }
        // Start on what the screen plays, or the nearest smaller.
        p.selected = 0;
        for (std::size_t i = 0; i < p.options.size(); ++i) {
            if (p.options[i].first <= kScreenPlays) p.selected = static_cast<int>(i);
        }
        notify();
    });
    notify();
}

// Folds a helper "dl" event into the Downloads list. True when the row set or
// a row's state changed (the body needs a rebuild), false for progress only.
bool apply_download(const net::Video& v) {
    if (S().deleting.count(v.id)) return false;
    auto& l = S().lists[kDownloads];
    if (v.state == "done") flash("Downloaded: " + v.title);
    else if (v.state == "failed") flash("Download failed: " + (v.error.empty() ? std::string("no connection?") : v.error));
    for (auto& item : l.items) {
        if (item.id != v.id) continue;
        const bool changed = item.state != v.state;
        item = v;
        return changed;
    }
    if (!l.loaded) return false;  // fetched in full when opened
    l.items.insert(l.items.begin(), v);
    if (!l.items.empty() && l.selected > 0) ++l.selected;  // stay on the same row
    return true;
}

int active_downloads(int& pct) {
    int n = 0;
    pct = -1;
    for (const auto& v : S().lists[kDownloads].items) {
        if (v.state == "downloading" || v.state == "saving") {
            ++n;
            pct = v.pct;
        } else if (v.state == "queued") {
            ++n;
        }
    }
    return n;
}

}  // namespace

// ---------------------------------------------------------------------------

BrowseScreen::BrowseScreen(viewmodel::BaseViewModel& view_model, app::AssetManager& assets)
    : BaseScreen(view_model, assets) {
    init();
    S().live = this;
    platform::set_screen_key_handler(key_handler, this);
    platform::set_key_hold_listener(hold_listener, this);
    if (S().typing) platform::set_text_input_mode(true);
    BrowseScreen* self = this;
    listener_ = net::YouTube::instance().add_listener(alive_, [self](const net::YouTube::Json& ev) {
        const std::string name = ev.value("ev", "");
        auto& s = S();
        auto& yt = net::YouTube::instance();
        if (name == "thumb_ready") {
            const std::string vid = ev.value("vid", "");
            if (vid == "@avatar") self->refresh();
            else self->thumbnail_ready(vid);
        } else if (name == "thumb_dropped") {
            self->thumbnail_dropped(ev.value("vid", ""));
        } else if (name == "ready") {
            // New cookies (a sender that restarts the helper after uploading)
            // or removed ones: everything loaded under the old state is stale.
            // An expired sign-in counts too: the helper restarts when someone
            // sends fresh cookies to the device.
            if (yt.signed_in() != s.last_signed_in || s.expired) {
                s.last_signed_in = yt.signed_in();
                reset_account();
            }
            if (!yt.engine_installed() && !yt.engine_busy() && s.engine_error.empty()) {
                if (!s.engine_tried) {
                    s.engine_tried = true;
                    yt.setup_engine();  // first run: fetch yt-dlp without asking
                } else {  // it was set up and still does not start: do not go round in circles
                    s.engine_error = yt.engine_problem() + ".\nPress OK to set it up again.";
                }
            }
            ensure_loaded();
            self->refresh();
        } else if (name == "dl") {
            const net::Video v = net::parse_video(ev.value("item", net::YouTube::Json::object()));
            if (!v.id.empty()) self->download_changed(v.id, apply_download(v));
        } else if (name == "engine_step") {
            s.engine_step = ev.value("text", "");
            self->refresh();
        } else if (name == "engine_done") {
            s.engine_error = ev.value("ok", false)
                                 ? ""
                                 : "Could not download yt-dlp. Check Wi-Fi, then press OK to try again.";
            s.engine_step = ev.value("text", "");
            if (!yt.ready() || yt.engine_installed()) flash(s.engine_step);  // an update; a first setup has its page
            self->refresh();
        } else if (name == "signed_in") {
            s.signin = false;
            yt.set_signed_in(true);
            s.last_signed_in = true;
            reset_account();
            ensure_loaded();
            self->refresh();
        }
    });
}

BrowseScreen::~BrowseScreen() {
    platform::clear_key_hold_listener(this);
    if (S().hold_timer) {
        lv_timer_delete(S().hold_timer);
        S().hold_timer = nullptr;
    }
    net::YouTube::instance().remove_listener(listener_);
    platform::clear_screen_key_handler(this);
    if (S().live == this) S().live = nullptr;
}

const lv_font_t* BrowseScreen::font(const char* file, uint32_t size, const lv_font_t* fallback) {
    const lv_font_t* f = assets().load_font(file, size);
    return f ? f : fallback;
}

void BrowseScreen::build_content(lv_obj_t* content) {
    f_logo_ = font("inter-bold.ttf", 15, &lv_font_montserrat_14);
    f_chip_ = font("inter-medium.ttf", 11, &lv_font_montserrat_12);
    f_title_ = font("inter-medium.ttf", 12, &lv_font_montserrat_12);
    f_small_ = font("inter-regular.ttf", 10, &lv_font_montserrat_12);
    f_big_ = font("inter-semibold.ttf", 14, &lv_font_montserrat_14);
    f_icon_ = font("Phosphor-Fill.ttf", 12, &lv_font_montserrat_12);
    f_icon_big_ = font("Phosphor-Fill.ttf", 28, &lv_font_montserrat_28);

    lv_obj_set_style_bg_color(content, lv_color_hex(kBg), 0);
    lv_obj_set_style_bg_opa(content, LV_OPA_COVER, 0);

    build_header(content);

    body_ = lv_obj_create(content);
    style_plain(body_);
    lv_obj_set_size(body_, kW, kBodyH);
    lv_obj_set_pos(body_, 0, kHeaderH);

    hint_ = make_label(content, f_small_, kHintText, "");
    lv_obj_set_width(hint_, kW - 16);
    lv_label_set_long_mode(hint_, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(hint_, 8, 170 - kHintH + 1);

    ensure_loaded();
    refresh();
}

void BrowseScreen::build_header(lv_obj_t* parent) {
    header_ = lv_obj_create(parent);
    style_plain(header_);
    lv_obj_set_size(header_, kW, kHeaderH);
    lv_obj_set_pos(header_, 0, 0);

    // Logo: the red rounded play button and the wordmark.
    logo_ = lv_obj_create(header_);
    style_plain(logo_);
    lv_obj_set_size(logo_, 112, kHeaderH);  // fits "ZeroTube"; the chips start at ~x 124
    lv_obj_set_pos(logo_, 6, 0);
    auto* badge = lv_obj_create(logo_);
    style_plain(badge);
    lv_obj_set_size(badge, 21, 15);
    lv_obj_align(badge, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_radius(badge, 4, 0);
    lv_obj_set_style_bg_color(badge, lv_color_hex(kRed), 0);
    lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
    auto* tri = make_label(badge, f_icon_, 0xffffff, view::ICON_PLAY);
    lv_obj_set_style_text_font(tri, font("Phosphor-Fill.ttf", 9, &lv_font_montserrat_12), 0);
    lv_obj_center(tri);
    auto* word = make_label(logo_, f_logo_, kText, logo_name());
    logo_word_ = word;
    lv_obj_set_style_text_letter_space(word, -1, 0);
    lv_obj_align(word, LV_ALIGN_LEFT_MID, 24, -1);

    // Tabs as chips, right of the logo.
    chips_ = lv_obj_create(header_);
    style_plain(chips_);
    lv_obj_set_size(chips_, LV_SIZE_CONTENT, kHeaderH);
    lv_obj_set_flex_flow(chips_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(chips_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(chips_, 4, 0);
    lv_obj_align(chips_, LV_ALIGN_RIGHT_MID, -26, 0);
    static const char* const kNames[3] = {"For you", "Subs", "Account"};
    for (int i = 0; i < 3; ++i) {
        auto* chip = lv_obj_create(chips_);
        style_plain(chip);
        lv_obj_set_size(chip, LV_SIZE_CONTENT, 20);
        lv_obj_set_style_radius(chip, 7, 0);
        lv_obj_set_style_pad_hor(chip, 8, 0);
        lv_obj_set_style_bg_opa(chip, LV_OPA_COVER, 0);
        auto* label = make_label(chip, f_chip_, kText, kNames[i]);
        lv_obj_center(label);
        chip_[i] = chip;
    }

    search_icon_ = make_label(header_, font("Phosphor-Fill.ttf", 15, &lv_font_montserrat_14), kText,
                              view::ICON_MAGNIFYING_GLASS);
    lv_obj_align(search_icon_, LV_ALIGN_RIGHT_MID, -7, 0);

    // The search field, shown instead of the logo and chips while typing.
    search_box_ = lv_obj_create(header_);
    style_plain(search_box_);
    lv_obj_set_size(search_box_, kW - 12, 22);
    lv_obj_align(search_box_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_radius(search_box_, 11, 0);
    lv_obj_set_style_bg_color(search_box_, lv_color_hex(kSearchBg), 0);
    lv_obj_set_style_bg_opa(search_box_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(search_box_, lv_color_hex(kSearchBorder), 0);
    lv_obj_set_style_border_width(search_box_, 1, 0);
    auto* glass = make_label(search_box_, f_icon_, kMuted, view::ICON_MAGNIFYING_GLASS);
    lv_obj_align(glass, LV_ALIGN_LEFT_MID, 9, 0);
    search_text_ = make_label(search_box_, f_title_, kText, "");
    lv_obj_set_width(search_text_, kW - 50);
    lv_label_set_long_mode(search_text_, LV_LABEL_LONG_CLIP);
    lv_obj_align(search_text_, LV_ALIGN_LEFT_MID, 27, 0);
}

void BrowseScreen::update_header() {
    auto& s = S();
    const bool typing = s.typing;
    view::set_visible_if_changed(logo_, !typing);
    view::set_visible_if_changed(chips_, !typing);
    view::set_visible_if_changed(search_icon_, !typing);
    view::set_visible_if_changed(search_box_, typing);
    for (int i = 0; i < 3; ++i) {
        // In search results no tab is lit: the list is not any of them.
        const bool active = !s.in_search && s.tab == i;
        lv_obj_set_style_bg_color(chip_[i], lv_color_hex(active ? kChipActive : kChip), 0);
        lv_obj_set_style_text_color(lv_obj_get_child(chip_[i], 0), lv_color_hex(active ? 0x0f0f0f : kText), 0);
    }
    if (typing) set_query_text();
}

void BrowseScreen::set_query_text() {
    const auto& d = S().draft;
    if (d.empty()) {
        lv_obj_set_style_text_color(search_text_, lv_color_hex(0x717171), 0);
        view::set_label_text_if_changed(search_text_, "Search YouTube");
    } else {
        lv_obj_set_style_text_color(search_text_, lv_color_hex(kText), 0);
        // Keep the end (where you type) in view.
        std::string shown = d + "|";
        view::set_label_text_if_changed(search_text_, shown.c_str());
    }
}

void BrowseScreen::refresh() {
    if (!body_) return;
    update_header();
    rebuild_body();
    update_hint();
}

void BrowseScreen::set_hint(const std::string& text, bool flash) {
    lv_obj_set_style_text_color(hint_, lv_color_hex(flash ? 0xffffff : kHintText), 0);
    view::set_label_text_if_changed(hint_, text.c_str());
}

bool BrowseScreen::show_reminder(const std::string& text) {
    auto& s = S();
    if (!s.live || flashing() || s.typing || s.picker.open || s.signin || !s.confirm_delete.empty()) return false;
    s.reminder = text + "   N don't remind me again";
    flash(s.reminder, 10000);
    return true;
}

void BrowseScreen::set_reminders(bool on, std::function<bool(bool on)> changed) {
    S().reminders = on;
    S().reminders_changed = std::move(changed);
}

// N: off while a reminder shows, on again in the Account tab.
bool BrowseScreen::on_reminder_key() {
    auto& s = S();
    const bool asked = s.reminders ? flashing() && s.flash == s.reminder
                                   : current_list() < 0 && !s.signin && !s.picker.open;
    if (!asked || !s.reminders_changed) return false;
    s.reminders = !s.reminders;
    if (!s.reminders_changed(s.reminders)) flash("Couldn't save that: it only counts until you leave");
    else flash(s.reminders ? "Reminders about new versions are on" : "No more reminders. Back on: Account (3), then N");
    return true;
}

void BrowseScreen::update_hint() {
    auto& s = S();
    static char buf[96];
    const char* text = buf;
    if (flashing()) {
        set_hint(s.flash, true);
        return;
    }
    s.flash.clear();
    const int list = current_list();
    if (s.typing) {
        text = "Type to search   OK search   Esc cancel";
    } else if (s.picker.open) {
        const auto n = static_cast<int>(s.picker.options.size());
        if (n > 1) std::snprintf(buf, sizeof(buf), "OK download   1-%d pick   Esc cancel", n);
        else text = n == 1 ? "OK download   Esc cancel" : "Esc cancel";
    } else if (list == kDownloads) {
        if (!s.confirm_delete.empty()) text = "Ctrl+Del again to delete   any other key keeps it";
        else if (s.lists[kDownloads].items.empty()) text = "Esc back";
        else if (selected_plays(s.lists[kDownloads])) text = "OK play offline   Ctrl+Del delete   Esc back";
        else text = "For another device   Ctrl+Del delete   Esc back";
    } else if (s.signin) {
        text = "Esc stop signing in";
    } else if (current_list() >= 0 && !s.lists[current_list()].items.empty()) {
        text = s.in_search ? "OK play   D download   S search   Esc back"
                           : "OK play   D download   S search   R refresh   1 2 3";
        if (s.tab == 2 && !s.in_search) text = "OK play   D download   R refresh   Esc back";
    } else if (s.tab == 2) {
        const auto& yt = net::YouTube::instance();
        if (yt.engine_installed() && yt.engine_busy()) {
            std::snprintf(buf, sizeof(buf), "%s...", s.engine_step.c_str());
        } else if (yt.engine_installed()) {
            std::snprintf(buf, sizeof(buf), "OK open   U update yt-dlp %s%s", yt.engine_version().c_str(),
                          s.reminders ? "" : "   N turn reminders on");
        } else {
            std::snprintf(buf, sizeof(buf), "OK install");
        }
    } else {
        text = "S search   1 2 3 tabs";
    }
    set_hint(text, false);
}

void BrowseScreen::build_message(const char* icon, const char* title, const char* detail, bool spinner) {
    auto* box = lv_obj_create(body_);
    style_plain(box);
    lv_obj_set_size(box, kW - 24, kBodyH);
    lv_obj_center(box);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(box, 4, 0);
    if (spinner) {
        auto* sp = lv_spinner_create(box);
        lv_obj_set_size(sp, 26, 26);
        lv_obj_set_style_arc_width(sp, 3, LV_PART_MAIN);
        lv_obj_set_style_arc_width(sp, 3, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(sp, lv_color_hex(0x303030), LV_PART_MAIN);
        lv_obj_set_style_arc_color(sp, lv_color_hex(kRed), LV_PART_INDICATOR);
    } else if (icon) {
        make_label(box, f_icon_big_, kMuted, icon);
    }
    if (title && *title) {
        auto* t = make_label(box, f_big_, kText, title);
        lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
    }
    if (detail && *detail) {
        auto* d = make_label(box, f_small_, kMuted, detail);
        lv_obj_set_width(d, kW - 40);
        lv_label_set_long_mode(d, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(d, LV_TEXT_ALIGN_CENTER, 0);
    }
}

void BrowseScreen::rebuild_body() {
    lv_obj_clean(body_);
    rows_.clear();
    menu_rows_.clear();
    shown_list_ = -1;
    auto& s = S();
    auto& yt = net::YouTube::instance();

    if (!yt.ready()) {
        build_message(nullptr, "Starting", "", true);
        return;
    }
    if (s.picker.open) {
        build_picker();
        return;
    }
    const bool downloads = current_list() == kDownloads;
    if (!yt.engine_installed() && !downloads && (s.tab != 2 || yt.engine_busy())) {
        if (yt.engine_busy()) {
            build_message(nullptr, "Setting up YouTube", s.engine_step.empty() ? "Getting yt-dlp" : s.engine_step.c_str(),
                          true);
        } else {
            build_message(view::ICON_DOWNLOAD, "YouTube engine needed",
                          s.engine_error.empty() ? "Press OK to download yt-dlp (about 15 MB)."
                                                 : s.engine_error.c_str());
        }
        return;
    }
    if (s.signin) {
        build_signin();
        return;
    }
    const int list = current_list();
    if (list < 0) {
        build_account();
        return;
    }
    auto& l = s.lists[list];
    if (l.loading && l.items.empty()) {
        build_message(nullptr, "", "", true);
        return;
    }
    if (!l.error.empty() && l.items.empty()) {
        std::string detail = l.error + "\nR to try again";
        if (net::looks_offline(l.error) && list != kDownloads) {
            detail += "\nNo internet? Your downloads play offline: 3 > Downloads";
        }
        build_message(view::ICON_WARNING, "Couldn't load", detail.c_str());
        return;
    }
    if (list == kDownloads && l.loaded && l.items.empty()) {
        build_message(view::ICON_DOWNLOAD, "No downloads yet",
                      "Highlight a video in any list and press D. Downloads play without internet.");
        return;
    }
    if (l.needs_signin && list == kHome) {
        build_message(view::ICON_MAGNIFYING_GLASS, "No sign-in needed",
                      "Search for videos and watch right away without signing in. Press S to search.");
        return;
    }
    if (l.expired && l.items.empty()) {
        build_message(view::ICON_USER_CIRCLE, "Sign-in expired",
                      "YouTube stopped accepting this sign-in. Sign in again on the Account tab (3).");
        return;
    }
    if (l.needs_signin) {
        build_message(view::ICON_USER_CIRCLE, "Your subscriptions",
                      "Sign in on the Account tab (3) to see them. S searches without signing in.");
        return;
    }
    if (l.loaded && l.items.empty()) {
        build_message(view::ICON_MAGNIFYING_GLASS, list == kSearch ? "No results" : "Nothing here yet",
                      list == kSearch ? "Try other words." : "");
        return;
    }
    if (!l.loaded) {
        build_message(view::ICON_MAGNIFYING_GLASS, "Search YouTube", "Press S and type.");
        return;
    }
    build_list(list);
}

void BrowseScreen::build_list(int list) {
    auto& l = S().lists[list];
    shown_list_ = list;
    auto* scroller = lv_obj_create(body_);
    style_plain(scroller);
    lv_obj_set_size(scroller, kW, kBodyH);
    lv_obj_add_flag(scroller, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(scroller, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_dir(scroller, LV_DIR_VER);

    auto& yt = net::YouTube::instance();
    int y = 0;
    if (list == kHome && l.popular && (!yt.signed_in() || l.expired)) {
        // Users took the old "sign in" screen to mean sign-in was required.
        auto* note = make_label(scroller, f_small_, l.expired ? kRed : kText,
                                l.expired ? "Sign-in expired: sign in again on the Account tab (3)"
                                          : "Search for videos and watch right away without signing in");
        lv_obj_set_pos(note, 8, 2);
        lv_obj_set_width(note, kW - 16);
        lv_label_set_long_mode(note, LV_LABEL_LONG_DOT);
        auto* sub = make_label(scroller, f_small_, kMuted, "Press S to search  \xC2\xB7  Popular near you below");
        lv_obj_set_pos(sub, 8, 15);
        lv_obj_set_width(sub, kW - 16);
        lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
        y = kNoteH;
    }
    for (const auto& v : l.items) {
        Row row;
        row.vid = v.id;
        auto* r = lv_obj_create(scroller);
        style_plain(r);
        lv_obj_set_size(r, kW - 4, kRowH);
        lv_obj_set_pos(r, 2, y);
        lv_obj_set_style_radius(r, 8, 0);
        style_selectable(r);
        set_selected(r, false);
        row.obj = r;

        auto* thumb = lv_image_create(r);
        lv_obj_set_pos(thumb, 4, 3);
        lv_obj_set_size(thumb, kThumbW, kThumbH);
        lv_obj_set_style_radius(thumb, 4, 0);
        lv_obj_set_style_bg_color(thumb, lv_color_hex(kPlaceholder), 0);
        lv_obj_set_style_bg_opa(thumb, LV_OPA_COVER, 0);
        if (const auto* dsc = yt.thumbnail(v.id)) {
            lv_image_set_src(thumb, dsc);
            lv_obj_set_style_bg_opa(thumb, LV_OPA_TRANSP, 0);
        }
        row.thumb = thumb;

        std::string badge = v.live ? "LIVE" : format_duration(v.duration);
        if (!badge.empty()) {
            auto* b = make_label(r, f_small_, 0xffffff, badge.c_str());
            lv_obj_set_style_bg_color(b, lv_color_hex(v.live ? 0xcc0000 : 0x000000), 0);
            lv_obj_set_style_bg_opa(b, v.live ? LV_OPA_COVER : LV_OPA_80, 0);
            lv_obj_set_style_radius(b, 2, 0);
            lv_obj_set_style_pad_hor(b, 2, 0);
            lv_obj_align_to(b, thumb, LV_ALIGN_BOTTOM_RIGHT, -1, -1);
        }

        auto* title = make_label(r, f_title_, kText, v.title.c_str());
        lv_obj_set_pos(title, 74, 1);
        lv_obj_set_size(title, kW - 4 - 74 - 4, 29);
        lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_line_space(title, -2, 0);

        std::string meta = v.channel;
        uint32_t meta_color = kMuted;
        if (list == kDownloads) {
            meta = download_meta(v, meta_color);
        } else {
            const std::string views = format_views(v.views);
            if (!views.empty()) meta += (meta.empty() ? "" : " \xC2\xB7 ") + views;
        }
        auto* channel = make_label(r, f_small_, meta_color, meta.c_str());
        row.meta = channel;
        lv_obj_set_pos(channel, 74, 29);
        lv_obj_set_height(channel, 13);
        lv_obj_set_width(channel, kW - 4 - 74 - 4);
        lv_label_set_long_mode(channel, LV_LABEL_LONG_DOT);

        rows_.push_back(row);
        y += kRowH;
    }
    l.selected = std::clamp(l.selected, 0, static_cast<int>(rows_.size()) - 1);
    select_row(l.selected, true);
}

void BrowseScreen::select_row(int index, bool scroll) {
    if (rows_.empty() || shown_list_ < 0) return;
    auto& l = S().lists[shown_list_];
    if (l.selected >= 0 && l.selected < static_cast<int>(rows_.size())) {
        set_selected(rows_[l.selected].obj, false);
    }
    l.selected = std::clamp(index, 0, static_cast<int>(rows_.size()) - 1);
    auto* row = rows_[l.selected].obj;
    set_selected(row, true);
    if (scroll && l.selected == 0) {
        lv_obj_scroll_to_y(lv_obj_get_parent(row), 0, LV_ANIM_OFF);  // keep the note above row 0 in view
    } else if (scroll) {
        lv_obj_scroll_to_view(row, LV_ANIM_OFF);
    }
    if (shown_list_ == kDownloads) update_hint();  // it depends on the row
}

void BrowseScreen::thumbnail_ready(const std::string& vid) {
    auto& yt = net::YouTube::instance();
    for (auto& row : rows_) {
        if (row.vid != vid) continue;
        if (const auto* dsc = yt.thumbnail(vid)) {
            lv_image_set_src(row.thumb, dsc);
            lv_obj_set_style_bg_opa(row.thumb, LV_OPA_TRANSP, 0);
        }
    }
}

void BrowseScreen::thumbnail_dropped(const std::string& vid) {
    for (auto& row : rows_) {
        if (row.vid != vid) continue;
        lv_image_set_src(row.thumb, nullptr);
        lv_obj_set_style_bg_opa(row.thumb, LV_OPA_COVER, 0);
    }
}

void BrowseScreen::download_changed(const std::string& vid, bool structural) {
    auto& s = S();
    if (structural) {
        // The Account menu shows the count and progress; the list its rows.
        if (s.tab == 2 && !s.picker.open && !s.signin && !s.typing) rebuild_body();
        update_hint();
        return;
    }
    if (shown_list_ == kDownloads) {
        for (auto& row : rows_) {
            if (row.vid != vid || !row.meta) continue;
            for (const auto& v : s.lists[kDownloads].items) {
                if (v.id != vid) continue;
                uint32_t color = kMuted;
                const std::string meta = download_meta(v, color);
                if (view::set_label_text_if_changed(row.meta, meta.c_str())) {
                    lv_obj_set_style_text_color(row.meta, lv_color_hex(color), 0);
                }
            }
        }
    } else if (s.tab == 2 && current_list() < 0 && !s.picker.open && !s.signin) {
        rebuild_body();  // "Downloads  34%" in the menu
    }
}

void BrowseScreen::build_picker() {
    auto& p = S().picker;
    std::string head = (p.downloaded ? "Already downloaded: " : "Download: ") + p.video.title;
    auto* t = make_label(body_, f_title_, kText, head.c_str());
    lv_obj_set_pos(t, 10, 2);
    lv_obj_set_size(t, kW - 20, 16);  // one line: the options start right below
    lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
    if (p.loading) {
        auto* box = lv_obj_create(body_);
        style_plain(box);
        lv_obj_set_size(box, kW, kBodyH - 20);
        lv_obj_set_pos(box, 0, 20);
        lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_row(box, 6, 0);
        auto* sp = lv_spinner_create(box);
        lv_obj_set_size(sp, 24, 24);
        lv_obj_set_style_arc_width(sp, 3, LV_PART_MAIN);
        lv_obj_set_style_arc_width(sp, 3, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(sp, lv_color_hex(0x303030), LV_PART_MAIN);
        lv_obj_set_style_arc_color(sp, lv_color_hex(kRed), LV_PART_INDICATOR);
        make_label(box, f_small_, kMuted, "Checking which qualities this video has");
        return;
    }
    if (!p.error.empty()) {
        std::string detail = p.error;
        if (net::looks_offline(p.error)) detail += "\nNo internet? Your downloads play offline: 3 > Downloads";
        auto* d = make_label(body_, f_small_, kMuted, detail.c_str());
        lv_obj_set_pos(d, 10, 26);
        lv_obj_set_width(d, kW - 20);
        lv_label_set_long_mode(d, LV_LABEL_LONG_WRAP);
        return;
    }
    constexpr int kOptionW = (kW - 4) / 2;
    constexpr int kOptionH = 18;
    for (std::size_t i = 0; i < p.options.size(); ++i) {
        const auto& [height, bytes] = p.options[i];
        const int at = static_cast<int>(i);
        auto* r = lv_obj_create(body_);
        style_plain(r);
        lv_obj_set_size(r, kOptionW, kOptionH);
        lv_obj_set_pos(r, 2 + at / kPickerRows * kOptionW, 20 + at % kPickerRows * kOptionH);
        lv_obj_set_style_radius(r, 5, 0);
        style_selectable(r);
        set_selected(r, at == p.selected);
        const std::string key = std::to_string(i + 1);
        auto* k = make_label(r, f_small_, kMuted, key.c_str());
        lv_obj_align(k, LV_ALIGN_LEFT_MID, 12, 0);
        auto* q = make_label(r, f_title_, kText, quality_name(height).c_str());
        lv_obj_align(q, LV_ALIGN_LEFT_MID, 28, 0);
        const std::string size = bytes > 0 ? "about " + format_size(bytes) : "";
        auto* z = make_label(r, f_small_, kMuted, size.c_str());
        lv_obj_align(z, LV_ALIGN_LEFT_MID, 72, 0);
        menu_rows_.push_back(r);
    }
    picker_note_ = make_label(body_, f_small_, kText, picker_note(p.options[static_cast<std::size_t>(p.selected)].first));
    lv_obj_set_pos(picker_note_, 10, kBodyH - 28);
    lv_obj_set_width(picker_note_, kW - 20);
    lv_label_set_long_mode(picker_note_, LV_LABEL_LONG_WRAP);
}

void BrowseScreen::build_account() {
    auto& s = S();
    auto& yt = net::YouTube::instance();

    // Profile card.
    auto* card = lv_obj_create(body_);
    style_plain(card);
    lv_obj_set_size(card, kW, kCardH);
    lv_obj_set_pos(card, 0, 0);
    auto* avatar = lv_image_create(card);
    lv_obj_set_size(avatar, 32, 32);
    lv_obj_set_pos(avatar, 10, 2);
    if (yt.signed_in() && yt.avatar()) {
        lv_image_set_src(avatar, yt.avatar());
    } else {
        lv_obj_set_style_radius(avatar, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(avatar, lv_color_hex(yt.signed_in() ? 0x5a3fbf : kChip), 0);
        lv_obj_set_style_bg_opa(avatar, LV_OPA_COVER, 0);
        auto* glyph = make_label(avatar, font("Phosphor-Fill.ttf", 20, &lv_font_montserrat_20), kMuted,
                                 view::ICON_USER_CIRCLE);
        lv_obj_center(glyph);
    }
    std::string name, sub;
    if (!yt.signed_in()) {
        name = "Not signed in";
        sub = "Search works without an account";
    } else if (s.account_loading && !s.account_loaded) {
        name = "Signed in";
        sub = "Loading your account...";
    } else if (s.expired) {
        name = "Sign-in expired";
        sub = "YouTube no longer accepts these cookies";
    } else {
        name = s.name.empty() ? "Signed in" : s.name;
        sub = !s.handle.empty() ? s.handle : s.account_error;
    }
    auto* n = make_label(card, f_big_, kText, name.c_str());
    lv_obj_set_pos(n, 52, 2);
    lv_obj_set_width(n, kW - 60);
    lv_label_set_long_mode(n, LV_LABEL_LONG_DOT);
    auto* h = make_label(card, f_small_, kMuted, sub.c_str());
    lv_obj_set_pos(h, 52, 20);
    lv_obj_set_width(h, kW - 60);
    lv_label_set_long_mode(h, LV_LABEL_LONG_DOT);

    // Menu.
    const auto actions = menu_actions();
    s.menu_selected = std::clamp(s.menu_selected, 0, static_cast<int>(actions.size()) - 1);
    int y = kCardH;
    for (std::size_t i = 0; i < actions.size(); ++i) {
        const auto a = actions[i];
        const char* icon = view::ICON_ARROW_CLOCKWISE;
        std::string label;
        uint32_t color = kText;
        switch (a) {
            case MenuAction::Feed0:
            case MenuAction::Feed1:
            case MenuAction::Feed2: {
                const auto& f = kAccountFeeds[static_cast<int>(a)];
                icon = f.icon;
                label = f.label;
                break;
            }
            case MenuAction::SignIn:
                icon = view::ICON_USER_CIRCLE;
                label = s.expired ? "Sign in again with your phone or computer" : "Sign in with your phone or computer";
                color = kLink;
                break;
            case MenuAction::SignOut:
                icon = view::ICON_SIGN_OUT;
                label = "Sign out";
                break;
            case MenuAction::Engine:
                icon = view::ICON_ARROW_CLOCKWISE;
                label = "Install the YouTube engine";
                break;
            case MenuAction::Downloads: {
                icon = view::ICON_DOWNLOAD;
                label = "Downloads";
                const auto& dl = s.lists[kDownloads];
                int pct = -1;
                const int active = active_downloads(pct);
                if (active > 0 && pct >= 0) {
                    label += "  \xC2\xB7  downloading " + std::to_string(pct) + "%";
                } else if (active > 0) {
                    label += "  \xC2\xB7  waiting";
                } else if (dl.loaded && !dl.items.empty()) {
                    label += "  (" + std::to_string(dl.items.size()) + ")";
                }
                break;
            }
        }
        auto* r = lv_obj_create(body_);
        style_plain(r);
        lv_obj_set_size(r, kW - 4, kMenuRowH);
        lv_obj_set_pos(r, 2, y);
        lv_obj_set_style_radius(r, 6, 0);
        style_selectable(r);
        set_selected(r, static_cast<int>(i) == s.menu_selected);
        auto* ic = make_label(r, f_icon_, kText, icon);
        lv_obj_align(ic, LV_ALIGN_LEFT_MID, 16, 0);
        auto* t = make_label(r, f_title_, color, label.c_str());
        lv_obj_align(t, LV_ALIGN_LEFT_MID, 38, 0);
        menu_rows_.push_back(r);
        y += kMenuRowH;
    }
}

void BrowseScreen::build_signin() {
    auto& s = S();
    if (s.signin_loading || s.signin_urls.empty()) {
        build_message(nullptr, "", "", true);
        return;
    }
    const std::string& url = s.signin_urls.front();
    auto* qr = lv_qrcode_create(body_);
    lv_qrcode_set_size(qr, 100);
    lv_qrcode_set_dark_color(qr, lv_color_hex(0x000000));
    lv_qrcode_set_light_color(qr, lv_color_hex(0xffffff));
    lv_qrcode_update(qr, url.data(), static_cast<uint32_t>(url.size()));
    lv_obj_set_style_border_color(qr, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_border_width(qr, 4, 0);
    lv_obj_set_pos(qr, 10, 6);

    auto* t = make_label(body_, f_big_, kText, "Sign in");
    lv_obj_set_pos(t, 124, 4);
    std::string text = "Scan or open (same network or Tailscale):";
    for (const auto& u : s.signin_urls) text += "\n" + u;
    text += "\nthen send your YouTube cookies.txt";
    auto* d = make_label(body_, f_small_, kMuted, text.c_str());
    lv_obj_set_pos(d, 124, 24);
    lv_obj_set_width(d, kW - 130);
    lv_label_set_long_mode(d, LV_LABEL_LONG_WRAP);
}

// ---- keys -------------------------------------------------------------------

namespace {

constexpr uint32_t kHoldMs = 1000;

std::string alt_logo_path() {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    const std::string base = xdg && *xdg ? xdg : std::string(home ? home : "/tmp") + "/.config";
    return base + "/zerotube/alt-logo";
}

bool alt_logo() {
    std::error_code ec;
    return std::filesystem::exists(alt_logo_path(), ec);
}

void set_alt_logo(bool on) {
    std::error_code ec;
    const std::string path = alt_logo_path();
    if (on) {
        std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
        if (FILE* f = std::fopen(path.c_str(), "w")) std::fclose(f);
    } else {
        std::filesystem::remove(path, ec);
    }
}

// Only while the app is still on its first load since launch.
bool first_loading() {
    auto& s = S();
    if (s.typing || s.picker.open || s.signin) return false;
    for (int i = 0; i < kListCount; ++i) {
        if (i != kDownloads && s.lists[i].loaded) return false;
    }
    return true;
}

}  // namespace

bool BrowseScreen::logo_alt_ = alt_logo();

const char* BrowseScreen::logo_name() {
    if (!logo_alt_) return APP_LAUNCHER_NAME;
    return std::string(APP_LAUNCHER_NAME) == "YouTube" ? "ZeroTube" : "YouTube";
}

void BrowseScreen::hold_listener(uint32_t key, bool down, void*) {
    auto& s = S();
    if (key != 'y' && key != 'Y') return;
    if (!down) {
        if (s.hold_timer) {
            lv_timer_delete(s.hold_timer);
            s.hold_timer = nullptr;
        }
        return;
    }
    if (s.hold_timer || !first_loading()) return;
    s.hold_timer = lv_timer_create(
        [](lv_timer_t* t) {
            auto& s = S();
            s.hold_timer = nullptr;
            lv_timer_delete(t);
            if (!first_loading() || !s.live) return;
            logo_alt_ = !logo_alt_;
            set_alt_logo(logo_alt_);
            view::set_label_text_if_changed(s.live->logo_word_, logo_name());
        },
        kHoldMs, nullptr);
}

bool BrowseScreen::key_handler(uint32_t key, void* user_data) {
    return static_cast<BrowseScreen*>(user_data)->on_key(key);
}

void BrowseScreen::start_search() {
    auto& s = S();
    s.typing = true;
    s.draft = s.in_search ? s.query : "";
    platform::set_text_input_mode(true);
    refresh();
}

void BrowseScreen::submit_search() {
    auto& s = S();
    s.typing = false;
    platform::set_text_input_mode(false);
    if (s.draft.empty()) {
        refresh();
        return;
    }
    s.query = s.draft;
    s.in_search = true;
    s.lists[kSearch].items.clear();
    s.lists[kSearch].loaded = false;
    load_list(kSearch, s.query);
}

bool BrowseScreen::on_search_key(uint32_t key) {
    auto& s = S();
    if (key == LV_KEY_ESC) {
        s.typing = false;
        platform::set_text_input_mode(false);
        refresh();
        return true;
    }
    if (key == LV_KEY_ENTER || key == '\r' || key == '\n') {
        submit_search();
        return true;
    }
    if (key == LV_KEY_BACKSPACE || key == LV_KEY_DEL) {
        // Drop one UTF-8 character.
        while (!s.draft.empty()) {
            const unsigned char c = static_cast<unsigned char>(s.draft.back());
            s.draft.pop_back();
            if ((c & 0xC0) != 0x80) break;
        }
        set_query_text();
        return true;
    }
    if (key >= 32 && key < 127 && s.draft.size() < 80) {
        s.draft.push_back(static_cast<char>(key));
        set_query_text();
        return true;
    }
    return true;  // everything else is swallowed while typing
}

bool BrowseScreen::on_account_key(uint32_t key) {
    auto& s = S();
    auto& yt = net::YouTube::instance();
    const auto actions = menu_actions();
    switch (key) {
        case LV_KEY_UP:
            if (s.menu_selected > 0) {
                --s.menu_selected;
                rebuild_body();
            }
            return true;
        case LV_KEY_DOWN:
            if (s.menu_selected + 1 < static_cast<int>(actions.size())) {
                ++s.menu_selected;
                rebuild_body();
            }
            return true;
        case 'u':
        case 'U':
            if (!yt.engine_busy()) {
                yt.setup_engine();
                s.engine_step = "Updating yt-dlp";
                refresh();
            }
            return true;
        case LV_KEY_ENTER: {
            if (actions.empty()) return true;
            const auto a = actions[static_cast<std::size_t>(s.menu_selected)];
            switch (a) {
                case MenuAction::Feed0:
                case MenuAction::Feed1:
                case MenuAction::Feed2: {
                    const int f = static_cast<int>(a);
                    if (s.account_feed != f) reset_list(kAccountList);
                    s.account_feed = f;
                    load_list(kAccountList, kAccountFeeds[f].feed);
                    return true;
                }
                case MenuAction::SignIn:
                    s.signin = true;
                    s.signin_loading = true;
                    yt.request({{"cmd", "signin_start"}}, s.owner, [](const net::YouTube::Json& reply) {
                        auto& s = S();
                        s.signin_loading = false;
                        s.signin_urls.clear();
                        if (!s.signin) {  // Esc came first: do not leave the page open
                            net::YouTube::instance().request({{"cmd", "signin_stop"}}, s.owner, nullptr);
                            return;
                        }
                        if (reply.contains("urls")) {
                            for (const auto& u : reply["urls"]) s.signin_urls.push_back(u.get<std::string>());
                        }
                        if (s.signin_urls.empty()) {
                            s.signin = false;
                            flash("Can't sign in: " + reply.value("error", std::string("no network")));
                        }
                        notify();
                    });
                    refresh();
                    return true;
                case MenuAction::SignOut:
                    yt.request({{"cmd", "signout"}}, s.owner, [](const net::YouTube::Json& reply) {
                        if (!reply.value("ok", false)) {
                            flash("Couldn't sign out: " + reply.value("error", std::string("?")));
                            return;
                        }
                        net::YouTube::instance().set_signed_in(false);
                        net::YouTube::instance().load_avatar("");
                        S().last_signed_in = false;
                        reset_account();
                        notify();
                    });
                    return true;
                case MenuAction::Downloads:
                    s.in_downloads = true;
                    s.confirm_delete.clear();
                    if (!s.lists[kDownloads].loading) load_list(kDownloads, "");  // a fresh look at the folder
                    else refresh();
                    return true;
                case MenuAction::Engine:
                    s.engine_error.clear();
                    yt.setup_engine();
                    refresh();
                    return true;
            }
            return true;
        }
        default:
            return false;
    }
}

bool BrowseScreen::on_key(uint32_t key) {
    auto& s = S();
    auto& yt = net::YouTube::instance();
    if (s.typing) return on_search_key(key);
    if ((key == 'n' || key == 'N') && on_reminder_key()) return true;
    if (s.picker.open) return on_picker_key(key);

    if (s.signin) {
        if (key == LV_KEY_ESC) {
            s.signin = false;
            yt.request({{"cmd", "signin_stop"}}, s.owner, nullptr);
            refresh();
        }
        return true;
    }

    switch (key) {
        case '1':
        case '2':
        case '3':
            s.in_search = false;
            s.tab = static_cast<int>(key - '1');
            ensure_loaded();
            refresh();
            return true;
        case LV_KEY_LEFT:
        case LV_KEY_RIGHT:
            if (s.in_search) {
                s.in_search = false;
            } else {
                s.tab = (s.tab + (key == LV_KEY_RIGHT ? 1 : 2)) % 3;
            }
            ensure_loaded();
            refresh();
            return true;
        case 's':
        case 'S':
        case '/':
            start_search();
            return true;
        default:
            break;
    }

    if (!yt.engine_installed() && s.tab != 2) {
        if (key == LV_KEY_ENTER && !yt.engine_busy() && yt.ready()) {
            s.engine_error.clear();
            yt.setup_engine();
            refresh();
        }
        return key == LV_KEY_ENTER;
    }

    const int list = current_list();
    if (list < 0) return on_account_key(key);
    if (list == kDownloads) return on_downloads_key(key);

    auto& l = s.lists[list];
    switch (key) {
        case LV_KEY_UP:
            select_row(l.selected - 1, true);
            return true;
        case LV_KEY_DOWN:
            select_row(l.selected + 1, true);
            return true;
        case LV_KEY_ENTER:
            open_selected();
            return true;
        case 'd':
        case 'D':
            if (l.selected >= 0 && l.selected < static_cast<int>(l.items.size())) {
                open_picker(l.items[static_cast<std::size_t>(l.selected)]);
            }
            return true;
        case 'r':
        case 'R':
            if (!l.loading) {
                if (list == kSearch) load_list(kSearch, s.query);
                else load_list(list, feed_for_list(list));
            }
            return true;
        case LV_KEY_ESC:
            if (s.in_search) {
                s.in_search = false;
                refresh();
                return true;
            }
            if (list == kAccountList) {
                s.account_feed = -1;
                refresh();
                return true;
            }
            return false;
        default:
            return false;
    }
}

bool BrowseScreen::on_picker_key(uint32_t key) {
    auto& p = S().picker;
    if (key == LV_KEY_ESC) {
        p.open = false;
        refresh();
        return true;
    }
    if (p.loading) return true;
    if (!p.error.empty()) {
        if (key == 'r' || key == 'R') open_picker(p.video);
        return true;
    }
    const int n = static_cast<int>(p.options.size());
    int choose = -1;
    const int step = key == LV_KEY_UP ? -1 : key == LV_KEY_DOWN ? 1 : key == LV_KEY_LEFT ? -kPickerRows
                     : key == LV_KEY_RIGHT ? kPickerRows : 0;
    if (step != 0) {
        const int next = std::clamp(p.selected + step, 0, n - 1);
        const bool sideways = std::abs(step) > 1;
        // Left and right change the column or do nothing.
        if (next != p.selected && !menu_rows_.empty() &&
            !(sideways && next / kPickerRows == p.selected / kPickerRows)) {
            set_selected(menu_rows_[static_cast<std::size_t>(p.selected)], false);
            set_selected(menu_rows_[static_cast<std::size_t>(next)], true);
            p.selected = next;
            view::set_label_text_if_changed(picker_note_, picker_note(p.options[static_cast<std::size_t>(next)].first));
        }
        return true;
    }
    if (key == LV_KEY_ENTER) choose = p.selected;
    if (key >= '1' && key < static_cast<uint32_t>('1' + n)) choose = static_cast<int>(key - '1');
    if (choose >= 0 && choose < n) {
        start_download(p.video, p.options[static_cast<std::size_t>(choose)].first);
        p.open = false;
        refresh();
    }
    return true;  // the picker keeps every key while open
}

bool BrowseScreen::on_downloads_key(uint32_t key) {
    auto& s = S();
    auto& l = s.lists[kDownloads];
    const bool has_row = l.selected >= 0 && l.selected < static_cast<int>(l.items.size());
    const std::string pending_delete = s.confirm_delete;
    s.confirm_delete.clear();  // any other key cancels a half-done delete
    if (!pending_delete.empty() && key != platform::kKeyCtrlDelete) update_hint();
    switch (key) {
        case LV_KEY_UP:
            select_row(l.selected - 1, true);
            return true;
        case LV_KEY_DOWN:
            select_row(l.selected + 1, true);
            return true;
        case LV_KEY_ENTER: {
            if (!has_row) return true;
            const auto& v = l.items[static_cast<std::size_t>(l.selected)];
            if (v.state == "done") open_selected();
            else if (v.state == "failed" || v.state == "stopped") start_download(v, v.height);
            else flash(selected_plays(l) ? "Still downloading. It plays once it is done." : "Still downloading.");
            return true;
        }
        case 'd':
        case 'D':
            if (has_row) {
                const auto& v = l.items[static_cast<std::size_t>(l.selected)];
                if (v.state == "failed" || v.state == "stopped") start_download(v, v.height);
            }
            return true;
        case platform::kKeyCtrlDelete: {
            if (!has_row) return true;
            const net::Video v = l.items[static_cast<std::size_t>(l.selected)];
            if (pending_delete != v.id) {
                s.confirm_delete = v.id;
                update_hint();
                return true;
            }
            s.deleting.insert(v.id);
            net::YouTube::instance().request({{"cmd", "dl_delete"}, {"vid", v.id}}, s.owner,
                                             [vid = v.id](const net::YouTube::Json& reply) {
                S().deleting.erase(vid);
                if (reply.value("ok", false)) return;
                flash("Couldn't delete: " + reply.value("error", std::string("?")));
                load_list(kDownloads, "");  // it is still there
            });
            l.items.erase(l.items.begin() + l.selected);
            l.selected = std::max(0, std::min(l.selected, static_cast<int>(l.items.size()) - 1));
            flash("Deleted: " + v.title);
            rebuild_body();
            return true;
        }
        case 'r':
        case 'R':
            if (!l.loading) load_list(kDownloads, "");
            return true;
        case LV_KEY_ESC:
            s.in_downloads = false;
            refresh();
            return true;
        default:
            return false;
    }
}

void BrowseScreen::open_selected() {
    if (shown_list_ < 0) return;
    auto& l = S().lists[shown_list_];
    if (l.selected < 0 || l.selected >= static_cast<int>(l.items.size())) return;
    const auto& v = l.items[static_cast<std::size_t>(l.selected)];
    view_model().play({v.id, v.title, v.channel, v.duration, shown_list_ == kDownloads ? v.path : ""});
}

}  // namespace screen
