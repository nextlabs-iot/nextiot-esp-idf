#pragma once

// Ed25519 signature check (RFC 8032, verify only) and the SHA-512 it uses,
// written for NextIoT so update and CA signatures need no other library.
// Strict: a signature whose S is not below the group order is refused.
//
// Speed: about 0.2 s on an ESP32, under a second on an ESP32-C3 or ESP8266.
// It pauses briefly while it works, so the watchdog and Wi-Fi keep running.

#include <stddef.h>
#include <stdint.h>


class NextIoTSha512 {
 public:
  NextIoTSha512() { reset(); }
  void reset();
  void update(const uint8_t* data, size_t length);
  void finish(uint8_t digest[64]);

 private:
  void block(const uint8_t* data);
  uint64_t state_[8];
  uint64_t bytes_ = 0;
  uint8_t buffer_[128];
  size_t used_ = 0;
};


// True when `signature` is `publicKey`'s signature of `message`.
bool nextiotEd25519Verify(const uint8_t signature[64], const uint8_t publicKey[32],
                          const uint8_t* message, size_t length);
