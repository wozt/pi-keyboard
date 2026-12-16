#ifndef PK_BT_H
#define PK_BT_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/* bt-pico transport: serves the composite hid device over the pico w's
 * cyw43439 (spi-connected — much faster than the zero's mini-uart bt).
 * armed/disarmed by the zero through PK_MSG_BT_UP/DOWN. reports arrive
 * as PK_MSG_BT_HID [report id][report bytes] and are forwarded on the
 * hid interrupt channel. */

void pk_bt_init(void);
void pk_bt_up(const char *seed, const char *name, const char *target);
void pk_bt_down(void);
void pk_bt_pair(uint8_t seconds);
void pk_bt_lkey(const uint8_t *addr_key_type, size_t len);  /* [6][16][1] push */
void pk_bt_tlv(const uint8_t *record, size_t len);          /* [tag u32][data] restore */
void pk_bt_recover(uint8_t mode);  /* 0 HCI Reset, 1 CYW43 power-cycle + reinit */
void pk_bt_gpcount(uint8_t n);     /* gamepad slots to expose (report map) */
void pk_bt_hid(uint8_t report_id, const uint8_t *data, size_t len);
bool pk_bt_connected(void);
bool pk_bt_armed(void);
void pk_bt_poll(void);
void pk_bt_core1_step(void);   /* core1 only: drain commands + cyw43 poll */
uint8_t pk_bt_state_diag(void); /* packed diag byte for GET_STATUS */
uint8_t pk_bt_ring_diag(void);  /* cmd ring head/tail for GET_STATUS */
void pk_bt_conn_diag(uint8_t out[10]); /* conn/recovery diag for GET_STATUS */
uint8_t pk_bt_adv_diag(void);       /* last gap_* return codes */
uint8_t pk_bt_adv_calls_diag(void); /* advertisements_on invocations */
void pk_bt_tlv_diag(uint8_t out[4]); /* db/queue/send/drop counters */
uint8_t pk_bt_tlv_applied_diag(void); /* restore records processed */
void pk_bt_hid_diag(uint8_t out[2]);   /* att notify ok / fail counters */

#endif
