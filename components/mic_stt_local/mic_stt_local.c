#include <stdio.h>
#include <string.h>
#include <math.h>
#include "esp_log.h"
#include "esp_websocket_client.h"
#include "driver/i2s_std.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_heap_caps.h"

#include "speaker.h"
#include "ai_cloud.h"
#include "config_parameter.h"

// ================= CONFIG =================
#define WS_URL                  "ws://10.51.201.193:8000/ws/transcribe"

#define MIC_SAMPLE_RATE         16000

// --- I2S MIC (INMP441) - Dùng I2S_NUM_1 riêng ---
#define I2S_MIC_PORT            I2S_NUM_1
#define I2S_MIC_BCLK_PIN        GPIO_NUM_18   // BCLK riêng cho mic
#define I2S_MIC_WS_PIN          GPIO_NUM_8   // WS riêng cho mic
#define I2S_MIC_DIN_PIN         GPIO_NUM_12   // DIN từ INMP441

// --- VAD ---
// Tham số đã test hoạt động tốt
#define VAD_CHUNK               1024                // samples mỗi lần đọc
#define VAD_THRESHOLD           700                 // RMS ngưỡng giọng nói
#define VAD_SILENCE_MS          1500                // im lặng bao lâu thì cắt (ms)
#define VAD_SILENCE_CHUNKS      (VAD_SILENCE_MS * MIC_SAMPLE_RATE / 1000 / VAD_CHUNK)
#define VAD_PRE_ROLL            20                  // số chunk lưu trước khi phát hiện giọng
#define MAX_RECORD_SEC          5
#define MAX_SAMPLES             (MIC_SAMPLE_RATE * MAX_RECORD_SEC)

// INMP441: shift 14 bit rồi nhân 2 (đã test hoạt động)
#define INMP441_SHIFT           14
#define INMP441_GAIN            2

#define SEND_CHUNK              (1024 * 8)
#define RESP_BUF_SIZE           2048

// WS reconnect
#define WS_RECONNECT_TIMEOUT_MS 3000
#define WS_NETWORK_TIMEOUT_MS   10000
#define WS_CONNECT_WAIT_MS      10000
#define WS_RESPONSE_WAIT_MS     30000

// Event bits
#define WS_CONNECTED_BIT        BIT0
#define WS_RESPONSE_BIT         BIT1

static const char *TAG = "mic_stt";

// ================= GLOBALS =================
static i2s_chan_handle_t             rx_handle  = NULL;
static esp_websocket_client_handle_t ws_client  = NULL;
static EventGroupHandle_t            ws_evt_grp = NULL;
static char                          response_buf[RESP_BUF_SIZE];

// ================= FORWARD DECLARATIONS =================
static void stream_and_wait(int num_samples);
static void handle_stt_result(void);

// ================= I2S INIT =================
// Khởi tạo I2S riêng cho INMP441 trên I2S_NUM_1
static esp_err_t i2s_mic_init(void)
{
    // Tạo RX channel riêng cho mic trên I2S_NUM_1
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_MIC_PORT, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;

    esp_err_t ret = i2s_new_channel(&chan_cfg, NULL, &rx_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Không tạo được I2S RX channel: %s", esp_err_to_name(ret));
        return ret;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(MIC_SAMPLE_RATE),
        .slot_cfg = I2S_STD_MSB_SLOT_DEFAULT_CONFIG(
            I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO
        ),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = I2S_MIC_BCLK_PIN,
            .ws   = I2S_MIC_WS_PIN,
            .dout = I2S_GPIO_UNUSED,
            .din  = I2S_MIC_DIN_PIN,
            .invert_flags = { false, false, false },
        },
    };

    ret = i2s_channel_init_std_mode(rx_handle, &std_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Không init được I2S std mode: %s", esp_err_to_name(ret));
        return ret;
    }

    ret = i2s_channel_enable(rx_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Không enable được I2S RX: %s", esp_err_to_name(ret));
        return ret;
    }

    ESP_LOGI(TAG, "I2S MIC init OK (port=%d, BCLK=%d, WS=%d, DIN=%d)",
             I2S_MIC_PORT, I2S_MIC_BCLK_PIN, I2S_MIC_WS_PIN, I2S_MIC_DIN_PIN);

    return ESP_OK;
}

