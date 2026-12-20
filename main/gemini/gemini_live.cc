#include "gemini_live.h"
#include "gemini_audio.h"
#include "gemini_config.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <cJSON.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_websocket_client.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mbedtls/base64.h>

#if __has_include("audio_codec.h")
#include "audio_codec.h"
#else
#include "audio/audio_codec.h"
#endif

static const char* TAG = "GeminiLive";

#ifndef GEMINI_ECHO_HOLD_MS
#define GEMINI_ECHO_HOLD_MS 350      // keep the mic muted this long after the speaker stops (room echo tail)
#endif

// ---- microphone noise gate (cuts Live API input tokens during pauses) ----
// Audio is only streamed while someone is talking: the gate opens when a 40 ms frame is louder than the threshold,
// stays open GATE_HANGOVER_MS after the last loud frame (the server needs that trailing silence to end the turn),
// then closes with an audioStreamEnd and sends nothing but one short silence frame every GATE_KEEPALIVE_MS.
// PREROLL_MS of audio from just before the gate opened is sent first, so the first syllable is never clipped.
#ifndef GEMINI_GATE_THRESHOLD
#define GEMINI_GATE_THRESHOLD (GEMINI_VAD_THRESHOLD / 2)   // mean |sample| per frame; lower = more sensitive
#endif
#ifndef GEMINI_GATE_HANGOVER_MS
#define GEMINI_GATE_HANGOVER_MS 1500
#endif
#ifndef GEMINI_GATE_PREROLL_MS
#define GEMINI_GATE_PREROLL_MS 400
#endif
#ifndef GEMINI_GATE_KEEPALIVE_MS
#define GEMINI_GATE_KEEPALIVE_MS 5000    // 0 = no keepalive frames (the WebSocket ping still runs)
#endif
#ifndef GEMINI_MAX_HOLD_MS
#define GEMINI_MAX_HOLD_MS 30000         // safety: never keep the mic muted for the speaker longer than this
#endif
static_assert(GEMINI_GATE_PREROLL_MS >= GEMINI_MIC_CHUNK_MS, "pre-roll must hold at least one mic frame");

static_assert(GEMINI_MIC_RATE == 16000, "the mic frame JSON below declares audio/pcm;rate=16000");

