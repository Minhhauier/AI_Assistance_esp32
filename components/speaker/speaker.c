#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/event_groups.h>
#include <freertos/ringbuf.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_http_client.h>
#include <driver/i2s_std.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <esp_private/esp_clk.h>
#include <hal/brownout_hal.h>
#include <nvs_flash.h>


#include "minimp3.h"
#include "speaker.h"
#include "config_parameter.h"
#include "cache_manager.h"
#include "save_to_nvs.h"


static const char *TAG = "speaker";

static i2s_chan_handle_t tx_channel = NULL;
static i2s_chan_handle_t rx_channel = NULL;
static mp3dec_t s_mp3_decoder;

// Cũ: chưa có ring buffer để phát PCM streaming từ WebSocket event.
// Mới: ring buffer nhận audio PCM và task chuyên ghi I2S.
// Cũ: 3 giây @ 16kHz mono 16-bit.
// #define SPEAKER_RING_BUF_SIZE (16000 * 2 * 3)
// Mới: 8 giây @ 24kHz mono 16-bit để đỡ tràn khi WS dồn burst.
#define SPEAKER_RING_BUF_SIZE (24000 * 2 * 8)
static RingbufHandle_t spk_ring_buf = NULL;
static TaskHandle_t spk_stream_task_handle = NULL;

static void speaker_stream_task(void *arg);
static void i2s_set_sample_rate(uint32_t rate);

//buffer download mp3 data
static uint8_t *mp3_data = NULL;
static size_t mp3_len = 0;
static size_t mp3_cap = 0;
static bool   tts_cache_enabled = true;
//extern variable 
bool unknown_question = false;
//variables for learning new response
bool agreed_to_learn = false;
unsigned int question_index = 0;
char key[32] = "";
char question_buffer[256] = "";
char buffer[256] = "";
//handle variables
nvs_handle_t my_speaker_nvs_handle;
// ================= KEYWORD LISTS =================

static const char *const greet_kw[] = {
    "chào", "xin chao", "hello", "hi"
};
static const char *const bye_kw[] = {
    "tạm biệt", "tam biet", "hẹn gặp", "hen gap", "bye", "bai bai", "biệt"
};
static const char *const name_kw[] = {
    "tên là gì", "ten la gi", "bạn tên gì", "ban ten gi", "cậu tên gì", "tên gì", "tên là rì"
};
static const char *const weather_kw[] = {
    "thời tiết", "thoi tiet", "trời hôm nay", "troi hom nay", "tiết hôm nay"
};
static const char *const health_kw[] = {
    "khỏe không", "khoe khong", "ổn không", "on khong", "ban khoe khong"
};
static const char *const agree_kw[] = {
    "đồng ý", "dong y", "đồng ý nhé", "dong y nhe", "đồng ý nha", "dong y nha", "đồng ý đi", "dong y di","ok","được","duoc"
};
// I2S protocol
void i2s_init(void){
    if (tx_channel != NULL && rx_channel != NULL) {
        ESP_LOGI(TAG, "I2S shared channels already initialized");
        return;
    }

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_PORT, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    chan_cfg.dma_desc_num = I2S_DMA_DESC_NUM;
    chan_cfg.dma_frame_num = I2S_DMA_FRAME_NUM;
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &tx_channel, &rx_channel));

    i2s_std_config_t tx_std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = I2S_BCLK_PIN,
            .ws   = I2S_LRC_PIN,
            .dout = I2S_DOUT_PIN,
            .din  = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv   = false,
            },
        },
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx_channel, &tx_std_cfg));

    i2s_std_config_t rx_std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
        .slot_cfg = {
            .data_bit_width = I2S_DATA_BIT_WIDTH_32BIT,
            .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
            .slot_mode = I2S_SLOT_MODE_MONO,
            // INMP441: L/R=GND → LEFT channel, L/R=VDD → RIGHT channel
            // Đổi sang I2S_STD_SLOT_RIGHT nếu L/R nối VDD
            .slot_mask = I2S_STD_SLOT_LEFT,
            .ws_width = I2S_DATA_BIT_WIDTH_32BIT,
            .ws_pol = false,
            .bit_shift = true,  // MSB first (Philips/I2S standard)
            .left_align = true,
            .big_endian = false,
            .bit_order_lsb = false,
        },
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = I2S_BCLK_PIN,
            .ws = I2S_LRC_PIN,
            .dout = I2S_GPIO_UNUSED,
            .din = I2S_DIN_PIN,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx_channel, &rx_std_cfg));

    ESP_ERROR_CHECK(i2s_channel_enable(tx_channel));
    ESP_ERROR_CHECK(i2s_channel_enable(rx_channel));
    ESP_LOGI(TAG, "I2S shared OK (BCLK=%d, LRC=%d, DOUT=%d, DIN=%d)",
             I2S_BCLK_PIN, I2S_LRC_PIN, I2S_DOUT_PIN, I2S_DIN_PIN);
}

