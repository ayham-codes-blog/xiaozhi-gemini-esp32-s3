#include "gemini_radio.h"
#include "gemini_audio.h"
#include "gemini_config.h"

#include <strings.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "esp_audio_dec.h"
#if __has_include("esp_mp3_dec.h") && __has_include("esp_aac_dec.h")
#include "esp_aac_dec.h"
#include "esp_mp3_dec.h"
#define GEMINI_SELECTIVE_DEC 1
#else
#include "esp_audio_dec_default.h"
#define GEMINI_SELECTIVE_DEC 0
#endif

static const char* TAG = "GeminiRadio";

#ifndef GEMINI_RADIO_GAIN_PERCENT
#define GEMINI_RADIO_GAIN_PERCENT 80   // radio is mastered louder than speech; also eases the amp current
#endif

#if GEMINI_RADIO_ENABLED

namespace {

constexpr int kTaskStack = GEMINI_RADIO_TASK_STACK < 16384 ? 16384 : GEMINI_RADIO_TASK_STACK;   // TLS + decoder
constexpr size_t kOutBufStart = 20 * 1024;     // decoder output buffer (grows on demand)
constexpr size_t kOutBufMax = 64 * 1024;
constexpr size_t kSlice = 1024;                // mono samples resampled per step
constexpr size_t kSliceOut = kSlice * 3 + 16;  // worst case: 8 kHz source -> 24 kHz

int64_t NowMs() { return esp_timer_get_time() / 1000; }
void DelayMs(int ms) { vTaskDelay(std::max<TickType_t>(1, pdMS_TO_TICKS(ms))); }

struct PsramDeleter {
    void operator()(void* p) const { heap_caps_free(p); }
};
using PsramBuf = std::unique_ptr<uint8_t, PsramDeleter>;

struct HttpDeleter {
    void operator()(esp_http_client* c) const {
        if (c) {
            esp_http_client_close(c);
            esp_http_client_cleanup(c);
        }
    }
};
using HttpPtr = std::unique_ptr<esp_http_client, HttpDeleter>;

struct DecDeleter {
    void operator()(void* h) const {
        if (h) esp_audio_dec_close(static_cast<esp_audio_dec_handle_t>(h));
    }
};
using DecPtr = std::unique_ptr<void, DecDeleter>;

struct Job {
    std::string url;
    std::atomic<bool> stop{false};
    std::atomic<bool> done{false};
    std::mutex mu;
    std::string status;
    bool status_dirty = false;
    std::string error;

