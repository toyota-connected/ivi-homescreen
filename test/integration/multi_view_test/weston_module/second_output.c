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
 * With SECOND_OUTPUT_SEATS_MS set, it adds two seats, "seat-a" and "seat-b",
 * each with a pointer, a keyboard and a touch, and drives both at once on
 * the first desktop window, one step that often (#897): each pointer enters
 * and presses, moves and releases its left button; each touch puts a contact
 * down and lifts it; each keyboard presses and releases KEY_A; then seat-b
 * goes away with its pointer still over the window.
 *
 *   weston --backend=headless --modules=/path/to/second_output.so
 */

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <libweston/desktop.h>
#include <libweston/libweston.h>
#include <libweston/windowed-output-api.h>
#include <linux/input-event-codes.h>
#include <time.h>

/* Exported by libweston for its backends; declared in its private
 * backend.h, which is not installed. */
void weston_head_set_connection_status(struct weston_head* head,
                                       bool connected);
void weston_seat_init(struct weston_seat* seat,
                      struct weston_compositor* ec,
                      const char* seat_name);
int weston_seat_init_keyboard(struct weston_seat* seat,
                              struct xkb_keymap* keymap);
int weston_seat_init_pointer(struct weston_seat* seat);
int weston_seat_init_touch(struct weston_seat* seat);
void weston_seat_release(struct weston_seat* seat);
struct weston_touch_device* weston_touch_create_touch_device(
    struct weston_touch* touch,
    const char* syspath,
    void* backend_data,
    const void* ops);
void weston_touch_device_destroy(struct weston_touch_device* device);
void notify_motion_absolute(struct weston_seat* seat,
                            const struct timespec* time,
                            struct weston_coord_global pos);
void notify_button(struct weston_seat* seat,
                   const struct timespec* time,
                   int32_t button,
                   enum wl_pointer_button_state state);
void notify_pointer_frame(struct weston_seat* seat);
void notify_key(struct weston_seat* seat,
                const struct timespec* time,
                uint32_t key,
                enum wl_keyboard_key_state state,
                enum weston_key_state_update update_state);
void notify_touch_normalized(struct weston_touch_device* device,
                             const struct timespec* time,
                             int touch_id,
                             const struct weston_coord_global* pos,
                             const void* norm,
                             int touch_type);
void notify_touch_frame(struct weston_touch_device* device);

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

/* Two seats driven at once (SECOND_OUTPUT_SEATS_MS). */
struct test_seat {
  struct weston_seat seat;
  struct weston_touch_device* touch;
  const char* name;
  double dx;
  bool released;
};
static struct test_seat g_seats[2] = {{.name = "seat-a", .dx = 40},
                                      {.name = "seat-b", .dx = 120}};
static struct wl_event_source* g_seats_timer;
static int g_seats_ms;
static int g_seats_step;

static struct weston_coord_global seat_pos(const struct test_seat* t,
                                           struct weston_surface* surface,
                                           double move) {
  struct weston_view* view;
  struct weston_coord_global pos = {.c = weston_coord(0, 0)};
  wl_list_for_each(view, &surface->views, surface_link) {
    pos = weston_view_get_pos_offset_global(view);
    break;
  }
  pos.c.x += t->dx + move;
  pos.c.y += t->dx + move;
  return pos;
}

static int on_seats(void* data) {
  (void)data;
  int count = 0;
  struct weston_surface* surface = nth_window(0, &count);
  if (surface == NULL) {
    /* Not mapped yet; try again. */
    wl_event_source_timer_update(g_seats_timer, g_seats_ms);
    return 0;
  }
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  const int step = g_seats_step++;
  for (int i = 0; i < 2; ++i) {
    struct test_seat* t = &g_seats[i];
    if (t->released) {
      continue;
    }
    struct weston_seat* seat = &t->seat;
    switch (step) {
      case 0:
        notify_motion_absolute(seat, &now, seat_pos(t, surface, 0));
        notify_pointer_frame(seat);
        weston_seat_set_keyboard_focus(seat, surface);
        break;
      case 1:
        notify_button(seat, &now, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
        notify_pointer_frame(seat);
        break;
      case 2:
        notify_motion_absolute(seat, &now, seat_pos(t, surface, 10));
        notify_pointer_frame(seat);
        break;
      case 3:
        notify_button(seat, &now, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
        notify_pointer_frame(seat);
        break;
      case 4: {
        const struct weston_coord_global pos = seat_pos(t, surface, 20);
        notify_touch_normalized(t->touch, &now, 0, &pos, NULL, WL_TOUCH_DOWN);
        notify_touch_frame(t->touch);
        break;
      }
      case 5:
        notify_touch_normalized(t->touch, &now, 0, NULL, NULL, WL_TOUCH_UP);
        notify_touch_frame(t->touch);
        break;
      case 6:
        notify_key(seat, &now, KEY_A, WL_KEYBOARD_KEY_STATE_PRESSED,
                   STATE_UPDATE_AUTOMATIC);
        break;
      case 7:
        notify_key(seat, &now, KEY_A, WL_KEYBOARD_KEY_STATE_RELEASED,
                   STATE_UPDATE_AUTOMATIC);
        break;
      case 8:
        if (i == 1) {
          weston_touch_device_destroy(t->touch);
          weston_seat_release(seat);
          t->released = true;
          weston_log("second_output: %s released\n", t->name);
        }
        break;
      default:
        break;
    }
  }
  if (step <= 8) {
    weston_log("second_output: seats step %d\n", step);
    wl_event_source_timer_update(g_seats_timer, g_seats_ms);
  }
  return 0;
}

static int init_seats(struct weston_compositor* compositor, int ms) {
  g_compositor = compositor;
  g_seats_ms = ms;
  for (int i = 0; i < 2; ++i) {
    struct test_seat* t = &g_seats[i];
    weston_seat_init(&t->seat, compositor, t->name);
    if (weston_seat_init_pointer(&t->seat) < 0 ||
        weston_seat_init_keyboard(&t->seat, NULL) < 0 ||
        weston_seat_init_touch(&t->seat) < 0) {
      weston_log("second_output: no devices for %s\n", t->name);
      return -1;
    }
    t->touch = weston_touch_create_touch_device(weston_seat_get_touch(&t->seat),
                                                t->name, NULL, NULL);
    if (t->touch == NULL) {
      weston_log("second_output: no touch device for %s\n", t->name);
      return -1;
    }
  }
  struct wl_event_loop* loop =
      wl_display_get_event_loop(compositor->wl_display);
  g_seats_timer = wl_event_loop_add_timer(loop, on_seats, NULL);
  wl_event_source_timer_update(g_seats_timer, ms);
  weston_log("second_output: seats seat-a and seat-b step every %d ms\n", ms);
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

  const char* seats = getenv("SECOND_OUTPUT_SEATS_MS");
  if (seats != NULL && strtol(seats, NULL, 10) > 0) {
    return init_seats(compositor, (int)strtol(seats, NULL, 10));
  }
  return 0;
}
