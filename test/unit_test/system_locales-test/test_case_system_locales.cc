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

// ParseSystemLocales: the languages Flutter gets from LANG and friends.

#include <gtest/gtest.h>

#include "system_locales.h"

namespace {

using Locales = std::vector<SystemLocale>;

TEST(SystemLocales, ReadsTheLocaleLikeGlibc) {
  EXPECT_EQ(ParseSystemLocales("", "", "", "ja_JP.UTF-8"),
            (Locales{{"ja", "JP"}}));
  EXPECT_EQ(ParseSystemLocales("", "", "ja_JP.UTF-8", "en_US.UTF-8"),
            (Locales{{"ja", "JP"}}));
  EXPECT_EQ(ParseSystemLocales("", "ja_JP.eucJP", "en_GB", "en_US.UTF-8"),
            (Locales{{"ja", "JP"}}));
  EXPECT_EQ(ParseSystemLocales("", "", "", "ja"), (Locales{{"ja", ""}}));
  EXPECT_EQ(ParseSystemLocales("", "", "", "de_DE.UTF-8@euro"),
            (Locales{{"de", "DE"}}));
  EXPECT_EQ(ParseSystemLocales("", "", "", "es_419.UTF-8"),
            (Locales{{"es", "419"}}));
  EXPECT_EQ(ParseSystemLocales("", "", "", "JA_jp"), (Locales{{"ja", "JP"}}));
  EXPECT_EQ(ParseSystemLocales("", "", "", "fil_PH.UTF-8"),
            (Locales{{"fil", "PH"}}));
  EXPECT_EQ(ParseSystemLocales("", "", "", "ja_"), (Locales{{"ja", ""}}));
  EXPECT_EQ(ParseSystemLocales("", "", "", "ja_JP_x"), (Locales{{"ja", ""}}));
}

TEST(SystemLocales, AnEmptyVariableCountsAsUnset) {
  EXPECT_EQ(ParseSystemLocales("", "", "ja_JP.UTF-8", "en_US.UTF-8"),
            (Locales{{"ja", "JP"}}));
  EXPECT_TRUE(ParseSystemLocales("ja", "C", "", "ja_JP.UTF-8").empty());
}

TEST(SystemLocales, LanguageListGoesFirstOnlyWithARealLocale) {
  EXPECT_EQ(ParseSystemLocales("ja:en", "", "", "en_US.UTF-8"),
            (Locales{{"ja", ""}, {"en", ""}, {"en", "US"}}));
  EXPECT_EQ(ParseSystemLocales("ja::ja:en_US", "", "", "en_US.UTF-8"),
            (Locales{{"ja", ""}, {"en", "US"}}));
  EXPECT_EQ(ParseSystemLocales("ja_JP.UTF-8:en:", "", "", "en_US.UTF-8"),
            (Locales{{"ja", "JP"}, {"en", ""}, {"en", "US"}}));
  EXPECT_TRUE(ParseSystemLocales("ja", "", "", "C.UTF-8").empty());
  EXPECT_TRUE(ParseSystemLocales("ja", "", "", "").empty());
}

TEST(SystemLocales, CEndsTheLanguageList) {
  EXPECT_TRUE(ParseSystemLocales("C", "", "", "ja_JP.UTF-8").empty());
  EXPECT_TRUE(ParseSystemLocales("C:de", "", "", "en_US.UTF-8").empty());
  EXPECT_TRUE(ParseSystemLocales("POSIX:de", "", "", "en_US.UTF-8").empty());
  EXPECT_TRUE(ParseSystemLocales("C.UTF-8:de", "", "", "en_US.UTF-8").empty());
  EXPECT_EQ(ParseSystemLocales("de:C:fr", "", "", "ja_JP.UTF-8"),
            (Locales{{"de", ""}}));
  // An entry that names no language is only skipped.
  EXPECT_EQ(ParseSystemLocales("english:de", "", "", "en_US.UTF-8"),
            (Locales{{"de", ""}, {"en", "US"}}));
}

TEST(SystemLocales, NoLanguageWithoutALocale) {
  EXPECT_TRUE(ParseSystemLocales("", "", "", "").empty());
  EXPECT_TRUE(ParseSystemLocales("", "", "", "C").empty());
  EXPECT_TRUE(ParseSystemLocales("", "", "", "POSIX").empty());
  EXPECT_TRUE(ParseSystemLocales("", "", "", "C.UTF-8").empty());
  EXPECT_TRUE(ParseSystemLocales("", "", "", "1x_YY").empty());
  EXPECT_TRUE(ParseSystemLocales("", "", "", "_JP").empty());
}

}  // namespace
