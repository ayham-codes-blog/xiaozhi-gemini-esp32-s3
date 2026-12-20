#!/usr/bin/env python3
"""Patches upstream xiaozhi-esp32 for the Gemini build. Fails loudly if an anchor is missing.
Usage: gemini_patch.py <upstream_dir>
Optional env GEMINI_DISPLAY_DEFINES="DISPLAY_WIDTH=240;DISPLAY_HEIGHT=240;DISPLAY_MIRROR_X=false"
"""
import os, re, sys, pathlib

root = pathlib.Path(sys.argv[1])

# ---------------------------------------------------------------- 0) the overlay must be complete
GEMINI_SOURCES = [
    "gemini/gemini_client.cc",
    "gemini/gemini_audio.cc",
    "gemini/gemini_eyes.cc",
    "gemini/gemini_live.cc",
    "gemini/gemini_radio.cc",
    "gemini/gemini_app.cc",
]
GEMINI_HEADERS = [
    "gemini/gemini_config.h",
    "gemini/gemini_client.h",
    "gemini/gemini_audio.h",
    "gemini/gemini_eyes.h",
    "gemini/gemini_live.h",
    "gemini/gemini_radio.h",
    "gemini/gemini_app.h",
]
absent = [f for f in GEMINI_SOURCES + GEMINI_HEADERS if not (root / "main" / f).exists()]
if absent:
    sys.exit("ERROR: overlay files missing in main/: " + ", ".join(absent) + " (copy them into your repo's main/gemini/)")

# ---------------------------------------------------------------- 1) CMake sources
cm = root / "main" / "CMakeLists.txt"
s = cm.read_text()
todo_src = [f for f in GEMINI_SOURCES if f'"{f}"' not in s]
if todo_src:
    add = " ".join(f'"{f}"' for f in todo_src)
    s, n = re.subn(r"set\(SOURCES", lambda m: "set(SOURCES " + add, s, count=1)
    if n != 1:
        sys.exit("ERROR: 'set(SOURCES' not found in main/CMakeLists.txt - send me that file")
    cm.write_text(s)
    print("patched main/CMakeLists.txt: + " + " ".join(todo_src))
else:
    print("main/CMakeLists.txt already lists every Gemini source")

# ---- 1b) component requirements for our sources (IDF 6.x no longer links every component into "main") ----
NEEDED = [
    "esp_http_client", "esp-tls", "mbedtls", "app_update",
    "esp_wifi",                            # Wi-Fi TX power cap (prevents 3.3V rail dips)
    "cjson",                               # cJSON (worker replies, Live tool calls)
    "espressif__esp_websocket_client",     # Live API WebSocket (added to the manifest below)
    "espressif__esp_audio_codec",          # MP3/AAC radio decoding (already in the upstream manifest)
]

def add_priv_requires(cmake_text, needed):
    m = re.search(r"idf_component_register\s*\(", cmake_text)
    if not m:
        sys.exit("ERROR: idf_component_register( not found in main/CMakeLists.txt - send me that file")
    start = m.end()
    depth, i, in_str = 1, start, False
    while i < len(cmake_text) and depth:
        c = cmake_text[i]
        if c == '"':
            in_str = not in_str
        elif not in_str:
            if c == "(":
                depth += 1
            elif c == ")":
                depth -= 1
        i += 1
    if depth:
        sys.exit("ERROR: unbalanced parentheses in idf_component_register(...)")
    end = i - 1                       # index of the closing ")"
    call = cmake_text[start:end]
    tokens = set(re.findall(r"[A-Za-z0-9_\-@/.]+", call))
    todo = [n for n in needed if n not in tokens]
    if not todo:
        print("PRIV_REQUIRES already complete")
        return cmake_text
    pr = re.search(r"\bPRIV_REQUIRES\b", call)
    if pr:
        ins = start + pr.end()
        new = cmake_text[:ins] + " " + " ".join(todo) + cmake_text[ins:]
    else:
        new = cmake_text[:end] + "\n                       PRIV_REQUIRES " + " ".join(todo) + cmake_text[end:]
    print("PRIV_REQUIRES += " + " ".join(todo))
    return new

cm.write_text(add_priv_requires(cm.read_text(), NEEDED))

