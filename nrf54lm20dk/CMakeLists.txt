#
# Copyright (c) 2025 Mikko Jaakkola
#
# SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
#

cmake_minimum_required(VERSION 3.20.5)
cmake_policy(SET CMP0057 NEW)

# Register the embedded80211 common link protocol library as an out-of-tree
# Zephyr module so its sources are compiled and linked into the image.
# Must be set before find_package(Zephyr) so the module is discovered during
# Zephyr's kernel-mode build configuration.
set(ZEPHYR_EXTRA_MODULES ${CMAKE_CURRENT_SOURCE_DIR}/../embedded80211)

# nRF7002 EB II shield (Wi-Fi 6 companion IC) plugged into the nRF54LM20 DK
# expansion header (P17). The shield provides the nRF7002 over SPI and the
# coexistence pins. Must be set before find_package(Zephyr).
set(SHIELD nrf7002eb2)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})

project(embedded80211_serial)

target_include_directories(app PUBLIC
	${ZEPHYR_BASE}/subsys/net/ip
	${CMAKE_CURRENT_SOURCE_DIR}/../embedded80211/zephyr/include
)

target_sources(app PRIVATE
	src/main.c
)
