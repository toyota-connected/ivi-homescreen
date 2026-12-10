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

// The ihs/platform channel's parsers and readers (#991).

#include <unistd.h>
#include <limits>

#include <filesystem>
#include <fstream>

#include "gtest/gtest.h"
#include "platform/homescreen/ihs_platform_handler.h"
#include "platform/homescreen/platform_info.h"
#include "view/output_report.h"

using namespace ihs::platform_info;

TEST(PlatformInfo, OsReleaseQuotedAndBare) {
  const auto r = ParseOsRelease(
      "# a comment\n"
      "NAME=\"Debian GNU/Linux\"\n"
      "PRETTY_NAME=\"Debian GNU/Linux 12 (bookworm)\"\n"
      "VERSION_ID='12'\n"
      "ID=debian\n");
  EXPECT_EQ(r.id, "debian");
  EXPECT_EQ(r.version_id, "12");
  EXPECT_EQ(r.pretty_name, "Debian GNU/Linux 12 (bookworm)");
}

TEST(PlatformInfo, OsReleaseEscapesAndMissingKeys) {
  const auto r = ParseOsRelease("PRETTY_NAME=\"say \\\"hi\\\"\"\nnot a line\n");
  EXPECT_EQ(r.pretty_name, "say \"hi\"");
  EXPECT_TRUE(r.id.empty());
  EXPECT_TRUE(r.version_id.empty());
}

TEST(PlatformInfo, MeminfoInBytes) {
  MemoryInfo m;
  ParseMeminfo(
      "MemTotal:        8063508 kB\n"
      "MemFree:          123456 kB\n"
      "MemAvailable:    5000000 kB\n"
      "SwapTotal:             0 kB\n"
      "SwapFree:              0 kB\n"
      "HugePages_Total:       0\n"
      "CmaTotal:         524288 kB\n"
      "CmaFree:          400000 kB\n",
      m);
  EXPECT_EQ(m.total, 8063508ULL * 1024);
  EXPECT_EQ(m.available, 5000000ULL * 1024);
  EXPECT_EQ(m.swap_total, 0U);
  EXPECT_EQ(m.cma_total, 524288ULL * 1024);
  EXPECT_EQ(m.cma_free, 400000ULL * 1024);
  EXPECT_FALSE(m.rss.has_value());
}

// A kernel without a CMA area has no Cma lines; they stay unset, not zero.
TEST(PlatformInfo, MeminfoWithoutCma) {
  MemoryInfo m;
  ParseMeminfo("MemTotal: 1024 kB\nMemAvailable: 512 kB\n", m);
  EXPECT_FALSE(m.cma_total.has_value());
  EXPECT_FALSE(m.cma_free.has_value());
}

TEST(PlatformInfo, ProcStatus) {
  MemoryInfo m;
  ParseProcStatus(
      "Name:\thomescreen\nVmHWM:\t  204800 kB\nVmRSS:\t  102400 kB\n"
      "Threads:\t12\n",
      m);
  EXPECT_EQ(m.rss, 102400ULL * 1024);
  EXPECT_EQ(m.peak_rss, 204800ULL * 1024);
  EXPECT_FALSE(m.total.has_value());
}

TEST(PlatformInfo, Ipv4DefaultRoute) {
  // 192.168.45.1 as /proc/net/route prints it on a little-endian host.
  const auto r = ParseIpv4DefaultRoutes(
      "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU"
      "\tWindow\tIRTT\n"
      "eth0\t00000000\t012DA8C0\t0003\t0\t0\t100\t00000000\t0\t0\t0\n"
      "eth0\t002DA8C0\t00000000\t0001\t0\t0\t100\t00FFFFFF\t0\t0\t0\n");
  ASSERT_EQ(r.size(), 1U);
  EXPECT_EQ(r[0].family, "ipv4");
  EXPECT_EQ(r[0].interface, "eth0");
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
  EXPECT_EQ(r[0].gateway, "192.168.45.1");
#endif
}