# ---- 1c) managed component for the Live API WebSocket ----
mf = root / "main" / "idf_component.yml"
if not mf.exists():
    sys.exit("ERROR: main/idf_component.yml not found - send me the file list of main/")
mt = mf.read_text()
if "esp_websocket_client" in mt:
    print("idf_component.yml already has esp_websocket_client")
else:
    mt, n = re.subn(r"^dependencies:[ \t]*$", "dependencies:\n  espressif/esp_websocket_client: '*'", mt, count=1, flags=re.M)
    if n != 1:
        sys.exit("ERROR: 'dependencies:' not found in main/idf_component.yml - send me that file")
    mf.write_text(mt)
    print("added espressif/esp_websocket_client to main/idf_component.yml")

# ---------------------------------------------------------------- 2) version pin (stops OTA overwriting your other apps)
top = root / "CMakeLists.txt"
t = top.read_text()
t, n = re.subn(r'set\(PROJECT_VER\s+"[^"]*"\)', 'set(PROJECT_VER "99.0.0")', t, count=1)
if n != 1:
    sys.exit("ERROR: set(PROJECT_VER ...) not found in CMakeLists.txt. Do NOT flash without a version pin - send me that file")
top.write_text(t)
print("pinned PROJECT_VER to 99.0.0")

# ---------------------------------------------------------------- 3) your pins -> bread-compact-wifi-lcd board
BOARD = "bread-compact-wifi-lcd"
cfg = root / "main" / "boards" / BOARD / "config.h"
if not cfg.exists():
    sys.exit(f"ERROR: {cfg} not found. Board folder name changed upstream - send me the list of main/boards/")

# logical pin -> (candidate macro names, GPIO number or None for NC)
LOGICAL = {
    "mic_ws":   (["AUDIO_I2S_MIC_GPIO_WS"], 4),
    "mic_sck":  (["AUDIO_I2S_MIC_GPIO_SCK"], 8),
    "mic_din":  (["AUDIO_I2S_MIC_GPIO_DIN"], 14),
    "spk_dout": (["AUDIO_I2S_SPK_GPIO_DOUT"], 40),
    "spk_bclk": (["AUDIO_I2S_SPK_GPIO_BCLK"], 41),
    "spk_lrck": (["AUDIO_I2S_SPK_GPIO_LRCK"], 42),
    "boot":     (["BOOT_BUTTON_GPIO"], 0),
    "lcd_mosi": (["DISPLAY_MOSI_PIN", "DISPLAY_SDA_PIN"], 12),
    "lcd_clk":  (["DISPLAY_CLK_PIN", "DISPLAY_SCLK_PIN", "DISPLAY_SCK_PIN", "DISPLAY_SCL_PIN"], 48),
    "lcd_dc":   (["DISPLAY_DC_PIN"], 47),
    "lcd_rst":  (["DISPLAY_RST_PIN"], 3),
    "lcd_bl":   (["DISPLAY_BACKLIGHT_PIN"], 39),
    "lcd_cs":   (["DISPLAY_CS_PIN"], None),          # CS is tied to GND on your TFT
}
OPTIONAL = {"lcd_cs"}                                 # fine if the macro does not exist
LED_DECOY = 38                                        # unused pin, keeps the status LED off your TFT clock (48)

name_to_value = {}
for key, (names, gpio) in LOGICAL.items():
    for nm in names:
        name_to_value[nm] = ("GPIO_NUM_NC" if gpio is None else f"GPIO_NUM_{gpio}", key)

text = cfg.read_text()
pat = re.compile(r"^(\s*#\s*define\s+)(\w+)(\s+)(GPIO_NUM_\w+)(.*)$", re.M)
found_keys, final = set(), {}

def repl(m):
    pre, name, sp, val, rest = m.groups()
    if name in name_to_value:
        newv, key = name_to_value[name]
        found_keys.add(key)
    elif name == "BUILTIN_LED_GPIO":
        newv = f"GPIO_NUM_{LED_DECOY}"
    else:
        newv = "GPIO_NUM_NC"            # any other board pin (touch/volume buttons, duplex I2S...) is disabled
    final[name] = newv
    return f"{pre}{name}{sp}{newv}{rest}"

