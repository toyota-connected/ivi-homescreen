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

// [view] pixel_ratio and [view] reference_dpi: two ways of setting the pixel
// ratio. A later layer that sets one replaces what an earlier layer set with
// the other, as a later layer wins for every other key; one layer setting
// both keeps both, and pixel_ratio wins. reference_dpi must be a positive,
// finite number: ignored with an error in TOML, fatal on the command line,
// as for msaa_samples.

#include "gtest/gtest.h"

#include <string>
#include <vector>

#include <configuration/configuration.h>

namespace {

// ParseArgcArgv resolves a bundle, so every CLI case needs a valid -b.
constexpr char kSourceRoot[] = SOURCE_ROOT_DIR;

// Applies @p doc's [view] table to @p config, as one TOML layer does.
void ApplyViewLayer(const std::string& doc, Configuration::Config& config) {
  toml::parse_result parsed = toml::parse(doc);
  ASSERT_TRUE(parsed) << "test TOML failed to parse";
  toml::table tbl = std::move(parsed).table();
  toml::table* view = tbl["view"].as_table();
  ASSERT_NE(view, nullptr);
  Configuration::get_view_parameters(view, config);
}

Configuration::Config ParseView(const std::string& doc) {
  Configuration::Config config{};
  ApplyViewLayer(doc, config);
  return config;
}

// Runs the real CLI parser over @p args (argv[0] and -b are added here).
std::vector<Configuration::Config> ParseCli(std::vector<const char*> args) {
  std::vector<const char*> argv;
  argv.push_back("homescreen");
  argv.push_back("-b");
  argv.push_back(kSourceRoot);
  for (auto* a : args) {
    argv.push_back(a);
  }
  return Configuration::ParseArgcArgv(static_cast<int>(argv.size()),
                                      argv.data());
}

}  // namespace

// ---------------------------------------------------------------------------
// TOML values
// ---------------------------------------------------------------------------

TEST(HomescreenConfigurationPixelRatio, TomlAcceptsAFloatOrAnInteger) {
  const auto f = ParseView("[view]\nreference_dpi = 124.7\n");
  ASSERT_TRUE(f.view.reference_dpi.has_value());
  EXPECT_DOUBLE_EQ(*f.view.reference_dpi, 124.7);

  const auto i = ParseView("[view]\nreference_dpi = 96\n");
  ASSERT_TRUE(i.view.reference_dpi.has_value());
  EXPECT_DOUBLE_EQ(*i.view.reference_dpi, 96.0);
}

TEST(HomescreenConfigurationPixelRatio, TomlIgnoresANonPositiveValue) {
  EXPECT_FALSE(ParseView("[view]\nreference_dpi = 0.0\n")
                   .view.reference_dpi.has_value());
  EXPECT_FALSE(ParseView("[view]\nreference_dpi = -96\n")
                   .view.reference_dpi.has_value());
}

TEST(HomescreenConfigurationPixelRatio, TomlIgnoresANonFiniteValue) {
  EXPECT_FALSE(ParseView("[view]\nreference_dpi = inf\n")
                   .view.reference_dpi.has_value());
  EXPECT_FALSE(ParseView("[view]\nreference_dpi = -inf\n")
                   .view.reference_dpi.has_value());
  EXPECT_FALSE(ParseView("[view]\nreference_dpi = nan\n")
                   .view.reference_dpi.has_value());
}

// An ignored value is not a layer setting reference_dpi, so it does not clear
// an earlier pixel_ratio either.
TEST(HomescreenConfigurationPixelRatio, AnIgnoredValueReplacesNothing) {
  Configuration::Config config{};
  ApplyViewLayer("[view]\npixel_ratio = 1.5\n", config);
  ApplyViewLayer("[view]\nreference_dpi = nan\n", config);
  ASSERT_TRUE(config.view.pixel_ratio.has_value());
  EXPECT_DOUBLE_EQ(*config.view.pixel_ratio, 1.5);
}

// ---------------------------------------------------------------------------
// Layers: TOML over TOML (bundle config.toml, then the --config master)
// ---------------------------------------------------------------------------

TEST(HomescreenConfigurationPixelRatio, ALaterReferenceDpiReplacesPixelRatio) {
  Configuration::Config config{};
  ApplyViewLayer("[view]\npixel_ratio = 1.0\n", config);
  ApplyViewLayer("[view]\nreference_dpi = 124.7\n", config);
  EXPECT_FALSE(config.view.pixel_ratio.has_value());
  ASSERT_TRUE(config.view.reference_dpi.has_value());
  EXPECT_DOUBLE_EQ(*config.view.reference_dpi, 124.7);
}

