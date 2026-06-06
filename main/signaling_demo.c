#include "signaling_demo.h"

#include "agora_rtc_api.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

static const char *TAG = "signaling";

/* Role selection — CONFIG_AGORA_SIGNALING_DEVICE_ID ("A" or "B") flips
 * identity between two builds of the same firmware so each board can flash
 * once without regenerating tokens. */
static const char *s_local_uid;
static const char *s_remote_uid;
static const char *s_token;

static void role_init(void)
{
    if (strcmp(CONFIG_AGORA_SIGNALING_DEVICE_ID, "A") == 0) {
        s_local_uid  = CONFIG_AGORA_SIGNALING_UID_A;
        s_remote_uid = CONFIG_AGORA_SIGNALING_UID_B;
        s_token      = CONFIG_AGORA_SIGNALING_TOKEN_A;
    } else if (strcmp(CONFIG_AGORA_SIGNALING_DEVICE_ID, "B") == 0) {
        s_local_uid  = CONFIG_AGORA_SIGNALING_UID_B;
        s_remote_uid = CONFIG_AGORA_SIGNALING_UID_A;
        s_token      = CONFIG_AGORA_SIGNALING_TOKEN_B;
    } else {
        ESP_LOGE(TAG, "Invalid CONFIG_AGORA_SIGNALING_DEVICE_ID=\"%s\" — expected \"A\" or \"B\"",
                 CONFIG_AGORA_SIGNALING_DEVICE_ID);
        abort();
    }
    if (strlen(s_token) == 0) s_token = NULL;  /* disables token auth */
}

/* EventGroup bits */
#define WIFI_CONNECTED_BIT   BIT0
#define SIGNALING_LOGGED_IN_BIT BIT1

static EventGroupHandle_t s_events;

/* ------------------------------------------------------------------ */
/* Message payload                                                      */
/* ------------------------------------------------------------------ */
typedef struct {
    uint32_t seq;
    uint32_t timestamp_ms;
    float    force;
} __attribute__((packed)) signaling_msg_t;

/* ------------------------------------------------------------------ */
/* Throughput counters (sampled every 1 s, printed every 10 s)          */
/* ------------------------------------------------------------------ */
#define STATS_HISTORY 31  /* 30 s of history + current sample */

static volatile uint32_t s_tx_total;          /* sync send_rtm_data ret==0 */
static volatile uint32_t s_tx_fail_total;     /* sync send_rtm_data ret<0  */
static volatile uint32_t s_rx_total;
static volatile uint32_t s_ack_received;      /* async result: delivered    */
static volatile uint32_t s_ack_unreachable;   /* async result: peer offline */
static volatile uint32_t s_ack_timeout;       /* async result: timed out    */
static volatile uint32_t s_ack_other;         /* async result: other states */

/* RTT measurement — send_uptime_ms keyed by msg_id (seq).  On the ack-received
 * callback we compute now - send_ts to get the round-trip time from local TX
 * to peer-received ack. One-way latency ≈ RTT / 2.
 *
 * Ring is sized to comfortably hold ~20 s of in-flight messages at 100 Hz so
 * stale entries get overwritten before they're read. */
#define RTT_RING_SIZE 2048
static uint32_t s_send_ts_ms[RTT_RING_SIZE];

static volatile uint32_t s_rtt_count;     /* number of RTT samples */
static volatile uint32_t s_rtt_sum_ms;    /* sum for averaging     */
static volatile uint32_t s_rtt_min_ms = UINT32_MAX;
static volatile uint32_t s_rtt_max_ms;
static volatile uint32_t s_rtt_last_ms;

/* One-way (peer→this device) latency.  Requires both boards to be SNTP-
 * synchronized so msg.timestamp_ms (sender's UTC ms low32) and our local UTC
 * ms low32 share a common time base. */
