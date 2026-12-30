// Copyright 2022 Toyota Connected North America
// @copyright Copyright (c) 2022 Woven Alpha, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "configuration.h"
#include "logging/logging.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <string_view>

#include "config/common.h"
#include "cxxopts/include/cxxopts.hpp"
#include "utils.h"

namespace {

/// Sample counts accepted for MSAA. 0 disables it. Impeller models only
/// single- and 4x-sampling internally, so 2 and 8 are honored by the EGL
/// surface but seen as 4x by the engine.
constexpr std::array<int64_t, 4> kMsaaSampleCounts = {0, 2, 4, 8};
constexpr char kMsaaSampleCountsDescription[] = "0, 2, 4 or 8";

bool IsValidMsaaSampleCount(const int64_t samples) {
  return std::find(kMsaaSampleCounts.begin(), kMsaaSampleCounts.end(),
                   samples) != kMsaaSampleCounts.end();
}

/// [view] reference_dpi: a density, so positive and finite.
bool IsValidReferenceDpi(const double dpi) {
  return std::isfinite(dpi) && dpi > 0.0;
}

/// pixel_ratio and reference_dpi are two ways of setting the pixel ratio. A
/// later layer that sets only one of them clears the other one an earlier
/// layer set, so the later layer wins, as it does for every other key. When
/// one layer sets both, both stay and pixel_ratio wins.
void ApplyPixelRatioLayer(Configuration::Config& instance,
                          const bool layer_pixel_ratio,
                          const bool layer_reference_dpi) {
  if (layer_pixel_ratio && !layer_reference_dpi) {
    instance.view.reference_dpi.reset();
  } else if (layer_reference_dpi && !layer_pixel_ratio) {
    instance.view.pixel_ratio.reset();
  }
}

// Resolve the view tables of a parsed document. Accepts both the
// array-of-tables form `[[view]]` (one element per view) and a singular
// `[view]` table (treated as a one-element list) so per-bundle files can keep
// the terser singular form.
std::vector<toml::table*> collect_view_tables(toml::table* root) {
  std::vector<toml::table*> views;
  auto node = root->at_path("view");
  if (auto* arr = node.as_array()) {
    for (auto&& el : *arr) {
      if (auto* t = el.as_table()) {
        views.emplace_back(t);
      }
    }
  } else if (auto* t = node.as_table()) {
    views.emplace_back(t);
  }
  return views;
}
}  // namespace

// Overlays the [global] (process-level) table onto |instance|, copying each key
// only when present and of the expected type so unset keys preserve any
// defaults or command-line values already held by |instance|.
void Configuration::get_global_parameters(toml::table* root, Config& instance) {
  if (root->at_path("global.app_id").is_string()) {
    instance.app_id = root->at_path("global.app_id").as_string()->value_or("");
  }
  if (root->at_path("global.cursor_theme").is_string()) {
    instance.cursor_theme =
        root->at_path("global.cursor_theme").as_string()->value_or("");
  }
  if (root->at_path("global.disable_cursor").is_boolean()) {
    instance.disable_cursor =
        root->at_path("global.disable_cursor").value<bool>().value();
  }
  if (root->at_path("global.wayland_event_mask").is_string()) {
    instance.wayland_event_mask =
        root->at_path("global.wayland_event_mask").as_string()->value_or("");
  }
  if (root->at_path("global.debug_backend").is_boolean()) {
    instance.debug_backend =
        root->at_path("global.debug_backend").value<bool>().value();
  }
  if (root->at_path("global.msaa_samples").is_integer()) {
    const auto samples =
        root->at_path("global.msaa_samples").value<int64_t>().value();
    if (IsValidMsaaSampleCount(samples)) {
      instance.msaa_samples = static_cast<uint32_t>(samples);
    } else {
      ihs::log::error(
          "global.msaa_samples must be one of {}; ignoring the configured "
          "value {}",
          kMsaaSampleCountsDescription, samples);
    }
  }
  if (root->at_path("global.memory_pressure").is_string()) {
    instance.memory_pressure.mode =
        root->at_path("global.memory_pressure").as_string()->value_or("");
  }
  if (root->at_path("global.memory_pressure_stall_ms").is_integer()) {
    instance.memory_pressure.stall_ms =
        root->at_path("global.memory_pressure_stall_ms")
            .value<int64_t>()
            .value();
  }
  if (root->at_path("global.memory_pressure_window_ms").is_integer()) {
    instance.memory_pressure.window_ms =
        root->at_path("global.memory_pressure_window_ms")
            .value<int64_t>()
            .value();
  }
  if (root->at_path("global.memory_pressure_available_percent").is_integer()) {
    instance.memory_pressure.available_percent =
        root->at_path("global.memory_pressure_available_percent")
            .value<int64_t>()
            .value();
  }
  if (root->at_path("global.enable_mcp").is_boolean()) {
    instance.enable_mcp =
        root->at_path("global.enable_mcp").value<bool>().value();
  }
  // An empty list is meaningful -- it is the read-only surface -- so presence
  // is what is tested, not contents. Distinguishing "narrowed to nothing" from
  // "not narrowed" is the whole point of the key.
  if (root->at_path("global.mcp_allowed_tools").is_array()) {
    std::vector<std::string> tools;
    for (auto&& element :
         *root->at_path("global.mcp_allowed_tools").as_array()) {
      if (const auto name = element.value<std::string>()) {
        tools.emplace_back(*name);
      }
    }
    instance.mcp_allowed_tools = std::move(tools);
  }
}

namespace {
// Fill an OutputMatch from one output table (keys relative to that table). Used
// for both a single [view.output] table and each element of a [[view.output]]
// array.
void ParseOutputMatch(const toml::table& t, homescreen::OutputMatch& out) {
  if (t["name"].is_string()) {
    // Convenience: `name` fills both the wl_output and DRM connector fields so
    // one config works on either backend.
    const std::string name = t["name"].as_string()->value_or("");
    out.wl_name = name;
    out.drm_connector = name;
  }
  if (t["wl_name"].is_string()) {
    out.wl_name = t["wl_name"].as_string()->value_or("");
  }
  if (t["drm_connector"].is_string()) {
    out.drm_connector = t["drm_connector"].as_string()->value_or("");
  }
  if (t["output_id"].is_string()) {
    // Empty is unset, not a constraint that matches nothing. Unlike the other
    // match fields this tier parks on a miss, so an output_id that expanded to
    // "" would strand the view and blame a missing udev rule for it.
    if (auto v = t["output_id"].as_string()->value_or(std::string{});
        !v.empty()) {
      out.output_id = std::move(v);
    }
  }
  if (t["serial"].is_string()) {
    out.edid_serial = t["serial"].as_string()->value_or("");
  }
  if (t["index"].is_integer()) {
    out.index = t["index"].value<uint32_t>().value();
  }
  if (t["preload"].is_boolean()) {
    out.preload = t["preload"].value<bool>().value();
  }
  if (t["on_disconnect"].is_string()) {
    const std::string policy = t["on_disconnect"].as_string()->value_or("");
    out.on_disconnect = (policy == "teardown")
                            ? homescreen::OutputMatch::OnDisconnect::kTeardown
                            : homescreen::OutputMatch::OnDisconnect::kSuspend;
  }
  // Position of this output in the combined desktop space (input layout).
  if (t["x"].is_integer()) {
    out.layout_x = t["x"].value<int32_t>();
  }
  if (t["y"].is_integer()) {
    out.layout_y = t["y"].value<int32_t>();
  }
  // Touch panel bonded to this output (libinput device-name substring).
  if (t["device"].is_string()) {
    if (auto v = t["device"].as_string()->value_or(std::string{}); !v.empty()) {
      out.drm_device = std::move(v);
    }
  }
  if (t["touch_device"].is_string()) {
    out.touch_device = t["touch_device"].as_string()->value_or("");
  }
  // Mode of an additional output.
  if (t["mode"].is_string()) {
    if (auto v = t["mode"].as_string()->value_or(std::string{}); !v.empty()) {
      out.mode = std::move(v);
    }
  }
  // ivi-shell surface id of an additional output's window (#963).
  if (t["surface_id"].is_integer()) {
    const auto id = t["surface_id"].value<int64_t>().value();
    if (id > 0 && id <= std::numeric_limits<uint32_t>::max()) {
      out.ivi_surface_id = static_cast<uint32_t>(id);
    } else {
      ihs::log::error(
          "[view.output] surface_id must be a positive 32-bit id; ignoring {}",
          id);
    }
  }
  // Rotation of an additional output (#848).
  if (t["rotation"].is_integer()) {
    const auto deg = t["rotation"].value<int64_t>().value();
    if (deg == 0 || deg == 90 || deg == 180 || deg == 270) {
      out.rotation = static_cast<int>(deg);
    } else {
      ihs::log::error(
          "[view.output] rotation must be 0, 90, 180 or 270; ignoring {}", deg);
    }
  }
}
}  // namespace

