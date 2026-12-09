/* SPDX-License-Identifier: GPL-2.0 */
#ifndef E80211_MODEL_TEST_H
#define E80211_MODEL_TEST_H

/* Run the M5 transport-model self-test suite (SDIO/SPI host-transaction
 * models over the shared simdev peer). Returns the number of failures;
 * invoked at module load with `selftest=1`. */
int e80211_model_selftest(void);

#endif /* E80211_MODEL_TEST_H */