namespace {

int64_t NowMs() { return esp_timer_get_time() / 1000; }
void DelayMs(int ms) { vTaskDelay(std::max<TickType_t>(1, pdMS_TO_TICKS(ms))); }

std::string Ascii(const std::string& in, size_t max) {
    std::string o;
    for (unsigned char c : in) {
        if (o.size() >= max) break;
        o += (c >= 32 && c < 127) ? (char)c : '?';
    }
    return o;
}

struct PsramDeleter {
    void operator()(void* p) const { heap_caps_free(p); }
};
using PsramBuf = std::unique_ptr<uint8_t, PsramDeleter>;
PsramBuf PsramAlloc(size_t n) {
    return PsramBuf(static_cast<uint8_t*>(heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
}

// Set when a session ended because Google's quota was exhausted (close code 1011 / "quota"). The next /token request
// then carries "rotate_model": true so the Worker can hand out a different Live model. Survives between taps.
std::atomic<bool> g_rotate_model{false};

bool IsQuotaError(const std::string& e) {
    return e.find("1011") != std::string::npos || e.find("uota") != std::string::npos ||
           e.find("RESOURCE_EXHAUSTED") != std::string::npos;
}

// ------------------------------------------------------------------ HTTP to the worker
struct HttpDeleter {
    void operator()(esp_http_client* c) const {
        if (c) {
            esp_http_client_close(c);
            esp_http_client_cleanup(c);
        }
    }
};
using HttpPtr = std::unique_ptr<esp_http_client, HttpDeleter>;

std::string ReadBody(esp_http_client_handle_t c, size_t cap) {
    std::string s;
    std::vector<char> buf(2048);   // heap, not stack (-Wframe-larger-than)
    while (s.size() < cap) {
        int r = esp_http_client_read(c, buf.data(), (int)buf.size());
        if (r <= 0) break;
        s.append(buf.data(), (size_t)r);
    }
    return s;
}

std::string ErrorFromBody(const std::string& body, int status) {
    std::string msg;
    cJSON* j = cJSON_Parse(body.c_str());
    if (j) {
        cJSON* m = cJSON_GetObjectItem(j, "message");
        if (cJSON_IsString(m) && m->valuestring) msg = m->valuestring;
        cJSON_Delete(j);
    }
    if (msg.empty()) msg = body.substr(0, 120);
    return "HTTP " + std::to_string(status) + ": " + Ascii(msg, 110);
}

// POST JSON to <worker><path>. Returns true if the request completed (status/resp valid).
bool HttpPostJson(const char* path, const std::string& body, size_t resp_cap, int* status, std::string* resp,
                  std::string* err, int timeout_ms = GEMINI_TOKEN_TIMEOUT_MS) {
    const std::string url = std::string(GEMINI_WORKER_URL) + path;
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.method = HTTP_METHOD_POST;
    cfg.timeout_ms = timeout_ms;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.buffer_size = 4096;
    cfg.buffer_size_tx = 1024;

    HttpPtr c(esp_http_client_init(&cfg));
    if (!c) { *err = "http init failed"; return false; }
    esp_http_client_set_header(c.get(), "Content-Type", "application/json");
    esp_http_client_set_header(c.get(), "X-Device-Token", GEMINI_DEVICE_TOKEN);

    esp_err_t oe = esp_http_client_open(c.get(), (int)body.size());
    if (oe != ESP_OK) {
        char b[64];
        snprintf(b, sizeof(b), "connect/TLS failed (0x%x)", (unsigned)oe);
        *err = b;
        return false;
    }
    size_t off = 0;
    while (off < body.size()) {
        int w = esp_http_client_write(c.get(), body.data() + off, (int)std::min<size_t>(body.size() - off, 1024));
        if (w <= 0) { *err = "send failed"; return false; }
        off += (size_t)w;
    }
    if (esp_http_client_fetch_headers(c.get()) == -1) { *err = "no response/timeout"; return false; }
    *status = esp_http_client_get_status_code(c.get());
    *resp = ReadBody(c.get(), resp_cap);
    return true;
}

struct TokenInfo {
    std::string token, ws_url, setup_json, voice, language, model;
};

std::string PercentEncode(const std::string& in) {
    static const char* hex = "0123456789ABCDEF";
    std::string o;
    for (unsigned char c : in) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~' || c == '/') {
            o += (char)c;
        } else {
            o += '%';
            o += hex[c >> 4];
            o += hex[c & 15];
        }
    }
    return o;
}

// voice_now / language_now: values the Worker just gave us (set_voice / set_language). They beat the Worker's KV
// for this one token, so a reconnect right after a switch can never pick up a stale value.
bool FetchTokenOnce(TokenInfo* out, const std::string& voice_now, const std::string& lang_now, bool rotate,
                    std::string* err) {
    cJSON* rq = cJSON_CreateObject();
    if (rotate) cJSON_AddBoolToObject(rq, "rotate_model", 1);
    if (!voice_now.empty()) cJSON_AddStringToObject(rq, "voice_now", voice_now.c_str());
    if (!lang_now.empty()) cJSON_AddStringToObject(rq, "language_now", lang_now.c_str());
    char* rs = cJSON_PrintUnformatted(rq);
    cJSON_Delete(rq);
    const std::string req = rs ? rs : "{}";
    if (rs) cJSON_free(rs);

    int status = 0;
    std::string resp;
    if (!HttpPostJson(GEMINI_TOKEN_PATH, req, GEMINI_TOKEN_RESP_MAX, &status, &resp, err)) return false;
    if (status != 200) {
        *err = "token " + ErrorFromBody(resp, status);
        return false;
    }
    cJSON* j = cJSON_Parse(resp.c_str());
    if (!j) { *err = "token: bad JSON"; return false; }
    bool ok = false;
    cJSON* tok = cJSON_GetObjectItem(j, "token");
    cJSON* ws = cJSON_GetObjectItem(j, "ws_url");
    cJSON* setup = cJSON_GetObjectItem(j, "setup");
    if (cJSON_IsString(tok) && tok->valuestring && cJSON_IsString(ws) && ws->valuestring && cJSON_IsObject(setup)) {
        out->token = tok->valuestring;
        out->ws_url = ws->valuestring;
        char* s = cJSON_PrintUnformatted(setup);
        if (s) {
            out->setup_json = s;
            cJSON_free(s);
            ok = true;
        }
        cJSON* v = cJSON_GetObjectItem(j, "voice");
        cJSON* l = cJSON_GetObjectItem(j, "language");
        if (cJSON_IsString(v) && v->valuestring) out->voice = v->valuestring;
        if (cJSON_IsString(l) && l->valuestring) out->language = l->valuestring;
        cJSON* m = cJSON_GetObjectItem(j, "model");          // optional: only logged
        if (cJSON_IsString(m) && m->valuestring) out->model = m->valuestring;
    }
    cJSON_Delete(j);
    if (!ok) *err = "token: incomplete reply";
    return ok;
}

// Consumes the rotate flag; if the request fails before a token arrives, the flag is put back for the next try.
bool FetchToken(TokenInfo* out, const std::string& voice_now, const std::string& lang_now, std::string* err) {
    const bool rotate = g_rotate_model.exchange(false);
    const bool ok = FetchTokenOnce(out, voice_now, lang_now, rotate, err);
    if (!ok && rotate) g_rotate_model.store(true);
    return ok;
}

// Worker /memory call used by the save_memory / recall_memory tools. Always returns text for the model.
std::string MemoryCall(const char* action, const std::string& text) {
    cJSON* r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "action", action);
    if (!text.empty()) cJSON_AddStringToObject(r, "text", text.c_str());
    char* s = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    if (!s) return "Memory is unavailable right now.";
    std::string body = s;
    cJSON_free(s);

    int status = 0;
    std::string resp, err;
    if (!HttpPostJson(GEMINI_MEMORY_PATH, body, 8192, &status, &resp, &err) || status != 200) {
        ESP_LOGW(TAG, "memory %s failed: %s", action, err.c_str());
        return "Memory is unavailable right now.";
    }
    std::string msg = "Done.";
    cJSON* j = cJSON_Parse(resp.c_str());
    if (j) {
        cJSON* m = cJSON_GetObjectItem(j, "message");
        if (cJSON_IsString(m) && m->valuestring && m->valuestring[0]) msg = m->valuestring;
        cJSON_Delete(j);
    }
    return msg;
}

// ------------------------------------------------------------------ Worker /tool (web_search, play_radio, set_language, set_voice)
struct ToolReply {
    bool http_ok = false;
    bool ok = false;
    bool reconnect = false;             // set_voice: close and reopen the WebSocket now
    std::string text;                   // always something the model can say / use
    std::string voice, language;
    std::string announce, announce_prompt;
    std::vector<GeminiLive::RadioCandidate> cands;
};

