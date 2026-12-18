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

#include <string>
#include <string_view>
#include <vector>

// One entry of the language list Flutter gets (FlutterLocale).
struct SystemLocale {
  std::string language_code;
  std::string country_code;

  bool operator==(const SystemLocale& other) const {
    return language_code == other.language_code &&
           country_code == other.country_code;
  }
};

// The user's languages, most preferred first, from the values of the locale
// environment variables, read close to the way glibc's gettext reads them:
// the locale is the first set of LC_ALL, LC_MESSAGES and LANG, and LANGUAGE
// (a list such as "ja:en") goes before it, but only when the locale names a
// language. C or POSIX in LANGUAGE ends the list there, without the locale.
// Codeset and modifier are dropped ("ja_JP.UTF-8" is ja-JP). Empty when no
// language is set.
//
// Unlike gettext, C.UTF-8 counts as C, and a locale that is not installed
// still counts: the app has its own translations, so the system does not
// need the locale's data for the app to use the language.
std::vector<SystemLocale> ParseSystemLocales(const std::string_view language,
                                             const std::string_view lc_all,
                                             const std::string_view lc_messages,
                                             const std::string_view lang);

// ParseSystemLocales on this process's environment.
std::vector<SystemLocale> SystemLocales();
