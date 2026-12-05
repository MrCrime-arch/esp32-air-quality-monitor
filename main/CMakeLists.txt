idf_component_register(SRCS "main.c"
                            "Task_rtos/app_state.c"
                            "hard_driven/driver_pms5003.c"
                            "hard_driven/driver_SHT40.c"
                            "hard_driven/driver_SCD40.c"
                       INCLUDE_DIRS "." "hard_driven" "Task_rtos"
                       REQUIRES ssd1306 esp_driver_uart esp_driver_i2c driver)