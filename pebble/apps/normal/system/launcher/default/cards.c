/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <pebble/apps/system/launcher/default/cards.h>

#ifdef CONFIG_CLASSIC_UI

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include <pbl/kernel/assert.h>
#include <pbl/kernel/compiler.h>
#include <pbl/kernel/time.h>
#include <pbl/util/math.h>
#include <pbl/util/math_fixed.h>
#include <pbl/util/size.h>

#include <pebble/applib/app_malloc.h>
#include <pebble/applib/battery_state_service.h>
#include <pebble/applib/connection_service.h>
#include <pebble/applib/graphics/fonts.h>
#include <pebble/applib/pbl_std/pbl_std.h>
#include <pebble/apps/system/launcher/launcher.h>
#include <pebble/apps/system_app_ids.h>
#include <pebble/core/pebble_tasks.h>
#include <pebble/graphics/animation/animation.h>
#include <pebble/graphics/animation/gdraw_command_transforms.h>
#include <pebble/graphics/draw/graphics.h>
#include <pebble/graphics/draw/raw_image.h>
#include <pebble/graphics/text/text.h>
#include <pebble/graphics/ui/window.h>
#include <pebble/process_management/app_manager.h>
#include <pebble/process_management/process_manager.h>
#include <pebble/process_state/app_state/app_state.h>
#include <pebble/services/clock.h>
#include <pebble/shell/normal/watchface.h>
#include <pebble/syscalls.h>
#include <pebble/ui/app_window_stack.h>
#include <pebble/ui/kino/reel.h>
#include <resource/resource_ids.auto.h>

#define CARD_ICON_SIZE        104
#define CARD_APP_ICON_SCALE   3
#define CARD_APP_ICON_MAX_LEN (8 * 1024)

#define SCROLL_REPEAT_INTERVAL_MS 200

//! Vertical offset of the outgoing card for each frame of a scroll, away from the new item
static const int16_t s_scroll_out[] = {0, 3, 42};
//! Offsets of the incoming card, of the name strip and of the half dot for each frame after that
static const struct {
  int16_t card;
  int8_t strip;
  int8_t dot;
} s_scroll_in[] = {{168, 7, 4}, {117, 3, 0}, {-10, 0, 0}, {-3, 0, 0}, {0, 0, 0}};

#define NUM_SCROLL_STEPS (PBL_ARRAY_SIZE(s_scroll_out) + PBL_ARRAY_SIZE(s_scroll_in))

//! Row widths of the half dot, from the edge of the screen inwards
static const uint8_t s_dot_widths[] = {15, 15, 13, 11, 9, 5};

typedef struct CardStyle {
  AppInstallId app_id;
  uint32_t icon_id;
  int16_t icon_y;
  uint8_t icon_size;
  GColor8 text_color;
} CardStyle;

static const CardStyle s_card_styles[] = {
  {APP_ID_SETTINGS, RESOURCE_ID_SETTINGS_LARGE, 48, 70, {GColorBlackARGB8}},
  {APP_ID_MUSIC, RESOURCE_ID_AUDIO_CASSETTE_LARGE, 44, CARD_ICON_SIZE, {GColorBlackARGB8}},
  {APP_ID_NOTIFICATIONS,
   RESOURCE_ID_NOTIFICATION_GENERIC_LARGE,
   46,
   CARD_ICON_SIZE,
   {GColorBlackARGB8}},
  {APP_ID_ALARMS, RESOURCE_ID_ALARM_CLOCK_LARGE_STATIC, 40, CARD_ICON_SIZE, {GColorBlackARGB8}},
  {APP_ID_HEALTH_APP, RESOURCE_ID_HEART_LARGE, 44, CARD_ICON_SIZE, {GColorBlackARGB8}},
  {APP_ID_WORKOUT, RESOURCE_ID_ACTIVITY_LARGE, 44, CARD_ICON_SIZE, {GColorBlackARGB8}},
  {APP_ID_WEATHER, RESOURCE_ID_PARTLY_CLOUDY_LARGE, 44, CARD_ICON_SIZE, {GColorBlackARGB8}},
  {APP_ID_SEND_TEXT, RESOURCE_ID_GENERIC_SMS_LARGE, 44, CARD_ICON_SIZE, {GColorBlackARGB8}},
  {APP_ID_REMINDERS, RESOURCE_ID_GENERIC_REMINDER_LARGE, 44, CARD_ICON_SIZE, {GColorBlackARGB8}},
  {APP_ID_TIMELINE_FULL, RESOURCE_ID_DAY_SEPARATOR_LARGE, 44, CARD_ICON_SIZE, {GColorWhiteARGB8}},
};