TEST(HomescreenConfigurationPixelRatio, ALaterPixelRatioReplacesReferenceDpi) {
  Configuration::Config config{};
  ApplyViewLayer("[view]\nreference_dpi = 124.7\n", config);
  ApplyViewLayer("[view]\npixel_ratio = 1.5\n", config);
  EXPECT_FALSE(config.view.reference_dpi.has_value());
  ASSERT_TRUE(config.view.pixel_ratio.has_value());
  EXPECT_DOUBLE_EQ(*config.view.pixel_ratio, 1.5);
}

TEST(HomescreenConfigurationPixelRatio, OneLayerSettingBothKeepsBoth) {
  const auto config =
      ParseView("[view]\npixel_ratio = 1.5\nreference_dpi = 124.7\n");
  EXPECT_TRUE(config.view.pixel_ratio.has_value());
  EXPECT_TRUE(config.view.reference_dpi.has_value());
}

// ---------------------------------------------------------------------------
// Layers: the command line over TOML
// ---------------------------------------------------------------------------

TEST(HomescreenConfigurationPixelRatio, CliReferenceDpiReplacesTomlPixelRatio) {
  Configuration::Config from_toml{};
  from_toml.view.pixel_ratio = 1.0;
  Configuration::Config from_cli{};
  from_cli.view.reference_dpi = 124.7;

  Configuration::get_cli_override(from_toml.view.bundle_path, from_toml,
                                  from_cli);

  EXPECT_FALSE(from_toml.view.pixel_ratio.has_value());
  ASSERT_TRUE(from_toml.view.reference_dpi.has_value());
  EXPECT_DOUBLE_EQ(*from_toml.view.reference_dpi, 124.7);
}

TEST(HomescreenConfigurationPixelRatio, CliPixelRatioReplacesTomlReferenceDpi) {
  Configuration::Config from_toml{};
  from_toml.view.reference_dpi = 124.7;
  Configuration::Config from_cli{};
  from_cli.view.pixel_ratio = 2.0;

  Configuration::get_cli_override(from_toml.view.bundle_path, from_toml,
                                  from_cli);

  EXPECT_FALSE(from_toml.view.reference_dpi.has_value());
  ASSERT_TRUE(from_toml.view.pixel_ratio.has_value());
  EXPECT_DOUBLE_EQ(*from_toml.view.pixel_ratio, 2.0);
}

TEST(HomescreenConfigurationPixelRatio, AnUnsetCliLeavesTomlAlone) {
  Configuration::Config from_toml{};
  from_toml.view.reference_dpi = 124.7;
  const Configuration::Config from_cli{};

  Configuration::get_cli_override(from_toml.view.bundle_path, from_toml,
                                  from_cli);

  ASSERT_TRUE(from_toml.view.reference_dpi.has_value());
  EXPECT_DOUBLE_EQ(*from_toml.view.reference_dpi, 124.7);
}

// ---------------------------------------------------------------------------
// --reference-dpi
// ---------------------------------------------------------------------------

TEST(HomescreenConfigurationPixelRatio, CliAcceptsAPositiveValue) {
  const auto configs = ParseCli({"--reference-dpi", "124.7"});
  ASSERT_FALSE(configs.empty());
  ASSERT_TRUE(configs.front().view.reference_dpi.has_value());
  EXPECT_DOUBLE_EQ(*configs.front().view.reference_dpi, 124.7);
}

TEST(HomescreenConfigurationPixelRatioDeathTest, CliRejectsZero) {
  EXPECT_EXIT(ParseCli({"--reference-dpi", "0"}),
              ::testing::ExitedWithCode(EXIT_FAILURE), "");
}

TEST(HomescreenConfigurationPixelRatioDeathTest, CliRejectsANegativeValue) {
  EXPECT_EXIT(ParseCli({"--reference-dpi=-96"}),
              ::testing::ExitedWithCode(EXIT_FAILURE), "");
}

TEST(HomescreenConfigurationPixelRatioDeathTest, CliRejectsANonFiniteValue) {
  EXPECT_EXIT(ParseCli({"--reference-dpi", "inf"}),
              ::testing::ExitedWithCode(EXIT_FAILURE), "");
  EXPECT_EXIT(ParseCli({"--reference-dpi", "nan"}),
              ::testing::ExitedWithCode(EXIT_FAILURE), "");
}