i2s_chan_handle_t speaker_get_rx_channel(void)
{
    return rx_channel;
}

void speaker_init_stream(void)
{
    if (spk_ring_buf == NULL)
    {
        spk_ring_buf = xRingbufferCreate(
            SPEAKER_RING_BUF_SIZE, RINGBUF_TYPE_BYTEBUF);
    }

    if (spk_ring_buf == NULL)
    {
        ESP_LOGE(TAG, "Không tạo được ring buffer cho speaker stream");
        return;
    }

    if (spk_stream_task_handle == NULL)
    {
        xTaskCreate(speaker_stream_task, "spk_stream", 4096,
                    NULL, 5, &spk_stream_task_handle);
        ESP_LOGI(TAG, "Speaker stream task started");
    }
}

void speaker_feed_pcm(const uint8_t *data, size_t len)
{
    if (!spk_ring_buf || !data || len == 0)
    {
        return;
    }

    BaseType_t ok = xRingbufferSend(spk_ring_buf, data, len, pdMS_TO_TICKS(100));
    if (ok != pdTRUE)
    {
        ESP_LOGW(TAG, "Ring buffer đầy, bỏ %u bytes PCM", (unsigned)len);
    }
}

void speaker_start_gemini_stream(void)
{
    // Switch I2S sang 24kHz để khớp Gemini output.
    i2s_set_sample_rate(24000);
}

void speaker_stop_gemini_stream(void)
{
    // Restore về SAMPLE_RATE cho luồng TTS bình thường.
    i2s_set_sample_rate(SAMPLE_RATE);
}

static void speaker_stream_task(void *arg)
{
    (void)arg;

    while (1)
    {
        size_t item_size = 0;
        uint8_t *item = (uint8_t *)xRingbufferReceive(
            spk_ring_buf, &item_size, portMAX_DELAY);

        if (item)
        {
            size_t bytes_written = 0;

            // Giảm âm lượng PCM stream theo cùng mức AUDIO_VOLUME_PERCENT.
            if (AUDIO_VOLUME_PERCENT < 100)
            {
                size_t sample_count = item_size / sizeof(int16_t);
                int16_t *samples = (int16_t *)item;
                for (size_t i = 0; i < sample_count; i++)
                {
                    int32_t scaled = ((int32_t)samples[i] * AUDIO_VOLUME_PERCENT) / 100;
                    if (scaled > INT16_MAX)
                    {
                        scaled = INT16_MAX;
                    }
                    if (scaled < INT16_MIN)
                    {
                        scaled = INT16_MIN;
                    }
                    samples[i] = (int16_t)scaled;
                }
            }

            esp_err_t err = i2s_channel_write(
                tx_channel, item, item_size,
                &bytes_written, pdMS_TO_TICKS(1000));

            if (err != ESP_OK)
            {
                ESP_LOGW(TAG, "I2S stream write lỗi: %s", esp_err_to_name(err));
            }

            vRingbufferReturnItem(spk_ring_buf, item);
        }
    }
}

static uint32_t current_i2s_rate = SAMPLE_RATE;
static void i2s_set_sample_rate(uint32_t rate) {
    if (rate == current_i2s_rate || rate == 0) return;

    // Shared controller: phải disable cả TX và RX trước khi đổi clock,
    // vì clock được share giữa hai channel trên cùng controller.
    esp_err_t err;
    err = i2s_channel_disable(tx_channel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Disable TX thất bại: %s", esp_err_to_name(err));
        return;
    }
    err = i2s_channel_disable(rx_channel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Disable RX thất bại: %s", esp_err_to_name(err));
        // Re-enable TX để không bị treo
        i2s_channel_enable(tx_channel);
        return;
    }

    i2s_std_clk_config_t clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(rate);
    // Clock TX và RX dùng chung — chỉ cần reconfig một phía là đủ.
    err = i2s_channel_reconfig_std_clock(tx_channel, &clk_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Reconfig clock thất bại: %s", esp_err_to_name(err));
    }

    err = i2s_channel_enable(tx_channel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Enable TX thất bại: %s", esp_err_to_name(err));
    }
    err = i2s_channel_enable(rx_channel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Enable RX thất bại: %s", esp_err_to_name(err));
    }

    current_i2s_rate = rate;
    ESP_LOGI(TAG, "I2S rate → %d Hz", (int)rate);
}

