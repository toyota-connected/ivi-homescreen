// SPDX-License-Identifier: Apache-2.0
// Copyright 2023 ivi-homescreen contributors

#include <filesystem>
#include <stdexcept>

#include "gtest/gtest.h"

#include <configuration/configuration.h>
#include <rapidjson/document.h>
#include "unit_test_utils.h"

static constexpr char kSourceRoot[] = SOURCE_ROOT_DIR;
static constexpr char kUnitTestAppBundle[] = UNIT_TEST_APP_BUNDLE;

/****************************************************************
Test Case Name.Test Name： HomescreenConfigurationParseConfig_Lv1Normal001
Use Case Name: Initialization
Test Summary：Test ParseConfig for default value
***************************************************************/

TEST(HomescreenConfigurationParseConfig, Lv1Normal001) {
  struct Configuration::Config config{};
  config.bundle_paths.emplace_back(kUnitTestAppBundle);

  // call target function
  std::vector<struct Configuration::Config> configs =
      Configuration::parse_config(config);

  const auto& [app_id, cursor_theme, disable_cursor, wayland_event_mask,
               debug_backend, bundle_paths, msaa_samples, enable_mcp,
               mcp_allowed_tools, view, hud, memory_pressure, config_file] =
      configs.back();

  EXPECT_EQ("com.toyotaconnected.homescreen", app_id);
  EXPECT_EQ(false, disable_cursor.value_or(false));
  EXPECT_EQ(false, debug_backend.value_or(false));
  // The MCP surface is opt-in: absent from config means off, never inherited.
  EXPECT_EQ(false, enable_mcp.value_or(false));
  EXPECT_EQ(kBundlePath, view.bundle_path);
  EXPECT_EQ("NORMAL", view.window_type);
  EXPECT_EQ(0, view.wl_output_index.value_or(0));
  EXPECT_EQ(1920, view.width.value_or(kDefaultViewWidth));
  EXPECT_EQ(720, view.height.value_or(kDefaultViewHeight));
  EXPECT_EQ(false, view.fullscreen.value_or(false));
  EXPECT_EQ(1, view.pixel_ratio.value_or(kDefaultPixelRatio));
  EXPECT_EQ(0, view.accessibility_features.value_or(0));
}

/****************************************************************
Test Case Name.Test Name：
HomescreenConfigurationConfigFromArgcArgv_Lv1Normal001 Use Case Name:
Initialization Test Summary：Test the function of ConfigFromArgcArgv
***************************************************************/

TEST(HomescreenConfigurationParseArgcArgv, Lv1Normal001) {
  // ParseArgcArgv validates that the bundle path is an existing directory.
  // kUnitTestAppBundle (/home/root) is only valid on a target device.  Use
  // the test source root (SOURCE_ROOT_DIR) which is guaranteed to exist on
  // every machine that builds the tests.
  constexpr int argc = 26;
  const char* argv[26] = {"homescreen",
                          "-b",
                          kSourceRoot,
                          "-a",
                          "2",
                          "-c",
                          "-d",
                          "-f",
                          "-w",
                          "800",
                          "--height",
                          "600",
                          "-p",
                          "2.0",
                          "-t",
                          "DMZ-White",
                          "--window-type",
                          "NORMAL",
                          "-o",
                          "1",
                          "--xdg-shell-app-id",
                          "homescreen",
                          "--wayland-event-mask",
                          "pointer-axis",
                          "--ivi-surface-id",
                          "1"};
  char** argv_p = reinterpret_cast<char**>(&argv);

  // call target function
  const auto configs = Configuration::ParseArgcArgv(argc, argv_p);

  const auto& [app_id, cursor_theme, disable_cursor, wayland_event_mask,
               debug_backend, bundle_paths, msaa_samples, enable_mcp,
               mcp_allowed_tools, view, hud, memory_pressure, config_file] =
      configs.back();
  // check result

  EXPECT_EQ(kSourceRoot, view.bundle_path);
  EXPECT_EQ(2, view.accessibility_features.value_or(0));
  EXPECT_EQ(true, disable_cursor.value_or(false));
  EXPECT_EQ(true, debug_backend.value_or(false));
  EXPECT_EQ(true, view.fullscreen.value_or(false));
  EXPECT_EQ(800, view.width.value_or(kDefaultViewWidth));
  EXPECT_EQ(600, view.height.value_or(kDefaultViewHeight));
  EXPECT_EQ(2, view.pixel_ratio.value_or(kDefaultPixelRatio));
  EXPECT_EQ("DMZ-White", cursor_theme);
  EXPECT_EQ("NORMAL", view.window_type);
  EXPECT_EQ(1, view.wl_output_index.value_or(0));
  EXPECT_EQ("homescreen", app_id);
  EXPECT_EQ("pointer-axis", wayland_event_mask);
  EXPECT_EQ("NORMAL", view.window_type);
  EXPECT_EQ(1, view.ivi_surface_id);
}

