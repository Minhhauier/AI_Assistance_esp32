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
#define WS_URL "ws://10.51.201.28:8000/ws/transcribe"

#define SAMPLE_RATE 16000
#define VAD_CHUNK 1024
#define VAD_THRESHOLD 500
#define VAD_SILENCE_MS 700
#define VAD_SILENCE_CHUNKS (VAD_SILENCE_MS * SAMPLE_RATE / 1000 / VAD_CHUNK)
#define VAD_PRE_ROLL 20
#define MAX_RECORD_SEC 5
#define MAX_SAMPLES (SAMPLE_RATE * MAX_RECORD_SEC)

#define SEND_CHUNK 1024 * 8
#define RESP_BUF_SIZE 2048

// Event bits
#define WS_CONNECTED_BIT BIT0
#define WS_RESPONSE_BIT BIT1

static const char *TAG = "mic_stt";

// ================= GLOBALS =================
static i2s_chan_handle_t rx_handle = NULL;
static esp_websocket_client_handle_t ws_client = NULL;
static EventGroupHandle_t ws_evt_grp = NULL;
static int16_t *audio_buf = NULL;
static char response_buf[RESP_BUF_SIZE];
static void stream_and_wait(int num_samples);

// ================= I2S INIT =================
static void i2s_mic_init(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(
        I2S_NUM_1, I2S_ROLE_MASTER);
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, NULL, &rx_handle));

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
        .slot_cfg = I2S_STD_MSB_SLOT_DEFAULT_CONFIG(
            I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = GPIO_NUM_33,
            .ws = GPIO_NUM_25,
            .dout = I2S_GPIO_UNUSED,
            .din = GPIO_NUM_32,
            .invert_flags = {false, false, false},
        },
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx_handle, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(rx_handle));
    ESP_LOGI(TAG, "I2S init done");
}
static void handle_stt_result(void);
// ================= WEBSOCKET =================
static void ws_event_handler(void *arg,
                             esp_event_base_t base,
                             int32_t event_id,
                             void *event_data)
{
    static bool rate_switched = false;

    esp_websocket_event_data_t *data =
        (esp_websocket_event_data_t *)event_data;

    switch (event_id)
    {
    case WEBSOCKET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "WS connected");
        xEventGroupSetBits(ws_evt_grp, WS_CONNECTED_BIT);
        break;

    case WEBSOCKET_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "WS disconnected, reconnecting...");
        xEventGroupClearBits(ws_evt_grp, WS_CONNECTED_BIT);
        break;

    case WEBSOCKET_EVENT_DATA:
        // Cũ: xử lý text frame đơn giản và phát PCM trực tiếp.
        // if (data->op_code == 0x02)
        // {
        //     // Binary frame = audio PCM từ Gemini → phát loa ngay
        //     speaker_play_pcm((int16_t *)data->data_ptr,
        //                      data->data_len / sizeof(int16_t));
        // }
        // else if (data->op_code == 0x01)
        // {
        //     // Text frame = control message
        //     if (strstr(data->data_ptr, "turn_complete"))
        //     {
        //         ESP_LOGI(TAG, "Gemini nói xong");
        //         // Có thể bật lại mic ở đây nếu muốn half-duplex
        //     }
        // }

        // Mới: Binary = PCM stream cho speaker, Text = control message.
        if (data->op_code == 0x02)
        {
            // Lần đầu nhận audio -> switch sang 24kHz cho Gemini stream.
            if (!rate_switched)
            {
                speaker_start_gemini_stream();
                rate_switched = true;
            }

            // Binary = audio PCM từ Gemini
            // Đẩy vào ring buffer để task phát loa xử lý
            speaker_feed_pcm((const uint8_t *)data->data_ptr, data->data_len);
        }
        else if (data->op_code == 0x01 && data->data_len > 0)
        {
            // Text = control message
            int copy = data->data_len < RESP_BUF_SIZE - 1
                           ? data->data_len
                           : RESP_BUF_SIZE - 1;
            memcpy(response_buf, data->data_ptr, copy);
            response_buf[copy] = '\0';

            if (strstr(response_buf, "turn_complete"))
            {
                bool no_model_audio =
                    strstr(response_buf, "\"no_model_audio\":true") != NULL ||
                    strstr(response_buf, "\"no_model_audio\": true") != NULL;

                ESP_LOGI(TAG, "Gemini nói xong → có thể bật mic lại");
                rate_switched = false;
                speaker_stop_gemini_stream(); // restore 16kHz

                if (no_model_audio)
                {
                    ESP_LOGW(TAG, "Server: không có audio Gemini trong 3s → TTS local");
                    speak_vietnamese(
                        "Xin lỗi, mình không nghe rõ. Bạn nói lại giúp mình nhé.");
                }

                xEventGroupSetBits(ws_evt_grp, WS_RESPONSE_BIT);
            }
        }

        // Chỉ xử lý text frame (op_code 0x01)
        // if (data->op_code == 0x01 && data->data_len > 0) {
        //     int copy = data->data_len < RESP_BUF_SIZE - 1
        //                ? data->data_len : RESP_BUF_SIZE - 1;
        //     memcpy(response_buf, data->data_ptr, copy);
        //     response_buf[copy] = '\0';
        //     xEventGroupSetBits(ws_evt_grp, WS_RESPONSE_BIT);
        // }
        // break;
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

    esp_websocket_client_config_t ws_cfg = {
        .uri = WS_URL,
        .reconnect_timeout_ms = 3000,
        .network_timeout_ms = 10000,
    };

    ws_client = esp_websocket_client_init(&ws_cfg);
    esp_websocket_register_events(ws_client, WEBSOCKET_EVENT_ANY,
                                  ws_event_handler, NULL);
    esp_websocket_client_start(ws_client);

    ESP_LOGI(TAG, "Đang kết nối WebSocket...");
    EventBits_t bits = xEventGroupWaitBits(
        ws_evt_grp, WS_CONNECTED_BIT,
        pdFALSE, pdTRUE,
        pdMS_TO_TICKS(10000));

    if (bits & WS_CONNECTED_BIT)
    {
        ESP_LOGI(TAG, "WebSocket sẵn sàng");
    }
    else
    {
        ESP_LOGE(TAG, "Timeout kết nối WebSocket!");
    }
}

