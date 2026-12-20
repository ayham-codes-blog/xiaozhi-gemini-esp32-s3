#include "gemini_audio.h"
#include "gemini_config.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#if __has_include("audio_codec.h")
#include "audio_codec.h"
#else
#include "audio/audio_codec.h"
#endif

static const char* TAG = "GeminiAudio";

namespace {

// The codec call chain (I2S + codec driver + logging) needs more than 4 KB on some boards.
constexpr int kTaskStack = GEMINI_PLAY_TASK_STACK < 6144 ? 6144 : GEMINI_PLAY_TASK_STACK;
constexpr size_t kTmpInSamples = 2048;   // input scratch for one chunk (heap, not stack)
constexpr size_t kMaxOutChunk = 1024;    // output samples per chunk, upper bound (covers up to ~48 kHz at 20 ms)

struct Ctx {
    AudioCodec* codec = nullptr;
    uint8_t* ring = nullptr;
    size_t cap = 0;
    size_t rd = 0, wr = 0, fill = 0;          // all guarded by mtx
    SemaphoreHandle_t mtx = nullptr;

    volatile bool session = false;            // a playback session is open
    volatile bool tail = false;               // producer says: play out the rest now (guarded by mtx)
    volatile bool stop_req = false;
    volatile uint32_t gen = 0;                // bumped by Flush/Stop/Begin (guarded by mtx)
    volatile bool playing = false;            // consumer is feeding the codec
    volatile bool output_on = false;          // speaker amp enabled by us
    size_t prebuffer = GEMINI_PREBUFFER_BYTES;

