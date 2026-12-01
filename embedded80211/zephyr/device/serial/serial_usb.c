#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/logging/log.h>

#include <embedded80211/serial.h>
#include <embedded80211/multiplexer.h>

LOG_MODULE_REGISTER(serial_usb, LOG_LEVEL_INF);

#define UART_DEVICE_NODE DT_NODELABEL(cdc_serial_uart)

const struct device *const cdc_acm_dev = DEVICE_DT_GET(UART_DEVICE_NODE);

static bool usb_connected = false;
static struct serial_config config_serial = {
    .serial_dev = (const struct device*) cdc_acm_dev,
};

static uint8_t rx_buffer[CONFIG_UART_RX_BUFFER_SIZE];

/*
 * Deferred UART init: initialize_uart() calls uart_irq_rx_enable() which
 * arms the CDC ACM bulk OUT endpoint.  If this happens before the host
 * completes USB enumeration (SET_CONFIGURATION), the control-transfer
 * data phase is disrupted and enumeration fails.  Delay the RX-interrupt
 * enable until a few seconds after boot, by which time enumeration is
 * done (or no host is attached, in which case the arming is harmless).
 */
#define USB_SERIAL_INIT_DELAY_MS 3000

static void deferred_uart_init(struct k_work *work)
{
    ARG_UNUSED(work);
    initialize_uart(&config_serial);
    LOG_INF("USB CDC ACM RX interrupts enabled (deferred)");
}

static K_WORK_DELAYABLE_DEFINE(deferred_uart_work, deferred_uart_init);

static int init_serial_usb(void)
{
    if (!device_is_ready(cdc_acm_dev)) {
        LOG_ERR("CDC ACM device not found or not ready!");
        return -ENODEV;
    }

    usb_connected = true;
    LOG_INF("USB CDC ACM backend registered (RX init deferred %d ms)",
            USB_SERIAL_INIT_DELAY_MS);

    ring_buf_init(&config_serial.rx_ringbuf, sizeof(rx_buffer), rx_buffer);

    (void)serial_mux_register_interface(SERIAL_MUX_IFACE_USB,
                                        cdc_acm_dev,
                                        &config_serial);

    k_work_schedule(&deferred_uart_work, K_MSEC(USB_SERIAL_INIT_DELAY_MS));
    return 0;
}

SYS_INIT(init_serial_usb, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);