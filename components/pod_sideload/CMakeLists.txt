idf_component_register(
    SRCS "pod_sideload.c"
    INCLUDE_DIRS "include"
    REQUIRES app_update esp_partition esp_app_format soc esp_system
)
