/* SPDX-License-Identifier: GPL-2.0 */
/*
 * SDIO host-transaction model backend (M5). See e80211_sdio_model.c.
 *
 * Models an SDIO function whose device->host data arrives in a block FIFO
 * that the *host* drains — the inverse of the byte-stream transports (UART,
 * USB), where the device pushes bytes. Here nothing is delivered until the
 * host controller runs a read transaction, so a frame that is pending with
 * no application TX in flight is still delivered once the host reads. The
 * model wraps the shared e80211_simdev peer, so the SDIO and SPI backends
 * run one identical link-engine test suite.
 */
#ifndef E80211_SDIO_MODEL_H
#define E80211_SDIO_MODEL_H

#include "e80211_types.h"
#include "e80211_transport.h"
#include "e80211_simdev.h"

struct e80211_sdio_model;

/* Host read-window behaviour over the device FIFO:
 *  FIXED        - each host read transaction moves one block window; a
 *                 frame spanning several blocks needs several reads.
 *  INCREMENTING - the read window advances over all currently valid FIFO
 *                 bytes in one transaction. */
enum e80211_sdio_window {
	E80211_SDIO_WIN_FIXED = 0,
	E80211_SDIO_WIN_INCREMENTING,
};

struct e80211_sdio_model *e80211_sdio_model_create(void);
void e80211_sdio_model_destroy(struct e80211_sdio_model *m);
struct e80211_transport *e80211_sdio_model_transport(struct e80211_sdio_model *m);

/* The wrapped device peer. Tests drive handshake / response / error
 * injection / unsolicited delivery / TX capture through it exactly as for
 * the SPI model and the M1 mock — this is what makes the test suite
 * identical across backends. */
struct e80211_simdev *e80211_sdio_model_dev(struct e80211_sdio_model *m);

/* SDIO geometry / behaviour (call before create-time use). */
void e80211_sdio_model_set_block_size(struct e80211_sdio_model *m, size_t blk);
void e80211_sdio_model_set_window(struct e80211_sdio_model *m,
				  enum e80211_sdio_window w);

/* Model unexpected device removal (unplug): subsequent submissions fail and
 * the link is reported down, distinct from a clean stop()/release. */
void e80211_sdio_model_remove(struct e80211_sdio_model *m);

#endif /* E80211_SDIO_MODEL_H */