static bool s_clock_synced;
static volatile uint32_t s_oneway_count;
static volatile uint32_t s_oneway_sum_ms;
static volatile uint32_t s_oneway_min_ms = UINT32_MAX;
static volatile uint32_t s_oneway_max_ms;
static volatile uint32_t s_oneway_last_ms;
/* Median: ring of recent one-way samples; sorted copy at print time. */
#define OW_SAMPLES 1024
static uint16_t s_ow_buf[OW_SAMPLES];
static volatile uint32_t s_ow_widx;   /* write index (wraps) */
static int ow_cmp_u16(const void *a, const void *b) {
    int x = *(const uint16_t *)a, y = *(const uint16_t *)b; return x - y;
}

/* Helper: low 32 bits of UTC milliseconds.  Wraps every ~49 days; both peers
 * use the same epoch so subtraction works as long as the local-vs-peer offset
 * stays under ~24 days, which is fine for any normal session. */
static inline uint32_t utc_ms_low32(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    uint64_t ms = (uint64_t)tv.tv_sec * 1000ULL + tv.tv_usec / 1000ULL;
    return (uint32_t)ms;
}

/* Last TX and last RX payloads, updated each operation, printed in stats. */
static signaling_msg_t s_last_tx;
static signaling_msg_t s_last_rx;
static char            s_last_rx_uid[64];
static bool            s_have_last_rx;

/* ------------------------------------------------------------------ */
/* WiFi                                                                 */
/* ------------------------------------------------------------------ */
static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "WiFi disconnected — reconnecting");
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "WiFi connected, IP: " IPSTR, IP2STR(&ev->ip_info.ip));
        xEventGroupSetBits(s_events, WIFI_CONNECTED_BIT);
    }
}

static void wifi_init(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                               &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                               &wifi_event_handler, NULL));

    wifi_config_t wifi_config = {0};
    strlcpy((char *)wifi_config.sta.ssid,     CONFIG_DEMO_WIFI_SSID,
            sizeof(wifi_config.sta.ssid));
    strlcpy((char *)wifi_config.sta.password, CONFIG_DEMO_WIFI_PASSWORD,
            sizeof(wifi_config.sta.password));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_connect());
}

/* ------------------------------------------------------------------ */
/* Agora RTC event handler (minimal — only errors logged)              */
/* ------------------------------------------------------------------ */
static void on_rtc_error(connection_id_t conn_id, int code, const char *msg)
{
    ESP_LOGE(TAG, "RTC error conn=%u code=%d: %s",
             (unsigned)conn_id, code, msg ? msg : "");
}

static const agora_rtc_event_handler_t s_rtc_handler = {
    .on_error = on_rtc_error,
};

/* ------------------------------------------------------------------ */
/* Agora Signaling callbacks                                            */
/* ------------------------------------------------------------------ */
static void on_rtm_event(const char *uid, rtm_event_type_e event_type,
                         rtm_err_code_e err_code)
{
    if (event_type == RTM_EVENT_TYPE_LOGIN) {
        if (err_code == ERR_RTM_OK) {
            ESP_LOGI(TAG, "Signaling login success uid=%s", uid);
            xEventGroupSetBits(s_events, SIGNALING_LOGGED_IN_BIT);
        } else {
            ESP_LOGE(TAG, "Signaling login failed uid=%s err=%d", uid, err_code);
        }
    } else if (event_type == RTM_EVENT_TYPE_KICKOFF) {
        ESP_LOGW(TAG, "Signaling kicked off uid=%s err=%d", uid, err_code);
    }
}