/****************************************************************
Test Case Name.Test Name： HomescreenConfigurationgetView_Lv1Normal001
Use Case Name: Initialization
Test Summary：Test getView with view key
***************************************************************/
TEST(HomescreenConfigurationGetTomlConfig, Lv1Normal001) {
  // set test parameters
  Configuration::Config config{};
  std::filesystem::path config_toml_path = kSourceRoot;
  config_toml_path /= "files/GetTomlConfig_Lv1Normal001.toml";

  // call target function
  Configuration::get_toml_config(config_toml_path.c_str(), config);

  // check result
  EXPECT_EQ("gallery", config.app_id);
  EXPECT_EQ("Coolbeans", config.cursor_theme);
  EXPECT_EQ(true, config.disable_cursor.value_or(false));
  EXPECT_EQ("keyboard", config.wayland_event_mask);
  EXPECT_EQ(false, config.debug_backend.value_or(false));

  EXPECT_EQ("NORMAL", config.view.window_type);
  EXPECT_EQ(2, config.view.wl_output_index.value_or(0));
  EXPECT_EQ(1920, config.view.width.value_or(kDefaultViewWidth));
  EXPECT_EQ(1080, config.view.height.value_or(kDefaultViewHeight));
  EXPECT_EQ(4.5, config.view.pixel_ratio.value_or(kDefaultPixelRatio));
  EXPECT_EQ(5002, config.view.ivi_surface_id);
  EXPECT_EQ(52, config.view.accessibility_features.value_or(0));
  EXPECT_EQ(false, config.view.fullscreen.value_or(false));
  EXPECT_EQ(2, config.view.engine_args.size());
  EXPECT_EQ("--enable-asserts", config.view.engine_args[0]);
  EXPECT_EQ("--verbose-logging", config.view.engine_args[1]);
  EXPECT_EQ(10, config.view.activation_area_x);
  EXPECT_EQ(10, config.view.activation_area_y);
  EXPECT_EQ(1024, config.view.activation_area_width);
  EXPECT_EQ(768, config.view.activation_area_height);
}
/****************************************************************
Test Case Name.Test Name： HomescreenConfigurationgetView_Lv1Normal002
Use Case Name: Initialization
Test Summary：Test getView without view param
***************************************************************/

