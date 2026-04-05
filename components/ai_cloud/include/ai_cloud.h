#ifndef AI_CLOUD_H
#define AI_CLOUD_H

#include <stdint.h>
#include <stdbool.h>
#include <esp_err.h>

// ===================== MODES =====================
typedef enum {
    MODE_HYBRID,           // Audio -> STT (local) -> Text -> Gemini (LLM) -> Response
    MODE_GEMINI_DIRECT     // Audio -> Gemini multimodal -> Response (real-time)
} ai_mode_t;

// ===================== STRUCTURES =====================
typedef struct {
    const char *api_key;           // Google Generative AI API key
    const char *model;             // "gemini-1.5-flash" or "gemini-1.5-pro"
    ai_mode_t  mode;               // Current operation mode
    uint32_t   max_response_len;   // Max response text length
    uint32_t   request_timeout_ms; // HTTP request timeout
} ai_cloud_config_t;

typedef struct {
    char *text;              // Response text
    uint32_t text_len;       // Text length
    bool success;            // Request successful?
    uint32_t response_time;  // Response time in ms
} ai_cloud_response_t;

// ===================== FUNCTIONS =====================

/**
 * Initialize ai_cloud module
 * @param config: Configuration with API key, model, mode
 * @return ESP_OK on success
 */
esp_err_t ai_cloud_init(const ai_cloud_config_t *config);

/**
 * Switch operation mode
 * @param mode: New mode (HYBRID or GEMINI_DIRECT)
 */
void ai_cloud_set_mode(ai_mode_t mode);

/**
 * Send audio to Gemini and get response
 * @param audio_data: PCM audio buffer (int16_t array)
 * @param num_samples: Number of samples
 * @param sample_rate: Sample rate (16000 or 22050)
 * @param response: Output response struct
 * @return ESP_OK on success
 */
esp_err_t ai_cloud_send_audio(
    const int16_t *audio_data,
    uint32_t num_samples,
    uint32_t sample_rate,
    ai_cloud_response_t *response
);

/**
 * Free response memory
 * @param response: Response to free
 */
void ai_cloud_response_free(ai_cloud_response_t *response);

/**
 * Main task for ai_cloud operations (optional - use if spawning separate task)
 * @param pvParameters: Unused
 */
void ai_cloud_task(void *pvParameters);

/**
 * Get current mode
 * @return Current ai_mode_t
 */
ai_mode_t ai_cloud_get_mode(void);

#endif