idf_component_register(SRCS stream_player.c decoder.c indexed.c dsp.c voice_prompts.c INCLUDE_DIRS include REQUIRES audio_codec audio_bus board_audio esp_http_client mbedtls esp_timer wifi_manager)
