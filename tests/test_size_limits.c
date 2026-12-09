#include "layout/floating.h"
#include "layout/tree.h"
#include "types.h"
#include "test.h"
#include <stdio.h>

static int failures = 0;

static node_t make_node(client_t *client) {
	node_t node = {0};
	node.client = client;
	return node;
}

int main(void) {
	client_t client = {0};
	node_t node = make_node(&client);
	const struct wlr_box slot = {
		.x = 100,
		.y = 50,
		.width = 1000,
		.height = 800
	};

	// no limits: the rect does not change
	struct wlr_box out = node_apply_size_limits(&node, (struct wlr_box){
		.x = 120,
		.y = 70,
		.width = 500,
		.height = 400
	}, slot);
	CHECK(out.x == 120 && out.y == 70 && out.width == 500 && out.height == 400);

	// a rule minimum applies even when respect_tiled_min_size is off
	client.rule_min_width = 600;
	client.rule_min_height = 500;
	node.constraints.min_width = 600;
	node.constraints.min_height = 500;
	out = node_apply_size_limits(&node, (struct wlr_box){
		.x = 120,
		.y = 70,
		.width = 300,
		.height = 200
	}, slot);
	CHECK(out.width == 600 && out.height == 500);
	CHECK(out.x == slot.x + (slot.width - 600) / 2);
	CHECK(out.y == slot.y + (slot.height - 500) / 2);

	// a rule maximum clamps a large rect and centres it
	client.rule_max_width = 400;
	client.rule_max_height = 300;
	node.constraints.max_width = 400;
	node.constraints.max_height = 300;
	out = node_apply_size_limits(&node, (struct wlr_box){
		.x = 120,
		.y = 70,
		.width = 900,
		.height = 700
	}, slot);
	CHECK(out.width == 400 && out.height == 300);
	CHECK(out.x == slot.x + (slot.width - 400) / 2);
	CHECK(out.y == slot.y + (slot.height - 300) / 2);

	// without a slot the size is clamped but the position stays
	out = node_apply_size_limits(&node, (struct wlr_box){
		.x = 33,
		.y = 44,
		.width = 900,
		.height = 20
	}, (struct wlr_box){0});
	CHECK(out.x == 33 && out.y == 44);
	CHECK(out.width == 400 && out.height == 300);

	struct wlr_box frame = float_frame_apply_limits(&client, (struct wlr_box){
		.x = 10,
		.y = 20,
		.width = 900,
		.height = 700
	});
	CHECK(frame.x == 10 && frame.y == 20);
	CHECK(frame.width == 400 && frame.height == 300);

	client.rule_max_width = 0;
	client.rule_max_height = 0;

	frame = float_frame_apply_limits(&client, (struct wlr_box){
		.x = 10,
		.y = 20,
		.width = 100,
		.height = 100
	});
	CHECK(frame.x == 10 && frame.y == 20);
	CHECK(frame.width == 600 && frame.height == 500);

	if (failures > 0) {
		fprintf(stderr, "%d check(s) failed\n", failures);
		return 1;
	}

	printf("size-limits: ok\n");
	return 0;
}
