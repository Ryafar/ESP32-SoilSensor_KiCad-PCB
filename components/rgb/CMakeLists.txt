idf_component_register(SRCS "rgb.c"
                       INCLUDE_DIRS "include"
                       REQUIRES espressif__led_strip
                       PRIV_REQUIRES esp_driver_gpio)
