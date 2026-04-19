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

// ================= CONFIG =================
#define WS_URL                  "ws://10.51.201.193:8000/ws/transcribe"

#define SAMPLE_RATE             16000

// --- VAD ---
// INMP441: 24-bit data trong 32-bit frame, MSB-justified → shift 8 bit.
// RMS trên int16_t range [-32768, 32767].
// Ngưỡng 800 ≈ ~2.4% full-scale, phù hợp môi trường bình thường.
// Tăng nếu nhiều noise, giảm nếu mic yếu.
#define VAD_CHUNK               512                 // samples mỗi lần đọc (nhỏ hơn → phản hồi nhanh hơn)
#define VAD_THRESHOLD           800                 // RMS ngưỡng giọng nói
#define VAD_SILENCE_MS          700                 // im lặng bao lâu thì cắt (ms)
#define VAD_SILENCE_CHUNKS      (VAD_SILENCE_MS * SAMPLE_RATE / 1000 / VAD_CHUNK)
#define VAD_PRE_ROLL            20                  // số chunk lưu trước khi phát hiện giọng
#define MAX_RECORD_SEC          5
#define MAX_SAMPLES             (SAMPLE_RATE * MAX_RECORD_SEC)

// INMP441: 24-bit data, left-justified trong 32-bit slot
// Cách đọc đúng: shift phải 8 bit để lấy 24 bit cao, rồi cast int16_t lấy 16 bit cao
#define INMP441_SHIFT           8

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
static esp_err_t i2s_mic_init(void)
{
    rx_handle = speaker_get_rx_channel();
    if (rx_handle == NULL) {
        ESP_LOGE(TAG, "Shared I2S RX channel chưa sẵn sàng");
        return ESP_FAIL;
    }

    // Đảm bảo channel đang ở trạng thái enable.
    // speaker_get_rx_channel() nên trả về channel đã enable.
    // Nếu speaker.c chưa enable RX, bỏ comment dòng dưới:
    // i2s_channel_enable(rx_handle);

    ESP_LOGI(TAG, "I2S mic dùng RX channel shared (INMP441, shift=%d)", INMP441_SHIFT);
    return ESP_OK;
}

