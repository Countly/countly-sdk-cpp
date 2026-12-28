#ifndef COUNTLY_SHA256_HPP_
#define COUNTLY_SHA256_HPP_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>

namespace cly {
/**
 * The SHA-256 of FIPS 180-4, for the checksum of requests. Everything here is static, so the library exports no symbol
 * for it and it never meets a crypto library that the app links.
 */
namespace sha256 {
constexpr std::size_t BLOCK_BYTES = 64;

/**
 * Rotates the bits of a word to the right by count, which is between 1 and 31.
 */
static inline std::uint32_t rotateRight(std::uint32_t word, unsigned int count) { return (word >> count) | (word << (32 - count)); }

/**
 * Updates the hash state with one block of 64 bytes. The block is read byte by byte, so its alignment and the byte
 * order of the processor don't matter.
 */
static inline void processBlock(std::uint32_t (&state)[8], const unsigned char *block) {
  static const std::uint32_t round_constants[64] = {0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
                                                    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
                                                    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
                                                    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

  std::uint32_t words[64];
  for (std::size_t i = 0; i < 16; i++) {
    const unsigned char *bytes = block + i * 4;
    words[i] = static_cast<std::uint32_t>(bytes[0]) << 24 | static_cast<std::uint32_t>(bytes[1]) << 16 | static_cast<std::uint32_t>(bytes[2]) << 8 | static_cast<std::uint32_t>(bytes[3]);
  }
  for (std::size_t i = 16; i < 64; i++) {
    const std::uint32_t sigma0 = rotateRight(words[i - 15], 7) ^ rotateRight(words[i - 15], 18) ^ (words[i - 15] >> 3);
    const std::uint32_t sigma1 = rotateRight(words[i - 2], 17) ^ rotateRight(words[i - 2], 19) ^ (words[i - 2] >> 10);
    words[i] = sigma1 + words[i - 7] + sigma0 + words[i - 16];
  }

  std::uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
  std::uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
  for (std::size_t i = 0; i < 64; i++) {
    const std::uint32_t sum1 = rotateRight(e, 6) ^ rotateRight(e, 11) ^ rotateRight(e, 25);
    const std::uint32_t choice = (e & f) ^ (~e & g);
    const std::uint32_t temp1 = h + sum1 + choice + round_constants[i] + words[i];
    const std::uint32_t sum0 = rotateRight(a, 2) ^ rotateRight(a, 13) ^ rotateRight(a, 22);
    const std::uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
    const std::uint32_t temp2 = sum0 + majority;
    h = g;
    g = f;
    f = e;
    e = d + temp1;
    d = c;
    c = b;
    b = a;
    a = temp1 + temp2;
  }

  state[0] += a;
  state[1] += b;
  state[2] += c;
  state[3] += d;
  state[4] += e;
  state[5] += f;
  state[6] += g;
  state[7] += h;
}

/**
 * The SHA-256 of the message as 64 lower case hexadecimal digits.
 */
static inline std::string hexDigest(const std::string &message) {
  std::uint32_t state[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

  const unsigned char *bytes = reinterpret_cast<const unsigned char *>(message.data());
  const std::size_t rest = message.size() % BLOCK_BYTES;
  const std::size_t whole_blocks = message.size() - rest;
  for (std::size_t offset = 0; offset < whole_blocks; offset += BLOCK_BYTES) {
    processBlock(state, bytes + offset);
  }

  // The rest of the message, the byte 0x80, zeros, and the message length in bits as the last 8 bytes of a block. A
  // rest that leaves no room for the length takes a second block.
  unsigned char tail[2 * BLOCK_BYTES] = {};
  std::copy(bytes + whole_blocks, bytes + message.size(), tail);
  tail[rest] = 0x80;
  const std::size_t tail_bytes = rest < BLOCK_BYTES - 8 ? BLOCK_BYTES : 2 * BLOCK_BYTES;
  // 64 bits also where size_t has 32: a message of 512 MB has more bits than 32 can count
  std::uint64_t remaining_bits = static_cast<std::uint64_t>(message.size()) * 8;
  for (std::size_t i = 1; i <= 8; i++) {
    tail[tail_bytes - i] = static_cast<unsigned char>(remaining_bits & 0xff);
    remaining_bits >>= 8;
  }
  for (std::size_t offset = 0; offset < tail_bytes; offset += BLOCK_BYTES) {
    processBlock(state, tail + offset);
  }

  static const char hex_digits[] = "0123456789abcdef";
  std::string digest;
  digest.reserve(64);
  for (const std::uint32_t word : state) {
    for (int shift = 28; shift >= 0; shift -= 4) {
      digest += hex_digits[(word >> shift) & 0xf];
    }
  }
  return digest;
}
} // namespace sha256
} // namespace cly

#endif
