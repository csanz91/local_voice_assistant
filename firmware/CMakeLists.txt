cmake_minimum_required(VERSION 3.16)
# The firmware version (esp_app_desc, the MQTT "version" topic and OTA) comes
# from version.txt: bump it for every OTA release; the upload uses the same string.
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(chasqui)