static void on_rtm_data(const char *uid, const void *msg, size_t msg_len,
                        const char *custom_type)
{
    (void)custom_type;
    /* Count EVERY inbound message toward RX throughput, regardless of size.
     * A foreign peer (e.g. the Linux hello_rtm tester) may use a different
     * payload size; we still want an accurate receive rate.  Do NOT log per
     * message — at 100 Hz that floods the UART and starves the send task. */
    s_rx_total++;

    if (msg_len == sizeof(signaling_msg_t)) {
        memcpy(&s_last_rx, msg, sizeof(s_last_rx));
        strlcpy(s_last_rx_uid, uid ? uid : "", sizeof(s_last_rx_uid));
        s_have_last_rx = true;

        /* One-way (peer→us) latency, only valid when both sides are SNTP-
         * synced AND the peer uses our 12-byte timestamped format. */
        if (s_clock_synced) {
            uint32_t now_ms = utc_ms_low32();
            uint32_t lat = now_ms - s_last_rx.timestamp_ms;
            if (lat < 60000U) {
                s_oneway_last_ms = lat;
                s_oneway_sum_ms += lat;
                s_oneway_count++;
                if (lat < s_oneway_min_ms) s_oneway_min_ms = lat;
                if (lat > s_oneway_max_ms) s_oneway_max_ms = lat;
                s_ow_buf[s_ow_widx % OW_SAMPLES] = (uint16_t)lat;
                s_ow_widx++;
            }
        }
    }
}

static void on_rtm_send_data_result(const char *uid, uint32_t msg_id,
                                    rtm_msg_state_e state)
{
    (void)uid;
    /* Per-message logging suppressed — fires at 100 Hz. The stats task
       prints the breakdown every 10 s. */
    switch (state) {
    case RTM_MSG_STATE_RECEIVED: {
        s_ack_received++;
        /* RTT from local TX to peer-received ack. */
        uint32_t now_ms  = (uint32_t)(esp_timer_get_time() / 1000ULL);
        uint32_t send_ms = s_send_ts_ms[msg_id % RTT_RING_SIZE];
        if (send_ms != 0) {
            uint32_t rtt = now_ms - send_ms;
            s_rtt_last_ms = rtt;
            s_rtt_sum_ms += rtt;
            s_rtt_count++;
            if (rtt < s_rtt_min_ms) s_rtt_min_ms = rtt;
            if (rtt > s_rtt_max_ms) s_rtt_max_ms = rtt;
        }
        break;
    }
    case RTM_MSG_STATE_UNREACHABLE: s_ack_unreachable++; break;
    case RTM_MSG_STATE_TIMEOUT:     s_ack_timeout++;     break;
    default:                        s_ack_other++;       break;
    }
}

static const agora_rtm_handler_t s_rtm_handler = {
    .on_rtm_event            = on_rtm_event,
    .on_rtm_data             = on_rtm_data,
    .on_rtm_send_data_result = on_rtm_send_data_result,
};

/* ------------------------------------------------------------------ */
/* Send task — 100 Hz; per-message logs suppressed, see stats_task     */
/* ------------------------------------------------------------------ */
static void signaling_send_task(void *arg)
{
    /* 100 Hz = 10 ms (1 kHz tick).  Tests whether batch-ack raised the drain
     * ceiling so 100 Hz sustains without queue growth. */
    /* 60 Hz = 16.67 ms.  Alternate 17/16 ms (1 kHz tick) → avg 16.5 ms ≈ 60 Hz.
     * Below the ~85 Hz core-1 drain ceiling, so no queue/back-pressure. */
    const TickType_t period_a = pdMS_TO_TICKS(17);
    const TickType_t period_b = pdMS_TO_TICKS(16);
    TickType_t       last   = xTaskGetTickCount();
    uint32_t         seq    = 0;

    while (1) {
        signaling_msg_t msg = {
            .seq          = seq,
            /* Wall-clock UTC ms low32 — receiver subtracts to get one-way
             * latency.  Falls back to uptime if SNTP didn't sync; the
             * receiver disables its one-way stat in that case. */
            .timestamp_ms = s_clock_synced
                                ? utc_ms_low32()
                                : (uint32_t)(esp_timer_get_time() / 1000ULL),
            .force        = (float)(seq % 100) / 100.0f,
        };

        /* Record send time BEFORE the API call so the ack callback can
         * compute RTT from this stamp.  Use 0 as the "absent" sentinel so
         * the callback knows to skip if the slot was wrapped/never set. */
        uint32_t send_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
        s_send_ts_ms[seq % RTT_RING_SIZE] = (send_ms == 0) ? 1 : send_ms;

        int ret = agora_rtc_send_rtm_data(s_remote_uid,
                                          &msg, sizeof(msg),
                                          seq, "haptic");
        if (ret == 0) {
            s_last_tx = msg;
            s_tx_total++;
        } else {
            /* ERR_RTM_EXCEED_MSG_CNT (1005) is expected above 60 qps */
            s_tx_fail_total++;
        }

        seq++;
        vTaskDelayUntil(&last, (seq & 1) ? period_a : period_b);
    }
}