    void SetStatus(const std::string& s) {
        std::lock_guard<std::mutex> l(mu);
        status = s;
        status_dirty = true;
    }
};

struct Hdr {
    std::string ctype;
    std::string location;
};

esp_err_t OnHttpEvent(esp_http_client_event_t* evt) {
    if (evt->event_id == HTTP_EVENT_ON_HEADER && evt->user_data && evt->header_key && evt->header_value) {
        auto* h = static_cast<Hdr*>(evt->user_data);
        if (strcasecmp(evt->header_key, "Content-Type") == 0) h->ctype = evt->header_value;
        else if (strcasecmp(evt->header_key, "Location") == 0) h->location = evt->header_value;
    }
    return ESP_OK;
}

std::string ResolveLocation(const std::string& base, const std::string& loc) {
    if (loc.compare(0, 4, "http") == 0) return loc;
    if (!loc.empty() && loc[0] == '/') {
        const size_t scheme = base.find("://");
        if (scheme != std::string::npos) {
            const size_t slash = base.find('/', scheme + 3);
            return base.substr(0, slash == std::string::npos ? base.size() : slash) + loc;
        }
    }
    return loc;
}

// Opens the stream and follows redirects by hand (esp_http_client_open does not follow them).
bool OpenStream(const std::string& url0, Hdr* hdr, HttpPtr* out, std::string* err) {
    std::string url = url0;
    for (int hop = 0; hop < 6; hop++) {
        *hdr = Hdr();
        esp_http_client_config_t cfg = {};
        cfg.url = url.c_str();
        cfg.method = HTTP_METHOD_GET;
        cfg.timeout_ms = GEMINI_RADIO_HTTP_TIMEOUT_MS;
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
        cfg.buffer_size = 2048;
        cfg.event_handler = OnHttpEvent;
        cfg.user_data = hdr;
        cfg.user_agent = "Bunduq/1.0 (ESP32-S3)";
        cfg.disable_auto_redirect = true;

        HttpPtr c(esp_http_client_init(&cfg));
        if (!c) { *err = "http init failed"; return false; }
        esp_http_client_set_header(c.get(), "Icy-MetaData", "0");   // no in-stream metadata to strip
        esp_http_client_set_header(c.get(), "Accept", "audio/mpeg, audio/aac, audio/*");

        esp_err_t oe = esp_http_client_open(c.get(), 0);
        if (oe != ESP_OK) {
            char b[64];
            snprintf(b, sizeof(b), "radio connect failed (0x%x)", (unsigned)oe);
            *err = b;
            return false;
        }
        if (esp_http_client_fetch_headers(c.get()) == -1) { *err = "radio: no response"; return false; }
        const int st = esp_http_client_get_status_code(c.get());
        if (st >= 300 && st < 400 && !hdr->location.empty()) {
            url = ResolveLocation(url, hdr->location);
            continue;                                    // c is closed by its deleter
        }
        if (st != 200) { *err = "radio HTTP " + std::to_string(st); return false; }
        *out = std::move(c);
        return true;
    }
    *err = "radio: too many redirects";
    return false;
}

void RegisterDecoders() {
    static bool done = false;
    if (done) return;
    done = true;
#if GEMINI_SELECTIVE_DEC
    esp_mp3_dec_register();
    esp_aac_dec_register();
#else
    esp_audio_dec_register_default();
#endif
}

// 0 = unknown, 1 = MP3, 2 = AAC (ADTS)
int KindFromContentType(const std::string& ct) {
    std::string l;
    for (char c : ct) l += (char)tolower((unsigned char)c);
    if (l.find("aac") != std::string::npos || l.find("mp4") != std::string::npos) return 2;
    if (l.find("mpeg") != std::string::npos || l.find("mp3") != std::string::npos) return 1;
    return 0;
}

int KindFromBytes(const uint8_t* p, size_t n) {
    if (n >= 3 && p[0] == 'I' && p[1] == 'D' && p[2] == '3') return 1;
    for (size_t i = 0; i + 1 < n; i++) {
        if (p[i] == 0xFF && (p[i + 1] & 0xE0) == 0xE0) {
            const int layer = (p[i + 1] >> 1) & 3;
            if (layer == 0) return 2;    // ADTS
            if (layer == 1) return 1;    // MPEG Layer III
        }
    }
    return 0;
}

// Streaming linear resampler (mono) with 16.16 fixed point; keeps its phase across calls.
struct Resampler {
    int64_t step = 1 << 16;
    int64_t pos = 0;
    int16_t prev = 0;
    bool first = true;
    int in_rate = 0;

