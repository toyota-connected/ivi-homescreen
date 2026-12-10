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

#include "platform/homescreen/ihs_platform_handler.h"

#include <sys/utsname.h>
#include <unistd.h>

#include <climits>
#include <cmath>
#include <optional>
#include <string>

#include <flutter/standard_method_codec.h>

#include "backend/backend_registry.h"
#include "config/common.h"
#include "engine_switches.h"
#include "libflutter_engine.h"
#include "logging/logging.h"
#include "platform/homescreen/platform_info.h"
#include "view/flutter_view.h"
#include "view/output_report.h"

namespace {

using flutter::EncodableList;
using flutter::EncodableMap;
using flutter::EncodableValue;

void PutString(EncodableMap& map, const char* key, const std::string& value) {
  if (!value.empty()) {
    map[EncodableValue(key)] = EncodableValue(value);
  }
}

void PutBytes(EncodableMap& map,
              const char* key,
              const std::optional<uint64_t>& value) {
  if (value.has_value()) {
    map[EncodableValue(key)] = EncodableValue(static_cast<int64_t>(*value));
  }
}

// What the engine runs: AOT code, or a JIT build the config names (the engine
// cannot tell a JIT release build from a debug one; #977).
std::string RuntimeMode(const FlutterView* view) {
  if (LibFlutterEngine->RunsAOTCompiledDartCode()) {
    return "aot";
  }
  if (view != nullptr && view->GetConfig().view.runtime_mode ==
                             Configuration::kRuntimeModeJitRelease) {
    return Configuration::kRuntimeModeJitRelease;
  }
  return Configuration::kRuntimeModeDebug;
}

}  // namespace

namespace {
// viewId from a call's arguments: 0 when absent, nullopt when not an integer.
std::optional<int64_t> ViewIdArg(const flutter::MethodCall<>& call) {
  const auto* args = std::get_if<EncodableMap>(call.arguments());
  if (args == nullptr) {
    return 0;
  }
  const auto it = args->find(EncodableValue("viewId"));
  if (it == args->end() || it->second.IsNull()) {
    return 0;
  }
  // Small ints arrive as int32, large as int64.
  if (!std::holds_alternative<int32_t>(it->second) &&
      !std::holds_alternative<int64_t>(it->second)) {
    return std::nullopt;
  }
  return it->second.LongValue();
}

std::optional<OutputReport> ReportOf(const std::vector<OutputReport>& reports,
                                     const int64_t view_id) {
  for (const auto& r : reports) {
    if (r.view_id == view_id) {
      return r;
    }
  }
  return std::nullopt;
}

std::vector<OutputReport> ReportsOf(const FlutterView* view) {
  return view != nullptr ? view->OutputReports() : std::vector<OutputReport>{};
}

std::string UnknownView(const int64_t view_id) {
  return "no view " + std::to_string(view_id) +
         " with a display on this engine";
}
}  // namespace

