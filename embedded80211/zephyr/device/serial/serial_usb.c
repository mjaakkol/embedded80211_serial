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
 * The serial RX thread polls via uart_poll_in() (see serial.c), which
 * works from any thread context and does not require
 * uart_irq_rx_enable().  The CDC-ACM bulk OUT endpoint is armed by the
 * USB stack during enumeration.
 *
 * initialize_uart() creates the RX thread and registers the UART IRQ
 * callback.  Calling it during SYS_INIT (before USB enumeration)
 * disrupts the control-transfer data phase.  It must be called after
 * enumeration completes, which is why serial_usb_deferred_init() is
 * called from main() after a 3 s delay.
 */
void serial_usb_deferred_init(void)
{
    initialize_uart(&config_serial, false);
    LOG_INF("USB CDC ACM serial RX thread started (polling mode)");
}

static int init_serial_usb(void)
{
    if (!device_is_ready(cdc_acm_dev)) {
        LOG_ERR("CDC ACM device not found or not ready!");
        return -ENODEV;
    }

    usb_connected = true;
    LOG_INF("USB CDC ACM backend registered (deferred init pending)");

    ring_buf_init(&config_serial.rx_ringbuf, sizeof(rx_buffer), rx_buffer);

    (void)serial_mux_register_interface(SERIAL_MUX_IFACE_USB,
                                        cdc_acm_dev,
                                        &config_serial);

    return 0;
}

SYS_INIT(init_serial_usb, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
