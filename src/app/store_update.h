// SPDX-License-Identifier: MIT

#pragma once

#include "lvgl.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace app {

/// Reminds the user when the CardputerZero store has a newer version of this app; the store itself
/// does the updating. It asks at most once a day, reads one public page (the store's list of files
/// for this package) and sends nothing about the user or the device. The answer is kept in a small
/// file, so a reminder needs no internet, and comes at most once a day too.
class StoreUpdate {
public:
    struct Options {
        std::string name;        // "ZeroTube"
        std::string package;     // its Debian package: "zerotube"
        std::string version;     // the running one: "0.1.9"
        std::string state_path;  // where to keep what was found, and when
        /// Shows the reminder. False when this is not the moment: it is asked again a second later.
        std::function<bool(const std::string& text)> show;
    };

    explicit StoreUpdate(Options options);
    ~StoreUpdate();
    StoreUpdate(const StoreUpdate&) = delete;
    StoreUpdate& operator=(const StoreUpdate&) = delete;

    /// Begins a few seconds from now, when the app has finished starting. UI thread.
    void start();

    // The parts that need no internet, for tests.
    static std::string newest(const std::string& answer, const std::string& package);
    static bool newer(const std::string& version, const std::string& than);

private:
    struct Look;

    static void tick_cb(lv_timer_t* timer);
    bool tick();  // false: done for this run
    void look();
    void load();
    void save() const;

    Options options_;
    std::string known_;     // the version in the store, when it is newer than the running one
    int64_t looked_at_{0};  // unix seconds
    int64_t told_at_{0};
    std::shared_ptr<Look> look_;
    lv_timer_t* timer_{nullptr};
    bool begun_{false};
};

} // namespace app
