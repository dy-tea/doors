#include "desktop/capture_output.h"
#include "server.h"
#include <stdio.h>
#include <stdlib.h>
#include <wlr/backend.h>
#include <wlr/backend/interface.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>

static const struct wlr_backend_impl capture_backend_impl = {0};

static bool capture_output_test(struct wlr_output *output, const struct wlr_output_state *state) {
	(void)output;
	uint32_t supported = WLR_OUTPUT_STATE_BACKEND_OPTIONAL | WLR_OUTPUT_STATE_BUFFER |
		WLR_OUTPUT_STATE_ENABLED | WLR_OUTPUT_STATE_MODE;
	return (state->committed & ~supported) == 0;
}

static bool capture_output_commit(struct wlr_output *output, const struct wlr_output_state *state) {
	(void)output;
	(void)state;
	return true;
}

static const struct wlr_output_impl capture_output_impl = {
	.test = capture_output_test,
	.commit = capture_output_commit,
};

static size_t capture_output_num = 0;

struct wlr_scene_output *offscreen_output_create(struct wlr_backend **backend_out,
		struct wlr_output **output_out, const char *prefix) {
	*backend_out = NULL;
	*output_out = NULL;

	struct wlr_backend *backend = calloc(1, sizeof(*backend));
	if (backend == NULL)
		return NULL;
	wlr_backend_init(backend, &capture_backend_impl);
	backend->buffer_caps = WLR_BUFFER_CAP_DMABUF | WLR_BUFFER_CAP_SHM;

	struct wlr_output *output = calloc(1, sizeof(*output));
	if (output == NULL) {
		wlr_backend_finish(backend);
		free(backend);
		return NULL;
	}

	struct wl_event_loop *loop = wl_display_get_event_loop(server.wl_display);
	wlr_output_init(output, backend, &capture_output_impl, loop, NULL);

	char name[64];
	snprintf(name, sizeof(name), "%s-%zu", prefix, ++capture_output_num);
	wlr_output_set_name(output, name);
	wlr_output_init_render(output, server.allocator, server.renderer);

	struct wlr_scene_output *scene_output = wlr_scene_output_create(server.scene, output);
	if (scene_output == NULL) {
		wlr_output_finish(output);
		free(output);
		wlr_backend_finish(backend);
		free(backend);
		return NULL;
	}

	// parked off-screen so surfaces do not associate while idle
	wlr_scene_output_set_position(scene_output, -0x7fff, -0x7fff);
	*backend_out = backend;
	*output_out = output;
	return scene_output;
}

void offscreen_output_destroy(struct wlr_backend *backend, struct wlr_output *output,
		struct wlr_scene_output *scene_output) {
	if (scene_output != NULL)
		wlr_scene_output_destroy(scene_output);
	if (output != NULL) {
		wlr_output_finish(output);
		free(output);
	}
	if (backend != NULL) {
		wlr_backend_finish(backend);
		free(backend);
	}
}
