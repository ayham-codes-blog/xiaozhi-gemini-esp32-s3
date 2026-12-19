#include "gemini_app.h"
#include "gemini_client.h"
#include "gemini_config.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <driver/gpio.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_netif.h>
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
    if (!rec) { Status("Out of memory"); return; }

    Status("Listening...");
    size_t n16 = Record(codec, rec.get(), cap16);
    if (n16 < 4800) { Status("No speech"); SleepMs(800); Status("Gemini ready"); return; }

    Status("Thinking...");
    auto r = GeminiClient::Chat(rec.get(), n16);
    rec.reset();
    if (!r.ok) {
        ESP_LOGE(TAG, "chat failed: %s", r.error.c_str());
        Status("Chat error");
        SleepMs(1500);
        Status("Gemini ready");
        return;
    }
    ESP_LOGW(TAG, "reply: %s", r.text.c_str());

    Status("Speaking...");
    const int out_rate = codec->output_sample_rate();
    codec->EnableOutput(true);
    std::vector<int16_t> out;
    std::string err;
    bool ok = GeminiClient::Speak(r.text, [&](const int16_t* pcm, size_t n) {
        out.resize(out_rate == 16000 ? n : (size_t)((uint64_t)n * out_rate / 16000) + 2);
        size_t m = Resample(pcm, n, 16000, out.data(), out.size(), out_rate);
        out.resize(m);
        codec->OutputData(out);
        return true;
    }, &err);
    SleepMs(200);
    codec->EnableOutput(false);
    if (!ok) {
        ESP_LOGE(TAG, "tts failed: %s", err.c_str());
        Status("TTS error");
        SleepMs(1500);
    }
    Status("Gemini ready");
}

void ToggleWatcherTask(void*) {
    InitButton();
    const int64_t start = NowMs();
    int64_t held = -1;
    while (NowMs() - start < GEMINI_TOGGLE_WINDOW_MS) {
        if (Pressed()) {
            if (held < 0) held = NowMs();
            if (NowMs() - held >= GEMINI_TOGGLE_HOLD_MS) {
                GeminiApp::SetGeminiSelected(true);
                ESP_LOGW(TAG, "backend -> gemini, restarting");
                SleepMs(300);
                esp_restart();
            }
        } else {
            held = -1;
        }
        SleepMs(20);
    }
    vTaskDelete(nullptr);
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

void GeminiApp::StartToggleWatcher() {
    xTaskCreate(ToggleWatcherTask, "gemini_toggle", 3072, nullptr, 2, nullptr);
}

void GeminiApp::Run() {
    auto& board = Board::GetInstance();
    AudioCodec* codec = board.GetAudioCodec();
    InitButton();

    codec->Start();
    Status("Connecting Wi-Fi");
    board.StartNetwork();
    for (int waited = 0; !HasIp() && waited < 60000; waited += 250) SleepMs(250);
    if (!HasIp()) {
        ESP_LOGE(TAG, "no Wi-Fi; falling back to default backend");
        SetGeminiSelected(false);
        esp_restart();
    }

    Status("Gemini ready");
    ESP_LOGW(TAG, "Gemini mode ready. Short press BOOT = talk, hold %d ms = back to default.", GEMINI_BACK_HOLD_MS);
    while (true) {
        if (Pressed()) {
            const int64_t t = NowMs();
            while (Pressed() && NowMs() - t < GEMINI_BACK_HOLD_MS) SleepMs(20);
            if (Pressed()) {
                SetGeminiSelected(false);
                Status("Back to default");
                SleepMs(500);
                esp_restart();
            }
            if (NowMs() - t > 40) Converse(codec);
        }
        SleepMs(20);
    }
}
