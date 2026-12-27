#pragma once

#include "types.h"

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/box.h>

struct transaction_inst_t {
	struct transaction_t *transaction;
	struct node_t *node;
	struct wl_list link; // transaction_t::instructions

	// saved state
	struct wlr_box rectangle;
	double split_ratio;
	int split_type; // split_type_t
	bool hidden;

	int state; // client_state_t
	struct wlr_box tiled_rectangle;
	struct wlr_box floating_rectangle;
	struct wlr_box content_rect;
	struct wlr_box previous_tiled_rectangle;
	uint32_t serial;
	bool waiting;
	bool applied;
	bool server_request;
	bool require_geometry_match;
};

typedef struct transaction_t {
	struct wl_event_source *timer;
	struct wl_list instructions;
	size_t num_waiting, num_configures;
	struct timespec commit_time;
} transaction_t;

typedef struct {
	size_t commits; // transactions committed since startup
	size_t timeouts; // transactions that timed out waiting for clients
	size_t pending; // instructions in the transaction in flight
	size_t waiting; // of those, still waiting for a configure
} transaction_stats_t;

/**
 * Counters for the status document.
 */
void transaction_stats(transaction_stats_t *out);

/**
 * Find all dirty nodes, create and commit a transaction containing them,
 * and unmark them as dirty.
 */
void transaction_commit_dirty(void);

/**
 * Same as transaction_commit_dirty, but signalling that this is a
 * client-initiated change that has already taken effect.
 */
void transaction_commit_dirty_client(void);

/**
 * Whether a layout change for this node has been committed but not applied yet.
 */
bool transaction_layout_pending(node_t *node);

/**
 * Whether a committed transaction is still waiting for clients.
 */
bool transaction_is_pending(void);

/**
 * Whether this commit's configure serial answers a configure the transaction
 * is currently waiting on.
 */
bool transaction_view_acks_configure(view_t *view, uint32_t serial);

/**
 * Notify the transaction system that a view is ready for the new layout.
 * When all views in the transaction are ready, the layout will be applied.
 *
 * Returns true if this instruction was found and marked ready.
 */
bool transaction_notify_view_ready_by_serial(view_t *view, uint32_t serial);

/**
 * Notify the transaction system that a view is ready for the new layout,
 * identifying the instruction by geometry rather than serial.
 *
 * This can be used as a fallback for clients that don't properly track serials.
 * Returns true if this instruction was found and marked ready.
 */
bool transaction_notify_view_ready_by_geometry(view_t *view, int x, int y, int width, int height);

/**
 * Initialize the transaction system.
 * Must be called during server initialization.
 */
void transaction_init(void);

/**
 * Cleanup the transaction system.
 * Should be called during server shutdown.
 */
void transaction_fini(void);

/**
 * Mark a node as dirty and add it to the pending transaction.
 * Called by tree.c when node state changes.
 */
void transaction_add_dirty_node(struct node_t *node);

/**
 * Notify the transaction system that a view has been unmapped.
 * This marks any waiting instruction for this node as ready so the
 * transaction can proceed without waiting for a destroyed client.
 */
void transaction_notify_view_unmapped(struct node_t *node);