    void Reset(int rate) {
        in_rate = rate;
        step = ((int64_t)rate << 16) / GEMINI_PLAY_RATE;
        pos = 0;
        prev = 0;
        first = true;
    }
    size_t Process(const int16_t* in, size_t n, int16_t* out, size_t cap) {
        if (n == 0) return 0;
        if (first) { prev = in[0]; first = false; }
        size_t o = 0;
        while (o < cap) {
            const int64_t i0 = pos >> 16;
            if (i0 + 1 >= (int64_t)n) break;
            const int32_t a = i0 < 0 ? prev : in[i0];
            const int32_t b = in[i0 + 1];
            const int32_t frac = (int32_t)(pos & 0xFFFF);
            out[o++] = (int16_t)(a + (int32_t)(((int64_t)(b - a) * frac) >> 16));
            pos += step;
        }
        pos -= (int64_t)n << 16;
        prev = in[n - 1];
        return o;
    }
};

// Waits for room in the ring (single producer: Buffered() can only shrink meanwhile). false = stop/closed.
bool WaitForSpace(Job& j, size_t bytes) {
    while (GeminiAudio::Buffered() + bytes > (size_t)GEMINI_RING_BYTES) {
        if (j.stop || !GeminiAudio::IsActive()) return false;
        DelayMs(15);
    }
    return !j.stop && GeminiAudio::IsActive();
}

enum class Once { kStopped, kFailed };

Once StreamOnce(Job& j, std::string* err, int64_t* played_ms) {
    Hdr hdr;
    HttpPtr http;
    if (!OpenStream(j.url, &hdr, &http, err)) return j.stop ? Once::kStopped : Once::kFailed;

    PsramBuf in(static_cast<uint8_t*>(heap_caps_malloc(GEMINI_RADIO_INBUF_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
    if (!in) { *err = "radio: out of memory"; return Once::kFailed; }
    std::vector<uint8_t> outbuf(kOutBufStart);
    std::vector<int16_t> mono(kSlice);
    std::vector<int16_t> rs_out(kSliceOut);

    RegisterDecoders();
    DecPtr dec;
    int kind = KindFromContentType(hdr.ctype);
    size_t in_len = 0;
    Resampler rs;
    int cur_rate = 0;
    int bad = 0;
    int64_t last_data = NowMs();
    int64_t t_play0 = 0;
    bool announced = false;

    j.SetStatus("Buffering...");
    ESP_LOGW(TAG, "stream open: %s (%s)", hdr.ctype.c_str(), kind == 2 ? "AAC" : kind == 1 ? "MP3" : "sniffing");

    while (!j.stop) {
        // ---- download ----
        if (in_len < (size_t)GEMINI_RADIO_INBUF_BYTES - GEMINI_RADIO_READ_CHUNK) {
            const int r = esp_http_client_read(http.get(), reinterpret_cast<char*>(in.get()) + in_len,
                                               (int)GEMINI_RADIO_READ_CHUNK);
            if (r > 0) {
                in_len += (size_t)r;
                last_data = NowMs();
            } else if (r == -ESP_ERR_HTTP_EAGAIN) {
                if (NowMs() - last_data > 15000) { *err = "radio: stream stalled"; return Once::kFailed; }
                DelayMs(20);
            } else if (r == 0) {
                *err = "radio: stream ended";
                return Once::kFailed;
            } else {
                *err = "radio: read error";
                return Once::kFailed;
            }
        }

        // ---- pick the decoder once we have bytes ----
        if (!dec) {
            if (kind == 0) {
                if (in_len < 4096) continue;                 // need a little data to sniff
                kind = KindFromBytes(in.get(), in_len);
                if (kind == 0) kind = 1;                     // default: MP3
            }
            esp_audio_dec_cfg_t dc = {};
            dc.type = kind == 2 ? ESP_AUDIO_TYPE_AAC : ESP_AUDIO_TYPE_MP3;
            esp_audio_dec_handle_t h = nullptr;
            const esp_audio_err_t oe = esp_audio_dec_open(&dc, &h);
            if (oe != ESP_AUDIO_ERR_OK || !h) {
                char b[64];
                snprintf(b, sizeof(b), "radio: %s decoder failed (%d)", kind == 2 ? "AAC" : "MP3", (int)oe);
                *err = b;
                return Once::kFailed;
            }
            dec.reset(h);
        }

        // ---- decode everything we can from the input buffer ----
        size_t off = 0;
        while (off < in_len && !j.stop) {
            esp_audio_dec_in_raw_t raw = {};
            raw.buffer = in.get() + off;
            raw.len = (uint32_t)(in_len - off);
            esp_audio_dec_out_frame_t fr = {};
            fr.buffer = outbuf.data();
            fr.len = (uint32_t)outbuf.size();

            const esp_audio_err_t er = esp_audio_dec_process(static_cast<esp_audio_dec_handle_t>(dec.get()), &raw, &fr);
            if (er == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                if (fr.needed_size == 0 || fr.needed_size > kOutBufMax) { *err = "radio: decoder frame too big"; return Once::kFailed; }
                outbuf.resize(fr.needed_size);
                continue;
            }
            if (er == ESP_AUDIO_ERR_DATA_LACK) break;        // need more input
            if (er != ESP_AUDIO_ERR_OK) {                    // lost sync: skip a byte and look for the next frame
                off += 1;
                if (++bad > 6000) { *err = "radio: undecodable stream"; return Once::kFailed; }
                continue;
            }
            bad = 0;
            off += raw.consumed > 0 ? raw.consumed : 1;
            if (fr.decoded_size == 0) continue;

            esp_audio_dec_info_t info = {};
            if (esp_audio_dec_get_info(static_cast<esp_audio_dec_handle_t>(dec.get()), &info) != ESP_AUDIO_ERR_OK) continue;
            const int rate = (int)info.sample_rate;
            const int chn = std::max(1, (int)info.channel);
            if (info.bits_per_sample != 16 || rate < 8000 || rate > 96000) { *err = "radio: unsupported audio format"; return Once::kFailed; }
            if (rate != cur_rate) {
                cur_rate = rate;
                rs.Reset(rate);
                ESP_LOGW(TAG, "audio %d Hz, %d ch", rate, chn);
            }

            const int16_t* pcm = reinterpret_cast<const int16_t*>(fr.buffer);
            const size_t frames = fr.decoded_size / (2 * (size_t)chn);
            for (size_t base = 0; base < frames && !j.stop; base += kSlice) {
                const size_t n = std::min(kSlice, frames - base);
                for (size_t i = 0; i < n; i++) {
                    const int32_t l = pcm[(base + i) * (size_t)chn];
                    const int32_t r2 = chn > 1 ? pcm[(base + i) * (size_t)chn + 1] : l;
                    mono[i] = (int16_t)(((l + r2) / 2) * GEMINI_RADIO_GAIN_PERCENT / 100);
                }
                const size_t on = rs.Process(mono.data(), n, rs_out.data(), rs_out.size());
                if (on == 0) continue;
                if (!WaitForSpace(j, on * 2)) return j.stop ? Once::kStopped : Once::kFailed;
                GeminiAudio::Write(rs_out.data(), on, 500);
                if (t_play0 == 0) t_play0 = NowMs();
                if (!announced) {
                    announced = true;
                    j.SetStatus("");
                }
            }
        }
        if (off > 0) {                                       // keep the undecoded tail
            memmove(in.get(), in.get() + off, in_len - off);
            in_len -= off;
        }
        if (in_len >= (size_t)GEMINI_RADIO_INBUF_BYTES - GEMINI_RADIO_READ_CHUNK && off == 0) {
            in_len = 0;                                      // buffer full of junk: drop it and resync
        }
    }
    if (t_play0) *played_ms = NowMs() - t_play0;
    return Once::kStopped;
}

void RadioTask(void* arg) {
    Job* j = static_cast<Job*>(arg);
    std::string last_err;
    for (int attempt = 0; !j->stop; attempt++) {
        if (attempt > 0) {
            if (attempt > GEMINI_RADIO_RECONNECT_TRIES) break;
            j->SetStatus("Reconnecting...");
            for (int i = 0; i < 75 && !j->stop; i++) DelayMs(20);   // ~1.5 s
            if (j->stop) break;
        }
        std::string err;
        int64_t played = 0;
        const Once r = StreamOnce(*j, &err, &played);
        if (r == Once::kStopped) { last_err.clear(); break; }
        last_err = err;
        ESP_LOGW(TAG, "stream failed: %s", err.c_str());
        if (played > 15000) attempt = 0;                     // it was working for a while: restart the retry count
    }
    if (!j->stop) j->error = last_err.empty() ? "radio stopped" : last_err;
    j->done = true;
    vTaskDelete(nullptr);
}

}  // namespace

GeminiRadio::Result GeminiRadio::Play(const std::string& url, const std::string& name,
                                      const std::function<bool()>& stop_requested,
                                      const std::function<void(const std::string&)>& on_status) {
    Result res;
    auto job = std::make_unique<Job>();
    job->url = url;

    GeminiAudio::Begin((size_t)GEMINI_RADIO_PREBUFFER_MS * GEMINI_BYTES_PER_MS);
    if (on_status) on_status("Radio: " + name);

    if (xTaskCreatePinnedToCore(RadioTask, "gemini_radio", kTaskStack, job.get(), GEMINI_RADIO_TASK_PRIO, nullptr, 0) !=
        pdPASS) {
        GeminiAudio::Stop();
        res.error = "radio task failed";
        return res;
    }

    while (!job->done) {
        if (stop_requested()) job->stop = true;
        std::string s;
        bool dirty = false;
        {
            std::lock_guard<std::mutex> l(job->mu);
            if (job->status_dirty) {
                s = job->status;
                job->status_dirty = false;
                dirty = true;
            }
        }
        if (dirty && on_status) on_status(s.empty() ? "Radio: " + name : s);
        DelayMs(40);
    }
    GeminiAudio::Stop();
    res.ok = job->error.empty();
    res.error = job->error;
    return res;
}

#else  // radio disabled in gemini_config.h

GeminiRadio::Result GeminiRadio::Play(const std::string&, const std::string&, const std::function<bool()>&,
                                      const std::function<void(const std::string&)>&) {
    Result r;
    r.error = "radio disabled";
    return r;
}

#endif
