#include "gemini_app.h"
#include "gemini_audio.h"
#include "gemini_client.h"
#include "gemini_config.h"
#include "gemini_eyes.h"
#include "gemini_live.h"
#include "gemini_radio.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <ctime>
#include <sys/time.h>

#include <driver/gpio.h>
#include <esp_attr.h>
#include <esp_event.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_rom_sys.h>
#include <esp_netif.h>
#include <esp_netif_sntp.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs.h>
#include <nvs_flash.h>

#if __has_include("board.h")
#include "board.h"
#else
#include "boards/common/board.h"
#endif
#if __has_include("audio_codec.h")
#include "audio_codec.h"
#else
#include "audio/audio_codec.h"
#endif
#if __has_include("display.h")
#include "display.h"
#else
#include "display/display.h"
#endif
#if __has_include("backlight.h")
#include "backlight.h"
#elif __has_include("display/backlight.h")
#include "display/backlight.h"
#endif

static const char* TAG = "GeminiApp";

#ifndef GEMINI_MENU_PARTITION
#define GEMINI_MENU_PARTITION "boot-menu"   // partition label of your boot menu
#endif
#ifndef GEMINI_MENU_HOLD_MS
#define GEMINI_MENU_HOLD_MS 5000            // hold BOOT this long to go back to the boot menu
#endif
#ifndef GEMINI_WIFI_LOST_MS
#define GEMINI_WIFI_LOST_MS 30000           // no IP address for this long while idle = fatal Wi-Fi drop
#endif
#ifndef GEMINI_LCD_RST_GPIO
#define GEMINI_LCD_RST_GPIO GPIO_NUM_3      // ST7789 RST (= DISPLAY_RST_PIN in the patched board config)
#endif