// Overlays a single [[view]] table onto |instance|. Paths are relative to the
// view table, so AGL shell knobs live under shell.window[.activation_area] and
// backend knobs under backend[.drm], each ignored unless present.
void Configuration::get_view_parameters(toml::table* v, Config& instance) {
  // Plain view geometry / Flutter settings.
  if (v->at_path("output_index").is_integer()) {
    instance.view.wl_output_index =
        v->at_path("output_index").value<uint32_t>().value();
  }
  // [view.output] — pin this view to a physical output (see
  // homescreen::ResolveOutput). `name` is the cross-backend convenience: it
  // fills both the wl_output and DRM connector fields so one config works on
  // either backend. wl_name / drm_connector override per backend; serial is a
  // DRM-only EDID refinement.
  // A single [view.output] table binds one output. An array [[view.output]]
  // binds one engine to several outputs: the first entry is the
  // primary (implicit view / vsync driver), the rest become added views on
  // their own connectors.
  if (const auto node = v->at_path("output"); node.is_array()) {
    // A later config layer's [[view.output]] replaces the prior layer's extra
    // outputs, it does not append to them: the bundle's own config.toml is the
    // base layer and the master --config overrides it, so without clearing here
    // the two arrays would concatenate (each element past the first
    // push_backs).
    instance.view.additional_outputs.clear();
    bool first = true;
    for (auto&& element : *node.as_array()) {
      const auto* t = element.as_table();
      if (t == nullptr) {
        continue;
      }
      if (first) {
        ParseOutputMatch(*t, instance.view.output);
        if (instance.view.output.rotation.has_value()) {
          ihs::log::warn(
              "[view.output] rotation applies to additional outputs; the "
              "first one turns by backend.drm.rotation / --drm-rotation");
        }
        first = false;
      } else {
        homescreen::OutputMatch extra;
        ParseOutputMatch(*t, extra);
        instance.view.additional_outputs.push_back(std::move(extra));
      }
    }
  } else if (const auto* t = node.as_table()) {
    // A single [view.output] in a later layer likewise supersedes any array a
    // prior layer set — this view binds one output, not that array plus one.
    instance.view.additional_outputs.clear();
    ParseOutputMatch(*t, instance.view.output);
  }
  if (v->at_path("width").is_integer()) {
    instance.view.width = v->at_path("width").value<uint32_t>().value();
  }
  if (v->at_path("height").is_integer()) {
    instance.view.height = v->at_path("height").value<uint32_t>().value();
  }
  const bool layer_pixel_ratio = v->at_path("pixel_ratio").is_floating_point();
  bool layer_reference_dpi = false;
  if (layer_pixel_ratio) {
    instance.view.pixel_ratio =
        v->at_path("pixel_ratio").value<double>().value();
  }
  if (v->at_path("reference_dpi").is_number()) {
    const double dpi = v->at_path("reference_dpi").value<double>().value();
    if (IsValidReferenceDpi(dpi)) {
      instance.view.reference_dpi = dpi;
      layer_reference_dpi = true;
    } else {
      ihs::log::error(
          "view.reference_dpi must be a positive, finite number; ignoring "
          "the configured value {}",
          dpi);
    }
  }
  ApplyPixelRatioLayer(instance, layer_pixel_ratio, layer_reference_dpi);
  if (v->at_path("accessibility_features").is_integer()) {
    instance.view.accessibility_features =
        v->at_path("accessibility_features").value<int32_t>().value();
  }
  // [view.args] — engine -> command_line_argv, dart -> dart_entrypoint_argv.
  if (v->at_path("args.engine").is_array()) {
    const auto engine_args = v->at_path("args.engine").as_array();
    for (auto& arg : *engine_args) {
      instance.view.engine_args.emplace_back(arg.as_string()->value_or(""));
    }
  }
  if (v->at_path("args.dart").is_array()) {
    const auto dart_args = v->at_path("args.dart").as_array();
    for (auto& arg : *dart_args) {
      instance.view.dart_args.emplace_back(arg.as_string()->value_or(""));
    }
  }
  if (v->at_path("fullscreen").is_boolean()) {
    instance.view.fullscreen = v->at_path("fullscreen").value<bool>().value();
  }

  // [view.engine] — engine threading knobs. merge_render_platform runs the
  // raster thread on the platform thread (one task-runner identifier for both).
  if (v->at_path("engine.merge_render_platform").is_boolean()) {
    instance.view.merge_render_platform =
        v->at_path("engine.merge_render_platform").value<bool>().value();
  }
  if (v->at_path("engine.runtime_mode").is_string()) {
    const std::string mode =
        v->at_path("engine.runtime_mode").as_string()->value_or("");
    if (mode == Configuration::kRuntimeModeDebug ||
        mode == Configuration::kRuntimeModeJitRelease) {
      instance.view.runtime_mode = mode;
    } else {
      ihs::log::warn(
          "[view.engine] runtime_mode \"{}\" is not \"{}\" or \"{}\"; "
          "ignored (an AOT engine is detected)",
          mode, Configuration::kRuntimeModeDebug,
          Configuration::kRuntimeModeJitRelease);
    }
  }

  // [view.shell] — shell selector + shell-specific knobs (AGL window role /
  // activation area; ivi surface id).
  if (v->at_path("shell.type").is_string()) {
    instance.view.shell = v->at_path("shell.type").as_string()->value_or("");
  }
  // ivi-shell addresses surfaces by numeric id (ivi-only).
  if (v->at_path("shell.surface_id").is_integer()) {
    instance.view.ivi_surface_id =
        v->at_path("shell.surface_id").value<uint32_t>().value();
  }
  if (v->at_path("shell.window.type").is_string()) {
    instance.view.window_type =
        v->at_path("shell.window.type").as_string()->value_or("");
  }
  if (v->at_path("shell.window.activation_area.x").is_integer()) {
    instance.view.activation_area_x =
        v->at_path("shell.window.activation_area.x").value<uint32_t>().value();
  }
  if (v->at_path("shell.window.activation_area.y").is_integer()) {
    instance.view.activation_area_y =
        v->at_path("shell.window.activation_area.y").value<uint32_t>().value();
  }
  if (v->at_path("shell.window.activation_area.width").is_integer()) {
    instance.view.activation_area_width =
        v->at_path("shell.window.activation_area.width")
            .value<uint32_t>()
            .value();
  }
  if (v->at_path("shell.window.activation_area.height").is_integer()) {
    instance.view.activation_area_height =
        v->at_path("shell.window.activation_area.height")
            .value<uint32_t>()
            .value();
  }

  // [view.backend] — backend selector + DRM-only knobs (see configuration.h).
  if (v->at_path("backend.type").is_string()) {
    instance.view.backend =
        v->at_path("backend.type").as_string()->value_or("");
  }
  if (v->at_path("backend.drm.device").is_string()) {
    instance.view.drm_device =
        v->at_path("backend.drm.device").as_string()->value_or("");
  }
  // [view.backend.lease] — wayland-leased-drm negotiation knobs. Kept under
  // their own table rather than backend.drm.*: they select what to ask the
  // compositor for, not how to drive a card we already own.
  if (v->at_path("backend.lease.device").is_string()) {
    instance.view.lease_device =
        v->at_path("backend.lease.device").as_string()->value_or("");
  }
  if (v->at_path("backend.lease.name").is_string()) {
    instance.view.lease_name =
        v->at_path("backend.lease.name").as_string()->value_or("");
  }
  if (v->at_path("backend.lease.connector").is_string()) {
    instance.view.lease_connector =
        v->at_path("backend.lease.connector").as_string()->value_or("");
  }
  if (v->at_path("backend.lease.on_revoke").is_string()) {
    instance.view.lease_on_revoke =
        v->at_path("backend.lease.on_revoke").as_string()->value_or("");
  }
  if (v->at_path("backend.lease.input").is_string()) {
    instance.view.lease_input =
        v->at_path("backend.lease.input").as_string()->value_or("");
  }
  if (v->at_path("backend.lease.timeout_ms").is_integer()) {
    const int64_t ms = v->at_path("backend.lease.timeout_ms")
                           .as_integer()
                           ->value_or(int64_t{0});
    // The upper bound is not pedantry: TOML integers are int64_t, so without it
    // a value that is a multiple of 2^32 truncates to 0 -- an already-expired
    // deadline that fails the lease instantly and blames the compositor in the
    // log. Matches the bound HOMESCREEN_LEASE_TIMEOUT_MS enforces.
    if (ms > 0 && ms <= std::numeric_limits<uint32_t>::max()) {
      instance.view.lease_timeout_ms = static_cast<uint32_t>(ms);
    } else {
      ihs::log::warn(
          "[view.backend.lease] timeout_ms must be in 1..{} (got {}); using "
          "the default",
          std::numeric_limits<uint32_t>::max(), ms);
    }
  }
  if (v->at_path("backend.drm.connector").is_string()) {
    instance.view.drm_connector =
        v->at_path("backend.drm.connector").as_string()->value_or("");
  }
  if (v->at_path("backend.drm.mode").is_string()) {
    instance.view.drm_mode =
        v->at_path("backend.drm.mode").as_string()->value_or("");
  }
  if (v->at_path("backend.drm.pipeline_depth").is_integer()) {
    instance.view.drm_pipeline_depth =
        v->at_path("backend.drm.pipeline_depth").value<uint32_t>().value();
  }
  if (v->at_path("backend.drm.rotation").is_integer()) {
    instance.view.drm_rotation =
        v->at_path("backend.drm.rotation").value<int>().value();
  }
  if (v->at_path("backend.drm.compositor").is_string()) {
    instance.view.drm_compositor =
        v->at_path("backend.drm.compositor").as_string()->value_or("");
  }
  if (v->at_path("backend.wayland.compositor").is_string()) {
    instance.view.wayland_compositor =
        v->at_path("backend.wayland.compositor").as_string()->value_or("");
  }
  if (v->at_path("backend.drm.modeset").is_string()) {
    instance.view.drm_modeset =
        v->at_path("backend.drm.modeset").as_string()->value_or("");
  }
  if (v->at_path("backend.drm.allow_nonblock_modeset").is_string()) {
    instance.view.drm_allow_nonblock_modeset =
        v->at_path("backend.drm.allow_nonblock_modeset")
            .as_string()
            ->value_or("");
  }
  if (v->at_path("backend.drm.primary_format").is_string()) {
    instance.view.drm_primary_format =
        v->at_path("backend.drm.primary_format").as_string()->value_or("");
  }
  if (v->at_path("backend.drm.overlay_planes").is_string()) {
    instance.view.drm_overlay_planes =
        v->at_path("backend.drm.overlay_planes").as_string()->value_or("");
  }
  if (v->at_path("backend.drm.explicit_sync").is_string()) {
    instance.view.drm_explicit_sync =
        v->at_path("backend.drm.explicit_sync").as_string()->value_or("");
  }
  if (v->at_path("backend.drm.async_flip").is_string()) {
    instance.view.drm_async_flip =
        v->at_path("backend.drm.async_flip").as_string()->value_or("");
  }
  if (v->at_path("backend.drm.stage_cursor").is_string()) {
    instance.view.drm_stage_cursor =
        v->at_path("backend.drm.stage_cursor").as_string()->value_or("");
  }
  if (v->at_path("backend.drm.no_seat").is_boolean()) {
    instance.view.drm_no_seat =
        v->at_path("backend.drm.no_seat").value<bool>().value();
  }
  if (v->at_path("backend.drm.input_transforms").is_array()) {
    const auto arr = v->at_path("backend.drm.input_transforms").as_array();
    instance.view.drm_input_transforms.clear();
    for (auto& t : *arr) {
      instance.view.drm_input_transforms.emplace_back(
          t.as_string()->value_or(""));
    }
  }

  // [hud] — compositor debug HUD appearance/layout (BUILD_HUD builds only).
  if (v->at_path("hud.enable").is_boolean()) {
    instance.hud.enable = v->at_path("hud.enable").value<bool>().value();
  }
  if (v->at_path("hud.corner").is_string()) {
    instance.hud.corner = v->at_path("hud.corner").as_string()->value_or("");
  }
  if (v->at_path("hud.margin").is_number()) {
    instance.hud.margin = v->at_path("hud.margin").value<double>().value();
  }
  if (v->at_path("hud.font_scale").is_number()) {
    instance.hud.font_scale =
        v->at_path("hud.font_scale").value<double>().value();
  }
  if (v->at_path("hud.bg_alpha").is_number()) {
    instance.hud.bg_alpha = v->at_path("hud.bg_alpha").value<double>().value();
  }
  if (v->at_path("hud.text_color").is_string()) {
    instance.hud.text_color =
        v->at_path("hud.text_color").as_string()->value_or("");
  }
}

