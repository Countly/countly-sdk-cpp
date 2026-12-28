#include <string>

#include "countly.hpp"
#include "doctest.h"
#include "sha256.hpp"
#include "test_utils.hpp"

using namespace cly;

TEST_CASE("SHA-256 gives the digests of the NIST examples") {
  CHECK(sha256::hexDigest("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(sha256::hexDigest("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  // 448 bits: the first length that needs a second block for the padding
  CHECK(sha256::hexDigest("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  // 896 bits
  CHECK(sha256::hexDigest("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu") == "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");
  CHECK(sha256::hexDigest(std::string(1000000, 'a')) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST_CASE("SHA-256 pads messages of every length up to 200 bytes correctly") {
  // The messages are the bytes 0, 1, 2 and so on. The expected value is the digest of their 201 digests in a row, from
  // Python: sha256("".join(sha256(bytes(range(n))).hexdigest() for n in range(201)).encode()).hexdigest()
  std::string message;
  std::string digests;
  for (int length = 0; length <= 200; length++) {
    const std::string digest = sha256::hexDigest(message);
    CHECK(digest.size() == 64);
    digests += digest;
    message += static_cast<char>(length);
  }
  CHECK(sha256::hexDigest(digests) == "b367ea311264aae50e6260b96a10761169ce3eec5d5f8f2258351f82c7252776");
}

#ifndef COUNTLY_USE_CUSTOM_SHA256
TEST_CASE("The checksum of a recorded request is the one that OpenSSL gave") {
  test_utils::clearSDK();
  // A session request with its checksum, recorded from a build that took its SHA-256 from OpenSSL
  const std::string body = "app_key=probe%2Dapp%2Dkey&av=1.0&begin_session=1&device_id=checksum%2Dprobe%2Ddevice&dow=1&hour=15&metrics=%7B%22_app_version%22%3A%221.0%22%2C%22_carrier%22%3A%22carrier%22%2C%22_device%22%3A%22MacBook%22%2C%22_os%22%3A%22macOS%22%2C%22_os_version%22%3A%2214%22%2C%22_"
                           "resolution%22%3A%221920x1080%22%7D&sdk_name=cpp%2Dnative%2Dunknown&sdk_version=26.8.1&t=0&timestamp=1798460404459&tz=180&user_details=%7B%22name%22%3A%22Checksum%20Probe%20%C5%A1%20%E6%B5%8B%22%7D&rr=1";
  CHECK(Countly::getInstance().calculateChecksum("s4lt & ünï", body) == "37e9d1755eb6cab87a583a62d6098e3de0d7b4f160fbdacd8cad334512707ca5");
}
#endif
