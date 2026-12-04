# The application lives in Zig (app.zig). placeholder.c keeps the component
# non-empty for ESP-IDF; cmake/zig.cmake compiles app.zig and links app_main.
# live_peer.c is the direct GPT-Live WebRTC client (profile mode gpt_live):
# one esp_peer connection, no LiveKit room.
# device_mqtt.c is the IotCloud MQTT connection (presence, reminders, OTA requests);
# announce.c plays spoken reminders (one HTTPS GET); ota.c installs firmware updates
# (esp_https_ota, pinned certs/ota_iotcloud_es.pem, bootloader rollback).
# session_http.c is a small C shim so Zig avoids binding esp_http_client_config_t.
# provisioning.c backs WiFi with NVS + a USB-serial config receiver.
# abi_check.c is compile-time only: it _Static_asserts the real C layouts
# against the literals csdk.zig asserts in Zig (keep both in sync). It is the only
# TU that actually #includes the media headers csdk.zig otherwise binds via externs,
# so main must REQUIRE av_render + esp_capture here. esp_lcd is pulled only because
# av_render's public av_render_default.h includes esp_lcd_panel_ops.h (esp_lcd is its
# PRIV_REQUIRES upstream — a public header leaking a private dep); nothing else uses it.
idf_component_register(
    SRCS "placeholder.c" "provisioning.c" "provisioning_config.c" "profiles.c" "syslog_sink.c" "coredump_report.c" "abi_check.c" "session_http.c" "live_peer.c" "announce.c" "device_mqtt.c" "ota.c"
    INCLUDE_DIRS "."
    REQUIRES livekit__livekit espressif__esp_peer tempotian__media_lib_sal esp_timer espressif__esp_codec_dev espressif__esp_capture tempotian__av_render esp_lcd esp_driver_i2c esp_driver_i2s bootloader_support nvs_flash esp_netif esp_wifi esp_event esp_http_client json esp_driver_usb_serial_jtag mww lwip espcoredump mbedtls esp_app_format mqtt app_update esp_https_ota
    EMBED_TXTFILES "certs/ota_iotcloud_es.pem"
)

include("${CMAKE_SOURCE_DIR}/cmake/zig.cmake")
