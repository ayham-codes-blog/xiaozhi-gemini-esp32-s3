#pragma once
// ====== EDIT THESE ======
#define GEMINI_WORKER_URL    "https://xiaozhi-gemini.asterdoesarts.workers.dev"
// Either paste the token here (use a PRIVATE repo!) or leave the placeholder and
// add a GitHub secret named GEMINI_DEVICE_TOKEN; the workflow substitutes it.
#define GEMINI_DEVICE_TOKEN  "PASTE_DEVICE_TOKEN_HERE"
// Only used by the old /voice fallback. The Live path takes its voice from the Worker (KV / VOICE variable):
// Puck = male (default), Kore = female. Switching is done by voice ("use the female voice").
#define GEMINI_VOICE         "Puck"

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

// ====== recording (old /voice fallback path only) ======
#define GEMINI_MAX_RECORD_MS   8000
#define GEMINI_SILENCE_MS      1200
#define GEMINI_NO_SPEECH_MS    4000
#define GEMINI_VAD_THRESHOLD   500    // mean |sample| per 30 ms frame; raise if it never stops, lower if it never starts

#define GEMINI_HTTP_TIMEOUT_MS 45000

// ====== shared NVS safety ======
// The ONLY NVS partition this firmware may use is the one labelled "nvs" at this offset
// (your original, holding Wi-Fi, settings and Bluetooth bonds). "nvs_apps" is never opened.
#define GEMINI_EXPECTED_NVS_OFFSET 0x9000

// =====================================================================================
//  Live API ("Bunduq") settings
// =====================================================================================

// 1 = talk through the Gemini Live WebSocket (token from the Worker's POST /token).
// 0 = always use the old /voice record-then-reply path.
#define GEMINI_LIVE_ENABLED            1
// If the token request or WebSocket fails, fall back to /voice for that turn.
#define GEMINI_LIVE_FALLBACK_TO_VOICE  1

// Button behaviour in gemini mode (BOOT, GPIO 0):
//   tap while idle   -> start a Live conversation
//   tap during it    -> end it (also interrupts speech)
//   tap during radio -> stop radio
// A press shorter than this counts as a tap; longer presses are handled by the existing hold logic.
#define GEMINI_TAP_MAX_MS              600

// A conversation ends by itself after this long with no speech from either side.
#define GEMINI_LIVE_IDLE_MS            20000
// Hard cap for one session (Google limits audio sessions; stay well below it).
#define GEMINI_LIVE_MAX_SESSION_MS     (10 * 60 * 1000)

// ---- network ----
#define GEMINI_TOKEN_PATH              "/token"
#define GEMINI_MEMORY_PATH             "/memory"
#define GEMINI_TOOL_PATH               "/tool"          // web_search, play_radio, set_language, set_voice
#define GEMINI_TOKEN_TIMEOUT_MS        12000
#define GEMINI_TOOL_TIMEOUT_MS         20000            // weather/news/radio lookups can take several seconds
#define GEMINI_TOKEN_RESP_MAX          16384   // bytes, heap/PSRAM (holds the whole setup JSON + station list)
#define GEMINI_TOOL_RESP_MAX           8192
#define GEMINI_WS_CONNECT_TIMEOUT_MS   10000
#define GEMINI_WS_TASK_STACK           6144
#define GEMINI_WS_BUFFER_SIZE          4096    // esp_websocket_client fragment buffer
#define GEMINI_WS_MAX_MSG_BYTES        (96 * 1024)   // one reassembled server message (PSRAM)

// ---- audio formats (fixed by the Live API) ----
#define GEMINI_MIC_RATE                16000   // up: 16 kHz, 16-bit, mono
#define GEMINI_PLAY_RATE               24000   // down: 24 kHz, 16-bit, mono (also the ring-buffer rate)
#define GEMINI_MIC_CHUNK_MS            40      // mic frame sent per WebSocket message

// ---- speaker ----
#define GEMINI_VOLUME_PERCENT          65      // set after codec start; lower = less amp current / brownout risk
#define GEMINI_BEEP_AMPLITUDE          4500    // was 9000

