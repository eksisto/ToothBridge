#pragma once
// Host-test stub for the ESP32-S3 HMAC peripheral.
//
// The point of the eFuse key store is that the CPU cannot read the key, so the
// test cannot either: it installs a fake key in this stub and the real
// KeyStore.cpp calls esp_hmac_calculate() exactly as it does on the device.
//
// The digest is a keyed byte mix, not SHA-256. The tests only need "a different
// key or message changes the result" and "the same inputs are deterministic";
// using a real hash would test OpenSSL rather than the key store.

#include <cstddef>
#include <cstdint>
#include <cstring>

typedef int esp_err_t;
#ifndef ESP_OK
#define ESP_OK 0
#endif
#ifndef ESP_FAIL
#define ESP_FAIL -1
#endif

enum hmac_key_id_t {
  HMAC_KEY0 = 0,
  HMAC_KEY1,
  HMAC_KEY2,
  HMAC_KEY3,
  HMAC_KEY4,
  HMAC_KEY5,
  HMAC_KEY_MAX = 8,
};

namespace host_hmac {

inline uint8_t key[32] = {};
inline bool has_key = false;
inline bool fail = false;
inline bool all_zero = false;
inline int calls = 0;
inline int last_key_id = -1;
inline uint8_t last_message[96] = {};
inline size_t last_message_len = 0;

inline void reset()
{
  std::memset(key, 0, sizeof(key));
  has_key = false;
  fail = false;
  all_zero = false;
  calls = 0;
  last_key_id = -1;
  std::memset(last_message, 0, sizeof(last_message));
  last_message_len = 0;
}

inline void digestFor(const uint8_t (&input_key)[32], const void* message,
                      size_t message_len, uint8_t out[32])
{
  // FNV-style mix over key, separator and message. Deterministic and sensitive
  // to every input byte.
  uint64_t state = 1469598103934665603ull;
  for (size_t i = 0; i < sizeof(input_key); i++) {
    state = (state ^ input_key[i]) * 1099511628211ull;
  }
  state = (state ^ 0xA5u) * 1099511628211ull;
  const auto* bytes = static_cast<const uint8_t*>(message);
  for (size_t i = 0; i < message_len; i++) {
    state = (state ^ bytes[i]) * 1099511628211ull;
  }
  for (size_t i = 0; i < 32; i++) {
    state = (state ^ (i + 1u)) * 1099511628211ull;
    out[i] = static_cast<uint8_t>(state >> ((i % 8) * 8));
  }
}

}  // namespace host_hmac

inline const char* esp_err_to_name(int err)
{
  return err == ESP_OK ? "ESP_OK" : "ESP_FAIL";
}

inline int esp_hmac_calculate(hmac_key_id_t key_id, const void* message,
                              size_t message_len, uint8_t* hmac)
{
  host_hmac::calls++;
  host_hmac::last_key_id = static_cast<int>(key_id);
  host_hmac::last_message_len =
      message_len < sizeof(host_hmac::last_message)
          ? message_len
          : sizeof(host_hmac::last_message);
  if (message != nullptr && host_hmac::last_message_len > 0) {
    std::memcpy(host_hmac::last_message, message, host_hmac::last_message_len);
  }
  if (host_hmac::fail || !host_hmac::has_key || hmac == nullptr) {
    return ESP_FAIL;
  }
  if (host_hmac::all_zero) {
    std::memset(hmac, 0, 32);
    return ESP_OK;
  }
  if (message == nullptr && message_len != 0) {
    return ESP_FAIL;
  }
  host_hmac::digestFor(host_hmac::key, message, message_len, hmac);
  return ESP_OK;
}
