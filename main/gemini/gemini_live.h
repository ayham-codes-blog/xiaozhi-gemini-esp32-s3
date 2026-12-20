#pragma once
// Gemini Live API client for the ESP32-S3.
//
// RunSession() does one whole conversation and blocks until it ends:
//   1. POST <worker>/token            -> short-lived token + ready-made `setup` message (voice + language come from the Worker)
//   2. WSS  generativelanguage.googleapis.com ...BidiGenerateContentConstrained?access_token=...
//   3. streams 16 kHz mono mic audio up, pushes the 24 kHz audio coming down into GeminiAudio (PSRAM jitter buffer)
//   4. runs the model's tools:
//        set_emotion, show_help          -> handled here / by the callbacks
//        save_memory, recall_memory      -> Worker /memory
//        web_search, set_language        -> Worker /tool
//        play_radio                      -> Worker /tool (several stream URLs); the caller plays them
//        set_voice                       -> Worker /tool, then the WebSocket is closed and reopened at once and the new
//                                           voice greets the user (no tap needed)
// Callbacks are always invoked from the calling task (never from the WebSocket task), so they may touch the
// display/eyes freely.
//
// Requires GeminiAudio::Init(codec) to have been called, Wi-Fi up and a valid clock (TLS).
#include <functional>
#include <string>
#include <vector>

class AudioCodec;

class GeminiLive {
public:
    enum class State { kConnecting, kListening, kThinking, kSpeaking };

    struct Events {
        std::function<void(State)> on_state;
        std::function<void(const std::string& emotion)> on_emotion;   // from the set_emotion tool
        std::function<void(const std::string& ascii_text)> on_status; // short ASCII for the LCD caption
        std::function<void()> on_help;                                // from the show_help tool: show the BOOT shortcuts guide
    };

    struct RadioCandidate {
        std::string name;
        std::string url;
    };

    struct Result {
        bool opened = false;     // reached setupComplete. false => nothing was said; caller may fall back to /voice
        bool ok = false;         // ended normally (idle timeout, user stop, radio request)
        bool idle_end = false;   // nobody spoke for GEMINI_LIVE_IDLE_MS
        bool radio = false;      // the model asked for radio: try radio_candidates in order, then return to idle
        std::string radio_name;  // first candidate (kept for older callers)
        std::string radio_url;   // first candidate (kept for older callers)
        std::vector<RadioCandidate> radio_candidates;   // 1..GEMINI_RADIO_MAX_CANDIDATES, best first
        std::string error;       // short ASCII, safe to show on the LCD
    };

    // stop_requested is polled every ~40 ms; return true to end the conversation (BOOT tap).
    static Result RunSession(AudioCodec* codec, const Events& ev, const std::function<bool()>& stop_requested);
};
