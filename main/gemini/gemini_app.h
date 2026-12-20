#pragma once

class GeminiApp {
public:
    static bool IsGeminiSelected();            // reads NVS "gemini"/"llm_backend"
    static void SetGeminiSelected(bool on);
    static void StartButtonWatcher();          // BOOT: hold 1.5-5 s + release = switch backend, hold 5 s = back to boot-menu
    [[noreturn]] static void Run();            // gemini mode: never returns
};