static esp_err_t i2s_write_all_with_recover(const void *buf, size_t bytes)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t left = bytes;

    while (left > 0) {
        size_t chunk = left > I2S_WRITE_CHUNK_BYTES ? I2S_WRITE_CHUNK_BYTES : left;
        size_t written = 0;
        esp_err_t err = i2s_channel_write(tx_channel, p, chunk, &written, portMAX_DELAY);
        if (err == ESP_OK && written > 0) {
            p += written;
            left -= written;
            continue;
        }

        ESP_LOGW(TAG, "I2S ghi thất bại: err=%s, written=%u, left=%u",
                 esp_err_to_name(err), (unsigned)written, (unsigned)left);
        return err == ESP_OK ? ESP_FAIL : err;
    }

    return ESP_OK;
}

static void i2s_write_silence_samples(size_t samples){
    int16_t zeros[256] = {0};
    size_t left = samples;
    while (left > 0) {
        size_t n = left > 256 ? 256 : left;
        size_t written = 0;
        (void)i2s_channel_write(tx_channel, zeros, n * sizeof(int16_t), &written, portMAX_DELAY);
        left -= n;
    }
}

//decode and process audio data
static void play_mp3_data(const uint8_t *data, size_t len)
{
    if (!data || len == 0) {
        ESP_LOGE(TAG, "Buffer MP3 rỗng!");
        return;
    }

    mp3dec_t *dec = &s_mp3_decoder;
    mp3dec_init(dec);

    // Đệm im lặng ngắn trước câu để tránh pop ở điểm bắt đầu.
    i2s_write_silence_samples(AUDIO_PRE_SILENCE_SAMPLES);

    // Tạm tắt silence đầu câu để tránh chèn thêm write khi TX đang nghẽn.

    // minimp3 trả về số sample PCM (interleaved nếu stereo), tối đa 2304 sample/frame.
    static int16_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
    mp3dec_frame_info_t info;

    const uint8_t *ptr       = data;
    size_t         remaining = len;
    int            frame_count = 0;
    int            no_sync_count = 0;
    size_t         played_samples = 0;
    int32_t        dc_x_l = 0, dc_y_l = 0;
    int32_t        dc_x_r = 0, dc_y_r = 0;
    
    while (remaining > 0) {
        memset(&info, 0, sizeof(info));
        int samples = mp3dec_decode_frame(dec, ptr, (int)remaining, pcm, &info);

        if (info.frame_bytes == 0) {
            ptr++;
            remaining--;
            no_sync_count++;
            // if ((no_sync_count & 0x3FF) == 0) {
            //     taskYIELD();
            // }
            continue;
        }

        no_sync_count = 0;

        if ((size_t)info.frame_bytes > remaining) {
            ESP_LOGW(TAG, "Frame lỗi: frame_bytes=%d > remaining=%u", info.frame_bytes, (unsigned)remaining);
            break;
        }
        if (info.hz > 0) {
           i2s_set_sample_rate((uint32_t)info.hz);
        }

        if (samples > 0) {
            if (info.channels != 1 && info.channels != 2) {
                ESP_LOGW(TAG, "Skip frame: channels=%d", info.channels);
                ptr       += info.frame_bytes;
                remaining -= info.frame_bytes;
                continue;
            }

            if (samples > MINIMP3_MAX_SAMPLES_PER_FRAME) {
                ESP_LOGW(TAG, "Skip frame: samples=%d vượt MAX=%d", samples, MINIMP3_MAX_SAMPLES_PER_FRAME);
                ptr       += info.frame_bytes;
                remaining -= info.frame_bytes;
                continue;
            }

            // // Tránh đổi clock I2S giữa chừng vì dễ tạo tiếng bụp.
            // if (info.hz > 0 && (uint32_t)info.hz != SAMPLE_RATE) {
            //     ESP_LOGW(TAG, "MP3 rate=%d khác SAMPLE_RATE=%d (bỏ qua reconfig để tránh pop)",
            //              info.hz, SAMPLE_RATE);
            // }

            size_t out_samples;
            if (info.channels == 1) {
                // Mono → Stereo (từ cuối về đầu tránh ghi đè)
                for (int i = samples - 1; i >= 0; i--) {
                    pcm[i * 2 + 1] = pcm[i];
                    pcm[i * 2]     = pcm[i];
                }
                out_samples = (size_t)samples * 2;
            } else {
                // minimp3 trả về số sample mỗi kênh, nên cần nhân số kênh.
                out_samples = (size_t)samples * (size_t)info.channels;
            }

            if (out_samples > (size_t)MINIMP3_MAX_SAMPLES_PER_FRAME) {
                ESP_LOGW(TAG, "Skip frame: out_samples=%u vượt MAX=%d", (unsigned)out_samples, MINIMP3_MAX_SAMPLES_PER_FRAME);
                ptr       += info.frame_bytes;
                remaining -= info.frame_bytes;
                continue;
            }

            const bool is_last_frame = ((size_t)info.frame_bytes == remaining);

            // Scale volume theo phần trăm để tránh loa quá to/gây sụt áp.
            if (AUDIO_VOLUME_PERCENT < 100) {
                for (size_t i = 0; i < out_samples; i++) {
                    int32_t scaled = ((int32_t)pcm[i] * AUDIO_VOLUME_PERCENT) / 100;
                    if (scaled > INT16_MAX) scaled = INT16_MAX;
                    if (scaled < INT16_MIN) scaled = INT16_MIN;
                    pcm[i] = (int16_t)scaled;
                }
            }

            // Fade-in mềm ở đầu câu để giảm click/pop.
            if (played_samples < AUDIO_FADE_IN_SAMPLES) {
                for (size_t i = 0; i < out_samples && played_samples < AUDIO_FADE_IN_SAMPLES; i++, played_samples++) {
                    int32_t s = pcm[i];
                    s = (s * (int32_t)played_samples+1) / (int32_t)AUDIO_FADE_IN_SAMPLES;
                    pcm[i] = (int16_t)s;
                }
            }

            // DC-block IIR để giảm tiếng bụp/click thấp tần.
            for (size_t i = 0; i + 1 < out_samples; i += 2) {
                int32_t x_l = pcm[i];
                int32_t y_l = x_l - dc_x_l + (int32_t)(((int64_t)dc_y_l * DC_BLOCK_ALPHA_Q15) >> 15);
                dc_x_l = x_l;
                dc_y_l = y_l;
                if (y_l > INT16_MAX) y_l = INT16_MAX;
                if (y_l < INT16_MIN) y_l = INT16_MIN;
                pcm[i] = (int16_t)y_l;

                int32_t x_r = pcm[i + 1];
                int32_t y_r = x_r - dc_x_r + (int32_t)(((int64_t)dc_y_r * DC_BLOCK_ALPHA_Q15) >> 15);
                dc_x_r = x_r;
                dc_y_r = y_r;
                if (y_r > INT16_MAX) y_r = INT16_MAX;
                if (y_r < INT16_MIN) y_r = INT16_MIN;
                pcm[i + 1] = (int16_t)y_r;
            }

            // Fade-out mềm ở frame cuối để hạn chế click/pop khi kết thúc.
            if (is_last_frame && AUDIO_FADE_OUT_SAMPLES > 0) {
                size_t fade = out_samples < AUDIO_FADE_OUT_SAMPLES ? out_samples : AUDIO_FADE_OUT_SAMPLES;
                size_t start = out_samples - fade;
                for (size_t i = 0; i < fade; i++) {
                    int32_t gain_num = (int32_t)(fade - i);
                    int32_t s = pcm[start + i];
                    s = (s * gain_num) / (int32_t)fade;
                    pcm[start + i] = (int16_t)s;
                }
            }

            size_t pcm_bytes = out_samples * sizeof(int16_t);
            esp_err_t wr_err = i2s_write_all_with_recover(pcm, pcm_bytes);
          //  printf("okee\n");
            if (wr_err != ESP_OK) {
                ESP_LOGW(TAG, "Bỏ qua frame do lỗi I2S: err=%s", esp_err_to_name(wr_err));
            } else {
                frame_count++;
            }

            if ((frame_count & 0x0F) == 0) {
                // Nhường CPU định kỳ để tránh Task WDT khi phát file dài.
                taskYIELD();
            }
        }

        ptr       += info.frame_bytes;
        remaining -= info.frame_bytes;
    }

    // Đệm im lặng ngắn sau câu để tránh pop ở điểm kết thúc.
    i2s_write_silence_samples(AUDIO_POST_SILENCE_SAMPLES);

    // Restore về 16kHz cho mic sau khi phát xong, tránh shared clock bị lệch.
    i2s_set_sample_rate(SAMPLE_RATE);

    ESP_LOGI(TAG, "Phát xong! (%d frames)", frame_count);
}
          