//! Icon of an app, ready to be drawn. Exactly one of the pointers is set once loaded.
typedef struct CardIcon {
  AppInstallId app_id;
  KinoReel *reel;
  GDrawCommandImage *image;
} CardIcon;

typedef struct LauncherCardsData {
  Window window;
  AppMenuDataSource data_source;

  uint16_t index;
  bool card_down; //!< Whether the card is in its lower position

  Animation *scroll_animation;
  uint8_t scroll_step;
  bool scroll_forward;
  uint16_t scroll_from_index;
  bool scroll_from_card_down;

  //! The current card's icon and the previous one's
  CardIcon icons[2];
  //! The icon of the Settings card that tells whether the phone is connected
  KinoReel *connection_icon;
  bool connection_icon_connected;

  AppInstallId app_to_launch_after_next_render;
} LauncherCardsData;

//! What to restore when coming back to the menu
static struct {
  bool valid;
  uint64_t leave_time;
  AppInstallId app_id;
  bool card_down;
  LauncherDrawState draw_state;
} s_persisted;

/////////////////////////////
// Data

static AppMenuNode *prv_get_node(LauncherCardsData *data, uint16_t index) {
  return app_menu_data_source_get_node_at_index(&data->data_source, index);
}

static const CardStyle *prv_get_style(AppInstallId app_id) {
  for (size_t i = 0; i < PBL_ARRAY_SIZE(s_card_styles); i++) {
    if (s_card_styles[i].app_id == app_id) {
      return &s_card_styles[i];
    }
  }
  return nullptr;
}

static GColor prv_get_card_color(const AppMenuNode *node) {
  return gcolor_is_invisible(node->color) ? GColorPictonBlue : node->color;
}

static int16_t prv_get_card_y(bool card_down) {
  return card_down ? LAUNCHER_CARD_Y_DOWN : LAUNCHER_CARD_Y_UP;
}

//! The first card can only be up and the last one only down
static bool prv_is_card_down(LauncherCardsData *data, uint16_t index, bool forward) {
  if (index == 0) {
    return false;
  }
  return !forward || (index + 1 >= app_menu_data_source_get_count(&data->data_source));
}

/////////////////////////////
// Icons

static void prv_unload_icon(CardIcon *icon) {
  gdraw_command_image_destroy(icon->image);
  kino_reel_destroy(icon->reel);
  *icon = (CardIcon){};
}

//! Resources can be mapped straight from flash, so scale a copy
static GDrawCommandImage *prv_create_scaled_image(GDrawCommandImage *image, int16_t width) {
  GDrawCommandImage *scaled = image ? gdraw_command_image_clone(image) : nullptr;
  if (!scaled) {
    return nullptr;
  }
  const GSize from = gdraw_command_image_get_bounds_size(image);
  const Fixed_S16_3 scale = Fixed_S16_3((width << FIXED_S16_3_PRECISION) / PBL_MAX(from.w, 1));
  gdraw_command_image_scale(scaled, GSize(width, from.h * width / PBL_MAX(from.w, 1)));
  gdraw_command_list_scale_stroke_width(gdraw_command_image_get_command_list(scaled), scale, scale,
                                        GStrokeWidthOpMultiply, GStrokeWidthOpMultiply, 0);
  return scaled;
}

