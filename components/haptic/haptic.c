#include "haptic.h"
#include "esp_log.h"

static const char *TAG = "haptic";

esp_err_t haptic_init(void) {
    ESP_LOGI(TAG, "haptic init (stub: console log)");
    return ESP_OK;
}

void haptic_play(float intensity) {
    if (intensity < 0.0f) intensity = 0.0f;
    if (intensity > 1.0f) intensity = 1.0f;
    /* Per-call logging suppressed — haptic_play runs at 100 Hz and spams
       the console. The Signaling stats task prints aggregate throughput. */
    (void)intensity;
}
