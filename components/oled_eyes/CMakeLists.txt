idf_component_register(SRCS "oled_eyes.c"
                    INCLUDE_DIRS "include"
                    REQUIRES
                        esp_driver_i2c
                        driver
                        esp_common
                        freertos
                        log)