//! How much to enlarge the menu icon of an app
static int16_t prv_get_app_icon_scale(GSize size) {
  const int16_t longest = PBL_MAX(PBL_MAX(size.w, size.h), 1);
  return PBL_CLAMP(CARD_ICON_SIZE / longest, 1, CARD_APP_ICON_SCALE);
}

static void prv_load_icon(CardIcon *icon, const AppMenuNode *node) {
  icon->app_id = node->install_id;

  const CardStyle *style = prv_get_style(node->install_id);
  if (style) {
    GDrawCommandImage *image =
        gdraw_command_image_create_with_resource_system(SYSTEM_APP, style->icon_id);
    icon->image = prv_create_scaled_image(image, style->icon_size);
    gdraw_command_image_destroy(image);
    return;
  }

  // Apps bring their own small menu icon
  if ((node->icon_resource_id != RESOURCE_ID_INVALID) &&
      (sys_resource_size(node->app_num, node->icon_resource_id) <= CARD_APP_ICON_MAX_LEN)) {
    icon->reel = kino_reel_create_with_resource_system(node->app_num, node->icon_resource_id);
  }
  if (!icon->reel) {
    icon->reel = kino_reel_create_with_resource_system(
        SYSTEM_APP, RESOURCE_ID_MENU_LAYER_GENERIC_WATCHAPP_ICON);
  }
  if (icon->reel) {
    const GSize size = kino_reel_get_size(icon->reel);
    icon->image = prv_create_scaled_image(kino_reel_get_gdraw_command_image(icon->reel),
                                          size.w * prv_get_app_icon_scale(size));
  }
  if (icon->image) {
    kino_reel_destroy(icon->reel);
    icon->reel = nullptr;
  }
}

static CardIcon *prv_get_icon(LauncherCardsData *data, const AppMenuNode *node) {
  for (size_t i = 0; i < PBL_ARRAY_SIZE(data->icons); i++) {
    if (data->icons[i].app_id == node->install_id) {
      return &data->icons[i];
    }
  }
  // Replace the icon that isn't the current card's
  const AppMenuNode *current = prv_get_node(data, data->index);
  const bool keep_first = (data->icons[0].app_id == current->install_id);
  CardIcon *icon = &data->icons[keep_first ? 1 : 0];
  prv_unload_icon(icon);
  prv_load_icon(icon, node);
  return icon;
}

static GColor prv_get_bitmap_pixel(const GBitmap *bitmap, int16_t x, int16_t y) {
  const GBitmapFormat format = gbitmap_get_format(bitmap);
  const GBitmapDataRowInfo row = gbitmap_get_data_row_info(bitmap, y);
  if (format == GBitmapFormat1Bit) {
    // Without transparency, the light pixels are the background
    return ((row.data[x / 8] >> (x % 8)) & 1) ? GColorClear : GColorBlack;
  }
  const uint8_t bpp = gbitmap_get_bits_per_pixel(format);
  if (bpp == 8) {
    return (GColor){.argb = row.data[x]};
  }
  const uint8_t value =
      raw_image_get_value_for_bitdepth(row.data, x, 0, gbitmap_get_bytes_per_row(bitmap), bpp);
  return gbitmap_get_palette(bitmap)[value];
}

static void prv_draw_scaled_bitmap(GContext *ctx, const GBitmap *bitmap, GPoint center) {
  const GRect bounds = gbitmap_get_bounds(bitmap);
  const int16_t scale = prv_get_app_icon_scale(bounds.size);
  const GSize size =
      GSize(PBL_MIN(bounds.size.w, CARD_ICON_SIZE), PBL_MIN(bounds.size.h, CARD_ICON_SIZE));
  const GPoint origin = GPoint(center.x - (size.w * scale) / 2, center.y - (size.h * scale) / 2);
  for (int16_t y = 0; y < size.h; y++) {
    for (int16_t x = 0; x < size.w; x++) {
      const GColor color = prv_get_bitmap_pixel(bitmap, bounds.origin.x + x, bounds.origin.y + y);
      if (color.a < 2) {
        continue;
      }
      graphics_context_set_fill_color(ctx, gcolor_closest_opaque(color));
      graphics_fill_rect(ctx, &GRect(origin.x + x * scale, origin.y + y * scale, scale, scale));
    }
  }
}