TEST(HomescreenConfigurationGetTomlConfig, Lv1Normal002) {
  // set test parameters
  Configuration::Config config{};
  std::filesystem::path config_toml_path = kSourceRoot;
  config_toml_path /= "files/GetTomlConfig_Lv1Normal002.toml";

  // call target function
  Configuration::get_toml_config(config_toml_path.c_str(), config);

  // check result
  EXPECT_EQ("gallery", config.app_id);
  EXPECT_EQ("Coolbeans", config.cursor_theme);
  EXPECT_EQ(true, config.disable_cursor.value_or(false));
  EXPECT_EQ("keyboard", config.wayland_event_mask);
  EXPECT_EQ(false, config.debug_backend.value_or(false));

  EXPECT_EQ("", config.view.bundle_path);
  EXPECT_EQ("", config.view.window_type);
  EXPECT_EQ(0, config.view.wl_output_index.value_or(0));
  EXPECT_EQ(kDefaultViewWidth, config.view.width.value_or(kDefaultViewWidth));
  EXPECT_EQ(kDefaultViewHeight,
            config.view.height.value_or(kDefaultViewHeight));
  EXPECT_EQ(kDefaultPixelRatio,
            config.view.pixel_ratio.value_or(kDefaultPixelRatio));
  EXPECT_EQ(0, config.view.ivi_surface_id.value_or(0));
  EXPECT_EQ(0, config.view.accessibility_features.value_or(0));
  EXPECT_EQ(false, config.view.fullscreen.value_or(false));
  EXPECT_EQ(0, config.view.engine_args.size());
  EXPECT_EQ(0, config.view.activation_area_x);
  EXPECT_EQ(0, config.view.activation_area_y);
  EXPECT_EQ(0, config.view.activation_area_width);
  EXPECT_EQ(0, config.view.activation_area_height);
}

/****************************************************************
Test Case Name.Test Name： HomescreenConfigurationGetTomlConfig_Backend
Use Case Name: Initialization
Test Summary：[view.backend] / [view.backend.drm] nesting maps to view.drm_*
***************************************************************/
TEST(HomescreenConfigurationGetTomlConfig, Backend) {
  Configuration::Config config{};
  std::filesystem::path config_toml_path = kSourceRoot;
  config_toml_path /= "files/GetTomlConfig_Backend.toml";

  Configuration::get_toml_config(config_toml_path.c_str(), config);

  EXPECT_EQ("drm-kms-vulkan", config.view.backend.value_or(""));
  EXPECT_EQ("/dev/dri/card0", config.view.drm_device.value_or(""));
  EXPECT_EQ("eDP-1", config.view.drm_connector.value_or(""));
  EXPECT_EQ("1920x1080@60", config.view.drm_mode.value_or(""));
  EXPECT_EQ(90, config.view.drm_rotation.value_or(0));
  EXPECT_EQ(true, config.view.drm_no_seat.value_or(false));
}

/****************************************************************
Test Case Name.Test Name： HomescreenConfigurationGetTomlConfig_Output
Use Case Name: Initialization
Test Summary：[view.output] — the `name` convenience fills both the wl_output
and DRM connector fields; serial / preload / on_disconnect parse.
***************************************************************/
TEST(HomescreenConfigurationGetTomlConfig, Output) {
  Configuration::Config config{};
  std::filesystem::path config_toml_path = kSourceRoot;
  config_toml_path /= "files/GetTomlConfig_Output.toml";

  Configuration::get_toml_config(config_toml_path.c_str(), config);

  // `name` fills both backend name fields.
  EXPECT_EQ("DP-2", config.view.output.wl_name.value_or(""));
  EXPECT_EQ("DP-2", config.view.output.drm_connector.value_or(""));
  EXPECT_EQ("SN-1234", config.view.output.edid_serial.value_or(""));
  EXPECT_TRUE(config.view.output.preload);
  EXPECT_EQ(homescreen::OutputMatch::OnDisconnect::kTeardown,
            config.view.output.on_disconnect);
  EXPECT_FALSE(config.view.output.empty());
}

