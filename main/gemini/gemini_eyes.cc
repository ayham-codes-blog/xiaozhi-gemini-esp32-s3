#include "gemini_eyes.h"
#include "gemini_config.h"
#include "gemini_audio.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>

#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>

#if __has_include("board.h")
#include "board.h"
#else
#include "boards/common/board.h"
#endif
#if __has_include("display.h")
#include "display.h"
#else
#include "display/display.h"
#endif

static const char* TAG = "GeminiEyes";

#if GEMINI_EYES_ENABLED && defined(HAVE_LVGL)

namespace {

constexpr int kStrips = 10;   // vertical strips per eye that form the (slantable) upper eyelid

struct Cache {
    int x = -9999, y = -9999, w = -1, h = -1;
};

struct EyeW {
    lv_obj_t* eye = nullptr;
    lv_obj_t* lidb = nullptr;               // black circle = raised lower lid (happy / closed look)
    lv_obj_t* strip[kStrips] = {};          // black strips = upper lid
    Cache c_eye, c_lidb, c_strip[kStrips];
    int radius = -1;
    int lidb_vis = -1;
    int strip_vis[kStrips];
};

struct Pose {
    float w = 0, h = 0, dx = 0, dy = 0;
    float lto = 0, lti = 0;                 // upper lid cover at the outer / inner side (fraction of eye height)
    float lb = 0;                           // lower lid cover (fraction of eye height)
    float scr = 1;                          // scale of the right eye (curious)
    float r = 0, g = 0, b = 0;
};

struct Eyes {
    bool shown = false;
    lv_obj_t* root = nullptr;
    lv_obj_t* caption = nullptr;
    lv_obj_t* dot[3] = {};
    Cache c_dot[3];
    int dots_vis[3] = {-1, -1, -1};
    int caption_vis = -1;
    lv_timer_t* timer = nullptr;
    int period = GEMINI_EYES_FRAME_MS;      // current LVGL timer period (slower while audio plays)
    EyeW e[2];

    int W = GEMINI_LCD_W, H = GEMINI_LCD_H;
    float s = 1.0f;

    std::atomic<int> mode{0};
    std::atomic<int> emo{0};
    std::atomic<int64_t> emo_at{0};
    std::atomic<int64_t> caption_until{0};

