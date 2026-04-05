#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs_flash.h>
#include <nvs.h>
#include <esp_log.h>
#include <string.h>


#include "save_to_nvs.h"

void init_nvs() {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
}


esp_err_t save_text_to_nvs(const char* namespace, const char* key, const char* text) {
    if (!namespace || !key || !text) return ESP_ERR_INVALID_ARG;

    nvs_handle_t handle;
    esp_err_t err = nvs_open(namespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGE("NVS", "Không mở được namespace '%s': %s", namespace, esp_err_to_name(err));
        return err;
    }

    err = nvs_set_str(handle, key, text);
    if (err != ESP_OK) {
        ESP_LOGE("NVS", "Lưu key '%s' thất bại: %s", key, esp_err_to_name(err));
        nvs_close(handle);
        return err;
    }

    err = nvs_commit(handle);
    if (err != ESP_OK) {
        ESP_LOGE("NVS", "Commit thất bại: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI("NVS", "Đã lưu [%s/%s] = '%s'", namespace, key, text);
    }

    nvs_close(handle);
    return err;
}
char* read_text_from_nvs(const char* namespace, const char* key) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(namespace, NVS_READONLY, &handle);
    if (err != ESP_OK) return NULL;

    size_t required_size;
    err = nvs_get_str(handle, key, NULL, &required_size);
    if (err != ESP_OK) {
        nvs_close(handle);
        return NULL;
    }

    char* text = malloc(required_size);
    if (text) {
        err = nvs_get_str(handle, key, text, &required_size);
        if (err != ESP_OK) {
            free(text);
            text = NULL;
        }
    }

    nvs_close(handle);
    return text;
}
//nvs_erase_all(my_handle_t)
//nvs_erase_key(my_handle_t, key)
//nvs_commit(my_handle_t) - sau khi xóa cần commit để xác nhận thay đổi


