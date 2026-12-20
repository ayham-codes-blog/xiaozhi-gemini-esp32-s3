#include "gemini_client.h"
#include "gemini_config.h"

#include <strings.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <vector>

#include <cJSON.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <mbedtls/base64.h>

static const char* TAG = "GeminiClient";

namespace {

struct HttpDeleter {
    void operator()(esp_http_client* c) const {
        if (c) {
            esp_http_client_close(c);
            esp_http_client_cleanup(c);
        }
    }
};
using HttpPtr = std::unique_ptr<esp_http_client, HttpDeleter>;

struct PsramDeleter {
    void operator()(void* p) const { heap_caps_free(p); }
};
using PsramBuf = std::unique_ptr<uint8_t, PsramDeleter>;

PsramBuf PsramAlloc(size_t n) {
    return PsramBuf(static_cast<uint8_t*>(heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
}

void PutU16(uint8_t* p, uint16_t v) { p[0] = v & 0xff; p[1] = v >> 8; }
void PutU32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (v >> (8 * i)) & 0xff; }

void WriteWavHeader(uint8_t* h, uint32_t data_len, uint32_t rate) {
    memcpy(h, "RIFF", 4);  PutU32(h + 4, 36 + data_len);
    memcpy(h + 8, "WAVEfmt ", 8);
    PutU32(h + 16, 16);  PutU16(h + 20, 1);  PutU16(h + 22, 1);
    PutU32(h + 24, rate); PutU32(h + 28, rate * 2);
    PutU16(h + 32, 2);   PutU16(h + 34, 16);
    memcpy(h + 36, "data", 4); PutU32(h + 40, data_len);
}

// Response headers of interest (esp_http_client only exposes response headers through its event handler).
struct HeaderCapture {
    std::string reply;
    std::string rate;
    std::string tts_error;
};

esp_err_t OnHttpEvent(esp_http_client_event_t* evt) {
    if (evt->event_id == HTTP_EVENT_ON_HEADER && evt->user_data && evt->header_key && evt->header_value) {
        auto* hc = static_cast<HeaderCapture*>(evt->user_data);
        if (strcasecmp(evt->header_key, "X-Reply-Text") == 0) hc->reply = evt->header_value;
        else if (strcasecmp(evt->header_key, "X-Sample-Rate") == 0) hc->rate = evt->header_value;
        else if (strcasecmp(evt->header_key, "X-TTS-Error") == 0) hc->tts_error = evt->header_value;
    }
    return ESP_OK;
}

int HexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string UrlDecode(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); i++) {
        if (in[i] == '%' && i + 2 < in.size() && HexVal(in[i + 1]) >= 0 && HexVal(in[i + 2]) >= 0) {
            out += static_cast<char>((HexVal(in[i + 1]) << 4) | HexVal(in[i + 2]));
            i += 2;
        } else {
            out += in[i];
        }
    }
    return out;
}

std::string ReadBody(esp_http_client_handle_t c, size_t cap) {
    std::string s;
    std::vector<char> buf(1024);   // heap, not stack: IDF builds with -Wframe-larger-than=1536 as an error
    while (s.size() < cap) {
        int r = esp_http_client_read(c, buf.data(), (int)buf.size());
        if (r <= 0) break;
        s.append(buf.data(), r);
    }
    return s;
}

std::string ErrorFromBody(const std::string& body, int status) {
    cJSON* j = cJSON_Parse(body.c_str());
    std::string msg;
    if (j) {
        cJSON* m = cJSON_GetObjectItem(j, "message");
        if (cJSON_IsString(m) && m->valuestring) msg = m->valuestring;
        cJSON_Delete(j);
    }
    if (msg.empty()) msg = body.substr(0, 160);
    if (msg.size() > 160) msg.resize(160);
    return "HTTP " + std::to_string(status) + ": " + msg;
}

// "what failed, ESP error code, socket errno, current year" - a year of 1970 means the clock was never set.
std::string Diag(const char* what, int esp_err, esp_http_client_handle_t c) {
    time_t now = time(nullptr);
    struct tm t = {};
    gmtime_r(&now, &t);
    char b[112];
    snprintf(b, sizeof(b), "%s (err 0x%x, errno %d, year %d)", what, (unsigned)esp_err,
             c ? esp_http_client_get_errno(c) : 0, t.tm_year + 1900);
    ESP_LOGE(TAG, "%s", b);
    return b;
}