void Configuration::get_toml_config(const char* config_toml_path,
                                    Config& instance) {
  if (!std::filesystem::exists(config_toml_path)) {
    return;
  }

  auto result = toml::parse_file(config_toml_path);
  if (!result) {
    ihs::log::error("TOML parsing failed: {}", config_toml_path);
    exit(EXIT_FAILURE);
  }

  auto tbl = result.table();
  get_global_parameters(&tbl, instance);
  // A per-bundle config.toml describes a single view; apply the first (or only)
  // [[view]]/[view] table.
  const auto views = collect_view_tables(&tbl);
  if (!views.empty()) {
    get_view_parameters(views.front(), instance);
  }
}

void Configuration::get_cli_override(const std::string& bundle_path,
                                     Config& instance,
                                     const Config& cli) {
  instance.view.bundle_path = bundle_path;

  // One rule, applied field by field: a value the CLI actually supplied wins
  // over whatever the bundle's own config.toml set, and a value it did not
  // supply leaves the TOML value alone. "Actually supplied" is has_value() for
  // the scalars and not-empty for the strings and vectors -- which is why every
  // scalar flag is an optional: --disable-cursor=false has to be able to
  // override a config.toml that turned the cursor off, and a plain bool could
  // not tell that apart from an absent flag. The strings have no such escape
  // hatch: an empty CLI string cannot clear a TOML value, it only fails to
  // replace it.

  // Identity and process-wide behavior.
  if (!cli.app_id.empty()) {
    instance.app_id = cli.app_id;
  }
  if (!cli.cursor_theme.empty()) {
    instance.cursor_theme = cli.cursor_theme;
  }
  if (cli.disable_cursor.has_value()) {
    instance.disable_cursor = cli.disable_cursor.value();
  }
  if (!cli.wayland_event_mask.empty()) {
    instance.wayland_event_mask = cli.wayland_event_mask;
  }
  if (cli.debug_backend.has_value()) {
    instance.debug_backend = cli.debug_backend.value();
  }
  if (cli.enable_mcp.has_value()) {
    instance.enable_mcp = cli.enable_mcp.value();
  }
  if (cli.msaa_samples.has_value()) {
    instance.msaa_samples = cli.msaa_samples.value();
  }
  // The two argument lists are the one exception to "CLI replaces TOML": they
  // append, so a bundle's own engine/Dart args survive alongside the CLI's.
  if (!cli.view.engine_args.empty()) {
    for (auto const& arg : cli.view.engine_args) {
      instance.view.engine_args.emplace_back(arg);
    }
  }
  if (!cli.view.dart_args.empty()) {
    for (auto const& arg : cli.view.dart_args) {
      instance.view.dart_args.emplace_back(arg);
    }
  }
  // Window, shell and output selection.
  if (!cli.view.window_type.empty()) {
    instance.view.window_type = cli.view.window_type;
  }
  if (cli.view.shell.has_value()) {
    instance.view.shell = cli.view.shell.value();
  }
  if (cli.view.backend.has_value()) {
    instance.view.backend = cli.view.backend.value();
  }
  if (cli.view.wl_output_index.has_value()) {
    instance.view.wl_output_index = cli.view.wl_output_index.value();
  }
  // The only field that is transformed rather than copied: the raw integer is
  // masked to the seven defined FlutterAccessibilityFeature bits, so a garbage
  // value from the command line cannot reach the engine.
  if (cli.view.accessibility_features.has_value()) {
    instance.view.accessibility_features =
        mask_accessibility_features(cli.view.accessibility_features.value());
  }
  if (cli.view.width.has_value()) {
    instance.view.width = cli.view.width.value();
  }
  if (cli.view.height.has_value()) {
    instance.view.height = cli.view.height.value();
  }
  if (cli.view.pixel_ratio.has_value()) {
    instance.view.pixel_ratio = cli.view.pixel_ratio.value();
  }
  if (cli.view.reference_dpi.has_value()) {
    instance.view.reference_dpi = cli.view.reference_dpi.value();
  }
  ApplyPixelRatioLayer(instance, cli.view.pixel_ratio.has_value(),
                       cli.view.reference_dpi.has_value());
  if (cli.view.ivi_surface_id.has_value()) {
    instance.view.ivi_surface_id = cli.view.ivi_surface_id.value();
  }
  if (cli.view.fullscreen.has_value()) {
    instance.view.fullscreen = cli.view.fullscreen.value();
  }
  // DRM/KMS scanout, consumed by the drm_kms_* backends when the view resolves
  // to one. Copied through unconditionally either way: which backend a view
  // ends up on is not known here.
  if (cli.view.drm_device.has_value()) {
    instance.view.drm_device = cli.view.drm_device.value();
  }
  // [view.backend.lease], for the leased backends. --lease-* and
  // HOMESCREEN_LEASE_* were parsed into cli and dropped here before.
  if (cli.view.lease_device.has_value()) {
    instance.view.lease_device = cli.view.lease_device.value();
  }
  if (cli.view.lease_name.has_value()) {
    instance.view.lease_name = cli.view.lease_name.value();
  }
  if (cli.view.lease_connector.has_value()) {
    instance.view.lease_connector = cli.view.lease_connector.value();
  }
  if (cli.view.lease_timeout_ms.has_value()) {
    instance.view.lease_timeout_ms = cli.view.lease_timeout_ms.value();
  }
  if (cli.view.lease_on_revoke.has_value()) {
    instance.view.lease_on_revoke = cli.view.lease_on_revoke.value();
  }
  if (cli.view.lease_input.has_value()) {
    instance.view.lease_input = cli.view.lease_input.value();
  }
  if (cli.view.drm_connector.has_value()) {
    instance.view.drm_connector = cli.view.drm_connector.value();
  }
  if (cli.view.drm_mode.has_value()) {
    instance.view.drm_mode = cli.view.drm_mode.value();
  }
  if (cli.view.drm_pipeline_depth.has_value()) {
    instance.view.drm_pipeline_depth = cli.view.drm_pipeline_depth.value();
  }
  if (cli.view.drm_rotation.has_value()) {
    instance.view.drm_rotation = cli.view.drm_rotation.value();
  }
  if (!cli.view.drm_input_transforms.empty()) {
    instance.view.drm_input_transforms = cli.view.drm_input_transforms;
  }
  if (cli.view.drm_compositor.has_value()) {
    instance.view.drm_compositor = cli.view.drm_compositor.value();
  }
  if (cli.view.wayland_compositor.has_value()) {
    instance.view.wayland_compositor = cli.view.wayland_compositor.value();
  }
  if (cli.view.drm_modeset.has_value()) {
    instance.view.drm_modeset = cli.view.drm_modeset.value();
  }
  if (cli.view.drm_allow_nonblock_modeset.has_value()) {
    instance.view.drm_allow_nonblock_modeset =
        cli.view.drm_allow_nonblock_modeset.value();
  }
  if (cli.view.drm_primary_format.has_value()) {
    instance.view.drm_primary_format = cli.view.drm_primary_format.value();
  }
  if (cli.view.drm_overlay_planes.has_value()) {
    instance.view.drm_overlay_planes = cli.view.drm_overlay_planes.value();
  }
  if (cli.view.drm_explicit_sync.has_value()) {
    instance.view.drm_explicit_sync = cli.view.drm_explicit_sync.value();
  }
  if (cli.view.drm_async_flip.has_value()) {
    instance.view.drm_async_flip = cli.view.drm_async_flip.value();
  }
  if (cli.view.drm_stage_cursor.has_value()) {
    instance.view.drm_stage_cursor = cli.view.drm_stage_cursor.value();
  }
  if (cli.view.drm_no_seat.has_value()) {
    instance.view.drm_no_seat = cli.view.drm_no_seat.value();
  }
}