IhsPlatformHandler::IhsPlatformHandler(flutter::BinaryMessenger* messenger,
                                       FlutterView* view)
    : channel_(std::make_unique<flutter::MethodChannel<>>(
          messenger,
          kChannelName,
          &flutter::StandardMethodCodec::GetInstance())),
      view_(view) {
  channel_->SetMethodCallHandler(
      [this](const flutter::MethodCall<>& call,
             std::unique_ptr<flutter::MethodResult<>> result) {
        const std::string& method = call.method_name();
        if (method == kMethodGetSystemInfo) {
          result->Success(EncodableValue(SystemInfo(view_)));
        } else if (method == kMethodGetMemoryInfo) {
          result->Success(EncodableValue(MemoryInfo()));
        } else if (method == kMethodGetNetworkInfo) {
          result->Success(EncodableValue(NetworkInfo()));
        } else if (method == kMethodGetOutput) {
          const auto view_id = ViewIdArg(call);
          if (!view_id.has_value()) {
            result->Error("bad_args", "viewId is not an integer");
            return;
          }
          const auto reports = ReportsOf(view_);
          if (const auto r = ReportOf(reports, *view_id)) {
            result->Success(EncodableValue(ReportMap(*r, reports)));
            return;
          }
          result->Error("unknown_view", UnknownView(*view_id));
        } else if (method == kMethodGetOutputs) {
          const auto reports = ReportsOf(view_);
          EncodableList list;
          for (const auto& r : reports) {
            list.emplace_back(ReportMap(r, reports));
          }
          result->Success(EncodableValue(std::move(list)));
        } else if (method == kMethodSetPixelRatio) {
          SetPixelRatio(call, std::move(result), /*reset=*/false);
        } else if (method == kMethodResetPixelRatio) {
          SetPixelRatio(call, std::move(result), /*reset=*/true);
        } else if (method == kMethodSetBacklight) {
          SetBacklight(call, std::move(result));
        } else if (method == kMethodResize) {
          Resize(call, std::move(result), /*reset=*/false);
        } else if (method == kMethodResetSize) {
          Resize(call, std::move(result), /*reset=*/true);
        } else {
          result->NotImplemented();
        }
      });
}

void IhsPlatformHandler::Resize(const flutter::MethodCall<>& call,
                                std::unique_ptr<flutter::MethodResult<>> result,
                                const bool reset) const {
  const auto view_id = ViewIdArg(call);
  if (!view_id.has_value()) {
    result->Error("bad_args", "viewId is not an integer");
    return;
  }
  std::optional<uint32_t> width;
  std::optional<uint32_t> height;
  if (!reset) {
    const auto* args = std::get_if<EncodableMap>(call.arguments());
    const auto extent = [args](const char* key) -> std::optional<uint32_t> {
      if (args == nullptr) {
        return std::nullopt;
      }
      const auto it = args->find(EncodableValue(key));
      if (it == args->end() || (!std::holds_alternative<int32_t>(it->second) &&
                                !std::holds_alternative<int64_t>(it->second))) {
        return std::nullopt;
      }
      const int64_t v = it->second.LongValue();
      if (v < 1 || v > kMaxExtent) {
        return std::nullopt;
      }
      return static_cast<uint32_t>(v);
    };
    width = extent("width");
    height = extent("height");
    if (!width.has_value() || !height.has_value()) {
      result->Error("bad_args",
                    fmt::format("width and height must be integers from 1 "
                                "to {}",
                                kMaxExtent));
      return;
    }
  }
  if (view_ == nullptr) {
    result->Error("not_supported", "no view in headless mode");
    return;
  }
  switch (view_->ResizeView(*view_id, width, height)) {
    case FlutterView::ResizeResult::kRequested:
      result->Success();
      return;
    case FlutterView::ResizeResult::kUnknownView:
      result->Error("unknown_view", UnknownView(*view_id));
      return;
    case FlutterView::ResizeResult::kNotSupported:
      result->Error("not_supported", "view " + std::to_string(*view_id) +
                                         " cannot be resized here");
      return;
    case FlutterView::ResizeResult::kNotRunning:
      result->Error("not_running", "the engine is not running");
      return;
  }
}

bool IhsPlatformHandler::ValidPixelRatio(const double ratio) {
  return std::isfinite(ratio) && ratio >= kMinPixelRatio &&
         ratio <= kMaxPixelRatio;
}

