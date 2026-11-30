#
# USB ACM echo test app.
#
# Minimal, known-good USB device image used to validate that the nRF7002 DK's
# USB hardware path (target USB connector -> nRF5340 USBD) enumerates and
# carries a length-prefixed echo protocol. If this image enumerates on the
# host and echoes data, the USB HW + stack are good and any enumeration
# failure in the main firmware is a firmware/config issue.
#
cmake_minimum_required(VERSION 3.20.5)
cmake_policy(SET CMP0057 NEW)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(usb_acm_test)

target_sources(app PRIVATE
	src/main.c
	${CMAKE_CURRENT_SOURCE_DIR}/../embedded80211/zephyr/device/serial/usbd_init.c
)