TEST(PlatformInfo, Ipv4RouteDownIsSkipped) {
  EXPECT_TRUE(ParseIpv4DefaultRoutes(
                  "eth0\t00000000\t012DA8C0\t0002\t0\t0\t100\t00000000\t0\t0\t0"
                  "\n")
                  .empty());
}

TEST(PlatformInfo, Ipv6DefaultRoute) {
  const auto r = ParseIpv6DefaultRoutes(
      // ::/0 via fe80::1 on wlan0
      "00000000000000000000000000000000 00 00000000000000000000000000000000 "
      "00 fe800000000000000000000000000001 00000400 00000001 00000000 00450003 "
      "   wlan0\n"
      // ::/0 with no next hop (the unreachable default on lo): skipped
      "00000000000000000000000000000000 00 00000000000000000000000000000000 "
      "00 00000000000000000000000000000000 ffffffff 00000001 00000000 00200200 "
      "      lo\n"
      // fe80::/64, not a default
      "fe800000000000000000000000000000 40 00000000000000000000000000000000 "
      "00 00000000000000000000000000000000 00000100 00000001 00000000 00000001 "
      "   wlan0\n");
  ASSERT_EQ(r.size(), 1U);
  EXPECT_EQ(r[0].family, "ipv6");
  EXPECT_EQ(r[0].gateway, "fe80::1");
  EXPECT_EQ(r[0].interface, "wlan0");
}

TEST(PlatformInfo, ResolvConf) {
  const auto s = ParseResolvConf(
      "# generated\nsearch lan\nnameserver 127.0.0.53\noptions edns0\n"
      "nameserver\t2001:db8::1\n");
  ASSERT_EQ(s.size(), 2U);
  EXPECT_EQ(s[0], "127.0.0.53");
  EXPECT_EQ(s[1], "2001:db8::1");
}

TEST(PlatformInfo, InterfaceTypes) {
  EXPECT_EQ(InterfaceType(1, false), "ethernet");
  EXPECT_EQ(InterfaceType(1, true), "wireless");
  EXPECT_EQ(InterfaceType(772, false), "loopback");
  EXPECT_EQ(InterfaceType(280, false), "can");
  EXPECT_EQ(InterfaceType(65534, false), "other");
}

// The sysfs reader, against a fake tree: a down CAN link whose carrier
// cannot be read, and an Ethernet link up at 1000 Mb/s.
TEST(PlatformInfo, ReadNetworkFromATree) {
  namespace fs = std::filesystem;
  const fs::path root = fs::temp_directory_path() /
                        ("ihs_platform_info_" + std::to_string(getpid()));
  fs::remove_all(root);
  const auto put = [&](const fs::path& rel, const std::string& text) {
    fs::create_directories((root / rel).parent_path());
    std::ofstream(root / rel) << text;
  };
  put("sys/class/net/eth0/type", "1\n");
  put("sys/class/net/eth0/address", "dc:a6:32:01:02:03\n");
  put("sys/class/net/eth0/flags", "0x1003\n");
  put("sys/class/net/eth0/carrier", "1\n");
  put("sys/class/net/eth0/speed", "1000\n");
  put("sys/class/net/eth0/mtu", "1500\n");
  put("sys/class/net/can0/type", "280\n");
  put("sys/class/net/can0/flags", "0x80\n");
  put("sys/class/net/can0/speed", "-1\n");
  put("sys/class/net/can0/mtu", "16\n");
  put("etc/resolv.conf", "nameserver 10.0.0.1\n");

  const auto n = ReadNetworkInfo(root.string());
  fs::remove_all(root);

  ASSERT_EQ(n.interfaces.size(), 2U);
  const auto& can = n.interfaces[0];  // sorted by name
  EXPECT_EQ(can.name, "can0");
  EXPECT_EQ(can.type, "can");
  EXPECT_FALSE(can.up);
  EXPECT_FALSE(can.carrier.has_value());
  EXPECT_FALSE(can.speed_mbps.has_value());
  EXPECT_TRUE(can.mac.empty());
  EXPECT_EQ(can.mtu, 16);
  const auto& eth = n.interfaces[1];
  EXPECT_EQ(eth.type, "ethernet");
  EXPECT_EQ(eth.mac, "dc:a6:32:01:02:03");
  EXPECT_TRUE(eth.up);
  EXPECT_EQ(eth.carrier, true);
  EXPECT_EQ(eth.speed_mbps, 1000);
  EXPECT_TRUE(eth.addresses.empty());  // getifaddrs is not read for a root
  EXPECT_TRUE(n.default_routes.empty());
  ASSERT_EQ(n.dns_servers.size(), 1U);
  EXPECT_EQ(n.dns_servers[0], "10.0.0.1");
}

