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

#include "system_locales.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <initializer_list>
#include <optional>

namespace {

bool AllAlpha(std::string_view s) {
  return std::all_of(s.begin(), s.end(),
                     [](unsigned char c) { return std::isalpha(c) != 0; });
}

bool AllDigit(std::string_view s) {
  return std::all_of(s.begin(), s.end(),
                     [](unsigned char c) { return std::isdigit(c) != 0; });
}

std::string Lower(std::string_view s) {
  std::string out(s);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return out;
}

std::string Upper(std::string_view s) {
  std::string out(s);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return std::toupper(c); });
  return out;
}

// "ja_JP.UTF-8@modifier" -> "ja_JP".
std::string_view StripCodesetAndModifier(std::string_view value) {
  value = value.substr(0, value.find('@'));
  return value.substr(0, value.find('.'));
}

// C or POSIX, with or without a codeset: the user wants no translation.
bool IsUntranslated(std::string_view value) {
  value = StripCodesetAndModifier(value);
  return value == "C" || value == "POSIX";
}

// "ja_JP.UTF-8@modifier" -> ja-JP; nullopt for C, POSIX and anything that
// is not language[_territory].
std::optional<SystemLocale> ParseOne(std::string_view value) {
  if (IsUntranslated(value)) {
    return std::nullopt;
  }
  value = StripCodesetAndModifier(value);
  const auto underscore = value.find('_');
  const std::string_view language = value.substr(0, underscore);
  if (language.size() < 2 || language.size() > 3 || !AllAlpha(language)) {
    return std::nullopt;
  }
  SystemLocale locale{Lower(language), ""};
  if (underscore != std::string_view::npos) {
    const std::string_view territory = value.substr(underscore + 1);
    if ((territory.size() == 2 && AllAlpha(territory)) ||
        (territory.size() == 3 && AllDigit(territory))) {
      locale.country_code = Upper(territory);
    }
  }
  return locale;
}

std::string_view FirstSet(std::initializer_list<std::string_view> values) {
  for (const auto value : values) {
    if (!value.empty()) {
      return value;
    }
  }
  return {};
}

// A copy, so a later setenv cannot change it under the parser.
std::string Env(const char* name) {
  const char* value = std::getenv(name);
  return value != nullptr ? std::string(value) : std::string();
}

}  // namespace

std::vector<SystemLocale> ParseSystemLocales(const std::string_view language,
                                             const std::string_view lc_all,
                                             const std::string_view lc_messages,
                                             const std::string_view lang) {
  const auto primary = ParseOne(FirstSet({lc_all, lc_messages, lang}));
  if (!primary) {
    return {};
  }
  std::vector<SystemLocale> locales;
  const auto add = [&locales](const SystemLocale& locale) {
    if (std::find(locales.begin(), locales.end(), locale) == locales.end()) {
      locales.push_back(locale);
    }
  };
  std::string_view rest = language;
  while (!rest.empty()) {
    const auto colon = rest.find(':');
    const auto entry = rest.substr(0, colon);
    // Nothing after C counts, the locale itself included.
    if (IsUntranslated(entry)) {
      return locales;
    }
    if (const auto locale = ParseOne(entry)) {
      add(*locale);
    }
    rest = colon == std::string_view::npos ? std::string_view()
                                           : rest.substr(colon + 1);
  }
  add(*primary);
  return locales;
}

std::vector<SystemLocale> SystemLocales() {
  return ParseSystemLocales(Env("LANGUAGE"), Env("LC_ALL"), Env("LC_MESSAGES"),
                            Env("LANG"));
}