// ================= RMS =================
static float calc_rms(const int16_t *buf, int len)
{
    if (len == 0) return 0.0f;
    float sum = 0.0f;
    for (int i = 0; i < len; i++) {
        sum += (float)buf[i] * buf[i];
    }
    return sqrtf(sum / (float)len);
}

// ================= JSON UNESCAPE =================
static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int utf8_encode(uint32_t cp, char *out)
{
    if (cp <= 0x7F)   { out[0] = (char)cp; return 1; }
    if (cp <= 0x7FF)  { out[0] = (char)(0xC0 | (cp >> 6));
                        out[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    if (cp <= 0xFFFF) { out[0] = (char)(0xE0 | (cp >> 12));
                        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                        out[2] = (char)(0x80 | (cp & 0x3F)); return 3; }
    out[0] = '?';
    return 1;
}

static void json_unescape_inplace(char *s)
{
    char *src = s, *dst = s;
    while (*src) {
        if (*src != '\\') { *dst++ = *src++; continue; }
        src++;
        if (*src == '\0') break;
        switch (*src) {
            case '"':  *dst++ = '"';  src++; break;
            case '\\': *dst++ = '\\'; src++; break;
            case '/':  *dst++ = '/';  src++; break;
            case 'b':  *dst++ = '\b'; src++; break;
            case 'f':  *dst++ = '\f'; src++; break;
            case 'n':  *dst++ = '\n'; src++; break;
            case 'r':  *dst++ = '\r'; src++; break;
            case 't':  *dst++ = '\t'; src++; break;
            case 'u': {
                if (src[1] && src[2] && src[3] && src[4]) {
                    int h1 = hex_val(src[1]), h2 = hex_val(src[2]);
                    int h3 = hex_val(src[3]), h4 = hex_val(src[4]);
                    if (h1 >= 0 && h2 >= 0 && h3 >= 0 && h4 >= 0) {
                        uint32_t cp = (uint32_t)((h1<<12)|(h2<<8)|(h3<<4)|h4);
                        char utf8[4] = {0};
                        int n = utf8_encode(cp, utf8);
                        for (int i = 0; i < n; i++) *dst++ = utf8[i];
                        src += 5; break;
                    }
                }
                *dst++ = '?'; src++; break;
            }
            default: *dst++ = *src++; break;
        }
    }
    *dst = '\0';
}

// ================= WEBSOCKET =================
static void ws_event_handler(void *arg,
                             esp_event_base_t base,
                             int32_t event_id,
                             void *event_data)
{
    static bool rate_switched = false;
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;

    switch (event_id) {
    case WEBSOCKET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "WS connected");
        xEventGroupSetBits(ws_evt_grp, WS_CONNECTED_BIT);
        break;

    case WEBSOCKET_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "WS disconnected, reconnecting...");
        xEventGroupClearBits(ws_evt_grp, WS_CONNECTED_BIT);
        break;

    case WEBSOCKET_EVENT_DATA:
        if (data->op_code == 0x02) {
            // Binary frame = audio PCM từ Gemini
            if (!rate_switched) {
                speaker_start_gemini_stream();
                rate_switched = true;
            }
            speaker_feed_pcm((const uint8_t *)data->data_ptr, data->data_len);
        }
        else if (data->op_code == 0x01 && data->data_len > 0) {
            // Text frame = JSON response từ server
            int copy = (data->data_len < RESP_BUF_SIZE - 1)
                       ? data->data_len : RESP_BUF_SIZE - 1;
            memcpy(response_buf, data->data_ptr, copy);
            response_buf[copy] = '\0';

            ESP_LOGI(TAG, "WS recv: %s", response_buf);

            // Kiểm tra response từ server Python (có "status": "ok" hoặc "text")
            if (strstr(response_buf, "\"status\"") && strstr(response_buf, "\"text\"")) {
                ESP_LOGI(TAG, "Nhận response từ server");
                rate_switched = false;
                speaker_stop_gemini_stream();

                // Parse và phát TTS
                handle_stt_result();

                xEventGroupSetBits(ws_evt_grp, WS_RESPONSE_BIT);
            }
            // Fallback: check turn_complete (nếu dùng Gemini Live API trực tiếp)
            else if (strstr(response_buf, "turn_complete")) {
                bool no_model_audio =
                    strstr(response_buf, "\"no_model_audio\":true")  != NULL ||
                    strstr(response_buf, "\"no_model_audio\": true") != NULL;

                ESP_LOGI(TAG, "Gemini nói xong");
                rate_switched = false;
                speaker_stop_gemini_stream();

                if (no_model_audio) {
                    ESP_LOGW(TAG, "Server: không có audio Gemini → TTS local");
                    speak_vietnamese(
                        "Xin lỗi, mình không nghe rõ. Bạn nói lại giúp mình nhé.");
                }

                xEventGroupSetBits(ws_evt_grp, WS_RESPONSE_BIT);
            }
        }
        break;

    case WEBSOCKET_EVENT_ERROR:
        ESP_LOGE(TAG, "WS error");
        break;

    default:
        break;
    }
}