text = pat.sub(repl, text)
missing = [k for k in LOGICAL if k not in found_keys and k not in OPTIONAL]
if missing:
    names = sorted(re.findall(r"#\s*define\s+(\w+)\s+GPIO_NUM_\w+", cfg.read_text()))
    sys.exit(f"ERROR: macros not found for {missing}. GPIO macros present in {cfg.name}: {names}")

# ---- display: 320x240 landscape, panel colour element order = BGR ----
# The ST7789 module on this build needs LCD_RGB_ELEMENT_ORDER_BGR: without it sky blue (0x3DB8FF) shows as
# yellow/orange and the red error eyes show as blue. It is forced below in the board source (and in the
# DISPLAY_RGB_ORDER macro if the upstream config.h has one).
RGB_ORDER = "LCD_RGB_ELEMENT_ORDER_BGR"
DISPLAY = {
    "DISPLAY_WIDTH": "320", "DISPLAY_HEIGHT": "240",
    "DISPLAY_OFFSET_X": "0", "DISPLAY_OFFSET_Y": "0",
    "DISPLAY_MIRROR_X": "false", "DISPLAY_MIRROR_Y": "false", "DISPLAY_SWAP_XY": "true",
    "DISPLAY_INVERT_COLOR": "false", "DISPLAY_BACKLIGHT_OUTPUT_INVERT": "false",
}
if re.search(r"\bDISPLAY_RGB_ORDER\b", text):
    DISPLAY["DISPLAY_RGB_ORDER"] = RGB_ORDER
ov = os.environ.get("GEMINI_DISPLAY_DEFINES", "").strip()
for item in filter(None, (x.strip() for x in ov.split(";"))):
    k, v = item.split("=", 1)
    DISPLAY[k.strip()] = v.strip()
    print(f"override {k.strip()} = {v.strip()}")
block = "\n// ---- Gemini build: display settings ----\n"
for k, v in DISPLAY.items():
    block += f"#undef {k}\n#define {k} {v}\n"
text = text.rstrip("\n") + "\n" + block
cfg.write_text(text)

# SPI timing in the board source (upstream uses SPI mode 2 @ 80 MHz, which can give a white/garbled screen
# on modules with CS tied low). Use mode 0 @ 40 MHz. The panel colour order is forced to BGR here as well.
for src in sorted(cfg.parent.glob("*.cc")):
    code = src.read_text()
    code, n_mode = re.subn(r"(\bspi_mode\s*=\s*)\d+", r"\g<1>0", code)
    code, n_clk = re.subn(r"(\bpclk_hz\s*=\s*)[^;,]+", r"\g<1>40 * 1000 * 1000", code)
    # colour element order: replace whatever upstream sets (RGB or BGR or a macro) with BGR
    code, n_rgb = re.subn(r"(\brgb_ele_order\s*=\s*)[\w:]+", r"\g<1>" + RGB_ORDER, code)
    n_rgb_added = 0
    if n_rgb == 0:
        # upstream never sets it (zero-init = RGB): add the assignment right before the panel is created
        m = re.search(r"^([ \t]*)[^\n]*esp_lcd_new_panel_st7789\(\s*\w+\s*,\s*&(\w+)\s*,", code, re.M)
        if m:
            code = code[:m.start()] + f"{m.group(1)}{m.group(2)}.rgb_ele_order = {RGB_ORDER};\n" + code[m.start():]
            n_rgb_added = 1
    src.write_text(code)
    print(f"{src.name}: spi_mode x{n_mode}, pclk_hz x{n_clk}, rgb_ele_order x{n_rgb} (+{n_rgb_added} inserted)")
    if n_clk == 0:
        print(f"WARNING: pclk_hz not found in {src.name}; SPI clock left as upstream")
    if n_mode == 0:
        print(f"note: {src.name} never sets spi_mode, so it is already mode 0")
    if n_rgb == 0 and n_rgb_added == 0:
        print(f"note: {src.name} has no rgb_ele_order and no esp_lcd_new_panel_st7789 call; colour order untouched there")

used = {}
for nm, v in final.items():
    if v == "GPIO_NUM_NC":
        continue
    if v in used:
        sys.exit(f"ERROR: GPIO conflict: {nm} and {used[v]} both use {v}")
    used[v] = nm
print(f"patched {cfg} :")
for nm, v in sorted(final.items()):
    print(f"   {nm:32s} {v}")
