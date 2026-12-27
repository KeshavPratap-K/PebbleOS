/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <pebble/apps/system/launcher/default/launcher.h>

//! App menu showing one large colored card per app, as firmware 3.x did. It replaces the list
//! while the classic interface is selected in Settings.

// Geometry, also used by the compositor to fold the card

//! Horizontal position and size of the card
#define LAUNCHER_CARD_X      16
#define LAUNCHER_CARD_WIDTH  168
#define LAUNCHER_CARD_HEIGHT 180
//! Width of the card's white frame
#define LAUNCHER_CARD_FRAME 4
//! Vertical positions: the card makes room for the name of the next item below, or of the
//! previous one above
#define LAUNCHER_CARD_Y_UP   12
#define LAUNCHER_CARD_Y_DOWN 36
//! Height of the strip with the neighbor's name
#define LAUNCHER_CARD_STRIP_HEIGHT 28

#define LAUNCHER_CARDS_BG_COLOR GColorLightGray

//! Push the card menu window onto the app's window stack.
//! @param reset_scroll Forget the last selected card, unless the menu was left just now.
void launcher_cards_window_push(bool reset_scroll);

//! Draw state of the card menu: the vertical range and the color of the selected card.
const LauncherDrawState *launcher_cards_get_draw_state(void);
