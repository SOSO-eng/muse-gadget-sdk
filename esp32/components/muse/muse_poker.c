/*
 * The poker table companion (V1.0.6, muse_poker.h). Emotion first:
 * Check steadies, Raise fires up, Fold consoles -- each with its own
 * animation, synthesized sound and spoken line (the TTS relay, when the
 * Voice replies switch allows). Covering the badge face-down charges a
 * draw; flipping it back reveals a fortune or a mission card, spoken
 * aloud for the table. Buy-ins and actions are counted quietly and the
 * settlement reads the night back. State persists in NVS ("poker").
 */

#include "muse_poker.h"
#include "sdkconfig.h"

#if CONFIG_MUSE_LATEST_REPLY && CONFIG_MUSE_HATCH

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "minimp3.h"
#include "nvs.h"

#include "muse_audio.h"
#include "muse_board.h"
#include "muse_clock.h"
#include "muse_crashlog.h"
#include "muse_motion.h"
#include "muse_motion_core.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_theme_lvgl.h"
#include "muse_tts.h"
#include "muse_ui.h"
#include "sdkconfig.h"

static const char *TAG = "muse_poker";

#define COLOR_BG      0x140f2b
#define COLOR_CARD    0x2a1e5c
#define COLOR_ACCENT  0xa77dff
#define COLOR_LIT     0xf2efff
#define COLOR_DIM     0x8b84a8
#define COLOR_CHECK   0x23865a
#define COLOR_RAISE   0xc9332e
#define COLOR_FOLD    0x4e5f78
#define COLOR_GOLD    0xffc93c

/* ---------- words ---------- */

static const char *const LINES_CHECK[] = {
    "过，稳住", "让他先犯错", "不急，好牌在后面", "稳如老狗，过",
    "先看看他葫芦里卖什么药",
};
static const char *const LINES_RAISE[] = {
    "加注，气势拉满", "压力给到对面", "皮卡丘放电，加注",
    "这一注，他接得住吗", "燃起来了，加注",
};
static const char *const LINES_FOLD[] = {
    "弃得好，留得青山在", "不跟他纠缠，下一手", "皮卡丘抱抱，没事",
    "弃牌也是技术", "保存实力，等待时机",
};

typedef struct { const char *name; const char *advice; } fortune_t;
static const fortune_t FORTUNES[] = {
    { "毒奶局", "宜跟注，忌诈唬" },
    { "天选局", "宜加注，忌弃牌" },
    { "稳健局", "宜打强牌，忌跟注站" },
    { "逆袭局", "宜诈唬，忌上头" },
    { "桃花局", "宜同花连张，忌口袋对子硬刚" },
    { "冷静局", "宜观察，忌冲动全下" },
    { "收割局", "宜价值下注，忌慢打" },
    { "翻盘局", "宜短码推全下，忌犹豫" },
    { "佛系局", "宜弃牌养生，忌参与大池" },
    { "猎手局", "宜抓诈唬，忌被反抓" },
};

typedef struct { const char *text; int points; } mission_t;
static const mission_t MISSIONS[] = {
    { "诈唬一次并成功", 10 },
    { "用弱牌赢下一个底池", 15 },
    { "抓到一次诈唬", 15 },
    { "用同花连张赢一手", 10 },
    { "连续弃牌五手不参与", 5 },
    { "河牌价值下注被跟注", 10 },
    { "用七二赢下一手", 20 },
    { "让对手弃掉一手强牌", 15 },
    { "翻牌前加注三次", 5 },
    { "摊牌赢下最大底池", 10 },
};

/* ---------- state ---------- */

typedef struct {
    int buyins, checks, raises, folds, score, streak;
} poker_state_t;

static poker_state_t s_st;
/* One table session (V1.0.11): long-press Pikachu starts, long-press
 * again ends into settlement. Persisted separately from the counts
 * blob so older firmware state still loads. Elapsed seconds are
 * banked on every save; after a restart an active session resumes
 * from the banked total (powered-off time is not counted). */
typedef struct { int active; int elapsed_s; } poker_session_t;
static poker_session_t s_sess;
static int64_t s_sess_start_us;   /* esp_timer base for this boot */
static bool s_loaded;
static bool s_open;
static bool s_amb_enabled = true;   /* V1.0.38, NVS "amb_on" */
static bool s_fortune_next = true;   /* draws alternate fortune / mission */
static int s_pending_points;         /* mission awaiting completion */
static int s_last_line[3] = { -1, -1, -1 };

static lv_obj_t *s_root, *s_pika, *s_ring, *s_card, *s_card_hint;
static lv_obj_t *s_status;
static lv_obj_t *s_amb_dot;   /* V1.0.38 ambience indicator */
static lv_obj_t *s_clock_l, *s_clock_r;   /* V1.0.19: now | session elapsed */
static char s_clock_l_shown[16], s_clock_r_shown[16];
static int s_counts_shown[3] = { -1, -1, -1 };
static int64_t s_wake_at_us;
static lv_obj_t *s_btn_label[3];
static int s_status_min = -1;
static lv_obj_t *s_reveal;          /* draw result, only while it matters */
static int64_t s_reveal_until;      /* auto-hide deadline, 0: tap to close */
static lv_obj_t *s_settle, *s_settle_text, *s_reset_btn, *s_buyin_btn;
static lv_timer_t *s_timer;
static atomic_bool s_ota_suspended;
/* V1.0.38 ambience summary (defined with the sensing section). */
static atomic_int s_amb_lively_n, s_amb_burst_n, s_amb_longest_silence_s;
static void amb_start(void);
static void amb_stop(void);
static bool s_amb_keep_summary;
static void amb_dot_refresh(void);
static void amb_tick_ui(void);
static int s_w, s_h;
static int s_pika_y;

static void state_load(void)
{
    if (s_loaded) {
        return;
    }
    s_loaded = true;
    nvs_handle_t nvs;
    if (nvs_open("poker", NVS_READONLY, &nvs) == ESP_OK) {
        size_t n = sizeof(s_st);
        nvs_get_blob(nvs, "state", &s_st, &n);
        uint8_t amb_on = 1;
        if (nvs_get_u8(nvs, "amb_on", &amb_on) == ESP_OK) {
            s_amb_enabled = amb_on != 0;
        }
        n = sizeof(s_sess);
        if (nvs_get_blob(nvs, "session", &s_sess, &n) == ESP_OK &&
            s_sess.active) {
            s_sess_start_us = esp_timer_get_time() -
                              (int64_t)s_sess.elapsed_s * 1000000LL;
        }
        nvs_close(nvs);
    }
}

static int session_elapsed_s(void)
{
    if (!s_sess.active) {
        return s_sess.elapsed_s;
    }
    int64_t s = (esp_timer_get_time() - s_sess_start_us) / 1000000LL;
    return s > 0 ? (int)s : 0;
}