// connect http and get mp3 data
static void url_encode(const char *input, char *output, size_t out_size){
    size_t j = 0;
    for (size_t i = 0; input[i] != '\0' && j + 4 < out_size; i++) {
        unsigned char c = (unsigned char)input[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            output[j++] = (char)c;
        } else if (c == ' ') {
            output[j++] = '+';
        } else {
            j += snprintf(output + j, out_size - j, "%%%02X", c);
        }
    }
    output[j] = '\0';
}

static esp_err_t http_event_handler(esp_http_client_event_t *evt){
    if (evt->event_id == HTTP_EVENT_ON_DATA) {
        if (!evt->data || evt->data_len <= 0) return ESP_OK;

        if (mp3_len + (size_t)evt->data_len > mp3_cap) {
            size_t needed = mp3_len + (size_t)evt->data_len;
            size_t new_cap = (mp3_cap > 0) ? mp3_cap : (HTTP_BUF_SIZE * 2);
            while (new_cap < needed) {
                size_t next = new_cap + HTTP_BUF_SIZE;
                if (next <= new_cap) {
                    ESP_LOGE(TAG, "Tràn kích thước buffer MP3!");
                    return ESP_FAIL;
                }
                new_cap = next;
            }

            uint8_t *tmp = realloc(mp3_data, new_cap);
            if (!tmp) {
                ESP_LOGE(TAG, "Hết RAM! (cần %d bytes)", (int)new_cap);
                return ESP_FAIL;
            }
            mp3_data = tmp;
            mp3_cap  = new_cap;
        }
        memcpy(mp3_data + mp3_len, evt->data, evt->data_len);
        mp3_len += evt->data_len;
    } else if (evt->event_id == HTTP_EVENT_ERROR) {
        ESP_LOGE(TAG, "HTTP lỗi!");
    }
    return ESP_OK;
}

