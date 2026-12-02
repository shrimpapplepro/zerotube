/*
 * SPDX-License-Identifier: MIT
 */

#include "esc_exit_hint.h"

#include "theme.h"

#include <cstdio>

namespace view::widgets::esc_exit_hint {
namespace {

// APPLaunch's timings (cp0_esc_exit_policy.hpp): hint at 0.5 s, SIGTERM at 3 s.
constexpr uint32_t kShowAfterMs = 500;
constexpr uint32_t kExitAtMs = 3000;
constexpr uint32_t kTickMs = 50;

lv_obj_t* g_box = nullptr;
lv_obj_t* g_label = nullptr;
lv_obj_t* g_bar = nullptr;
lv_timer_t* g_timer = nullptr;
uint32_t g_down_at = 0;
lv_subject_t* g_dark = nullptr;
char g_text[48] = {};

// "Hold ESC to exit" with ESC in the theme's warning colour, as in Phim Tho.
void set_text(const char* prefix, const char* key, const char* suffix) {
    const auto colors = view::palette(!g_dark || lv_subject_get_int(g_dark) != 0);
    std::snprintf(g_text, sizeof g_text, "%s#%06x %s#%s", prefix,
                  static_cast<unsigned>(lv_color_to_int(colors.warning) & 0xffffffU), key, suffix);
    lv_label_set_text(g_label, g_text);
}

void apply_theme() {
    const auto colors = view::palette(!g_dark || lv_subject_get_int(g_dark) != 0);
    lv_obj_set_style_bg_color(g_box, colors.button, 0);
    lv_obj_set_style_text_color(g_label, colors.text, 0);
    lv_obj_set_style_bg_color(g_bar, colors.text_disabled, LV_PART_MAIN);
    lv_obj_set_style_bg_color(g_bar, colors.warning, LV_PART_INDICATOR);
}

void build() {
    g_box = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(g_box);
    lv_obj_set_size(g_box, 168, 30);
    lv_obj_align(g_box, LV_ALIGN_BOTTOM_MID, 0, -8);
    lv_obj_set_style_radius(g_box, 10, 0);
    lv_obj_set_style_bg_opa(g_box, LV_OPA_90, 0);
    lv_obj_set_style_shadow_width(g_box, 8, 0);
    lv_obj_set_style_shadow_opa(g_box, LV_OPA_10, 0);
    lv_obj_set_style_shadow_color(g_box, lv_color_black(), 0);
    lv_obj_remove_flag(g_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(g_box, LV_OBJ_FLAG_CLICKABLE);

    g_label = lv_label_create(g_box);
    lv_label_set_recolor(g_label, true);
    lv_obj_set_style_text_font(g_label, &lv_font_montserrat_12, 0);
    lv_obj_align(g_label, LV_ALIGN_TOP_MID, 0, 4);

    g_bar = lv_bar_create(g_box);
    lv_obj_set_size(g_bar, 148, 4);
    lv_obj_align(g_bar, LV_ALIGN_BOTTOM_MID, 0, -5);
    lv_bar_set_range(g_bar, 0, static_cast<int32_t>(kExitAtMs - kShowAfterMs));
    lv_obj_set_style_radius(g_bar, 2, LV_PART_MAIN);
    lv_obj_set_style_radius(g_bar, 2, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(g_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_anim_duration(g_bar, 0, 0);
    lv_obj_add_flag(g_box, LV_OBJ_FLAG_HIDDEN);  // tick() themes and shows it
}

void hide() {
    if (g_timer) {
        lv_timer_delete(g_timer);
        g_timer = nullptr;
    }
    if (g_box) lv_obj_add_flag(g_box, LV_OBJ_FLAG_HIDDEN);
}

void tick(lv_timer_t*) {
    const uint32_t held = lv_tick_elaps(g_down_at);
    if (held < kShowAfterMs) return;
    if (!g_box) build();
    if (lv_obj_has_flag(g_box, LV_OBJ_FLAG_HIDDEN)) {
        apply_theme();
        set_text("Hold ", "ESC", " to exit");
        lv_obj_move_foreground(g_box);
        lv_obj_remove_flag(g_box, LV_OBJ_FLAG_HIDDEN);
    }
    const uint32_t shown = held - kShowAfterMs;
    const uint32_t span = kExitAtMs - kShowAfterMs;
    lv_bar_set_value(g_bar, static_cast<int32_t>(shown > span ? span : shown), LV_ANIM_OFF);
    if (held >= kExitAtMs && shown - kTickMs < span) lv_label_set_text_static(g_label, "Closing...");
}

} // namespace

void init(lv_subject_t* dark_mode_subject) {
    g_dark = dark_mode_subject;
}

void key(bool down) {
    if (!down) {
        hide();
        return;
    }
    if (g_timer) return;  // already timing this hold
    g_down_at = lv_tick_get();
    g_timer = lv_timer_create(tick, kTickMs, nullptr);
}

} // namespace view::widgets::esc_exit_hint