/////////////////////////////
// Drawing

static void prv_fill(GContext *ctx, GColor color, GRect rect) {
  graphics_context_set_fill_color(ctx, color);
  graphics_fill_rect(ctx, &rect);
}

static void prv_draw_centered_text(GContext *ctx, const char *text, const char *font_key,
                                   GColor color, GRect box) {
  graphics_context_set_text_color(ctx, color);
  graphics_draw_text(ctx, text, fonts_get_system_font(font_key), box,
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, nullptr);
}

static void prv_cut_corners(GContext *ctx, const GRect *rect, bool top, bool bottom) {
  for (int16_t i = 0; i < 3; i++) {
    const int16_t w = 3 - i;
    const int16_t right = grect_get_max_x(rect) - w;
    if (top) {
      prv_fill(ctx, LAUNCHER_CARDS_BG_COLOR, GRect(rect->origin.x, rect->origin.y + i, w, 1));
      prv_fill(ctx, LAUNCHER_CARDS_BG_COLOR, GRect(right, rect->origin.y + i, w, 1));
    }
    if (bottom) {
      const int16_t y = grect_get_max_y(rect) - 1 - i;
      prv_fill(ctx, LAUNCHER_CARDS_BG_COLOR, GRect(rect->origin.x, y, w, 1));
      prv_fill(ctx, LAUNCHER_CARDS_BG_COLOR, GRect(right, y, w, 1));
    }
  }
}

//! Name of the previous item at the top or of the next one at the bottom. A positive offset pushes
//! it further into the screen.
static void prv_draw_strip(GContext *ctx, const char *name, bool bottom, int16_t offset) {
  const int16_t height = LAUNCHER_CARD_STRIP_HEIGHT + offset;
  const GRect rect = GRect(LAUNCHER_CARD_X, bottom ? (PBL_DISPLAY_HEIGHT - height) : 0,
                           LAUNCHER_CARD_WIDTH, height);
  prv_fill(ctx, GColorWhite, rect);
  prv_cut_corners(ctx, &rect, bottom, !bottom);
  const int16_t text_y = bottom ? (rect.origin.y + 1) : (height - LAUNCHER_CARD_STRIP_HEIGHT - 1);
  prv_draw_centered_text(ctx, name, FONT_KEY_GOTHIC_24_BOLD, GColorBlack,
                         GRect(rect.origin.x + 4, text_y, rect.size.w - 8, 28));
}

static void prv_draw_half_dot(GContext *ctx, bool bottom, int16_t offset) {
  for (int16_t i = offset; i < (int16_t)PBL_ARRAY_SIZE(s_dot_widths); i++) {
    const int16_t w = s_dot_widths[i];
    const int16_t row = i - offset;
    prv_fill(
        ctx, GColorWhite,
        GRect(PBL_DISPLAY_WIDTH / 2 - w / 2, bottom ? (PBL_DISPLAY_HEIGHT - 1 - row) : row, w, 1));
  }
}

//! The hints about the neighbors: a name strip on the side the card made room for, a half dot on
//! the other one
static void prv_draw_neighbors(GContext *ctx, LauncherCardsData *data, uint16_t index,
                               bool card_down, bool draw_strip, int16_t strip_offset,
                               int16_t dot_offset) {
  const bool has_prev = (index > 0);
  const bool has_next = (index + 1 < app_menu_data_source_get_count(&data->data_source));
  const bool has_strip = card_down ? has_prev : has_next;
  const bool has_dot = card_down ? has_next : has_prev;
  if (has_strip && draw_strip) {
    const AppMenuNode *neighbor = prv_get_node(data, card_down ? (index - 1) : (index + 1));
    prv_draw_strip(ctx, neighbor->name, !card_down, strip_offset);
  }
  if (has_dot) {
    prv_draw_half_dot(ctx, card_down, dot_offset);
  }
}