static void state_save(void)
{
    if (s_sess.active) {
        s_sess.elapsed_s = session_elapsed_s();   /* bank progress */
    }
    nvs_handle_t nvs;
    if (nvs_open("poker", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_blob(nvs, "state", &s_st, sizeof(s_st));
        nvs_set_blob(nvs, "session", &s_sess, sizeof(s_sess));
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

/* V1.0.17: rapid taps must not each synchronously commit NVS on the
 * LVGL task -- a flash erase/write disables cache while the PSRAM-stack
 * audio/TTS workers and DMA are live, and a burst of taps stacked those
 * windows back to back (probabilistic restarts on Check spam). Counts
 * live in RAM; the flip timer flushes at most every 3 s, and page
 * close / session transitions still save immediately. */
static bool s_save_dirty;
static int64_t s_save_due_us;

static void state_save_soon(void)
{
    s_save_dirty = true;
    if (!s_save_due_us) {
        s_save_due_us = esp_timer_get_time() + 3000000LL;
    }
}

static void state_save_flush(void)
{
    if (s_save_dirty) {
        s_save_dirty = false;
        s_save_due_us = 0;
        state_save();
    }
}

static const lv_font_t *poker_font(void)
{
#if CONFIG_MUSE_CJK_FONT_NOTO
    LV_FONT_DECLARE(muse_font_cjk_noto_24)
    static lv_font_t font;
    if (!font.get_glyph_dsc) {
        font = lv_font_montserrat_20;
        font.line_height = 30;
        font.base_line = 6;
        font.fallback = &muse_font_cjk_noto_24;
    }
    return &font;
#else
    return &lv_font_montserrat_20;
#endif
}

static lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, uint32_t color,
                       const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    muse_theme_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, text);
    lv_obj_remove_flag(l, LV_OBJ_FLAG_CLICKABLE);
    return l;
}

/* Status line (V1.0.11): one small line between Pikachu and the
 * buttons -- not started, or the running session length. Counts live
 * inside the buttons themselves. */
static void refresh_counts(void)
{
    static const char *const icons[3] = {
        LV_SYMBOL_OK, LV_SYMBOL_CHARGE, LV_SYMBOL_CLOSE
    };
    static const char *const names[3] = { "Check", "Raise", "Fold" };
    const int counts[3] = { s_st.checks, s_st.raises, s_st.folds };
    for (int i = 0; i < 3; i++) {
        /* V1.0.19: only on change. Setting the same text every 100 ms
         * tick churned label allocations and invalidated the buttons
         * ten times a second -- heap fragmentation that met the wake
         * full redraw as a crash. */
        if (s_btn_label[i] && counts[i] != s_counts_shown[i]) {
            s_counts_shown[i] = counts[i];
            char buf[40];
            snprintf(buf, sizeof(buf), "%s\n%s\n%d 次",
                     icons[i], names[i], counts[i]);
            lv_label_set_text(s_btn_label[i], buf);
        }
    }
}

/* Dual timers flanking Pikachu (V1.0.19): left the wall clock,
 * right this session's elapsed. String-gated, so the 100 ms tick
 * only touches LVGL when a second actually rolls. */
static void refresh_clocks(void)
{
    if (!s_clock_l || !s_clock_r) {
        return;
    }
    char buf[16];
    struct tm tm;
    if (muse_clock_local(&tm)) {
        snprintf(buf, sizeof(buf), "%02d:%02d", tm.tm_hour, tm.tm_min);
    } else {
        snprintf(buf, sizeof(buf), "--:--");
    }
    if (strcmp(buf, s_clock_l_shown) != 0) {
        strcpy(s_clock_l_shown, buf);
        lv_label_set_text(s_clock_l, buf);
    }
    int s = session_elapsed_s();
    if (s >= 3600) {
        snprintf(buf, sizeof(buf), "%d:%02d:%02d", s / 3600, s / 60 % 60, s % 60);
    } else {
        snprintf(buf, sizeof(buf), "%02d:%02d", s / 60, s % 60);
    }
    if (strcmp(buf, s_clock_r_shown) != 0) {
        strcpy(s_clock_r_shown, buf);
        lv_label_set_text(s_clock_r, buf);
    }
}

static void refresh_status(void)
{
    refresh_clocks();
    refresh_counts();
    if (!s_status || s_status_min == -3) {
        return;   /* V1.0.38: ambience transient owns the line */
    }
    if (!s_sess.active) {
        int want = s_sess.elapsed_s > 0 ? 1 : 0;
        if (s_status_min != want) {   /* string-gated: no per-tick churn */
            s_status_min = want;
            lv_label_set_text(s_status, want
                              ? "已结束，长按再来一场" : "长按皮卡丘开始");
        }
        return;
    }
    /* V1.0.20: no "进行中 X分钟" -- the right-hand timer already
     * says it. The status line only prompts while not running. */
    if (s_status_min != -2) {
        s_status_min = -2;
        lv_label_set_text(s_status, "");
    }
}

/* The reveal card (V1.0.7): fortune/mission results show big and
 * briefly over the ring layout instead of occupying the page. A
 * mission stays until tapped (tap = complete); a fortune fades. */
static void show_reveal(const char *title, const char *hint, bool tap_close)
{
    lv_label_set_text(s_card, title);
    lv_label_set_text(s_card_hint, hint);
    lv_obj_remove_flag(s_reveal, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_reveal);
    s_reveal_until = tap_close ? 0 : esp_timer_get_time() + 6000000LL;
}

static void hide_reveal(void)
{
    lv_obj_add_flag(s_reveal, LV_OBJ_FLAG_HIDDEN);
    s_reveal_until = 0;
}

/* ---------- sound + speech worker ---------- */

enum { TONE_NONE, TONE_CHECK, TONE_RAISE, TONE_FOLD, TONE_CHARGE,
       TONE_REVEAL, TONE_SETTLE };

typedef struct {
    int tone;
    int word;            /* V1.0.17: offline action word 0/1/2, -1 none */
    unsigned gen;        /* V1.0.18: pre-emption generation */
    char text[192];
} job_t;

/* V1.0.18: every new tap (and every talk press / page close) bumps the
 * generation. The worker checks it between 20 ms audio chunks and
 * between MP3 frames, so stale tone/word/emotion playback stops at
 * once instead of finishing behind the newest tap -- that queueing
 * was the "half-beat late" word when switching buttons, and a poker
 * emotion line still holding the speaker/TTS when the user went home
 * and pressed talk. */
static atomic_uint s_gen;
static atomic_bool s_poker_tts;   /* poker owns the shared TTS worker */

static bool job_stale(unsigned gen)
{
    if (gen != atomic_load(&s_gen)) {
        return true;
    }
    muse_mode_t mode = muse_state_mode(NULL);
    return mode == MUSE_MODE_LISTENING || mode == MUSE_MODE_SPEAKING;
}

void muse_poker_preempt(void)
{
    atomic_fetch_add(&s_gen, 1);
    if (atomic_load(&s_poker_tts)) {
        muse_tts_cancel();   /* conversation TTS is never cancelled here */
    }
}

#include "muse_poker_words.inc"
#include "muse_poker_ambience.inc"   /* V1.0.38 offline ambience lines */

/* 0/1/2 action words; 3/4 burst lines; 5/6 long-quiet lines. All
 * embedded mu-law: instant, offline, no TTS network delay. */
static const uint8_t *const WORD_DATA[7] = {
    WORD_CHECK, WORD_RAISE, WORD_FOLD,
    AMB_BURST0, AMB_BURST1, AMB_QUIET0, AMB_QUIET1
};
static const size_t WORD_LEN[7] = {
    sizeof(WORD_CHECK), sizeof(WORD_RAISE), sizeof(WORD_FOLD),
    sizeof(AMB_BURST0), sizeof(AMB_BURST1),
    sizeof(AMB_QUIET0), sizeof(AMB_QUIET1)
};

/* V1.0.38: poker-owned playback, so ambience sensing can exclude
 * the badge's own voice from the table's volume features. */
static atomic_bool s_poker_playing;
static atomic_llong s_play_until_us;
static atomic_llong s_last_action_us;

/* G.711 mu-law decode, one embedded word straight to the speaker:
 * no network, no synthesis, no allocation -- instant and offline. */
static void play_word(int word, unsigned gen)
{
    if (word < 0 || word > 6 || !muse_settings_speaker_on() ||
        muse_settings_volume() <= 0) {
        return;
    }
    static int16_t buf[320];
    const uint8_t *data = WORD_DATA[word];
    size_t len = WORD_LEN[word];
    for (size_t off = 0; off < len;) {
        if (job_stale(gen)) {
            return;   /* a newer tap / talk press takes the speaker now */
        }
        size_t chunk = len - off < 320 ? len - off : 320;
        for (size_t i = 0; i < chunk; i++) {
            int u = ~data[off + i] & 0xff;
            int t = ((u & 0x0f) << 3) + 0x84;
            t <<= (u & 0x70) >> 4;
            buf[i] = (int16_t)((u & 0x80) ? (0x84 - t) : (t - 0x84));
        }
        muse_audio_write(buf, chunk);
        off += chunk;
    }
    muse_audio_write_end();
}

static QueueHandle_t s_queue;

static void play_notes(const float *freqs, const int *durs_ms, int n,
                       float gain, bool square, unsigned gen)
{
    static int16_t buf[320];
    for (int k = 0; k < n; k++) {
        int total = MUSE_AUDIO_RATE * durs_ms[k] / 1000;
        float phase = 0;
        for (int done = 0; done < total;) {
            if (job_stale(gen)) {
                return;
            }
            int chunk = total - done < 320 ? total - done : 320;
            for (int i = 0; i < chunk; i++) {
                float x = (float)(done + i) / total;
                phase += 2.0f * (float)M_PI * freqs[k] / MUSE_AUDIO_RATE;
                float env = (x < 0.08f ? x / 0.08f : 1.0f) * (1.0f - x * x);
                float s = sinf(phase) + 0.25f * sinf(2.0f * phase);
                if (square) {
                    s += 0.18f * sinf(3.0f * phase) + 0.1f * sinf(5.0f * phase);
                }
                buf[i] = (int16_t)(s * env * gain);
            }
            muse_audio_write(buf, chunk);
            done += chunk;
        }
    }
    muse_audio_write_end();
}

static void play_tone(int tone, unsigned gen)
{
    switch (tone) {
    case TONE_CHECK: {   /* two soft knocks */
        static const float f[] = { 392.0f, 392.0f };
        static const int d[] = { 90, 130 };
        play_notes(f, d, 2, 5200.0f, false, gen);
        break;
    }
    case TONE_RAISE: {   /* rising electric arpeggio */
        static const float f[] = { 659.3f, 880.0f, 1318.5f, 1760.0f };
        static const int d[] = { 70, 70, 70, 160 };
        play_notes(f, d, 4, 6400.0f, true, gen);
        break;
    }
    case TONE_FOLD: {    /* gentle falling line */
        static const float f[] = { 523.3f, 392.0f, 329.6f };
        static const int d[] = { 140, 140, 220 };
        play_notes(f, d, 3, 4600.0f, false, gen);
        break;
    }
    case TONE_CHARGE: {  /* charging shuffle */
        static const float f[] = { 440.0f, 554.4f, 659.3f };
        static const int d[] = { 60, 60, 60 };
        play_notes(f, d, 3, 4200.0f, true, gen);
        break;
    }
    case TONE_REVEAL: {  /* fanfare */
        static const float f[] = { 523.3f, 659.3f, 784.0f, 1046.5f };
        static const int d[] = { 90, 90, 90, 240 };
        play_notes(f, d, 4, 6200.0f, false, gen);
        break;
    }
    case TONE_SETTLE: {
        static const float f[] = { 784.0f, 659.3f, 523.3f, 784.0f };
        static const int d[] = { 120, 120, 120, 300 };
        play_notes(f, d, 4, 5600.0f, false, gen);
        break;
    }
    default:
        break;
    }
}

/* Speak through the TTS relay: fetch MP3 (muse_tts), decode with minimp3,
 * linear-resample to the speaker's 16 kHz, write out. Any failure just
 * ends the speech; the animation and tone already landed. */
static void speak(const char *text, unsigned gen)
{
    if (!text[0] || !muse_tts_configured() || !muse_settings_speaker_on() ||
        muse_settings_volume() <= 0) {
        return;
    }
    if (!muse_tts_start(text)) {
        ESP_LOGI(TAG, "tts busy/unavailable, skipping speech");
        return;
    }
    atomic_store(&s_poker_tts, true);
    static mp3dec_t *dec;
    static int16_t *pcm;
    static uint8_t *mp3;
    if (!dec || !pcm || !mp3) {   /* V1.0.15: partial failure must retry, not deref NULL */
        if (!dec) dec = heap_caps_malloc(sizeof(mp3dec_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!pcm) pcm = heap_caps_malloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t),
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!mp3) mp3 = heap_caps_malloc(32768, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!dec || !pcm || !mp3) {
            muse_tts_cancel();
            atomic_store(&s_poker_tts, false);
            return;
        }
    }
    mp3dec_init(dec);
    size_t mp3_len = 0;
    bool ended = false;
    /* Match the widened first-byte window: slow synthesis must not be
     * cut off, and the worker must not be left RUNNING behind us. */
    int64_t deadline = esp_timer_get_time() + 40 * 1000000LL;
    while (esp_timer_get_time() < deadline) {
        /* V1.0.17: a newer tap (or a live voice turn) pre-empts the
         * emotion line at once. The offline word already landed; the
         * synthesised tail must never hold the worker -- and the
         * speaker -- hostage through a burst of taps. */
        if (job_stale(gen) ||
            (s_queue && uxQueueMessagesWaiting(s_queue) > 0)) {
            break;
        }
        if (!ended && mp3_len < 32768 - 8192) {
            int state = 0;
            size_t n = muse_tts_poll(mp3 + mp3_len, 8192, &state);
            mp3_len += n;
            if (state != 0) {
                ended = true;   /* done, or failed: play what arrived */
            }
            if (n == 0 && !ended) {
                vTaskDelay(pdMS_TO_TICKS(30));
            }
        }
        size_t hold = ended ? 0 : 2048;   /* minimp3 wants the next header */
        size_t off = 0;
        bool progressed = false;
        while (mp3_len - off > hold) {
            if (job_stale(gen)) {
                off = mp3_len;   /* drop the tail: speaker changes hands */
                ended = true;
                break;
            }
            mp3dec_frame_info_t info;
            int samples = mp3dec_decode_frame(dec, mp3 + off, mp3_len - off,
                                              pcm, &info);
            if (!info.frame_bytes) {
                if (ended) {
                    off = mp3_len;
                }
                break;
            }
            off += info.frame_bytes;
            progressed = true;
            if (!samples || info.hz <= 0) {
                continue;
            }
            if (info.channels == 2) {
                for (int i = 0; i < samples; i++) {
                    pcm[i] = (pcm[2 * i] + pcm[2 * i + 1]) / 2;
                }
            }
            /* Linear resample info.hz -> 16 kHz in place from the end is
             * unsafe when upsampling; use a small static output buffer. */
            static int16_t out[4096];
            int out_n = (int)((int64_t)samples * MUSE_AUDIO_RATE / info.hz);
            if (out_n > 4096) {
                out_n = 4096;
            }
            for (int i = 0; i < out_n; i++) {
                float pos = (float)i * info.hz / MUSE_AUDIO_RATE;
                int i0 = (int)pos;
                float frac = pos - i0;
                int i1 = i0 + 1 < samples ? i0 + 1 : i0;
                out[i] = (int16_t)(pcm[i0] * (1.0f - frac) + pcm[i1] * frac);
            }
            muse_audio_write(out, out_n);
        }
        if (off) {
            memmove(mp3, mp3 + off, mp3_len - off);
            mp3_len -= off;
        }
        if (ended && (mp3_len == 0 || !progressed)) {
            break;
        }
        if (!ended && mp3_len >= 32768 - 8192 && !progressed) {
            break;   /* buffer full and undecodable: give up quietly */
        }
    }
    muse_tts_cancel();
    atomic_store(&s_poker_tts, false);
    /* V1.0.18: never wait for the fetch worker to drain here. The
     * V1.0.17 wait_idle(3000) kept this worker -- and therefore the
     * next button's offline word -- blocked up to 3 s behind a
     * cancelled synthesis; that was the half-beat (and worse) delay
     * when switching buttons. Cancel is enough: a later emotion line
     * simply finds the TTS worker busy and skips, and the
     * conversation path retries while it drains. */
    muse_audio_write_end();
}

