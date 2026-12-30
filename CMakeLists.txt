if(CONFIG_ZMK_DETENT_ENCODER)
  zephyr_library()
  zephyr_library_sources(drivers/sensor/detent_encoder/detent_encoder.c)
endif()