static void prv_draw_battery_box(GContext *ctx, GRect box) {
  const BatteryChargeState state = battery_state_service_peek();
  const bool is_low = (state.charge_percent <= 20) && !state.is_plugged;
  prv_fill(ctx, is_low ? GColorRed : GColorIslamicGreen, box);

  char text[8];
  snprintf(text, sizeof(text), "%" PRIu8 "%%", state.charge_percent);
  graphics_context_set_text_color(ctx, GColorBlack);
  graphics_draw_text(ctx, text, fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD),
                     GRect(box.origin.x, box.origin.y + 5, 43, 22), GTextOverflowModeFill,
                     GTextAlignmentRight, nullptr);

  // Outline of a battery with its tip, filled while charging
  const GPoint o = GPoint(box.origin.x + 45, box.origin.y + 10);
  prv_fill(ctx, GColorBlack, GRect(o.x, o.y, 24, 13));
  prv_fill(ctx, GColorBlack, GRect(o.x + 24, o.y + 4, 3, 5));
  if (!state.is_plugged) {
    prv_fill(ctx, is_low ? GColorRed : GColorIslamicGreen, GRect(o.x + 3, o.y + 3, 18, 7));
  }
}

static void prv_draw_connection_box(GContext *ctx, LauncherCardsData *data, GRect box) {
  const bool connected = connection_service_peek_pebble_app_connection();
  prv_fill(ctx, connected ? GColorIslamicGreen : GColorRed, box);

  if (!data->connection_icon || (data->connection_icon_connected != connected)) {
    kino_reel_destroy(data->connection_icon);
    data->connection_icon = kino_reel_create_with_resource_system(
        SYSTEM_APP, connected ? RESOURCE_ID_CONNECTIVITY_BLUETOOTH_CONNECTED
                              : RESOURCE_ID_CONNECTIVITY_BLUETOOTH_DISCONNECTED);
    data->connection_icon_connected = connected;
  }
  if (data->connection_icon) {
    const GPoint center = grect_center_point(&box);
    const GSize size = kino_reel_get_size(data->connection_icon);
    kino_reel_draw(data->connection_icon, ctx,
                   GPoint(center.x - size.w / 2, center.y - size.h / 2));
  }
}