/* ------------------------------------------------------------------ */
/* Stats task — samples counters every 1 s, prints summary every 10 s  */
/* ------------------------------------------------------------------ */
static void signaling_stats_task(void *arg)
{
    static uint32_t tx_hist[STATS_HISTORY];
    static uint32_t rx_hist[STATS_HISTORY];
    int idx = 0;
    int filled = 0;
    uint32_t tick = 0;     /* monotonic 1 Hz tick — drives print cadence */

    const TickType_t period = pdMS_TO_TICKS(1000); /* 1 Hz */
    TickType_t last = xTaskGetTickCount();

    while (1) {
        tx_hist[idx] = s_tx_total;
        rx_hist[idx] = s_rx_total;

        int sample_idx = idx;
        idx = (idx + 1) % STATS_HISTORY;
        if (filled < STATS_HISTORY) filled++;
        tick++;

        /* Print every 10 ticks (10 s) — keyed off the monotonic tick, NOT
           `filled`, which saturates at STATS_HISTORY. */
        if (tick % 10 == 0) {
            uint32_t now_tx = tx_hist[sample_idx];
            uint32_t now_rx = rx_hist[sample_idx];

            int idx_1s  = (sample_idx - 1 + STATS_HISTORY) % STATS_HISTORY;
            int idx_10s = (sample_idx - 10 + STATS_HISTORY) % STATS_HISTORY;
            int idx_30s = (sample_idx - 30 + STATS_HISTORY) % STATS_HISTORY;

            uint32_t tx_1s  = (filled >= 2)  ? now_tx - tx_hist[idx_1s]  : now_tx;
            uint32_t tx_10s = (filled >= 11) ? now_tx - tx_hist[idx_10s] : now_tx;
            uint32_t tx_30s = (filled >= 31) ? now_tx - tx_hist[idx_30s] : now_tx;
            uint32_t rx_1s  = (filled >= 2)  ? now_rx - rx_hist[idx_1s]  : now_rx;
            uint32_t rx_10s = (filled >= 11) ? now_rx - rx_hist[idx_10s] : now_rx;
            uint32_t rx_30s = (filled >= 31) ? now_rx - rx_hist[idx_30s] : now_rx;

            ESP_LOGI(TAG,
                "STATS  TX last 1s/10s/30s = %u / %u / %u (total=%u, fail=%u)  "
                "RX last 1s/10s/30s = %u / %u / %u (total=%u)",
                (unsigned)tx_1s, (unsigned)tx_10s, (unsigned)tx_30s,
                (unsigned)now_tx, (unsigned)s_tx_fail_total,
                (unsigned)rx_1s, (unsigned)rx_10s, (unsigned)rx_30s,
                (unsigned)now_rx);
            ESP_LOGI(TAG,
                "       ACK received=%u unreachable=%u timeout=%u other=%u",
                (unsigned)s_ack_received, (unsigned)s_ack_unreachable,
                (unsigned)s_ack_timeout, (unsigned)s_ack_other);

            /* CPU run-time stats: per-task % over the run.  IDLE0/IDLE1 give
             * per-core idle headroom — tells us if the send ceiling is CPU- or
             * flow-control-bound. */
            {
                static char rtbuf[1536];
                vTaskGetRunTimeStats(rtbuf);
                ESP_LOGI(TAG, "       --- CPU run-time stats (task : abs : %%) ---\n%s", rtbuf);
            }

            /* Round-trip latency to peer-received ack.  Snapshot the
             * accumulators so we get a self-consistent view, then reset the
             * delta accumulators so the next print is rate-windowed. */
            uint32_t cnt = s_rtt_count;
            uint32_t sum = s_rtt_sum_ms;
            uint32_t mn  = s_rtt_min_ms;
            uint32_t mx  = s_rtt_max_ms;
            uint32_t lst = s_rtt_last_ms;
            if (cnt > 0) {
                ESP_LOGI(TAG,
                    "       RTT (TX→ack)  last=%u  min=%u  avg=%u  max=%u  ms (n=%u)",
                    (unsigned)lst, (unsigned)mn,
                    (unsigned)(sum / cnt), (unsigned)mx,
                    (unsigned)cnt);
                /* Reset window stats for next 10 s. */
                s_rtt_count   = 0;
                s_rtt_sum_ms  = 0;
                s_rtt_min_ms  = UINT32_MAX;
                s_rtt_max_ms  = 0;
            }

            /* One-way (peer→us) latency — report MEDIAN (p50) + p90, robust
             * to jitter spikes (avg is misleading). Median over the recent
             * sample ring. */
            uint32_t ow_cnt = s_oneway_count;
            uint32_t ow_mn  = s_oneway_min_ms;
            uint32_t ow_mx  = s_oneway_max_ms;
            if (s_clock_synced && ow_cnt > 0) {
                uint32_t m = s_ow_widx < OW_SAMPLES ? s_ow_widx : OW_SAMPLES;
                static uint16_t tmp[OW_SAMPLES];
                memcpy(tmp, (const void *)s_ow_buf, sizeof(uint16_t) * m);
                qsort(tmp, m, sizeof(uint16_t), ow_cmp_u16);
                unsigned p50 = tmp[m / 2];
                unsigned p90 = tmp[(m * 90) / 100];
                ESP_LOGI(TAG,
                    "       ONE-WAY  %s→%s  MEDIAN=%u  p90=%u  min=%u  max=%u  ms (n=%u)",
                    s_remote_uid, s_local_uid,
                    p50, p90, (unsigned)ow_mn, (unsigned)ow_mx, (unsigned)ow_cnt);
                s_oneway_count   = 0;
                s_oneway_sum_ms  = 0;
                s_oneway_min_ms  = UINT32_MAX;
                s_oneway_max_ms  = 0;
                s_ow_widx        = 0;
            } else if (!s_clock_synced) {
                ESP_LOGI(TAG, "       ONE-WAY  (clock not synced — disabled)");
            }

            /* One sample message per 10 s */
            ESP_LOGI(TAG,
                "       last TX → %s seq=%u ts=%u force=%.2f",
                s_remote_uid,
                (unsigned)s_last_tx.seq, (unsigned)s_last_tx.timestamp_ms,
                s_last_tx.force);
            if (s_have_last_rx) {
                ESP_LOGI(TAG,
                    "       last RX ← %s seq=%u ts=%u force=%.2f",
                    s_last_rx_uid,
                    (unsigned)s_last_rx.seq, (unsigned)s_last_rx.timestamp_ms,
                    s_last_rx.force);
            }
        }

        vTaskDelayUntil(&last, period);
    }
}

