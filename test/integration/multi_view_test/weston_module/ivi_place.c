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
 * ivi_place: a minimal ivi-shell controller for the multi-view test. It puts
 * each ivi surface on the output IVI_PLACE names for its id, full screen, the
 * way an IVI system's layer manager would:
 *
 *   IVI_PLACE="20000000:DSI-2,20000001:HDMI-A-2" \
 *     weston --shell=ivi --modules=/path/to/ivi_place.so
 *
 * One layer per entry. When an output comes back after an unplug, its layer
 * is put on the new screen, and a surface that comes back with the same id
 * goes on its layer again. Test only; build it against the headers of the
 * weston that loads it (the ivi layout API is checked by size).
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <libweston/libweston.h>
#include <weston/ivi-layout-export.h>

#define MAX_PLACES 8

struct place {
  uint32_t surface_id;
  char output[32];
  struct ivi_layout_layer* layer;
};

static const struct ivi_layout_interface* g_ivi;
static struct weston_compositor* g_compositor;
static struct place g_places[MAX_PLACES];
static int g_count;
static struct wl_listener g_configure;
static struct wl_listener g_output_created;

static struct weston_output* find_output(const char* name) {
  struct weston_output* output;
  wl_list_for_each(output, &g_compositor->output_list, link) {
    if (output->name != NULL && strcmp(output->name, name) == 0) {
      return output;
    }
  }
  return NULL;
}

/* Put the entry's layer on its output's screen, if the output is there. */
static void attach_layer(struct place* p, struct weston_output* output) {
  const int32_t w = output->width;
  const int32_t h = output->height;
  if (p->layer == NULL) {
    p->layer = g_ivi->layer_create_with_dimension(
        1000 + (uint32_t)(p - g_places), w, h);
  }
  g_ivi->layer_set_destination_rectangle(p->layer, 0, 0, w, h);
  g_ivi->layer_set_visibility(p->layer, true);
  g_ivi->screen_add_layer(output, p->layer);
  weston_log("ivi_place: layer for %u on %s (%dx%d)\n", p->surface_id,
             p->output, w, h);
}

static void on_output_created(struct wl_listener* listener, void* data) {
  (void)listener;
  struct weston_output* output = data;
  for (int i = 0; i < g_count; i++) {
    if (output->name != NULL && strcmp(output->name, g_places[i].output) == 0) {
      attach_layer(&g_places[i], output);
    }
  }
  g_ivi->commit_changes();
}

static void on_configure(struct wl_listener* listener, void* data) {
  (void)listener;
  struct ivi_layout_surface* ivisurf = data;
  const uint32_t id = g_ivi->get_id_of_surface(ivisurf);
  for (int i = 0; i < g_count; i++) {
    struct place* p = &g_places[i];
    if (p->surface_id != id) {
      continue;
    }
    struct weston_output* output = find_output(p->output);
    if (output == NULL) {
      weston_log("ivi_place: %u wants %s, which is not there\n", id, p->output);
      return;
    }
    if (p->layer == NULL) {
      attach_layer(p, output);
    }
    struct weston_surface* ws = g_ivi->surface_get_weston_surface(ivisurf);
    g_ivi->layer_add_surface(p->layer, ivisurf);
    g_ivi->surface_set_source_rectangle(ivisurf, 0, 0, ws->width, ws->height);
    g_ivi->surface_set_destination_rectangle(ivisurf, 0, 0, output->width,
                                             output->height);
    g_ivi->surface_set_visibility(ivisurf, true);
    g_ivi->commit_changes();
    return;
  }
}

WL_EXPORT int wet_module_init(struct weston_compositor* compositor,
                              int* argc,
                              char* argv[]) {
  (void)argc;
  (void)argv;
  g_compositor = compositor;
  g_ivi = ivi_layout_get_api(compositor);
  if (g_ivi == NULL) {
    weston_log("ivi_place: no ivi layout API; run weston with --shell=ivi\n");
    return -1;
  }
  const char* spec = getenv("IVI_PLACE");
  if (spec == NULL) {
    weston_log("ivi_place: IVI_PLACE is not set\n");
    return -1;
  }
  char buf[256];
  strncpy(buf, spec, sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = '\0';
  char* save = NULL;
  for (char* tok = strtok_r(buf, ",", &save);
       tok != NULL && g_count < MAX_PLACES; tok = strtok_r(NULL, ",", &save)) {
    char* colon = strchr(tok, ':');
    if (colon == NULL) {
      continue;
    }
    *colon = '\0';
    g_places[g_count].surface_id = (uint32_t)strtoul(tok, NULL, 10);
    strncpy(g_places[g_count].output, colon + 1,
            sizeof(g_places[g_count].output) - 1);
    g_count++;
  }
  g_configure.notify = on_configure;
  g_ivi->add_listener_configure_surface(&g_configure);
  g_output_created.notify = on_output_created;
  wl_signal_add(&compositor->output_created_signal, &g_output_created);
  weston_log("ivi_place: %d placement(s)\n", g_count);
  return 0;
}
