idf_component_register(
    SRCS "uc8279_fast.c" "gt911_touch.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_driver_spi esp_driver_i2c esp_driver_gpio esp_timer esp_hw_support
)