/****************************************************************
Test Case Name.Test Name： HomescreenConfigurationGetTomlConfig_OutputArray
Use Case Name: Initialization
Test Summary：A [[view.output]] array binds the first entry as the primary and
the rest as additional_outputs. Applying the same file twice to one Config (as
a bundle config.toml layered under a master --config) must replace the extras,
not concatenate them.
***************************************************************/
TEST(HomescreenConfigurationGetTomlConfig, OutputArray) {
  Configuration::Config config{};
  std::filesystem::path config_toml_path = kSourceRoot;
  config_toml_path /= "files/GetTomlConfig_OutputArray.toml";

  Configuration::get_toml_config(config_toml_path.c_str(), config);

  // Primary = first entry; one extra = second entry.
  EXPECT_EQ("DP-1", config.view.output.wl_name.value_or(""));
  ASSERT_EQ(1u, config.view.additional_outputs.size());
  EXPECT_EQ("HDMI-1",
            config.view.additional_outputs.front().wl_name.value_or(""));

  // Layering a second time (a later config layer) replaces the extras rather
  // than appending — the count stays 1, it does not grow to 2.
  Configuration::get_toml_config(config_toml_path.c_str(), config);
  ASSERT_EQ(1u, config.view.additional_outputs.size());
  EXPECT_EQ("HDMI-1",
            config.view.additional_outputs.front().wl_name.value_or(""));
}

/****************************************************************
Test Case Name.Test Name： HomescreenConfigurationGetTomlConfig_OutputRotation
Use Case Name: Initialization
Test Summary：Each additional [[view.output]] carries its own rotation; unset
is no rotation, and one that is not 0/90/180/270 is dropped.
***************************************************************/
TEST(HomescreenConfigurationGetTomlConfig, OutputRotation) {
  Configuration::Config config{};
  std::filesystem::path config_toml_path = kSourceRoot;
  config_toml_path /= "files/GetTomlConfig_OutputRotation.toml";

  Configuration::get_toml_config(config_toml_path.c_str(), config);

  EXPECT_FALSE(config.view.output.rotation.has_value());
  ASSERT_EQ(3u, config.view.additional_outputs.size());
  EXPECT_EQ(90, config.view.additional_outputs[0].rotation.value_or(-1));
  EXPECT_FALSE(config.view.additional_outputs[1].rotation.has_value());
  EXPECT_FALSE(config.view.additional_outputs[2].rotation.has_value());
}

/****************************************************************
Test Case Name.Test Name： HomescreenConfigurationGetTomlConfig_OutputMode
Use Case Name: Initialization
Test Summary：Each additional [[view.output]] carries its own mode; unset, and
an empty one, is none.
***************************************************************/
TEST(HomescreenConfigurationGetTomlConfig, OutputMode) {
  Configuration::Config config{};
  std::filesystem::path config_toml_path = kSourceRoot;
  config_toml_path /= "files/GetTomlConfig_OutputMode.toml";

  Configuration::get_toml_config(config_toml_path.c_str(), config);

  ASSERT_EQ(3u, config.view.additional_outputs.size());
  EXPECT_EQ("1920x1080@60",
            config.view.additional_outputs[0].mode.value_or(""));
  EXPECT_FALSE(config.view.additional_outputs[1].mode.has_value());
  EXPECT_FALSE(config.view.additional_outputs[2].mode.has_value());
}

/****************************************************************
Test Case Name.Test Name： HomescreenConfigurationGetTomlConfig_OutputDevice
Use Case Name: Initialization
Test Summary：An additional [[view.output]] can name the card it is on; unset
or empty is the view's card.
***************************************************************/
TEST(HomescreenConfigurationGetTomlConfig, OutputDevice) {
  Configuration::Config config{};
  std::filesystem::path config_toml_path = kSourceRoot;
  config_toml_path /= "files/GetTomlConfig_OutputDevice.toml";

  Configuration::get_toml_config(config_toml_path.c_str(), config);

  EXPECT_FALSE(config.view.output.drm_device.has_value());
  ASSERT_EQ(2u, config.view.additional_outputs.size());
  EXPECT_EQ("/dev/dri/card1",
            config.view.additional_outputs[0].drm_device.value_or(""));
  EXPECT_FALSE(config.view.additional_outputs[1].drm_device.has_value());
}