// ================= RMS =================
static float calc_rms(const int16_t *buf, int len)
{
    if (len == 0) return 0.0f;
    float sum = 0.0f;
    for (int i = 0; i < len; i++) {
        float s = (float)buf[i];
        sum += s * s;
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
            // Text frame = control message
            int copy = (data->data_len < RESP_BUF_SIZE - 1)
                       ? data->data_len : RESP_BUF_SIZE - 1;
            memcpy(response_buf, data->data_ptr, copy);
            response_buf[copy] = '\0';

            if (strstr(response_buf, "turn_complete")) {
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

// ================= ĐỌC 1 SAMPLE TỪ INMP441 =================
// INMP441 xuất 24-bit âm thanh, left-justified trong 32-bit I2S frame.
// Dữ liệu nằm ở bit [31:8] → shift phải 8 để ra int24 → cast int16_t lấy 16 MSB.
static inline bool read_one_sample(int16_t *out)
{
    int32_t raw = 0;
    size_t  bytes_read = 0;

    esp_err_t ret = i2s_channel_read(rx_handle, &raw, sizeof(raw),
                                     &bytes_read, pdMS_TO_TICKS(100));
    if (ret != ESP_OK || bytes_read != sizeof(raw)) {
        *out = 0;
        return false;
    }

    // INMP441: 24-bit MSB-justified → shift 8 lấy int24, rồi lấy 16 MSB
    *out = (int16_t)(raw >> INMP441_SHIFT);
    return true;
}

// ================= ĐỌC 1 CHUNK =================
// Trả về số sample thực sự đọc được (thường == chunk_size).
static int read_chunk(int16_t *chunk, int chunk_size)
{
    int count = 0;
    for (int i = 0; i < chunk_size; i++) {
        int16_t s;
        if (read_one_sample(&s)) {
            chunk[count++] = s;
        } else {
            chunk[count++] = 0; // giữ đúng kích thước chunk
        }
    }
    return count;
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
    // Pre-roll buffer: lưu các chunk trước khi phát hiện giọng
    static int16_t pre_roll_buf[VAD_PRE_ROLL][VAD_CHUNK];
    int     pre_roll_idx  = 0;
    int16_t chunk[VAD_CHUNK];

    bool voice_started = false;
    int  silence_count = 0;
    int  total_samples = 0;
    bool ws_sending    = false;

    xEventGroupClearBits(ws_evt_grp, WS_RESPONSE_BIT);
    ESP_LOGI(TAG, "Chờ giọng nói (streaming, INMP441)...");

    while (1) {
        // --- Đọc 1 chunk ---
        read_chunk(chunk, VAD_CHUNK);

        float rms = calc_rms(chunk, VAD_CHUNK);

        // Debug: bỏ comment dòng dưới nếu cần kiểm tra RMS thực tế
        // ESP_LOGI(TAG, "RMS=%.1f", rms);

        if (!voice_started) {
            // Lưu vào vòng pre-roll
            memcpy(pre_roll_buf[pre_roll_idx], chunk, VAD_CHUNK * sizeof(int16_t));
            pre_roll_idx = (pre_roll_idx + 1) % VAD_PRE_ROLL;

            if (rms > VAD_THRESHOLD) {
                // Kiểm tra WS còn kết nối không
                EventBits_t bits = xEventGroupGetBits(ws_evt_grp);
                if (!(bits & WS_CONNECTED_BIT)) {
                    ESP_LOGW(TAG, "WS mất kết nối, bỏ qua");
                    return;
                }

                ESP_LOGI(TAG, "Phát hiện giọng! RMS=%.0f, bắt đầu stream", rms);
                voice_started = true;
                ws_sending    = true;

                // Gửi pre-roll
                for (int k = 0; k < VAD_PRE_ROLL; k++) {
                    int idx = (pre_roll_idx + k) % VAD_PRE_ROLL;
                    int ret = esp_websocket_client_send_bin(
                        ws_client,
                        (char *)pre_roll_buf[idx],
                        VAD_CHUNK * sizeof(int16_t),
                        pdMS_TO_TICKS(1000));
                    if (ret < 0) {
                        ESP_LOGE(TAG, "Gửi pre-roll thất bại (chunk %d)", k);
                        return;
                    }
                    total_samples += VAD_CHUNK;
                }

                // Gửi chunk hiện tại
                esp_websocket_client_send_bin(
                    ws_client,
                    (char *)chunk,
                    VAD_CHUNK * sizeof(int16_t),
                    pdMS_TO_TICKS(1000));
                total_samples += VAD_CHUNK;
            }
        }
        else {
            // Đang thu giọng → gửi ngay
            total_samples += VAD_CHUNK;

            if (ws_sending) {
                int ret = esp_websocket_client_send_bin(
                    ws_client,
                    (char *)chunk,
                    VAD_CHUNK * sizeof(int16_t),
                    pdMS_TO_TICKS(1000));
                if (ret < 0) {
                    ESP_LOGE(TAG, "Gửi chunk thất bại, hủy stream");
                    return;
                }
            }

            // Kiểm tra im lặng
            if (rms < VAD_THRESHOLD) {
                if (++silence_count >= VAD_SILENCE_CHUNKS) {
                    ESP_LOGI(TAG, "Im lặng %.1fs, kết thúc stream",
                             VAD_SILENCE_MS / 1000.0f);
                    break;
                }
            } else {
                silence_count = 0;
            }

            // Giới hạn thời gian tối đa
            if (total_samples >= MAX_SAMPLES) {
                ESP_LOGW(TAG, "Đạt giới hạn %ds, dừng stream", MAX_RECORD_SEC);
                break;
            }
        }
    }

    ESP_LOGI(TAG, "Stream xong: %d samples (%.1fs)",
             total_samples, (float)total_samples / SAMPLE_RATE);

    // Clip quá ngắn (<0.5s) → bỏ qua
    if (!ws_sending || total_samples < SAMPLE_RATE / 2) {
        ESP_LOGW(TAG, "Clip quá ngắn, bỏ qua");
        return;
    }

    stream_and_wait(total_samples);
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