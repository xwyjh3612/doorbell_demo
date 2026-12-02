set(voice_sources "main.cpp" "board.c" "media_sys.c" "webrtc_mqtt.c" "mqtt_signaling.cpp" "app_config.c"
 "server_provisioning.cpp" "server_provisioning_ble.cpp" "door_bell_audio.c" "otaupgrade.cpp" "latest_pcm_audio_src.cpp")
if(CONFIG_VOICE_WIFI_TRANSPORT)
    list(APPEND voice_sources "voice_wifi.cpp" "voice_wifi_signaling.cpp")
    set(voice_net_dependencies esp_http_server esp_http_client mqtt)
else()
    list(APPEND voice_sources "network_4g.cpp" "ml307_udp_socket.cc")
endif()
if(CONFIG_VOICE_RADAR_ENABLE)
    list(APPEND voice_sources "radar_presence.c" "radar_telemetry.cpp")
endif()
if(CONFIG_VOICE_POWER_MONITOR_ENABLE)
    list(APPEND voice_sources "power_monitor.cpp")
endif()
if(CONFIG_VOICE_STATUS_INDICATOR_ENABLE)
    list(APPEND voice_sources "status_indicator.cpp")
endif()
if(CONFIG_VOICE_ML307_USB_OBSERVER)
    list(APPEND voice_sources "ml307_usb_observer.c")
endif()
if(CONFIG_VOICE_HELP_KEYWORD_PREVIEW)
    list(APPEND voice_sources "help_keyword.cpp")
    set(voice_help_prompt "help_confirm.aac")
endif()
idf_component_register(SRCS ${voice_sources}
                       EMBED_TXTFILES "ring.aac" "outgoing.aac" "open.aac" "join.aac"
                       EMBED_FILES "outgoing_intro.aac" "connected_tone.pcm" ${voice_help_prompt}
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES ${voice_net_dependencies})
if(CONFIG_VOICE_WIFI_TRANSPORT)
    # Wrap the actual native sockets used by the prebuilt Wi-Fi peer agent.
    target_sources(${COMPONENT_LIB} PRIVATE "voice_wifi_ice.cpp")
    target_link_libraries(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=udp_socket_recvfrom_nowait" "-Wl,--wrap=udp_socket_close" "-Wl,--wrap=udp_socket_sendto"
        "-Wl,-u,__wrap_udp_socket_recvfrom_nowait" "-Wl,-u,__wrap_udp_socket_close" "-Wl,-u,__wrap_udp_socket_sendto")
endif()