    uint32_t phase = 0;                       // resampler fractional position (16.16), consumer only
    int16_t* tmp_in = nullptr;
    std::vector<int16_t> out;                 // consumer only
    std::atomic<int> level{0};
    std::atomic<uint32_t> underruns{0};
    TaskHandle_t task = nullptr;
};

Ctx* g = nullptr;

int64_t NowMs() { return esp_timer_get_time() / 1000; }
void DelayMs(int ms) { vTaskDelay(std::max<TickType_t>(1, pdMS_TO_TICKS(ms))); }

struct Lock {
    Lock() { xSemaphoreTake(g->mtx, portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(g->mtx); }
};

// ---- ring helpers (call with the lock held) ----
void RingWrite(const uint8_t* src, size_t n) {
    const size_t first = std::min(n, g->cap - g->wr);
    memcpy(g->ring + g->wr, src, first);
    if (n > first) memcpy(g->ring, src + first, n - first);
    g->wr = (g->wr + n) % g->cap;
    g->fill += n;
}

size_t RingPeek(uint8_t* dst, size_t n) {
    n = std::min(n, g->fill);
    const size_t first = std::min(n, g->cap - g->rd);
    memcpy(dst, g->ring + g->rd, first);
    if (n > first) memcpy(dst + first, g->ring, n - first);
    return n;
}

void RingDrop(size_t n) {
    n = std::min(n, g->fill);
    g->rd = (g->rd + n) % g->cap;
    g->fill -= n;
}

void RingClear() {
    g->rd = g->wr = g->fill = 0;
    g->tail = false;
    g->gen = g->gen + 1;
}

// ---- codec helpers (playback task only) ----
int OutRate() {
    const int r = g->codec->output_sample_rate();
    return r > 0 ? r : GEMINI_PLAY_RATE;
}

void WriteSilence(int ms) {
    const int rate = OutRate();
    size_t left = (size_t)rate * ms / 1000;
    const size_t chunk = std::min<size_t>((size_t)rate * GEMINI_PLAY_CHUNK_MS / 1000, kMaxOutChunk);
    while (left > 0) {
        const size_t n = std::min(left, chunk);
        g->out.assign(n, 0);
        g->codec->OutputData(g->out);
        left -= n;
    }
}

void EnsureOutput(bool on) {
    if (g->output_on == on) return;
    g->codec->EnableOutput(on);
    g->output_on = on;
    if (on) WriteSilence(40);   // let the amp settle before real audio (avoids a pop)
}

enum class Feed { kOk, kUnderrun, kDrained };

// Converts one ~20 ms chunk from the ring (24 kHz mono) to the codec's rate and writes it.
// Streaming linear resampler: the fractional position carries over between chunks, so no clicks at chunk edges.
Feed FeedChunk(bool* fade_in) {
    const int out_rate = OutRate();
    const size_t out_n = std::min<size_t>((size_t)out_rate * GEMINI_PLAY_CHUNK_MS / 1000, kMaxOutChunk);
    const uint32_t step = (uint32_t)(((uint64_t)GEMINI_PLAY_RATE << 16) / (uint32_t)out_rate);

    size_t need_in = (size_t)(((uint64_t)g->phase + (uint64_t)(out_n - 1) * step) >> 16) + 2;
    if (need_in > kTmpInSamples) need_in = kTmpInSamples;

    size_t avail = 0;
    bool tail = false;
    {
        Lock l;
        avail = RingPeek(reinterpret_cast<uint8_t*>(g->tmp_in), need_in * 2) / 2;
        tail = g->tail;
    }
    if (avail == 0) return tail ? Feed::kDrained : Feed::kUnderrun;

    bool last = false;
    if (avail < need_in) {
        if (!tail) return Feed::kUnderrun;
        last = true;                              // final chunk of this turn: pad, then trim below
        const int16_t pad = g->tmp_in[avail - 1];
        for (size_t i = avail; i < need_in; i++) g->tmp_in[i] = pad;
    }

    g->out.resize(out_n);
    uint32_t pos = g->phase;
    for (size_t i = 0; i < out_n; i++) {
        const size_t idx = pos >> 16;
        const int32_t frac = (int32_t)(pos & 0xFFFF);
        const int32_t a = g->tmp_in[idx];
        const int32_t b = g->tmp_in[idx + 1];
        g->out[i] = (int16_t)(a + (int32_t)(((int64_t)(b - a) * frac) >> 16));
        pos += step;
    }

    size_t out_valid = out_n;
    size_t consume = pos >> 16;
    if (last) {
        const uint64_t have = (uint64_t)avail << 16;
        const uint64_t v = have > g->phase ? (have - g->phase) / step : 0;
        out_valid = (size_t)std::min<uint64_t>(out_n, v);
        consume = avail;
        g->phase = 0;
    } else {
        g->phase = pos & 0xFFFF;
    }
    {
        Lock l;
        RingDrop(consume * 2);
    }
    if (out_valid == 0) return Feed::kDrained;
    g->out.resize(out_valid);

    if (*fade_in) {                                // short ramp when starting/resuming
        const size_t m = std::min<size_t>(out_valid, 96);
        for (size_t i = 0; i < m; i++) g->out[i] = (int16_t)((int32_t)g->out[i] * (int32_t)i / (int32_t)m);
        *fade_in = false;
    }
    if (last) {                                    // short ramp at the end of a turn
        const size_t m = std::min<size_t>(out_valid, 96);
        for (size_t i = 0; i < m; i++) {
            const size_t k = out_valid - 1 - i;
            g->out[k] = (int16_t)((int32_t)g->out[k] * (int32_t)i / (int32_t)m);
        }
    }

    int64_t sum = 0;
    for (size_t i = 0; i < out_valid; i++) sum += g->out[i] < 0 ? -g->out[i] : g->out[i];
    const int lvl = std::min<int>(100, (int)(sum / (int64_t)out_valid / 40));
    g->level.store((g->level.load() * 2 + lvl * 2) / 4);

    g->codec->OutputData(g->out);                 // blocks until the DMA has room: this paces the loop
    return last ? Feed::kDrained : Feed::kOk;
}

void PlaybackTask(void*) {
    uint32_t seen_gen = g->gen;
    bool rebuffering = false;
    bool fade_in = false;
    int64_t idle_since = NowMs();

    for (;;) {
        if (g->stop_req) {
            {
                Lock l;
                RingClear();
            }
            seen_gen = g->gen;
            g->playing = false;
            rebuffering = false;
            g->phase = 0;
            if (g->output_on) {
                WriteSilence(100);
                EnsureOutput(false);
            }
            g->level.store(0);
            g->session = false;
            g->stop_req = false;
            continue;
        }
        if (!g->session) {
            g->level.store(g->level.load() * 3 / 4);
            DelayMs(20);
            continue;
        }
        if (seen_gen != g->gen) {                  // flushed: start over with a fresh prebuffer
            seen_gen = g->gen;
            g->playing = false;
            rebuffering = false;
            g->phase = 0;
            idle_since = NowMs();
        }

        size_t fill = 0;
        bool tail = false;
        {
            Lock l;
            fill = g->fill;
            if (!g->playing && g->tail && g->fill == 0) g->tail = false;
            tail = g->tail;
        }

        if (!g->playing) {
            const size_t need = tail ? 1 : (rebuffering ? (size_t)GEMINI_REBUFFER_BYTES : g->prebuffer);
            if (fill >= need) {
                EnsureOutput(true);
                g->playing = true;
                rebuffering = false;
                fade_in = true;
                g->phase = 0;
            } else {
                if (g->output_on && NowMs() - idle_since > 400) EnsureOutput(false);   // amp off while silent
                g->level.store(g->level.load() * 3 / 4);
                DelayMs(10);
                continue;
            }
        }

        const Feed f = FeedChunk(&fade_in);
        if (f == Feed::kUnderrun) {
            const uint32_t n = g->underruns.fetch_add(1) + 1;
            ESP_LOGW(TAG, "underrun #%u (buffered %u bytes); rebuffering", (unsigned)n, (unsigned)g->fill);
            WriteSilence(60);
            g->playing = false;
            rebuffering = true;
            idle_since = NowMs();
        } else if (f == Feed::kDrained) {
            WriteSilence(100);                     // pushes the last real audio out of the DMA queue
            g->playing = false;
            rebuffering = false;
            {
                Lock l;
                g->tail = false;
            }
            idle_since = NowMs();
        }
    }
}

}  // namespace

// ------------------------------------------------------------------ public API
bool GeminiAudio::Init(AudioCodec* codec) {
    if (g) return true;
    if (!codec) return false;

    Ctx* c = new (std::nothrow) Ctx();
    if (!c) return false;
    c->codec = codec;
    c->cap = GEMINI_RING_BYTES;
    c->ring = static_cast<uint8_t*>(heap_caps_malloc(c->cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    c->tmp_in = static_cast<int16_t*>(heap_caps_malloc(kTmpInSamples * 2 + 8, MALLOC_CAP_8BIT));
    c->mtx = xSemaphoreCreateMutex();
    if (!c->ring || !c->tmp_in || !c->mtx) {
        ESP_LOGE(TAG, "out of memory (ring=%p tmp=%p mtx=%p)", c->ring, c->tmp_in, c->mtx);
        if (c->ring) heap_caps_free(c->ring);
        if (c->tmp_in) heap_caps_free(c->tmp_in);
        if (c->mtx) vSemaphoreDelete(c->mtx);
        delete c;
        return false;
    }
    c->out.reserve(kMaxOutChunk + 8);
    g = c;

    codec->SetOutputVolume(GEMINI_VOLUME_PERCENT);

    if (xTaskCreatePinnedToCore(PlaybackTask, "gemini_play", kTaskStack, nullptr, GEMINI_PLAY_TASK_PRIO,
                                &g->task, GEMINI_PLAY_TASK_CORE) != pdPASS) {
        ESP_LOGE(TAG, "could not create playback task");
        return false;
    }
    ESP_LOGW(TAG, "ready: ring %u KB in PSRAM, prebuffer %d ms, volume %d%%", (unsigned)(c->cap / 1024),
             GEMINI_PREBUFFER_MS, GEMINI_VOLUME_PERCENT);
    return true;
}

void GeminiAudio::Begin(size_t prebuffer_bytes) {
    if (!g) return;
    {
        Lock l;
        RingClear();
    }
    g->prebuffer = prebuffer_bytes ? std::min<size_t>(prebuffer_bytes, g->cap / 2) : (size_t)GEMINI_PREBUFFER_BYTES;
    g->session = true;
}

bool GeminiAudio::Write(const int16_t* pcm, size_t samples, uint32_t timeout_ms) {
    if (!g || !g->session || !pcm || samples == 0) return false;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(pcm);
    size_t left = samples * 2;
    const uint32_t my_gen = g->gen;
    const int64_t deadline = NowMs() + timeout_ms;

    while (left > 0) {
        size_t k = 0;
        {
            Lock l;
            if (g->gen != my_gen) return false;      // flushed while we were writing
            k = std::min(g->cap - g->fill, left);
            k &= ~(size_t)1;
            if (k) RingWrite(p, k);
        }
        if (k) {
            p += k;
            left -= k;
            continue;
        }
        if (!g->session || NowMs() > deadline) return false;
        DelayMs(5);
    }
    return true;
}

void GeminiAudio::EndOfTurn() {
    if (!g) return;
    Lock l;
    g->tail = true;
}

void GeminiAudio::Flush() {
    if (!g) return;
    Lock l;
    RingClear();
}

void GeminiAudio::Stop() {
    if (!g || !g->session) return;
    {
        Lock l;
        RingClear();                                 // makes any blocked Write() return false
    }
    g->stop_req = true;
    for (int i = 0; i < 50 && g->session; i++) DelayMs(10);
}

bool GeminiAudio::WaitDrained(uint32_t timeout_ms) {
    if (!g) return true;
    const int64_t deadline = NowMs() + timeout_ms;
    while (NowMs() < deadline) {
        if (!g->session) return true;
        if (Buffered() == 0 && !g->playing) return true;
        DelayMs(10);
    }
    return false;
}

bool GeminiAudio::IsActive() { return g && g->session; }
bool GeminiAudio::IsPlaying() { return g && g->playing; }

size_t GeminiAudio::Buffered() {
    if (!g) return 0;
    Lock l;
    return g->fill;
}

int GeminiAudio::Level() { return g ? g->level.load() : 0; }
uint32_t GeminiAudio::Underruns() { return g ? g->underruns.load() : 0; }
