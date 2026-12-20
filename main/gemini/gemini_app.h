#pragma once

// Public API is unchanged, so main.cc needs no edits.
class GeminiApp {
public:
    static bool IsGeminiSelected();            // reads NVS "gemini"/"llm_backend"
    static void SetGeminiSelected(bool on);
    static void StartButtonWatcher();          // BOOT: hold 1.5-5 s + release = switch backend, hold 5 s = back to boot-menu
    // Gemini mode, never returns. BOOT tap: start a Live conversation / end it / stop radio.
    [[noreturn]] static void Run();
};
