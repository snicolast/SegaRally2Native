// PHOTO MODE (not in the original): in a race F8, the right stick's click or
// the pause's entry stand the game still, hide what is drawn over the picture
// and give a free camera; ENTER or SPACE saves photos/photo_<date>.png. app.cpp only
// calls these
#pragma once
#include "app_internal.h"

class R3DRenderer;
class VkPresenter;

namespace photo_mode {

// A race is on (the countdown included). Never in a versus or in ARCADE ORIGINAL
bool allowed();
bool on();
void enter();   // nothing when not allowed()
// The window's messages; true: taken, the game and the menus don't see it
bool window_message(UINT msg, WPARAM wp, LPARAM lp, bool menu_active);
// Once a loop, after the pads are polled: the gamepad, the free camera, the photo being saved
void update(VkPresenter& presenter, R3DRenderer& renderer, bool menu_active);
bool hides_texts();    // the game's 2D texts are left out of the picture
bool take_redraw();    // true once when that changed: compose the 2D layers again
// The notice over the picture (the keys, or the photo just saved); false: none of photo mode's
bool notice(bool pad_prompts, const wchar_t*& title, const wchar_t*& text, bool& visible);

}  // namespace photo_mode
