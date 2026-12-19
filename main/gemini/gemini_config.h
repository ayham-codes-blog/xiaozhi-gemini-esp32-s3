#pragma once
// ====== EDIT THESE ======
#define GEMINI_WORKER_URL    "https://xiaozhi-gemini.asterdoesarts.workers.dev"
// Either paste the token here (use a PRIVATE repo!) or leave the placeholder and
// add a GitHub secret named GEMINI_DEVICE_TOKEN; the workflow substitutes it.
#define GEMINI_DEVICE_TOKEN  "PASTE_DEVICE_TOKEN_HERE"
#define GEMINI_VOICE         "Kore"

// ====== backend switch (stored in NVS namespace "gemini", key "llm_backend") ======
#define GEMINI_NVS_NAMESPACE   "gemini"
#define GEMINI_NVS_KEY         "llm_backend"      // values: "gemini" or "default"
#define GEMINI_DEFAULT_BACKEND "default"          // used until the key exists

// Button used for toggling / push-to-talk. GPIO 0 = BOOT button.
// Do NOT hold it while pressing reset (that enters download mode).
#define GEMINI_TOGGLE_GPIO        0
#define GEMINI_TOGGLE_HOLD_MS     1500   // default mode: hold this long within the window to switch to gemini
#define GEMINI_TOGGLE_WINDOW_MS   10000  // default mode: window after power-on
#define GEMINI_BACK_HOLD_MS       2000   // gemini mode: hold this long to switch back to default

// ====== recording ======
#define GEMINI_MAX_RECORD_MS   8000
#define GEMINI_SILENCE_MS      1200
#define GEMINI_NO_SPEECH_MS    4000
#define GEMINI_VAD_THRESHOLD   500    // mean |sample| per 30 ms frame; raise if it never stops, lower if it never starts

#define GEMINI_HTTP_TIMEOUT_MS 45000

// ====== shared NVS safety ======
// The ONLY NVS partition this firmware may use is the one labelled "nvs" at this offset
// (your original, holding Wi-Fi, settings and Bluetooth bonds). "nvs_apps" is never opened.
#define GEMINI_EXPECTED_NVS_OFFSET 0x9000