static void worker(void *arg)
{
    (void)arg;
    job_t job;
    for (;;) {
        if (xQueueReceive(s_queue, &job, portMAX_DELAY) == pdTRUE) {
            muse_mode_t mode = muse_state_mode(NULL);
            if (mode == MUSE_MODE_LISTENING || mode == MUSE_MODE_SPEAKING) {
                continue;   /* a voice turn owns the speaker now */
            }
            /* V1.0.18: the offline word first, immediately -- the tone
             * used to play 220-500 ms ahead of it. With a word, the
             * tone is redundant and skipped. */
            atomic_store(&s_poker_playing, true);
            if (job.word >= 0) {
                play_word(job.word, job.gen);
            } else {
                play_tone(job.tone, job.gen);
            }
            atomic_store(&s_play_until_us, esp_timer_get_time() + 300000LL);
            atomic_store(&s_poker_playing, false);
            /* Emotion line only after the tapping settles (500 ms
             * quiet): a burst or a button switch never starts a
             * synthesis that then has to be pre-empted, and the word
             * path never queues behind one. */
            bool settled = !job_stale(job.gen) &&
                           uxQueueMessagesWaiting(s_queue) == 0;
            for (int i = 0; settled && i < 20; i++) {
                vTaskDelay(pdMS_TO_TICKS(25));
                settled = !job_stale(job.gen) &&
                          uxQueueMessagesWaiting(s_queue) == 0;
            }
            if (settled) {
                atomic_store(&s_poker_playing, true);
                speak(job.text, job.gen);
                atomic_store(&s_play_until_us,
                             esp_timer_get_time() + 300000LL);
                atomic_store(&s_poker_playing, false);
            }
        }
    }
}

