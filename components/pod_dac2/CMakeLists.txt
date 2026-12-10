idf_component_register(
    SRCS "pod_dac2.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_driver_i2s esp_ringbuf espressif__esp-dsp
)