void speak_vietnamese(const char *text)
{
    // ESP_LOGI(TAG, "Phát: %s", text);
    // ESP_LOGI(TAG,
    //          "Heap trước HTTP: free=%u, largest=%u",
    //          (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
    //          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));

    mp3_len = 0;

    // Cùng câu đã từng gặp -> phát từ cache, không cần gọi mạng.
    if (tts_cache_load(text)) {
        play_mp3_data(mp3_data, mp3_len);
        vTaskDelay(pdMS_TO_TICKS(300));
        return;
    }

    char encoded[512] = {0};
    url_encode(text, encoded, sizeof(encoded));

    char url[640] = {0};
    snprintf(url, sizeof(url),
             "http://translate.google.com/translate_tts"
             "?ie=UTF-8&client=tw-ob&tl=vi&q=%s", encoded);

    esp_http_client_config_t config = {
        .url           = url,
        .event_handler = http_event_handler,
        .buffer_size   = HTTP_BUF_SIZE,
        .timeout_ms    = 15000,
        .user_agent    = "Mozilla/5.0",
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        ESP_LOGE(TAG, "Không tạo được HTTP client!");
        return;
    }

    esp_err_t err = esp_http_client_perform(client);
    int status    = esp_http_client_get_status_code(client);
    ESP_LOGI(TAG, "HTTP %d | MP3: %d bytes", status, (int)mp3_len);

    if (err == ESP_OK && status == 200 && mp3_len > 0) {
        play_mp3_data(mp3_data, mp3_len);
        // tts_cache_store(text, mp3_data, mp3_len);
    } else {
        ESP_LOGE(TAG, "Lỗi TTS: %s (HTTP %d)", esp_err_to_name(err), status);
    }

    esp_http_client_cleanup(client);
    vTaskDelay(pdMS_TO_TICKS(300));
}

