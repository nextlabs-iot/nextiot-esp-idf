// Ed25519 verification in the style of TweetNaCl (public domain): field
// elements of 16 limbs of 16 bits in int64, the extended twisted Edwards
// formulas, constant-shape scalar multiplication. Only what checking a
// signature needs is here; nothing secret is handled, so speed and size come
// before side-channel care.

#include "NextIoTEd25519.h"

#include <memory>
#include <new>
#include <string.h>

#if defined(ARDUINO)
#include <Arduino.h>
// Lets the idle task, the watchdog and Wi-Fi run during the long loops.
#define NEXTIOT_ED25519_PAUSE() delay(1)
#elif defined(ESP_PLATFORM)
// The same on ESP-IDF (NextIoT for ESP-IDF builds this file too).
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#define NEXTIOT_ED25519_PAUSE() vTaskDelay(1)
#else
#define NEXTIOT_ED25519_PAUSE() ((void)0)
#endif


// ---------------------------------------------------------------------------
// SHA-512 (FIPS 180-4)
// ---------------------------------------------------------------------------

namespace {

const uint64_t kRound[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
    0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};

inline uint64_t rotr(uint64_t x, unsigned n) { return (x >> n) | (x << (64 - n)); }

inline uint64_t load64(const uint8_t* p) {
  uint64_t value = 0;
  for (int i = 0; i < 8; ++i) value = (value << 8) | p[i];
  return value;
}

}  // namespace


void NextIoTSha512::reset() {
  static const uint64_t kInitial[8] = {
      0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
      0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL,
  };
  memcpy(state_, kInitial, sizeof(state_));
  bytes_ = 0;
  used_ = 0;
}


