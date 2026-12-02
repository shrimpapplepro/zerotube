/*
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include "lvgl.h"

// "Hold ESC to exit": a small pill at the bottom of the screen with a
// bar that fills while Esc is held. APPLaunch ends the app itself after a 3 s
// Esc hold (SIGTERM), but it cannot draw over us, so without this the hold
// looks like nothing is happening. Short presses (back) never show it.
namespace view::widgets::esc_exit_hint {

// Colours follow the app theme (view::palette) like Phim Tho's toast.
void init(lv_subject_t* dark_mode_subject);

// Called from input on the Esc key's press (true) and release (false).
void key(bool down);

} // namespace view::widgets::esc_exit_hint
