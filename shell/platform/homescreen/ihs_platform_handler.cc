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
#include <string>

#include <flutter/standard_method_codec.h>

#include "backend/backend_registry.h"
#include "config/common.h"
#include "engine_switches.h"
#include "libflutter_engine.h"
#include "platform/homescreen/platform_info.h"
#include "view/flutter_view.h"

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
        } else {
          result->NotImplemented();
        }
      });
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