/****************************************************************
Test Case Name.Test Name： HomescreenConfigurationGetTomlConfig_OutputSurfaceId
Use Case Name: Initialization
Test Summary：Each additional [[view.output]] may carry its window's ivi surface
id; one that is not a positive 32-bit id is dropped, and an entry without one
gets the view's surface_id plus its view number (#963).
***************************************************************/
TEST(HomescreenConfigurationGetTomlConfig, OutputSurfaceId) {
  Configuration::Config config{};
  std::filesystem::path config_toml_path = kSourceRoot;
  config_toml_path /= "files/GetTomlConfig_OutputSurfaceId.toml";

  Configuration::get_toml_config(config_toml_path.c_str(), config);

  ASSERT_EQ(4u, config.view.additional_outputs.size());
  const auto& extra = config.view.additional_outputs;
  EXPECT_EQ(2001u, extra[0].ivi_surface_id.value_or(0));
  EXPECT_FALSE(extra[1].ivi_surface_id.has_value());
  EXPECT_FALSE(extra[2].ivi_surface_id.has_value());
  EXPECT_FALSE(extra[3].ivi_surface_id.has_value());

  const uint32_t base = config.view.ivi_surface_id.value_or(0);
  EXPECT_EQ(1000u, base);
  EXPECT_EQ(2001u, homescreen::SurfaceIdForView(extra[0], base, 1));
  EXPECT_EQ(1002u, homescreen::SurfaceIdForView(extra[1], base, 2));
  // No id to give: ivi-shell has none to derive from.
  EXPECT_EQ(0u, homescreen::SurfaceIdForView(extra[1], 0, 2));
  // An entry's own id stands without a base, too.
  EXPECT_EQ(2001u, homescreen::SurfaceIdForView(extra[0], 0, 1));
}

/****************************************************************
Test Case Name.Test Name： HomescreenConfigurationParseConfig_MultiView
Use Case Name: Initialization
Test Summary：A --config master file yields one Config per [[view]], each with
its own activation area (proves per-view, not global) and full-extent default.
***************************************************************/
TEST(HomescreenConfigurationParseConfig, MultiView) {
  Configuration::Config config{};
  std::filesystem::path master = kSourceRoot;
  master /= "files/ParseConfig_MultiView.toml";
  config.config_file = master.string();

  const auto configs = Configuration::parse_config(config);
  ASSERT_EQ(2u, configs.size());

  // view A: explicit activation area.
  EXPECT_EQ("cluster-suite", configs[0].app_id);
  EXPECT_EQ("agl", configs[0].view.shell.value_or(""));
  EXPECT_EQ("BG", configs[0].view.window_type);
  EXPECT_EQ(0, configs[0].view.activation_area_x);
  EXPECT_EQ(60, configs[0].view.activation_area_y);
  EXPECT_EQ(1920, configs[0].view.activation_area_width);
  EXPECT_EQ(1020, configs[0].view.activation_area_height);

  // view B: an omitted activation area stays zero, which is how the protocol
  // says unset. Filling it with the view extent asked agl-compositor for the
  // whole output, which it refuses -- it takes an area only while that area is
  // strictly smaller than the output -- so the request could only ever fail.
  EXPECT_EQ("cluster-suite", configs[1].app_id);
  EXPECT_EQ(0, configs[1].view.activation_area_x);
  EXPECT_EQ(0, configs[1].view.activation_area_y);
  EXPECT_EQ(0, configs[1].view.activation_area_width);
  EXPECT_EQ(0, configs[1].view.activation_area_height);

  // The whole point: per-view areas differ rather than sharing one global rect.
  EXPECT_NE(configs[0].view.activation_area_height,
            configs[1].view.activation_area_height);

  // Bundle paths resolve relative to the master file's directory.
  EXPECT_NE(std::string::npos, configs[0].view.bundle_path.find("viewA"));
  EXPECT_NE(std::string::npos, configs[1].view.bundle_path.find("viewB"));
}