static void prv_draw_card(GContext *ctx, LauncherCardsData *data, uint16_t index, int16_t y) {
  const AppMenuNode *node = prv_get_node(data, index);
  const CardStyle *style = prv_get_style(node->install_id);
  const CardIcon *icon = prv_get_icon(data, node);
  const GColor color = prv_get_card_color(node);
  const GColor text_color = style ? style->text_color : gcolor_legible_over(color);

  const GRect card = GRect(LAUNCHER_CARD_X, y, LAUNCHER_CARD_WIDTH, LAUNCHER_CARD_HEIGHT);
  const GRect inside = grect_inset(card, GEdgeInsets(LAUNCHER_CARD_FRAME));
  prv_fill(ctx, GColorWhite, card);
  prv_fill(ctx, color, inside);

  const GPoint center = grect_center_point(&card);
  if (icon->image) {
    const GSize size = gdraw_command_image_get_bounds_size(icon->image);
    const int16_t icon_y = style ? style->icon_y : (98 - size.h / 2);
    gdraw_command_image_draw(ctx, icon->image, GPoint(center.x - size.w / 2, y + icon_y));
  } else if (icon->reel) {
    const GPoint icon_center = GPoint(center.x, y + 98);
    const GBitmap *bitmap = kino_reel_get_gbitmap(icon->reel);
    if (bitmap) {
      prv_draw_scaled_bitmap(ctx, bitmap, icon_center);
    } else {
      const GSize size = kino_reel_get_size(icon->reel);
      kino_reel_draw(icon->reel, ctx,
                     GPoint(icon_center.x - size.w / 2, icon_center.y - size.h / 2));
    }
  }

  char title_buffer[24];
  const char *title = node->name;
  if (node->install_id == APP_ID_SETTINGS) {
    const int16_t box_height = 34;
    GRect box = GRect(inside.origin.x, grect_get_max_y(&inside) - box_height, inside.size.w / 2,
                      box_height);
    prv_draw_battery_box(ctx, box);
    box.origin.x += box.size.w;
    prv_draw_connection_box(ctx, data, box);

    struct pbl_tm now;
    clock_get_time_tm(&now);
    pbl_strftime_r(title_buffer, sizeof(title_buffer), "%b %d, %Y", &now);
    title = title_buffer;
  } else if (node->install_id == APP_ID_WATCHFACES) {
    AppInstallEntry entry;
    if (app_install_get_entry_for_install_id(watchface_get_default_install_id(), &entry)) {
      prv_draw_centered_text(ctx, entry.name, FONT_KEY_GOTHIC_28, text_color,
                             GRect(inside.origin.x + 2, y + 140, inside.size.w - 4, 32));
    }
  }
  prv_draw_centered_text(ctx, title, FONT_KEY_GOTHIC_24_BOLD, text_color,
                         GRect(inside.origin.x + 2, y + 8, inside.size.w - 4, 28));

  prv_cut_corners(ctx, &card, true /* top */, true /* bottom */);
}

static void prv_draw_scroll_step(GContext *ctx, LauncherCardsData *data) {
  const int16_t direction = data->scroll_forward ? 1 : -1;
  const uint8_t step = data->scroll_step;
  if (step < PBL_ARRAY_SIZE(s_scroll_out)) {
    const int16_t y = prv_get_card_y(data->scroll_from_card_down) - direction * s_scroll_out[step];
    // The strip stays for one more frame if the card is moving away from it
    const bool draw_strip = (step < 2) || (data->scroll_from_card_down != data->scroll_forward);
    prv_draw_neighbors(ctx, data, data->scroll_from_index, data->scroll_from_card_down, draw_strip,
                       0, 0);
    prv_draw_card(ctx, data, data->scroll_from_index, y);
  } else {
    const uint8_t in_step = step - PBL_ARRAY_SIZE(s_scroll_out);
    const int16_t y = prv_get_card_y(data->card_down) + direction * s_scroll_in[in_step].card;
    prv_draw_card(ctx, data, data->index, y);
    prv_draw_neighbors(ctx, data, data->index, data->card_down, true /* draw_strip */,
                       s_scroll_in[in_step].strip, s_scroll_in[in_step].dot);
  }
}

static void prv_launch_app_cb(void *context) {
  const AppInstallId app_id = (AppInstallId)(intptr_t)context;
  app_manager_put_launch_app_event(&(AppLaunchEventConfig){
    .id = app_id,
    .common.reason = APP_LAUNCH_USER,
    .common.button = BUTTON_ID_SELECT,
  });
}

static void prv_layer_update_proc(Layer *layer, GContext *ctx) {
  LauncherCardsData *data = window_get_user_data(layer_get_window(layer));
  prv_fill(ctx, LAUNCHER_CARDS_BG_COLOR, layer->bounds);
  if (app_menu_data_source_get_count(&data->data_source) == 0) {
    return;
  }

  if (data->scroll_animation) {
    prv_draw_scroll_step(ctx, data);
  } else {
    prv_draw_neighbors(ctx, data, data->index, data->card_down, true /* draw_strip */, 0, 0);
    prv_draw_card(ctx, data, data->index, prv_get_card_y(data->card_down));
  }

  // The compositor folds this frame into the app, so launch it only once it is rendered
  if (data->app_to_launch_after_next_render != INSTALL_ID_INVALID) {
    const AppInstallId app_id = data->app_to_launch_after_next_render;
    data->app_to_launch_after_next_render = INSTALL_ID_INVALID;
    process_manager_call(PebbleTask_App, prv_launch_app_cb, (void *)(uintptr_t)app_id);
  }
}