ToolReply ToolCall(const std::string& name, const std::string& args_json) {
    ToolReply out;
    out.text = "That isn't available right now.";

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "name", name.c_str());
    cJSON* args = args_json.empty() ? nullptr : cJSON_Parse(args_json.c_str());
    if (!args) args = cJSON_CreateObject();
    cJSON_AddItemToObject(root, "args", args);
    char* s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!s) return out;
    const std::string body = s;
    cJSON_free(s);

    int status = 0;
    std::string resp, err;
    if (!HttpPostJson(GEMINI_TOOL_PATH, body, GEMINI_TOOL_RESP_MAX, &status, &resp, &err, GEMINI_TOOL_TIMEOUT_MS) ||
        status != 200) {
        ESP_LOGW(TAG, "tool %s failed: %s (HTTP %d)", name.c_str(), err.c_str(), status);
        return out;
    }
    out.http_ok = true;
    cJSON* j = cJSON_Parse(resp.c_str());
    if (!j) return out;

    auto str = [&](const char* k) -> std::string {
        cJSON* v = cJSON_GetObjectItem(j, k);
        return (cJSON_IsString(v) && v->valuestring) ? std::string(v->valuestring) : std::string();
    };
    out.ok = cJSON_IsTrue(cJSON_GetObjectItem(j, "ok"));
    out.reconnect = cJSON_IsTrue(cJSON_GetObjectItem(j, "reconnect"));
    const std::string t = str("text");
    if (!t.empty()) out.text = t;
    out.voice = str("voice");
    out.language = str("language");
    out.announce = str("announce");
    out.announce_prompt = str("announce_prompt");

    cJSON* arr = cJSON_GetObjectItem(j, "candidates");
    cJSON* it = nullptr;
    cJSON_ArrayForEach(it, arr) {
        if ((int)out.cands.size() >= GEMINI_RADIO_MAX_CANDIDATES) break;
        cJSON* nm = cJSON_GetObjectItem(it, "name");
        cJSON* ur = cJSON_GetObjectItem(it, "url");
        if (!cJSON_IsString(ur) || !ur->valuestring || strncmp(ur->valuestring, "http", 4) != 0) continue;
        GeminiLive::RadioCandidate c;
        c.url = ur->valuestring;
        c.name = (cJSON_IsString(nm) && nm->valuestring && nm->valuestring[0]) ? nm->valuestring : "Radio";
        out.cands.push_back(std::move(c));
    }
    cJSON_Delete(j);
    return out;
}

// ------------------------------------------------------------------ WebSocket session state
struct Tool {
    std::string id, name, arg, args_json;
};

struct Sess {
    esp_websocket_client_handle_t ws = nullptr;
    std::atomic<bool> connected{false};
    std::atomic<bool> closed{false};
    std::atomic<bool> setup_done{false};
    std::atomic<bool> goaway{false};
    std::atomic<bool> turn_done{false};
    std::atomic<bool> speak_started{false};
    std::atomic<bool> tool_seen{false};

    std::mutex mu;                 // guards error + tools
    std::string error;
    std::vector<Tool> tools;

    // WebSocket-task only
    PsramBuf msg;                  // reassembly buffer
    size_t msg_len = 0;
    bool overflow = false;
    PsramBuf pcm;                  // base64-decode scratch

    void SetError(const std::string& e) {
        std::lock_guard<std::mutex> l(mu);
        if (error.empty()) error = e;
    }
    std::string GetError() {
        std::lock_guard<std::mutex> l(mu);
        return error;
    }
    void ClearError() {
        std::lock_guard<std::mutex> l(mu);
        error.clear();
    }
};

constexpr size_t kMsgCap = GEMINI_WS_MAX_MSG_BYTES;
constexpr size_t kPcmCap = (GEMINI_WS_MAX_MSG_BYTES / 4) * 3 + 16;

// true if "key": true appears in msg (tolerates spaces)
bool FlagTrue(const char* msg, const char* key) {
    std::string pat = std::string("\"") + key + "\"";
    const char* p = strstr(msg, pat.c_str());
    if (!p) return false;
    p += pat.size();
    while (*p == ' ' || *p == '\t') p++;
    if (*p != ':') return false;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    return strncmp(p, "true", 4) == 0;
}

// Decodes every inlineData block and pushes the PCM into the jitter buffer.
size_t HandleAudio(Sess* s, const char* msg) {
    size_t total = 0;
    const char* p = msg;
    while ((p = strstr(p, "\"inlineData\"")) != nullptr) {
        const char* k = strstr(p, "\"data\"");
        if (!k) break;
        k += 6;
        while (*k == ' ' || *k == ':' || *k == '\t') k++;
        if (*k != '"') { p = k; continue; }
        k++;
        const char* e = strchr(k, '"');
        if (!e) break;
        size_t olen = 0;
        if (mbedtls_base64_decode(s->pcm.get(), kPcmCap, &olen, reinterpret_cast<const unsigned char*>(k),
                                  (size_t)(e - k)) == 0 &&
            olen >= 2) {
            if (!s->speak_started.load()) s->speak_started.store(true);
            GeminiAudio::Write(reinterpret_cast<const int16_t*>(s->pcm.get()), olen / 2, 3000);
            total += olen / 2;
        }
        p = e + 1;
    }
    return total;
}

void ParseTools(Sess* s, const char* msg, size_t len) {
    cJSON* j = cJSON_ParseWithLength(msg, len);
    if (!j) return;
    cJSON* tc = cJSON_GetObjectItem(j, "toolCall");
    cJSON* calls = tc ? cJSON_GetObjectItem(tc, "functionCalls") : nullptr;
    cJSON* c = nullptr;
    cJSON_ArrayForEach(c, calls) {
        cJSON* id = cJSON_GetObjectItem(c, "id");
        cJSON* nm = cJSON_GetObjectItem(c, "name");
        cJSON* args = cJSON_GetObjectItem(c, "args");
        if (!cJSON_IsString(nm) || !nm->valuestring) continue;
        Tool t;
        t.id = cJSON_IsString(id) && id->valuestring ? id->valuestring : "";
        t.name = nm->valuestring;
        if (cJSON_IsObject(args)) {
            char* aj = cJSON_PrintUnformatted(args);
            if (aj) {
                t.args_json = aj;
                cJSON_free(aj);
            }
            for (cJSON* a = args->child; a; a = a->next) {
                if (cJSON_IsString(a) && a->valuestring) {
                    t.arg = a->valuestring;
                    break;
                }
            }
        }
        std::lock_guard<std::mutex> l(s->mu);
        s->tools.push_back(std::move(t));
        s->tool_seen.store(true);
    }
    cJSON_Delete(j);
}

