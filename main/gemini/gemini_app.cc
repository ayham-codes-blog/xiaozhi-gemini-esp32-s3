#include "gemini_app.h"
#include "gemini_client.h"
#include "gemini_config.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include <ctime>
#include <sys/time.h>

#include <driver/gpio.h>
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_netif_sntp.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_system.h>
#include <esp_timer.h>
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

static const char* TAG = "GeminiApp";

#ifndef GEMINI_MENU_PARTITION
#define GEMINI_MENU_PARTITION "boot-menu"   // partition label of your boot menu
#endif
#ifndef GEMINI_MENU_HOLD_MS
#define GEMINI_MENU_HOLD_MS 5000            // hold BOOT this long to go back to the boot menu
#endif

namespace {

const gpio_num_t kBtn = static_cast<gpio_num_t>(GEMINI_TOGGLE_GPIO);

int64_t NowMs() { return esp_timer_get_time() / 1000; }
void SleepMs(int ms) { vTaskDelay(pdMS_TO_TICKS(ms)); }
bool Pressed() { return gpio_get_level(kBtn) == 0; }

void InitButton() {
    gpio_set_direction(kBtn, GPIO_MODE_INPUT);
    gpio_set_pull_mode(kBtn, GPIO_PULLUP_ONLY);
}

void Status(const char* s) {
    auto* d = Board::GetInstance().GetDisplay();
    if (d) d->SetStatus(s);
}

// Audible feedback (the display may be unusable): short sine beep through the normal speaker path.
void Beep(AudioCodec* codec, int freq_hz, int ms) {
    const int rate = codec->output_sample_rate();
    const size_t n = (size_t)rate * ms / 1000;
    const size_t fade = (size_t)rate / 100;   // 10 ms fade in/out avoids clicks
    std::vector<int16_t> pcm(n);
    for (size_t i = 0; i < n; i++) {
        float env = 1.0f;
        if (i < fade) env = (float)i / (float)fade;
        else if (n - i < fade) env = (float)(n - i) / (float)fade;
        pcm[i] = (int16_t)(sinf(2.0f * 3.14159265f * (float)freq_hz * (float)i / (float)rate) * 9000.0f * env);
    }
    codec->EnableOutput(true);
    codec->OutputData(pcm);
    SleepMs(80);
    codec->EnableOutput(false);
}

// Detailed message in the main area of the screen (errors, replies).
void Show(const char* role, const std::string& text) {
    auto* d = Board::GetInstance().GetDisplay();
    if (d) d->SetChatMessage(role, text.c_str());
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

bool HasIp() {
    esp_netif_t* n = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!n) return false;
    esp_netif_ip_info_t ip;
    return esp_netif_get_ip_info(n, &ip) == ESP_OK && ip.ip.addr != 0;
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

// Records until silence; returns number of 16 kHz mono samples written to out16.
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

void Converse(AudioCodec* codec) {
    const size_t cap16 = (size_t)16000 * GEMINI_MAX_RECORD_MS / 1000 + 1600;
    PsramPcm rec = AllocPcm(cap16);
    if (!rec) { Status("Out of memory"); Show("system", "Out of memory"); return; }

    SetStage("listen");
    Status("Listening...");
    Show("system", "Speak now...");
    Beep(codec, 1000, 100);          // 1 beep = speak now
    SleepMs(150);
    size_t n16 = Record(codec, rec.get(), cap16);
    if (n16 < 4800) {
        SetStage("idle");
        Status("No speech");
        Show("system", "No speech heard");
        Beep(codec, 500, 150);
        SleepMs(500);
        Status("Gemini ready");
        return;
    }

    SetStage("voice");
    Status("Thinking...");
    const int out_rate = codec->output_sample_rate();
    std::vector<int16_t> out;
    bool playing = false;

    auto on_text = [&](const std::string& text) {
        ESP_LOGW(TAG, "reply: %s", text.c_str());
        Show("assistant", Clip(text, 400));
        Status("Speaking...");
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
        Status("Voice error");
        Show("system", "Voice: " + Brief(r.error, 110));
        Beep(codec, 300, 400);       // long low beep = error
        SleepMs(1500);
    } else if (!r.tts_error.empty()) {
        ESP_LOGE(TAG, "no audio: %s", r.tts_error.c_str());
        Status("No audio");
        Show("assistant", Clip(r.reply_text, 300) + "\n[no audio: " + Brief(r.tts_error, 90) + "]");
        Beep(codec, 400, 250);
        SleepMs(1000);
    }
    Status("Gemini ready");
}

// Never restart while BOOT is held: GPIO0 low during reset can drop the chip into ROM download mode.
void RestartWhenReleased() {
    for (int i = 0; i < 150 && Pressed(); i++) SleepMs(20);   // wait up to 3 s for release
    SleepMs(100);
    esp_restart();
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
    RestartWhenReleased();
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
                RestartWhenReleased();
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
    if (auto* d = board.GetDisplay()) d->SetupUI();
    const std::string last_reset = DescribeLastReset();
    if (!last_reset.empty()) {
        ESP_LOGW(TAG, "%s", last_reset.c_str());
        Show("system", last_reset);
    }
    SetStage("boot");
    codec->Start();
    Status("Connecting Wi-Fi");
    board.StartNetwork();
    for (int waited = 0; !HasIp() && waited < 60000; waited += 250) SleepMs(250);
    if (!HasIp()) {
        ESP_LOGE(TAG, "no Wi-Fi; falling back to default backend");
        Beep(codec, 300, 300); Beep(codec, 300, 300); Beep(codec, 300, 300);   // 3 low beeps = no Wi-Fi
        SetGeminiSelected(false);
        esp_restart();
    }

    Status("Syncing time");
    const bool ntp_ok = EnsureTime();
    time_t now = time(nullptr);
    struct tm tmv = {};
    gmtime_r(&now, &tmv);
    ESP_LOGW(TAG, "clock: %04d-%02d-%02d (%s)", tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, ntp_ok ? "NTP" : "build-time fallback");

    Status("Gemini ready");
    {
        std::string ready = ntp_ok ? "Tap BOOT, then speak" : "Tap BOOT, then speak (clock: fallback)";
        if (!last_reset.empty()) ready = last_reset + "\n" + ready;
        Show("system", ready);
    }
    SetStage("idle");
    Beep(codec, 880, 120);               // rising 2 beeps = Gemini mode is up
    Beep(codec, 1320, 120);
    ESP_LOGW(TAG, "Gemini mode ready. Short press BOOT = talk, hold 1.5-5 s = default backend, hold 5 s = boot menu.");
    while (true) {
        if (Pressed()) {
            const int64_t t = NowMs();
            while (Pressed()) SleepMs(20);
            const int64_t d = NowMs() - t;
            if (d >= 40 && d < GEMINI_TOGGLE_HOLD_MS) Converse(codec);   // longer holds are handled by the watcher
        }
        SleepMs(20);
    }
}
