#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <string.h>
#include <stdio.h>
#include <cJSON.h> 
#include <esp_log.h>

#include "save_to_nvs.h"

nvs_handle_t my_nvs_handle_json;

void parse_json(const char* json_str) {
    cJSON *root = cJSON_Parse(json_str);
    if (root == NULL) {
        ESP_LOGE("JSON", "Error parsing JSON");
        return;
    }
}