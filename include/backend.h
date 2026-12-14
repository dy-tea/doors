#pragma once

#include "input/seat.h"

void backend_init(void);
void backend_fini(void);

// advertise the input kinds the seat currently has
void seat_update_capabilities(const seat_t *seat);