static void ws_init(void)
{
    ws_evt_grp = xEventGroupCreate();
    configASSERT(ws_evt_grp);

    esp_websocket_client_config_t ws_cfg = {
        .uri                  = WS_URL,
        .reconnect_timeout_ms = WS_RECONNECT_TIMEOUT_MS,
        .network_timeout_ms   = WS_NETWORK_TIMEOUT_MS,
    };

    ws_client = esp_websocket_client_init(&ws_cfg);
    esp_websocket_register_events(ws_client, WEBSOCKET_EVENT_ANY,
                                  ws_event_handler, NULL);
    esp_websocket_client_start(ws_client);

    ESP_LOGI(TAG, "Đang kết nối WebSocket...");
    EventBits_t bits = xEventGroupWaitBits(
        ws_evt_grp, WS_CONNECTED_BIT,
        pdFALSE, pdTRUE,
        pdMS_TO_TICKS(WS_CONNECT_WAIT_MS));

    if (bits & WS_CONNECTED_BIT) {
        ESP_LOGI(TAG, "WebSocket sẵn sàng");
    } else {
        ESP_LOGE(TAG, "Timeout kết nối WebSocket!");
    }
}

// ================= ĐỌC 1 CHUNK =================
// Đọc trực tiếp như bản hoạt động - dùng portMAX_DELAY và retry
static int debug_raw_count = 0;

static int read_chunk(int16_t *chunk, int chunk_size)
{
    int32_t raw;
    size_t bytes_read;

    for (int i = 0; i < chunk_size; i++) {
        esp_err_t ret;
        do {
            ret = i2s_channel_read(rx_handle, &raw, sizeof(raw),
                                   &bytes_read, portMAX_DELAY);
        } while (ret != ESP_OK || bytes_read != sizeof(raw));

        chunk[i] = (int16_t)(raw >> INMP441_SHIFT) * INMP441_GAIN;

        // Debug: in raw value mỗi 5000 sample
        if (++debug_raw_count >= 5000) {
            ESP_LOGI(TAG, "raw=0x%08lX, sample=%d", (unsigned long)raw, chunk[i]);
            debug_raw_count = 0;
        }
    }
    return chunk_size;
}

// ================= PARSE & HIỂN THỊ =================
static void handle_stt_result(void)
{
    ESP_LOGI(TAG, "Response: %s", response_buf);

    char *key = strstr(response_buf, "\"text\"");
    if (!key) { ESP_LOGW(TAG, "Không tìm thấy 'text' trong response"); return; }

    char *p = strchr(key, ':');
    if (!p)   { ESP_LOGW(TAG, "Response sai format (không có ':')"); return; }

    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;

    if (*p != '"') { ESP_LOGW(TAG, "Response sai format (text không phải chuỗi)"); return; }
    p++;

    char *end = strchr(p, '"');
    if (end) *end = '\0';

    json_unescape_inplace(p);
    ESP_LOGI(TAG, ">>> STT: %s", p);
    speak_vietnamese(p);
}