/* Latest feedback wins: a rapid second tap replaces a queued first one. */
static void feedback_word(int tone, int word, const char *text)
{
    if (atomic_load(&s_ota_suspended)) {
        return;   /* OTA episode: no new tone/TTS jobs */
    }
    muse_mode_t mode = muse_state_mode(NULL);
    if (mode == MUSE_MODE_LISTENING || mode == MUSE_MODE_SPEAKING) {
        return;   /* never fight a live voice turn for the speaker */
    }
    if (!s_queue) {
        s_queue = xQueueCreate(1, sizeof(job_t));
        if (!s_queue ||
            xTaskCreateWithCaps(worker, "muse_poker", 16384, /* V1.0.22: abort in worker after poker start; 8K PSRAM stack was tight for tone+TTS decode+audio chain */ NULL, 4, NULL,
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            ESP_LOGW(TAG, "poker audio worker unavailable");
            if (s_queue) { vQueueDelete(s_queue); s_queue = NULL; }   /* allow retry */
            return;
        }
    }
    job_t job = { .tone = tone, .word = word,
                  .gen = atomic_fetch_add(&s_gen, 1) + 1 };
    snprintf(job.text, sizeof(job.text), "%s", text ? text : "");
    xQueueOverwrite(s_queue, &job);
}

static void feedback(int tone, const char *text)
{
    feedback_word(tone, -1, text);
}

/* ---------- Pikachu pixel face ---------- */

static const char *const PIKA_MAP[] = {
    "B..................B",
    "BB................BB",
    "BYB..............BYB",
    "BYYB............BYYB",
    ".BYYB..........BYYB.",
    "..BYYBBBBBBBBBBYYB..",
    "...BYYYYYYYYYYYYB...",
    "..BYYYYYYYYYYYYYYB..",
    "..BYYBBYYYYYYBBYYB..",
    "..BYYBBYYYYYYBBYYB..",
    "..BYYYYYYBBYYYYYYB..",
    "..BRRYYYYYYYYYYRRB..",
    "..BRRRYYYYYYYYRRRB..",
    "...BYYYYYYYYYYYYB...",
    "....BBBBBBBBBBBB....",
};
#define PIKA_W 20
#define PIKA_H 15
#define PIKA_SCALE 7

static lv_image_dsc_t s_pika_dsc;
static uint16_t s_pika_buf[PIKA_W * PIKA_SCALE * PIKA_H * PIKA_SCALE];

static uint16_t rgb565(uint32_t rgb)
{
    return (uint16_t)(((rgb >> 19) & 0x1f) << 11 | ((rgb >> 10) & 0x3f) << 5 |
                      ((rgb >> 3) & 0x1f));
}

static void pika_build_image(void)
{
    for (int y = 0; y < PIKA_H; y++) {
        for (int x = 0; x < PIKA_W; x++) {
            uint32_t c;
            switch (PIKA_MAP[y][x]) {
            case 'Y': c = 0xffd23c; break;
            case 'B': c = 0x1a1a22; break;
            case 'R': c = 0xe5484d; break;
            default:  c = COLOR_BG; break;
            }
            for (int dy = 0; dy < PIKA_SCALE; dy++) {
                for (int dx = 0; dx < PIKA_SCALE; dx++) {
                    s_pika_buf[(y * PIKA_SCALE + dy) * PIKA_W * PIKA_SCALE +
                               x * PIKA_SCALE + dx] = rgb565(c);
                }
            }
        }
    }
    s_pika_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_pika_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_pika_dsc.header.w = PIKA_W * PIKA_SCALE;
    s_pika_dsc.header.h = PIKA_H * PIKA_SCALE;
    s_pika_dsc.header.stride = PIKA_W * PIKA_SCALE * 2;
    s_pika_dsc.data_size = sizeof(s_pika_buf);
    s_pika_dsc.data = (const uint8_t *)s_pika_buf;
}

/* ---------- animations ---------- */

static void anim_y(void *obj, int32_t v) { lv_obj_set_y(obj, v); }
static void anim_opa(void *obj, int32_t v) { lv_obj_set_style_opa(obj, v, 0); }

static void pika_react(int kind)   /* 0 check, 1 raise, 2 fold */
{
    static const uint32_t ring_colors[3] = { 0x35b57a, 0xffc93c, 0x5b8dd9 };
    muse_theme_set_style_border_color(s_ring, lv_color_hex(ring_colors[kind]), 0);
    lv_anim_delete(s_pika, anim_y);
    lv_anim_delete(s_ring, anim_opa);
    lv_obj_set_style_opa(s_ring, LV_OPA_COVER, 0);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_pika);
    lv_anim_set_exec_cb(&a, anim_y);
    if (kind == 1) {          /* raise: jump up twice, fast */
        lv_anim_set_values(&a, s_pika_y, s_pika_y - 26);
        lv_anim_set_duration(&a, 140);
        lv_anim_set_playback_duration(&a, 140);
        lv_anim_set_repeat_count(&a, 2);
    } else if (kind == 0) {   /* check: one slow nod */
        lv_anim_set_values(&a, s_pika_y, s_pika_y + 8);
        lv_anim_set_duration(&a, 320);
        lv_anim_set_playback_duration(&a, 320);
    } else {                  /* fold: sink and settle */
        lv_anim_set_values(&a, s_pika_y, s_pika_y + 14);
        lv_anim_set_duration(&a, 420);
        lv_anim_set_playback_duration(&a, 420);
    }
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
    lv_anim_start(&a);

    lv_anim_t r;
    lv_anim_init(&r);
    lv_anim_set_var(&r, s_ring);
    lv_anim_set_exec_cb(&r, anim_opa);
    lv_anim_set_values(&r, LV_OPA_COVER, LV_OPA_40);
    lv_anim_set_duration(&r, kind == 1 ? 180 : 600);
    lv_anim_set_playback_duration(&r, kind == 1 ? 180 : 600);
    lv_anim_set_repeat_count(&r, kind == 1 ? 3 : 1);
    lv_anim_start(&r);
}

/* ---------- actions ---------- */

static const char *pick_line(int kind)
{
    static const char *const *const tables[3] = {
        LINES_CHECK, LINES_RAISE, LINES_FOLD
    };
    static const int counts[3] = {
        sizeof(LINES_CHECK) / sizeof(char *),
        sizeof(LINES_RAISE) / sizeof(char *),
        sizeof(LINES_FOLD) / sizeof(char *),
    };
    int i = esp_random() % counts[kind];
    if (i == s_last_line[kind]) {
        i = (i + 1) % counts[kind];
    }
    s_last_line[kind] = i;
    return tables[kind][i];
}

static void on_action(lv_event_t *e)
{
    if (muse_ui_touch_swiped()) {
        return;   /* a page swipe starting on a button is not a tap */
    }
    /* V1.0.17 debounce: touch bounce / double-fired CLICKED events
     * inside 100 ms are one tap, not two counts and two audio jobs. */
    int64_t now_us = esp_timer_get_time();
    if (now_us - atomic_load(&s_last_action_us) < 100000LL) {
        return;
    }
    atomic_store(&s_last_action_us, now_us);
    int kind = (int)(intptr_t)lv_event_get_user_data(e);
    state_load();
    if (!s_sess.active) {
        /* Not started: prompt instead of silently counting a stray tap. */
        show_reveal("还没开始", "长按皮卡丘开始一场", false);
        feedback(TONE_CHECK, "长按皮卡丘开始");
        return;
    }
    if (kind == 0) {
        s_st.checks++;
    } else if (kind == 1) {
        s_st.raises++;
        s_st.streak++;
    } else {
        s_st.folds++;
        s_st.streak = 0;
    }
    state_save_soon();   /* V1.0.17: no flash commit per tap */
    refresh_status();
    pika_react(kind);
    if (muse_board->buzz && muse_settings_haptics()) {
        muse_board->buzz(kind == 1 ? 90 : 40, kind == 1 ? 80 : 50);
    }
    static const int tones[3] = { TONE_CHECK, TONE_RAISE, TONE_FOLD };
    /* V1.0.17: the action word itself is embedded audio, played
     * locally at once (offline, no synthesis); only the emotion
     * line still goes through the TTS relay, and a newer tap
     * pre-empts it. */
    muse_crashlog_event(kind == 0 ? "poker check" : kind == 1 ? "poker raise" : "poker fold");
    feedback_word(tones[kind], kind, pick_line(kind));
}

static void on_card_tap(lv_event_t *e)
{
    (void)e;
    if (muse_ui_touch_swiped()) {
        return;
    }
    if (s_pending_points <= 0) {
        hide_reveal();   /* a fortune card: tap just dismisses it */
        return;
    }
    state_load();
    s_st.score += s_pending_points;
    char buf[96];
    snprintf(buf, sizeof(buf), "任务完成，加%d分", s_pending_points);
    s_pending_points = 0;
    state_save_soon();   /* V1.0.19: no sync flash commit in a tap handler */
    refresh_status();
    hide_reveal();
    pika_react(1);
    feedback(TONE_REVEAL, buf);
}

static int64_t s_buyin_confirm_until;
static int64_t s_buyin_long_at;
static const char *style_name(void);
static void settle_text_refresh(void)
{
    if (!s_settle_text) {
        return;
    }
    int total = s_st.checks + s_st.raises + s_st.folds;
    int mins = session_elapsed_s() / 60;
    char buf[384];
    int lively = atomic_load(&s_amb_lively_n) + atomic_load(&s_amb_burst_n);
    int silence = atomic_load(&s_amb_longest_silence_s);
    snprintf(buf, sizeof(buf),
             "今晚风格 %s  时长 %d分\nCheck %d (%d%%)  Raise %d (%d%%)\n"
             "Fold %d (%d%%)\n任务分 %d  买入 %d 次\n"
             "气氛 热闹 %d 次  最长沉默 %d分%02d秒",
             style_name(), mins,
             s_st.checks, total ? s_st.checks * 100 / total : 0,
             s_st.raises, total ? s_st.raises * 100 / total : 0,
             s_st.folds, total ? s_st.folds * 100 / total : 0,
             s_st.score, s_st.buyins, lively, silence / 60, silence % 60);
    lv_label_set_text(s_settle_text, buf);
}

/* Buy-in lives on the settlement panel now (V1.0.8), reached by
 * long-pressing Pikachu: tap +1, long-press twice clears. */
static void on_buyin(lv_event_t *e)
{
    if (muse_ui_touch_swiped() ||
        esp_timer_get_time() - s_buyin_long_at < 1000000LL) {
        return;   /* the release after a long-press is not a buy-in */
    }
    state_load();
    s_st.buyins++;
    state_save_soon();
    settle_text_refresh();
    feedback(TONE_CHECK, "买入加一");
    (void)e;
}

static void on_buyin_long(lv_event_t *e)
{
    (void)e;
    int64_t now = esp_timer_get_time();
    s_buyin_long_at = now;
    if (now < s_buyin_confirm_until) {
        state_load();
        s_st.buyins = 0;
        state_save_soon();
        settle_text_refresh();
        s_buyin_confirm_until = 0;
        lv_label_set_text(lv_obj_get_child(s_buyin_btn, 0), "买入+1");
        feedback(TONE_FOLD, "买入已清零");
    } else {
        s_buyin_confirm_until = now + 3000000LL;
        lv_label_set_text(lv_obj_get_child(s_buyin_btn, 0), "再长按清零");
    }
}

static const char *style_name(void)
{
    int total = s_st.checks + s_st.raises + s_st.folds;
    if (total < 5) {
        return "热身中";
    }
    if (s_st.raises * 2 > total) {
        return "激进派";
    }
    if (s_st.folds * 2 > total) {
        return "稳健派";
    }
    if (s_st.checks * 2 > total) {
        return "控池派";
    }
    return "均衡派";
}

