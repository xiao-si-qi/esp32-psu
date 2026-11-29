# 可调电源桥接固件（ESP32-C3 + Modbus RTU/TTL）
#
# 固件版本号会写进 app 镜像描述，可通过 esp_app_get_description()->version 读取；
# 网页 /api/status 与 MQTT 的 agent_fw 都会显示它。发版时改这一行。
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

set(PROJECT_VER "0.1.0")

project(psu_bridge)
