/*
 * Copyright 2026 Toyota Connected North America
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * second_output: a weston module for the multi-view test that gives the
 * headless backend a second output, "headless-2". The headless backend makes
 * one output from the command line, and the test needs two for a view on
 * each. The frontend configures the new head as it does the first, at
 * --width x --height. Test only.
 *
 * With SECOND_OUTPUT_CYCLE_MS set, it also unplugs a head that long after
 * startup and plugs it back in after as long again, for the hotplug test:
 * headless-2, or the head SECOND_OUTPUT_HEAD names (a DRM connector such as
 * HDMI-A-2 under the drm backend, where no head is added). It flips the
 * head's connection status, as the DRM backend does on a hotplug uevent, and
 * the frontend destroys the output and later makes a new one, withdrawing and
 * re-announcing the wl_output.
 *
 * With SECOND_OUTPUT_FOCUS_MS set, it adds a seat with a keyboard,
 * "focus-test", and moves its keyboard focus that often: to each mapped
 * desktop window in turn, then away from all of them, and round again. The
 * headless backend has no seat of its own.
 *
 *   weston --backend=headless --modules=/path/to/second_output.so
 */

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <libweston/desktop.h>
#include <libweston/libweston.h>
#include <libweston/windowed-output-api.h>

/* Exported by libweston for its backends; declared in its private
 * backend.h, which is not installed. */
void weston_head_set_connection_status(struct weston_head* head,
                                       bool connected);
void weston_seat_init(struct weston_seat* seat,
                      struct weston_compositor* ec,
                      const char* seat_name);
int weston_seat_init_keyboard(struct weston_seat* seat,
                              struct xkb_keymap* keymap);

static struct weston_compositor* g_compositor;
static const char* g_head_name = "headless-2";
static struct wl_event_source* g_timer;
static int g_step;

static struct weston_head* find_cycled_head(void) {
  struct weston_head* head = NULL;
  while ((head = weston_compositor_iterate_heads(g_compositor, head))) {
    if (strcmp(weston_head_get_name(head), g_head_name) == 0) {
      return head;
    }
  }
  return NULL;
}

static int on_cycle(void* data) {
  (void)data;
  struct weston_head* head = find_cycled_head();
  if (head == NULL) {
    weston_log("second_output: no head %s\n", g_head_name);
    return 0;
  }
  if (g_step == 0) {
    weston_head_set_connection_status(head, false);
    weston_log("second_output: unplugged %s\n", g_head_name);
    g_step = 1;
    wl_event_source_timer_update(
        g_timer, (int)strtol(getenv("SECOND_OUTPUT_CYCLE_MS"), NULL, 10));
  } else if (g_step == 1) {
    weston_head_set_connection_status(head, true);
    weston_log("second_output: plugged %s back in\n", g_head_name);
    g_step = 2;
  }
  return 0;
}

static struct weston_seat g_seat;
static struct wl_event_source* g_focus_timer;
static int g_focus_ms;
static int g_focus_step;

/* The step-th mapped desktop window, or NULL past the last. */
static struct weston_surface* nth_window(int step, int* count) {
  struct weston_surface* found = NULL;
  struct weston_view* view;
  *count = 0;
  wl_list_for_each(view, &g_compositor->view_list, link) {
    struct weston_surface* surface = view->surface;
    if (!weston_surface_is_desktop_surface(surface) ||
        !weston_surface_is_mapped(surface)) {
      continue;
    }
    if (*count == step) {
      found = surface;
    }
    ++*count;
  }
  return found;
}

static int on_focus(void* data) {
  (void)data;
  struct weston_keyboard* keyboard = weston_seat_get_keyboard(&g_seat);
  if (keyboard != NULL) {
    int count = 0;
    struct weston_surface* surface = nth_window(g_focus_step, &count);
    weston_keyboard_set_focus(keyboard, surface);
    if (surface != NULL) {
      weston_log("second_output: keyboard focus on window %d of %d\n",
                 g_focus_step + 1, count);
    } else {
      weston_log("second_output: keyboard focus on no window\n");
    }
    g_focus_step = surface != NULL ? g_focus_step + 1 : 0;
  }
  wl_event_source_timer_update(g_focus_timer, g_focus_ms);
  return 0;
}

WL_EXPORT int wet_module_init(struct weston_compositor* compositor,
                              int* argc,
                              char* argv[]) {
  (void)argc;
  (void)argv;
  const char* head = getenv("SECOND_OUTPUT_HEAD");
  if (head != NULL && head[0] != '\0') {
    /* A head the backend already has: only cycle it. */
    g_head_name = head;
  } else {
    const struct weston_windowed_output_api* api =
        weston_windowed_output_get_api(compositor,
                                       WESTON_WINDOWED_OUTPUT_HEADLESS);
    if (api == NULL || compositor->primary_backend == NULL) {
      weston_log("second_output: the headless backend is not loaded\n");
      return -1;
    }
    if (api->create_head(compositor->primary_backend, "headless-2") < 0) {
      weston_log("second_output: could not create headless-2\n");
      return -1;
    }
    weston_log("second_output: created headless-2\n");
  }

  const char* cycle = getenv("SECOND_OUTPUT_CYCLE_MS");
  if (cycle != NULL && strtol(cycle, NULL, 10) > 0) {
    g_compositor = compositor;
    struct wl_event_loop* loop =
        wl_display_get_event_loop(compositor->wl_display);
    g_timer = wl_event_loop_add_timer(loop, on_cycle, NULL);
    wl_event_source_timer_update(g_timer, (int)strtol(cycle, NULL, 10));
  }

  const char* focus = getenv("SECOND_OUTPUT_FOCUS_MS");
  if (focus != NULL && strtol(focus, NULL, 10) > 0) {
    g_compositor = compositor;
    g_focus_ms = (int)strtol(focus, NULL, 10);
    weston_seat_init(&g_seat, compositor, "focus-test");
    if (weston_seat_init_keyboard(&g_seat, NULL) < 0) {
      weston_log("second_output: no keyboard for focus-test\n");
      return -1;
    }
    struct wl_event_loop* loop =
        wl_display_get_event_loop(compositor->wl_display);
    g_focus_timer = wl_event_loop_add_timer(loop, on_focus, NULL);
    wl_event_source_timer_update(g_focus_timer, g_focus_ms);
    weston_log(
        "second_output: seat focus-test moves keyboard focus every %d ms\n",
        g_focus_ms);
  }
  return 0;
}
