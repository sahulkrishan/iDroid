// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the Apple Credential Manager stand-in: SEPControl and verify policy.
//   scripts/test-host.sh
#include <cstdio>
#include <cstring>
#include <vector>

#include "../../kernel/acm.h"

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

namespace {

void add(std::vector<uint8_t>& v, uint32_t word) {
  uint8_t b[4];
  memcpy(b, &word, 4);
  v.insert(v.end(), b, b + 4);
}

// A SEPControl request as the client library lays it out: header, context, one parameter
// per entry of `parameters` (its length), then the input.
std::vector<uint8_t> request(const std::vector<uint32_t>& input,
                             const std::vector<uint32_t>& parameters = {}) {
  std::vector<uint8_t> v = {'D', 'R', 'C', 'S', 0x33, 0, 0, 2};
  v.resize(8 + 16);
  add(v, static_cast<uint32_t>(parameters.size()));
  for (uint32_t bytes : parameters) {
    add(v, 1);
    add(v, bytes);
    v.resize(v.size() + bytes);
  }
  add(v, static_cast<uint32_t>(4 * input.size()));
  for (uint32_t word : input) add(v, word);
  return v;
}

// The answer's length, or -1 for a request refused.
long answer(const std::vector<uint8_t>& v, size_t size) {
  uint32_t length = 0xffffffff;
  return idroid::acm::sep_control(v.data(), size, length) ? static_cast<long>(length) : -1;
}
long answer(const std::vector<uint8_t>& v) { return answer(v, v.size()); }

// A verify-policy request: header, context, the policy's name, then its flags.
std::vector<uint8_t> verify(const char* policy) {
  std::vector<uint8_t> v = {'D', 'R', 'C', 'S', 0x03, 0, 0, 2};
  v.resize(8 + 16);
  v.insert(v.end(), policy, policy + strlen(policy) + 1);
  v.push_back(1);
  v.resize(v.size() + 8);
  return v;
}

bool owner(const std::vector<uint8_t>& v, size_t size) {
  return idroid::acm::device_owner_policy(v.data(), size);
}
bool owner(const std::vector<uint8_t>& v) { return owner(v, v.size()); }

std::vector<uint8_t> env_var(uint32_t id) {
  std::vector<uint8_t> v = {'D', 'R', 'C', 'S', 0x19, 0, 0, 2};
  add(v, id);
  return v;
}

}  // namespace

int main() {
  const auto v16 = env_var(16), v20 = env_var(20), v69 = env_var(69);
  check(v16.size() == 12, "GetEnvironmentVariable request is 12 bytes");
  check(idroid::acm::absent_env_variable(v16.data(), v16.size()), "preboot variable 16 is absent");
  check(idroid::acm::absent_env_variable(v20.data(), v20.size()), "preboot variable 20 is absent");
  check(!idroid::acm::absent_env_variable(v69.data(), v69.size()), "pool info variable 69 keeps zero reply");
  check(!idroid::acm::absent_env_variable(v16.data(), 8), "truncated env variable request is not absent");

  const auto policy = verify("DeviceOwnerAuthentication");
  check(policy.size() == 59, "the device owner's request is the 59 bytes seen");
  check(owner(policy), "DeviceOwnerAuthentication is answered");
  check(owner(verify("DeviceOwnerAuthenticationWithBiometrics")), "and with biometrics");
  check(!owner(verify("DeviceRegistration")), "another policy is not");
  check(!owner(policy, 24) && !owner(policy, 49), "a name cut short is refused");
  const auto* reply = idroid::acm::kUnsatisfiedPasscode;
  check(sizeof idroid::acm::kUnsatisfiedPasscode == 24, "verdict, header and data: 24 bytes");
  check(reply[0] == 0, "the policy is not satisfied");
  check(reply[1] == 1 && reply[4] == 4, "a passcode requirement with 4 bytes of data");

  const auto status = request({1, 2, 0});
  check(status.size() == 44, "the ratchet's status request is the 44 bytes seen");
  check(answer(status) == 0x200, "the ratchet's configuration and status: 512 bytes");
  check(answer(request({1, 2, 0}, {0, 5})) == 0x200, "parameters before the input are skipped");
  check(answer(request({1, 1, 0})) == 0, "the ratchet's reset: an empty answer");
  check(answer(request({2, 2, 0})) == 0, "another control code: an empty answer");
  check(answer(request({})) == 0, "no input: an empty answer");
  bool refused = true;
  for (size_t size = 0; size < status.size(); ++size) refused = refused && answer(status, size) == -1;
  check(refused, "a request cut short is refused");
  auto bad = request({1, 2, 0}, {4});
  memset(bad.data() + 32, 0xff, 4);  // the parameter's length
  check(answer(bad) == -1, "a parameter longer than the request is refused");
  if (failures) {
    fprintf(stderr, "acmtest: %d failed\n", failures);
    return 1;
  }
  printf("acmtest: all ok\n");
}