// The host's own: whatever it has, the reader must not fail and loopback,
// where present, is typed.
TEST(PlatformInfo, ReadsTheHost) {
  const auto m = ReadMemoryInfo();
  EXPECT_TRUE(m.total.has_value());
  EXPECT_TRUE(m.rss.has_value());
  const auto n = ReadNetworkInfo();
  for (const auto& i : n.interfaces) {
    if (i.name == "lo") {
      EXPECT_EQ(i.type, "loopback");
    }
  }
}

// getOutput's reply (#953): what the shell does not know is left out.
TEST(PlatformInfo, OutputMapLeavesOutWhatIsUnknown) {
  using flutter::EncodableValue;
  OutputReport r;
  r.width_px = 1280;
  r.height_px = 720;
  r.pixel_ratio_source = "default";
  const auto m = IhsPlatformHandler::OutputMap(r);
  EXPECT_EQ(std::get<int64_t>(m.at(EncodableValue("viewId"))), 0);
  EXPECT_EQ(std::get<int64_t>(m.at(EncodableValue("widthPx"))), 1280);
  EXPECT_EQ(std::get<double>(m.at(EncodableValue("pixelRatio"))), 1.0);
  for (const char* key :
       {"output", "refreshHz", "widthMm", "heightMm", "densityDpi"}) {
    EXPECT_EQ(m.count(EncodableValue(key)), 0U) << key;
  }
}

TEST(PlatformInfo, OutputMapWithAPanel) {
  using flutter::EncodableValue;
  OutputReport r;
  r.view_id = 1;
  r.output = "DSI-2";
  r.width_px = 800;
  r.height_px = 480;
  r.refresh_hz = 60.0;
  r.width_mm = 155;
  r.height_mm = 86;
  r.density_dpi = 131.0;
  r.pixel_ratio = 1.05;
  r.pixel_ratio_source = "reference_dpi";
  const auto m = IhsPlatformHandler::OutputMap(r);
  EXPECT_EQ(std::get<int64_t>(m.at(EncodableValue("viewId"))), 1);
  EXPECT_EQ(std::get<std::string>(m.at(EncodableValue("output"))), "DSI-2");
  EXPECT_EQ(std::get<int64_t>(m.at(EncodableValue("widthMm"))), 155);
  EXPECT_EQ(std::get<double>(m.at(EncodableValue("densityDpi"))), 131.0);
  EXPECT_EQ(std::get<std::string>(m.at(EncodableValue("pixelRatioSource"))),
            "reference_dpi");
}

TEST(PlatformInfo, PixelRatioBounds) {
  EXPECT_TRUE(IhsPlatformHandler::ValidPixelRatio(1.0));
  EXPECT_TRUE(
      IhsPlatformHandler::ValidPixelRatio(IhsPlatformHandler::kMinPixelRatio));
  EXPECT_TRUE(
      IhsPlatformHandler::ValidPixelRatio(IhsPlatformHandler::kMaxPixelRatio));
  EXPECT_FALSE(IhsPlatformHandler::ValidPixelRatio(0.0));
  EXPECT_FALSE(IhsPlatformHandler::ValidPixelRatio(-1.0));
  EXPECT_FALSE(IhsPlatformHandler::ValidPixelRatio(0.2));
  EXPECT_FALSE(IhsPlatformHandler::ValidPixelRatio(8.5));
  EXPECT_FALSE(IhsPlatformHandler::ValidPixelRatio(
      std::numeric_limits<double>::quiet_NaN()));
  EXPECT_FALSE(IhsPlatformHandler::ValidPixelRatio(
      std::numeric_limits<double>::infinity()));
}
