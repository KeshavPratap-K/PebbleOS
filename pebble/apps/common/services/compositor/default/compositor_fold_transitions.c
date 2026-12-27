/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include <pbl/kernel/assert.h>
#include <pbl/kernel/compiler.h>
#include <pbl/util/math.h>
#include <pbl/util/size.h>

#include <pebble/applib/graphics/framebuffer.h>
#include <pebble/apps/system/launcher/default/cards.h>
#include <pebble/graphics/animation/animation.h>
#include <pebble/graphics/draw/graphics.h>
#include <pebble/services/compositor/compositor_transitions.h>
#include <pebble/services/compositor/default/compositor_fold_transitions.h>

// The screen shows a quadrilateral with an outline, whose corners move one after the other: from
// the card to the whole screen when an app opens, and back when it closes. Halfway, the top and
// the bottom swap sides, so the quadrilateral becomes an hourglass; one of its halves shows the
// app and the other one the card. What is inside does not move.
//
// There is no spare framebuffer to keep the outgoing screen in, so it is cut out in place, in the
// system framebuffer.

#define FOLD_OUTLINE_WIDTH 5
#define FOLD_NUM_CORNERS   4

typedef struct FoldStep {
  GPoint corners[FOLD_NUM_CORNERS]; //!< Top left, top right, bottom right, bottom left
  GPoint crossing;                  //!< Where the sides of an hourglass cross, or zero
} FoldStep;

//! Corners for a card in its upper position
static const FoldStep s_open_steps[] = {
  {{{35, 23}, {190, 8}, {190, 194}, {31, 187}}, {0, 0}},
  {{{36, 27}, {185, 4}, {185, 194}, {31, 185}}, {0, 0}},
  {{{79, 35}, {181, -5}, {183, 198}, {36, 182}}, {0, 0}},
  {{{181, 22}, {32, -12}, {181, 204}, {67, 175}}, {116, 109}},
  {{{-7, 0}, {212, -12}, {212, 240}, {36, 236}}, {0, 0}},
};
//! How much of the offset of a card in its lower position to add to each step, in percent
static const uint8_t s_open_offset_percent[] = {100, 90, 50, 0, 0};

static const FoldStep s_close_steps[] = {
  {{{-12, -12}, {176, 0}, {194, 228}, {-12, 240}}, {0, 0}},
  {{{26, -7}, {131, 38}, {156, 201}, {19, 229}}, {0, 0}},
  {{{24, 26}, {183, 3}, {143, 191}, {25, 227}}, {96, 126}},
  {{{19, 16}, {183, 12}, {83, 244}, {29, 201}}, {0, 0}},
  {{{15, 12}, {178, 19}, {178, 187}, {15, 195}}, {0, 0}},
  {{{17, 14}, {179, 16}, {178, 187}, {15, 194}}, {0, 0}},
  {{{17, 12}, {179, 14}, {181, 190}, {17, 191}}, {0, 0}},
};
static const uint8_t s_close_offset_percent[] = {0, 0, 40, 100, 100, 100, 100};

//! Opening shows only the app after this step
#define OPEN_HOURGLASS_STEP 3
//! Closing starts with the app and shows the launcher from this step on
#define CLOSE_HOURGLASS_STEP 2

//! Pixels [begin, end) of a row
typedef struct Span {
  int16_t begin;
  int16_t end;
} Span;

typedef struct FoldTransitionData {
  bool app_is_destination;
  int8_t step; //!< Last step drawn
  int16_t card_y;
  GColor card_color;
  //! Part of each row of the system framebuffer that still shows the outgoing screen
  Span outgoing[PBL_DISPLAY_HEIGHT];
} FoldTransitionData;

static FoldTransitionData s_data;

/////////////////////////////
// Geometry

static bool prv_span_is_empty(Span span) {
  return span.end <= span.begin;
}

static Span prv_span_intersect(Span a, Span b) {
  return (Span){PBL_MAX(a.begin, b.begin), PBL_MIN(a.end, b.end)};
}