// Opens the connection, sends the body, reads the response headers.
bool PostJson(const char* path, const char* body, size_t len, HttpPtr& out, int* status, std::string* err,
              HeaderCapture* hc = nullptr) {
    std::string url = std::string(GEMINI_WORKER_URL) + path;
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.method = HTTP_METHOD_POST;
    cfg.timeout_ms = GEMINI_HTTP_TIMEOUT_MS;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.buffer_size = 4096;
    cfg.buffer_size_tx = 2048;
    if (hc) {
        cfg.event_handler = OnHttpEvent;
        cfg.user_data = hc;
    }

    HttpPtr c(esp_http_client_init(&cfg));
    if (!c) { *err = "http init failed"; return false; }
    esp_http_client_set_header(c.get(), "Content-Type", "application/json");
    esp_http_client_set_header(c.get(), "X-Device-Token", GEMINI_DEVICE_TOKEN);

    esp_err_t oe = esp_http_client_open(c.get(), (int)len);
    if (oe != ESP_OK) { *err = Diag("connect/TLS failed", oe, c.get()); return false; }
    size_t off = 0;
    while (off < len) {
        int w = esp_http_client_write(c.get(), body + off, (int)std::min<size_t>(len - off, 4096));
        if (w <= 0) { *err = Diag("send failed", w, c.get()); return false; }
        off += (size_t)w;
    }
    if (esp_http_client_fetch_headers(c.get()) == -1) { *err = Diag("no response/timeout", -1, c.get()); return false; }
    *status = esp_http_client_get_status_code(c.get());
    ESP_LOGW(TAG, "%s -> HTTP %d", path, *status);
    out = std::move(c);
    return true;
}

// {prefix}{base64(WAV(16 kHz mono))}"}   built in PSRAM
bool BuildAudioBody(const std::string& prefix, const int16_t* pcm, size_t samples, PsramBuf& body, size_t* body_len,
                    std::string* err) {
    const size_t pcm_bytes = samples * 2;
    const size_t wav_len = 44 + pcm_bytes;
    PsramBuf wav = PsramAlloc(wav_len);
    if (!wav) { *err = "out of memory (wav)"; return false; }
    WriteWavHeader(wav.get(), (uint32_t)pcm_bytes, 16000);
    memcpy(wav.get() + 44, pcm, pcm_bytes);

    static const char kSuffix[] = "\"}";
    const size_t suffix_len = sizeof(kSuffix) - 1;
    const size_t b64_cap = 4 * ((wav_len + 2) / 3) + 1;
    body = PsramAlloc(prefix.size() + b64_cap + suffix_len + 1);
    if (!body) { *err = "out of memory (body)"; return false; }
    memcpy(body.get(), prefix.data(), prefix.size());
    size_t olen = 0;
    if (mbedtls_base64_encode(body.get() + prefix.size(), b64_cap, &olen, wav.get(), wav_len) != 0) {
        *err = "base64 failed";
        return false;
    }
    memcpy(body.get() + prefix.size() + olen, kSuffix, suffix_len);
    *body_len = prefix.size() + olen + suffix_len;
    return true;
}

// Streams little-endian int16 PCM from the HTTP body into sink in 2 KB chunks (no big buffers).
size_t StreamPcm(esp_http_client_handle_t c, int rate, const GeminiClient::RateSink& sink) {
    std::vector<uint8_t> rx(2048);
    std::vector<int16_t> samples;
    samples.reserve(rx.size() / 2 + 2);
    int carry = -1;
    size_t total = 0;
    while (true) {
        int r = esp_http_client_read(c, reinterpret_cast<char*>(rx.data()), (int)rx.size());
        if (r <= 0) break;
        samples.clear();
        size_t i = 0;
        if (carry >= 0) {
            samples.push_back((int16_t)(carry | (rx[0] << 8)));
            i = 1;
            carry = -1;
        }
        for (; i + 1 < (size_t)r; i += 2) samples.push_back((int16_t)(rx[i] | (rx[i + 1] << 8)));
        if (i < (size_t)r) carry = rx[i];
        total += samples.size();
        if (!samples.empty() && !sink(samples.data(), samples.size(), rate)) break;
    }
    return total;
}

}  // namespace

