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
    struct VoiceResult {
        bool ok = false;            // false = transport/HTTP error (see error); true = got at least the reply text
        int http_status = 0;
        std::string reply_text;     // decoded X-Reply-Text
        std::string tts_error;      // set when only text could be produced (no audio)
        int sample_rate = 0;
        size_t samples = 0;         // samples streamed to the sink
        std::string error;
    };
    // Called with mono int16 samples at `rate` Hz; return false to stop.
    using PcmSink = std::function<bool(const int16_t* samples, size_t count)>;
    using RateSink = std::function<bool(const int16_t* samples, size_t count, int rate)>;
    using TextCallback = std::function<void(const std::string& text)>;

    // POST {mime, audio_b64} (16 kHz mono WAV) to <worker>/chat.
    static ChatResult Chat(const int16_t* pcm16k, size_t samples);
    // POST {text, voice, format:"pcm"} to <worker>/tts and stream 16 kHz PCM to sink.
    static bool Speak(const std::string& text, const PcmSink& sink, std::string* error);
    // ONE request: send recorded 16 kHz audio to <worker>/voice. on_text fires once the reply text is known
    // (before audio starts); the PCM then streams in 2 KB chunks straight into sink.
    static VoiceResult Voice(const int16_t* pcm16k, size_t samples, const TextCallback& on_text, const RateSink& sink);
};
