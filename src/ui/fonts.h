// The panel's text fonts: LVGL's Montserrat with the colour emoji behind it, so any label can show both.
// Use these everywhere instead of lv_font_montserrat_NN (a label on the plain font shows a box for an emoji).
#pragma once
#include <lvgl.h>

namespace ui {

extern const lv_font_t font12, font14, font16, font18, font20, font24, font28;

// How an emoji would be drawn in text of this size (12..28). False when the character has no picture.
// `colour` is false for the few signs drawn in the text's own colour. For the simulator's checks.
bool emojiInfo(uint32_t cp, int textPx, int *w, int *h, bool *colour);

// For the simulator's checks: one sum over every emoji picture as the panel draws it (at the stored size, or
// scaled small), to hold against EMOJI_ART_SUM and EMOJI_SMALL_SUM in emoji_data.h. 0 if a picture won't draw.
uint32_t emojiSumForTest(bool small);

}  // namespace ui
