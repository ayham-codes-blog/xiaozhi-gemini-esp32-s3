#pragma once
// Internet radio for Gemini mode: HTTP(S) MP3/AAC stream -> esp_audio_codec decoder -> mono 24 kHz -> GeminiAudio
// (the same PSRAM jitter buffer + playback task the Live session uses, with a longer prebuffer).
//
// Play() blocks until stop_requested() returns true (BOOT tap) or the stream fails for good. The download and
// decode run in their own task (core 0) so the playback task on core 1 is never starved.
#include <functional>
#include <string>

class GeminiRadio {
public:
    struct Result {
        bool ok = false;         // true = stopped by the user, false = stream failed (see error)
        std::string error;       // short ASCII, safe to show on the LCD
    };

    // name is only used for the status text. on_status gets short ASCII lines ("Buffering...", "Reconnecting...").
    // Requires GeminiAudio::Init() and no other open GeminiAudio session.
    static Result Play(const std::string& url, const std::string& name, const std::function<bool()>& stop_requested,
                       const std::function<void(const std::string& ascii)>& on_status);
};