std::vector<Configuration::Config> Configuration::parse_config(
    const Config& cli_config) {
  // One descriptor per view: its bundle directory plus, when driven by a master
  // --config file, the [[view]] table that overrides the bundle's own config.
  struct ViewDescriptor {
    std::string bundle_path;
    toml::table* master_view = nullptr;  // null in legacy (-b) mode
  };
  std::vector<ViewDescriptor> descriptors;

  // Parse the master --config document once and keep it alive for the whole
  // function so the table pointers handed to get_*_parameters stay valid.
  toml::parse_result master_doc;
  toml::table* master_root = nullptr;
  if (cli_config.config_file && !cli_config.config_file->empty()) {
    const auto& path = *cli_config.config_file;
    if (!std::filesystem::exists(path)) {
      ihs::log::critical("--config file not found: {}", path);
      exit(EXIT_FAILURE);
    }
    master_doc = toml::parse_file(path);
    if (!master_doc) {
      ihs::log::critical("TOML parsing failed: {} — {}", path,
                         master_doc.error().description());
      exit(EXIT_FAILURE);
    }
    master_root = &master_doc.table();

    // Resolve each view's bundle, relative paths against the file's directory.
    const std::filesystem::path base =
        std::filesystem::path(path).parent_path();
    for (auto* v : collect_view_tables(master_root)) {
      std::string bundle;
      if (v->at_path("bundle").is_string()) {
        bundle = v->at_path("bundle").as_string()->value_or("");
      }
      if (bundle.empty()) {
        ihs::log::critical("--config: every [[view]] requires a 'bundle' path");
        exit(EXIT_FAILURE);
      }
      std::filesystem::path bp(bundle);
      if (bp.is_relative()) {
        bp = base / bp;
      }
      descriptors.push_back({bp.string(), v});
    }
    if (!cli_config.bundle_paths.empty()) {
      ihs::log::warn("--config provided; ignoring -b/--bundle argument(s)");
    }
  } else {
    for (const auto& bundle_path : cli_config.bundle_paths) {
      descriptors.push_back({bundle_path, nullptr});
    }
  }

  std::vector<Config> res;
  res.reserve(descriptors.size());

  for (const auto& d : descriptors) {
    Config cfg{};
    // Propagate the master path so the crash handler can source [sentry] from
    // it (process-level), not from the first bundle.
    cfg.config_file = cli_config.config_file;

    // 1. The bundle's own config.toml (base layer): its [global] + single view.
    const auto config_toml_path = d.bundle_path + "/" + kViewConfigToml;
    get_toml_config(config_toml_path.c_str(), cfg);

    // 2. The master --config overrides: process [global] then this view entry.
    if (master_root) {
      get_global_parameters(master_root, cfg);
      if (d.master_view) {
        get_view_parameters(d.master_view, cfg);
      }
    }

    // 3. CLI flags win.
    get_cli_override(d.bundle_path, cfg, cli_config);

    if (cfg.view.window_type.empty()) {
      // The AGL shell requires a real surface role (BG / PANEL_*); NORMAL has
      // no AGL window-management meaning, so an unset type would never be
      // shown. Default an AGL view to the background role; every other shell
      // keeps NORMAL.
      cfg.view.window_type =
          (cfg.view.shell.value_or("") == "agl") ? "BG" : "NORMAL";
    }
    if (cfg.view.width == 0) {
      cfg.view.width = kDefaultViewWidth;
    }
    if (cfg.view.height == 0) {
      cfg.view.height = kDefaultViewHeight;
    }
    if (cfg.view.pixel_ratio == 0) {
      cfg.view.pixel_ratio = kDefaultPixelRatio;
    }
    if (cfg.app_id.empty()) {
      cfg.app_id = kDefaultAppId;
    }

    // An omitted activation area stays zero, which is how the protocol says
    // "unset" -- the compositor then picks its own area. Filling it with the
    // view extent instead asks for the whole output, and agl-compositor takes
    // an area only while it is strictly smaller than the output, so that
    // request is always refused: it logs "Invalid activation-area position"
    // and falls back to the default the substitution was reaching for.

    res.emplace_back(cfg);
  }

  return res;
}