void NextIoTSha512::block(const uint8_t* data) {
  uint64_t w[80];
  for (int i = 0; i < 16; ++i) w[i] = load64(data + 8 * i);
  for (int i = 16; i < 80; ++i) {
    const uint64_t s0 = rotr(w[i - 15], 1) ^ rotr(w[i - 15], 8) ^ (w[i - 15] >> 7);
    const uint64_t s1 = rotr(w[i - 2], 19) ^ rotr(w[i - 2], 61) ^ (w[i - 2] >> 6);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint64_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
  uint64_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
  for (int i = 0; i < 80; ++i) {
    const uint64_t s1 = rotr(e, 14) ^ rotr(e, 18) ^ rotr(e, 41);
    const uint64_t choose = (e & f) ^ (~e & g);
    const uint64_t t1 = h + s1 + choose + kRound[i] + w[i];
    const uint64_t s0 = rotr(a, 28) ^ rotr(a, 34) ^ rotr(a, 39);
    const uint64_t majority = (a & b) ^ (a & c) ^ (b & c);
    const uint64_t t2 = s0 + majority;
    h = g; g = f; f = e; e = d + t1;
    d = c; c = b; b = a; a = t1 + t2;
  }
  state_[0] += a; state_[1] += b; state_[2] += c; state_[3] += d;
  state_[4] += e; state_[5] += f; state_[6] += g; state_[7] += h;
}


void NextIoTSha512::update(const uint8_t* data, size_t length) {
  bytes_ += length;
  while (length) {
    const size_t take = length < 128 - used_ ? length : 128 - used_;
    memcpy(buffer_ + used_, data, take);
    used_ += take;
    data += take;
    length -= take;
    if (used_ == 128) {
      block(buffer_);
      used_ = 0;
    }
  }
}


void NextIoTSha512::finish(uint8_t digest[64]) {
  const uint64_t bits = bytes_ * 8;
  const uint8_t one = 0x80;
  update(&one, 1);
  const uint8_t zero = 0;
  while (used_ != 112) update(&zero, 1);
  uint8_t length[16] = {0};  // the high 64 bits of the length stay zero
  for (int i = 0; i < 8; ++i) length[15 - i] = static_cast<uint8_t>(bits >> (8 * i));
  update(length, sizeof(length));
  for (int i = 0; i < 8; ++i) {
    for (int j = 0; j < 8; ++j) digest[8 * i + j] = static_cast<uint8_t>(state_[i] >> (56 - 8 * j));
  }
  reset();
}


// ---------------------------------------------------------------------------
// Field arithmetic modulo 2^255 - 19
// ---------------------------------------------------------------------------

namespace {

typedef int64_t Field[16];

const Field kZero = {0};
const Field kOne = {1};
const Field kD = {0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0x0a4d, 0x0070,
                  0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203};
const Field kD2 = {0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0x00e0,
                   0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406};
const Field kBaseX = {0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c,
                      0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169};
const Field kBaseY = {0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
                      0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666};
const Field kSqrtMinusOne = {0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43,
                             0xd7a7, 0x3dfb, 0x0099, 0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83};
// The group order L, little-endian bytes.
const int64_t kOrder[32] = {0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7,
                            0xa2, 0xde, 0xf9, 0xde, 0x14, 0, 0, 0, 0, 0, 0, 0, 0,
                            0, 0, 0, 0, 0, 0, 0, 0x10};

void copy(Field out, const Field in) { memcpy(out, in, sizeof(Field)); }

void carry(Field o) {
  for (int i = 0; i < 16; ++i) {
    o[i] += (int64_t)1 << 16;
    const int64_t c = o[i] >> 16;
    if (i < 15) {
      o[i + 1] += c - 1;
    } else {
      o[0] += 38 * (c - 1);
    }
    o[i] -= c * 65536;
  }
}

void select(Field p, Field q, int64_t bit) {
  const int64_t mask = ~(bit - 1);
  for (int i = 0; i < 16; ++i) {
    const int64_t t = mask & (p[i] ^ q[i]);
    p[i] ^= t;
    q[i] ^= t;
  }
}

void pack(uint8_t out[32], const Field n) {
  Field m, t;
  copy(t, n);
  carry(t);
  carry(t);
  carry(t);
  for (int j = 0; j < 2; ++j) {
    m[0] = t[0] - 0xffed;
    for (int i = 1; i < 15; ++i) {
      m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
      m[i - 1] &= 0xffff;
    }
    m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
    const int64_t borrow = (m[15] >> 16) & 1;
    m[14] &= 0xffff;
    select(t, m, 1 - borrow);
  }
  for (int i = 0; i < 16; ++i) {
    out[2 * i] = static_cast<uint8_t>(t[i] & 0xff);
    out[2 * i + 1] = static_cast<uint8_t>(t[i] >> 8);
  }
}

bool differ(const Field a, const Field b) {
  uint8_t x[32], y[32];
  pack(x, a);
  pack(y, b);
  return memcmp(x, y, 32) != 0;
}

uint8_t parity(const Field a) {
  uint8_t d[32];
  pack(d, a);
  return d[0] & 1;
}

void unpack(Field o, const uint8_t n[32]) {
  for (int i = 0; i < 16; ++i) o[i] = n[2 * i] + (static_cast<int64_t>(n[2 * i + 1]) << 8);
  o[15] &= 0x7fff;
}

void add(Field o, const Field a, const Field b) {
  for (int i = 0; i < 16; ++i) o[i] = a[i] + b[i];
}

void sub(Field o, const Field a, const Field b) {
  for (int i = 0; i < 16; ++i) o[i] = a[i] - b[i];
}

void mul(Field o, const Field a, const Field b) {
  int64_t t[31] = {0};
  for (int i = 0; i < 16; ++i) {
    for (int j = 0; j < 16; ++j) t[i + j] += a[i] * b[j];
  }
  for (int i = 0; i < 15; ++i) t[i] += 38 * t[i + 16];
  for (int i = 0; i < 16; ++i) o[i] = t[i];
  carry(o);
  carry(o);
}

void square(Field o, const Field a) { mul(o, a, a); }

void invert(Field o, const Field in) {
  Field c;
  copy(c, in);
  for (int a = 253; a >= 0; --a) {
    square(c, c);
    if (a != 2 && a != 4) mul(c, c, in);
  }
  copy(o, c);
}

// in^((p - 5) / 8)
void pow2523(Field o, const Field in) {
  Field c;
  copy(c, in);
  for (int a = 250; a >= 0; --a) {
    square(c, c);
    if (a != 1) mul(c, c, in);
  }
  copy(o, c);
}


// ---------------------------------------------------------------------------
// Points (extended coordinates X, Y, Z, T)
// ---------------------------------------------------------------------------

struct Work {
  Field p[4];
  Field q[4];
  Field base[4];
  Field sb[4];
  Field a, b, c, d, t, e, f, g, h;
};

// p += q
void addPoints(Work& w, Field p[4], Field q[4]) {
  sub(w.a, p[1], p[0]);
  sub(w.t, q[1], q[0]);
  mul(w.a, w.a, w.t);
  add(w.b, p[0], p[1]);
  add(w.t, q[0], q[1]);
  mul(w.b, w.b, w.t);
  mul(w.c, p[3], q[3]);
  mul(w.c, w.c, kD2);
  mul(w.d, p[2], q[2]);
  add(w.d, w.d, w.d);
  sub(w.e, w.b, w.a);
  sub(w.f, w.d, w.c);
  add(w.g, w.d, w.c);
  add(w.h, w.b, w.a);
  mul(p[0], w.e, w.f);
  mul(p[1], w.h, w.g);
  mul(p[2], w.g, w.f);
  mul(p[3], w.e, w.h);
}

void swapPoints(Field p[4], Field q[4], uint8_t bit) {
  for (int i = 0; i < 4; ++i) select(p[i], q[i], bit);
}

void packPoint(uint8_t out[32], Field p[4]) {
  Field tx, ty, zi;
  invert(zi, p[2]);
  mul(tx, p[0], zi);
  mul(ty, p[1], zi);
  pack(out, ty);
  out[31] ^= static_cast<uint8_t>(parity(tx) << 7);
}

// p = s * q (q is changed)
void scalarMultiply(Work& w, Field p[4], Field q[4], const uint8_t s[32]) {
  copy(p[0], kZero);
  copy(p[1], kOne);
  copy(p[2], kOne);
  copy(p[3], kZero);
  for (int i = 255; i >= 0; --i) {
    const uint8_t bit = (s[i / 8] >> (i & 7)) & 1;
    swapPoints(p, q, bit);
    addPoints(w, q, p);
    addPoints(w, p, p);
    swapPoints(p, q, bit);
    if ((i & 63) == 0) NEXTIOT_ED25519_PAUSE();
  }
}

// -A from its encoding; false when it is not a point.
bool unpackNegated(Field r[4], const uint8_t encoded[32]) {
  Field t, check, num, den, den2, den4, den6;
  copy(r[2], kOne);
  unpack(r[1], encoded);
  square(num, r[1]);
  mul(den, num, kD);
  sub(num, num, r[2]);
  add(den, r[2], den);
  square(den2, den);
  square(den4, den2);
  mul(den6, den4, den2);
  mul(t, den6, num);
  mul(t, t, den);
  pow2523(t, t);
  mul(t, t, num);
  mul(t, t, den);
  mul(t, t, den);
  mul(r[0], t, den);
  square(check, r[0]);
  mul(check, check, den);
  if (differ(check, num)) mul(r[0], r[0], kSqrtMinusOne);
  square(check, r[0]);
  mul(check, check, den);
  if (differ(check, num)) return false;
  if (parity(r[0]) == (encoded[31] >> 7)) sub(r[0], kZero, r[0]);
  mul(r[3], r[0], r[1]);
  return true;
}

// r = x mod L, x being 64 little-endian bytes in int64 cells.
void reduceModOrder(uint8_t r[32], int64_t x[64]) {
  int64_t c;
  int j;
  for (int i = 63; i >= 32; --i) {
    c = 0;
    for (j = i - 32; j < i - 12; ++j) {
      x[j] += c - 16 * x[i] * kOrder[j - (i - 32)];
      c = (x[j] + 128) >> 8;
      x[j] -= c * 256;
    }
    x[j] += c;
    x[i] = 0;
  }
  c = 0;
  for (j = 0; j < 32; ++j) {
    x[j] += c - (x[31] >> 4) * kOrder[j];
    c = x[j] >> 8;
    x[j] &= 255;
  }
  for (j = 0; j < 32; ++j) x[j] -= c * kOrder[j];
  for (int i = 0; i < 32; ++i) {
    x[i + 1] += x[i] >> 8;
    r[i] = static_cast<uint8_t>(x[i] & 255);
  }
}

// S < L, compared as little-endian numbers.
bool belowOrder(const uint8_t s[32]) {
  for (int i = 31; i >= 0; --i) {
    if (s[i] < kOrder[i]) return true;
    if (s[i] > kOrder[i]) return false;
  }
  return false;  // equal
}

}  // namespace


bool nextiotEd25519Verify(const uint8_t signature[64], const uint8_t publicKey[32],
                          const uint8_t* message, size_t length) {
  if (!signature || !publicKey || (!message && length)) return false;
  if (!belowOrder(signature + 32)) return false;

  // About 3 KB of working space: on the heap, as an ESP8266's stack is small.
  std::unique_ptr<Work> work(new (std::nothrow) Work());
  if (!work) return false;
  Work& w = *work;
  if (!unpackNegated(w.q, publicKey)) return false;

  // h = SHA-512(R || A || M) mod L
  uint8_t digest[64];
  NextIoTSha512 sha;
  sha.update(signature, 32);
  sha.update(publicKey, 32);
  if (length) sha.update(message, length);
  sha.finish(digest);
  int64_t wide[64];
  for (int i = 0; i < 64; ++i) wide[i] = digest[i];
  uint8_t h[32];
  reduceModOrder(h, wide);

  // R' = S*B - h*A; valid when R' encodes as R.
  scalarMultiply(w, w.p, w.q, h);
  copy(w.base[0], kBaseX);
  copy(w.base[1], kBaseY);
  copy(w.base[2], kOne);
  mul(w.base[3], kBaseX, kBaseY);
  scalarMultiply(w, w.sb, w.base, signature + 32);
  addPoints(w, w.p, w.sb);
  uint8_t encoded[32];
  packPoint(encoded, w.p);
  uint8_t difference = 0;
  for (int i = 0; i < 32; ++i) difference |= encoded[i] ^ signature[i];
  return difference == 0;
}
