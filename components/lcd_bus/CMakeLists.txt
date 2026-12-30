idf_component_register(SRCS "lcd_bus.c"
                       INCLUDE_DIRS "include"
                       REQUIRES board_lcd esp_lcd esp_driver_spi
                       PRIV_REQUIRES freertos)
