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
 * works from any thread context.  However, the CDC-ACM bulk OUT
 * endpoint must be armed by calling uart_irq_rx_enable(), which
 * triggers cdc_acm_rx_enable() → rx_fifo_work → usbd_ep_enqueue().
 * Without this, the USB stack never enqueues an RX transfer and the
 * ring buffer that the polling loop reads from is never filled.
 *
 * initialize_uart() creates the RX thread and registers the UART IRQ
 * callback.  Calling it during SYS_INIT (before USB enumeration)
 * disrupts the control-transfer data phase.  It must be called after
 * enumeration completes, which is why serial_usb_deferred_init() is
 * called from main() after a 3 s delay.
 */
void serial_usb_deferred_init(void)
{

    if (!device_is_ready(cdc_acm_dev)) {
        LOG_ERR("CDC ACM device not ready at deferred init!");
        return;
    }


    usb_connected = true;
    ring_buf_init(&config_serial.rx_ringbuf, sizeof(rx_buffer), rx_buffer);

    (void)serial_mux_register_interface(SERIAL_MUX_IFACE_USB,
                                        cdc_acm_dev,
                                        &config_serial);


    initialize_uart(&config_serial, false);
    /* Arm the CDC-ACM bulk OUT endpoint so the USB stack enqueues
     * RX transfers and fills the ring buffer that the polling loop
     * in serial_rx_thread_fn reads from. */
    uart_irq_rx_enable(cdc_acm_dev);
    LOG_INF("USB CDC ACM serial RX thread started (polling mode)");

}

static int init_serial_usb(void)
{
    /*
     * At SYS_INIT time the CDC-ACM device is not yet ready (USB
     * enumeration has not completed).  The ring buffer and mux
     * registration are deferred to serial_usb_deferred_init(),
     * which is called from main() after enumeration.
     */
    LOG_INF("USB CDC ACM backend deferred (will init after enumeration)");
    return 0;
}

SYS_INIT(init_serial_usb, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