static int64_t s_pika_long_at;

/* Long-press Pikachu (V1.0.11): start a session, or end the running
 * one into settlement. A short tap only views settlement / buy-in. */
static void on_pika_long(lv_event_t *e);
static void on_settle(lv_event_t *e)
{
    (void)e;
    if (muse_ui_touch_swiped()) {
        return;
    }
    state_load();
    muse_crashlog_event("poker settle view");
    settle_text_refresh();
    lv_label_set_text(lv_obj_get_child(s_buyin_btn, 0), "买入+1");
    lv_label_set_text(lv_obj_get_child(s_reset_btn, 0), "New game");
    lv_obj_remove_flag(s_settle, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_settle);
    char spoken[320];
    snprintf(spoken, sizeof(spoken),
             "结算。本场%d分钟，今晚风格%s。过牌%d次，加注%d次，弃牌%d次。"
             "任务分%d分，买入%d次。", session_elapsed_s() / 60,
             style_name(), s_st.checks,
             s_st.raises, s_st.folds, s_st.score, s_st.buyins);
    feedback(TONE_SETTLE, spoken);
}

static void on_pika_long(lv_event_t *e)
{
    (void)e;
    if (muse_ui_touch_swiped()) {
        return;
    }
    /* V1.0.20: end -> start in quick succession crashed: the settle
     * panel stayed up over Pikachu, its long settle speech was still
     * fetching, and the new game's feedback + the deferred NVS flush
     * landed on top. Guard the toggle, pre-empt the old speech, and
     * take the panel down before starting. */
    static int64_t s_toggle_at;
    int64_t now_us = esp_timer_get_time();
    if (now_us - s_toggle_at < 800000LL) {
        return;
    }
    s_toggle_at = now_us;
    s_pika_long_at = now_us;
    muse_poker_preempt();
    state_load();
    if (!s_sess.active) {
        if (s_settle) {
            lv_obj_add_flag(s_settle, LV_OBJ_FLAG_HIDDEN);
        }
        int buyins = s_st.buyins;   /* a pre-session buy-in still counts */
        memset(&s_st, 0, sizeof(s_st));
        s_st.buyins = buyins;
        s_pending_points = 0;
        s_fortune_next = true;
        s_sess.active = 1;
        s_sess.elapsed_s = 0;
        s_sess_start_us = esp_timer_get_time();
        s_status_min = -1;
        muse_crashlog_event("poker start");
        state_save_soon();
        hide_reveal();
        refresh_status();
        pika_react(1);
        feedback(TONE_REVEAL, "新局开始，祝好运");
        amb_start();   /* V1.0.38: sensing follows the game */
    } else {
        s_sess.elapsed_s = session_elapsed_s();
        s_sess.active = 0;
        amb_stop();    /* summary kept for the settlement panel */
        muse_crashlog_event("poker end");
        state_save_soon();
        refresh_status();
        on_settle(NULL);   /* panel + spoken report */
    }
}

static void on_pika_tap(lv_event_t *e)
{
    (void)e;
    if (esp_timer_get_time() - s_pika_long_at < 1000000LL) {
        return;   /* release after the long-press is not a tap */
    }
    on_settle(NULL);   /* view settlement / adjust buy-in, session runs on */
}

static void on_settle_back(lv_event_t *e)
{
    (void)e;
    lv_obj_add_flag(s_settle, LV_OBJ_FLAG_HIDDEN);
}

static int64_t s_reset_confirm_until;

static void on_reset(lv_event_t *e)
{
    (void)e;
    int64_t now = esp_timer_get_time();
    if (now < s_reset_confirm_until) {
        /* V1.0.19 New Game crash: this used to state_save() -- a
         * synchronous NVS commit on the LVGL task -- while the settle
         * TTS from tapping Pikachu was still synthesising/playing on
         * PSRAM-stack workers. Flash erase disables cache; that
         * concurrency is the same one behind the Check-spam restarts.
         * Pre-empt the audio, clear in RAM, save debounced. */
        muse_crashlog_event("poker new game");
        muse_poker_preempt();
        amb_stop();
        atomic_store(&s_amb_lively_n, 0);
        atomic_store(&s_amb_burst_n, 0);
        atomic_store(&s_amb_longest_silence_s, 0);
        memset(&s_st, 0, sizeof(s_st));
        memset(&s_sess, 0, sizeof(s_sess));
        s_pending_points = 0;
        s_status_min = -1;
        state_save_soon();
        refresh_status();
        hide_reveal();
        lv_obj_add_flag(s_settle, LV_OBJ_FLAG_HIDDEN);
        s_reset_confirm_until = 0;
        feedback(TONE_REVEAL, "新局开始，祝好运");
    } else {
        s_reset_confirm_until = now + 3000000LL;
        lv_label_set_text(lv_obj_get_child(s_reset_btn, 0), "再点一次确认清零");
    }
}

/* ---------- ambience sensing (V1.0.38) ----------
 * While a session runs, the table's mood is sensed from volume /
 * silence / rhythm features computed on device. No audio is saved,
 * transcribed or uploaded: the tap (fed from the voice task's idle
 * capture, copy-and-return) reduces each 20 ms chunk to numbers and
 * discards it; a small PSRAM-stack task turns 1 s aggregates into a
 * mood state; the LVGL tick applies reactions with cooldowns.
 * Memory: 4 KB PSRAM stack + a 16-deep aggregate queue + ~15 s of
 * aggregates; statics ride muse_poker's extram bss. Internal RAM
 * cost is the task TCB only. */

enum amb_state { AMB_STEADY, AMB_LIVELY, AMB_BURST, AMB_QUIET,
                 AMB_LONGQUIET, AMB_COOLING };

typedef struct { float mean_db, peak_db, active_ratio; } amb_agg_t;

static atomic_bool s_amb_active, s_amb_paused;
static atomic_int s_amb_pending;          /* -1 none, else amb_state */
static atomic_uint s_amb_gen;             /* bump: task resets features */
static atomic_llong s_amb_heartbeat_us;
static QueueHandle_t s_amb_queue;
static int64_t s_amb_status_until;        /* LVGL task only */
static int64_t s_amb_last_text_us, s_amb_last_voice_us;
static int s_amb_line_flip;

bool muse_poker_ambient_active(void)
{
    return atomic_load(&s_amb_active) &&
           !atomic_load(&s_amb_paused) &&
           !atomic_load(&s_ota_suspended);
}

bool muse_poker_ambient_enabled(void)
{
    state_load();
    return s_amb_enabled;
}

