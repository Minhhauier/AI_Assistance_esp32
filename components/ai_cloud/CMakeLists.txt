idf_component_register(SRCS "ai_cloud.c"
                    INCLUDE_DIRS "include"
                    REQUIRES
                        mic_stt_local
                        json
                        esp_http_client
                       # esp_log
                     )