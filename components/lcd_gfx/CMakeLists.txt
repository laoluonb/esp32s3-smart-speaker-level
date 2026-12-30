idf_component_register(SRCS "lcd_gfx.c" "font5x7.c" "font16.c"
                       INCLUDE_DIRS "include"
                       REQUIRES lcd_panel
                       EMBED_FILES "font16.bin"
                       PRIV_REQUIRES heap)
