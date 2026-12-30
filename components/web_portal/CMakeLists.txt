idf_component_register(
    SRCS web_portal.c
    INCLUDE_DIRS "include"
    EMBED_TXTFILES "index.html"
    REQUIRES esp_http_server wifi_manager stream_player ui_player board_qma6100p lwip json
)
