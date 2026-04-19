#ifndef OLED_EYES_H
#define OLED_EYES_H

#include "esp_err.h"

typedef enum {
    EYES_IDLE,          // Bình thường, chớp mắt & nhìn ngẫu nhiên
    EYES_LISTENING,     // Đang nghe, mắt mở rộng hơn
    EYES_SPEAKING,      // Đang trả lời, chớp mắt thường xuyên
    EYES_HAPPY,         // Vui ^_^
    EYES_SAD,           // Buồn, mí mắt sụp
    EYES_SURPRISED,     // Ngạc nhiên, mắt to
    EYES_SLEEPING,      // Ngủ, mắt nhắm
} oled_eyes_state_t;

/**
 * Khởi tạo I2C, SSD1306, và bắt đầu task animation.
 * Gọi 1 lần trong app_main().
 */
esp_err_t oled_eyes_init(void);

/**
 * Đặt trạng thái biểu cảm mắt (thread-safe).
 */
void oled_eyes_set_state(oled_eyes_state_t state);

/**
 * Lấy trạng thái hiện tại.
 */
oled_eyes_state_t oled_eyes_get_state(void);

#endif
