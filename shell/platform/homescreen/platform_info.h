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

#pragma once

// What the ihs/platform channel reports about the host (#991): the OS, memory
// and network, read from /etc, /proc and /sys. The parsers take the files'
// text and the readers take their root, so both are testable without the
// host's own files.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ihs::platform_info {

// /etc/os-release, or /usr/lib/os-release where /etc has none.
struct OsRelease {
  std::string id;           // ID
  std::string version_id;   // VERSION_ID
  std::string pretty_name;  // PRETTY_NAME
};

// os-release is shell-like assignments, one per line; a value may be quoted.
// Unknown keys and comments are skipped.
OsRelease ParseOsRelease(std::string_view text);

// Reads /etc/os-release under @p root, falling back to /usr/lib/os-release.
OsRelease ReadOsRelease(const std::string& root = "");

// Sizes in bytes; a field the kernel did not report is unset (CMA, for one,
// exists only when the kernel has a CMA area).
struct MemoryInfo {
  std::optional<uint64_t> total;      // MemTotal
  std::optional<uint64_t> available;  // MemAvailable
  std::optional<uint64_t> swap_total;
  std::optional<uint64_t> swap_free;
  std::optional<uint64_t> cma_total;
  std::optional<uint64_t> cma_free;
  std::optional<uint64_t> rss;       // this process: VmRSS
  std::optional<uint64_t> peak_rss;  // this process: VmHWM
};

// /proc/meminfo: the system fields of @p out.
void ParseMeminfo(std::string_view text, MemoryInfo& out);
// /proc/self/status: the process fields of @p out.
void ParseProcStatus(std::string_view text, MemoryInfo& out);

MemoryInfo ReadMemoryInfo(const std::string& root = "");

struct Address {
  std::string family;  // "ipv4" | "ipv6"
  std::string address;
  int prefix = 0;
};

struct Interface {
  std::string name;
  // "ethernet" | "wireless" | "loopback" | "can" | "other"
  std::string type;
  std::string mac;  // empty when the link has none (CAN, loopback's zeros)
  bool up = false;  // administratively up (IFF_UP)
  std::optional<bool> carrier;
  std::optional<int64_t> speed_mbps;  // unset when unknown or not applicable
  std::optional<int64_t> mtu;
  std::vector<Address> addresses;
};

struct Route {
  std::string family;  // "ipv4" | "ipv6"
  std::string gateway;
  std::string interface;
};

struct NetworkInfo {
  std::vector<Interface> interfaces;
  std::vector<Route> default_routes;
  std::vector<std::string> dns_servers;
};

// "1" (ARPHRD_ETHER) etc. from /sys/class/net/<if>/type; @p wireless when the
// interface has a "wireless" or "phy80211" entry.
std::string InterfaceType(int arphrd, bool wireless);

// /proc/net/route: the default (destination 0, mask 0) entries.
std::vector<Route> ParseIpv4DefaultRoutes(std::string_view text);
// /proc/net/ipv6_route: the ::/0 entries with a gateway.
std::vector<Route> ParseIpv6DefaultRoutes(std::string_view text);
// /etc/resolv.conf: the nameserver lines, in order.
std::vector<std::string> ParseResolvConf(std::string_view text);

// Interfaces from /sys/class/net under @p root, their addresses from
// getifaddrs (which only sees the host's own, so a non-empty root gets none),
// default routes from /proc/net, DNS from /etc/resolv.conf.
NetworkInfo ReadNetworkInfo(const std::string& root = "");

}  // namespace ihs::platform_info
