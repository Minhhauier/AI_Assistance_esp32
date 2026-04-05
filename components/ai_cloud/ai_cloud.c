#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <time.h>
#include <inttypes.h>


#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/event_groups.h>
#include <esp_log.h>
#include <esp_http_client.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <cJSON.h>

#include "ai_cloud.h"
#include "speaker.h"
#include "config_parameter.h"

static const char *TAG = "ai_cloud";

// ===================== CONFIG & GLOBALS =====================
static ai_cloud_config_t g_config;
static ai_mode_t g_current_mode = MODE_HYBRID;
static bool g_initialized = false;

// HTTP response buffer (chunked receiving)
#define HTTP_RESP_BUF_SIZE  (8 * 1024)
typedef struct {
    char *buffer;
    size_t size;
    size_t capacity;
} http_response_t;

// ===================== BASE64 ENCODING =====================
static const char *base64_chars = 
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static size_t base64_encode_size(size_t len) {
    return ((len + 2) / 3) * 4;
}

static char *base64_encode(const uint8_t *data, size_t len) {
    size_t enc_len = base64_encode_size(len);
    char *encoded = malloc(enc_len + 1);
    if (!encoded) return NULL;

    size_t i = 0;
    size_t j = 0;

    while (i < len) {
        uint8_t b1 = data[i++];
        uint8_t b2 = (i < len) ? data[i++] : 0;
        uint8_t b3 = (i < len) ? data[i++] : 0;

        uint32_t n = ((uint32_t)b1 << 16) | ((uint32_t)b2 << 8) | (uint32_t)b3;

        encoded[j++] = base64_chars[(n >> 18) & 0x3F];
        encoded[j++] = base64_chars[(n >> 12) & 0x3F];
        encoded[j++] = (i - 1 < len) ? base64_chars[(n >> 6) & 0x3F] : '=';
        encoded[j++] = (i < len) ? base64_chars[n & 0x3F] : '=';
    }

    encoded[j] = '\0';
    return encoded;
}

// ===================== WAV HEADER =====================
// Create minimal WAV header for PCM audio
static uint8_t *create_wav_header(
    const int16_t *pcm_data,
    uint32_t num_samples,
    uint32_t sample_rate,
    size_t *out_size
) {
    uint32_t byte_rate = sample_rate * 2; // 16-bit mono
    uint32_t data_size = num_samples * sizeof(int16_t);
    uint32_t file_size = 36 + data_size;

    size_t total_size = 44 + data_size;
    uint8_t *wav = malloc(total_size);
    if (!wav) return NULL;

    uint8_t *p = wav;

    // RIFF header
    memcpy(p, "RIFF", 4); p += 4;
    *(uint32_t *)p = file_size; p += 4;
    memcpy(p, "WAVE", 4); p += 4;

    // fmt subchunk
    memcpy(p, "fmt ", 4); p += 4;
    *(uint32_t *)p = 16; p += 4;           // Subchunk1Size
    *(uint16_t *)p = 1; p += 2;            // AudioFormat (PCM)
    *(uint16_t *)p = 1; p += 2;            // NumChannels (mono)
    *(uint32_t *)p = sample_rate; p += 4;  // SampleRate
    *(uint32_t *)p = byte_rate; p += 4;    // ByteRate
    *(uint16_t *)p = 2; p += 2;            // BlockAlign
    *(uint16_t *)p = 16; p += 2;           // BitsPerSample

    // data subchunk
    memcpy(p, "data", 4); p += 4;
    *(uint32_t *)p = data_size; p += 4;

    // Copy PCM data
    memcpy(p, (uint8_t *)pcm_data, data_size);

    *out_size = total_size;
    return wav;
}

// ===================== HTTP EVENT HANDLER =====================
static esp_err_t http_event_handler(esp_http_client_event_t *evt) {
    http_response_t *resp = (http_response_t *)evt->user_data;

    switch (evt->event_id) {
        case HTTP_EVENT_ON_HEADER:
            break;

        case HTTP_EVENT_ON_DATA: {
            if (resp->size + evt->data_len > resp->capacity) {
                // Reallocate if needed
                size_t new_cap = resp->capacity + HTTP_RESP_BUF_SIZE;
                char *new_buf = realloc(resp->buffer, new_cap);
                if (!new_buf) {
                    ESP_LOGE(TAG, "HTTP buffer realloc failed");
                    return ESP_FAIL;
                }
                resp->buffer = new_buf;
                resp->capacity = new_cap;
            }

            memcpy(resp->buffer + resp->size, evt->data, evt->data_len);
            resp->size += evt->data_len;
            break;
        }

        case HTTP_EVENT_ON_FINISH:
            if (resp->buffer) {
                resp->buffer[resp->size] = '\0';
            }
            break;

        default:
            break;
    }

    return ESP_OK;
}

