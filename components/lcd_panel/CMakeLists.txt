idf_component_register(SRCS "lcd_panel.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES board_lcd lcd_bus esp_lcd)