static Span prv_card_span(int16_t y) {
  const int16_t top = s_data.card_y + LAUNCHER_CARD_FRAME;
  const int16_t bottom = s_data.card_y + LAUNCHER_CARD_HEIGHT - LAUNCHER_CARD_FRAME;
  if ((y < top) || (y >= bottom)) {
    return (Span){};
  }
  return (Span){
    LAUNCHER_CARD_X + LAUNCHER_CARD_FRAME,
    LAUNCHER_CARD_X + LAUNCHER_CARD_WIDTH - LAUNCHER_CARD_FRAME
  };
}

//! The part of a row inside of a polygon that has at most two sides on any row
static Span prv_polygon_span(const GPoint *points, int num_points, int16_t y) {
  Span span = {INT16_MAX, INT16_MIN};
  for (int i = 0; i < num_points; i++) {
    const GPoint a = points[i];
    const GPoint b = points[(i + 1) % num_points];
    if ((a.y == b.y) || (y < PBL_MIN(a.y, b.y)) || (y > PBL_MAX(a.y, b.y))) {
      continue;
    }
    const int16_t x = a.x + ((int32_t)(b.x - a.x) * (y - a.y)) / (b.y - a.y);
    span.begin = PBL_MIN(span.begin, x);
    span.end = PBL_MAX(span.end, x);
  }
  return prv_span_is_empty(span) ? (Span){}
                                 : prv_span_intersect(span, (Span){0, PBL_DISPLAY_WIDTH});
}

/////////////////////////////
// Drawing

static void prv_fill_span(GBitmap *fb, int16_t y, Span span, GColor color) {
  if (!prv_span_is_empty(span)) {
    memset(&gbitmap_get_data_row_info(fb, y).data[span.begin], color.argb, span.end - span.begin);
  }
}

static void prv_fill_outside(GBitmap *fb, int16_t y, Span span, GColor color) {
  if (prv_span_is_empty(span)) {
    span = (Span){};
  }
  prv_fill_span(fb, y, (Span){0, span.begin}, color);
  prv_fill_span(fb, y, (Span){span.end, PBL_DISPLAY_WIDTH}, color);
}

//! Fill what is inside of the shape but was never part of the content shown in it
static void prv_fill_around_content(GBitmap *fb, int16_t y, Span shape, Span content,
                                    GColor color) {
  content = prv_span_intersect(shape, content);
  if (prv_span_is_empty(content)) {
    prv_fill_span(fb, y, shape, color);
  } else {
    prv_fill_span(fb, y, (Span){shape.begin, content.begin}, color);
    prv_fill_span(fb, y, (Span){content.end, shape.end}, color);
  }
}

static void prv_copy_from_app(int16_t y, Span span) {
  if (!prv_span_is_empty(span)) {
    compositor_scaled_app_fb_copy(GRect(span.begin, y, span.end - span.begin, 1),
                                  true /* copy_relative_to_origin */);
  }
}

static void prv_draw_outline(GContext *ctx, const GPoint *points, int num_points) {
  graphics_context_set_antialiased(ctx, true);
  graphics_context_set_stroke_color(ctx, GColorWhite);
  graphics_context_set_stroke_width(ctx, FOLD_OUTLINE_WIDTH);
  for (int i = 0; i < num_points; i++) {
    graphics_draw_line(ctx, points[i], points[(i + 1) % num_points]);
  }
}

//! What the shape leaves outside is gone, and so is what its outline covers
static void prv_shrink_outgoing(const GPoint *points, int num_points) {
  for (int16_t y = 0; y < PBL_DISPLAY_HEIGHT; y++) {
    Span *outgoing = &s_data.outgoing[y];
    for (int16_t dy = -FOLD_OUTLINE_WIDTH; dy <= FOLD_OUTLINE_WIDTH; dy += FOLD_OUTLINE_WIDTH) {
      Span inside = prv_polygon_span(points, num_points, y + dy);
      inside.begin += FOLD_OUTLINE_WIDTH;
      inside.end -= FOLD_OUTLINE_WIDTH;
      *outgoing = prv_span_intersect(*outgoing, inside);
    }
  }
}

