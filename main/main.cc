#include <esp_err.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_partition.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "application.h"
#include "gemini/gemini_app.h"
#include "gemini/gemini_config.h"

#define TAG "main"

extern "C" void app_main(void) {
    esp_err_t ev = esp_event_loop_create_default();
    if (ev != ESP_OK && ev != ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(ev);

    // Safety check: the default NVS (label "nvs") must be your ORIGINAL partition at 0x9000.
    // nvs_flash_init() and everything built on it (Wi-Fi, Bluetooth, Settings, "gemini" key)
    // use exactly this partition. "nvs_apps" is never touched by this firmware.
    const esp_partition_t* nvs_part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, "nvs");
    if (nvs_part == nullptr || nvs_part->address != GEMINI_EXPECTED_NVS_OFFSET) {
        ESP_LOGE(TAG, "Default NVS is not at 0x%x (found %s). Halting to protect data.",
                 (unsigned)GEMINI_EXPECTED_NVS_OFFSET, nvs_part ? "other offset" : "none");
        while (true) vTaskDelay(portMAX_DELAY);
    }

    // Never erase: upstream calls nvs_flash_erase() on NO_FREE_PAGES / NEW_VERSION_FOUND.
    esp_err_t ret = nvs_flash_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init failed (%s). NOT erasing shared NVS. Halting.", esp_err_to_name(ret));
        while (true) vTaskDelay(portMAX_DELAY);
    }

    GeminiApp::StartButtonWatcher();   // both modes: backend switch + return to boot-menu

    if (GeminiApp::IsGeminiSelected()) {
        GeminiApp::Run();  // never returns
    }

    auto& app = Application::GetInstance();
    app.Initialize();
    app.Run();
}
