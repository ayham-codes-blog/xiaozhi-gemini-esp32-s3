#pragma once

class GeminiApp {
public:
    static bool IsGeminiSelected();            // reads NVS "gemini"/"llm_backend"
    static void SetGeminiSelected(bool on);
    static void StartToggleWatcher();          // default mode: hold BOOT after power-on => switch to gemini
    [[noreturn]] static void Run();            // gemini mode: never returns
};
