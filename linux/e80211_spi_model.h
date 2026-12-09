/* SPDX-License-Identifier: GPL-2.0 */
/*
 * SPI host-transaction model backend (M5). See e80211_spi_model.c.
 *
 * Models an SPI slave whose device->host data the *master* clocks out: a
 * length-discovery transfer reads the frame length, then a clocked data
 * transfer reads that many bytes, with CS held across both phases. As with
 * the SDIO model, nothing is delivered until the host runs a read transaction,
 * so a frame pending with no application TX in flight is still delivered once
 * the host reads. The model wraps the shared e80211_simdev peer so the SPI and
 * SDIO backends run one identical link-engine test suite.
 */
#ifndef E80211_SPI_MODEL_H
#define E80211_SPI_MODEL_H

#include "e80211_types.h"
#include "e80211_transport.h"
#include "e80211_simdev.h"

struct e80211_spi_model;

struct e80211_spi_model *e80211_spi_model_create(void);
void e80211_spi_model_destroy(struct e80211_spi_model *m);
struct e80211_transport *e80211_spi_model_transport(struct e80211_spi_model *m);

/* The wrapped device peer. Tests drive handshake / response / error
 * injection / unsolicited delivery / TX capture through it exactly as for the
 * SDIO model and the M1 mock — this is what makes the test suite identical
 * across backends. */
struct e80211_simdev *e80211_spi_model_dev(struct e80211_spi_model *m);

/* Model unexpected device removal (unplug / CS stuck): subsequent
 * submissions fail and the link is reported down. */
void e80211_spi_model_remove(struct e80211_spi_model *m);

#endif /* E80211_SPI_MODEL_H */