//! Cut the outgoing screen into shape
static void prv_draw_outgoing(GContext *ctx, GBitmap *fb, const GPoint *points, bool keep_strip) {
  const bool strip_at_top = (s_data.card_y == LAUNCHER_CARD_Y_DOWN);
  const Span strip = {LAUNCHER_CARD_X, LAUNCHER_CARD_X + LAUNCHER_CARD_WIDTH};
  for (int16_t y = 0; y < PBL_DISPLAY_HEIGHT; y++) {
    const Span shape = prv_polygon_span(points, FOLD_NUM_CORNERS, y);
    const bool is_strip = strip_at_top ? (y < LAUNCHER_CARD_STRIP_HEIGHT)
                                       : (y >= PBL_DISPLAY_HEIGHT - LAUNCHER_CARD_STRIP_HEIGHT);
    if (keep_strip && is_strip) {
      // The previous outline may have reached beyond the strip
      prv_fill_around_content(fb, y, (Span){0, PBL_DISPLAY_WIDTH}, strip, LAUNCHER_CARDS_BG_COLOR);
    } else {
      prv_fill_outside(fb, y, shape, LAUNCHER_CARDS_BG_COLOR);
    }
    prv_fill_around_content(fb, y, shape, s_data.outgoing[y], s_data.card_color);
  }
  prv_draw_outline(ctx, points, FOLD_NUM_CORNERS);
  prv_shrink_outgoing(points, FOLD_NUM_CORNERS);
}

//! Incoming screen in the upper half of the hourglass, outgoing one in the lower half
static void prv_draw_hourglass(GContext *ctx, GBitmap *fb, const GPoint *corners, GPoint crossing) {
  const GPoint top[] = {corners[0], corners[1], crossing};
  const GPoint bottom[] = {crossing, corners[2], corners[3]};
  GColor outgoing_color = s_data.card_color;
  for (int16_t y = 0; y < PBL_DISPLAY_HEIGHT; y++) {
    const Span top_shape = prv_polygon_span(top, PBL_ARRAY_SIZE(top), y);
    const Span bottom_shape = prv_polygon_span(bottom, PBL_ARRAY_SIZE(bottom), y);
    if (!prv_span_is_empty(bottom_shape)) {
      prv_fill_outside(fb, y, bottom_shape, LAUNCHER_CARDS_BG_COLOR);
      const Span content = prv_span_intersect(bottom_shape, s_data.outgoing[y]);
      if (!s_data.app_is_destination && !prv_span_is_empty(content)) {
        // Continue the app with its own background
        outgoing_color.argb = gbitmap_get_data_row_info(fb, y).data[content.begin];
      }
      prv_fill_around_content(fb, y, bottom_shape, content, outgoing_color);
    } else {
      prv_fill_outside(fb, y, top_shape, LAUNCHER_CARDS_BG_COLOR);
    }
    if (!prv_span_is_empty(top_shape)) {
      const Span content =
          s_data.app_is_destination ? (Span){0, PBL_DISPLAY_WIDTH} : prv_card_span(y);
      prv_copy_from_app(y, prv_span_intersect(top_shape, content));
      prv_fill_around_content(fb, y, top_shape, content, s_data.card_color);
    }
  }
  prv_draw_outline(ctx, top, PBL_ARRAY_SIZE(top));
  prv_draw_outline(ctx, bottom, PBL_ARRAY_SIZE(bottom));
}

//! The launcher as it will stay, with its card still out of shape
static void prv_draw_launcher(GContext *ctx, GBitmap *fb, const GPoint *points) {
  compositor_scaled_app_fb_copy(GRect(0, 0, PBL_DISPLAY_WIDTH, PBL_DISPLAY_HEIGHT),
                                true /* copy_relative_to_origin */);
  const Span card = {LAUNCHER_CARD_X, LAUNCHER_CARD_X + LAUNCHER_CARD_WIDTH};
  for (int16_t y = 0; y < PBL_DISPLAY_HEIGHT; y++) {
    const Span shape = prv_polygon_span(points, FOLD_NUM_CORNERS, y);
    if ((y >= s_data.card_y) && (y < s_data.card_y + LAUNCHER_CARD_HEIGHT)) {
      prv_fill_around_content(fb, y, card, shape, LAUNCHER_CARDS_BG_COLOR);
    }
    prv_fill_around_content(fb, y, shape, prv_card_span(y), s_data.card_color);
  }
  prv_draw_outline(ctx, points, FOLD_NUM_CORNERS);
}