// ================= STREAM AND WAIT =================
static void stream_and_wait(int num_samples)
{
    (void)num_samples; // chỉ dùng để API rõ nghĩa

    EventBits_t bits = xEventGroupGetBits(ws_evt_grp);
    if (!(bits & WS_CONNECTED_BIT)) {
        ESP_LOGW(TAG, "WS chưa kết nối");
        return;
    }

    xEventGroupClearBits(ws_evt_grp, WS_RESPONSE_BIT);
    ESP_LOGI(TAG, "Chờ Gemini phản hồi...");

    bits = xEventGroupWaitBits(
        ws_evt_grp, WS_RESPONSE_BIT,
        pdTRUE, pdTRUE,
        pdMS_TO_TICKS(WS_RESPONSE_WAIT_MS));

    if (!(bits & WS_RESPONSE_BIT)) {
        ESP_LOGW(TAG, "Timeout chờ Gemini (%dms)", WS_RESPONSE_WAIT_MS);
    }
}

// ================= STREAM WITH VAD =================
// Đọc mic liên tục, phát hiện giọng nói qua RMS, gửi thẳng lên WebSocket.
static void stream_with_vad(void)
{
    static int16_t pre_roll_buf[VAD_PRE_ROLL][VAD_CHUNK];
    int   pre_roll_idx = 0;
    int16_t chunk[VAD_CHUNK];
    int32_t raw;
    size_t  bytes_read;

    bool voice_started  = false;
    int  silence_count  = 0;
    int  total_samples  = 0;
    bool ws_sending     = false;   // đã bắt đầu gửi chưa

    ESP_LOGI(TAG, "Chờ giọng nói (streaming)...");

    // Xóa response bit cũ
    xEventGroupClearBits(ws_evt_grp, WS_RESPONSE_BIT);

    while (1) {
        // --- Đọc 1 chunk từ I2S ---
        for (int i = 0; i < VAD_CHUNK; i++) {
            esp_err_t ret;
            do {
                ret = i2s_channel_read(rx_handle, &raw, sizeof(raw),
                                       &bytes_read, portMAX_DELAY);
            } while (ret != ESP_OK || bytes_read != sizeof(raw));
            chunk[i] = (int16_t)(raw >> 14) * 2;
        }

        float rms = calc_rms(chunk, VAD_CHUNK);

        if (!voice_started) {
            // --- Chưa có giọng: lưu pre-roll ---
            memcpy(pre_roll_buf[pre_roll_idx], chunk, VAD_CHUNK * sizeof(int16_t));
            pre_roll_idx = (pre_roll_idx + 1) % VAD_PRE_ROLL;

            if (rms > VAD_THRESHOLD) {
                // Kiểm tra WS còn kết nối không
                EventBits_t bits = xEventGroupGetBits(ws_evt_grp);
                if (!(bits & WS_CONNECTED_BIT)) {
                    ESP_LOGW(TAG, "WS chưa kết nối, bỏ qua");
                    return;
                }

                ESP_LOGI(TAG, "Phát hiện giọng! RMS=%.0f, bắt đầu stream", rms);
                voice_started = true;
                ws_sending    = true;

                // --- Gửi pre-roll trước ---
                for (int k = 0; k < VAD_PRE_ROLL; k++) {
                    int idx = (pre_roll_idx + k) % VAD_PRE_ROLL;
                    int ret = esp_websocket_client_send_bin(
                        ws_client,
                        (char *)pre_roll_buf[idx],
                        VAD_CHUNK * sizeof(int16_t),
                        pdMS_TO_TICKS(1000)
                    );
                    if (ret < 0) {
                        ESP_LOGE(TAG, "Gửi pre-roll thất bại");
                        return;
                    }
                    total_samples += VAD_CHUNK;
                }

                // --- Gửi chunk hiện tại ---
                esp_websocket_client_send_bin(
                    ws_client,
                    (char *)chunk,
                    VAD_CHUNK * sizeof(int16_t),
                    pdMS_TO_TICKS(1000)
                );
                total_samples += VAD_CHUNK;
            }

        } else {
            // --- Đang thu giọng: gửi chunk ngay ---
            total_samples += VAD_CHUNK;

            if (ws_sending) {
                int ret = esp_websocket_client_send_bin(
                    ws_client,
                    (char *)chunk,
                    VAD_CHUNK * sizeof(int16_t),
                    pdMS_TO_TICKS(100)
                );
                if (ret < 0) {
                    ESP_LOGE(TAG, "Gửi chunk thất bại, hủy");
                    return;
                }
            }

            // --- Kiểm tra im lặng ---
            if (rms < VAD_THRESHOLD) {
                if (++silence_count >= VAD_SILENCE_CHUNKS) {
                    ESP_LOGI(TAG, "Im lặng %.1fs, kết thúc stream",
                             VAD_SILENCE_MS / 1000.0f);
                    break;
                }
            } else {
                silence_count = 0;
            }

            // --- Giới hạn thời gian tối đa ---
            if (total_samples >= MAX_SAMPLES) {
                ESP_LOGW(TAG, "Đạt %ds, dừng stream", MAX_RECORD_SEC);
                break;
            }
        }
    }

    ESP_LOGI(TAG, "Stream xong: %d samples (%.1fs)",
             total_samples, (float)total_samples / SAMPLE_RATE);

    if (!ws_sending || total_samples < SAMPLE_RATE / 2) {
        ESP_LOGW(TAG, "Clip quá ngắn, bỏ qua");
        return;
    }

    // --- Gửi END sentinel ---
    esp_websocket_client_send_text(ws_client, "END", 3, pdMS_TO_TICKS(300));
    ESP_LOGI(TAG, "Đã gửi END, chờ STT response...");

    // --- Chờ response ---
    EventBits_t bits = xEventGroupWaitBits(
        ws_evt_grp, WS_RESPONSE_BIT,
        pdTRUE, pdTRUE,
        pdMS_TO_TICKS(10000)
    );

    if (bits & WS_RESPONSE_BIT) {
        handle_stt_result();
    } else {
        speak_vietnamese("Xin lỗi, tôi không nghe rõ. Bạn có thể nói lại được không?");
        ESP_LOGW(TAG, "Timeout chờ STT response (10s)");
    }
}

