#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_random.h"
#include "oled_eyes.h"

static const char *TAG = "oled_eyes";

#define OLED_SCL_PIN        GPIO_NUM_15
#define OLED_SDA_PIN        GPIO_NUM_3
#define OLED_I2C_FREQ       400000
#define SSD1306_ADDR        0x3C

#define OLED_W              128
#define OLED_H              64
#define FB_SIZE             (OLED_W * OLED_H / 8)   /* 1024 bytes */


#define EYE_L_CX           32          
#define EYE_R_CX           96         
#define EYE_CY             24         
#define EYE_RX             22         
#define EYE_RY             14       
#define PUPIL_R             6       

#define MOUTH_CX            64         
#define MOUTH_CY            54         
#define MOUTH_RX            12          
#define MOUTH_RY_MAX         5        
#define MOUTH_SPEED         0.35f       


#define FRAME_MS            33          
#define BLINK_DURATION_MS   200
#define LERP_SPEED          0.15f


#define SSD1306_CMD         0x00
#define SSD1306_DATA        0x40


static i2c_master_dev_handle_t oled_dev   = NULL;
static uint8_t                 framebuf[FB_SIZE];
static volatile oled_eyes_state_t current_state = EYES_IDLE;


typedef struct {
    float openness;        /* 0 = nhắm, 1 = bình thường, 1.3 = mở to */
    float pupil_x;         /* -1 … 1  nhìn trái/phải                  */
    float pupil_y;         /* -1 … 1  nhìn lên/xuống                  */
    float pupil_scale;     /* kích thước đồng tử so với chuẩn          */
    float lid_top;         /* 0 … 1  mí trên che bao nhiêu            */
} eye_anim_t;

static eye_anim_t anim   = {1.0f, 0, 0, 1.0f, 0};
static eye_anim_t target = {1.0f, 0, 0, 1.0f, 0};

static bool is_blinking        = false;
static int  blink_frame        = 0;
static int  blink_total_frames = 0;
static int  frames_until_blink = 0;
static int  frames_until_look  = 0;
static bool happy_mode         = false;

/* Mouth animation */
static bool  mouth_visible     = false;
static float mouth_phase       = 0.0f;   
static float mouth_openness    = 0.0f;   


static esp_err_t ssd1306_cmd(uint8_t cmd)
{
    uint8_t buf[2] = {SSD1306_CMD, cmd};
    return i2c_master_transmit(oled_dev, buf, 2, 100);
}

static esp_err_t ssd1306_init_display(void)
{
    static const uint8_t init_seq[] = {
        0xAE,               
        0xD5, 0x80,       
        0xA8, 0x3F,     
        0xD3, 0x00,       
        0x40,               
        0x8D, 0x14,         
        0x20, 0x00,         
        0xA1,               
        0xC8,               
        0xDA, 0x12,         
        0x81, 0xCF,         
        0xD9, 0xF1,         
        0xDB, 0x40,    
        0xA4,
        0xA6,       
        0xAF,           
    };
    for (size_t i = 0; i < sizeof(init_seq); i++) {
        esp_err_t ret = ssd1306_cmd(init_seq[i]);
        if (ret != ESP_OK) return ret;
    }
    return ESP_OK;
}

static void ssd1306_flush(void)
{
    ssd1306_cmd(0x21); ssd1306_cmd(0); ssd1306_cmd(127);
    ssd1306_cmd(0x22); ssd1306_cmd(0); ssd1306_cmd(7);

    uint8_t buf[129];        
    buf[0] = SSD1306_DATA;
    for (int page = 0; page < 8; page++) {
        memcpy(buf + 1, &framebuf[page * OLED_W], OLED_W);
        i2c_master_transmit(oled_dev, buf, sizeof(buf), 100);
    }
}
static inline void fb_clear(void) { memset(framebuf, 0, FB_SIZE); }

static inline void fb_pixel(int x, int y, int c)
{
    if ((unsigned)x >= OLED_W || (unsigned)y >= OLED_H) return;
    if (c) framebuf[(y >> 3) * OLED_W + x] |=  (1 << (y & 7));
    else   framebuf[(y >> 3) * OLED_W + x] &= ~(1 << (y & 7));
}