void muse_poker_ambient_set_enabled(bool on)
{
    state_load();
    s_amb_enabled = on;
    nvs_handle_t nvs;
    if (nvs_open("poker", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u8(nvs, "amb_on", on ? 1 : 0);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    if (!on) {
        amb_stop();
    } else if (s_open && s_sess.active) {
        s_amb_keep_summary = true;
        amb_start();
    }
    amb_dot_refresh();
}

/* Tap: voice task, idle capture only. Cheap by design: one pass for
 * sum-of-squares + peak, one log per chunk, aggregate per second. */
void muse_poker_ambient_on_audio(const int16_t *mono, size_t frames)
{
    if (!muse_poker_ambient_active() || !s_amb_queue) {
        return;
    }
    /* The badge's own voice is not table ambience: poker playback,
     * TTS fetch/playback and a live voice turn all exclude the chunk. */
    if (atomic_load(&s_poker_playing) ||
        esp_timer_get_time() < atomic_load(&s_play_until_us) ||
        muse_tts_busy()) {
        return;
    }
    muse_mode_t mode = muse_state_mode(NULL);
    if (mode == MUSE_MODE_LISTENING || mode == MUSE_MODE_SPEAKING) {
        return;
    }
    static double sum_sq;
    static float peak;
    static int chunks, active_chunks;
    double ss = 0;
    float pk = 0;
    for (size_t i = 0; i < frames; i++) {
        float x = mono[i];
        ss += (double)x * x;
        float ax = x < 0 ? -x : x;
        if (ax > pk) {
            pk = ax;
        }
    }
    float rms_db = 10.0f * log10f((float)(ss / frames) /
                                  (32768.0f * 32768.0f) + 1e-10f);
    sum_sq += ss;
    if (pk > peak) {
        peak = pk;
    }
    chunks++;
    if (rms_db > -50.0f) {   /* fixed activity gate; task adapts vs floor */
        active_chunks++;
    }
    if (chunks >= 50) {      /* ~1 s of 20 ms chunks */
        amb_agg_t agg = {
            .mean_db = 10.0f * log10f((float)(sum_sq / (chunks * frames)) /
                                      (32768.0f * 32768.0f) + 1e-10f),
            .peak_db = 20.0f * log10f(peak / 32768.0f + 1e-5f),
            .active_ratio = (float)active_chunks / chunks,
        };
        xQueueSend(s_amb_queue, &agg, 0);   /* full: drop, never block */
        sum_sq = 0;
        peak = 0;
        chunks = 0;
        active_chunks = 0;
    }
}

static void amb_task(void *arg)
{
    (void)arg;
    amb_agg_t ring[15];
    int ring_n = 0, ring_i = 0;
    float floor_db = -60.0f;
    int state = AMB_STEADY, silence_s = 0, lively_sustain = 0;
    int cooling_s = 0, since_burst_s = 999;
    unsigned gen = atomic_load(&s_amb_gen);
    int64_t dark_since = 0;
    for (;;) {
        atomic_store(&s_amb_heartbeat_us, esp_timer_get_time());
        amb_agg_t agg;
        if (xQueueReceive(s_amb_queue, &agg, pdMS_TO_TICKS(1000)) != pdTRUE) {
            continue;   /* heartbeat only; no aggregate this second */
        }
        /* V1.0.38: sensing continues through screen-off, but only
         * until the keep-connected window (Settings > Wi-Fi slider)
         * runs out -- past that the codecs rest with everything
         * else instead of draining the battery all night. */
        if (atomic_load(&s_amb_active) && muse_ui_dark()) {
            if (!dark_since) {
                dark_since = esp_timer_get_time();
            } else if (esp_timer_get_time() - dark_since >
                       (int64_t)muse_settings_keep_conn_min() *
                           60 * 1000000LL) {
                atomic_store(&s_amb_active, false);
                atomic_store(&s_amb_pending, -1);
                muse_crashlog_event("ambience dark stop");
                dark_since = 0;
                continue;
            }
        } else {
            dark_since = 0;
        }
        if (gen != atomic_load(&s_amb_gen)) {   /* new session: reset */
            gen = atomic_load(&s_amb_gen);
            ring_n = ring_i = 0;
            floor_db = -60.0f;
            state = AMB_STEADY;
            silence_s = lively_sustain = cooling_s = 0;
            since_burst_s = 999;
        }
        if (!atomic_load(&s_amb_active)) {
            continue;   /* drain only */
        }
        ring[ring_i] = agg;
        ring_i = (ring_i + 1) % 15;
        if (ring_n < 15) {
            ring_n++;
        }
        if (agg.mean_db < floor_db + 6.0f) {   /* adaptive noise floor */
            floor_db = floor_db * 0.95f + agg.mean_db * 0.05f;
            if (floor_db < -75.0f) floor_db = -75.0f;
            if (floor_db > -40.0f) floor_db = -40.0f;
        }
        float act10 = 0, mean10 = 0;
        int w = ring_n < 10 ? ring_n : 10;
        for (int i = 0; i < w; i++) {
            const amb_agg_t *a = &ring[(ring_i - 1 - i + 30) % 15];
            act10 += a->active_ratio;
            mean10 += a->mean_db;
        }
        act10 /= w;
        mean10 /= w;
        if (agg.active_ratio < 0.1f) {
            silence_s++;
            if (silence_s > atomic_load(&s_amb_longest_silence_s)) {
                atomic_store(&s_amb_longest_silence_s, silence_s);
            }
        } else {
            silence_s = 0;
        }
        since_burst_s++;
        int next = state;
        if (agg.peak_db > -12.0f && agg.peak_db > floor_db + 28.0f &&
            since_burst_s >= 20) {
            next = AMB_BURST;   /* fast channel: cheers, table slap */
            since_burst_s = 0;
        } else if (silence_s >= 60) {
            next = AMB_LONGQUIET;
        } else if (silence_s >= 20) {
            next = AMB_QUIET;
        } else if (act10 > 0.45f && mean10 > floor_db + 14.0f) {
            if (++lively_sustain >= 3) {
                next = AMB_LIVELY;
            }
        } else {
            lively_sustain = 0;
            if (state == AMB_LIVELY && act10 >= 0.3f) {
                next = AMB_LIVELY;   /* hysteresis on the way out */
            } else if (state == AMB_LIVELY || state == AMB_COOLING) {
                next = (++cooling_s >= 30) ? AMB_STEADY : AMB_COOLING;
            } else {
                next = AMB_STEADY;
                cooling_s = 0;
            }
        }
        if (next != state) {
            if (next == AMB_LIVELY) {
                atomic_fetch_add(&s_amb_lively_n, 1);
            }
            if (next == AMB_BURST) {
                atomic_fetch_add(&s_amb_burst_n, 1);
            }
            if (next == AMB_LIVELY || next == AMB_BURST ||
                next == AMB_QUIET || next == AMB_LONGQUIET) {
                atomic_store(&s_amb_pending, next);
            }
            state = next;
            if (next != AMB_COOLING) {
                cooling_s = 0;
            }
        }
    }
}

static void amb_status_show(const char *text, int secs)
{
    if (!s_status) {
        return;
    }
    lv_label_set_text(s_status, text);
    s_status_min = -3;   /* transient: refresh_status leaves it alone */
    s_amb_status_until = esp_timer_get_time() + (int64_t)secs * 1000000LL;
}

static void amb_dot_refresh(void)
{
    if (!s_amb_dot) {
        return;
    }
    bool show = s_sess.active && s_amb_enabled;
    lv_obj_set_flag(s_amb_dot, LV_OBJ_FLAG_HIDDEN, !show);
    if (!show) {
        return;
    }
    bool live = muse_poker_ambient_active();
    muse_theme_set_style_bg_color(s_amb_dot,
        lv_color_hex(live ? 0x9a93b8 : 0x555066), 0);
}

static bool s_amb_keep_summary;

static void amb_start(void)
{
    state_load();
    if (!s_amb_enabled || atomic_load(&s_ota_suspended)) {
        amb_dot_refresh();
        return;
    }
    if (!s_amb_queue) {
        s_amb_queue = xQueueCreate(16, sizeof(amb_agg_t));
        if (!s_amb_queue ||
            xTaskCreateWithCaps(amb_task, "muse_amb", 4096, NULL, 3, NULL,
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            ESP_LOGW(TAG, "ambience task unavailable");
            if (s_amb_queue) { vQueueDelete(s_amb_queue); s_amb_queue = NULL; }
            return;
        }
    }
    atomic_fetch_add(&s_amb_gen, 1);
    if (!s_amb_keep_summary) {   /* page re-entry resumes, keeps counts */
        atomic_store(&s_amb_lively_n, 0);
        atomic_store(&s_amb_burst_n, 0);
        atomic_store(&s_amb_longest_silence_s, 0);
    }
    s_amb_keep_summary = false;
    atomic_store(&s_amb_pending, -1);
    atomic_store(&s_amb_paused, false);
    atomic_store(&s_amb_heartbeat_us, esp_timer_get_time());
    atomic_store(&s_amb_active, true);
    muse_crashlog_event("ambience on");
    amb_status_show("气氛感知开", 3);
    amb_dot_refresh();
}

static void amb_stop(void)
{
    if (atomic_load(&s_amb_active)) {
        muse_crashlog_event("ambience off");
    }
    atomic_store(&s_amb_active, false);
    atomic_store(&s_amb_pending, -1);
    amb_dot_refresh();
}

static void on_amb_dot(lv_event_t *e)
{
    (void)e;
    if (muse_ui_touch_swiped() || !s_sess.active) {
        return;
    }
    bool paused = !atomic_load(&s_amb_paused);
    atomic_store(&s_amb_paused, paused);
    if (paused) {
        atomic_store(&s_amb_pending, -1);
    }
    muse_crashlog_event(paused ? "ambience pause" : "ambience resume");
    amb_status_show(paused ? "感知已暂停" : "气氛感知开", 3);
    amb_dot_refresh();
}

/* LVGL tick: apply pending reactions with cooldowns, expire the
 * transient status, and watchdog the sensing task. */
static void amb_tick_ui(void)
{
    int64_t now = esp_timer_get_time();
    if (s_amb_status_until && now >= s_amb_status_until) {
        s_amb_status_until = 0;
        s_status_min = -1;
        refresh_status();
    }
    if (!atomic_load(&s_amb_active)) {
        return;
    }
    if (now - atomic_load(&s_amb_heartbeat_us) > 10000000LL) {
        /* Sensing task wedged: stop sensing, never drag the badge. */
        ESP_LOGW(TAG, "ambience heartbeat stale, stopping");
        muse_crashlog_event("ambience watchdog stop");
        amb_stop();
        amb_status_show("感知已停", 3);
        return;
    }
    int pending = atomic_load(&s_amb_pending);
    if (pending < 0 || muse_ui_dark()) {
        return;   /* dark: keep sensing, react on wake */
    }
    if (pending != AMB_BURST && now - s_amb_last_text_us < 20000000LL) {
        return;   /* text/expression cooldown; burst is the fast path */
    }
    atomic_store(&s_amb_pending, -1);
    s_amb_last_text_us = now;
    static const char *const texts[] = {
        "", "气氛热起来了", "哇，气氛炸了", "大家都在思考",
        "休息一下，喝口水", ""
    };
    pika_react(pending == AMB_LIVELY || pending == AMB_BURST ? 1 : 0);
    amb_status_show(texts[pending], 4);
    /* Offline line, burst / long-quiet only: local audio, no TTS
     * network. Follows the Voice replies switch; never talks over a
     * button tap (5 s) or a queued/playing poker job. */
    if ((pending == AMB_BURST || pending == AMB_LONGQUIET) &&
        muse_tts_enabled() && now - s_amb_last_voice_us >= 90000000LL &&
        now - atomic_load(&s_last_action_us) >= 5000000LL &&
        !atomic_load(&s_poker_playing) &&
        (!s_queue || uxQueueMessagesWaiting(s_queue) == 0)) {
        int word = pending == AMB_BURST ? 3 + (s_amb_line_flip & 1)
                                        : 5 + (s_amb_line_flip & 1);
        s_amb_line_flip++;
        s_amb_last_voice_us = now;
        feedback_word(TONE_NONE, word, "");
    }
}

/* ---------- flip-to-draw ---------- */

static int64_t s_down_since;
static bool s_armed;
static int64_t s_cooldown_until;

static void draw_card(void)
{
    char buf[192];
    if (s_fortune_next) {
        const fortune_t *f = &FORTUNES[esp_random() %
                                       (sizeof(FORTUNES) / sizeof(FORTUNES[0]))];
        char title[96];
        snprintf(title, sizeof(title), "今日牌运  %s", f->name);
        show_reveal(title, f->advice, false);
        snprintf(buf, sizeof(buf), "今日牌运，%s。%s", f->name, f->advice);
        s_pending_points = 0;
    } else {
        const mission_t *m = &MISSIONS[esp_random() %
                                       (sizeof(MISSIONS) / sizeof(MISSIONS[0]))];
        char title[128], hint[64];
        snprintf(title, sizeof(title), "任务  %s", m->text);
        snprintf(hint, sizeof(hint), "完成点这里 +%d 分", m->points);
        show_reveal(title, hint, true);
        snprintf(buf, sizeof(buf), "命运任务，%s，完成加%d分",
                 m->text, m->points);
        s_pending_points = m->points;
    }
    s_fortune_next = !s_fortune_next;
    pika_react(1);
    feedback(TONE_REVEAL, buf);
}

/* Pose polling only while the page is up (100 ms timer, sensor requested
 * on open and released on close). Charge: face-down held >= 0.8 s.
 * Reveal: back to face-up. A 1.5 s cooldown after each draw, and the
 * charge resets whenever the badge leaves face-down early, so everyday
 * picking up and putting down never draws. */
static void flip_tick(lv_timer_t *t)
{
    (void)t;
    if (!s_open || muse_ui_dark() || atomic_load(&s_ota_suspended)) {
        /* Dark keeps the page now (V1.0.8): no flip draw while asleep,
         * and no charge carried across the dark spell. */
        s_down_since = 0;
        s_armed = false;
        return;
    }
    int64_t now = esp_timer_get_time();
    /* V1.0.19: the first ticks after wake redraw the whole page while
     * the panel settles; a deferred NVS commit (flash erase, cache
     * off) landing in that window -- counts tapped before sleep, the
     * 3 s flush deferred by the paused LVGL -- crashed the wake.
     * Hold the save and pose polling for 2 s after wake. */
    bool settling = s_wake_at_us && now - s_wake_at_us < 2000000LL;
    if (!settling && s_save_dirty && now >= s_save_due_us) {
        /* V1.0.20: a debounced NVS commit is still a flash erase
         * (cache off) -- never land it while poker/TTS audio or a
         * TTS fetch is live on PSRAM-stack workers. Ending a game
         * (settle speech) then long-pressing to start again put the
         * 3 s flush right into that fetch: crash. Wait for quiet. */
        muse_mode_t mode = muse_state_mode(NULL);
        bool quiet = !atomic_load(&s_poker_tts) && !muse_tts_busy() &&
                     (!s_queue || uxQueueMessagesWaiting(s_queue) == 0) &&
                     mode != MUSE_MODE_LISTENING && mode != MUSE_MODE_SPEAKING;
        if (quiet) {
            state_save_flush();
        } else {
            s_save_due_us = now + 1000000LL;   /* retry in 1 s */
        }
    }
    refresh_status();   /* internally minute-gated */
    amb_tick_ui();      /* V1.0.38 reactions + sensing watchdog */
    if (settling) {
        return;
    }
    if (s_reveal_until && now >= s_reveal_until) {
        hide_reveal();
    }
    int pose = muse_motion_pose();
    if (pose == MUSE_POSE_DOWN) {
        if (!s_down_since) {
            s_down_since = now;
        } else if (!s_armed && now - s_down_since >= 800000 &&
                   now >= s_cooldown_until) {
            s_armed = true;
            if (muse_board->buzz && muse_settings_haptics()) {
                muse_board->buzz(70, 70);
            }
            feedback(TONE_CHARGE, "");
            ESP_LOGI(TAG, "flip draw charged");
        }
    } else {
        if (s_armed && pose == MUSE_POSE_UP) {
            s_armed = false;
            s_cooldown_until = now + 1500000LL;
            draw_card();
        } else if (pose != MUSE_POSE_UNKNOWN) {
            s_armed = false;   /* upright/other: charge lost, no draw */
        }
        s_down_since = 0;
    }
}

/* ---------- build / show ---------- */

static lv_obj_t *capsule(lv_obj_t *parent, int x, int y, int w, int h,
                         uint32_t color, const char *text,
                         lv_event_cb_t cb, void *user)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, w, h);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_style_radius(b, h / 2, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    muse_theme_set_style_bg_color(b, lv_color_hex(color), 0);
    muse_theme_set_style_bg_color(b, lv_color_hex(color + 0x222222),
                                  LV_STATE_PRESSED);
    lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *l = label(b, poker_font(), COLOR_LIT, text);
    lv_obj_center(l);
    if (cb) {
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, user);
    }
    return b;
}

void muse_poker_build(lv_obj_t *scr, int w, int h)
{
    if (s_root) {
        return;
    }
    s_w = w;
    s_h = h;
    state_load();
    pika_build_image();

    s_root = lv_obj_create(scr);
    lv_obj_remove_style_all(s_root);
    lv_obj_set_size(s_root, w, h);
    lv_obj_set_pos(s_root, 0, 0);
    muse_theme_set_style_bg_color(s_root, lv_color_hex(COLOR_BG), 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);

    /* Revised layout (V1.0.11), 466 geometry, scaled by w:
     * Pikachu in the upper third -- ring diameter 170 centred
     * (233,118), so it spans y 33..203; one status line centred
     * y 230; three 118 buttons in the lower arc, centres
     * Check (95,330), Raise (233,368), Fold (371,330). Button
     * centres are 143 apart (25 gap, no overlap), Check/Fold rims
     * reach 229 from the middle (< 233 glass), button tops at
     * y 271 clear the ring bottom by 68. */
    const int cx = w / 2;
    const int pika_cy = h * 118 / 466;
    const int btn_d = w * 118 / 466;

    /* Glow ring behind Pikachu; its colour carries the last reaction. */
    s_ring = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_ring);
    lv_obj_set_size(s_ring, w * 170 / 466, w * 170 / 466);
    lv_obj_set_pos(s_ring, cx - w * 85 / 466, pika_cy - w * 85 / 466);
    lv_obj_set_style_radius(s_ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_ring, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_ring, 6, 0);
    muse_theme_set_style_border_color(s_ring, lv_color_hex(COLOR_GOLD), 0);
    lv_obj_set_style_opa(s_ring, LV_OPA_40, 0);
    lv_obj_remove_flag(s_ring, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_ring, LV_OBJ_FLAG_CLICKABLE);

    s_pika = lv_image_create(s_root);
    lv_image_set_src(s_pika, &s_pika_dsc);
    s_pika_y = pika_cy - PIKA_H * PIKA_SCALE / 2;
    lv_obj_set_pos(s_pika, cx - PIKA_W * PIKA_SCALE / 2, s_pika_y);
    lv_obj_add_flag(s_pika, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_pika, on_pika_long, LV_EVENT_LONG_PRESSED, NULL);
    lv_obj_add_event_cb(s_pika, on_pika_tap, LV_EVENT_CLICKED, NULL);

    /* Layered band (V1.0.22) between ring bottom (203) and button
     * tops (271) at 466: status prompt on its own line right under
     * Pikachu (y 204). V1.0.20 put both on the centre line, so the
     * status text and the two timers merged into one crowded row.
     * V1.0.23: the dual timers move up beside Pikachu, above the
     * status line -- label top y 104, so the 28 px text centres on
     * Pikachu's centre line (118), centred x 82 / 384. The text
     * itself (~80 px) spans x 42..122 / 344..424, clear of the ring
     * (x 148..318 at that height) and of Pikachu's ink
     * (x 163..303); the status line and buttons are untouched, so
     * all three states (idle/running/ended) stay overlap-free. */
    s_status = label(s_root, poker_font(), COLOR_DIM, "");
    lv_obj_set_width(s_status, w * 340 / 466);
    lv_obj_set_pos(s_status, cx - w * 170 / 466, h * 204 / 466);

    s_clock_l = label(s_root, &lv_font_montserrat_28, COLOR_LIT, "--:--");
    lv_obj_set_width(s_clock_l, w * 140 / 466);
    lv_obj_set_pos(s_clock_l, w * 82 / 466 - w * 70 / 466, h * 104 / 466);
    s_clock_r = label(s_root, &lv_font_montserrat_28, COLOR_GOLD, "00:00");
    lv_obj_set_width(s_clock_r, w * 140 / 466);
    lv_obj_set_pos(s_clock_r, w * 384 / 466 - w * 70 / 466, h * 104 / 466);
    s_clock_l_shown[0] = s_clock_r_shown[0] = '\0';

    /* Ambience indicator (V1.0.38): breathing grey-violet dot beside
     * the ring, clear of the right clock; tap pauses/resumes sensing.
     * Visible whenever a session runs and sensing is enabled, so the
     * table can see it. */
    s_amb_dot = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_amb_dot);
    lv_obj_set_size(s_amb_dot, 22, 22);
    lv_obj_set_pos(s_amb_dot, w * 330 / 466, h * 52 / 466);
    lv_obj_set_style_radius(s_amb_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_amb_dot, LV_OPA_COVER, 0);
    muse_theme_set_style_bg_color(s_amb_dot, lv_color_hex(0x9a93b8), 0);
    lv_obj_remove_flag(s_amb_dot, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_ext_click_area(s_amb_dot, 24);
    lv_obj_add_event_cb(s_amb_dot, on_amb_dot, LV_EVENT_CLICKED, NULL);
    lv_anim_t ba;
    lv_anim_init(&ba);
    lv_anim_set_var(&ba, s_amb_dot);
    lv_anim_set_exec_cb(&ba, anim_opa);
    lv_anim_set_values(&ba, LV_OPA_40, LV_OPA_COVER);
    lv_anim_set_duration(&ba, 1200);
    lv_anim_set_playback_duration(&ba, 1200);
    lv_anim_set_repeat_count(&ba, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&ba);
    amb_dot_refresh();

    /* Lower arc, three equal round buttons with the session count
     * inside each. Short taps act; a horizontal swipe starting on
     * one still flips the page (muse_ui_touch_swiped). */
    lv_obj_t *btns[3];
    btns[0] = capsule(s_root, w * 95 / 466 - btn_d / 2,
                      h * 330 / 466 - btn_d / 2, btn_d, btn_d,
                      COLOR_CHECK, "", on_action, (void *)(intptr_t)0);
    btns[1] = capsule(s_root, cx - btn_d / 2,
                      h * 368 / 466 - btn_d / 2, btn_d, btn_d,
                      COLOR_RAISE, "", on_action, (void *)(intptr_t)1);
    btns[2] = capsule(s_root, w * 371 / 466 - btn_d / 2,
                      h * 330 / 466 - btn_d / 2, btn_d, btn_d,
                      COLOR_FOLD, "", on_action, (void *)(intptr_t)2);
    for (int i = 0; i < 3; i++) {
        s_btn_label[i] = lv_obj_get_child(btns[i], 0);
    }
    refresh_status();

    /* Reveal card: hidden until a draw (or a confirm prompt). Big
     * text over the middle; tap completes a mission / dismisses. */
    s_reveal = lv_button_create(s_root);
    lv_obj_remove_style_all(s_reveal);
    lv_obj_set_size(s_reveal, w * 340 / 466, h * 150 / 466);
    lv_obj_align(s_reveal, LV_ALIGN_CENTER, 0, -h * 20 / 466);
    lv_obj_set_style_radius(s_reveal, 36, 0);
    lv_obj_set_style_bg_opa(s_reveal, LV_OPA_COVER, 0);
    muse_theme_set_style_bg_color(s_reveal, lv_color_hex(COLOR_CARD), 0);
    lv_obj_set_style_border_width(s_reveal, 3, 0);
    muse_theme_set_style_border_color(s_reveal, lv_color_hex(COLOR_GOLD), 0);
    lv_obj_remove_flag(s_reveal, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_reveal, LV_OBJ_FLAG_HIDDEN);
    s_card = label(s_reveal, poker_font(), COLOR_GOLD, "");
    lv_obj_set_width(s_card, w * 310 / 466);
    lv_label_set_long_mode(s_card, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_align(s_card, LV_ALIGN_TOP_MID, 0, 18);
    s_card_hint = label(s_reveal, poker_font(), COLOR_LIT, "");
    lv_obj_set_width(s_card_hint, w * 310 / 466);
    lv_label_set_long_mode(s_card_hint, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_align(s_card_hint, LV_ALIGN_BOTTOM_MID, 0, -18);
    lv_obj_add_event_cb(s_reveal, on_card_tap, LV_EVENT_CLICKED, NULL);

    /* Settlement panel over the page. */
    s_settle = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_settle);
    lv_obj_set_size(s_settle, w, h);
    lv_obj_set_pos(s_settle, 0, 0);
    muse_theme_set_style_bg_color(s_settle, lv_color_hex(COLOR_BG), 0);
    lv_obj_set_style_bg_opa(s_settle, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_settle, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_settle, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *st = label(s_settle, poker_font(), COLOR_GOLD, "今晚结算");
    lv_obj_align(st, LV_ALIGN_TOP_MID, 0, 92);
    s_settle_text = label(s_settle, poker_font(), COLOR_LIT, "");
    lv_obj_set_width(s_settle_text, 360);
    lv_obj_align(s_settle_text, LV_ALIGN_TOP_MID, 0, 140);
    capsule(s_settle, w / 2 - 174, 300, 108, 56, 0x3a3358, "Back",
            on_settle_back, NULL);
    s_buyin_btn = capsule(s_settle, w / 2 - 54, 300, 108, 56, 0x3a3358,
                          "买入+1", on_buyin, NULL);
    lv_obj_add_event_cb(s_buyin_btn, on_buyin_long, LV_EVENT_LONG_PRESSED,
                        NULL);
    s_reset_btn = capsule(s_settle, w / 2 + 66, 300, 108, 56, COLOR_RAISE,
                          "New game", on_reset, NULL);

    s_timer = lv_timer_create(flip_tick, 100, NULL);
    lv_timer_pause(s_timer);
    (void)s_w;
    (void)s_h;
}

void muse_poker_show(bool open)
{
    if (!s_root || open == s_open) {
        return;
    }
    s_open = open;
    if (open) {
        state_load();
        refresh_status();
        s_down_since = 0;
        s_armed = false;
        lv_obj_remove_flag(s_root, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_root);
        muse_crashlog_page("poker");
        muse_crashlog_event("poker open");
        muse_motion_request(true);   /* pose sampling only while up */
        if (s_sess.active) {
            if (!atomic_load(&s_amb_active)) {
                s_amb_keep_summary = true;
                amb_start();   /* back on the page mid-session: resume */
            }
        }
        lv_timer_resume(s_timer);
        ESP_LOGI(TAG, "poker page open");
    } else {
        muse_crashlog_event("poker close");
        muse_crashlog_page("home");
        amb_stop();   /* V1.0.38: leaving the page stops sensing */
        muse_poker_preempt();   /* V1.0.18: no poker audio/TTS past the page */
        /* One save only (state_save banks the session elapsed too):
         * the old flush+save pair did two synchronous NVS commits on
         * the LVGL task while the audio worker was live. */
        if (s_save_dirty || s_sess.active) {
            s_save_dirty = false;
            s_save_due_us = 0;
            state_save();
        }
        lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_settle, LV_OBJ_FLAG_HIDDEN);
        hide_reveal();
        muse_motion_request(false);
        lv_timer_pause(s_timer);
        s_down_since = 0;
        s_armed = false;
    }
}

bool muse_poker_is_open(void)
{
    return s_open;
}

void muse_poker_screen(bool dark)
{
    if (!s_root) {
        return;
    }
    muse_crashlog_event(dark ? "screen dark" : "screen wake");
    if (dark) {
        /* Nothing poker-owned runs into the dark: audio/TTS yield,
         * reaction animations stop instead of invalidating a sleeping
         * panel, charge state resets. Counts/session stay in RAM. */
        muse_poker_preempt();
        lv_anim_delete(s_pika, NULL);
        lv_anim_delete(s_ring, NULL);
        lv_obj_set_y(s_pika, s_pika_y);
        lv_obj_set_style_opa(s_ring, LV_OPA_40, 0);
        s_down_since = 0;
        s_armed = false;
    } else {
        s_wake_at_us = esp_timer_get_time();
        if (s_open) {
            refresh_status();   /* counts + both timers, current at once */
            amb_dot_refresh();   /* sensing ran through the dark */
        }
    }
}

void muse_poker_ota_suspend(bool suspend)
{
    atomic_store(&s_ota_suspended, suspend);
    if (suspend) {
        muse_motion_request(false);
        amb_stop();   /* V1.0.38: sensing never competes with OTA */
    } else {
        if (s_open) {
            muse_motion_request(true);
        }
        if (s_open && s_sess.active) {
            s_amb_keep_summary = true;
            amb_start();
        }
    }
}

#else /* no latest-reply navigation / no TTS relay: the page does not exist */
void muse_poker_build(lv_obj_t *scr, int w, int h) { (void)scr; (void)w; (void)h; }
void muse_poker_show(bool open) { (void)open; }
bool muse_poker_is_open(void) { return false; }
void muse_poker_preempt(void) { }
void muse_poker_ota_suspend(bool suspend) { (void)suspend; }
void muse_poker_screen(bool dark) { (void)dark; }
void muse_poker_ambient_on_audio(const int16_t *m, size_t f) { (void)m; (void)f; }
bool muse_poker_ambient_active(void) { return false; }
bool muse_poker_ambient_enabled(void) { return false; }
void muse_poker_ambient_set_enabled(bool on) { (void)on; }
#endif