void HandleMessage(Sess* s, const char* msg, size_t len) {
    if (!s->setup_done.load()) {
        if (strstr(msg, "\"setupComplete\"")) s->setup_done.store(true);
        return;
    }
    if (strstr(msg, "\"inlineData\"")) HandleAudio(s, msg);
    if (FlagTrue(msg, "interrupted")) GeminiAudio::Flush();
    if (FlagTrue(msg, "turnComplete")) {
        GeminiAudio::EndOfTurn();
        s->turn_done.store(true);
    }
    if (len < 24 * 1024 && strstr(msg, "\"toolCall\"")) ParseTools(s, msg, len);
    if (strstr(msg, "\"goAway\"")) s->goaway.store(true);
}

void WsEvent(void* arg, esp_event_base_t, int32_t id, void* data) {
    Sess* s = static_cast<Sess*>(arg);
    auto* d = static_cast<esp_websocket_event_data_t*>(data);
    switch (id) {
        case WEBSOCKET_EVENT_CONNECTED:
            s->connected.store(true);
            break;
        case WEBSOCKET_EVENT_DISCONNECTED:
        case WEBSOCKET_EVENT_CLOSED:
            s->closed.store(true);
            break;
        case WEBSOCKET_EVENT_ERROR: {
            // error_type NONE (t0) carries no information: its other fields are uninitialised (that is the huge "sk"
            // number you saw). It used to end a healthy session with red error eyes. Ignore it: a real drop is still
            // reported by a typed error (t1..t4) or by the DISCONNECTED / CLOSED event, which ends the session cleanly.
            if (!d || d->error_handle.error_type == WEBSOCKET_ERROR_TYPE_NONE) {
                ESP_LOGW(TAG, "WS error event with type NONE ignored");
                break;
            }
            char b[120];
            if (d) {
                // One compact line (fits the eyes caption): t = error type, tls = esp-tls error, stk = mbedTLS error
                // (shown as -0x.... like the mbedTLS docs), sk = socket errno, hs = HTTP status of the WS upgrade.
                const auto& eh = d->error_handle;
                const int stk = (int)eh.esp_tls_stack_err;
                snprintf(b, sizeof(b), "WS t%d tls 0x%x stk %s0x%x sk %d hs %d", (int)eh.error_type,
                         (unsigned)eh.esp_tls_last_esp_err, stk < 0 ? "-" : "", (unsigned)(stk < 0 ? -stk : stk),
                         (int)eh.esp_transport_sock_errno, (int)eh.esp_ws_handshake_status_code);
                ESP_LOGE(TAG, "%s (cert flags 0x%x)", b, (unsigned)eh.esp_tls_cert_verify_flags);
            } else {
                snprintf(b, sizeof(b), "WS error");
            }
            s->SetError(b);
            s->closed.store(true);
            break;
        }
        case WEBSOCKET_EVENT_DATA: {
            if (!d) break;
            if (d->op_code == 0x8) {                         // close frame: 2-byte code + reason text
                if (d->data_len >= 2 && d->data_ptr) {
                    const unsigned char* p = reinterpret_cast<const unsigned char*>(d->data_ptr);
                    const int code = (p[0] << 8) | p[1];
                    if (code != 1000 && code != 1001) {          // 1000 / 1001 = normal close: end quietly, no red eyes
                        char b[140];
                        snprintf(b, sizeof(b), "closed %d: %s", code,
                                 Ascii(std::string(d->data_ptr + 2, (size_t)d->data_len - 2), 100).c_str());
                        s->SetError(b);
                    }
                }
                s->closed.store(true);
                break;
            }
            if (d->op_code != 0x1 && d->op_code != 0x2 && d->op_code != 0x0) break;   // ping/pong
            if (!s->msg) break;
            if (d->payload_offset == 0 && d->op_code != 0x0) {
                s->msg_len = 0;
                s->overflow = false;
            }
            if (!s->overflow) {
                if (s->msg_len + (size_t)d->data_len > kMsgCap) {
                    s->overflow = true;
                } else if (d->data_len > 0 && d->data_ptr) {
                    memcpy(s->msg.get() + s->msg_len, d->data_ptr, (size_t)d->data_len);
                    s->msg_len += (size_t)d->data_len;
                }
            }
            if (d->fin && d->payload_offset + d->data_len >= d->payload_len) {
                if (!s->overflow) {
                    s->msg.get()[s->msg_len] = 0;
                    HandleMessage(s, reinterpret_cast<const char*>(s->msg.get()), s->msg_len);
                } else {
                    ESP_LOGW(TAG, "dropped an oversized message");
                }
                s->msg_len = 0;
            }
            break;
        }
        default:
            break;
    }
}

std::string BuildToolResponse(const Tool& t, const std::string& result) {
    cJSON* root = cJSON_CreateObject();
    cJSON* tr = cJSON_AddObjectToObject(root, "toolResponse");
    cJSON* arr = cJSON_AddArrayToObject(tr, "functionResponses");
    cJSON* fr = cJSON_CreateObject();
    cJSON_AddStringToObject(fr, "id", t.id.c_str());
    cJSON_AddStringToObject(fr, "name", t.name.c_str());
    cJSON* resp = cJSON_AddObjectToObject(fr, "response");
    cJSON_AddStringToObject(resp, "result", result.c_str());
    cJSON_AddItemToArray(arr, fr);
    char* s = cJSON_PrintUnformatted(root);
    std::string out = s ? s : "";
    if (s) cJSON_free(s);
    cJSON_Delete(root);
    return out;
}

// A text turn from the client (used for the "new voice" greeting after set_voice).
bool SendText(Sess* s, const std::string& text) {
    cJSON* root = cJSON_CreateObject();
    cJSON* ri = cJSON_AddObjectToObject(root, "realtimeInput");
    cJSON_AddStringToObject(ri, "text", text.c_str());
    char* p = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!p) return false;
    const std::string msg = p;
    cJSON_free(p);
    return esp_websocket_client_send_text(s->ws, msg.c_str(), (int)msg.size(), pdMS_TO_TICKS(3000)) >= 0;
}

