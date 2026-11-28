/*
 * Minimal UART hardware test.
 * Directly writes to UART0 via uart_poll_out() — no console, no shell,
 * no RTT, no logging. If this produces output on the J-Link virtual COM
 * port, the UART hardware path works and the problem is in the console
 * subsystem. If not, the UART hardware/bridge path is broken.
 */
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/devicetree.h>

int main(void)
{
	const struct device *const uart =
		DEVICE_DT_GET(DT_CHOSEN(zephyr_console));

	if (!device_is_ready(uart)) {
		/* UART not ready — spin forever (no console to report it) */
		while (true) {
			k_sleep(K_SECONDS(1));
		}
	}

	/* Direct UART write */
	const char msg[] = "\r\nUART-HW-TEST-OK\r\n";
	for (size_t i = 0; i < sizeof(msg) - 1; i++) {
		uart_poll_out(uart, msg[i]);
	}

	/* Keep writing periodically so we can catch it from the host */
	while (true) {
		k_sleep(K_SECONDS(2));
		const char tick[] = "\r\nTICK\r\n";
		for (size_t i = 0; i < sizeof(tick) - 1; i++) {
			uart_poll_out(uart, tick[i]);
		}
	}
	return 0;
}