/* ------------------------------------------------------------------ */
/* Init task (runs once, then deletes itself)                           */
/* ------------------------------------------------------------------ */
static void signaling_demo_init_task(void *arg)
{
    /* 0. Select identity from CONFIG_AGORA_SIGNALING_DEVICE_ID */
    role_init();
    ESP_LOGI(TAG, "Device ID=%s → uid=%s, peer=%s",
             CONFIG_AGORA_SIGNALING_DEVICE_ID, s_local_uid, s_remote_uid);

    /* 1. WiFi */
    wifi_init();
    ESP_LOGI(TAG, "Waiting for WiFi IP...");
    xEventGroupWaitBits(s_events, WIFI_CONNECTED_BIT,
                        pdFALSE, pdTRUE, portMAX_DELAY);

    /* 1a. SNTP — synchronize the system clock so per-direction one-way
     * latency can be computed across the two boards.  Don't block the demo
     * forever; if NTP fails we just won't print one-way stats. */
    ESP_LOGI(TAG, "Starting SNTP, waiting for time sync...");
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_init();
    for (int i = 0; i < 50; i++) {                /* up to 5 s */
        time_t now = 0;
        time(&now);
        if (now > 1700000000) {                   /* sane epoch */
            s_clock_synced = true;
            ESP_LOGI(TAG, "SNTP synced (utc_ms_low32=%u)",
                     (unsigned)utc_ms_low32());
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (!s_clock_synced) {
        ESP_LOGW(TAG, "SNTP did not sync within 5 s — one-way latency stats disabled");
    }

    /* 2. Agora SDK init — WARNING level (INFO floods UART and starves the
     *    send task; AUT link type already verified via type:3 + [aut] logs). */
    rtc_service_option_t opt = {0};
    opt.log_cfg.log_level = RTC_LOG_CRIT;  /* suppress per-message wrn/err UART flood */
    /* Pin North America — the region pin is the real one-way latency win
     * (GLOB can route through a farther edge). The Linux peer also pins
     * AREA_CODE_NA, so both meet at the same NA edge. */
    opt.area_code = AREA_CODE_NA;
    int ret = agora_rtc_init(CONFIG_AGORA_APP_ID, &s_rtc_handler, &opt);
    if (ret < 0) {
        ESP_LOGE(TAG, "agora_rtc_init failed err=%d (%s)",
                 ret, agora_rtc_err_2_str(ret));
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "Agora SDK %s initialized", agora_rtc_get_version());

    /* 2a. Force RTM link type = AUT (3).  1=TCP 2=TCP_TLS 3=AUT 4=AUT_TLS.
     * Without this the SDK picks a default; set explicitly so the transport
     * is deterministic.  Verify in the INFO log: "Create type:3" + [aut]. */
    ret = agora_rtc_set_params(0, "{\"rtc.rtm_link_type\": 3}");
    ESP_LOGI(TAG, "set rtm_link_type=3 (AUT) ret=%d", ret);

    /* 3. Signaling login */
    ret = agora_rtc_login_rtm(s_local_uid, s_token, &s_rtm_handler);
    if (ret < 0) {
        ESP_LOGE(TAG, "agora_rtc_login_rtm failed err=%d (%s)",
                 ret, agora_rtc_err_2_str(ret));
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Waiting for Signaling login...");
    xEventGroupWaitBits(s_events, SIGNALING_LOGGED_IN_BIT,
                        pdFALSE, pdTRUE, portMAX_DELAY);

    /* 4. Start 100 Hz send task + stats reporter (one summary every 10 s) */
    ESP_LOGI(TAG, "Starting 100 Hz Signaling sender");
    BaseType_t rc = xTaskCreate(signaling_send_task, "sig_send", 4096, NULL, 5, NULL);
    configASSERT(rc == pdPASS);
    rc = xTaskCreate(signaling_stats_task, "sig_stats", 4096, NULL, 4, NULL);
    configASSERT(rc == pdPASS);

    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------ */
/* Public API                                                           */
/* ------------------------------------------------------------------ */
void signaling_demo_start(void)
{
    s_events = xEventGroupCreate();
    configASSERT(s_events);

    BaseType_t rc = xTaskCreate(signaling_demo_init_task, "sig_init", 4096, NULL, 4, NULL);
    configASSERT(rc == pdPASS);
}
