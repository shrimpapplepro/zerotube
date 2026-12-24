/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <string>

namespace app {

struct ApplicationConfig {
    bool dark_mode = false;
    // Whether to say so when the store has a newer version.
    bool update_check = true;
};

bool load_application_config(const std::string& path,
                             ApplicationConfig& config,
                             std::string& error);
// Sets one line under [application]; the rest of the file stays as the user wrote it.
bool save_application_option(const std::string& path,
                             const std::string& key,
                             bool value,
                             std::string& error);

} // namespace app
