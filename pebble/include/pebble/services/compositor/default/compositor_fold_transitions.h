/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <pebble/services/compositor/compositor.h>

/**
 * @defgroup services_compositor_default_compositor_fold_transitions Fold transitions
 * @ingroup services_compositor_default
 * @brief Transitions between the card launcher and apps, folding the selected card.
 *
 * Only available with @c CONFIG_CLASSIC_UI.
 * @{
 */

/**
 * @brief Get the transition between the card launcher and an app.
 *
 * Uses the draw state the launcher saved, see launcher_app_get_draw_state().
 *
 * @param app_is_destination Whether the transition goes from the launcher to the app.
 * @return Transition, or NULL if app-to-app transitions should be skipped.
 */
const CompositorTransition *compositor_fold_transition_get(bool app_is_destination);

/** @} */
