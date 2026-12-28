// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of kernel/aks_crypto.h against official FIPS/RFC known-answer vectors:
// - ct_memeq() and secure_zero()
// - FIPS 180-4 SHA-256 (empty, "abc", 448-bit two-block message)
// - RFC 4231 HMAC-SHA256 (cases 1, 2, and 6 with key > 64-byte block size)
// - FIPS 197 AES-256 (Appendix C.3 encrypt/decrypt exact block)
// - RFC 3394 AES-256 Key Wrap (section 4.6 exact vector, invalid lengths, tamper rejection)
// - RFC 5649 AES-256 KWP (1, 7, 8, 9, 20 byte round-trips and tamper rejection)
// - RFC 8439 ChaCha20-Poly1305 AEAD (section 2.8.2 exact vector, open, 1-bit tamper rejection)
//   scripts/test-host.sh
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../../kernel/aks_crypto.h"

namespace c = idroid::aks::crypto;

static int checks = 0;
static int failures = 0;

static void check(bool ok, const char* what) {
  ++checks;
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

static int hex_val(char ch) {
  if (ch >= '0' && ch <= '9') return ch - '0';
  if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
  if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
  return -1;
}

static std::vector<uint8_t> from_hex(const char* hex) {
  std::vector<uint8_t> out;
  while (*hex) {
    while (*hex == ' ' || *hex == ':') ++hex;
    if (!*hex) break;
    int hi = hex_val(hex[0]);
    int lo = hex_val(hex[1]);
    if (hi < 0 || lo < 0) abort();
    out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    hex += 2;
  }
  return out;
}

static void test_helpers() {
  uint8_t a[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  uint8_t b[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  check(c::ct_memeq(a, b, sizeof a), "ct_memeq matches equal buffers");
  b[7] ^= 1;
  check(!c::ct_memeq(a, b, sizeof a), "ct_memeq detects single-bit difference");
  c::secure_zero(a, sizeof a);
  uint8_t zeros[8] = {};
  check(memcmp(a, zeros, sizeof a) == 0, "secure_zero clears buffer");
}

static void test_sha256() {
  uint8_t out[32];
  // Empty string
  c::sha256(nullptr, 0, out);
  check(c::ct_memeq(out, from_hex(
      "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855").data(), 32),
      "SHA-256 empty string");

  // "abc"
  const uint8_t abc[] = {'a', 'b', 'c'};
  c::sha256(abc, sizeof abc, out);
  check(c::ct_memeq(out, from_hex(
      "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad").data(), 32),
      "SHA-256 'abc'");

  // 448-bit (56-byte) message forces two-block padding path.
  const char* msg56 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
  c::sha256(reinterpret_cast<const uint8_t*>(msg56), strlen(msg56), out);
  check(c::ct_memeq(out, from_hex(
      "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1").data(), 32),
      "SHA-256 56-byte two-block padding vector");
}

static void test_hmac_sha256() {
  uint8_t out[32];
  // RFC 4231 Test Case 1
  auto k1 = from_hex("0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b");
  const char* d1 = "Hi There";
  c::hmac_sha256(k1.data(), k1.size(), reinterpret_cast<const uint8_t*>(d1), strlen(d1), out);
  check(c::ct_memeq(out, from_hex(
      "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7").data(), 32),
      "RFC 4231 HMAC-SHA256 case 1");

  // RFC 4231 Test Case 2 ("Jefe")
  const char* k2 = "Jefe";
  const char* d2 = "what do ya want for nothing?";
  c::hmac_sha256(reinterpret_cast<const uint8_t*>(k2), strlen(k2),
                 reinterpret_cast<const uint8_t*>(d2), strlen(d2), out);
  check(c::ct_memeq(out, from_hex(
      "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843").data(), 32),
      "RFC 4231 HMAC-SHA256 case 2");

  // RFC 4231 Test Case 6 (131-byte key > 64-byte block size)
  std::vector<uint8_t> k6(131, 0xaa);
  const char* d6 = "Test Using Larger Than Block-Size Key - Hash Key First";
  c::hmac_sha256(k6.data(), k6.size(), reinterpret_cast<const uint8_t*>(d6), strlen(d6), out);
  check(c::ct_memeq(out, from_hex(
      "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54").data(), 32),
      "RFC 4231 HMAC-SHA256 case 6 (>64-byte key)");
}

static void test_aes256_block() {
  // FIPS 197 Appendix C.3
  auto key = from_hex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
  auto pt = from_hex("00112233445566778899aabbccddeeff");
  auto ct_want = from_hex("8ea2b7ca516745bfeafc49904b496089");

  uint8_t rk[240];
  c::detail::aes256_expand_key(key.data(), rk);
  uint8_t ct[16], rt[16];
  c::detail::aes256_encrypt_block_rk(rk, pt.data(), ct);
  check(c::ct_memeq(ct, ct_want.data(), 16), "FIPS 197 AES-256 encrypt vector");
  c::detail::aes256_decrypt_block_rk(rk, ct, rt);
  check(c::ct_memeq(rt, pt.data(), 16), "FIPS 197 AES-256 decrypt round-trip");
}

static void test_aes256_kw_and_kwp() {
  // RFC 3394 Section 4.6 (256-bit KEK, 256-bit Key Data)
  auto kek = from_hex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
  auto kd = from_hex("00112233445566778899aabbccddeeff000102030405060708090a0b0c0d0e0f");
  auto want = from_hex("28c9f404c4b810f4cbccb35cfb87f8263f5786e2d80ed326cbc7f0e71a99f43bfb988b9b7a02dd21");

  std::vector<uint8_t> wrapped, unwrapped;
  check(c::aes256_kw_wrap(kek.data(), kd.data(), kd.size(), wrapped), "AES-256 KW wrap succeeds");
  check(wrapped.size() == want.size() && c::ct_memeq(wrapped.data(), want.data(), want.size()),
        "RFC 3394 section 4.6 exact vector");
  check(c::aes256_kw_unwrap(kek.data(), wrapped.data(), wrapped.size(), unwrapped) &&
            unwrapped.size() == kd.size() && c::ct_memeq(unwrapped.data(), kd.data(), kd.size()),
        "AES-256 KW unwrap round-trip");

  wrapped[5] ^= 0x01;
  check(!c::aes256_kw_unwrap(kek.data(), wrapped.data(), wrapped.size(), unwrapped),
        "AES-256 KW unwrap rejects tampered ciphertext");
  check(!c::aes256_kw_wrap(kek.data(), kd.data(), 8, wrapped),
        "AES-256 KW wrap rejects input shorter than 16 bytes");
  check(!c::aes256_kw_wrap(kek.data(), kd.data(), 20, wrapped),
        "AES-256 KW wrap rejects non-multiple-of-8 length");

  // RFC 5649 AES-256 KWP round-trip across single-block and padded multi-block lengths.
  for (size_t n : {size_t{1}, size_t{7}, size_t{8}, size_t{9}, size_t{20}}) {
    std::vector<uint8_t> plain(n);
    for (size_t i = 0; i < n; ++i) plain[i] = static_cast<uint8_t>(0xa0 + i);
    std::vector<uint8_t> w, rt;
    check(c::aes256_kwp_wrap(kek.data(), plain.data(), plain.size(), w), "AES-256 KWP wrap succeeds");
    check(c::aes256_kwp_unwrap(kek.data(), w.data(), w.size(), rt) && rt == plain,
          "AES-256 KWP unwrap round-trip matches plaintext");
    w[w.size() - 1] ^= 0x80;
    check(!c::aes256_kwp_unwrap(kek.data(), w.data(), w.size(), rt),
          "AES-256 KWP unwrap rejects tampered output");
  }
}

static void test_chacha20_poly1305() {
  // RFC 8439 Section 2.8.2
  auto key = from_hex("808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f");
  auto nonce = from_hex("070000004041424344454647");
  auto aad = from_hex("50515253c0c1c2c3c4c5c6c7");
  const char* text =
      "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, "
      "sunscreen would be it.";
  const auto* pt = reinterpret_cast<const uint8_t*>(text);
  const size_t len = strlen(text);
  auto want_tag = from_hex("1ae10b594f09e26a7e902ecbd0600691");
  auto want_ct = from_hex(
      "d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d6"
      "3dbea45e8ca9671282fafb69da92728b1a71de0a9e060b2905d6a5b67ecd3b36"
      "92ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc"
      "3ff4def08e4b7a9de576d26586cec64b6116");

  std::vector<uint8_t> ct(len), out(len);
  uint8_t tag[16];
  c::chacha20_poly1305_seal(key.data(), nonce.data(), aad.data(), aad.size(),
                            pt, len, ct.data(), tag);
  check(c::ct_memeq(ct.data(), want_ct.data(), len), "RFC 8439 ChaCha20-Poly1305 ciphertext");
  check(c::ct_memeq(tag, want_tag.data(), 16), "RFC 8439 ChaCha20-Poly1305 tag");
  check(c::chacha20_poly1305_open(key.data(), nonce.data(), aad.data(), aad.size(),
                                  ct.data(), len, tag, out.data()) &&
            c::ct_memeq(out.data(), pt, len),
        "RFC 8439 ChaCha20-Poly1305 open round-trip");

  // Single-bit flips in ciphertext, tag, and AAD must fail authentication.
  ct[0] ^= 1;
  check(!c::chacha20_poly1305_open(key.data(), nonce.data(), aad.data(), aad.size(),
                                   ct.data(), len, tag, out.data()),
        "ChaCha20-Poly1305 rejects flipped ciphertext bit");
  ct[0] ^= 1;
  tag[15] ^= 1;
  check(!c::chacha20_poly1305_open(key.data(), nonce.data(), aad.data(), aad.size(),
                                   ct.data(), len, tag, out.data()),
        "ChaCha20-Poly1305 rejects flipped tag bit");
  tag[15] ^= 1;
  aad[0] ^= 1;
  check(!c::chacha20_poly1305_open(key.data(), nonce.data(), aad.data(), aad.size(),
                                   ct.data(), len, tag, out.data()),
        "ChaCha20-Poly1305 rejects flipped AAD bit");
}

int main() {
  test_helpers();
  test_sha256();
  test_hmac_sha256();
  test_aes256_block();
  test_aes256_kw_and_kwp();
  test_chacha20_poly1305();

  if (failures) {
    fprintf(stderr, "%d failure(s) out of %d checks\n", failures, checks);
    return 1;
  }
  printf("akscryptotest: %d/%d checks passed\n", checks, checks);
  return 0;
}
