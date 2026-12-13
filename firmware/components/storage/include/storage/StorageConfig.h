#pragma once

#include <cstddef>

#include "sdkconfig.h"

// Board wiring for the microSD backend, read from Kconfig and checked here.
//
// The pin numbers are board data, not code constants: changing a PCB means
// editing sdkconfig.defaults.<board> (or menuconfig), not this header. The
// checks below stop a build that would otherwise fail on the bench with no
// useful message - a missing data line or two pins on one GPIO.
//
// Only StorageManagerDevice.cpp includes this header, so the host tests stay
// independent of sdkconfig.h.

namespace storage {

#if CONFIG_TOOTHBRIDGE_SD_ENABLE

inline constexpr int kSdPinClk = CONFIG_TOOTHBRIDGE_SD_PIN_CLK;
inline constexpr int kSdPinCmd = CONFIG_TOOTHBRIDGE_SD_PIN_CMD;
inline constexpr int kSdPinD0 = CONFIG_TOOTHBRIDGE_SD_PIN_D0;
inline constexpr int kSdPinD1 = CONFIG_TOOTHBRIDGE_SD_PIN_D1;
inline constexpr int kSdPinD2 = CONFIG_TOOTHBRIDGE_SD_PIN_D2;
inline constexpr int kSdPinD3 = CONFIG_TOOTHBRIDGE_SD_PIN_D3;
inline constexpr int kSdPinCardDetect = CONFIG_TOOTHBRIDGE_SD_CD_PIN;

inline constexpr int kSdBusWidth = CONFIG_TOOTHBRIDGE_SD_BUS_WIDTH;
inline constexpr int kSdFrequencyKhz = CONFIG_TOOTHBRIDGE_SD_FREQ_KHZ;
inline constexpr bool kSdCardDetectActiveHigh =
    CONFIG_TOOTHBRIDGE_SD_CD_ACTIVE_LEVEL != 0;
inline constexpr int kSdCardDetectPull = CONFIG_TOOTHBRIDGE_SD_CD_PULL;

// True when every pin that is actually wired is distinct. D1..D3 are only
// wired in 4-bit mode, and CD is optional.
constexpr bool SdPinsAreDistinct()
{
  const int pins[] = {
      kSdPinClk,
      kSdPinCmd,
      kSdPinD0,
      kSdBusWidth == 4 ? kSdPinD1 : -1,
      kSdBusWidth == 4 ? kSdPinD2 : -1,
      kSdBusWidth == 4 ? kSdPinD3 : -1,
      kSdPinCardDetect,
  };
  for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
    if (pins[i] < 0) {
      continue;
    }
    for (size_t j = i + 1; j < sizeof(pins) / sizeof(pins[0]); j++) {
      if (pins[i] == pins[j]) {
        return false;
      }
    }
  }
  return true;
}

static_assert(kSdPinClk >= 0, "TOOTHBRIDGE_SD_PIN_CLK must be set");
static_assert(kSdPinCmd >= 0, "TOOTHBRIDGE_SD_PIN_CMD must be set");
static_assert(kSdPinD0 >= 0, "TOOTHBRIDGE_SD_PIN_D0 must be set");
static_assert(kSdBusWidth == 1 || kSdBusWidth == 4,
              "TOOTHBRIDGE_SD_BUS_WIDTH must be 1 or 4");
static_assert(kSdBusWidth != 4 || kSdPinD1 >= 0,
              "4-bit SD requires TOOTHBRIDGE_SD_PIN_D1");
static_assert(kSdBusWidth != 4 || kSdPinD2 >= 0,
              "4-bit SD requires TOOTHBRIDGE_SD_PIN_D2");
static_assert(kSdBusWidth != 4 || kSdPinD3 >= 0,
              "4-bit SD requires TOOTHBRIDGE_SD_PIN_D3");
static_assert(kSdFrequencyKhz >= 400 && kSdFrequencyKhz <= 40000,
              "TOOTHBRIDGE_SD_FREQ_KHZ must be between 400 and 40000");
static_assert(kSdCardDetectPull >= 0 && kSdCardDetectPull <= 2,
              "TOOTHBRIDGE_SD_CD_PULL must be 0, 1 or 2");
static_assert(SdPinsAreDistinct(), "SD pins must all use different GPIOs");

// Pins that need a second look before they are used for SD, because another
// function owns them at boot or they affect the boot mode:
//
//   GPIO19/20      native USB D-/D+
//   GPIO26..32     SPI flash / PSRAM
//   GPIO33..37     octal PSRAM on N16R8 modules
//   GPIO43/44      UART0 TX/RX
//   GPIO0/3/45/46  strapping pins
//
// The reference board in docs/SD_STORAGE_PLAN.md 12.1 uses GPIO3 (card detect)
// and GPIO46 (CLK) on purpose, so this is a comment rather than a compile
// error: a board that uses one of these pins still builds, and the hardware
// review has to confirm the level at reset.

#endif  // CONFIG_TOOTHBRIDGE_SD_ENABLE

}  // namespace storage