void Configuration::PrintConfig(const Config& config) {
  // Version first: it is what a release is reported by. The branch and hash
  // stay because they are what a developer build is reported by, and the hash
  // carries "-dirty" when the tree was modified.
  //
  // The build number is dropped when it is 0, which is the default CMake uses
  // when none was given. CI passes GITHUB_RUN_ID and that is never 0, so 0
  // means "nobody said", and printing "build 0" reads like a build numbered
  // zero instead.
  if (std::string_view(kBuildNumber) == "0") {
    ihs::log::info("{} {} -- {} @ {}", kProjectName, kProjectVersion,
                   kGitBranch, kGitCommitHash);
  } else {
    ihs::log::info("{} {} (build {}) -- {} @ {}", kProjectName, kProjectVersion,
                   kBuildNumber, kGitBranch, kGitCommitHash);
  }

  ihs::log::info("**********");
  ihs::log::info("* Global *");
  ihs::log::info("**********");
  if (!config.app_id.empty()) {
    ihs::log::info("Application Id: .......... {}", config.app_id);
  }
  if (!config.cursor_theme.empty()) {
    ihs::log::info("Cursor Theme: ............ {}", config.cursor_theme);
  }
  ihs::log::info("Disable Cursor: .......... {}",
                 (config.disable_cursor.value_or(false) ? "true" : "false"));
  if (!config.wayland_event_mask.empty()) {
    ihs::log::info("Wayland Event Mask: ...... {}", config.wayland_event_mask);
  }
  ihs::log::info("Debug Shell: ........... {}",
                 (config.debug_backend.value_or(false) ? "true" : "false"));
  ihs::log::info("MCP Surface: ........... {}",
                 (config.enable_mcp.value_or(false) ? "true" : "false"));
  ihs::log::info("********");
  ihs::log::info("* View *");
  ihs::log::info("********");
  if (!config.view.engine_args.empty()) {
    ihs::log::info("Engine Args:");
    for (auto const& arg : config.view.engine_args) {
      ihs::log::info(arg);
    }
  }
  if (!config.view.dart_args.empty()) {
    ihs::log::info("Dart Entrypoint Args:");
    for (auto const& arg : config.view.dart_args) {
      ihs::log::info(arg);
    }
  }
  ihs::log::info("Bundle Path: .............. {}", config.view.bundle_path);
  ihs::log::info("Window Type: .............. {}", config.view.window_type);
  if (config.view.backend.has_value() && !config.view.backend->empty()) {
    ihs::log::info("Backend: .................. {}",
                   config.view.backend.value());
  }
  // The fallback: [view.output] decides when it is set.
  ihs::log::info("Output Index: ............. {}{}",
                 config.view.wl_output_index.value_or(0),
                 config.view.output.empty() ? "" : " (unless matched)");
  if (!config.view.output.empty()) {
    ihs::log::info(
        "Output Match: ............. id='{}' wl='{}' drm='{}' serial='{}' "
        "index={} preload={} on_disconnect={}",
        config.view.output.output_id.value_or("-"),
        config.view.output.wl_name.value_or("-"),
        config.view.output.drm_connector.value_or("-"),
        config.view.output.edid_serial.value_or("-"),
        config.view.output.index ? std::to_string(*config.view.output.index)
                                 : "-",
        config.view.output.preload,
        config.view.output.on_disconnect ==
                homescreen::OutputMatch::OnDisconnect::kTeardown
            ? "teardown"
            : "suspend");
  }
  ihs::log::info("Size: ..................... {} x {}",
                 config.view.width.value_or(kDefaultViewWidth),
                 config.view.height.value_or(kDefaultViewHeight));
  if (!config.view.pixel_ratio.has_value() &&
      config.view.reference_dpi.has_value()) {
    ihs::log::info("Pixel Ratio: .............. auto (reference {} dpi)",
                   config.view.reference_dpi.value());
  } else {
    ihs::log::info("Pixel Ratio: .............. {0:.1f}",
                   config.view.pixel_ratio.value_or(kDefaultPixelRatio));
  }
  ihs::log::info("Fullscreen: ............... {}",
                 (config.view.fullscreen.value_or(false) ? "true" : "false"));
  ihs::log::info("Accessibility Features: ... {}",
                 config.view.accessibility_features.value_or(0));
  if (config.view.ivi_surface_id.has_value()) {
    ihs::log::info("IVI Surface ID: ........... {}",
                   config.view.ivi_surface_id.value());
  }
#if ENABLE_AGL_SHELL_CLIENT
  ihs::log::info("*******************");
  ihs::log::info("* Activation Area *");
  ihs::log::info("*******************");
  ihs::log::info("x: ........................ {}",
                 config.view.activation_area_x);
  ihs::log::info("y: ........................ {}",
                 config.view.activation_area_y);
  ihs::log::info("width: .................... {}",
                 config.view.activation_area_width);
  ihs::log::info("height: ................... {}",
                 config.view.activation_area_height);
#endif
}

