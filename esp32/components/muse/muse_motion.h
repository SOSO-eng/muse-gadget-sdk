/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "sdkconfig.h"

#if CONFIG_MUSE_MOTION_GESTURES
/* Input-task only. Returns a lift event; caller owns screen waking. */
bool muse_motion_tick(uint32_t now_ms);
bool muse_motion_active(void);
/* Current settled pose (muse_motion_pose_t in muse_motion_core.h), for
 * pages that read orientation while they are up (the poker flip draw). */
int muse_motion_pose(void);
/* Ask for motion sampling while a page needs it, on top of the user's
 * lift-wake / face-down-quiet settings. Release when the page closes so
 * the sensor stops again. */
void muse_motion_request(bool on);
/* Shared with the input task's sleep wait so its cadence cannot delay reads. */
uint32_t muse_motion_poll_ms(void);
/* Transient playback suppression; never writes the saved speaker setting. */
bool muse_motion_quiet(void);
void muse_motion_status(void);
#else
static inline bool muse_motion_quiet(void) { return false; }
static inline int muse_motion_pose(void) { return 0; }
static inline void muse_motion_request(bool on) { (void)on; }
#endif
