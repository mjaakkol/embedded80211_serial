#
# USB CDC-ACM console + shell test project.
#
# Minimal, known-good USB device image used to validate that the nRF7002 DK's
# USB hardware path (J3 connector -> nRF5340 USBD) enumerates and carries a
# serial console. If this image enumerates on the host, the USB HW is good and
# any enumeration failure in the main firmware is a firmware/config issue. If
# this image also fails to enumerate, the board's USB path is the problem.
#
cmake_minimum_required(VERSION 3.20.5)
cmake_policy(SET CMP0057 NEW)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(usb_acm_test)

target_sources(app PRIVATE src/main.c)
