# The USB keyboard driver only with its feature (main/Kconfig.projbuild). esp_tinyusb is always a requirement (the
# requirement list can't depend on the config); without usbkbd.c nothing calls it, so it isn't linked.
set(srcs "board.c" "keyboard.c" "boarddrv.c" "boardwatch.c")
if(CONFIG_BEAT_USB_KEYBOARD)
    list(APPEND srcs "usbkbd.c")
endif()
idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES esp_driver_gpio esp_driver_spi esp_driver_ledc esp_driver_i2c esp_adc esp_lcd
                                     esp_timer fatfs sdmmc esp_driver_sdspi esp_driver_i2s esp_hw_support esp_hal_ana_conv esp_pm nvs_flash esp_system
                                     espressif__esp_tinyusb)
