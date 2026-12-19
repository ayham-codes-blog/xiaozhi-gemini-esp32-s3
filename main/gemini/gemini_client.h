#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

class GeminiClient {
public:
    struct ChatResult {
        bool ok = false;
        int http_status = 0;
        std::string text;
        std::string error;
    };
    // Called with 16 kHz mono int16 samples; return false to stop.
    using PcmSink = std::function<bool(const int16_t* samples, size_t count)>;

    // POST {mime, audio_b64} (16 kHz mono WAV) to <worker>/chat.
    static ChatResult Chat(const int16_t* pcm16k, size_t samples);
    // POST {text, voice, format:"pcm"} to <worker>/tts and stream PCM to sink.
    static bool Speak(const std::string& text, const PcmSink& sink, std::string* error);
};