// ===================== JSON PARSING =====================
static char *parse_gemini_response(const char *json_str) {
    cJSON *root = cJSON_Parse(json_str);
    if (!root) {
        ESP_LOGE(TAG, "Failed to parse Gemini response JSON");
        return NULL;
    }

    // Navigate: candidates[0].content.parts[0].text
    cJSON *candidates = cJSON_GetObjectItemCaseSensitive(root, "candidates");
    if (!cJSON_IsArray(candidates) || candidates->child == NULL) {
        ESP_LOGW(TAG, "No candidates in response");
        cJSON_Delete(root);
        return NULL;
    }

    cJSON *candidate = candidates->child;
    cJSON *content = cJSON_GetObjectItemCaseSensitive(candidate, "content");
    if (!content) {
        ESP_LOGW(TAG, "No content in candidate");
        cJSON_Delete(root);
        return NULL;
    }

    cJSON *parts = cJSON_GetObjectItemCaseSensitive(content, "parts");
    if (!cJSON_IsArray(parts) || parts->child == NULL) {
        ESP_LOGW(TAG, "No parts in content");
        cJSON_Delete(root);
        return NULL;
    }

    cJSON *part = parts->child;
    cJSON *text_item = cJSON_GetObjectItemCaseSensitive(part, "text");
    if (!cJSON_IsString(text_item) || !text_item->valuestring) {
        ESP_LOGW(TAG, "No text in part");
        cJSON_Delete(root);
        return NULL;
    }

    char *result = strdup(text_item->valuestring);
    cJSON_Delete(root);
    return result;
}

// ===================== SEND TO GEMINI (DIRECT AUDIO) =====================
static esp_err_t send_audio_to_gemini(
    const int16_t *audio_data,
    uint32_t num_samples,
    uint32_t sample_rate,
    char **out_text
) {
    *out_text = NULL;

    if (!g_initialized || !g_config.api_key) {
        ESP_LOGE(TAG, "ai_cloud not initialized or no API key");
        return ESP_ERR_INVALID_STATE;
    }

    // Create WAV file from PCM data
    size_t wav_size = 0;
    uint8_t *wav_data = create_wav_header(audio_data, num_samples, sample_rate, &wav_size);
    if (!wav_data) {
        ESP_LOGE(TAG, "Failed to create WAV header");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "WAV size: %zu bytes", wav_size);

    // Base64 encode
    char *b64_audio = base64_encode(wav_data, wav_size);
    if (!b64_audio) {
        ESP_LOGE(TAG, "Base64 encoding failed");
        free(wav_data);
        return ESP_ERR_NO_MEM;
    }

    // Build JSON request
    cJSON *root = cJSON_CreateObject();
    cJSON *contents = cJSON_AddArrayToObject(root, "contents");
    cJSON *content = cJSON_CreateObject();
    cJSON_AddItemToArray(contents, content);

    cJSON *parts = cJSON_AddArrayToObject(content, "parts");

    // Audio part
    cJSON *audio_part = cJSON_CreateObject();
    cJSON *inline_data = cJSON_AddObjectToObject(audio_part, "inline_data");
    cJSON_AddStringToObject(inline_data, "mime_type", "audio/wav");
    cJSON_AddStringToObject(inline_data, "data", b64_audio);
    cJSON_AddItemToArray(parts, audio_part);

    // Text prompt
    cJSON *text_part = cJSON_CreateObject();
    cJSON_AddStringToObject(text_part, "text", 
        "Nghe đoạn âm thanh này và trả lời câu hỏi hoặc nội dung của nó một cách ngắn gọn, đầy đủ, bằng tiếng Việt.");
    cJSON_AddItemToArray(parts, text_part);

    char *json_str = cJSON_Print(root);
    cJSON_Delete(root);

    // Build URL with API key
    char url[512];
    snprintf(url, sizeof(url), 
        "https://generativelanguage.googleapis.com/v1beta/models/%s:generateContent?key=%s",
        g_config.model ? g_config.model : "gemini-1.5-flash",
        g_config.api_key);

    ESP_LOGI(TAG, "Sending to Gemini API...");
    uint32_t start_ms = (uint32_t)(esp_timer_get_time() / 1000);

    // HTTP request
    http_response_t http_resp = {
        .buffer = malloc(HTTP_RESP_BUF_SIZE),
        .size = 0,
        .capacity = HTTP_RESP_BUF_SIZE
    };

    if (!http_resp.buffer) {
        ESP_LOGE(TAG, "Failed to allocate HTTP response buffer");
        free(json_str);
        free(b64_audio);
        free(wav_data);
        return ESP_ERR_NO_MEM;
    }

    esp_http_client_config_t http_config = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = g_config.request_timeout_ms,
        .event_handler = http_event_handler,
        .user_data = &http_resp,
        .transport_type = HTTP_TRANSPORT_OVER_SSL,
        .keep_alive_enable = true,
    };

    esp_http_client_handle_t client = esp_http_client_init(&http_config);
    if (!client) {
        ESP_LOGE(TAG, "Failed to initialize HTTP client");
        free(http_resp.buffer);
        free(json_str);
        free(b64_audio);
        free(wav_data);
        return ESP_FAIL;
    }

    // Set headers
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_post_field(client, json_str, strlen(json_str));

    // Perform request
    esp_err_t err = esp_http_client_perform(client);
    int status_code = esp_http_client_get_status_code(client);

    ESP_LOGI(TAG, "HTTP Status: %d, Response size: %zu bytes",
             status_code, http_resp.size);

    if (err != ESP_OK || status_code != 200) {
        ESP_LOGE(TAG, "HTTP request failed: err %s, status %d",
                 esp_err_to_name(err), status_code);
        if (http_resp.buffer && http_resp.size > 0) {
            ESP_LOGW(TAG, "Response: %s", http_resp.buffer);
        }
        esp_http_client_cleanup(client);
        free(http_resp.buffer);
        free(json_str);
        free(b64_audio);
        free(wav_data);
        return ESP_FAIL;
    }

    // Parse response
    *out_text = parse_gemini_response(http_resp.buffer);

    uint32_t response_time = (uint32_t)(esp_timer_get_time() / 1000) - start_ms;
    ESP_LOGI(TAG, "Response time: %" PRIu32 " ms", response_time);

    // Cleanup
    esp_http_client_cleanup(client);
    free(http_resp.buffer);
    free(json_str);
    free(b64_audio);
    free(wav_data);

    return (*out_text != NULL) ? ESP_OK : ESP_FAIL;
}

