#pragma once

/*
 * The poker table companion (V1.0.6): an emotion-first function page.
 * Check / Raise / Fold buttons with distinct animation, sound and spoken
 * feedback; a flip-to-draw (cover face-down to charge, flip back to
 * reveal) fortune / mission card; buy-in and action counts; a spoken
 * end-of-night settlement. Registered in muse_pages, so it shows in the
 * Launcher and can be added to the right-swipe sequence from
 * Settings > Swipe pages (not in the sequence by default).
 */

#include <stdbool.h>
#include "lvgl.h"

/* Build the overlay on the active screen (hidden). LVGL task. */
void muse_poker_build(lv_obj_t *scr, int w, int h);
void muse_poker_show(bool open);
bool muse_poker_is_open(void);

/* Yield the speaker/TTS at once: drop queued poker feedback, stop a
 * playing tone/word/emotion line between audio chunks, and cancel a
 * poker-owned TTS fetch. Called on talk press and page close so a
 * voice turn never queues behind table feedback. Any task. */
void muse_poker_preempt(void);

/* OTA episode: drop new feedback jobs, stop flip-draw pose polling and
 * release the motion sensor, so nothing here competes with the update
 * download for internal RAM or the TTS worker. Safe from any task;
 * resume restores pose polling if the page is still open. */
void muse_poker_ota_suspend(bool suspend);

/* Screen dark / wake (V1.0.19): dark pre-empts poker audio and stops
 * the reaction animations; wake stamps the moment so the deferred
 * NVS save and pose polling stay out of the wake redraw. LVGL task. */
void muse_poker_screen(bool dark);

/* Ambience sensing (V1.0.38): while a poker session runs, the table's
 * mood is sensed from volume/silence/rhythm features computed on
 * device -- no audio is saved, transcribed or uploaded. The tap is
 * fed from the voice task's idle capture (copy-and-return, like the
 * wake-word tap); it never reads the mic itself, so it cannot steal
 * chunks from a voice turn. */
#include <stddef.h>
#include <stdint.h>
void muse_poker_ambient_on_audio(const int16_t *mono, size_t frames);
/* Sensing is live (session running, not paused, not OTA-suspended):
 * the voice task keeps the codecs on while dark so sensing continues
 * through screen-off. Any task. */
bool muse_poker_ambient_active(void);
/* Settings > Sound > Poker ambience (default on, NVS "poker"). */
bool muse_poker_ambient_enabled(void);
void muse_poker_ambient_set_enabled(bool on);

