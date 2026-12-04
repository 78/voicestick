# C3-local variant of espressif/adc_battery_estimation 0.3.0.
# The estimator retains its calibration and filter history between ADC sessions.
idf_component_register(SRCS "adc_battery_estimation.c"
                       INCLUDE_DIRS include
                       REQUIRES esp_adc esp_timer)
