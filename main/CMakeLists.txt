idf_component_register(SRCS "main.c"
                            "Task_rtos/app_state.c"
                            "Task_rtos/app_ringbuf.c"
                            "Task_rtos/net_server.c"
                            "Task_rtos/app_telemetry.c"
                            "Task_rtos/app_mqtt.c"
                            "hard_driven/driver_pms5003.c"
                            "hard_driven/driver_SHT40.c"
                            "hard_driven/driver_SCD40.c"
                       INCLUDE_DIRS "." "hard_driven" "Task_rtos"
                       EMBED_TXTFILES "web/index.html"
                       REQUIRES ssd1306 esp_driver_uart esp_driver_i2c driver
                                esp_wifi esp_netif esp_event nvs_flash
                                esp_http_server
                                mqtt)