/****************************************************************
Test Case Name.Test Name： HomescreenConfigurationParseConfig_LayeredMerge
Use Case Name: Initialization
Test Summary：--config view entry overrides the bundle's own config per-key,
while unset keys fall through to the bundle config.
***************************************************************/
TEST(HomescreenConfigurationParseConfig, LayeredMerge) {
  Configuration::Config config{};
  std::filesystem::path master = kSourceRoot;
  master /= "files/Merge.toml";
  config.config_file = master.string();

  const auto configs = Configuration::parse_config(config);
  ASSERT_EQ(1u, configs.size());
  const auto& v = configs[0];

  EXPECT_EQ("from-master", v.app_id);          // master [global] overrides
  EXPECT_EQ(800, v.view.width.value_or(0));    // fell through from bundle
  EXPECT_EQ(1200, v.view.height.value_or(0));  // overridden by master view
  EXPECT_EQ("BG", v.view.window_type);         // overridden by master view
  EXPECT_EQ(1, v.view.activation_area_x);      // fell through from bundle
  EXPECT_EQ(2, v.view.activation_area_y);
  EXPECT_EQ(3, v.view.activation_area_width);
  EXPECT_EQ(4, v.view.activation_area_height);
}

/****************************************************************
Test Case Name.Test Name： HomescreenConfigurationGetTomlConfig_Lease
Use Case Name: Initialization
Test Summary：[view.backend.lease] is read, including the lease name the
drm-lease-manager backend asks the AGL DRM lease manager for (#1002).
***************************************************************/
TEST(HomescreenConfigurationGetTomlConfig, Lease) {
  Configuration::Config config{};
  std::filesystem::path config_toml_path = kSourceRoot;
  config_toml_path /= "files/GetTomlConfig_Lease.toml";

  Configuration::get_toml_config(config_toml_path.c_str(), config);

  EXPECT_EQ("drm-lease-manager", config.view.backend.value_or(""));
  EXPECT_EQ("card0-HDMI-A-1", config.view.lease_name.value_or(""));
  EXPECT_EQ("HDMI-A-1", config.view.lease_connector.value_or(""));
  EXPECT_EQ("gate", config.view.lease_on_revoke.value_or(""));
  EXPECT_EQ("off", config.view.lease_input.value_or(""));
}

/****************************************************************
Test Case Name.Test Name： HomescreenConfigurationParseArgcArgv_LeaseFlags
Use Case Name: Initialization
Test Summary：--lease-* flags reach the bundle's config; they were parsed and
then dropped before #1002.
***************************************************************/
TEST(HomescreenConfigurationParseArgcArgv, LeaseFlags) {
  constexpr int argc = 11;
  const char* argv[argc] = {"homescreen",
                            "-b",
                            kSourceRoot,
                            "--backend=drm-lease-manager-vulkan",
                            "--lease-name=card2-Virtual-2",
                            "--lease-connector=Virtual-2",
                            "--lease-on-revoke=gate",
                            "--lease-input=on",
                            "--lease-device=1",
                            "--lease-timeout-ms",
                            "1234"};
  char** argv_p = reinterpret_cast<char**>(&argv);

  const auto configs = Configuration::ParseArgcArgv(argc, argv_p);
  ASSERT_FALSE(configs.empty());
  const auto& view = configs.back().view;
  EXPECT_EQ("drm-lease-manager-vulkan", view.backend.value_or(""));
  EXPECT_EQ("card2-Virtual-2", view.lease_name.value_or(""));
  EXPECT_EQ("Virtual-2", view.lease_connector.value_or(""));
  EXPECT_EQ("gate", view.lease_on_revoke.value_or(""));
  EXPECT_EQ("on", view.lease_input.value_or(""));
  EXPECT_EQ("1", view.lease_device.value_or(""));
  EXPECT_EQ(1234u, view.lease_timeout_ms.value_or(0));
}