std::vector<Configuration::Config> Configuration::ParseArgcArgv(
    const int argc,
    const char* const* argv) {
  Config config{};

  try {
    std::string accessibility_feature_flag_str;

    const std::unique_ptr<cxxopts::Options> allocated(
        new cxxopts::Options(kApplicationName, "Toyota Flutter Embedder"));

    allocated->set_width(80).set_tab_expansion().allow_unrecognised_options();

    // Core
    allocated->add_options()("h,help", "Print this help and exit")(
        "b,bundle",
        "Path to a bundle directory (repeatable; required unless --config "
        "is given)",
        cxxopts::value<std::vector<std::string>>(config.bundle_paths))(
        "config",
        "Path to a master config.toml defining one or more [[view]] entries "
        "(each with its own 'bundle'); overrides per-bundle config.toml",
        cxxopts::value<std::string>());

    // [global] (process-level)
    allocated->add_options("Global")(
        "app-id", "Application id (sets [global].app_id; used by all shells)",
        cxxopts::value<std::string>(config.app_id))(
        "xdg-shell-app-id", "Deprecated alias for --app-id",
        cxxopts::value<std::string>(config.app_id))(
        "t,cursor-theme", "Cursor theme name (e.g. DMZ-White)",
        cxxopts::value<std::string>(config.cursor_theme))(
        "c,disable-cursor", "Hide the pointer cursor",
        cxxopts::value<bool>()->implicit_value("true"))(
        "d,debug-backend", "Enable backend debug logging",
        cxxopts::value<bool>()->implicit_value("true"))(
        "wayland-event-mask",
        "Wayland input events to mask (e.g. pointer-axis,keyboard)",
        cxxopts::value<std::string>(config.wayland_event_mask))(
        "enable-mcp",
        "Serve the MCP surface, letting an external agent read and drive the "
        "UI (requires a build configured with BUILD_MCP)",
        cxxopts::value<bool>()->implicit_value("true"))(
        "msaa-samples",
        "Number of samples used for multisample anti-aliasing of the "
        "rendering surface: 0, 2, 4 or 8. 0 disables MSAA. Unset = 4 on a "
        "build with BUILD_EGL_ENABLE_MULTISAMPLE, else 0; on DRM EGL, unset "
        "= 0. Wayland EGL, and DRM EGL on a BUILD_COMPOSITOR build; with the "
        "compositor, Impeller only.",
        cxxopts::value<int64_t>());

    // [[view]] (geometry / Flutter)
    allocated->add_options("View")("w,width", "View width in px",
                                   cxxopts::value<uint32_t>())(
        "height", "View height in px", cxxopts::value<uint32_t>())(
        "o,output-index", "wl_output index to place the view on",
        cxxopts::value<uint32_t>())("p,pixel-ratio", "Device pixel ratio",
                                    cxxopts::value<double>())(
        "reference-dpi",
        "Pixels per inch that count as pixel ratio 1.0; without -p, the "
        "pixel ratio follows the output's physical pixel density",
        cxxopts::value<double>())(
        "f,fullscreen", "Start fullscreen",
        cxxopts::value<bool>()->implicit_value("true"))(
        "a,accessibility-flags",
        "Accessibility feature bit mask (decimal / 0x.. / 0..)",
        cxxopts::value<std::string>(accessibility_feature_flag_str))(
        "engine-arg",
        "Engine / Dart VM switch -> command_line_argv (repeatable). "
        "Unrecognized options are also forwarded here.",
        cxxopts::value<std::vector<std::string>>())(
        "dart-arg",
        "Argument to the Dart entrypoint main(List<String>) -> "
        "dart_entrypoint_argv (repeatable)",
        cxxopts::value<std::vector<std::string>>());

    // [view.shell]
    allocated->add_options("Shell")(
        "shell",
        "Wayland compositor-protocol shell: auto|xdg|agl|ivi|simple "
        "(default auto)",
        cxxopts::value<std::string>())(
        "window-type", "AGL window role: BG|PANEL_*|NORMAL (AGL shell only)",
        cxxopts::value<std::string>(config.view.window_type))(
        "ivi-surface-id", "ivi-shell numeric surface id",
        cxxopts::value<uint32_t>());

    // [view.backend]
    allocated->add_options("Backend")(
        "backend",
        "Active backend: wayland-egl|wayland-vulkan|drm-kms-egl|drm-kms-vulkan|"
        "software|wayland-leased-drm[-egl|-vulkan|-software]|"
        "drm-lease-manager[-egl|-vulkan|-software] (default: env-aware -- a "
        "Wayland session selects wayland-egl, else drm-kms-egl). A bare "
        "family name (wayland-leased-drm, drm-lease-manager) picks the first "
        "available tier; a leased backend never falls back to an unleased "
        "one.",
        cxxopts::value<std::string>());

    // [view.backend.lease] (also settable via HOMESCREEN_LEASE_* env)
    allocated->add_options("Lease")(
        "lease-device",
        "wayland-leased-drm: which wp_drm_lease_device_v1 to lease from when "
        "several are advertised (one per DRM node) -- a decimal index or a "
        "node "
        "path (/dev/dri/card1). Default: the sole device; ambiguous is fatal.",
        cxxopts::value<std::string>())(
        "lease-name",
        "drm-lease-manager: the lease to ask the AGL DRM lease manager for, "
        "<card>-<connector> (e.g. card0-HDMI-A-1). Required there. The socket "
        "directory is DLM_RUNTIME_PATH, else libdlmclient's default.",
        cxxopts::value<std::string>())(
        "lease-connector",
        "wayland-leased-drm: connector to request by name (e.g. HDMI-A-1). "
        "Default: the sole offer; several offers with no choice is fatal.",
        cxxopts::value<std::string>())(
        "lease-on-revoke",
        "wayland-leased-drm: what to do when the compositor revokes the lease "
        "(it does so on every VT switch away from it, not just on error). "
        "exit (default) = log the cause and exit non-zero so a supervisor "
        "restarts and renegotiates; gate = keep running with a frozen panel "
        "(debugging only, nothing recovers). reacquire is not implemented yet.",
        cxxopts::value<std::string>())(
        "lease-timeout-ms",
        "wayland-leased-drm: bound on the whole lease negotiation. Default "
        "5000. The protocol lets a compositor defer the DRM fd until it "
        "regains DRM master, so this is what stops a VT-switched-away "
        "compositor hanging startup.",
        cxxopts::value<std::string>())(
        "lease-input",
        "wayland-leased-drm: whether to read input from raw evdev. A leased "
        "client has no wl_surface, so libinput on /dev/input/event* is its "
        "only "
        "input source, and it is ungrabbed -- on a host with a live Wayland "
        "session that duplicates every keystroke into this process and the "
        "session compositor. auto (default) = read evdev on an embedded target "
        "but disable it when a Wayland session is detected; on = always read "
        "evdev; off = never.",
        cxxopts::value<std::string>());

    // [view.backend.drm] (also settable via HOMESCREEN_DRM_* env)
    allocated->add_options("DRM")(
        "drm-list-modes",
        "List the active backend's scanout modes and exit (optional device "
        "path; defaults to --drm-device or the backend default)",
        cxxopts::value<std::string>()->implicit_value(""))(
        "drm-device", "DRM device path (e.g. /dev/dri/card0)",
        cxxopts::value<std::string>())(
        "drm-connector",
        "DRM connector to drive (e.g. eDP-1, HDMI-A-1); default rank-picks",
        cxxopts::value<std::string>())(
        "drm-pipeline-depth",
        "DRM frames in flight: 1 waits for the page flip before swapping "
        "(default, lowest latency), 2 queues the frame and commits it from "
        "the flip handler (one frame of headroom, up to one of latency)",
        cxxopts::value<uint32_t>())(
        "drm-mode",
        "DRM mode <WxH@R> (e.g. 1920x1080@120); default = preferred mode",
        cxxopts::value<std::string>())(
        "drm-rotation",
        "DRM scanout rotation in degrees, counter-clockwise: 0|90|180|270 "
        "(default 0). drm-kms-vulkan rotates on a hardware plane where one "
        "offers the angle and turns the picture on the GPU where none does; "
        "drm-kms-egl always turns it on the GPU. Refused by the software "
        "backends; ignored on Wayland, where the compositor rotates",
        cxxopts::value<int>())(
        "drm-compositor",
        "DRM compositor strategy: auto|planes|gl|root. root "
        "draws no platform views, and on drm-kms-egl "
        "redraws only what changed",
        cxxopts::value<std::string>())(
        "wayland-compositor",
        "wayland-vulkan: the compositor or the root surface: auto|on|off. auto "
        "takes the root surface under Impeller on an engine before 3.52",
        cxxopts::value<std::string>())("drm-modeset",
                                       "DRM modeset API: auto|legacy|atomic",
                                       cxxopts::value<std::string>())(
        "drm-allow-nonblock-modeset",
        "Allow NONBLOCK | ALLOW_MODESET atomic commits: auto|yes|no",
        cxxopts::value<std::string>())(
        "drm-primary-format",
        "Primary plane format: auto|xrgb8888|xbgr8888|argb8888|abgr8888|rgb565",
        cxxopts::value<std::string>())("drm-overlay-planes",
                                       "Use overlay planes: auto|yes|no",
                                       cxxopts::value<std::string>())(
        "drm-explicit-sync",
        "Use IN_FENCE_FD / OUT_FENCE_PTR on commits: auto|yes|no",
        cxxopts::value<std::string>())(
        "drm-async-flip",
        "Use DRM_MODE_PAGE_FLIP_ASYNC on flip-only commits: auto|yes|no",
        cxxopts::value<std::string>())(
        "drm-stage-cursor",
        "Stage the HW cursor into the compositor commit: auto|yes|no",
        cxxopts::value<std::string>())(
        "drm-no-seat",
        "Bypass libseat: open /dev/dri + input directly and self-acquire "
        "DRM master, skipping the foreground-VT guard (headless/SSH/kiosk; "
        "you must ensure nothing else holds the display)",
        cxxopts::value<bool>()->implicit_value("true"))(
        "input-transform",
        "Per-device pointer transform (repeatable): "
        "\"<device-name-substring>=<0|90|180|270>[,flip-x][,flip-y]\"",
        cxxopts::value<std::vector<std::string>>());

    const auto result = allocated->parse(argc, argv);

    if (result.count("help")) {
      // Requested help text is program output, not a log line: write it to
      // stdout directly (synchronous, unprefixed) rather than through the
      // async logger, which would send it to stderr with a timestamp/level.
      const std::string help = allocated->help(
          {"", "Global", "View", "Shell", "Backend", "DRM", "Lease"});
      std::fputs(help.c_str(), stdout);
      std::fputc('\n', stdout);
      exit(EXIT_SUCCESS);
    }

    if (result.count("config")) {
      config.config_file = result["config"].as<std::string>();
    }

    // Bundle-directory validation happens after parse_config(), since with
    // --config the bundle paths come from the file's [[view]] entries rather
    // than from -b.

    if (result.count("accessibility-flags")) {
      if (accessibility_feature_flag_str.empty()) {
        ihs::log::critical(
            "-a option (Accessibility Features) requires an "
            "argument (e.g. -a 31)");
        exit(EXIT_FAILURE);
      }
      try {
        // The following styles are acceptable:
        // 1. decimal: --a=31
        // 2. hex: --a=0x3
        // 3. octet: --a=03
        config.view.accessibility_features = static_cast<int32_t>(
            std::stol(accessibility_feature_flag_str, nullptr, 0));
      } catch (const std::invalid_argument& /* e */) {
        ihs::log::critical(
            "-a option (Accessibility Features) requires an integer value");
        exit(EXIT_FAILURE);
      } catch (const std::out_of_range& /* e */) {
        ihs::log::critical(
            "The specified value to -a option, {} is out of range.",
            accessibility_feature_flag_str);
        exit(EXIT_FAILURE);
      }
      config.view.accessibility_features = mask_accessibility_features(
          config.view.accessibility_features.value());
    }

    if (result.count("wayland-event-mask")) {
      if (config.wayland_event_mask.empty()) {
        ihs::log::critical(
            "--wayland-event-mask option requires an argument "
            "(e.g. --wayland-event-mask pointer-axis,keyboard)");
        exit(EXIT_FAILURE);
      }
    }

    if ((result.count("app-id") || result.count("xdg-shell-app-id")) &&
        config.app_id.empty()) {
      ihs::log::critical(
          "--app-id requires an argument (e.g. --app-id gallery)");
      exit(EXIT_FAILURE);
    }

    if (result.count("cursor-theme")) {
      if (config.cursor_theme.empty()) {
        ihs::log::critical(
            "-t option requires an argument (e.g. -t DMZ-White)");
        exit(EXIT_FAILURE);
      }
    }

    if (result.count("window-type")) {
      if (config.view.window_type.empty()) {
        ihs::log::critical(
            "--window-type requires an argument (e.g. --window-type BG)");
        exit(EXIT_FAILURE);
      }
    }

    if (result.count("engine-arg")) {
      for (const auto& a :
           result["engine-arg"].as<std::vector<std::string>>()) {
        config.view.engine_args.emplace_back(a);
      }
    }
    if (result.count("dart-arg")) {
      for (const auto& a : result["dart-arg"].as<std::vector<std::string>>()) {
        config.view.dart_args.emplace_back(a);
      }
    }

    if (result.count("pixel-ratio")) {
      if (config.view.pixel_ratio == 0) {
        ihs::log::critical("-p option (Pixel Ratio) requires a non-zero value");
        exit(EXIT_FAILURE);
      }
      config.view.pixel_ratio = result["pixel-ratio"].as<double>();
    }

    if (result.count("reference-dpi")) {
      const double dpi = result["reference-dpi"].as<double>();
      if (!IsValidReferenceDpi(dpi)) {
        ihs::log::critical("--reference-dpi requires a positive, finite value");
        exit(EXIT_FAILURE);
      }
      config.view.reference_dpi = dpi;
    }

    if (result.count("disable-cursor")) {
      config.disable_cursor = result["disable-cursor"].as<bool>();
    }
    if (result.count("debug-backend")) {
      config.debug_backend = result["debug-backend"].as<bool>();
    }
    if (result.count("enable-mcp")) {
      config.enable_mcp = result["enable-mcp"].as<bool>();
    }
    // Unlike the TOML path, a bad value here is fatal: on the command line it
    // is an operator typo, and silently rendering at a different quality (or
    // memory cost) than asked for is worse than refusing to start.
    if (result.count("msaa-samples")) {
      const auto samples = result["msaa-samples"].as<int64_t>();
      if (!IsValidMsaaSampleCount(samples)) {
        ihs::log::critical("--msaa-samples must be {}, got {}.",
                           kMsaaSampleCountsDescription, samples);
        exit(EXIT_FAILURE);
      }
      config.msaa_samples = static_cast<uint32_t>(samples);
    }
    if (result.count("fullscreen")) {
      config.view.fullscreen = result["fullscreen"].as<bool>();
    }
    if (result.count("width")) {
      config.view.width = result["width"].as<uint32_t>();
    }
    if (result.count("height")) {
      config.view.height = result["height"].as<uint32_t>();
    }
    if (result.count("output-index")) {
      config.view.wl_output_index = result["output-index"].as<uint32_t>();
    }
    if (result.count("ivi-surface-id")) {
      config.view.ivi_surface_id = result["ivi-surface-id"].as<uint32_t>();
    }
    if (result.count("backend")) {
      config.view.backend = result["backend"].as<std::string>();
    }
    if (result.count("shell")) {
      config.view.shell = result["shell"].as<std::string>();
    }

    // DRM knobs. CLI wins; env (HOMESCREEN_DRM_*) fills only when the
    // matching CLI flag was absent. Empty string is treated as unset.
    auto pick_string = [&](const char* cli_name, const char* env_name,
                           std::optional<std::string>& out) {
      if (result.count(cli_name)) {
        const auto v = result[cli_name].as<std::string>();
        if (!v.empty()) {
          out = v;
          return;
        }
      }
      if (const char* e = std::getenv(env_name); e && *e) {
        out = std::string(e);
      }
    };
    // Same precedence as pick_string, for the one numeric drm-* knob. A value
    // that is not a number is ignored rather than fatal: the backend clamps
    // what it gets, and a bad env var should not stop a shell from starting.
    auto pick_uint = [&](const char* cli_name, const char* env_name,
                         std::optional<uint32_t>& out) {
      if (result.count(cli_name)) {
        out = result[cli_name].as<uint32_t>();
        return;
      }
      if (const char* e = std::getenv(env_name); e && *e) {
        char* end = nullptr;
        const unsigned long v = std::strtoul(e, &end, 10);
        if (end != e && *end == '\0' &&
            v <= std::numeric_limits<uint32_t>::max()) {
          out = static_cast<uint32_t>(v);
        }
      }
    };
    pick_uint("drm-pipeline-depth", "HOMESCREEN_DRM_PIPELINE_DEPTH",
              config.view.drm_pipeline_depth);
    pick_string("drm-device", "HOMESCREEN_DRM_DEVICE", config.view.drm_device);
    pick_string("drm-connector", "HOMESCREEN_DRM_CONNECTOR",
                config.view.drm_connector);
    // wayland-leased-drm. Distinct from the drm-* keys above: those say how to
    // drive a card we opened, these say what to ask the compositor to lease.
    pick_string("lease-device", "HOMESCREEN_LEASE_DEVICE",
                config.view.lease_device);
    pick_string("lease-name", "HOMESCREEN_LEASE_NAME", config.view.lease_name);
    pick_string("lease-connector", "HOMESCREEN_LEASE_CONNECTOR",
                config.view.lease_connector);
    pick_string("lease-on-revoke", "HOMESCREEN_LEASE_ON_REVOKE",
                config.view.lease_on_revoke);
    pick_string("lease-input", "HOMESCREEN_LEASE_INPUT",
                config.view.lease_input);
    // Same CLI-wins-then-env precedence as pick_string, but parsed as a bounded
    // uint32. Written as a lambda over both sources rather than an env-only
    // block: --lease-timeout-ms was registered as a flag and read from nowhere,
    // so it parsed, was discarded, and the default silently applied while the
    // help text advertised otherwise.
    auto pick_timeout_ms = [&](const char* cli_name, const char* env_name,
                               std::optional<uint32_t>& out) {
      const auto parse = [&](const std::string& s, const char* source) {
        char* end = nullptr;
        const unsigned long long ms = std::strtoull(s.c_str(), &end, 10);
        if (end != s.c_str() && *end == '\0' && ms > 0 &&
            ms <= std::numeric_limits<uint32_t>::max()) {
          out = static_cast<uint32_t>(ms);
          return true;
        }
        ihs::log::warn("{}='{}' must be an integer in 1..{}; using the default",
                       source, s, std::numeric_limits<uint32_t>::max());
        return false;
      };
      if (result.count(cli_name) != 0U) {
        const auto v = result[cli_name].as<std::string>();
        if (!v.empty() && parse(v, cli_name)) {
          return;
        }
      }
      if (const char* e = std::getenv(env_name); e != nullptr && *e != '\0') {
        parse(e, env_name);
      }
    };
    pick_timeout_ms("lease-timeout-ms", "HOMESCREEN_LEASE_TIMEOUT_MS",
                    config.view.lease_timeout_ms);
    pick_string("drm-mode", "HOMESCREEN_DRM_MODE", config.view.drm_mode);
    pick_string("drm-compositor", "HOMESCREEN_DRM_COMPOSITOR",
                config.view.drm_compositor);
    pick_string("wayland-compositor", "HOMESCREEN_WAYLAND_COMPOSITOR",
                config.view.wayland_compositor);
    pick_string("drm-modeset", "HOMESCREEN_DRM_MODESET",
                config.view.drm_modeset);
    pick_string("drm-allow-nonblock-modeset",
                "HOMESCREEN_DRM_ALLOW_NONBLOCK_MODESET",
                config.view.drm_allow_nonblock_modeset);
    pick_string("drm-primary-format", "HOMESCREEN_DRM_PRIMARY_FORMAT",
                config.view.drm_primary_format);
    pick_string("drm-overlay-planes", "HOMESCREEN_DRM_OVERLAY_PLANES",
                config.view.drm_overlay_planes);
    pick_string("drm-explicit-sync", "HOMESCREEN_DRM_EXPLICIT_SYNC",
                config.view.drm_explicit_sync);
    pick_string("drm-async-flip", "HOMESCREEN_DRM_ASYNC_FLIP",
                config.view.drm_async_flip);
    pick_string("drm-stage-cursor", "HOMESCREEN_DRM_STAGE_CURSOR",
                config.view.drm_stage_cursor);

    // --drm-no-seat (bool flag) / HOMESCREEN_DRM_NO_SEAT (env). CLI wins;
    // env fills only when the flag is absent. Env is truthy on
    // 1 / true / yes (case-sensitive); anything else (incl. empty) = unset.
    if (result.count("drm-no-seat")) {
      config.view.drm_no_seat = result["drm-no-seat"].as<bool>();
    } else if (const char* e = std::getenv("HOMESCREEN_DRM_NO_SEAT"); e && *e) {
      const std::string_view v(e);
      config.view.drm_no_seat = (v == "1" || v == "true" || v == "yes");
    }

    // drm-rotation is an int (0|90|180|270); CLI wins, then env. Reject any
    // other value so a typo fails loud instead of silently scanning unrotated.
    {
      std::optional<int> rot;
      if (result.count("drm-rotation")) {
        rot = result["drm-rotation"].as<int>();
      } else if (const char* e = std::getenv("HOMESCREEN_DRM_ROTATION");
                 e && *e) {
        rot = static_cast<int>(std::strtol(e, nullptr, 10));
      }
      if (rot.has_value()) {
        if (*rot != 0 && *rot != 90 && *rot != 180 && *rot != 270) {
          ihs::log::critical(
              "--drm-rotation must be 0, 90, 180, or 270 (got {})", *rot);
          exit(EXIT_FAILURE);
        }
        config.view.drm_rotation = *rot;
      }
    }

    // Per-device pointer transforms (repeatable). Validated downstream in
    // DrmSeat::SetInputTransforms, which warns + skips malformed specs.
    if (result.count("input-transform")) {
      config.view.drm_input_transforms =
          result["input-transform"].as<std::vector<std::string>>();
    }

    // Unrecognized CLI options are forwarded as engine / Dart VM switches
    // (command_line_argv).
    config.view.engine_args.reserve(result.unmatched().size());
    for (const auto& option : result.unmatched()) {
      config.view.engine_args.emplace_back(option.c_str());
    }

  } catch (const cxxopts::exceptions::exception& e) {
    ihs::log::critical("Failed to Convert Command Line: {}", e.what());
    exit(EXIT_FAILURE);
  }

  auto configs = parse_config(config);

  // Validate the resolved view list: at least one view, and every bundle must
  // be an existing directory (paths may originate from -b or from a --config
  // file's [[view]] entries).
  if (configs.empty()) {
#if ENABLE_OSGI
    // A pure-OSGi deployment has no [[view]] at all: every surface belongs to a
    // bundle, and the bundles become views once the orchestrator adds them. An
    // empty view list is therefore only fatal when the file does not declare
    // any either. Checked by re-reading the document rather than by calling
    // into the OSGi parser, so this stays a question about the file's shape and
    // configuration.cc keeps knowing nothing about bundles.
    if (config.config_file && !config.config_file->empty()) {
      if (auto doc = toml::parse_file(*config.config_file)) {
        if (const auto node = doc.table().at_path("osgi.bundles");
            node.is_array() && !node.as_array()->empty()) {
          ihs::log::debug(
              "[osgi] no [[view]] entries; the configured bundles supply the "
              "views");
          return configs;
        }
      }
    }
#endif
    ihs::log::critical(
        "No views configured: provide -b <bundle> or --config <file>");
    exit(EXIT_FAILURE);
  }
  for (const auto& c : configs) {
    if (!std::filesystem::is_directory(c.view.bundle_path)) {
      ihs::log::critical("Bundle path is not a directory: {}",
                         c.view.bundle_path);
      exit(EXIT_FAILURE);
    }
  }

  if (!config.view.fullscreen) {
    if (config.view.width == 0) {
      ihs::log::critical(
          "-w option (Width) requires an argument (e.g. -w 720)");
      exit(EXIT_FAILURE);
    }
    if (config.view.height == 0) {
      ihs::log::critical(
          "-h option (Height) requires an argument (e.g. -w 1280)");
      exit(EXIT_FAILURE);
    }
  }

  for (auto const& c : configs) {
    PrintConfig(c);
  }

  return configs;
}

int32_t Configuration::mask_accessibility_features(
    int32_t accessibility_features) {
  accessibility_features &= 0b1111111;
  return accessibility_features;
}
