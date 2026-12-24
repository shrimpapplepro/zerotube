/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */



#pragma once

#include <cstdint>

namespace view {

// some font constants
constexpr const char* ICON_SIGN_OUT           = "\uE42A";
constexpr const char* ICON_TEXT_BOLD          = "\uE5BE";
constexpr const char* ICON_MOON               = "\uE330";
constexpr const char* ICON_SUN                = "\uE474";
constexpr const char* ICON_SQUARE_ARROW_LEFT  = "\uE074";
constexpr const char* ICON_SQUARE_ARROW_RIGHT = "\uE076";
constexpr const char* ICON_MINUS              = "\uE32A";
constexpr const char* ICON_PLUS               = "\uE3D4";
constexpr const char* ICON_INFO               = "\uE2CE";
constexpr const char* ICON_WIFI_NONE          = "\uE4F0";
constexpr const char* ICON_WIFI_LOW           = "\uE4EC";
constexpr const char* ICON_WIFI_MEDIUM        = "\uE4EE";
constexpr const char* ICON_WIFI_HIGH          = "\uE4EA";
constexpr const char* ICON_ETHERNET           = "\uEDDE";
constexpr const char* ICON_BAT_FULL           = "\uE7C4";
constexpr const char* ICON_BAT_HIGH           = "\uE7C2";
constexpr const char* ICON_BAT_MEDIUM         = "\uE7C0";
constexpr const char* ICON_BAT_LOW            = "\uE7BE";
constexpr const char* ICON_BAT_EMPTY          = "\uE7C6";
constexpr const char* ICON_BAT_CHARGING       = "\uE0BC";

// App icons
constexpr const char* ICON_DEVICE_MOBILE      = "\uE1E0";
constexpr const char* ICON_DESKTOP            = "\uE560";
constexpr const char* ICON_LAPTOP             = "\uE586";
constexpr const char* ICON_GLOBE              = "\uE288";
constexpr const char* ICON_TERMINAL           = "\uEAE8";
constexpr const char* ICON_SERVER             = "\uE2A0";
constexpr const char* ICON_PAPER_PLANE        = "\uE398";
constexpr const char* ICON_FILE               = "\uE230";
constexpr const char* ICON_FILE_TEXT          = "\uE23A";
constexpr const char* ICON_IMAGE              = "\uE2CA";
constexpr const char* ICON_MUSIC              = "\uE33C";
constexpr const char* ICON_VIDEO              = "\uE740";
constexpr const char* ICON_FOLDER             = "\uE24A";
constexpr const char* ICON_TRAY               = "\uE4AA";
constexpr const char* ICON_CHAT_TEXT          = "\uE17A";
constexpr const char* ICON_CHECK_CIRCLE       = "\uE184";
constexpr const char* ICON_X_CIRCLE           = "\uE4F8";
constexpr const char* ICON_DOWNLOAD           = "\uE20C";
constexpr const char* ICON_PUSH_PIN           = "\uE3E2";
constexpr const char* ICON_CHECK_SQUARE       = "\uE186";
constexpr const char* ICON_SQUARE             = "\uE45E";
constexpr const char* ICON_WARNING            = "\uE4E0";
constexpr const char* ICON_BROADCAST          = "\uE0F2";
constexpr const char* ICON_ENVELOPE           = "\uE218";
constexpr const char* ICON_MAGNIFYING_GLASS   = "\uE30C";
constexpr const char* ICON_PLAY               = "\uE3D0";
constexpr const char* ICON_PAUSE              = "\uE39E";
constexpr const char* ICON_USER_CIRCLE        = "\uE4C4";
constexpr const char* ICON_SPEAKER_HIGH       = "\uE44A";
constexpr const char* ICON_SPEAKER_X          = "\uE45C";
constexpr const char* ICON_CLOCK_COUNTER      = "\uE1A0";
constexpr const char* ICON_THUMBS_UP          = "\uE48E";
constexpr const char* ICON_ARROW_CLOCKWISE    = "\uE036";
constexpr const char* ICON_FAST_FORWARD       = "\uE6A6";
constexpr const char* ICON_REWIND             = "\uE6A8";

namespace color {

// Naive UI common color tokens, flattened to solid RGB values for LVGL.
namespace light {
constexpr uint32_t kPrimary      = 0x18a058;
constexpr uint32_t kInfo         = 0x2080f0;
constexpr uint32_t kWarning      = 0xf0a020;
constexpr uint32_t kError        = 0xd03050;
constexpr uint32_t kBody         = 0xffffff;
constexpr uint32_t kCard         = 0xffffff;
constexpr uint32_t kAction       = 0xfafafc;
constexpr uint32_t kButton       = 0xf5f5f5;
constexpr uint32_t kBorder       = 0xe0e0e6;
constexpr uint32_t kTextPrimary  = 0x1f2225;
constexpr uint32_t kTextDisabled = 0xc2c2c2;
} // namespace light

namespace dark {
// YouTube's dark theme.
constexpr uint32_t kPrimary      = 0xff0033;  // YouTube red
constexpr uint32_t kInfo         = 0x3ea6ff;  // link blue
constexpr uint32_t kWarning      = 0xf2c97d;
constexpr uint32_t kError        = 0xff4e45;
constexpr uint32_t kBody         = 0x0f0f0f;
constexpr uint32_t kCard         = 0x0f0f0f;
constexpr uint32_t kAction       = 0x0f0f0f;
constexpr uint32_t kButton       = 0x272727;  // chips, selected row
constexpr uint32_t kBorder       = 0x3f3f3f;
constexpr uint32_t kTextPrimary  = 0xf1f1f1;
constexpr uint32_t kTextDisabled = 0xaaaaaa;  // secondary text (channel, views)
} // namespace dark

} // namespace color

} // namespace view
