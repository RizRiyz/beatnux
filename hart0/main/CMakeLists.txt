idf_component_register(SRCS "main.c" "hart1.c" "link.c" "virtio.c" "net.c" "flash.c" "bt.c" "io.c" "hid.c" "usbh.c" "power.c"
                       INCLUDE_DIRS "." "../../include"
                       LDFRAGMENTS "linker.lf"
                       PRIV_REQUIRES board nvs_flash esp_blockdev bootloader_support bt esp_driver_gpio esp_driver_i2c wpa_supplicant esp_wifi esp_event esp_timer vfs heap fatfs esp_partition esp_psram esp_hw_support esp_rom hal soc spi_flash)
# the cache error panic prints the cache's fail registers (main.c)
target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_cache_err_get_panic_info")