size_t Resample(const int16_t* in, size_t n, int in_rate, int16_t* out, size_t cap, int out_rate) {
    if (n == 0 || cap == 0) return 0;
    if (in_rate == out_rate) {
        const size_t c = std::min(n, cap);
        memcpy(out, in, c * 2);
        return c;
    }
    size_t outn = (size_t)((uint64_t)n * out_rate / in_rate);
    outn = std::min(outn, cap);
    const float ratio = (float)in_rate / (float)out_rate;
    for (size_t i = 0; i < outn; i++) {
        const float pos = (float)i * ratio;
        const size_t idx = (size_t)pos;
        const float frac = pos - (float)idx;
        const int s0 = in[std::min(idx, n - 1)];
        const int s1 = in[std::min(idx + 1, n - 1)];
        out[i] = (int16_t)(s0 + (int)((float)(s1 - s0) * frac));
    }
    return outn;
}

const char kMicPrefix[] = "{\"realtimeInput\":{\"audio\":{\"data\":\"";
const char kMicSuffix[] = "\",\"mimeType\":\"audio/pcm;rate=16000\"}}}";
const char kAudioEnd[] = "{\"realtimeInput\":{\"audioStreamEnd\":true}}";   // tells the server the mic stream paused

// ------------------------------------------------------------------ one WebSocket link (token + socket + setup)
struct Link {
    TokenInfo tok;
    std::unique_ptr<Sess> sess;
};

void CloseLink(Link& L) {
    if (L.sess && L.sess->ws) {
        esp_websocket_client_close(L.sess->ws, pdMS_TO_TICKS(1000));
        esp_websocket_client_destroy(L.sess->ws);
        L.sess->ws = nullptr;
    }
}

// "wss://host[:port]/path" -> host / port / path, so esp_websocket_client gets an explicit SNI host name and the long
// ?access_token=... query is only part of the GET line. Returns false for anything unexpected (caller then uses the URI).
struct WsParts {
    std::string host, path;
    int port = 443;
};

bool SplitWsUrl(const std::string& u, WsParts* o) {
    static const char kScheme[] = "wss://";
    const size_t sl = sizeof(kScheme) - 1;
    if (u.compare(0, sl, kScheme) != 0) return false;
    const size_t pe = u.find('/', sl);
    std::string auth = u.substr(sl, pe == std::string::npos ? std::string::npos : pe - sl);
    o->path = pe == std::string::npos ? "/" : u.substr(pe);
    if (o->path.find('?') != std::string::npos) return false;
    const size_t colon = auth.find(':');
    if (colon != std::string::npos) {
        o->port = atoi(auth.c_str() + colon + 1);
        auth.resize(colon);
    }
    if (auth.empty() || o->port <= 0 || o->port > 65535) return false;
    o->host = auth;
    return true;
}

// Fetches a fresh token, opens the WebSocket and completes the setup handshake. On failure the link is closed.
bool OpenLink(Link& L, const std::string& voice_now, const std::string& lang_now, std::string* err) {
    L.tok = TokenInfo();
    if (!FetchToken(&L.tok, voice_now, lang_now, err)) {
        *err = Ascii(*err, 110);
        return false;
    }
    ESP_LOGW(TAG, "token ok: voice=%s language=%s model=%s", L.tok.voice.c_str(), L.tok.language.c_str(),
             L.tok.model.empty() ? "(worker default)" : L.tok.model.c_str());
    // The ws_url from the Worker has no secret in it (the access_token is appended below), so it is safe to log.
    ESP_LOGW(TAG, "ws url: %s (token %u chars)", L.tok.ws_url.c_str(), (unsigned)L.tok.token.size());

    L.sess = std::make_unique<Sess>();
    Sess* s = L.sess.get();
    s->msg = PsramAlloc(kMsgCap + 1);
    s->pcm = PsramAlloc(kPcmCap);
    if (!s->msg || !s->pcm) { *err = "out of memory (ws buffers)"; return false; }

    const std::string query = "?access_token=" + PercentEncode(L.tok.token);
    const std::string url = L.tok.ws_url + query;
    WsParts parts;
    const bool split_ok = SplitWsUrl(L.tok.ws_url, &parts);
    const std::string full_path = parts.path + query;
    ESP_LOGW(TAG, "ws host=%s port=%d path=%s split=%d", parts.host.c_str(), parts.port, parts.path.c_str(), (int)split_ok);

    // Up to two connect attempts: a quick failure (error event right away, before any timeout) gets one clean retry
    // with a brand-new client; a timeout is not retried so the user never waits twice as long.
    bool linked = false;
    for (int attempt = 0; attempt < 2 && !linked; attempt++) {
        if (attempt > 0) {
            ESP_LOGW(TAG, "WS connect retry after: %s", err->c_str());
            DelayMs(400);
            s->closed.store(false);
            s->connected.store(false);
            s->ClearError();
        }

        esp_websocket_client_config_t cfg = {};
        // First attempt: explicit host/port/path (host is also the TLS SNI name). The retry uses the plain URI instead,
        // so if one way of describing the same server trips something, the other gets a chance.
        if (split_ok && attempt == 0) {
            cfg.host = parts.host.c_str();
            cfg.port = parts.port;
            cfg.path = full_path.c_str();
        } else {
            cfg.uri = url.c_str();
        }
        ESP_LOGW(TAG, "WS attempt %d via %s", attempt + 1, (split_ok && attempt == 0) ? "host/port/path" : "uri");
        cfg.transport = WEBSOCKET_TRANSPORT_OVER_SSL;            // wss:// explicitly (never plain TCP)
        cfg.buffer_size = GEMINI_WS_BUFFER_SIZE;
        cfg.task_stack = std::max(GEMINI_WS_TASK_STACK, 10240);   // the TLS handshake runs in this task
        cfg.task_prio = 5;
        cfg.crt_bundle_attach = esp_crt_bundle_attach;           // Mozilla root bundle (same as the working HTTPS calls)
        cfg.use_global_ca_store = false;
        cfg.skip_cert_common_name_check = false;
        cfg.network_timeout_ms = GEMINI_WS_CONNECT_TIMEOUT_MS;
        cfg.reconnect_timeout_ms = GEMINI_WS_CONNECT_TIMEOUT_MS;
        cfg.disable_auto_reconnect = true;
        cfg.ping_interval_sec = 10;

        s->ws = esp_websocket_client_init(&cfg);
        if (!s->ws) { *err = "ws init failed"; return false; }
        esp_websocket_register_events(s->ws, WEBSOCKET_EVENT_ANY, WsEvent, s);

        if (esp_websocket_client_start(s->ws) != ESP_OK) {
            *err = "ws start failed";
            CloseLink(L);
            return false;
        }
        for (int w = 0; w < GEMINI_WS_CONNECT_TIMEOUT_MS / 20 + 50 && !s->connected && !s->closed; w++) DelayMs(20);
        if (s->connected) {
            linked = true;
            break;
        }
        const std::string e = s->GetError();
        const bool fast_fail = s->closed.load();       // closed/disconnected before connecting, i.e. not a timeout
        *err = !e.empty() ? e : (fast_fail ? "WS closed before connect" : "WS connect timeout");
        CloseLink(L);
        if (!fast_fail) return false;      // timeout: do not retry
    }
    if (!linked) return false;

    if (esp_websocket_client_send_text(s->ws, L.tok.setup_json.c_str(), (int)L.tok.setup_json.size(),
                                       pdMS_TO_TICKS(5000)) < 0) {
        *err = "setup send failed";
        CloseLink(L);
        return false;
    }
    for (int w = 0; w < 8000 / 20 && !s->setup_done && !s->closed; w++) DelayMs(20);
    if (!s->setup_done) {
        const std::string e = s->GetError();
        *err = e.empty() ? "no setupComplete (bad model name?)" : e;
        CloseLink(L);
        return false;
    }
    return true;
}

}  // namespace