namespace {

const gpio_num_t kBtn = static_cast<gpio_num_t>(GEMINI_TOGGLE_GPIO);

bool g_audio_ok = false;   // GeminiAudio::Init succeeded (needed for the Live path and radio)

int64_t NowMs() { return esp_timer_get_time() / 1000; }
void SleepMs(int ms) { vTaskDelay(pdMS_TO_TICKS(ms)); }
bool Pressed() { return gpio_get_level(kBtn) == 0; }

void InitButton() {
    gpio_set_direction(kBtn, GPIO_MODE_INPUT);
    gpio_set_pull_mode(kBtn, GPIO_PULLUP_ONLY);
}

// Printable ASCII only, limited length: error text shown on the LCD can never be long or odd.
std::string Brief(const std::string& in, size_t max) {
    std::string o;
    for (unsigned char c : in) {
        if (o.size() >= max) break;
        o += (c >= 32 && c < 127) ? (char)c : '?';
    }
    return o;
}

// UTF-8 safe clip for reply text shown on the LCD.
std::string Clip(const std::string& in, size_t max) {
    if (in.size() <= max) return in;
    size_t cut = max;
    while (cut > 0 && (static_cast<uint8_t>(in[cut]) & 0xC0) == 0x80) cut--;
    return in.substr(0, cut) + "...";
}

void Status(const char* s) {
    auto* d = Board::GetInstance().GetDisplay();
    if (d) d->SetStatus(s);
}

// One-line status: the eyes' caption when the eyes are up, otherwise the normal Xiaozhi status bar.
void Caption(const std::string& s, int ms = 0) {
    if (GeminiEyes::IsShown()) GeminiEyes::SetCaption(Brief(s, 48).c_str(), ms);
    else Status(Brief(s, 60).c_str());
}

// Longer text (errors, replies). The default LCD font has no Arabic, so non-Latin text is not drawn over the eyes.
void Detail(const char* role, const std::string& text, int ms = 0) {
    if (GeminiEyes::IsShown()) {
        size_t ascii = 0;
        for (unsigned char c : text) if (c < 128) ascii++;
        if (!text.empty() && ascii * 10 >= text.size() * 9) {
            GeminiEyes::SetCaption(Brief(Clip(text, 44), 48).c_str(), ms);
        }
        return;
    }
    auto* d = Board::GetInstance().GetDisplay();
    if (d) d->SetChatMessage(role, text.c_str());
}

// Audible feedback (the display may be unusable): short sine beep through the normal speaker path.
// Only call while GeminiAudio has no open session (it owns the speaker during a session).
void Beep(AudioCodec* codec, int freq_hz, int ms) {
    const int rate = codec->output_sample_rate();
    const size_t n = (size_t)rate * ms / 1000;
    const size_t fade = (size_t)rate / 100;   // 10 ms fade in/out avoids clicks
    std::vector<int16_t> pcm(n);
    for (size_t i = 0; i < n; i++) {
        float env = 1.0f;
        if (i < fade) env = (float)i / (float)fade;
        else if (n - i < fade) env = (float)(n - i) / (float)fade;
        pcm[i] = (int16_t)(sinf(2.0f * 3.14159265f * (float)freq_hz * (float)i / (float)rate) * (float)GEMINI_BEEP_AMPLITUDE * env);
    }
    codec->EnableOutput(true);
    codec->OutputData(pcm);
    SleepMs(80);
    codec->EnableOutput(false);
}

// Xiaozhi normally gets the time from its own server during the OTA check, which Gemini mode skips.
// Without a valid clock every HTTPS certificate looks "not yet valid" and the TLS handshake fails.
bool TimeValid() { return time(nullptr) > 1700000000; }   // later than Nov 2023

void SetTimeFromBuild() {
    static const char* kMonths = "JanFebMarAprMayJunJulAugSepOctNovDec";
    char mon[4] = {0};
    int day = 1, year = 2026, h = 0, m = 0, sec = 0;
    sscanf(__DATE__, "%3s %d %d", mon, &day, &year);
    sscanf(__TIME__, "%d:%d:%d", &h, &m, &sec);
    const char* p = strstr(kMonths, mon);
    struct tm t = {};
    t.tm_year = year - 1900;
    t.tm_mon = p ? (int)(p - kMonths) / 3 : 0;
    t.tm_mday = day;
    t.tm_hour = h;
    t.tm_min = m;
    t.tm_sec = sec;
    struct timeval tv = {mktime(&t), 0};
    settimeofday(&tv, nullptr);
}

bool EnsureTime() {
    if (TimeValid()) return true;
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_err_t e = esp_netif_sntp_init(&cfg);
    if (e == ESP_OK || e == ESP_ERR_INVALID_STATE) {
        esp_netif_sntp_sync_wait(pdMS_TO_TICKS(15000));
    }
    if (TimeValid()) return true;
    ESP_LOGW(TAG, "SNTP failed; using firmware build time as a fallback clock");
    SetTimeFromBuild();
    return false;
}

// Breadcrumb that survives a crash/reboot (RTC memory) so the next boot can say where it died.
RTC_NOINIT_ATTR uint32_t g_stage_magic;
RTC_NOINIT_ATTR char g_stage[16];

void SetStage(const char* s) {
    strncpy(g_stage, s, sizeof(g_stage) - 1);
    g_stage[sizeof(g_stage) - 1] = 0;
    g_stage_magic = 0xC0DE5A5A;
}

std::string DescribeLastReset() {
    const char* why = nullptr;
    switch (esp_reset_reason()) {
        case ESP_RST_PANIC:    why = "crash (panic)"; break;
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT:      why = "watchdog"; break;
        case ESP_RST_BROWNOUT: why = "BROWNOUT (5V dipped)"; break;
        default: break;
    }
    if (!why) return "";
    std::string m = std::string("Last reset: ") + why;
    if (g_stage_magic == 0xC0DE5A5A) m += std::string(" during ") + g_stage;
    return m;
}

bool HasIp() {
    esp_netif_t* n = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!n) return false;
    esp_netif_ip_info_t ip;
    return esp_netif_get_ip_info(n, &ip) == ESP_OK && ip.ip.addr != 0;
}

// ---- Wi-Fi transmit power cap (fewer current spikes on a weak 5 V rail -> no brownout / white screen) ----
void WifiPowerHandler(void*, esp_event_base_t, int32_t id, void*) {
    if (id == WIFI_EVENT_STA_START || id == WIFI_EVENT_STA_CONNECTED) {
        esp_wifi_set_max_tx_power(GEMINI_WIFI_TX_POWER_QDBM);
    }
}