static void prv_mark_dirty(LauncherCardsData *data) {
  layer_mark_dirty(window_get_root_layer(&data->window));
}

/////////////////////////////
// Animations

static void prv_scroll_update(Animation *animation, const AnimationProgress progress) {
  LauncherCardsData *data = animation_get_context(animation);
  const uint8_t step =
      PBL_MIN(progress * NUM_SCROLL_STEPS / ANIMATION_NORMALIZED_MAX, NUM_SCROLL_STEPS - 1);
  if (step != data->scroll_step) {
    data->scroll_step = step;
    prv_mark_dirty(data);
  }
}

static void prv_scroll_stopped([[maybe_unused]] Animation *animation,
                               [[maybe_unused]] bool finished, void *context) {
  LauncherCardsData *data = context;
  data->scroll_animation = nullptr;
  prv_mark_dirty(data);
}

static void prv_finish_scroll(LauncherCardsData *data) {
  if (data->scroll_animation) {
    animation_unschedule(data->scroll_animation);
  }
}

static void prv_scroll(LauncherCardsData *data, bool forward) {
  // A new click cuts the previous scroll short
  prv_finish_scroll(data);

  const uint16_t count = app_menu_data_source_get_count(&data->data_source);
  if (forward ? (data->index + 1 >= count) : (data->index == 0)) {
    return;
  }

  data->scroll_forward = forward;
  data->scroll_from_index = data->index;
  data->scroll_from_card_down = data->card_down;
  data->scroll_step = 0;
  data->index += forward ? 1 : -1;
  data->card_down = prv_is_card_down(data, data->index, forward);

  static const AnimationImplementation s_impl = {.update = prv_scroll_update};
  data->scroll_animation = animation_create();
  animation_set_implementation(data->scroll_animation, &s_impl);
  animation_set_curve(data->scroll_animation, AnimationCurveLinear);
  animation_set_duration(data->scroll_animation,
                         NUM_SCROLL_STEPS * ANIMATION_TARGET_FRAME_INTERVAL_MS);
  animation_set_handlers(data->scroll_animation,
                         (AnimationHandlers){
                           .stopped = prv_scroll_stopped,
                         },
                         data);
  animation_schedule(data->scroll_animation);
}

/////////////////////////////
// Clicks

static void prv_up_down_click_handler(ClickRecognizerRef recognizer, void *context) {
  prv_scroll(context, click_recognizer_get_button_id(recognizer) == BUTTON_ID_DOWN);
}

static void prv_select_click_handler([[maybe_unused]] ClickRecognizerRef recognizer,
                                     void *context) {
  LauncherCardsData *data = context;
  if (app_menu_data_source_get_count(&data->data_source) == 0) {
    return;
  }
  prv_finish_scroll(data);
  // Ignore input until the app is launched
  window_set_click_config_provider(&data->window, nullptr);
  data->app_to_launch_after_next_render = prv_get_node(data, data->index)->install_id;
  prv_mark_dirty(data);
}

static void prv_click_config_provider([[maybe_unused]] void *context) {
  window_single_repeating_click_subscribe(BUTTON_ID_UP, SCROLL_REPEAT_INTERVAL_MS,
                                          prv_up_down_click_handler);
  window_single_repeating_click_subscribe(BUTTON_ID_DOWN, SCROLL_REPEAT_INTERVAL_MS,
                                          prv_up_down_click_handler);
  window_single_click_subscribe(BUTTON_ID_SELECT, prv_select_click_handler);
}

/////////////////////////////
// Events

static void prv_battery_state_changed([[maybe_unused]] BatteryChargeState state) {
  prv_mark_dirty(app_state_get_user_data());
}