// ================= RMS =================
static float calc_rms(int16_t *buf, int len)
{
    float sum = 0;
    for (int i = 0; i < len; i++)
        sum += (float)buf[i] * buf[i];
    return sqrtf(sum / len);
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static int utf8_encode(uint32_t cp, char *out)
{
    if (cp <= 0x7F)
    {
        out[0] = (char)cp;
        return 1;
    }
    if (cp <= 0x7FF)
    {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp <= 0xFFFF)
    {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = '?';
    return 1;
}

// Decode JSON string escape sequences in-place: \n, \", \\ and \uXXXX.
static void json_unescape_inplace(char *s)
{
    char *src = s;
    char *dst = s;

    while (*src)
    {
        if (*src != '\\')
        {
            *dst++ = *src++;
            continue;
        }

        src++;
        if (*src == '\0')
        {
            break;
        }

        switch (*src)
        {
        case '"':
            *dst++ = '"';
            src++;
            break;
        case '\\':
            *dst++ = '\\';
            src++;
            break;
        case '/':
            *dst++ = '/';
            src++;
            break;
        case 'b':
            *dst++ = '\b';
            src++;
            break;
        case 'f':
            *dst++ = '\f';
            src++;
            break;
        case 'n':
            *dst++ = '\n';
            src++;
            break;
        case 'r':
            *dst++ = '\r';
            src++;
            break;
        case 't':
            *dst++ = '\t';
            src++;
            break;
        case 'u':
        {
            if (src[1] && src[2] && src[3] && src[4])
            {
                int h1 = hex_val(src[1]);
                int h2 = hex_val(src[2]);
                int h3 = hex_val(src[3]);
                int h4 = hex_val(src[4]);
                if (h1 >= 0 && h2 >= 0 && h3 >= 0 && h4 >= 0)
                {
                    uint32_t cp = (uint32_t)((h1 << 12) | (h2 << 8) | (h3 << 4) | h4);
                    char utf8[4] = {0};
                    int n = utf8_encode(cp, utf8);
                    for (int i = 0; i < n; i++)
                    {
                        *dst++ = utf8[i];
                    }
                    src += 5;
                    break;
                }
            }
            *dst++ = '?';
            src++;
            break;
        }
        default:
            *dst++ = *src++;
            break;
        }
    }

    *dst = '\0';
}

// ================= VAD RECORD =================
static int record_with_vad(void)
{
    static int16_t pre_roll_buf[VAD_PRE_ROLL][VAD_CHUNK];
    int pre_roll_idx = 0;
    int16_t chunk[VAD_CHUNK];
    int32_t raw;
    size_t bytes_read;

    bool voice_started = false;
    int silence_count = 0;
    int total_samples = 0;

    ESP_LOGI(TAG, "Chờ giọng nói...");

    while (1)
    {
        // Đọc 1 chunk
        for (int i = 0; i < VAD_CHUNK; i++)
        {
            esp_err_t ret;
            do
            {
                ret = i2s_channel_read(rx_handle, &raw, sizeof(raw),
                                       &bytes_read, portMAX_DELAY);
            } while (ret != ESP_OK || bytes_read != sizeof(raw));
            int16_t sample = (int16_t)(raw >> 14);
            chunk[i] = sample * 2;
        }

        float rms = calc_rms(chunk, VAD_CHUNK);

        if (!voice_started)
        {
            memcpy(pre_roll_buf[pre_roll_idx], chunk,
                   VAD_CHUNK * sizeof(int16_t));
            pre_roll_idx = (pre_roll_idx + 1) % VAD_PRE_ROLL;

            if (rms > VAD_THRESHOLD)
            {
                ESP_LOGI(TAG, "Phát hiện giọng! RMS=%.0f", rms);
                voice_started = true;

                // Nạp pre-roll vào buffer chính
                for (int k = 0; k < VAD_PRE_ROLL; k++)
                {
                    int idx = (pre_roll_idx + k) % VAD_PRE_ROLL;
                    if (total_samples + VAD_CHUNK <= MAX_SAMPLES)
                    {
                        memcpy(audio_buf + total_samples,
                               pre_roll_buf[idx],
                               VAD_CHUNK * sizeof(int16_t));
                        total_samples += VAD_CHUNK;
                    }
                }
            }
        }
        else
        {
            if (total_samples + VAD_CHUNK <= MAX_SAMPLES)
            {
                memcpy(audio_buf + total_samples, chunk,
                       VAD_CHUNK * sizeof(int16_t));
                total_samples += VAD_CHUNK;
            }
            else
            {
                ESP_LOGW(TAG, "Đạt giới hạn %ds ghi âm, dừng.", MAX_RECORD_SEC);
                break;
            }

            if (rms < VAD_THRESHOLD)
            {
                if (++silence_count >= VAD_SILENCE_CHUNKS)
                {
                    ESP_LOGI(TAG, "Im lặng %.1fs, kết thúc.",
                             VAD_SILENCE_MS / 1000.0f);
                    break;
                }
            }
            else
            {
                silence_count = 0;
            }
        }
    }

    ESP_LOGI(TAG, "Ghi xong: %d samples (%.1fs)",
             total_samples, (float)total_samples / SAMPLE_RATE);
    return total_samples;
}

// test stream
static void stream_with_vad(void)
{
    static int16_t pre_roll_buf[VAD_PRE_ROLL][VAD_CHUNK];
    int pre_roll_idx = 0;
    int16_t chunk[VAD_CHUNK];
    int32_t raw;
    size_t bytes_read;

    bool voice_started = false;
    int silence_count = 0;
    int total_samples = 0;
    bool ws_sending = false; // đã bắt đầu gửi chưa

    ESP_LOGI(TAG, "Chờ giọng nói (streaming)...");

    // Xóa response bit cũ
    xEventGroupClearBits(ws_evt_grp, WS_RESPONSE_BIT);

    while (1)
    {
        // --- Đọc 1 chunk từ I2S ---
        for (int i = 0; i < VAD_CHUNK; i++)
        {
            esp_err_t ret;
            do
            {
                ret = i2s_channel_read(rx_handle, &raw, sizeof(raw),
                                       &bytes_read, portMAX_DELAY);
            } while (ret != ESP_OK || bytes_read != sizeof(raw));
            chunk[i] = (int16_t)(raw >> 14) * 2;
        }

        float rms = calc_rms(chunk, VAD_CHUNK);

        if (!voice_started)
        {
            // --- Chưa có giọng: lưu pre-roll ---
            memcpy(pre_roll_buf[pre_roll_idx], chunk, VAD_CHUNK * sizeof(int16_t));
            pre_roll_idx = (pre_roll_idx + 1) % VAD_PRE_ROLL;

            if (rms > VAD_THRESHOLD)
            {
                // Kiểm tra WS còn kết nối không
                EventBits_t bits = xEventGroupGetBits(ws_evt_grp);
                if (!(bits & WS_CONNECTED_BIT))
                {
                    ESP_LOGW(TAG, "WS chưa kết nối, bỏ qua");
                    return;
                }

                ESP_LOGI(TAG, "Phát hiện giọng! RMS=%.0f, bắt đầu stream", rms);
                voice_started = true;
                ws_sending = true;

                // --- Gửi pre-roll trước ---
                for (int k = 0; k < VAD_PRE_ROLL; k++)
                {
                    int idx = (pre_roll_idx + k) % VAD_PRE_ROLL;
                    int ret = esp_websocket_client_send_bin(
                        ws_client,
                        (char *)pre_roll_buf[idx],
                        VAD_CHUNK * sizeof(int16_t),
                        pdMS_TO_TICKS(1000));
                    if (ret < 0)
                    {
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
                    pdMS_TO_TICKS(1000));
                total_samples += VAD_CHUNK;
            }
        }
        else
        {
            // --- Đang thu giọng: gửi chunk ngay ---
            total_samples += VAD_CHUNK;

            if (ws_sending)
            {
                int ret = esp_websocket_client_send_bin(
                    ws_client,
                    (char *)chunk,
                    VAD_CHUNK * sizeof(int16_t),
                    pdMS_TO_TICKS(1000));
                if (ret < 0)
                {
                    ESP_LOGE(TAG, "Gửi chunk thất bại, hủy");
                    return;
                }
            }

            // --- Kiểm tra im lặng ---
            if (rms < VAD_THRESHOLD)
            {
                if (++silence_count >= VAD_SILENCE_CHUNKS)
                {
                    ESP_LOGI(TAG, "Im lặng %.1fs, kết thúc stream",
                             VAD_SILENCE_MS / 1000.0f);
                    break;
                }
            }
            else
            {
                silence_count = 0;
            }

            // --- Giới hạn thời gian tối đa ---
            if (total_samples >= MAX_SAMPLES)
            {
                ESP_LOGW(TAG, "Đạt %ds, dừng stream", MAX_RECORD_SEC);
                break;
            }
        }
    }

    ESP_LOGI(TAG, "Stream xong: %d samples (%.1fs)",
             total_samples, (float)total_samples / SAMPLE_RATE);

    if (!ws_sending || total_samples < SAMPLE_RATE / 2)
    {
        ESP_LOGW(TAG, "Clip quá ngắn, bỏ qua");
        return;
    }

    // Cũ: stream_with_vad tự gửi END và chờ WS_RESPONSE_BIT tại đây.
    // esp_websocket_client_send_text(ws_client, "END", 3, pdMS_TO_TICKS(1000));
    // ESP_LOGI(TAG, "Đã gửi END, chờ STT response...");
    // EventBits_t bits = xEventGroupWaitBits(
    //     ws_evt_grp, WS_RESPONSE_BIT,
    //     pdTRUE, pdTRUE,
    //     pdMS_TO_TICKS(30000));
    // if (bits & WS_RESPONSE_BIT)
    // {
    //     handle_stt_result();
    // }
    // else
    // {
    //     ESP_LOGW(TAG, "Timeout chờ STT response (30s)");
    // }

    // Mới: chỉ gửi END và chờ turn_complete.
    stream_and_wait(total_samples);
}

// ================= PARSE & HIỂN THỊ =================
static void handle_stt_result(void)
{
    ESP_LOGI(TAG, "Response: %s", response_buf);

    char *key = strstr(response_buf, "\"text\"");
    if (!key)
    {
        ESP_LOGW(TAG, "Không tìm thấy text trong response");
        return;
    }

    char *p = strchr(key, ':');
    if (!p)
    {
        ESP_LOGW(TAG, "Response sai format (không có ':')");
        return;
    }

    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
    {
        p++;
    }

    if (*p != '"')
    {
        ESP_LOGW(TAG, "Response sai format (text không phải chuỗi)");
        return;
    }

    p++;
    char *end = strchr(p, '"');
    if (end)
        *end = '\0';

    json_unescape_inplace(p);

    ESP_LOGI(TAG, ">>> STT: %s", p);
    speak_vietnamese(p);
    // if(unknown_question){
    //     learning_new_response(p);
    // }
    // else {
    //     response(p);
    // }
    // TODO: Hiển thị LCD, gửi MQTT, xử lý lệnh...
    // lcd_print_line(0, "Nghe duoc:");
    // lcd_print_line(1, p);
}

// ================= HANDLE GEMINI RESPONSE =================
static void handle_gemini_response(const int16_t *audio_data, int num_samples)
{
    ai_cloud_response_t resp = {0};

    esp_err_t err = ai_cloud_send_audio(audio_data, num_samples, SAMPLE_RATE, &resp);

    if (err == ESP_OK && resp.success && resp.text)
    {
        ESP_LOGI(TAG, ">>> Gemini: %s", resp.text);
        response(resp.text);
        ai_cloud_response_free(&resp);
    }
    else
    {
        ESP_LOGW(TAG, "Gemini request failed: %s", esp_err_to_name(err));
    }
}

// ================= SEND QUA WEBSOCKET =================
// Cũ: gửi toàn bộ audio + END + parse STT text.
// static void send_via_ws(int num_samples)
// {
//     EventBits_t bits = xEventGroupGetBits(ws_evt_grp);
//     if (!(bits & WS_CONNECTED_BIT))
//     {
//         ESP_LOGW(TAG, "WS chưa kết nối, bỏ qua");
//         return;
//     }
//
//     xEventGroupClearBits(ws_evt_grp, WS_RESPONSE_BIT);
//
//     uint8_t *ptr = (uint8_t *)audio_buf;
//     int remaining = num_samples * sizeof(int16_t);
//     int chunk_no = 0;
//
//     while (remaining > 0)
//     {
//         int to_send = remaining > SEND_CHUNK ? SEND_CHUNK : remaining;
//
//         int ret = esp_websocket_client_send_bin(
//             ws_client, (char *)ptr, to_send, pdMS_TO_TICKS(5000));
//
//         if (ret < 0)
//         {
//             ESP_LOGE(TAG, "Gửi chunk %d thất bại", chunk_no);
//             return;
//         }
//
//         ptr += to_send;
//         remaining -= to_send;
//         chunk_no++;
//     }
//
//     ESP_LOGI(TAG, "Đã gửi %d chunks, gửi END...", chunk_no);
//     esp_websocket_client_send_text(
//         ws_client, "END", 3, pdMS_TO_TICKS(1000));
//
//     ESP_LOGI(TAG, "Chờ kết quả STT...");
//     bits = xEventGroupWaitBits(
//         ws_evt_grp, WS_RESPONSE_BIT,
//         pdTRUE, pdTRUE,
//         pdMS_TO_TICKS(30000));
//
//     if (bits & WS_RESPONSE_BIT)
//     {
//         handle_stt_result();
//     }
//     else
//     {
//         ESP_LOGW(TAG, "Timeout chờ STT response (30s)");
//     }
// }
static void stream_and_wait(int num_samples)
{
    // Kiểm tra kết nối
    EventBits_t bits = xEventGroupGetBits(ws_evt_grp);
    if (!(bits & WS_CONNECTED_BIT))
    {
        ESP_LOGW(TAG, "WS chưa kết nối");
        return;
    }

    // num_samples hiện chỉ dùng để giữ API rõ nghĩa với luồng ghi âm hiện tại.
    (void)num_samples;

    // Server tự kết thúc câu theo khoảng lặng (silence) sau chunk cuối — không cần END.
    // (Vẫn có thể gửi END từ firmware cũ; server vẫn chấp nhận.)
    xEventGroupClearBits(ws_evt_grp, WS_RESPONSE_BIT);
    ESP_LOGI(TAG, "Chờ Gemini (kết thúc câu tự động trên server)...");

    // Chờ turn_complete (Gemini nói xong hoặc fallback no_model_audio)
    bits = xEventGroupWaitBits(
        ws_evt_grp, WS_RESPONSE_BIT,
        pdTRUE, pdTRUE,
        pdMS_TO_TICKS(30000));

    if (!(bits & WS_RESPONSE_BIT))
    {
        ESP_LOGW(TAG, "Timeout chờ Gemini");
    }
}

// ================= MAIN TASK =================
void mic_task(void *pvParameters)
{
    // Cấp phát buffer từ SRAM thường
    audio_buf = (int16_t *)malloc(MAX_SAMPLES * sizeof(int16_t));
    if (!audio_buf)
    {
        ESP_LOGE(TAG, "Buffer alloc thất bại!");
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "Audio buffer: %d KB (5s @ 16kHz)",
             (int)(MAX_SAMPLES * sizeof(int16_t) / 1024));
    ESP_LOGI(TAG, "Max record time: %ds", MAX_RECORD_SEC);

    i2s_mic_init();
    vTaskDelay(pdMS_TO_TICKS(1000)); // Đợi I2S ổn định

    ai_mode_t mode = ai_cloud_get_mode();
    if (mode == MODE_GEMINI_DIRECT)
    {
        ESP_LOGI(TAG, "Mode: GEMINI_DIRECT (skip WebSocket init)");
    }
    else
    {
        ESP_LOGI(TAG, "Mode: HYBRID (init WebSocket)");
        ws_init();
    }

    while (1)
    {
        mode = ai_cloud_get_mode();

        // Cũ: luôn record_with_vad trước, rồi mới quyết định stream/gửi.
        // int samples = record_with_vad();
        // if (samples > SAMPLE_RATE / 2) {
        //     if (mode == MODE_GEMINI_DIRECT) {
        //         handle_gemini_response(audio_buf, samples);
        //     } else {
        //         stream_with_vad();
        //     }
        // }

        // Mới: HYBRID stream ngay từ chunk đầu; DIRECT mới dùng record trước.
        if (mode == MODE_GEMINI_DIRECT)
        {
            int samples = record_with_vad();
            if (samples > SAMPLE_RATE / 2)
            {
                ESP_LOGI(TAG, "Sending to Gemini: %d samples...", samples);
                handle_gemini_response(audio_buf, samples);
            }
            else
            {
                ESP_LOGW(TAG, "Clip quá ngắn (%.2fs), bỏ qua.",
                         (float)samples / SAMPLE_RATE);
            }
        }
        else
        {
            stream_with_vad();
        }

        vTaskDelay(pdMS_TO_TICKS(80));
    }
}