    Pose cur;
    float lvl = 0;
    int64_t last_ms = 0, next_blink = 0, next_glance = 0;
    float blink_t = -1;
    bool dbl = false;
    float gdx = 0, gdy = 0;
    uint32_t color_cache = 0xFFFFFFFFu;
};

Eyes E;

int64_t NowMs() { return esp_timer_get_time() / 1000; }
int Rand(int lo, int hi) { return lo + (int)(esp_random() % (uint32_t)(hi - lo + 1)); }
float Clamp(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

void Place(lv_obj_t* o, Cache& c, int x, int y, int w, int h) {
    if (x != c.x || y != c.y) {
        lv_obj_set_pos(o, x, y);
        c.x = x;
        c.y = y;
    }
    if (w != c.w || h != c.h) {
        lv_obj_set_size(o, w, h);
        c.w = w;
        c.h = h;
    }
}

void Vis(lv_obj_t* o, int& cache, bool want) {
    const int v = want ? 1 : 0;
    if (cache == v) return;
    cache = v;
    if (want) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

// Plain filled object: no theme border/shadow/padding.
lv_obj_t* Prim(lv_obj_t* parent, uint32_t color, int radius) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    return o;
}

void SetRgb(Pose& p, int r, int g, int b) {
    p.r = (float)r;
    p.g = (float)g;
    p.b = (float)b;
}

// All colours are true RGB (the panel's colour order is no longer forced to BGR).
// Base = GEMINI_EYE_COLOR (bright sky blue #3DB8FF); every emotion is a tint that stays in the same family,
// except love / angry / error which deliberately leave it.
Pose Target(int mode, int emo, float lvl, float t, float gdx, float gdy, float s) {
    Pose p;
    p.w = GEMINI_EYE_W * s;
    p.h = GEMINI_EYE_H * s;
    SetRgb(p, (GEMINI_EYE_COLOR >> 16) & 0xFF, (GEMINI_EYE_COLOR >> 8) & 0xFF, GEMINI_EYE_COLOR & 0xFF);

    const bool speaking = mode == (int)EyeMode::kSpeaking;
    const bool radio = mode == (int)EyeMode::kRadio;

    if (mode == (int)EyeMode::kListening) {
        p.w *= 1.10f;
        p.h *= 1.22f;
        p.dy = -5.0f * s;
        p.dx = 2.0f * s * sinf(t * 1.7f);
        SetRgb(p, 105, 205, 255);                  // lighter sky blue = attentive
        return p;
    }
    if (mode == (int)EyeMode::kThinking) {
        p.w *= 0.95f;
        p.h *= 0.72f;
        p.dx = 12.0f * s * sinf(t * 1.1f) - 6.0f * s;
        p.dy = -14.0f * s;
        return p;
    }
    if (mode == (int)EyeMode::kError) {
        p.lto = 0.42f;
        p.lti = 0.06f;
        p.dy = 8.0f * s;
        p.h *= 0.9f;
        SetRgb(p, 255, 70, 70);
        return p;
    }

    if (speaking) {
        p.h *= 0.94f;
        p.lb = 0.18f + 0.30f * lvl;                // lower lid pulses with the voice
        p.dy = -lvl * 9.0f * s;                    // and the whole face bounces
    } else if (radio) {
        p.h *= 0.60f;
        p.lb = 0.45f + 0.10f * lvl;
        p.dx = 14.0f * s * sinf(t * 1.3f);         // sways
        p.dy = 3.0f * s * sinf(t * 2.6f) - lvl * 6.0f * s;
    } else {                                       // idle
        p.dx = gdx * s;
        p.dy = gdy * s;
    }

    switch (emo) {
        case (int)EyeEmotion::kHappy:
            p.lb = std::max(p.lb, 0.36f);
            p.h *= 0.95f;
            SetRgb(p, 90, 215, 255);               // brighter, sunnier sky blue
            break;
        case (int)EyeEmotion::kLove:
            p.lb = std::max(p.lb, 0.34f);
            SetRgb(p, 255, 111, 168);
            p.w *= 1.0f + 0.04f * sinf(t * 6.0f);
            p.h *= 1.0f + 0.04f * sinf(t * 6.0f);
            break;
        case (int)EyeEmotion::kSad:
            p.lto = 0.42f;
            p.lti = 0.06f;
            p.dy += 8.0f * s;
            p.h *= 0.9f;
            SetRgb(p, 70, 130, 225);               // deeper, cooler blue
            break;
        case (int)EyeEmotion::kAngry:
            p.lto = 0.08f;
            p.lti = 0.50f;
            p.h *= 0.9f;
            SetRgb(p, 255, 110, 60);
            break;
        case (int)EyeEmotion::kSurprised:
            p.w *= 1.12f;
            p.h *= 1.28f;
            SetRgb(p, 175, 228, 255);              // almost white-blue
            break;
        case (int)EyeEmotion::kSleepy:
            p.lto = 0.5f;
            p.lti = 0.5f;
            p.dy += 8.0f * s;
            p.h *= 0.9f;
            SetRgb(p, 45, 125, 195);               // dim blue
            break;
        case (int)EyeEmotion::kCurious:
            p.scr = 1.22f;
            p.dy -= 4.0f * s;
            SetRgb(p, 70, 225, 235);               // a touch more cyan
            break;
        default:
            break;
    }
    return p;
}

void EaseTo(Pose& c, const Pose& t, float k) {
    c.w += (t.w - c.w) * k;
    c.h += (t.h - c.h) * k;
    c.dx += (t.dx - c.dx) * k;
    c.dy += (t.dy - c.dy) * k;
    c.lto += (t.lto - c.lto) * k;
    c.lti += (t.lti - c.lti) * k;
    c.lb += (t.lb - c.lb) * k;
    c.scr += (t.scr - c.scr) * k;
    c.r += (t.r - c.r) * k;
    c.g += (t.g - c.g) * k;
    c.b += (t.b - c.b) * k;
}

void OnTimer(lv_timer_t*) {
    if (!E.shown) return;
    const int64_t now = NowMs();
    float dt = (float)(now - E.last_ms);
    E.last_ms = now;
    dt = Clamp(dt, 1.0f, 120.0f);
    const float t = (float)now / 1000.0f;

    // While audio is playing, redraw less often: every LCD flush is an SPI DMA burst that competes with the I2S DMA
    // for internal RAM / bus time, and that is what made the speech crackle.
    const bool audio_busy = GeminiAudio::IsPlaying() || GeminiAudio::Level() > 3;
    const int want_period = audio_busy ? GEMINI_EYES_FRAME_PLAYING_MS : GEMINI_EYES_FRAME_MS;
    if (want_period != E.period && E.timer) {
        lv_timer_set_period(E.timer, (uint32_t)want_period);
        E.period = want_period;
    }

    const int mode = E.mode.load();
    int emo = E.emo.load();
    if (emo != 0 && mode != (int)EyeMode::kSpeaking && mode != (int)EyeMode::kRadio &&
        mode != (int)EyeMode::kError && now - E.emo_at.load() > 6000) {
        E.emo.store(0);
        emo = 0;
    }

    const int64_t cu = E.caption_until.load();
    if (cu != 0 && now > cu) {
        E.caption_until.store(0);
        Vis(E.caption, E.caption_vis, false);
    }

    E.lvl += (Clamp((float)GeminiAudio::Level() / 100.0f, 0.0f, 1.0f) - E.lvl) * 0.45f;

    if (now >= E.next_glance) {
        if (Rand(0, 99) < 30) { E.gdx = 0; E.gdy = 0; }
        else { E.gdx = (float)Rand(-16, 16); E.gdy = (float)Rand(-9, 9); }
        E.next_glance = now + Rand(GEMINI_GLANCE_MIN_MS, GEMINI_GLANCE_MAX_MS);
    }

    const Pose tgt = Target(mode, emo, E.lvl, t, E.gdx, E.gdy, E.s);
    const bool fast = mode == (int)EyeMode::kSpeaking || mode == (int)EyeMode::kRadio;
    // fewer frames while audio plays -> bigger easing step so the motion keeps its speed
    const float k = audio_busy ? (fast ? 0.7f : 0.5f) : (fast ? 0.5f : 0.28f);
    EaseTo(E.cur, tgt, k);

    // ---- blink ----
    const bool can_blink = mode != (int)EyeMode::kRadio && tgt.lb < 0.3f;
    if (E.blink_t < 0) {
        if (can_blink && now >= E.next_blink) {
            E.blink_t = 0;
            E.dbl = Rand(0, 99) < 20;
        }
    } else {
        E.blink_t += dt / 230.0f;
        if (E.blink_t >= 1.0f) {
            E.blink_t = -1;
            if (E.dbl) {
                E.dbl = false;
                E.next_blink = now + 110;
            } else {
                int span = Rand(GEMINI_BLINK_MIN_MS, GEMINI_BLINK_MAX_MS);
                if (mode == (int)EyeMode::kListening) span = span * 3 / 2;
                E.next_blink = now + span;
            }
        }
    }
    const float bs = E.blink_t >= 0 ? 1.0f - 0.92f * sinf(3.14159265f * E.blink_t) : 1.0f;

    // ---- colour ----
    const uint32_t hex = ((uint32_t)Clamp(E.cur.r, 0, 255) << 16) | ((uint32_t)Clamp(E.cur.g, 0, 255) << 8) |
                         (uint32_t)Clamp(E.cur.b, 0, 255);
    const bool recolor = hex != E.color_cache;
    E.color_cache = hex;

    // ---- eyes ----
    float cy_last = 0, h_last = 0;
    for (int i = 0; i < 2; i++) {
        EyeW& ew = E.e[i];
        const float sc = i == 1 ? E.cur.scr : 1.0f;
        float w = E.cur.w * sc;
        float h = std::max(3.0f, E.cur.h * sc * bs);
        const float half_dist = (GEMINI_EYE_W + GEMINI_EYE_GAP) * E.s * 0.5f;
        const float cx = (float)E.W * 0.5f + (i == 0 ? -half_dist : half_dist) + E.cur.dx;
        const float cy = (float)E.H * 0.5f + E.cur.dy;
        cy_last = cy;
        h_last = h;

        const int iw = (int)lroundf(w), ih = (int)lroundf(h);
        const int x = (int)lroundf(cx - w * 0.5f), y = (int)lroundf(cy - h * 0.5f);
        Place(ew.eye, ew.c_eye, x, y, iw, ih);

        const int rad = std::min((int)lroundf(GEMINI_EYE_RADIUS * E.s), std::min(iw, ih) / 2);
        if (rad != ew.radius) {
            lv_obj_set_style_radius(ew.eye, rad, 0);
            ew.radius = rad;
        }
        if (recolor) lv_obj_set_style_bg_color(ew.eye, lv_color_hex(hex), 0);

        // lower lid: black circle whose top edge arches up into the eye
        const int lb_px = (int)lroundf(E.cur.lb * (float)ih);
        if (lb_px >= 1) {
            const int d = (int)lroundf(w * 1.5f);
            Place(ew.lidb, ew.c_lidb, (int)lroundf(cx) - d / 2, y + ih - lb_px, d, d);
            Vis(ew.lidb, ew.lidb_vis, true);
        } else {
            Vis(ew.lidb, ew.lidb_vis, false);
        }

        // upper lid: stepped strips (outer side = left for the left eye, right for the right eye)
        for (int k2 = 0; k2 < kStrips; k2++) {
            const float f = ((float)k2 + 0.5f) / (float)kStrips;
            const float tt = i == 0 ? f : 1.0f - f;   // 0 = outer, 1 = inner
            const float lt = E.cur.lto + (E.cur.lti - E.cur.lto) * tt;
            const int hpx = (int)lroundf(lt * (float)ih);
            if (hpx >= 1) {
                const int sx = x + k2 * iw / kStrips;
                const int sx2 = x + (k2 + 1) * iw / kStrips;
                Place(ew.strip[k2], ew.c_strip[k2], sx, y - 2, std::max(1, sx2 - sx), hpx + 2);
                Vis(ew.strip[k2], ew.strip_vis[k2], true);
            } else {
                Vis(ew.strip[k2], ew.strip_vis[k2], false);
            }
        }
    }

    // ---- thinking dots "..." ----
    const bool dots = mode == (int)EyeMode::kThinking;
    if (dots) {
        const float base_y = cy_last + h_last * 0.5f + 30.0f * E.s;
        for (int i = 0; i < 3; i++) {
            const float pulse = std::max(0.0f, sinf(t * 5.0f - (float)i * 1.1f));
            const int dd = (int)lroundf((5.0f + 7.0f * pulse) * E.s);
            const int cx = (int)lroundf((float)E.W * 0.5f + (float)(i - 1) * 26.0f * E.s);
            Place(E.dot[i], E.c_dot[i], cx - dd / 2, (int)lroundf(base_y) - dd / 2, dd, dd);
            if (recolor) lv_obj_set_style_bg_color(E.dot[i], lv_color_hex(hex), 0);
        }
    }
    for (int i = 0; i < 3; i++) Vis(E.dot[i], E.dots_vis[i], dots);
}

void ResetCaches() {
    for (int& v : E.dots_vis) v = -1;
    E.caption_vis = -1;
    for (auto& c : E.c_dot) c = Cache();
    for (auto& ew : E.e) {
        ew.c_eye = Cache();
        ew.c_lidb = Cache();
        for (auto& c : ew.c_strip) c = Cache();
        ew.radius = -1;
        ew.lidb_vis = -1;
        for (int k = 0; k < kStrips; k++) ew.strip_vis[k] = -1;
    }
    E.color_cache = 0xFFFFFFFFu;
}

Display* GetDisplay() {
    Display* d = Board::GetInstance().GetDisplay();
    return (d && d->width() > 0 && d->height() > 0) ? d : nullptr;
}

}  // namespace

bool GeminiEyes::Show() {
    Display* d = GetDisplay();
    if (!d) return false;
    DisplayLockGuard lock(d);
    if (!lock) return false;
    if (E.shown) return true;
    lv_display_t* disp = lv_display_get_default();
    if (!disp) return false;

    E.W = lv_display_get_horizontal_resolution(disp);
    E.H = lv_display_get_vertical_resolution(disp);
    if (E.W <= 0 || E.H <= 0) return false;
    E.s = std::min((float)E.W / (float)GEMINI_LCD_W, (float)E.H / (float)GEMINI_LCD_H);
    ResetCaches();

    E.root = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(E.root);
    lv_obj_set_size(E.root, E.W, E.H);
    lv_obj_set_pos(E.root, 0, 0);
    lv_obj_set_style_bg_color(E.root, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(E.root, LV_OPA_COVER, 0);
    lv_obj_remove_flag(E.root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(E.root, LV_OBJ_FLAG_CLICKABLE);

    for (int i = 0; i < 2; i++) {
        EyeW& ew = E.e[i];
        ew.eye = Prim(E.root, GEMINI_EYE_COLOR, (int)(GEMINI_EYE_RADIUS * E.s));
        ew.lidb = Prim(E.root, 0x000000, LV_RADIUS_CIRCLE);
        lv_obj_add_flag(ew.lidb, LV_OBJ_FLAG_HIDDEN);
        ew.lidb_vis = 0;
        for (int k = 0; k < kStrips; k++) {
            ew.strip[k] = Prim(E.root, 0x000000, 0);
            lv_obj_add_flag(ew.strip[k], LV_OBJ_FLAG_HIDDEN);
            ew.strip_vis[k] = 0;
        }
    }
    for (int i = 0; i < 3; i++) {
        E.dot[i] = Prim(E.root, GEMINI_EYE_COLOR, LV_RADIUS_CIRCLE);
        lv_obj_add_flag(E.dot[i], LV_OBJ_FLAG_HIDDEN);
    }
    for (int& v : E.dots_vis) v = 0;

    E.caption = lv_label_create(E.root);
    lv_label_set_text(E.caption, "");
    lv_obj_set_width(E.caption, E.W - 16);
    lv_obj_set_style_text_color(E.caption, lv_color_hex(0x8A8A8A), 0);
    lv_obj_set_style_text_align(E.caption, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(E.caption, LV_ALIGN_BOTTOM_MID, 0, -4);
    lv_obj_add_flag(E.caption, LV_OBJ_FLAG_HIDDEN);
    E.caption_vis = 0;

    const int64_t now = NowMs();
    E.cur = Target(E.mode.load(), E.emo.load(), 0, (float)now / 1000.0f, 0, 0, E.s);
    E.lvl = 0;
    E.blink_t = -1;
    E.gdx = E.gdy = 0;
    E.last_ms = now;
    E.next_blink = now + 1500;
    E.next_glance = now + 1200;
    E.shown = true;
    E.period = GEMINI_EYES_FRAME_MS;
    E.timer = lv_timer_create(OnTimer, GEMINI_EYES_FRAME_MS, nullptr);
    ESP_LOGW(TAG, "eyes on (%dx%d, scale %.2f)", E.W, E.H, (double)E.s);
    return true;
}

void GeminiEyes::Hide() {
    Display* d = GetDisplay();
    if (!d) return;
    DisplayLockGuard lock(d);
    if (!lock || !E.shown) return;
    if (E.timer) lv_timer_delete(E.timer);
    E.timer = nullptr;
    if (E.root) lv_obj_delete(E.root);   // deletes every child too
    E.root = nullptr;
    E.caption = nullptr;
    for (auto& o : E.dot) o = nullptr;
    for (auto& ew : E.e) {
        ew.eye = nullptr;
        ew.lidb = nullptr;
        for (auto& o : ew.strip) o = nullptr;
    }
    E.shown = false;
}

bool GeminiEyes::IsShown() { return E.shown; }

void GeminiEyes::SetMode(EyeMode mode) { E.mode.store((int)mode); }

void GeminiEyes::SetEmotion(EyeEmotion emotion) {
    E.emo.store((int)emotion);
    E.emo_at.store(NowMs());
}

bool GeminiEyes::SetEmotion(const char* name) {
    struct Entry { const char* n; EyeEmotion e; };
    static const Entry kTable[] = {
        {"neutral", EyeEmotion::kNeutral}, {"happy", EyeEmotion::kHappy},       {"sad", EyeEmotion::kSad},
        {"surprised", EyeEmotion::kSurprised}, {"angry", EyeEmotion::kAngry},   {"love", EyeEmotion::kLove},
        {"sleepy", EyeEmotion::kSleepy},   {"curious", EyeEmotion::kCurious},
    };
    if (name) {
        for (const auto& en : kTable) {
            if (strcmp(name, en.n) == 0) {
                SetEmotion(en.e);
                return true;
            }
        }
    }
    SetEmotion(EyeEmotion::kNeutral);
    return false;
}

void GeminiEyes::SetCaption(const char* ascii_text, int duration_ms) {
    Display* d = GetDisplay();
    if (!d) return;
    DisplayLockGuard lock(d);
    if (!lock || !E.shown || !E.caption) return;
    if (!ascii_text || !ascii_text[0]) {
        E.caption_until.store(0);
        Vis(E.caption, E.caption_vis, false);
        return;
    }
    std::string t;
    for (const char* p = ascii_text; *p && t.size() < 48; p++) {
        const unsigned char c = (unsigned char)*p;
        t += (c >= 32 && c < 127) ? (char)c : '?';
    }
    lv_label_set_text(E.caption, t.c_str());
    Vis(E.caption, E.caption_vis, true);
    E.caption_until.store(duration_ms > 0 ? NowMs() + duration_ms : 0);
}

#else  // no LVGL display or eyes disabled: harmless stubs so the rest of the code still builds

bool GeminiEyes::Show() { ESP_LOGW(TAG, "eyes disabled or LVGL not available"); return false; }
void GeminiEyes::Hide() {}
bool GeminiEyes::IsShown() { return false; }
void GeminiEyes::SetMode(EyeMode) {}
void GeminiEyes::SetEmotion(EyeEmotion) {}
bool GeminiEyes::SetEmotion(const char*) { return false; }
void GeminiEyes::SetCaption(const char*, int) {}

#endif
