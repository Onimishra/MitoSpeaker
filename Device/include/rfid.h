// rfid.h — public API for the RFID actor.
//
// Owns the RC522 reader on SPI3. Publishes MSG_RFID_CARD_INSERTED / REMOVED
// on the bus when cards enter or leave the reader's field, carrying the
// UID bytes in msg_t.payload.card.
//
// This actor is a thin translator over the abobija/rc522 library's event
// stream; it has no substates of its own. The library owns the PICC state
// machine (IDLE → READY → ACTIVE → HALT → IDLE) and we surface the two
// transitions that matter to the rest of the system.
#pragma once

#include "esp_err.h"

esp_err_t rfid_start(void);