static void fb_fill_rect(int x0, int y0, int w, int h, int c)
{
    for (int y = y0; y < y0 + h; y++)
        for (int x = x0; x < x0 + w; x++)
            fb_pixel(x, y, c);
}

static void fb_fill_ellipse(int cx, int cy, int rx, int ry, int c)
{
    if (rx <= 0 || ry <= 0) return;
    for (int y = -ry; y <= ry; y++) {
        float t  = (float)y / ry;
        int   dx = (int)(rx * sqrtf(1.0f - t * t));
        for (int x = cx - dx; x <= cx + dx; x++)
            fb_pixel(x, cy + y, c);
    }
}

static void fb_fill_circle(int cx, int cy, int r, int c)
{
    fb_fill_ellipse(cx, cy, r, r, c);
}


static void fb_draw_happy_arc(int cx, int cy, int rx, int ry, int thick)
{
    for (int x = -rx; x <= rx; x++) {
        float t  = (float)x / rx;
        float sq = 1.0f - t * t;
        if (sq < 0) sq = 0;
        int y_top = cy - (int)(ry * sqrtf(sq));
        for (int d = 0; d < thick; d++)
            fb_pixel(cx + x, y_top + d, 1);
    }
}


static void draw_single_eye(int cx, int cy, const eye_anim_t *p, bool is_happy)
{
    int ry = (int)(EYE_RY * p->openness);
    int rx = EYE_RX;

    /* --- Chế độ vui ^_^ --- */
    if (is_happy) {
        fb_draw_happy_arc(cx, cy + 2, rx - 2, 12, 4);
        return;
    }

    /* --- Mắt gần nhắm: chỉ vẽ đường ngang --- */
    if (ry < 2) {
        fb_fill_rect(cx - rx, cy - 1, rx * 2, 3, 1);
        return;
    }

    /* Tròng trắng (elip trắng) */
    fb_fill_ellipse(cx, cy, rx, ry, 1);

    /* Đồng tử (tròn đen) */
    int pr     = (int)(PUPIL_R * p->pupil_scale);
    int max_dx = rx - pr - 3;
    int max_dy = ry - pr - 2;
    if (max_dx < 0) max_dx = 0;
    if (max_dy < 0) max_dy = 0;
    int px = cx + (int)(p->pupil_x * max_dx);
    int py = cy + (int)(p->pupil_y * max_dy);
    fb_fill_circle(px, py, pr, 0);

    /* Highlight nhỏ trong đồng tử */
    fb_fill_circle(px - pr / 3, py - pr / 3, 2, 1);

    /* Mí mắt trên (che phần trên) */
    if (p->lid_top > 0.01f) {
        int lid_h = (int)(ry * 2 * p->lid_top);
        fb_fill_rect(cx - rx - 1, cy - ry - 1, rx * 2 + 2, lid_h + 1, 0);
    }
}

/* ============================================================
 *  Vẽ miệng — elip nhỏ nhấp nhấp khi nói
 * ============================================================ */
static void draw_mouth(void)
{
    if (!mouth_visible) return;

    int ry = (int)(MOUTH_RY_MAX * mouth_openness);
    if (ry < 1) {
        /* Miệng khép: vẽ đường ngang mỏng */
        fb_fill_rect(MOUTH_CX - MOUTH_RX, MOUTH_CY, MOUTH_RX * 2, 1, 1);
        return;
    }
    /* Miệng mở: elip trắng viền + lõi đen */
    fb_fill_ellipse(MOUTH_CX, MOUTH_CY, MOUTH_RX, ry + 1, 1);  /* viền */
    if (ry > 1)
        fb_fill_ellipse(MOUTH_CX, MOUTH_CY, MOUTH_RX - 2, ry - 1, 0);  /* lõi tối */
}

static void draw_eyes(void)
{
    fb_clear();
    draw_single_eye(EYE_L_CX, EYE_CY, &anim, happy_mode);
    draw_single_eye(EYE_R_CX, EYE_CY, &anim, happy_mode);
    draw_mouth();
}