GeminiClient::ChatResult GeminiClient::Chat(const int16_t* pcm, size_t samples) {
    ChatResult res;
    PsramBuf body;
    size_t body_len = 0;
    if (!BuildAudioBody("{\"mime\":\"audio/wav\",\"audio_b64\":\"", pcm, samples, body, &body_len, &res.error)) return res;

    HttpPtr client;
    if (!PostJson("/chat", reinterpret_cast<const char*>(body.get()), body_len, client, &res.http_status, &res.error)) {
        return res;
    }
    body.reset();

    std::string resp = ReadBody(client.get(), 16 * 1024);
    if (res.http_status != 200) {
        res.error = ErrorFromBody(resp, res.http_status);
        return res;
    }
    cJSON* j = cJSON_Parse(resp.c_str());
    if (!j) { res.error = "bad JSON from worker"; return res; }
    cJSON* t = cJSON_GetObjectItem(j, "text");
    if (cJSON_IsString(t) && t->valuestring && t->valuestring[0]) {
        res.text = t->valuestring;
        res.ok = true;
    } else {
        res.error = "worker returned no text";
    }
    cJSON_Delete(j);
    return res;
}

bool GeminiClient::Speak(const std::string& text_in, const PcmSink& sink, std::string* error) {
    std::string err_local;
    std::string& err = error ? *error : err_local;

    std::string text = text_in;
    if (text.size() > 900) {  // stay under the worker's limit without cutting a UTF-8 sequence
        size_t cut = 900;
        while (cut > 0 && (static_cast<uint8_t>(text[cut]) & 0xC0) == 0x80) cut--;
        text.resize(cut);
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "text", text.c_str());
    cJSON_AddStringToObject(root, "voice", GEMINI_VOICE);
    cJSON_AddStringToObject(root, "format", "pcm");
    cJSON_AddNumberToObject(root, "rate", 16000);
    char* json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) { err = "json build failed"; return false; }

    HttpPtr client;
    int status = 0;
    bool sent = PostJson("/tts", json, strlen(json), client, &status, &err);
    cJSON_free(json);
    if (!sent) return false;

    if (status != 200) {
        err = ErrorFromBody(ReadBody(client.get(), 2048), status);
        return false;
    }
    size_t total = StreamPcm(client.get(), 16000, [&](const int16_t* p, size_t n, int) { return sink(p, n); });
    if (total == 0) { err = "empty audio from worker"; return false; }
    return true;
}

GeminiClient::VoiceResult GeminiClient::Voice(const int16_t* pcm, size_t samples, const TextCallback& on_text,
                                              const RateSink& sink) {
    VoiceResult res;
    const std::string prefix = std::string("{\"mime\":\"audio/wav\",\"voice\":\"") + GEMINI_VOICE + "\",\"audio_b64\":\"";
    PsramBuf body;
    size_t body_len = 0;
    if (!BuildAudioBody(prefix, pcm, samples, body, &body_len, &res.error)) return res;

    HeaderCapture hc;
    HttpPtr client;
    if (!PostJson("/voice", reinterpret_cast<const char*>(body.get()), body_len, client, &res.http_status, &res.error, &hc)) {
        return res;
    }
    body.reset();

    if (res.http_status != 200) {
        res.error = ErrorFromBody(ReadBody(client.get(), 2048), res.http_status);
        return res;
    }

    res.reply_text = UrlDecode(hc.reply);
    res.tts_error = UrlDecode(hc.tts_error);
    res.sample_rate = atoi(hc.rate.c_str());
    if (res.reply_text.empty()) { res.error = "worker returned no reply text"; return res; }
    res.ok = true;
    if (on_text) on_text(res.reply_text);

    if (!res.tts_error.empty() || res.sample_rate < 8000) {      // text only: Gemini TTS unavailable
        if (res.tts_error.empty()) res.tts_error = "no audio";
        return res;
    }
    res.samples = StreamPcm(client.get(), res.sample_rate, sink);
    if (res.samples == 0) res.tts_error = "no audio received";
    return res;
}
