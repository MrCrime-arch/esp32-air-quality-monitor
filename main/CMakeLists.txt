idf_component_register(SRCS "main.c" 
                            "hard_driven/driver_pms5003.c"
                            "hard_driven/driver_SHT40.c"
                       INCLUDE_DIRS "." "hard_driven"
                       REQUIRES ssd1306 esp_driver_uart esp_driver_i2c driver)