void IhsPlatformHandler::SetPixelRatio(
    const flutter::MethodCall<>& call,
    std::unique_ptr<flutter::MethodResult<>> result,
    const bool reset) const {
  const auto view_id = ViewIdArg(call);
  if (!view_id.has_value()) {
    result->Error("bad_args", "viewId is not an integer");
    return;
  }
  std::optional<double> ratio;
  if (!reset) {
    const auto* args = std::get_if<EncodableMap>(call.arguments());
    const auto it = args != nullptr ? args->find(EncodableValue("ratio"))
                                    : EncodableMap::const_iterator{};
    std::optional<double> value;
    if (args != nullptr && it != args->end()) {
      if (const auto* d = std::get_if<double>(&it->second)) {
        value = *d;
      } else if (std::holds_alternative<int32_t>(it->second) ||
                 std::holds_alternative<int64_t>(it->second)) {
        value = static_cast<double>(it->second.LongValue());
      }
    }
    if (!value.has_value() || !ValidPixelRatio(*value)) {
      result->Error("bad_args",
                    fmt::format("ratio must be a number from {} to {}",
                                kMinPixelRatio, kMaxPixelRatio));
      return;
    }
    ratio = *value;
  }
  if (view_ == nullptr) {
    result->Error("not_supported", "no view in headless mode");
    return;
  }
  switch (view_->SetAppPixelRatio(*view_id, ratio)) {
    case FlutterView::SetRatioResult::kDone:
      break;
    case FlutterView::SetRatioResult::kUnknownView:
      result->Error("unknown_view", UnknownView(*view_id));
      return;
    case FlutterView::SetRatioResult::kNotSupported:
      result->Error("not_supported", "this backend cannot set view " +
                                         std::to_string(*view_id) +
                                         "'s pixel ratio");
      return;
    case FlutterView::SetRatioResult::kNotRunning:
      result->Error("not_running", "the engine is not running");
      return;
  }
  const auto reports = ReportsOf(view_);
  if (const auto r = ReportOf(reports, *view_id)) {
    result->Success(EncodableValue(ReportMap(*r, reports)));
  } else {
    result->Success();
  }
}

EncodableMap IhsPlatformHandler::SystemInfo(const FlutterView* view) {
  EncodableMap os;
  const auto release = ihs::platform_info::ReadOsRelease();
  PutString(os, "id", release.id);
  PutString(os, "versionId", release.version_id);
  PutString(os, "prettyName", release.pretty_name);
  utsname uts{};
  if (uname(&uts) == 0) {
    PutString(os, "kernel", uts.release);
    PutString(os, "machine", uts.machine);
  }
  char host[HOST_NAME_MAX + 1] = {};
  if (gethostname(host, sizeof host - 1) == 0) {
    PutString(os, "hostname", host);
  }

  EncodableMap shell;
  PutString(shell, "name", kProjectName);
  PutString(shell, "version", kProjectVersion);
  PutString(shell, "buildNumber", kBuildNumber);
  PutString(shell, "gitCommit", kGitCommitHash);
  PutString(shell, "backend",
            backend::BackendRegistry::Instance().Active().key);
  PutString(shell, "runtimeMode", RuntimeMode(view));
  shell[EncodableValue("impeller")] =
      EncodableValue(ihs::engine_switches::ImpellerActive());

  return {{EncodableValue("os"), EncodableValue(std::move(os))},
          {EncodableValue("shell"), EncodableValue(std::move(shell))}};
}

EncodableMap IhsPlatformHandler::MemoryInfo() {
  const auto m = ihs::platform_info::ReadMemoryInfo();
  EncodableMap out;
  PutBytes(out, "total", m.total);
  PutBytes(out, "available", m.available);
  PutBytes(out, "swapTotal", m.swap_total);
  PutBytes(out, "swapFree", m.swap_free);
  PutBytes(out, "cmaTotal", m.cma_total);
  PutBytes(out, "cmaFree", m.cma_free);
  PutBytes(out, "rss", m.rss);
  PutBytes(out, "peakRss", m.peak_rss);
  return out;
}