void speaker_task(void *pvParameters)
{
   speak_vietnamese("Xin chào! Tôi là đệ tử của Minh");
    // Tắt task sau khi phát xong.
    while (1)
    {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static void normalize_text(const char *src, char *dst, size_t dst_size)
{
    if (!src || !dst || dst_size == 0) return;

    size_t i = 0;
    for (; src[i] != '\0' && i < dst_size - 1; i++) {
        dst[i] = (char)tolower((unsigned char)src[i]);
    }
    dst[i] = '\0';
}

static bool contains_any(const char *text, const char *const *patterns, size_t count)
{
    if (!text || !patterns) return false;
    for (size_t i = 0; i < count; i++) {
        if (patterns[i] && strstr(text, patterns[i])) {
            return true;
        }
    }
    return false;
}


void learning_new_response(const char *text)
{
    if (!text || text[0] == '\0') {
        speak_vietnamese("Mình chưa nghe rõ. Bạn nói lại giúp mình nhé.");
        return;
    }
    char norm[256];
    normalize_text(text, norm, sizeof(norm));
    if(agreed_to_learn==false)
    {
        printf("norm: ");
        printf(norm);
        printf("\n");
        if (contains_any(norm, agree_kw, sizeof(agree_kw) / sizeof(agree_kw[0]))) {
            speak_vietnamese("Cảm ơn bạn");
            question_index++;
            agreed_to_learn = true;
        } else {
            speak_vietnamese("Mình hiểu rồi");
            unknown_question = false;
        }
    }
    else{
        // Lưu phản hồi mới vào cache (ở đây chỉ in ra, bạn có thể lưu vào NVS hoặc file)
        snprintf(key, sizeof(key), "Q%d", question_index);
        save_text_to_nvs(QUESTION_NAMESPACE, key, question_buffer);
        snprintf(key, sizeof(key), "A%d", question_index);
        save_text_to_nvs(RESPONSE_NAMESPACE, key, text);
        ESP_LOGI(TAG, "Học được phản hồi mới: %s", text);
        speak_vietnamese("Mình đã học được cách trả lời câu hỏi này rồi! Cảm ơn bạn nhiều nhé!");
        agreed_to_learn = false;
        unknown_question = false;
    }
}




void response(char *text)
{
    unknown_question = false;
    if (!text || text[0] == '\0') {
        speak_vietnamese("Mình chưa nghe rõ. Bạn nói lại giúp mình nhé.");
        return;
    }
    char norm[256];
    normalize_text(text, norm, sizeof(norm));
    if (contains_any(norm, greet_kw, sizeof(greet_kw) / sizeof(greet_kw[0]))) {
        speak_vietnamese("Chào bạn, tôi có thể giúp gì?");
    } else if (contains_any(norm, bye_kw, sizeof(bye_kw) / sizeof(bye_kw[0]))) {
        speak_vietnamese("Tạm biệt! Hẹn gặp lại.");
    } else if (contains_any(norm, name_kw, sizeof(name_kw) / sizeof(name_kw[0]))) {
        speak_vietnamese("Tôi là robot trợ lý do Minh tạo ra.");
    } else if (contains_any(norm, weather_kw, sizeof(weather_kw) / sizeof(weather_kw[0]))) {
        speak_vietnamese("Mình chưa có dữ liệu thời tiết trực tiếp, nhưng hôm nay nghe có vẻ rất đẹp trời.");
    } else if (contains_any(norm, health_kw, sizeof(health_kw) / sizeof(health_kw[0]))) {
        speak_vietnamese("Cảm ơn bạn, tôi đang hoạt động tốt.");
    } else {
        unknown_question = true;
        for (int i = 0; i <= question_index; i++) {
            snprintf(key, sizeof(key), "Q%d", i);
            char *question = read_text_from_nvs(QUESTION_NAMESPACE, key);
            
            // Guard NULL
            if (!question) {
                ESP_LOGW(TAG, "Q%d không đọc được, bỏ qua", i);
                continue;
            }

            ESP_LOGI(TAG, "So sánh: [%s] vs [%s]", norm, question);
            bool matched = (strstr(norm, question) != NULL);
            free(question); // free trước khi return/continue

            if (matched) {
                snprintf(key, sizeof(key), "A%d", i);
                char *ans = read_text_from_nvs(RESPONSE_NAMESPACE, key);
                if (ans) {
                    speak_vietnamese(ans);
                    unknown_question = false;
                    free(ans);
                } else {
                    ESP_LOGW(TAG, "A%d không đọc được", i);
                    speak_vietnamese("Mình biết câu hỏi nhưng chưa có câu trả lời. Bạn có thể dạy mình được không?");
                }
                return;
            }
        }
        snprintf(question_buffer, sizeof(question_buffer), "%s", text);
        snprintf(buffer, sizeof(buffer), "Mình chưa biết cách trả lời câu hỏi \"%s\". Bạn có thể giúp mình không?", text);
        speak_vietnamese(buffer);
    }
}