static void prv_connection_changed([[maybe_unused]] bool connected) {
  prv_mark_dirty(app_state_get_user_data());
}

//! Remember the selected card, for the compositor to fold it and to return to it
static void prv_persist(LauncherCardsData *data) {
  if (app_menu_data_source_get_count(&data->data_source) == 0) {
    return;
  }
  const AppMenuNode *node = prv_get_node(data, data->index);
  s_persisted.valid = true;
  s_persisted.leave_time = pbl_uptime_ticks();
  s_persisted.app_id = node->install_id;
  s_persisted.card_down = data->card_down;
  s_persisted.draw_state = (LauncherDrawState){
    .selection_vertical_range =
        {.origin_y = prv_get_card_y(data->card_down), .size_h = LAUNCHER_CARD_HEIGHT},
    .selection_background_color = prv_get_card_color(node),
  };
}

//! Select the card shown last, or the second one: Settings, the first one, shows as its neighbor
static void prv_restore_selection(LauncherCardsData *data) {
  const uint16_t count = app_menu_data_source_get_count(&data->data_source);
  if (count == 0) {
    return;
  }
  data->index = PBL_MIN(1, count - 1);
  data->card_down = prv_is_card_down(data, data->index, false /* forward */);
  if (s_persisted.valid) {
    for (uint16_t i = 0; i < count; i++) {
      if (prv_get_node(data, i)->install_id == s_persisted.app_id) {
        data->index = i;
        data->card_down = prv_is_card_down(data, i, !s_persisted.card_down);
        break;
      }
    }
  }
}

static void prv_data_changed(void *context) {
  LauncherCardsData *data = context;
  prv_finish_scroll(data);
  for (size_t i = 0; i < PBL_ARRAY_SIZE(data->icons); i++) {
    prv_unload_icon(&data->icons[i]);
  }
  // Keep the selected app selected, wherever it moved to
  prv_restore_selection(data);
  prv_persist(data);
  prv_mark_dirty(data);
}

/////////////////////////////
// Window

static void prv_window_load(Window *window) {
  LauncherCardsData *data = window_get_user_data(window);
  launcher_app_data_source_init(&data->data_source, prv_data_changed, data);
  prv_restore_selection(data);
  prv_persist(data);

  layer_set_update_proc(window_get_root_layer(window), prv_layer_update_proc);
  window_set_click_config_provider_with_context(window, prv_click_config_provider, data);

  battery_state_service_subscribe(prv_battery_state_changed);
  connection_service_subscribe(
      (ConnectionHandlers){.pebble_app_connection_handler = prv_connection_changed});
}

static void prv_window_unload(Window *window) {
  LauncherCardsData *data = window_get_user_data(window);
  connection_service_unsubscribe();
  battery_state_service_unsubscribe();

  prv_finish_scroll(data);
  prv_persist(data);

  for (size_t i = 0; i < PBL_ARRAY_SIZE(data->icons); i++) {
    prv_unload_icon(&data->icons[i]);
  }
  kino_reel_destroy(data->connection_icon);
  app_menu_data_source_deinit(&data->data_source);
}

void launcher_cards_window_push(bool reset_scroll) {
  if (reset_scroll && ((s_persisted.leave_time + RETURN_TIMEOUT_TICKS) <= pbl_uptime_ticks())) {
    s_persisted.valid = false;
  }

  LauncherCardsData *data = app_zalloc_check(sizeof(*data));
  app_state_set_user_data(data);

  Window *window = &data->window;
  window_init(window, WINDOW_NAME("Launcher Cards"));
  window_set_user_data(window, data);
  window_set_window_handlers(window, &(WindowHandlers){
                                       .load = prv_window_load,
                                       .unload = prv_window_unload,
                                     });

  const bool animated = false;
  app_window_stack_push(window, animated);
}

const LauncherDrawState *launcher_cards_get_draw_state(void) {
  return &s_persisted.draw_state;
}

#endif // CONFIG_CLASSIC_UI
