#pragma once

#include "fwd.h"
#include "rule.h"

#include <stdbool.h>

void swallow_init(void);
void swallow_fini(void);

bool swallow_take(node_t *child, desktop_t *desk, const rule_consequence_t *rule);
void swallow_release(desktop_t *desk, node_t *child);
void swallow_forget(node_t *node);