// Call BEFORE the network starts, so the cap is applied the moment the radio comes up.
void InstallWifiPowerCap() {
    esp_event_loop_create_default();   // returns an error if it already exists: harmless
    esp_err_t e = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &WifiPowerHandler, nullptr);
    if (e != ESP_OK) ESP_LOGW(TAG, "wifi power-cap handler not installed (0x%x)", (unsigned)e);
}

void ApplyWifiPowerCap() {
    esp_wifi_set_max_tx_power(GEMINI_WIFI_TX_POWER_QDBM);
    int8_t p = 0;
    if (esp_wifi_get_max_tx_power(&p) == ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi max TX power = %.2f dBm", (double)p * 0.25);
    }
}

struct PsramDeleter {
    void operator()(int16_t* p) const { heap_caps_free(p); }
};
using PsramPcm = std::unique_ptr<int16_t, PsramDeleter>;

PsramPcm AllocPcm(size_t samples) {
    return PsramPcm(static_cast<int16_t*>(heap_caps_malloc(samples * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
}

// Linear-interpolation resampler. Returns number of output samples.
size_t Resample(const int16_t* in, size_t n, int in_rate, int16_t* out, size_t cap, int out_rate) {
    if (n == 0 || cap == 0) return 0;
    if (in_rate == out_rate) {
        size_t c = std::min(n, cap);
        memcpy(out, in, c * 2);
        return c;
    }
    size_t outn = (size_t)((uint64_t)n * out_rate / in_rate);
    outn = std::min(outn, cap);
    const float ratio = (float)in_rate / (float)out_rate;
    for (size_t i = 0; i < outn; i++) {
        float pos = i * ratio;
        size_t idx = (size_t)pos;
        float frac = pos - (float)idx;
        int s0 = in[std::min(idx, n - 1)];
        int s1 = in[std::min(idx + 1, n - 1)];
        out[i] = (int16_t)(s0 + (s1 - s0) * frac);
    }
    return outn;
}

// Records until silence; returns number of 16 kHz mono samples written to out16.   (old /voice path)
size_t Record(AudioCodec* codec, int16_t* out16, size_t cap16) {
    const int rate = codec->input_sample_rate();
    const int ch = std::max(1, codec->input_channels());
    const size_t frame = (size_t)rate * 30 / 1000;
    const size_t max_native = (size_t)rate * GEMINI_MAX_RECORD_MS / 1000;

    PsramPcm native = AllocPcm(max_native);
    if (!native) return 0;
    std::vector<int16_t> buf(frame * ch);

    codec->EnableInput(true);
    size_t n = 0;
    bool speech = false;
    int fails = 0;
    const int64_t t0 = NowMs();
    int64_t last_voice = t0;
    while (n + frame <= max_native) {
        if (!codec->InputData(buf)) {
            if (++fails > 200) break;
            SleepMs(5);
            continue;
        }
        int64_t sum = 0;
        for (size_t i = 0; i < frame; i++) {
            int16_t s = buf[i * ch];  // channel 0 = microphone
            native.get()[n + i] = s;
            sum += s < 0 ? -s : s;
        }
        n += frame;
        const int64_t now = NowMs();
        if ((int)(sum / (int64_t)frame) > GEMINI_VAD_THRESHOLD) { speech = true; last_voice = now; }
        if (speech && now - last_voice > GEMINI_SILENCE_MS) break;
        if (!speech && now - t0 > GEMINI_NO_SPEECH_MS) break;
    }
    codec->EnableInput(false);
    if (!speech) return 0;
    return Resample(native.get(), n, rate, out16, cap16, 16000);
}

// A short press of BOOT (released within GEMINI_TAP_MAX_MS). Poll() returns true once per tap.
class Tap {
public:
    bool Poll() {
        const int64_t now = NowMs();
        if (Pressed()) {
            if (down_ < 0) down_ = now;
            return false;
        }
        if (down_ >= 0) {
            const int64_t held = now - down_;
            down_ = -1;
            return held >= 40 && held < GEMINI_TAP_MAX_MS;
        }
        return false;
    }

private:
    int64_t down_ = -1;
};

void EyesIdle() {
    GeminiEyes::SetMode(EyeMode::kIdle);
    GeminiEyes::SetEmotion(EyeEmotion::kNeutral);
}

// ---- BOOT shortcuts guide: shown ~6 s at start-up and whenever the user says "show help" ----
// Runs in its own small task so a Live conversation is never stalled by it.
std::atomic<bool> g_help_busy{false};
std::string g_help_first;   // optional extra first line (e.g. the last-reset notice); written before the task starts

const char* const kHelpLines[] = {
    "BOOT tap: talk / stop",
    "Hold 1.5-5 s: switch XiaoZhi",
    "Hold 5 s: back to boot menu",
    "Say: show help",
};

void HelpTask(void*) {
    const int n = (int)(sizeof(kHelpLines) / sizeof(kHelpLines[0]));
    const int per = std::max(800, GEMINI_HELP_MS / n);
    if (!g_help_first.empty()) {
        Caption(g_help_first, 3000);
        SleepMs(3000);
    }
    for (int i = 0; i < n; i++) {
        Caption(kHelpLines[i], per);
        SleepMs(per);
    }
    g_help_busy.store(false);
    vTaskDelete(nullptr);
}

void ShowHelp(const std::string& first = "") {
    if (g_help_busy.exchange(true)) return;
    g_help_first = first;
    if (xTaskCreate(HelpTask, "gemini_help", 4096, nullptr, 2, nullptr) != pdPASS) g_help_busy.store(false);
}

// ---- hardware-reset the ST7789 right before a software reboot into ANOTHER app / the default Chinese mode ----
// CS is tied to GND on this TFT, so after esp_restart() the panel can keep showing white unless its RST pin is
// pulsed. Only called on the way OUT of Gemini mode; Gemini mode's own display init is not touched.
// Uses busy-wait delays (esp_rom_delay_us) so it also works before the FreeRTOS scheduler is running.
void PulseLcdReset() {
    const gpio_num_t rst = GEMINI_LCD_RST_GPIO;   // GPIO_NUM_3 = DISPLAY_RST_PIN
    gpio_reset_pin(rst);               // take the pad back as a plain GPIO, even if the LCD driver freed or locked it
    gpio_set_direction(rst, GPIO_MODE_OUTPUT);
    gpio_set_level(rst, 0);
    esp_rom_delay_us(50 * 1000);       // RST low 50 ms
    gpio_set_level(rst, 1);
    esp_rom_delay_us(150 * 1000);      // RST high 150 ms: panel finishes its internal reset
}

// Hardware-reset the panel at the very start of boot, BEFORE the board constructs the display (so before SetupUI()).
// It must not run later than that: once the board has initialised the ST7789, a reset would wipe its init
// (orientation, colour order, display-on) and leave the screen blank/white until the next full init.
// Constructor priority 101 = as early as user code can run (before app_main and before any Board object exists).
__attribute__((constructor(101))) void EarlyLcdReset() { PulseLcdReset(); }

// ---- never restart while BOOT is held: GPIO0 low during reset can drop the chip into ROM download mode ----
// reset_lcd = true for restarts that leave Gemini mode (default Chinese mode / boot menu).
void RestartWhenReleased(bool reset_lcd = false) {
    for (int i = 0; i < 150 && Pressed(); i++) SleepMs(20);   // wait up to 3 s for release
    SleepMs(100);
    if (reset_lcd) PulseLcdReset();
    esp_restart();
}

// ---- one-shot recovery from a fatal Wi-Fi / TLS drop ----
// One clean esp_restart() back into the saved mode (the NVS backend key is untouched, so Gemini mode comes back).
// The RTC counter makes it strictly one-shot: if the restart did not cure it, we stay put and show the error
// instead of rebooting forever. It is cleared after a successful Live session or 2 minutes of stable Wi-Fi.
constexpr uint32_t kFatalMagic = 0xFA7A11ED;
RTC_NOINIT_ATTR uint32_t g_fatal_magic;
RTC_NOINIT_ATTR uint32_t g_fatal_tries;

bool FatalAlreadyTried() { return g_fatal_magic == kFatalMagic && g_fatal_tries >= 1; }

void ClearFatal() {
    g_fatal_magic = kFatalMagic;
    g_fatal_tries = 0;
}

// Returns only if it did NOT restart (already tried once).
bool RecoverRestart(const char* why) {
    if (FatalAlreadyTried()) {
        ESP_LOGE(TAG, "%s: a recovery restart was already tried; staying up", why);
        Caption(std::string(why) + " - tap BOOT to retry", 6000);
        return false;
    }
    g_fatal_magic = kFatalMagic;
    g_fatal_tries = 1;
    ESP_LOGE(TAG, "%s: restarting once into the saved mode", why);
    Caption(std::string(why) + " - restarting", 2000);
    SleepMs(600);
    RestartWhenReleased();   // does not return; stays in Gemini mode, so no LCD reset pulse here
    return true;
}

// ---- old record-then-reply turn through the Worker's /voice route (fallback) ----
void VoiceTurn(AudioCodec* codec) {
    const size_t cap16 = (size_t)16000 * GEMINI_MAX_RECORD_MS / 1000 + 1600;
    PsramPcm rec = AllocPcm(cap16);
    if (!rec) { Caption("Out of memory", 3000); return; }

    SetStage("listen");
    GeminiEyes::SetMode(EyeMode::kListening);
    Caption("Listening...");
    Beep(codec, 1000, 100);          // 1 beep = speak now
    SleepMs(150);
    size_t n16 = Record(codec, rec.get(), cap16);
    if (n16 < 4800) {
        SetStage("idle");
        Caption("No speech", 2000);
        Beep(codec, 500, 150);
        SleepMs(500);
        EyesIdle();
        return;
    }

    SetStage("voice");
    GeminiEyes::SetMode(EyeMode::kThinking);
    Caption("Thinking...");
    const int out_rate = codec->output_sample_rate();
    std::vector<int16_t> out;
    bool playing = false;

    auto on_text = [&](const std::string& text) {
        ESP_LOGW(TAG, "reply: %s", text.c_str());
        Detail("assistant", Clip(text, 400), 6000);
        GeminiEyes::SetMode(EyeMode::kSpeaking);
    };
    // PCM arrives in ~2 KB chunks and goes straight to the codec: no large audio buffer anywhere.
    auto sink = [&](const int16_t* pcm, size_t n, int rate) {
        if (!playing) {
            codec->EnableOutput(true);
            playing = true;
            SetStage("play");
        }
        out.resize((size_t)((uint64_t)n * out_rate / rate) + 2);
        size_t m = Resample(pcm, n, rate, out.data(), out.size(), out_rate);
        out.resize(m);
        codec->OutputData(out);
        return true;
    };

    auto r = GeminiClient::Voice(rec.get(), n16, on_text, sink);
    rec.reset();
    if (playing) {
        SleepMs(200);
        codec->EnableOutput(false);
    }
    SetStage("idle");

    if (!r.ok) {
        ESP_LOGE(TAG, "voice failed: %s", r.error.c_str());
        GeminiEyes::SetMode(EyeMode::kError);
        Detail("system", "Voice: " + Brief(r.error, 110), 5000);
        Beep(codec, 300, 400);       // long low beep = error
        SleepMs(1500);
    } else if (!r.tts_error.empty()) {
        ESP_LOGE(TAG, "no audio: %s", r.tts_error.c_str());
        Detail("assistant", Clip(r.reply_text, 300) + "\n[no audio: " + Brief(r.tts_error, 90) + "]", 6000);
        Beep(codec, 400, 250);
        SleepMs(1000);
    }
    EyesIdle();
}

// ---- internet radio until the user taps BOOT ----
// The Worker returns several stream URLs for one request; if a stream is dead (or dies for good) the next one is tried.
void PlayRadio(AudioCodec* codec, const std::vector<GeminiLive::RadioCandidate>& cands) {
    SetStage("radio");
    GeminiEyes::SetMode(EyeMode::kRadio);
    Tap tap;

    std::string last_error = "no stream";
    bool stopped_by_user = false;
    bool retried_long_run = false;
    size_t i = 0;
    while (i < cands.size()) {
        const GeminiLive::RadioCandidate& c = cands[i];
        Caption(i == 0 ? "Tuning: " + c.name : "Trying another station...");
        const int64_t t0 = NowMs();
        auto rr = GeminiRadio::Play(c.url, c.name, [&] { return tap.Poll(); }, [](const std::string& s) { Caption(s); });
        if (rr.ok) { stopped_by_user = true; break; }
        last_error = rr.error;
        ESP_LOGW(TAG, "radio candidate %u failed: %s", (unsigned)i, rr.error.c_str());
        // A stream that played for a while and then dropped was a good one: give it one fresh start first.
        if (NowMs() - t0 > 30000 && !retried_long_run) {
            retried_long_run = true;
            continue;
        }
        i++;
    }
    SetStage("idle");
    if (!stopped_by_user) {
        ESP_LOGE(TAG, "radio failed: %s", last_error.c_str());
        GeminiEyes::SetMode(EyeMode::kError);
        Caption(last_error, 5000);
        Beep(codec, 300, 400);
        SleepMs(1500);
    }
    EyesIdle();
}

// ---- one Live conversation (BOOT tap to start, BOOT tap or silence to end) ----
void Conversation(AudioCodec* codec) {
    if (!(GEMINI_LIVE_ENABLED && g_audio_ok)) {
        VoiceTurn(codec);
        return;
    }

    // No beep here on purpose: the speaker amp stays off while Wi-Fi / TLS connect (current spike = white screen).
    SetStage("live");
    Tap tap;

    GeminiLive::Events ev;
    ev.on_state = [](GeminiLive::State s) {
        switch (s) {
            case GeminiLive::State::kConnecting: GeminiEyes::SetMode(EyeMode::kThinking); break;
            case GeminiLive::State::kListening:  GeminiEyes::SetMode(EyeMode::kListening); break;
            case GeminiLive::State::kThinking:   GeminiEyes::SetMode(EyeMode::kThinking); break;
            case GeminiLive::State::kSpeaking:   GeminiEyes::SetMode(EyeMode::kSpeaking); break;
        }
    };
    ev.on_emotion = [](const std::string& e) { GeminiEyes::SetEmotion(e.c_str()); };
    ev.on_status = [](const std::string& t) { Caption(t); };
    ev.on_help = []() { ShowHelp(); };

    GeminiLive::Result r = GeminiLive::RunSession(codec, ev, [&] { return tap.Poll(); });
    SetStage("idle");
    Caption("");
    if (r.opened) ClearFatal();      // the network works: re-arm the one-shot recovery

    if (r.radio) {
        std::vector<GeminiLive::RadioCandidate> cands = r.radio_candidates;
        if (cands.empty() && !r.radio_url.empty()) cands.push_back({r.radio_name, r.radio_url});
        PlayRadio(codec, cands);
        return;
    }
    if (!r.opened) {
        ESP_LOGE(TAG, "live failed before opening: %s", r.error.c_str());
        const bool net_fatal = !HasIp() || r.error.find("TLS") != std::string::npos ||
                               r.error.find("no response") != std::string::npos;
        if (net_fatal) RecoverRestart(HasIp() ? "TLS/network error" : "Wi-Fi lost");   // returns only if already tried
        if (GEMINI_LIVE_FALLBACK_TO_VOICE) {
            // The caption is the bare error line (the eyes caption holds ~48 characters), shown for 8 s so it can be read.
            GeminiEyes::SetMode(EyeMode::kError);
            Caption(r.error, GEMINI_ERROR_CAPTION_MS);
            SleepMs(GEMINI_ERROR_CAPTION_MS);
            VoiceTurn(codec);                 // same tap, old record-then-reply path
        } else {
            GeminiEyes::SetMode(EyeMode::kError);
            Caption(r.error, GEMINI_ERROR_CAPTION_MS);
            Beep(codec, 300, 400);
            SleepMs(GEMINI_ERROR_CAPTION_MS);
            EyesIdle();
        }
        return;
    }
    if (!r.ok) {
        ESP_LOGE(TAG, "live ended with error: %s", r.error.c_str());
        GeminiEyes::SetMode(EyeMode::kError);
        Caption(r.error, GEMINI_ERROR_CAPTION_MS);
        Beep(codec, 300, 400);
        SleepMs(GEMINI_ERROR_CAPTION_MS);
    } else {
        Beep(codec, 600, 80);             // soft low beep = conversation ended
    }
    EyesIdle();
}

// Same mechanism your USB-Hub firmware uses to return to the menu.
void GoToBootMenu() {
    const esp_partition_t* menu = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, GEMINI_MENU_PARTITION);
    if (menu == nullptr) {
        ESP_LOGE(TAG, "partition '%s' not found", GEMINI_MENU_PARTITION);
        return;
    }
    if (esp_ota_set_boot_partition(menu) != ESP_OK) {
        ESP_LOGE(TAG, "could not select '%s'", GEMINI_MENU_PARTITION);
        return;
    }
    ESP_LOGW(TAG, "returning to %s", GEMINI_MENU_PARTITION);
    RestartWhenReleased(true);        // leaving Gemini mode: hardware-reset the LCD first
}

// Always-on BOOT button watcher (both modes).
//   hold >= 5 s (while held)            -> back to boot-menu
//   hold 1.5 s .. 5 s, then release     -> switch backend (default <-> gemini)
//       works at any time, in both modes
void ButtonWatcherTask(void*) {
    InitButton();
    const bool gemini_mode = GeminiApp::IsGeminiSelected();
    int64_t pressed_at = -1;
    bool menu_done = false;
    while (true) {
        const int64_t now = NowMs();
        if (Pressed()) {
            if (pressed_at < 0) {
                pressed_at = now;
                menu_done = false;
            }
            if (!menu_done && now - pressed_at >= GEMINI_MENU_HOLD_MS) {
                menu_done = true;
                GoToBootMenu();  // returns only on failure
            }
        } else if (pressed_at >= 0) {
            const int64_t held = now - pressed_at;
            pressed_at = -1;
            if (!menu_done && held >= GEMINI_TOGGLE_HOLD_MS && held < GEMINI_MENU_HOLD_MS) {
                GeminiApp::SetGeminiSelected(!gemini_mode);
                ESP_LOGW(TAG, "backend -> %s, restarting", gemini_mode ? "default" : "gemini");
                // Gemini -> default: pulse the LCD reset so the ST7789 wakes up cleanly in default Chinese mode.
                // Default -> Gemini: Gemini mode initialises its own screen, so no pulse.
                RestartWhenReleased(gemini_mode);
            }
        }
        SleepMs(20);
    }
}

}  // namespace

bool GeminiApp::IsGeminiSelected() {
    const bool def = strcmp(GEMINI_DEFAULT_BACKEND, "gemini") == 0;
    nvs_handle_t h;
    if (nvs_open(GEMINI_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return def;
    char buf[16] = {0};
    size_t len = sizeof(buf);
    esp_err_t e = nvs_get_str(h, GEMINI_NVS_KEY, buf, &len);
    nvs_close(h);
    if (e != ESP_OK) return def;
    return strcmp(buf, "gemini") == 0;
}

void GeminiApp::SetGeminiSelected(bool on) {
    nvs_handle_t h;
    if (nvs_open(GEMINI_NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, GEMINI_NVS_KEY, on ? "gemini" : "default");
    nvs_commit(h);
    nvs_close(h);
}

void GeminiApp::StartButtonWatcher() {
    xTaskCreate(ButtonWatcherTask, "gemini_btn", 5120, nullptr, 2, nullptr);
}

void GeminiApp::Run() {
    auto& board = Board::GetInstance();
    AudioCodec* codec = board.GetAudioCodec();
    InitButton();

    // Application::Initialize() normally builds the on-screen layout; without it the LCD stays blank/white.
    // (Done before anything else touches the display; the eyes are only added later, on top of this UI.)
    if (auto* d = board.GetDisplay()) d->SetupUI();
    if (auto* bl = board.GetBacklight()) bl->SetBrightness(GEMINI_BACKLIGHT_PERCENT);   // not saved to settings
    const std::string last_reset = DescribeLastReset();
    if (!last_reset.empty()) {
        ESP_LOGW(TAG, "%s", last_reset.c_str());
        if (auto* d = board.GetDisplay()) d->SetChatMessage("system", last_reset.c_str());
    }
    SetStage("boot");
    codec->Start();
    codec->EnableOutput(false);                     // speaker amp stays off while Wi-Fi / TLS come up
    codec->EnableInput(false);
    g_audio_ok = GeminiAudio::Init(codec);          // after Start(): applies the volume, starts the playback task
    if (!g_audio_ok) ESP_LOGE(TAG, "GeminiAudio init failed (PSRAM?): Live and radio are disabled, /voice still works");

    Status("Connecting Wi-Fi");
    InstallWifiPowerCap();                          // the TX power cap is applied as soon as the Wi-Fi radio starts
    board.StartNetwork();
    for (int waited = 0; !HasIp() && waited < 60000; waited += 250) SleepMs(250);
    if (!HasIp()) {
        ESP_LOGE(TAG, "no Wi-Fi; falling back to default backend");
        Beep(codec, 300, 300); Beep(codec, 300, 300); Beep(codec, 300, 300);   // 3 low beeps = no Wi-Fi
        SetGeminiSelected(false);
        PulseLcdReset();                            // switching to default Chinese mode: wake the ST7789 cleanly
        esp_restart();
    }
    ApplyWifiPowerCap();

    Status("Syncing time");
    const bool ntp_ok = EnsureTime();
    time_t now = time(nullptr);
    struct tm tmv = {};
    gmtime_r(&now, &tmv);
    ESP_LOGW(TAG, "clock: %04d-%02d-%02d (%s)", tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, ntp_ok ? "NTP" : "build-time fallback");

    Status("Gemini ready");
    if (GEMINI_EYES_ENABLED) {
        if (GeminiEyes::Show()) EyesIdle();
        else ESP_LOGW(TAG, "eyes unavailable; using the normal UI");
    }
    {
        // Start-up shortcuts guide (about 6 s). Without the eyes it goes to the status bar, plus a one-time chat line.
        ShowHelp(last_reset);
        if (!GeminiEyes::IsShown()) {
            std::string ready = ntp_ok ? "Tap BOOT, then speak" : "Tap BOOT, then speak (clock: fallback)";
            if (!last_reset.empty()) ready = last_reset + "\n" + ready;
            Detail("system", ready);
        }
    }
    SetStage("idle");
    Beep(codec, 880, 120);               // rising 2 beeps = Gemini mode is up
    Beep(codec, 1320, 120);
    ESP_LOGW(TAG, "Gemini mode ready (live=%d audio=%d eyes=%d). Short press BOOT = talk / stop, hold 1.5-5 s = default backend, hold 5 s = boot menu.",
             (int)GEMINI_LIVE_ENABLED, (int)g_audio_ok, (int)GeminiEyes::IsShown());

    int64_t last_check = 0, no_ip_since = -1, ip_since = NowMs();
    bool fatal_cleared = false;
    while (true) {
        if (Pressed()) {
            const int64_t t = NowMs();
            while (Pressed()) SleepMs(20);
            const int64_t d = NowMs() - t;
            if (d >= 40 && d < GEMINI_TOGGLE_HOLD_MS) Conversation(codec);   // longer holds are handled by the watcher
        }

        // Wi-Fi watchdog (once a second): a long outage while idle = one clean restart into the saved mode.
        const int64_t tnow = NowMs();
        if (tnow - last_check >= 1000) {
            last_check = tnow;
            if (HasIp()) {
                no_ip_since = -1;
                if (ip_since < 0) ip_since = tnow;
                if (!fatal_cleared && tnow - ip_since > 120000) {
                    ClearFatal();                // two stable minutes: re-arm the one-shot recovery
                    fatal_cleared = true;
                }
            } else {
                ip_since = -1;
                if (no_ip_since < 0) no_ip_since = tnow;
                if (tnow - no_ip_since > GEMINI_WIFI_LOST_MS) {
                    RecoverRestart("Wi-Fi lost");     // returns only if a restart was already tried
                    no_ip_since = tnow;
                }
            }
        }
        SleepMs(20);
    }
}
