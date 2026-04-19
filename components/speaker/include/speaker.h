#ifndef SPEAKER_H
#define SPEAKER_H

#include <stdio.h>
#include <stdlib.h>
#include <driver/i2s_std.h>
#include <minimp3.h>
#include "save_to_nvs.h"

extern bool unknown_question;

void i2s_init(void);
i2s_chan_handle_t speaker_get_rx_channel(void);
void speaker_init_stream(void);
void speaker_feed_pcm(const uint8_t *data, size_t len);
void speaker_start_gemini_stream(void);
void speaker_stop_gemini_stream(void);
void speak_vietnamese(const char *text);
void speaker_task(void *pvParameters);
void response(char *text);
void learning_new_response(const char *text);
#endif