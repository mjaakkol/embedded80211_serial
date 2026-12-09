/*
 * Copyright (c) 2025 Mikko Jaakkola
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

/*
 * USB ACM echo test app.
 *
 * Protocol (length-prefixed echo):
 * - The host sends a 4-byte big-endian length followed by that many data
 *   bytes.
 * - The device collects the entire payload before replying, then sends the
 *   same 4-byte length header followed by the payload (echo).
 * - When the device starts receiving a message (first byte), it starts a
 *   500 ms timer. If the entire message (header + payload) is not received
 *   before the timer expires, the device sends the literal string "ERROR"
 *   (5 bytes, no length header). The host knows it must stop sending the
 *   remaining data.
 *
 * The device assumes USB is always connected and uses no flow control, so it
 * does not check USB ACM / serial port readiness.
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <string.h>
#include <zephyr/logging/log.h>

extern int usbd_stack_init(void);
LOG_MODULE_REGISTER(usb_acm_echo, LOG_LEVEL_INF);

#define ECHO_MAX_PAYLOAD   4096
#define ECHO_RX_TIMEOUT_MS 500

static const struct device *const uart =
	DEVICE_DT_GET(DT_NODELABEL(cdc_serial_uart));

static uint8_t rx_buf[ECHO_MAX_PAYLOAD];
static uint8_t tx_buf[4 + ECHO_MAX_PAYLOAD];
static uint8_t header[4];
static uint32_t header_pos;
static uint32_t rx_expected;
static uint32_t rx_received;
static volatile bool rx_timed_out;

enum echo_state {
	ECHO_IDLE,
	ECHO_HEADER,
	ECHO_PAYLOAD,
};
static enum echo_state state;

static void rx_timeout_fn(struct k_timer *timer)
{
	ARG_UNUSED(timer);
	rx_timed_out = true;
}

static K_TIMER_DEFINE(rx_timer, rx_timeout_fn, NULL);

static void send_bytes(const uint8_t *data, size_t len)
{
	int written = uart_fifo_fill(uart, data, len);

	if (written < (int)len) {
		LOG_WRN("Partial TX: %d/%u bytes", written, (unsigned int)len);
	}
}

static void send_error(void)
{
	send_bytes((const uint8_t *)"ERROR", 5);
}

static void send_echo(uint32_t len)
{
	tx_buf[0] = (len >> 24) & 0xFF;
	tx_buf[1] = (len >> 16) & 0xFF;
	tx_buf[2] = (len >> 8) & 0xFF;
	tx_buf[3] = len & 0xFF;
	memcpy(&tx_buf[4], rx_buf, len);
	send_bytes(tx_buf, 4 + len);
}

static void echo_thread_fn(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	LOG_INF("USB ACM echo test ready (max payload %d, timeout %d ms)",
		ECHO_MAX_PAYLOAD, ECHO_RX_TIMEOUT_MS);

	while (true) {
		/* Timeout while receiving a message. */
		if (state != ECHO_IDLE && rx_timed_out) {
			rx_timed_out = false;
			state = ECHO_IDLE;
			k_timer_stop(&rx_timer);
			LOG_WRN("RX timeout: header %u/4, payload %u/%u",
				header_pos, rx_received, rx_expected);
			send_error();
			continue;
		}

		unsigned char c;
		int rc = uart_poll_in(uart, &c);
		if (rc < 0) {
			k_sleep(K_MSEC(1));
			continue;
		}

		switch (state) {
		case ECHO_IDLE:
			/* First byte of a new message: start the timer. */
			rx_timed_out = false;
			k_timer_start(&rx_timer, K_MSEC(ECHO_RX_TIMEOUT_MS),
				      K_NO_WAIT);
			header[0] = c;
			header_pos = 1;
			state = ECHO_HEADER;
			break;

		case ECHO_HEADER:
			header[header_pos++] = c;
			if (header_pos < 4) {
				break;
			}
			header_pos = 0;
			rx_expected = ((uint32_t)header[0] << 24) |
				      ((uint32_t)header[1] << 16) |
				      ((uint32_t)header[2] << 8) |
				      (uint32_t)header[3];
			if (rx_expected > ECHO_MAX_PAYLOAD) {
				LOG_WRN("Payload length %u exceeds max %d",
					rx_expected, ECHO_MAX_PAYLOAD);
				state = ECHO_IDLE;
				k_timer_stop(&rx_timer);
				send_error();
				break;
			}
			rx_received = 0;
			state = ECHO_PAYLOAD;
			break;

		case ECHO_PAYLOAD:
			rx_buf[rx_received++] = c;
			if (rx_received < rx_expected) {
				break;
			}
			/* Complete: stop the timer and echo back. */
			state = ECHO_IDLE;
			k_timer_stop(&rx_timer);
			send_echo(rx_expected);
			LOG_INF("Echoed %u bytes", rx_expected);
			break;
		}
	}
}

K_THREAD_DEFINE(echo_thread, 2048, echo_thread_fn, NULL, NULL, NULL,
		4, 0, 0);

int main(void)
{
	int err = usbd_stack_init();
	if (err) {
		return err;
	}

	if (!device_is_ready(uart)) {
		return -ENODEV;
	}
	uart_irq_rx_enable(uart);
	return 0;
}