GeminiLive::Result GeminiLive::RunSession(AudioCodec* codec, const Events& ev,
                                          const std::function<bool()>& stop_requested) {
    Result res;
    auto state = [&](State st) { if (ev.on_state) ev.on_state(st); };
    auto status = [&](const std::string& t) { if (ev.on_status) ev.on_status(t); };

    state(State::kConnecting);
    status("Connecting...");

    // Values the Worker gave us during this session (see FetchToken): used for any reconnect.
    std::string voice_now, lang_now;

    // ---- 1-3. token + WebSocket + setup handshake ----
    Link link;
    bool opened_link = OpenLink(link, voice_now, lang_now, &res.error);
    if (!opened_link && IsQuotaError(res.error)) {
        // This model's quota is used up: ask the Worker for a different one and try once more right away.
        ESP_LOGW(TAG, "quota error at connect (%s): retrying with rotate_model", res.error.c_str());
        g_rotate_model.store(true);
        status("Switching model...");
        res.error.clear();
        opened_link = OpenLink(link, voice_now, lang_now, &res.error);
        if (!opened_link && IsQuotaError(res.error)) g_rotate_model.store(true);   // still out: rotate again next tap
    }
    if (!opened_link) return res;
    Sess* sess = link.sess.get();
    if (stop_requested()) {
        CloseLink(link);
        res.ok = true;
        return res;
    }
    res.opened = true;
    ESP_LOGW(TAG, "Live session open");

    // ---- 4. conversation loop ----
    GeminiAudio::Begin();
    codec->EnableInput(true);

    const int in_rate = codec->input_sample_rate() > 0 ? codec->input_sample_rate() : GEMINI_MIC_RATE;
    const int ch = std::max(1, codec->input_channels());
    const size_t frame = (size_t)in_rate * GEMINI_MIC_CHUNK_MS / 1000;
    const size_t out_cap = (size_t)GEMINI_MIC_RATE * GEMINI_MIC_CHUNK_MS / 1000 + 16;
    const size_t b64_cap = 4 * ((out_cap * 2 + 2) / 3) + 8;
    std::vector<int16_t> raw(frame * (size_t)ch);
    std::vector<int16_t> mono(frame);
    std::vector<int16_t> mic16(out_cap);
    std::vector<char> json(sizeof(kMicPrefix) + b64_cap + sizeof(kMicSuffix));
    memcpy(json.data(), kMicPrefix, sizeof(kMicPrefix) - 1);

    state(State::kListening);
    status("");

    const int64_t t_start = NowMs();
    int64_t last_activity = t_start;
    int64_t last_voice = 0;
    int64_t last_play = 0;
    bool voice_seen = false;
    bool speaking = false;
    bool user_stop = false;
    int64_t state_since = t_start;       // when the current eye/session state began
    int64_t turn_done_since = 0;         // when turnComplete was first seen and not yet handled
    int fails = 0;
    bool reconnect_pending = false;      // set_voice succeeded: reopen the WebSocket right away
    std::string announce_text;           // greeting the new voice speaks after the reconnect
    State cur_state = State::kListening;
    auto set_state = [&](State st) {
        if (st != cur_state) {
            cur_state = st;
            state_since = NowMs();
            state(st);
        }
    };

    // ---- microphone gate state (see GEMINI_GATE_* at the top of this file) ----
    constexpr size_t kPreFrames = GEMINI_GATE_PREROLL_MS / GEMINI_MIC_CHUNK_MS;
    std::vector<int16_t> pre(kPreFrames * out_cap);      // ring of the most recent silent frames
    std::vector<size_t> pre_len(kPreFrames, 0);
    std::vector<int16_t> zeros(out_cap, 0);              // keepalive frame
    size_t pre_head = 0, pre_count = 0;
    bool gate_open = false;
    int64_t last_gate_voice = 0, last_keepalive = 0, hold_since = 0, last_diag = 0;
    bool hold_warned = false;
    uint32_t sent_frames = 0, gated_frames = 0;
    int lvl_max = 0;

    // Encodes n 16 kHz samples and sends them as one realtimeInput.audio message.
    auto send_pcm = [&](const int16_t* pcm, size_t n) -> bool {
        size_t olen = 0;
        if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(json.data() + sizeof(kMicPrefix) - 1), b64_cap, &olen,
                                  reinterpret_cast<const unsigned char*>(pcm), n * 2) != 0) {
            return false;
        }
        char* tail = json.data() + sizeof(kMicPrefix) - 1 + olen;
        memcpy(tail, kMicSuffix, sizeof(kMicSuffix));   // includes the terminating NUL
        const int total = (int)(sizeof(kMicPrefix) - 1 + olen + sizeof(kMicSuffix) - 1);
        return esp_websocket_client_send_text(sess->ws, json.data(), total, pdMS_TO_TICKS(2000)) >= 0;
    };
    auto send_audio_end = [&]() {
        esp_websocket_client_send_text(sess->ws, kAudioEnd, (int)sizeof(kAudioEnd) - 1, pdMS_TO_TICKS(1000));
    };

    while (true) {
        const int64_t now = NowMs();
        if (stop_requested()) { user_stop = true; break; }
        if (sess->closed || sess->goaway) break;
        if (now - t_start > GEMINI_LIVE_MAX_SESSION_MS) { res.idle_end = true; break; }

        // -- tool calls queued by the WebSocket task --
        std::vector<Tool> tools;
        if (sess->tool_seen.exchange(false)) {
            std::lock_guard<std::mutex> l(sess->mu);
            tools.swap(sess->tools);
        }
        for (const Tool& t : tools) {
            // Instant tools (the model calls set_emotion around every reply) must NOT flip the eyes to Thinking:
            // that is what left them stuck on "..." when the call arrived after the turn had already finished.
            const bool quick_tool = (t.name == "set_emotion" || t.name == "show_help");
            if (!speaking && !quick_tool) set_state(State::kThinking);
            std::string result = "ok";
            if (t.name == "set_emotion") {
                if (ev.on_emotion) ev.on_emotion(t.arg);
            } else if (t.name == "show_help") {
                if (ev.on_help) ev.on_help();
                result = "The shortcuts guide is on the screen.";
            } else if (t.name == "save_memory") {
                result = MemoryCall("save", t.arg);
            } else if (t.name == "recall_memory") {
                result = MemoryCall("recall", "");
            } else if (t.name == "web_search") {
                status("Looking it up...");
                const ToolReply r = ToolCall("web_search", t.args_json);
                result = r.text;
                status("");
            } else if (t.name == "play_radio") {
                status("Finding radio...");
                ToolReply r = ToolCall("play_radio", t.args_json);
                status("");
                result = r.text;
                if (r.ok && !r.cands.empty()) {
                    res.radio = true;
                    res.radio_candidates = std::move(r.cands);
                    res.radio_name = res.radio_candidates.front().name;
                    res.radio_url = res.radio_candidates.front().url;
                }
            } else if (t.name == "set_language") {
                const ToolReply r = ToolCall("set_language", t.args_json);
                result = r.text;
                if (r.ok && !r.language.empty()) lang_now = r.language;
            } else if (t.name == "set_voice") {
                const ToolReply r = ToolCall("set_voice", t.args_json);
                result = r.text;
                if (r.ok && r.reconnect && !r.voice.empty()) {
                    voice_now = r.voice;
                    if (!r.language.empty()) lang_now = r.language;
                    announce_text = !r.announce_prompt.empty() ? r.announce_prompt : r.announce;
                    reconnect_pending = true;
                }
            } else {
                result = "Unknown tool";
            }
            const std::string reply = BuildToolResponse(t, result);
            esp_websocket_client_send_text(sess->ws, reply.c_str(), (int)reply.size(), pdMS_TO_TICKS(3000));
            last_activity = NowMs();
        }
        if (res.radio) break;

        // -- voice switch: close the socket and reconnect at once; the new voice greets the user --
        if (reconnect_pending) {
            reconnect_pending = false;
            ESP_LOGW(TAG, "voice switch -> %s: reconnecting", voice_now.c_str());
            codec->EnableInput(false);
            GeminiAudio::EndOfTurn();
            GeminiAudio::WaitDrained(2500);        // let a short "ok" from the old voice finish
            GeminiAudio::Flush();
            CloseLink(link);
            set_state(State::kThinking);
            status("Switching voice...");
            std::string e;
            if (!OpenLink(link, voice_now, lang_now, &e)) {
                res.error = Ascii(e, 110);
                break;
            }
            sess = link.sess.get();
            if (!announce_text.empty()) SendText(sess, announce_text);
            codec->EnableInput(true);
            speaking = false;
            voice_seen = false;
            last_voice = 0;
            last_play = NowMs();
            last_activity = NowMs();
            fails = 0;
            status("");
            continue;
        }

        // -- model audio started / finished --
        if (sess->speak_started.exchange(false)) {
            speaking = true;
            set_state(State::kSpeaking);
            last_activity = now;
        }
        const bool playing = GeminiAudio::IsPlaying() || GeminiAudio::Buffered() > 0;
        if (playing) {
            last_play = now;
            last_activity = now;
        }
        if (sess->turn_done) {
            if (turn_done_since == 0) turn_done_since = now;
            // turnComplete + playback drained -> Listening. If the buffer somehow never reports empty, give up
            // waiting after 12 s (the ring holds ~10.9 s) so the eyes can never stay stuck.
            if (!playing || now - turn_done_since > 12000) {
                sess->turn_done = false;
                turn_done_since = 0;
                speaking = false;
                set_state(State::kListening);
                last_activity = now;
            }
        }

        // Safety net: "Thinking" with no tool running and no audio for 8 s means the server has nothing more to say.
        // (Tool calls run synchronously above, so none can be in flight here.)
        if (cur_state == State::kThinking && !speaking && now - state_since > 8000) {
            set_state(State::kListening);
            voice_seen = false;
            last_activity = now;
        }

        // -- idle end --
        if (!speaking && now - last_activity > GEMINI_LIVE_IDLE_MS) { res.idle_end = true; break; }

        // -- microphone frame --
        if (!codec->InputData(raw)) {
            if (++fails > 200) { res.error = "mic read failed"; break; }
            DelayMs(5);
            continue;
        }
        fails = 0;
        int64_t sum = 0;
        for (size_t i = 0; i < frame; i++) {
            const int16_t sv = raw[i * (size_t)ch];   // channel 0 = microphone
            mono[i] = sv;
            sum += sv < 0 ? -sv : sv;
        }
        const size_t n16 = Resample(mono.data(), frame, in_rate, mic16.data(), mic16.size(), GEMINI_MIC_RATE);

        const int lvl = (int)(sum / (int64_t)frame);     // mean |sample| of this 40 ms frame
        lvl_max = std::max(lvl_max, lvl);

        // Half-duplex: while the speaker is (or was just) playing, nothing is sent, so the model never hears itself.
        // Safety: if that "speaker busy" flag ever stays on for GEMINI_MAX_HOLD_MS, unmute anyway (and say so in the log).
        const bool raw_hold = playing || (now - last_play < GEMINI_ECHO_HOLD_MS);
        bool hold = raw_hold;
        if (!raw_hold) {
            hold_since = 0;
            hold_warned = false;
        } else {
            if (hold_since == 0) hold_since = now;
            if (now - hold_since > GEMINI_MAX_HOLD_MS) {
                if (!hold_warned) {
                    ESP_LOGW(TAG, "mic was muted for %d s (playing=%d buffered=%u): forcing it open",
                             GEMINI_MAX_HOLD_MS / 1000, (int)playing, (unsigned)GeminiAudio::Buffered());
                    hold_warned = true;
                }
                hold = false;
            }
        }

        if (!hold && lvl > GEMINI_VAD_THRESHOLD) {
            last_voice = now;
            last_activity = now;
            voice_seen = true;
        }
        if (voice_seen && !speaking && cur_state == State::kListening && last_voice > 0 && now - last_voice > 600) {
            set_state(State::kThinking);   // the user finished talking; the server is about to answer
            voice_seen = false;
        }

        // ---- noise gate: stream only while someone is talking ----
        const bool loud = !hold && lvl > GEMINI_GATE_THRESHOLD;
        if (loud) last_gate_voice = now;

        if (hold) {
            if (gate_open) {
                gate_open = false;
                send_audio_end();
            }
            pre_count = 0;
            gated_frames++;
        } else {
            if (loud && !gate_open) {
                gate_open = true;
                // the audio from just before the onset goes first, oldest frame first
                for (size_t k = 0; k < pre_count; k++) {
                    const size_t idx = (pre_head + kPreFrames - pre_count + k) % kPreFrames;
                    send_pcm(pre.data() + idx * out_cap, pre_len[idx]);
                    sent_frames++;
                }
                pre_count = 0;
            }
            if (gate_open && now - last_gate_voice <= GEMINI_GATE_HANGOVER_MS) {
                if (send_pcm(mic16.data(), n16)) sent_frames++;
            } else {
                if (gate_open) {                 // silent for the whole hangover: close the gate
                    gate_open = false;
                    send_audio_end();
                }
                gated_frames++;
                memcpy(pre.data() + pre_head * out_cap, mic16.data(), n16 * 2);   // keep it for the next onset
                pre_len[pre_head] = n16;
                pre_head = (pre_head + 1) % kPreFrames;
                if (pre_count < kPreFrames) pre_count++;
                if (GEMINI_GATE_KEEPALIVE_MS > 0 && now - last_keepalive >= GEMINI_GATE_KEEPALIVE_MS) {
                    send_pcm(zeros.data(), n16);   // one 40 ms silence frame
                    last_keepalive = now;
                }
            }
        }

        if (now - last_diag >= 5000) {           // lets you tune the thresholds from the serial log
            ESP_LOGW(TAG, "mic: peak %d (gate>%d, voice>%d) muted=%d gate=%d sent=%u gated=%u", lvl_max,
                     (int)GEMINI_GATE_THRESHOLD, (int)GEMINI_VAD_THRESHOLD, (int)hold, (int)gate_open,
                     (unsigned)sent_frames, (unsigned)gated_frames);
            lvl_max = 0;
            sent_frames = gated_frames = 0;
            last_diag = now;
        }
    }

    // ---- 5. wind down ----
    codec->EnableInput(false);
    const std::string ws_err = link.sess ? link.sess->GetError() : std::string();
    CloseLink(link);

    if (user_stop || !res.error.empty()) {
        GeminiAudio::Stop();                       // cut the sound immediately
    } else {
        GeminiAudio::EndOfTurn();                  // let the last words finish
        GeminiAudio::WaitDrained(res.radio ? 6000 : 4000);
        GeminiAudio::Stop();
    }

    if (res.error.empty()) {
        if (user_stop || res.idle_end || res.radio) {
            res.ok = true;
        } else if (!ws_err.empty()) {
            res.error = Ascii(ws_err, 110);        // server closed with a reason (quota, model, ...)
        } else {
            res.ok = true;                         // plain close / goAway
        }
    }
    if (IsQuotaError(res.error)) {
        g_rotate_model.store(true);                // the next BOOT tap asks the Worker for another Live model
        ESP_LOGW(TAG, "quota error: next /token request will ask for a different model");
    }
    ESP_LOGW(TAG, "Live session ended: ok=%d idle=%d radio=%d err=%s", (int)res.ok, (int)res.idle_end, (int)res.radio,
             res.error.c_str());
    return res;
}