// ---- power / stability (used by gemini_app.cc) ----
#define GEMINI_WIFI_TX_POWER_QDBM      58      // esp_wifi_set_max_tx_power unit is 0.25 dBm: 58 = 14.5 dBm (72 = 18 dBm browned out the 3.3 V rail)
#define GEMINI_BACKLIGHT_PERCENT       65
#define GEMINI_ERROR_CAPTION_MS        8000    // how long a Live/WebSocket error stays on screen before the /voice fallback
#define GEMINI_HELP_MS                 6000    // BOOT shortcuts guide: how long it stays on screen

// ---- PSRAM jitter buffer (MALLOC_CAP_SPIRAM) ----
#define GEMINI_RING_BYTES              (512 * 1024)   // ~10.9 s of 24 kHz mono 16-bit
#define GEMINI_PREBUFFER_MS            900     // fill this much before playback starts (kills crackle on slow Wi-Fi)
#define GEMINI_REBUFFER_MS             500     // after an underrun, refill this much before resuming
#define GEMINI_PLAY_TASK_STACK         4096
#define GEMINI_PLAY_TASK_PRIO          6
#define GEMINI_PLAY_TASK_CORE          1
#define GEMINI_PLAY_CHUNK_MS           20      // size of each write to the codec

// derived byte counts (24 kHz mono 16-bit = 48 bytes per ms)
#define GEMINI_BYTES_PER_MS            (GEMINI_PLAY_RATE * 2 / 1000)
#define GEMINI_PREBUFFER_BYTES         (GEMINI_PREBUFFER_MS * GEMINI_BYTES_PER_MS)
#define GEMINI_REBUFFER_BYTES          (GEMINI_REBUFFER_MS * GEMINI_BYTES_PER_MS)

static_assert(GEMINI_PREBUFFER_BYTES * 2 < GEMINI_RING_BYTES, "prebuffer must be well below the ring size");
static_assert(GEMINI_VOLUME_PERCENT >= 0 && GEMINI_VOLUME_PERCENT <= 100, "volume is a percentage");

// ---- internet radio ----
#define GEMINI_RADIO_ENABLED           1
#define GEMINI_RADIO_PREBUFFER_MS      1500    // radio is far less latency-critical than speech
#define GEMINI_RADIO_HTTP_TIMEOUT_MS   10000
#define GEMINI_RADIO_READ_CHUNK        4096    // bytes per HTTP read
#define GEMINI_RADIO_INBUF_BYTES       (64 * 1024)   // compressed MP3/AAC input buffer (PSRAM)
#define GEMINI_RADIO_TASK_STACK        12288   // MP3/AAC decoder needs more stack than the rest
#define GEMINI_RADIO_TASK_PRIO         5
#define GEMINI_RADIO_RECONNECT_TRIES   3
#define GEMINI_RADIO_MAX_CANDIDATES    6       // stream URLs the Worker may return; tried in order until one plays

// ---- RoboEyes (LVGL, landscape 320x240, black background) ----
#define GEMINI_EYES_ENABLED            1
#define GEMINI_LCD_W                   320
#define GEMINI_LCD_H                   240
#define GEMINI_EYES_FRAME_MS           33      // ~30 fps animation timer while nothing is playing
#define GEMINI_EYES_FRAME_PLAYING_MS   100     // ~10 fps while audio plays, so SPI DMA never starves I2S
#define GEMINI_EYE_COLOR               0x3DB8FF   // bright sky blue (#3DB8FF), true RGB (panel is set to BGR order by gemini_patch.py)
#define GEMINI_EYE_W                   84
#define GEMINI_EYE_H                   104
#define GEMINI_EYE_GAP                 52      // space between the two eyes
#define GEMINI_EYE_RADIUS              30
#define GEMINI_BLINK_MIN_MS            2200    // idle blink interval range
#define GEMINI_BLINK_MAX_MS            5200
#define GEMINI_GLANCE_MIN_MS           1800    // idle look-around interval range
#define GEMINI_GLANCE_MAX_MS           4200