EncodableMap IhsPlatformHandler::NetworkInfo() {
  const auto n = ihs::platform_info::ReadNetworkInfo();
  EncodableList interfaces;
  for (const auto& i : n.interfaces) {
    EncodableMap itf;
    PutString(itf, "name", i.name);
    PutString(itf, "type", i.type);
    PutString(itf, "mac", i.mac);
    itf[EncodableValue("up")] = EncodableValue(i.up);
    if (i.carrier.has_value()) {
      itf[EncodableValue("carrier")] = EncodableValue(*i.carrier);
    }
    if (i.speed_mbps.has_value()) {
      itf[EncodableValue("speedMbps")] = EncodableValue(*i.speed_mbps);
    }
    if (i.mtu.has_value()) {
      itf[EncodableValue("mtu")] = EncodableValue(*i.mtu);
    }
    EncodableList addresses;
    for (const auto& a : i.addresses) {
      addresses.emplace_back(
          EncodableMap{{EncodableValue("family"), EncodableValue(a.family)},
                       {EncodableValue("address"), EncodableValue(a.address)},
                       {EncodableValue("prefix"), EncodableValue(a.prefix)}});
    }
    itf[EncodableValue("addresses")] = EncodableValue(std::move(addresses));
    interfaces.emplace_back(std::move(itf));
  }
  EncodableList routes;
  for (const auto& r : n.default_routes) {
    routes.emplace_back(EncodableMap{
        {EncodableValue("family"), EncodableValue(r.family)},
        {EncodableValue("gateway"), EncodableValue(r.gateway)},
        {EncodableValue("interface"), EncodableValue(r.interface)}});
  }
  EncodableList dns;
  for (const auto& s : n.dns_servers) {
    dns.emplace_back(s);
  }
  return {{EncodableValue("interfaces"), EncodableValue(std::move(interfaces))},
          {EncodableValue("defaultRoutes"), EncodableValue(std::move(routes))},
          {EncodableValue("dnsServers"), EncodableValue(std::move(dns))}};
}

EncodableMap IhsPlatformHandler::OutputMap(
    const OutputReport& r,
    const std::optional<ihs::backlight::Level>& backlight) {
  EncodableMap m;
  m[EncodableValue("viewId")] = EncodableValue(r.view_id);
  PutString(m, "output", r.output);
  m[EncodableValue("widthPx")] =
      EncodableValue(static_cast<int64_t>(r.width_px));
  m[EncodableValue("heightPx")] =
      EncodableValue(static_cast<int64_t>(r.height_px));
  if (r.refresh_hz > 0.0) {
    m[EncodableValue("refreshHz")] = EncodableValue(r.refresh_hz);
  }
  if (r.width_mm > 0 && r.height_mm > 0) {
    m[EncodableValue("widthMm")] =
        EncodableValue(static_cast<int64_t>(r.width_mm));
    m[EncodableValue("heightMm")] =
        EncodableValue(static_cast<int64_t>(r.height_mm));
  }
  if (r.density_dpi.has_value()) {
    m[EncodableValue("densityDpi")] = EncodableValue(*r.density_dpi);
  }
  m[EncodableValue("pixelRatio")] = EncodableValue(r.pixel_ratio);
  m[EncodableValue("outputScale")] = EncodableValue(r.output_scale);
  PutString(m, "pixelRatioSource", r.pixel_ratio_source);
  if (backlight.has_value()) {
    m[EncodableValue("backlight")] = EncodableValue(EncodableMap{
        {EncodableValue("level"),
         EncodableValue(static_cast<int64_t>(backlight->level))},
        {EncodableValue("max"),
         EncodableValue(static_cast<int64_t>(backlight->max))},
        {EncodableValue("writable"), EncodableValue(backlight->writable)}});
  }
  return m;
}

std::optional<int64_t> IhsPlatformHandler::BacklightViewId(
    const std::vector<OutputReport>& reports,
    const bool drm) {
  if (!drm) {
    return std::nullopt;
  }
  std::optional<int64_t> view_id;
  for (const auto& r : reports) {
    if (ihs::backlight::IsPanelConnector(r.output)) {
      if (view_id.has_value()) {
        // Two panels: only a backlight with a connector parent can be
        // either's.
        return std::nullopt;
      }
      view_id = r.view_id;
    }
  }
  return view_id;
}

