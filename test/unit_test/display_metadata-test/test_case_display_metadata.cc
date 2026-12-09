/*
 * Copyright 2020-2026 Toyota Connected North America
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

// The FlutterEngineDisplay both notify paths build (#760): the rate precedence
// #732 established, and the scale conversion #150 established, in the one
// place that FlutterView::Initialize and FlutterView::UpdateDisplayMetadata
// now share. Pure arithmetic -- no engine, no backend, no display.

#include <gtest/gtest.h>

#include <limits>

#include "backend/backend.h"
#include "view/display_metadata.h"

using homescreen::DiagonalDensityDpi;
using homescreen::DisplayIdForView;
using homescreen::IsAspectRatioAsSize;
using homescreen::JudgePhysicalSize;
using homescreen::kPrimaryDisplayId;
using homescreen::MakeDisplayMetadata;
using homescreen::OutputDensityDpi;
using homescreen::PhysicalSizeVerdict;
using homescreen::PixelRatioForOutput;
using homescreen::PixelRatioFromDensity;
using homescreen::ViewExtent;

namespace {

// A Backend that reports nothing, as every backend does until it overrides.
class SilentBackend : public Backend {
 public:
  // Pure virtuals -- unused here but must be satisfied.
  void Resize(size_t, Engine*, int32_t, int32_t) override {}
  void CreateSurface(size_t, struct wl_surface*, int32_t, int32_t) override {}
  bool TextureMakeCurrent() override { return true; }
  bool TextureClearCurrent() override { return true; }
  FlutterRendererConfig GetRenderConfig() override { return {}; }
  FlutterCompositor GetCompositorConfig() override { return {}; }
};

// A Backend that paces to a mode, as the DRM and software backends do.
class ScanoutBackend final : public SilentBackend {
 public:
  [[nodiscard]] uint32_t RefreshPeriodNs() const override { return period_ns; }
  uint32_t period_ns{0};
};

}  // namespace

TEST(DisplayMetadata, TheBackendsRateWinsOverTheDisplaysFigure) {
  // A 56Hz mode on a display whose own figure is the constructed 60: the
  // backend owns the connector, so its answer is the one reported (#732).
  const FlutterEngineDisplay d =
      MakeDisplayMetadata(56.0, 60.0, ViewExtent{800, 600, 1.0}, 1.0);
  EXPECT_DOUBLE_EQ(d.refresh_rate, 56.0);
}

TEST(DisplayMetadata, TheDisplaysFigureIsUsedWhenTheBackendDrivesNoScanout) {
  // Wayland: the backend reports 0 and the wl_output refresh is the right
  // per-output answer.
  const FlutterEngineDisplay d =
      MakeDisplayMetadata(0.0, 59.94, ViewExtent{1920, 1080, 1.0}, 1.0);
  EXPECT_DOUBLE_EQ(d.refresh_rate, 59.94);
}

TEST(DisplayMetadata, NothingKnowsTheRate) {
  // Both sources silent -- a headless sink on a display that reports 0. The
  // zero is passed through rather than papered over with a 60 nobody measured.
  const FlutterEngineDisplay d =
      MakeDisplayMetadata(0.0, 0.0, ViewExtent{640, 480, 1.0}, 1.0);
  EXPECT_DOUBLE_EQ(d.refresh_rate, 0.0);
}

TEST(DisplayMetadata, AModeExtentIsReportedAsIs) {
  // DRM and software: already physical, scale 1.
  const FlutterEngineDisplay d =
      MakeDisplayMetadata(60.0, 60.0, ViewExtent{1920, 1080, 1.0}, 1.0);
  EXPECT_EQ(d.width, 1920u);
  EXPECT_EQ(d.height, 1080u);
  EXPECT_DOUBLE_EQ(d.device_pixel_ratio, 1.0);
}

TEST(DisplayMetadata, AScaledWaylandExtentIsReportedInPhysicalPixels) {
  // Logical dims times the surface scale, and the ratio scales with it (#150).
  const FlutterEngineDisplay d =
      MakeDisplayMetadata(0.0, 60.0, ViewExtent{1280, 720, 2.0}, 1.0);
  EXPECT_EQ(d.width, 2560u);
  EXPECT_EQ(d.height, 1440u);
  EXPECT_DOUBLE_EQ(d.device_pixel_ratio, 2.0);
}

TEST(DisplayMetadata, AFractionalScaleRoundsRatherThanTruncates) {
  // 1.25 on an extent whose scaled size lands past the halfway point:
  // 803 * 1.25 = 1003.75 and 603 * 1.25 = 753.75, so truncation loses a pixel
  // on each axis. Checked against a truncating mutant, which fails here.
  const FlutterEngineDisplay d =
      MakeDisplayMetadata(0.0, 60.0, ViewExtent{803, 603, 1.25}, 1.0);
  EXPECT_EQ(d.width, 1004u);
  EXPECT_EQ(d.height, 754u);
}

TEST(DisplayMetadata, TheConfiguredPixelRatioCompoundsWithTheScale) {
  const FlutterEngineDisplay d =
      MakeDisplayMetadata(0.0, 60.0, ViewExtent{1280, 720, 1.5}, 2.0);
  EXPECT_DOUBLE_EQ(d.device_pixel_ratio, 3.0);
}

TEST(DisplayMetadata, TheStructIsTaggedForTheEngine) {
  const FlutterEngineDisplay d =
      MakeDisplayMetadata(60.0, 60.0, ViewExtent{640, 480, 1.0}, 1.0);
  EXPECT_EQ(d.struct_size, sizeof(FlutterEngineDisplay));
  EXPECT_EQ(d.display_id, 1u);
  EXPECT_TRUE(d.single_display);
}

TEST(DisplayMetadata, ABackendsRateComesFromThePeriodItPacesTo) {
  // The conversion FlutterView feeds MakeDisplayMetadata. Not virtual, so a
  // backend cannot report a rate that disagrees with its own period (#732).
  ScanoutBackend backend;
  EXPECT_DOUBLE_EQ(backend.RefreshRateHz(), 0.0) << "no mode yet";

  backend.period_ns = 16'666'667;
  EXPECT_NEAR(backend.RefreshRateHz(), 60.0, 0.001);

  backend.period_ns = 17'857'142;
  EXPECT_NEAR(backend.RefreshRateHz(), 56.0, 0.001);

  const SilentBackend silent;
  EXPECT_DOUBLE_EQ(static_cast<const Backend&>(silent).RefreshRateHz(), 0.0);
}

// [view] reference_dpi: the pixel ratio from the output's density.

TEST(PixelRatioFromDensity, DensityIsTakenAlongTheDiagonal) {
  // A 12.1" 1280x800 panel that reports 261x163 mm (AUO G121EAN01).
  const auto dpi = OutputDensityDpi(1280, 800, 261, 163);
  ASSERT_TRUE(dpi.has_value());
  EXPECT_NEAR(*dpi, 124.6, 0.1);
}

TEST(PixelRatioFromDensity, TurningThePanelChangesNothing) {
  EXPECT_DOUBLE_EQ(*OutputDensityDpi(1280, 800, 261, 163),
                   *OutputDensityDpi(800, 1280, 163, 261));
}

TEST(PixelRatioFromDensity, AnUnknownSizeHasNoDensity) {
  EXPECT_FALSE(OutputDensityDpi(1280, 800, 0, 0).has_value());
  EXPECT_FALSE(OutputDensityDpi(1280, 800, 261, 0).has_value());
  EXPECT_FALSE(OutputDensityDpi(0, 0, 261, 163).has_value());
}

TEST(PixelRatioFromDensity, AnAspectRatioIsNotASize) {
  // Some TVs and projectors report 16:9 or 16:10 instead of a size.
  EXPECT_TRUE(IsAspectRatioAsSize(160, 90));
  EXPECT_TRUE(IsAspectRatioAsSize(160, 100));
  EXPECT_TRUE(IsAspectRatioAsSize(16, 9));
  EXPECT_TRUE(IsAspectRatioAsSize(1600, 1000));
  EXPECT_TRUE(IsAspectRatioAsSize(90, 160)) << "either orientation";
  EXPECT_FALSE(IsAspectRatioAsSize(261, 163));
  EXPECT_FALSE(IsAspectRatioAsSize(160, 120));
  EXPECT_FALSE(OutputDensityDpi(1920, 1080, 160, 90).has_value())
      << "would otherwise read as 305 dpi";
}

TEST(PixelRatioFromDensity, AnImplausiblyDenseSizeIsUnknown) {
  // Not an aspect ratio, but far too small for the mode: 1119 dpi.
  EXPECT_FALSE(OutputDensityDpi(1920, 1080, 40, 30).has_value());
  // A phone-class panel, 5" 1080p at about 440 dpi, is still a size.
  EXPECT_TRUE(OutputDensityDpi(1920, 1080, 111, 62).has_value());
}

TEST(PixelRatioFromDensity, EachUnusableSizeSaysWhy) {
  EXPECT_EQ(JudgePhysicalSize(1280, 800, 261, 163),
            PhysicalSizeVerdict::kUsable);
  EXPECT_EQ(JudgePhysicalSize(1280, 800, 0, 0), PhysicalSizeVerdict::kNoSize);
  EXPECT_EQ(JudgePhysicalSize(1920, 1080, 160, 90),
            PhysicalSizeVerdict::kAspectRatio);
  EXPECT_EQ(JudgePhysicalSize(1920, 1080, 40, 30),
            PhysicalSizeVerdict::kTooDense);
  // A 0.7" 1080p microdisplay is really that dense; it still gets the
  // default ratio, and the verdict says the density is why.
  EXPECT_EQ(JudgePhysicalSize(1920, 1080, 16, 8),
            PhysicalSizeVerdict::kTooDense);
}

TEST(PixelRatioFromDensity, TheDiagonalDensityDoesNotJudge) {
  ASSERT_TRUE(DiagonalDensityDpi(1920, 1080, 40, 30).has_value());
  EXPECT_NEAR(*DiagonalDensityDpi(1920, 1080, 40, 30), 1119.1, 0.1);
  EXPECT_FALSE(DiagonalDensityDpi(1920, 1080, 0, 30).has_value());
}

TEST(PixelRatioFromDensity, ThePanelsOwnModeGoesWithItsSize) {
  // A swap from a 1920x1080 panel to a 7" 800x480 one (154x86 mm), reference
  // 96: the new panel's mode gives 1.40; the old mode with the new
  // millimeters would give 3.30, which is why PhysicalSize() reports a
  // queued extent change's mode.
  EXPECT_DOUBLE_EQ(
      *PixelRatioFromDensity(OutputDensityDpi(800, 480, 154, 86), 96.0), 1.4);
  EXPECT_DOUBLE_EQ(
      *PixelRatioFromDensity(OutputDensityDpi(1920, 1080, 154, 86), 96.0), 3.3);
}

TEST(PixelRatioFromDensity, AReferenceDensityPanelRunsAtOne) {
  EXPECT_DOUBLE_EQ(
      *PixelRatioFromDensity(OutputDensityDpi(1280, 800, 261, 163), 124.7),
      1.0);
}

TEST(PixelRatioFromDensity, ASmallerPanelOfTheSameResolutionRunsLarger) {
  // 10.1" 1280x800 (AUO G101EAN02, 217x136 mm) against the 12.1" reference:
  // the same UI comes out the same physical size.
  EXPECT_DOUBLE_EQ(
      *PixelRatioFromDensity(OutputDensityDpi(1280, 800, 217, 136), 124.7),
      1.2);
}

TEST(PixelRatioFromDensity, TheRatioIsRoundedToHundredths) {
  EXPECT_DOUBLE_EQ(*PixelRatioFromDensity(100.0, 96.0), 1.04);
  EXPECT_DOUBLE_EQ(*PixelRatioFromDensity(160.0, 96.0), 1.67);
}

TEST(PixelRatioFromDensity, TheRatioStaysWithinItsBounds) {
  EXPECT_DOUBLE_EQ(*PixelRatioFromDensity(10.0, 96.0), 0.25);
  EXPECT_DOUBLE_EQ(*PixelRatioFromDensity(5000.0, 96.0), 8.0);
}

TEST(PixelRatioFromDensity, NoRatioWithoutADensityOrAReference) {
  EXPECT_FALSE(PixelRatioFromDensity(std::nullopt, 96.0).has_value());
  EXPECT_FALSE(PixelRatioFromDensity(124.6, 0.0).has_value());
  EXPECT_FALSE(PixelRatioFromDensity(124.6, -1.0).has_value());
  EXPECT_FALSE(
      PixelRatioFromDensity(124.6, std::numeric_limits<double>::infinity())
          .has_value());
  EXPECT_FALSE(
      PixelRatioFromDensity(124.6, std::numeric_limits<double>::quiet_NaN())
          .has_value());
}

// One engine on several outputs (#962): each view on a display of its own.

TEST(DisplayIdForView, TheImplicitViewIsOnThePrimaryDisplay) {
  EXPECT_EQ(DisplayIdForView(0), kPrimaryDisplayId);
}

TEST(DisplayIdForView, EveryViewHasADisplayOfItsOwn) {
  EXPECT_NE(DisplayIdForView(1), DisplayIdForView(0));
  EXPECT_NE(DisplayIdForView(2), DisplayIdForView(1));
}

TEST(DisplayMetadata, AViewsDisplayCarriesItsIdAndIsNotAlone) {
  const FlutterEngineDisplay d = MakeDisplayMetadata(
      60.0, 60.0, ViewExtent{1920, 720, 1.0}, 1.0, DisplayIdForView(1), false);
  EXPECT_EQ(d.display_id, DisplayIdForView(1));
  EXPECT_FALSE(d.single_display);
}

TEST(DisplayMetadata, ByDefaultItIsViewZerosDisplayAlone) {
  const FlutterEngineDisplay d =
      MakeDisplayMetadata(60.0, 60.0, ViewExtent{1280, 720, 1.0}, 1.0);
  EXPECT_EQ(d.display_id, kPrimaryDisplayId);
  EXPECT_TRUE(d.single_display);
}

TEST(PixelRatioForOutput, AConfiguredRatioWins) {
  EXPECT_DOUBLE_EQ(PixelRatioForOutput(1.5, 96.0, 192.0, 1.0), 1.5);
}

TEST(PixelRatioForOutput, TheReferenceDensityAppliesToThisOutput) {
  EXPECT_DOUBLE_EQ(PixelRatioForOutput(std::nullopt, 96.0, 192.0, 1.0), 2.0);
}

TEST(PixelRatioForOutput, NoReferenceMeansTheFallback) {
  EXPECT_DOUBLE_EQ(PixelRatioForOutput(std::nullopt, std::nullopt, 192.0, 1.0),
                   1.0);
}

TEST(PixelRatioForOutput, AnOutputWithoutADensityFallsBack) {
  EXPECT_DOUBLE_EQ(PixelRatioForOutput(std::nullopt, 96.0, std::nullopt, 1.0),
                   1.0);
  EXPECT_DOUBLE_EQ(PixelRatioForOutput(std::nullopt, 0.0, 192.0, 1.0), 1.0);
}
