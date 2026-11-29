/*
 * Copyright (c) 2025 Mikko Jaakkola
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

/*
 * USB device stack (Zephyr USB Next) initialization for the USB ACM echo
 * test app.
 *
 * Mirrors the module's embedded80211/zephyr/device/serial/usbd_init.c and the
 * Zephyr reference (zephyr/subsys/usb/device_next/app/cdc_acm_serial.c) so the
 * main project can reuse the same setup once it is validated here.
 *
 * Bring-up notes:
 * - The device code triple (0xEF, 0x02, 0x01) matches Zephyr's CDC-ACM
 *   samples for multi-interface / IAD enumeration.
 * - UDC readiness is checked before enabling so a missing or misconfigured
 *   devicetree overlay is easy to diagnose.
 * - A negative return from usbd_stack_init() aborts this SYS_INIT without
 *   halting the kernel; the echo thread in main.c then sees the CDC-ACM
 *   device as not ready and reports it.
 * - VID/PID 0x2FE3/0x0001 is the Zephyr Project test vendor ID; replace with
 *   a licensed VID/PID and product/manufacturer strings before release.
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(usbd_app_init, CONFIG_USBD_LOG_LEVEL);

/* Temporary USB VID/PID for testing (Zephyr Project vendor ID). */
#define USB_DEVICE_VID 0x2FE3
#define USB_DEVICE_PID 0x0001

USBD_DEVICE_DEFINE(usb_acm_test_usbd,
		   DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)),
		   USB_DEVICE_VID, USB_DEVICE_PID);

USBD_DESC_LANG_DEFINE(usbd_lang);
USBD_DESC_MANUFACTURER_DEFINE(usbd_mfr, "Test Vendor");
USBD_DESC_PRODUCT_DEFINE(usbd_product, "USB ACM Echo Test");
IF_ENABLED(CONFIG_HWINFO, (USBD_DESC_SERIAL_NUMBER_DEFINE(usbd_sn)));

USBD_DESC_CONFIG_DEFINE(usbd_fs_cfg_desc, "FS Configuration");
USBD_CONFIGURATION_DEFINE(usbd_fs_config, 0, 125, &usbd_fs_cfg_desc);

static int usbd_stack_init(void)
{
	const struct device *const udc = DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0));
	int err;

	/* Check UDC readiness before enabling so a missing/misconfigured
	 * devicetree overlay is easy to diagnose.
	 */
	if (!device_is_ready(udc)) {
		LOG_ERR("UDC device %s is not ready", udc->name);
		return -ENODEV;
	}
	LOG_INF("UDC device %s is ready", udc->name);

	err = usbd_add_descriptor(&usb_acm_test_usbd, &usbd_lang);
	if (err) {
		LOG_ERR("Failed to add language descriptor (%d)", err);
		return err;
	}

	err = usbd_add_descriptor(&usb_acm_test_usbd, &usbd_mfr);
	if (err) {
		LOG_ERR("Failed to add manufacturer descriptor (%d)", err);
		return err;
	}

	err = usbd_add_descriptor(&usb_acm_test_usbd, &usbd_product);
	if (err) {
		LOG_ERR("Failed to add product descriptor (%d)", err);
		return err;
	}

	IF_ENABLED(CONFIG_HWINFO, (
		err = usbd_add_descriptor(&usb_acm_test_usbd, &usbd_sn);
	))
	if (err) {
		LOG_ERR("Failed to add serial number descriptor (%d)", err);
		return err;
	}

	err = usbd_add_configuration(&usb_acm_test_usbd, USBD_SPEED_FS,
				     &usbd_fs_config);
	if (err) {
		LOG_ERR("Failed to add configuration (%d)", err);
		return err;
	}

	/*
	 * Register the first zephyr,cdc-acm-uart instance ("cdc_acm_0").
	 * That is the cdc_serial_uart node in app.overlay, which main.c uses
	 * as the echo data channel.
	 */
	err = usbd_register_class(&usb_acm_test_usbd, "cdc_acm_0",
				  USBD_SPEED_FS, 1);
	if (err) {
		LOG_ERR("Failed to register CDC ACM class (%d)", err);
		return err;
	}

	err = usbd_device_set_code_triple(&usb_acm_test_usbd, USBD_SPEED_FS,
					  USB_BCC_MISCELLANEOUS, 0x02, 0x01);
	if (err) {
		LOG_ERR("Failed to set code triple (%d)", err);
		return err;
	}

	err = usbd_init(&usb_acm_test_usbd);
	if (err) {
		LOG_ERR("Failed to initialize USB device stack (%d)", err);
		return err;
	}

	err = usbd_enable(&usb_acm_test_usbd);
	if (err) {
		LOG_ERR("Failed to enable USB device stack (%d)", err);
		return err;
	}

	LOG_INF("USB device stack enabled (VID 0x%04X, PID 0x%04X)",
		USB_DEVICE_VID, USB_DEVICE_PID);
	return 0;
}

SYS_INIT(usbd_stack_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