std::optional<ihs::backlight::Device> IhsPlatformHandler::BacklightOf(
    const int64_t view_id,
    const std::vector<OutputReport>& reports) const {
  if (view_ == nullptr) {
    return std::nullopt;
  }
  const std::string& key = backend::BackendRegistry::Instance().Active().key;
  const bool drm = key.rfind("drm-", 0) == 0;
  if (!drm) {
    return std::nullopt;
  }
  return BacklightFor(view_id, reports, drm, ihs::backlight::List());
}

std::optional<ihs::backlight::Device> IhsPlatformHandler::BacklightFor(
    const int64_t view_id,
    const std::vector<OutputReport>& reports,
    const bool drm,
    const std::vector<ihs::backlight::Device>& devices) {
  const auto report = ReportOf(reports, view_id);
  if (!drm || !report.has_value()) {
    return std::nullopt;
  }
  return ihs::backlight::ForOutput(
      report->output, BacklightViewId(reports, drm) == view_id, devices);
}

std::optional<ihs::backlight::Level> IhsPlatformHandler::LevelOf(
    const ihs::backlight::Device& device) const {
  auto level = ihs::backlight::Read(device);
  if (level.has_value() && backlight_setter_) {
    level->writable = !backlight_setter_->Refused(device);
  }
  return level;
}

EncodableMap IhsPlatformHandler::ReportMap(
    const OutputReport& r,
    const std::vector<OutputReport>& reports) const {
  std::optional<ihs::backlight::Level> level;
  if (const auto device = BacklightOf(r.view_id, reports)) {
    level = LevelOf(*device);
  }
  return OutputMap(r, level);
}

void IhsPlatformHandler::SetBacklight(
    const flutter::MethodCall<>& call,
    std::unique_ptr<flutter::MethodResult<>> result) {
  const auto view_id = ViewIdArg(call);
  if (!view_id.has_value()) {
    result->Error("bad_args", "viewId is not an integer");
    return;
  }
  std::optional<int64_t> level;
  if (const auto* args = std::get_if<EncodableMap>(call.arguments())) {
    const auto it = args->find(EncodableValue("level"));
    if (it != args->end() && (std::holds_alternative<int32_t>(it->second) ||
                              std::holds_alternative<int64_t>(it->second))) {
      level = it->second.LongValue();
    }
  }
  if (!level.has_value() || *level < 0) {
    result->Error("bad_args", "level must be an integer from 0 to max");
    return;
  }
  const auto reports = ReportsOf(view_);
  const auto report = ReportOf(reports, *view_id);
  if (!report.has_value()) {
    result->Error("unknown_view", UnknownView(*view_id));
    return;
  }
  const auto device = BacklightOf(*view_id, reports);
  if (!device.has_value()) {
    result->Error("not_supported", "view " + std::to_string(*view_id) +
                                       " has no backlight the shell can set");
    return;
  }
  if (*level > device->max) {
    result->Error("bad_args",
                  fmt::format("level must be from 0 to {}", device->max));
    return;
  }
  if (!backlight_setter_) {
    backlight_setter_ = std::make_unique<ihs::backlight::Setter>();
  }
  if (!backlight_setter_->Set(*device, static_cast<uint32_t>(*level))) {
    result->Error("refused", "neither logind nor " + device->path +
                                 "/brightness would take the level");
    return;
  }
  result->Success(EncodableValue(OutputMap(*report, LevelOf(*device))));
}

void IhsPlatformHandler::OutputsChanged(
    const std::vector<OutputReport>& reports) const {
  EncodableList list;
  for (const auto& r : reports) {
    list.emplace_back(ReportMap(r, reports));
  }
  channel_->InvokeMethod(
      kEventOutputChanged,
      std::make_unique<EncodableValue>(EncodableMap{
          {EncodableValue("outputs"), EncodableValue(std::move(list))}}));
}