/* ============================================================
 *  Animation helpers
 * ============================================================ */
static float lerp(float a, float b, float t) { return a + (b - a) * t; }

static int random_range(int lo, int hi)
{
    if (lo >= hi) return lo;
    return lo + (int)(esp_random() % (uint32_t)(hi - lo + 1));
}

static void start_blink(void)
{
    is_blinking        = true;
    blink_frame        = 0;
    blink_total_frames = BLINK_DURATION_MS / FRAME_MS;
}

static void update_blink(void)
{
    if (!is_blinking) return;

    blink_frame++;
    int half = blink_total_frames / 2;
    if (half < 1) half = 1;

    if (blink_frame <= half) {
        /* nhắm dần */
        anim.openness = lerp(target.openness, 0.0f,
                             (float)blink_frame / half);
    } else if (blink_frame <= blink_total_frames) {
        /* mở dần */
        anim.openness = lerp(0.0f, target.openness,
                             (float)(blink_frame - half) / half);
    } else {
        is_blinking   = false;
        anim.openness = target.openness;
    }
}


static void set_target_for_state(oled_eyes_state_t st)
{
    happy_mode = false;

    switch (st) {
    case EYES_IDLE:
        target.openness    = 1.0f;
        target.pupil_scale = 1.0f;
        target.lid_top     = 0.0f;
        break;

    case EYES_LISTENING:
        target.openness    = 1.15f;
        target.pupil_scale = 1.2f;
        target.lid_top     = 0.0f;
        break;

    case EYES_SPEAKING:
        target.openness    = 1.0f;
        target.pupil_scale = 1.0f;
        target.lid_top     = 0.0f;
        break;

    case EYES_HAPPY:
        happy_mode         = true;
        target.openness    = 1.0f;
        target.pupil_scale = 1.0f;
        target.lid_top     = 0.0f;
        break;

    case EYES_SAD:
        target.openness    = 0.8f;
        target.pupil_scale = 0.8f;
        target.pupil_y     = 0.3f;
        target.lid_top     = 0.35f;
        break;

    case EYES_SURPRISED:
        target.openness    = 1.35f;
        target.pupil_scale = 1.4f;
        target.lid_top     = 0.0f;
        break;

    case EYES_SLEEPING:
        target.openness    = 0.0f;
        target.pupil_scale = 1.0f;
        target.lid_top     = 0.0f;
        break;
    }
}

static void animate_frame(oled_eyes_state_t st)
{
    float sp = LERP_SPEED;


    if (!is_blinking)
        anim.openness = lerp(anim.openness, target.openness, sp);

    anim.pupil_x     = lerp(anim.pupil_x,     target.pupil_x,     sp);
    anim.pupil_y     = lerp(anim.pupil_y,     target.pupil_y,     sp);
    anim.pupil_scale = lerp(anim.pupil_scale, target.pupil_scale, sp);
    anim.lid_top     = lerp(anim.lid_top,     target.lid_top,     sp);

    if (st == EYES_SPEAKING) {
        mouth_visible = true;
        mouth_phase  += MOUTH_SPEED;
        if (mouth_phase > 6.2832f) mouth_phase -= 6.2832f;
        mouth_openness = fabsf(sinf(mouth_phase));
    } else {
        /* Thu miệng lại mượt rồi ẩn */
        mouth_openness = lerp(mouth_openness, 0.0f, 0.3f);
        if (mouth_openness < 0.05f) {
            mouth_openness = 0.0f;
            mouth_visible  = false;
            mouth_phase    = 0.0f;
        }
    }

    update_blink();

    if (--frames_until_blink <= 0 && !is_blinking
        && !happy_mode && st != EYES_SLEEPING)
    {
        start_blink();
        switch (st) {
        case EYES_SPEAKING:
            frames_until_blink = random_range(800,  1500) / FRAME_MS;
            break;
        case EYES_LISTENING:
            frames_until_blink = random_range(2000, 4000) / FRAME_MS;
            break;
        default:
            frames_until_blink = random_range(2000, 6000) / FRAME_MS;
            break;
        }
    }
    if (--frames_until_look <= 0) {
        switch (st) {
        case EYES_IDLE:
            target.pupil_x = (float)random_range(-60, 60) / 100.0f;
            target.pupil_y = (float)random_range(-30, 30) / 100.0f;
            frames_until_look = random_range(2000, 5000) / FRAME_MS;
            break;
        case EYES_LISTENING:
            target.pupil_x = (float)random_range(-20, 20) / 100.0f;
            target.pupil_y = (float)random_range(-15, 15) / 100.0f;
            frames_until_look = random_range(1000, 2000) / FRAME_MS;
            break;
        default:
            target.pupil_x = 0;
            target.pupil_y = 0;
            frames_until_look = random_range(3000, 6000) / FRAME_MS;
            break;
        }
    }
}

