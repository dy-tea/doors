#include "config.h"
#include "input/switch.h"
#include "server.h"
#include <wlr/types/wlr_switch.h>

static void switch_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	switch_device_t *sw = wl_container_of(listener, sw, destroy);
	wl_list_remove(&sw->destroy.link);
	wl_list_remove(&sw->toggle.link);
	wl_list_remove(&sw->link);
	free(sw);
}

static void switch_toggle(struct wl_listener *listener, void *data) {
	switch_device_t *sw = wl_container_of(listener, sw, toggle);
	struct wlr_switch_toggle_event *event = data;
	wlr_log(WLR_INFO, "Switch %s toggled: type=%d state=%d", sw->wlr_switch->base.name,
		event->switch_type, event->switch_state);
	if (event->switch_type != WLR_SWITCH_TYPE_LID)
		return;
	execute_lid_bind(event->switch_state == WLR_SWITCH_STATE_ON);
}

void switch_create(struct wlr_input_device *device) {
	struct wlr_switch *wlr_switch = wlr_switch_from_input_device(device);
	if (wlr_switch == NULL)
		return;
	switch_device_t *sw = calloc(1, sizeof(*sw));
	if (sw == NULL) {
		wlr_log(WLR_ERROR, "Allocation failed");
		return;
	}
	sw->wlr_switch = wlr_switch;
	sw->toggle.notify = switch_toggle;
	wl_signal_add(&wlr_switch->events.toggle, &sw->toggle);
	sw->destroy.notify = switch_destroy;
	wl_signal_add(&device->events.destroy, &sw->destroy);
	wl_list_insert(&server.switches, &sw->link);
}
