#pragma once

// Sets esp_log_level_set() for every known TAG according to the active build mode.
// The mode is selected in menuconfig (ToothBridge -> Log build mode, default PROD).
//
// Raw session secrets are not a log level. They are compiled out unless
// CONFIG_TOOTHPASTE_LOG_UNSAFE_CRYPTO_SECRETS is enabled in menuconfig.
void configure_log_levels();