/* Chọn cảm xúc ngẫu nhiên khi idle */
static oled_eyes_state_t idle_random_emotion(void)
{
    int r = random_range(0, 100);
    if (r < 5)  return EYES_HAPPY;
    if (r < 8)  return EYES_SURPRISED;
    if (r < 10) return EYES_SAD;
    return EYES_IDLE;
}

static void oled_eyes_task(void *pv)
{
    (void)pv;
    frames_until_blink = random_range(60, 120);     /* 2-4 s  */
    frames_until_look  = random_range(30, 90);

    int idle_emotion_timer     = 0;
    int idle_emotion_threshold = random_range(150, 450);  /* 5-15 s */
    oled_eyes_state_t active_state = EYES_IDLE;
    int emotion_duration = 0;

    while (1) {
        oled_eyes_state_t requested = current_state;

        if (requested == EYES_IDLE) {
            /* Cảm xúc ngẫu nhiên khi rảnh */
            if (emotion_duration > 0) {
                emotion_duration--;
                if (emotion_duration == 0)
                    active_state = EYES_IDLE;
            } else {
                idle_emotion_timer++;
                if (idle_emotion_timer >= idle_emotion_threshold) {
                    oled_eyes_state_t emo = idle_random_emotion();
                    if (emo != EYES_IDLE) {
                        active_state     = emo;
                        emotion_duration = random_range(45, 90);   /* 1.5-3 s */
                    }
                    idle_emotion_timer     = 0;
                    idle_emotion_threshold = random_range(150, 450);
                }
                if (emotion_duration == 0)
                    active_state = EYES_IDLE;
            }
        } else {
            active_state       = requested;
            idle_emotion_timer = 0;
            emotion_duration   = 0;
        }

        set_target_for_state(active_state);
        animate_frame(active_state);
        draw_eyes();
        ssd1306_flush();

        vTaskDelay(pdMS_TO_TICKS(FRAME_MS));
    }
}

esp_err_t oled_eyes_init(void)
{
    /* ---------- I2C bus ---------- */
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port   = I2C_NUM_0,
        .sda_io_num = OLED_SDA_PIN,
        .scl_io_num = OLED_SCL_PIN,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bus;
    esp_err_t ret = i2c_new_master_bus(&bus_cfg, &bus);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2C bus init failed: %s", esp_err_to_name(ret));
        return ret;
    }

    /* ---------- SSD1306 device ---------- */
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = SSD1306_ADDR,
        .scl_speed_hz    = OLED_I2C_FREQ,
    };
    ret = i2c_master_bus_add_device(bus, &dev_cfg, &oled_dev);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2C add device failed: %s", esp_err_to_name(ret));
        return ret;
    }

    /* ---------- Display init ---------- */
    ret = ssd1306_init_display();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SSD1306 init failed: %s", esp_err_to_name(ret));
        return ret;
    }

    fb_clear();
    ssd1306_flush();
    ESP_LOGI(TAG, "OLED eyes initialised (SCL=%d SDA=%d)", OLED_SCL_PIN, OLED_SDA_PIN);

    /* ---------- Animation task ---------- */
    xTaskCreate(oled_eyes_task, "oled_eyes", 4096, NULL, 5, NULL);
    return ESP_OK;
}

void oled_eyes_set_state(oled_eyes_state_t state)
{
    current_state = state;
}

oled_eyes_state_t oled_eyes_get_state(void)
{
    return current_state;
}
