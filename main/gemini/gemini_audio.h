#pragma once
// PSRAM jitter buffer + dedicated playback task for Gemini mode.
//
// Producers (the Live WebSocket task, the radio decoder task) push 24 kHz mono 16-bit PCM with Write().
// A FreeRTOS task pinned to its own core drains the buffer into the codec in 20 ms chunks, so network
// stalls no longer reach the speaker. Playback starts only after a prebuffer has filled, and after an
// underrun it refills before resuming (no stutter, no repeated DMA data).
//
// Call order:   codec->Start();  GeminiAudio::Init(codec);   // once, after the codec is started
//               GeminiAudio::Begin();  Write()...  EndOfTurn()  ... Stop();
#include <cstddef>
#include <cstdint>

class AudioCodec;

class GeminiAudio {
public:
    // Allocates the ring in PSRAM (MALLOC_CAP_SPIRAM), applies GEMINI_VOLUME_PERCENT, starts the task.
    // Safe to call twice. Returns false if PSRAM is exhausted.
    static bool Init(AudioCodec* codec);

    // Opens a playback session and empties the buffer. prebuffer_bytes = 0 uses GEMINI_PREBUFFER_BYTES.
    // (For radio pass GEMINI_RADIO_PREBUFFER_MS * GEMINI_BYTES_PER_MS.)
    static void Begin(size_t prebuffer_bytes = 0);

    // Producer side: mono 24 kHz int16 samples. Waits up to timeout_ms while the buffer is full.
    // Returns false if the session ended, the buffer was flushed meanwhile, or the wait timed out.
    static bool Write(const int16_t* pcm, size_t samples, uint32_t timeout_ms = 3000);

    // No more audio for now (end of a model turn): play out whatever is buffered without waiting for the
    // prebuffer threshold. The session stays open for the next turn.
    static void EndOfTurn();

    // Drop all buffered audio immediately (user interrupted / barge-in). Session stays open.
    static void Flush();

    // End the session: drop audio, turn the speaker off. Blocks up to ~500 ms.
    static void Stop();

    // Waits until everything written so far has been played (or the session ended).
    static bool WaitDrained(uint32_t timeout_ms);

    static bool IsActive();       // a session is open
    static bool IsPlaying();      // the task is currently feeding the codec
    static size_t Buffered();     // bytes waiting in the ring
    static int Level();           // 0..100 loudness of what is being played (for the eyes)
    static uint32_t Underruns();  // counter, for logs
};