// ================= MAIN TASK =================
void mic_task(void *pvParameters)
{
    ESP_LOGI(TAG, "mic_task start, free heap: %lu bytes",
             (unsigned long)esp_get_free_heap_size());

    if (i2s_mic_init() != ESP_OK) {
        ESP_LOGE(TAG, "I2S init thất bại, thoát task");
        vTaskDelete(NULL);
        return;
    }

    // Đợi I2S ổn định
    vTaskDelay(pdMS_TO_TICKS(500));

    ai_mode_t mode = ai_cloud_get_mode();
    if (mode == MODE_GEMINI_DIRECT) {
        // GEMINI_DIRECT không dùng WebSocket → không init
        ESP_LOGI(TAG, "Mode: GEMINI_DIRECT (bỏ qua WebSocket init)");
    } else {
        ESP_LOGI(TAG, "Mode: HYBRID (init WebSocket)");
        ws_init();
    }

    while (1) {
        mode = ai_cloud_get_mode();

        if (mode == MODE_HYBRID) {
            stream_with_vad();
        } else {
            // GEMINI_DIRECT: không dùng trong bài này, giữ lại để tương thích
            ESP_LOGW(TAG, "Mode GEMINI_DIRECT không được hỗ trợ trong file này");
            vTaskDelay(pdMS_TO_TICKS(1000));
        }

        // Khoảng nghỉ ngắn giữa các vòng để tránh busy-loop
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}