//! The app as it will stay, not quite covering the whole screen yet
static void prv_draw_app(GContext *ctx, GBitmap *fb, const GPoint *points) {
  compositor_scaled_app_fb_copy(GRect(0, 0, PBL_DISPLAY_WIDTH, PBL_DISPLAY_HEIGHT),
                                true /* copy_relative_to_origin */);
  for (int16_t y = 0; y < PBL_DISPLAY_HEIGHT; y++) {
    prv_fill_outside(fb, y, prv_polygon_span(points, FOLD_NUM_CORNERS, y), LAUNCHER_CARDS_BG_COLOR);
  }
  prv_draw_outline(ctx, points, FOLD_NUM_CORNERS);
}

/////////////////////////////
// Transition

static void prv_fold_transition_update(GContext *ctx, [[maybe_unused]] Animation *animation,
                                       uint32_t distance_normalized) {
  const bool is_opening = s_data.app_is_destination;
  const FoldStep *steps = is_opening ? s_open_steps : s_close_steps;
  const uint8_t *offsets = is_opening ? s_open_offset_percent : s_close_offset_percent;
  const int num_steps = is_opening ? PBL_ARRAY_SIZE(s_open_steps) : PBL_ARRAY_SIZE(s_close_steps);
  int step = distance_normalized * num_steps / ANIMATION_NORMALIZED_MAX;
  if (step < num_steps) {
    // Rather shorten the end than skip a fold when a frame comes late
    step = PBL_MIN(step, s_data.step + 1);
  }
  if (step == s_data.step) {
    return;
  }
  s_data.step = step;
  framebuffer_dirty_all(compositor_get_framebuffer());

  if (step >= num_steps) {
    compositor_scaled_app_fb_copy(GRect(0, 0, PBL_DISPLAY_WIDTH, PBL_DISPLAY_HEIGHT),
                                  true /* copy_relative_to_origin */);
    return;
  }

  const int16_t offset_y = (s_data.card_y - LAUNCHER_CARD_Y_UP) * offsets[step] / 100;
  GPoint corners[FOLD_NUM_CORNERS];
  for (int i = 0; i < FOLD_NUM_CORNERS; i++) {
    corners[i] = gpoint_add(steps[step].corners[i], GPoint(0, offset_y));
  }
  const GPoint crossing = gpoint_add(steps[step].crossing, GPoint(0, offset_y));

  GBitmap fb = compositor_get_framebuffer_as_bitmap();
  if (!gpoint_equal(&steps[step].crossing, &GPointZero)) {
    prv_draw_hourglass(ctx, &fb, corners, crossing);
  } else if (is_opening && (step > OPEN_HOURGLASS_STEP)) {
    prv_draw_app(ctx, &fb, corners);
  } else if (is_opening || (step < CLOSE_HOURGLASS_STEP)) {
    prv_draw_outgoing(ctx, &fb, corners, is_opening /* keep_strip */);
  } else {
    prv_draw_launcher(ctx, &fb, corners);
  }
}

static void prv_fold_transition_init(Animation *animation) {
  // Grab the draw state now that the launcher has had a chance to save it
  const LauncherDrawState *draw_state = launcher_app_get_draw_state();
  PBL_ASSERTN(draw_state);
  s_data.step = -1;
  s_data.card_y = draw_state->selection_vertical_range.origin_y;
  s_data.card_color = draw_state->selection_background_color;
  for (int16_t y = 0; y < PBL_DISPLAY_HEIGHT; y++) {
    s_data.outgoing[y] =
        s_data.app_is_destination ? prv_card_span(y) : (Span){0, PBL_DISPLAY_WIDTH};
  }

  const int num_steps =
      s_data.app_is_destination ? PBL_ARRAY_SIZE(s_open_steps) : PBL_ARRAY_SIZE(s_close_steps);
  animation_set_curve(animation, AnimationCurveLinear);
  animation_set_duration(animation, num_steps * ANIMATION_TARGET_FRAME_INTERVAL_MS);
}

const CompositorTransition *compositor_fold_transition_get(bool app_is_destination) {
  if (compositor_transition_app_to_app_should_be_skipped()) {
    return nullptr;
  }

  s_data.app_is_destination = app_is_destination;

  static const CompositorTransition s_impl = {
    .init = prv_fold_transition_init,
    .update = prv_fold_transition_update,
  };
  return &s_impl;
}
