#pragma once
// Procedural LVGL "RoboEyes" for the 320x240 landscape ST7789 (black background, no image assets).
//
// The eyes live on LVGL's top layer, so they cover the normal Xiaozhi UI without touching it;
// Hide() brings the normal UI back. All drawing happens inside one LVGL timer (runs under the display
// lock); the setters below only store a few atomic values and are safe from any task.
//
// Modes:    Idle (blink + glance), Listening (wide, focused), Thinking (squint, looking up, pulsing "..."),
//           Speaking (happy curved lower lids that bounce with the audio level), Radio (closed, swaying,
//           bouncing with the music), Error (sad red eyes).
// Emotions: set by the model's set_emotion tool; they shape the eyes in Idle / Speaking / Radio and fade
//           back to neutral by themselves.
#include <cstdint>

enum class EyeMode : int { kIdle = 0, kListening, kThinking, kSpeaking, kRadio, kError };
enum class EyeEmotion : int { kNeutral = 0, kHappy, kSad, kSurprised, kAngry, kLove, kSleepy, kCurious };

class GeminiEyes {
public:
    // Builds the overlay and starts the animation timer. Idempotent. Returns false if there is no LVGL display.
    static bool Show();
    // Removes the overlay and stops the timer (normal UI visible again).
    static void Hide();
    static bool IsShown();

    static void SetMode(EyeMode mode);
    static void SetEmotion(EyeEmotion emotion);
    // Name from the set_emotion tool: neutral, happy, sad, surprised, angry, love, sleepy, curious.
    // Returns false (and sets neutral) for an unknown name.
    static bool SetEmotion(const char* name);

    // Small gray line at the bottom for status/errors. ASCII only (the default font has no Arabic).
    // duration_ms = 0 keeps it until replaced; "" or nullptr clears it.
    static void SetCaption(const char* ascii_text, int duration_ms = 0);
};