// ===================== PUBLIC FUNCTIONS =====================

esp_err_t ai_cloud_init(const ai_cloud_config_t *config) {
    if (!config || !config->api_key) {
        ESP_LOGE(TAG, "Invalid config or missing API key");
        return ESP_ERR_INVALID_ARG;
    }

    memcpy(&g_config, config, sizeof(ai_cloud_config_t));
    g_current_mode = config->mode;
    g_initialized = true;

    ESP_LOGI(TAG, "ai_cloud initialized: mode=%d, model=%s",
             g_current_mode, g_config.model ? g_config.model : "gemini-1.5-flash");

    return ESP_OK;
}

void ai_cloud_set_mode(ai_mode_t mode) {
    g_current_mode = mode;
    ESP_LOGI(TAG, "Mode switched to: %d", mode);
}

esp_err_t ai_cloud_send_audio(
    const int16_t *audio_data,
    uint32_t num_samples,
    uint32_t sample_rate,
    ai_cloud_response_t *response
) {
    if (!g_initialized) {
        ESP_LOGE(TAG, "ai_cloud not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    if (!audio_data || num_samples == 0 || !response) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(response, 0, sizeof(ai_cloud_response_t));

    if (g_current_mode == MODE_GEMINI_DIRECT) {
        // Direct audio to Gemini
        char *text = NULL;
        esp_err_t err = send_audio_to_gemini(audio_data, num_samples, sample_rate, &text);

        if (err == ESP_OK && text) {
            response->text = text;
            response->text_len = strlen(text);
            response->success = true;
            ESP_LOGI(TAG, "Gemini response: %s", text);
            return ESP_OK;
        } else {
            response->success = false;
            return err;
        }
    } else {
        // MODE_HYBRID: Current behavior (mic -> STT -> response -> speaker)
        // This mode is handled by mic_stt_local and speaker components
        ESP_LOGW(TAG, "HYBRID mode: Use existing mic_stt_local flow");
        response->success = false;
        return ESP_ERR_NOT_SUPPORTED;
    }
}

void ai_cloud_response_free(ai_cloud_response_t *response) {
    if (response && response->text) {
        free(response->text);
        response->text = NULL;
        response->text_len = 0;
    }
}

ai_mode_t ai_cloud_get_mode(void) {
    return g_current_mode;
}

void ai_cloud_task(void *pvParameters) {
    // This task is optional and can be used if you want separate ai_cloud processing
    // For now, ai_cloud functions are called directly from mic_task or other tasks
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

