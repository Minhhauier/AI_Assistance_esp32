#ifndef SAVE_TO_NVS_H
#define SAVE_TO_NVS_H

#include <nvs_flash.h>
#include <nvs.h>

void init_nvs();
esp_err_t save_text_to_nvs(const char* namespace, const char* key, const char* text);
char* read_text_from_nvs(const char* namespace, const char* key);
void parse_json(const char* json_str);

#endif