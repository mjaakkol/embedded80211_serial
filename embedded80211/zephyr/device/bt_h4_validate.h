/*
 * bt_h4_validate.h - pure H4 packet length validation for the HCI proxy.
 *
 * Host -> device HCI frames carry exactly one raw H4 packet (the type
 * byte is part of the frame payload). The layout follows the Bluetooth
 * Core specification (Vol 2, Part D/H) and matches what the Linux host
 * H4 assembler emits (linux/e80211_h4_asm.h):
 *
 *   CMD (0x01): type(1) | opcode(2 LE) | plen(1) | params        -> 4 + plen
 *   ACL (0x02): type(1) | handle/flags(2 LE) | dlen(2 LE) | payload -> 5 + dlen
 *
 * Any other packet type (SCO, EVT, ISO, unknown) is rejected: the proxy
 * only forwards host CMD/ACL packets to the controller.
 *
 * Pure logic (no Zephyr dependencies): shared by the device firmware
 * (bt_proxy.c) and the test harness (tests/bt_h4_validate_test.c).
 */
#ifndef _BT_H4_VALIDATE_H_
#define _BT_H4_VALIDATE_H_

#include <stddef.h>
#include <stdint.h>

#define BT_H4_CMD 0x01 /* HCI Command packet */
#define BT_H4_ACL 0x02 /* HCI ACL Data packet */
/**
 * @brief Validate a complete H4 packet (type byte included).
 *
 * @param pkt Packet buffer; pkt[0] is the H4 type byte.
 * @param len Total packet length in bytes (>= 1).
 * @return 0 if well formed, -EINVAL if truncated or inconsistent.
 */
int bt_h4_validate(const uint8_t *pkt, size_t len);

#endif /* _BT_H4_VALIDATE_H_ */