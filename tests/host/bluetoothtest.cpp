// SPDX-License-Identifier: GPL-3.0-or-later

// Run both ends of bluetoothd's virtual H4 transport, with a local socket
// in place of Android's scanner. No firmware, radio or device data needed.
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../../kernel/bluetooth.h"
#include "../../kernel/signals.h"

namespace idroid {
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*main)(void*), void* arg) {
  return pthread_create(t, attr, main, arg);
}
}  // namespace idroid

using namespace idroid::bluetooth;
using Bytes = std::vector<uint8_t>;

static void send_bytes(int fd, const Bytes& bytes) {
  assert(write(fd, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()));
}

static bool ready(int fd, int timeout = 3000) {
  pollfd p{fd, POLLIN, 0};
  int result = poll(&p, 1, timeout);
  assert(result >= 0);
  return result != 0;
}

static Bytes event(int fd) {
  Bytes data(3);
  assert(ready(fd) && read(fd, data.data(), 3) == 3 && data[0] == 4);
  data.resize(3 + data[2]);
  assert(read(fd, data.data() + 3, data[2]) == data[2]);
  return data;
}

int main() {
  signal(SIGPIPE, SIG_IGN);
  assert(!socket_path && daemon("/usr/sbin/bluetoothd") && !daemon("/tmp/bluetoothd"));
  assert(supported("iPhone14,7", "24B156", "/tmp/bt"));
  assert(!supported("iPad14,1", "24B156", "/tmp/bt"));
  assert(!supported("iPhone14,7", "other", "/tmp/bt"));
  assert(!supported("iPhone14,7", "24B156", nullptr));
  assert(!supported("iPhone14,7", "24B156", ""));
  assert(!supported("iPhone14,7", "24B156", "relative"));
  char dir[80];
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp || strlen(tmp) > 60) tmp = access(".", W_OK) == 0 ? "." : "/data/local/tmp";
  snprintf(dir, sizeof dir, "%s/bt-test-XXXXXX", tmp);
  assert(mkdtemp(dir));
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  snprintf(address.sun_path, sizeof address.sun_path, "%s/discovery.sock", dir);
  socket_path = address.sun_path;
  int server = socket(AF_UNIX, SOCK_SEQPACKET, 0);
  assert(server >= 0);
  // Some Android policies deny shell (but not run-as) a socket in /data/local/tmp.
  bool bound = bind(server, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0;
  if (!bound && (errno == EACCES || errno == EPERM)) {
    puts("bluetoothtest: socket unavailable to shell, run under the app uid");
    close(server);
    rmdir(dir);
    return 0;
  }
  assert(bound && listen(server, 1) == 0);

  assert(open_endpoint(false, O_RDONLY) == -1 && errno == ENXIO);
  int tx = open_endpoint(true, O_WRONLY);
  int rx = open_endpoint(false, O_RDONLY | O_NONBLOCK);
  assert(tx >= 0 && rx >= 0 && (fcntl(rx, F_GETFL) & O_NONBLOCK));
  assert(!(fcntl(tx, F_GETFL) & O_NONBLOCK));
  auto power_on = [&] {
    assert(ready(server));
    int signal = accept(server, nullptr, nullptr);
    uint8_t notice;
    assert(signal >= 0 && ready(signal) && read(signal, &notice, 1) == 1 && notice == 'P');
    assert(ready(signal) && read(signal, &notice, 1) == 0);
    close(signal);
  };
  power_on();
  auto command = [&](unsigned op, const Bytes& params = {}, unsigned status = 0) {
    send_bytes(tx, {1, uint8_t(op), uint8_t(op >> 8), uint8_t(params.size())});
    if (!params.empty()) send_bytes(tx, params);
    Bytes reply = event(rx);
    assert(reply.size() >= 7 && reply[1] == 14 && reply[3] == 1);
    assert(reply[4] == uint8_t(op) && reply[5] == op >> 8 && reply[6] == status);
    return reply;
  };
  send_bytes(tx, {1});
  send_bytes(tx, {3, 12, 0, 1, 1, 16, 0});  // fragmented Reset and Local Version
  assert(event(rx) == Bytes({4, 14, 4, 1, 3, 12, 0}));
  assert(event(rx).size() == 15);
  auto supported = command(0x1002);
  assert(supported.size() == 71 && (supported[7] & 0x90) == 0x90);  // Create Connection and Cancel
  assert((supported[16] & 0x30) == 0x30);  // Read/Write Automatic Flush Timeout
  command(0x0c28, {1,0,2,0}, 2);
  assert(command(0x0c14).size() == 255);
  assert(command(0xfce2, Bytes(251, 7)).size() == 258);
  command(0xfce2, Bytes(252), 0x12);
  command(0x200d, {}, 1);  // this firmware uses Extended Create Connection
  command(0xfe29, {1}, 0x12);
  command(0xfe29, {2,0,0,0,0,0,0,0,0}, 0x12);
  command(0xfe29, {0x19,0,0,0,0,0,0,0,0});
  command(0xfe29, {0,0,0,0,0,0,0,0,0});
  command(0x200b, {1,32,0,64,0,0,0}, 0x12);
  command(0x200b, {1,64,0,32,0,0,0});
  command(0x200c, {1, 0});
  command(0x200b, {1,64,0,32,0,0,0}, 0x0c);
  command(0x2001, {2,0,0,0,0,0,0,0});
  assert(!ready(server, 0));  // LE Meta Event still masked
  command(0x0c01, {0,0,0,0,0,0,0,32});
  assert(ready(server));
  int peer = accept(server, nullptr, nullptr);
  assert(peer >= 0);
  // Discard oversized packets, invalid address types and partial AD fields.
  send_bytes(peer, Bytes(72, 0));
  send_bytes(peer, {1,2,3,4,5,6,2,0,197,2,1,6});
  send_bytes(peer, {1,2,3,4,5,6,0,0,197,2,1,6,4,9});
  send_bytes(peer, {1,2,3,4,5,6,1,1,197,2,1,6,0,0});
  assert(event(rx) == Bytes({4,62,15,2,1,0,1,6,5,4,3,2,1,3,2,1,6,197}));
  // A full 31-byte advertisement followed by a short scan response.
  Bytes record{1,2,3,4,5,6,0,0,180,30,255};
  record.resize(9 + 31);
  record.insert(record.end(), {3,9,'B','T'});
  send_bytes(peer, record);
  auto adv = event(rx);
  assert(adv.size() == 46 && adv[5] == 2 && adv[13] == 31 && adv.back() == 180);
  assert(event(rx) == Bytes({4,62,16,2,1,4,0,6,5,4,3,2,1,4,3,9,'B','T',180}));
  record[9] = 2;
  record[10] = 1;
  record[11] = 6;
  send_bytes(peer, record);
  assert(event(rx) == Bytes({4,62,15,2,1,2,0,6,5,4,3,2,1,3,2,1,6,180}));
  assert(event(rx) == Bytes({4,62,16,2,1,4,0,6,5,4,3,2,1,4,3,9,'B','T',180}));
  // No AD fields at all before the 31-byte boundary. A truncated
  // response must not leak an empty report, a valid one needs both.
  record[9] = record[10] = record[11] = 0;
  send_bytes(peer, Bytes(record.begin(), record.end() - 4));
  send_bytes(peer, Bytes(record.begin(), record.end() - 1));
  send_bytes(peer, record);
  assert(event(rx) == Bytes({4,62,12,2,1,2,0,6,5,4,3,2,1,0,180}));
  assert(event(rx) == Bytes({4,62,16,2,1,4,0,6,5,4,3,2,1,4,3,9,'B','T',180}));
  command(0x200c, {0, 0});
  uint8_t byte;
  assert(ready(peer) && read(peer, &byte, 1) == 0);
  close(peer);
  command(0xfe29, {1,2,1,2,9,0,0,0,0});
  assert(ready(server));
  peer = accept(server, nullptr, nullptr);
  assert(peer >= 0);
  close(peer);
  command(0xfe29, {1,2,1,2,9,0,0,0,0});
  assert(!ready(server, 25));  // a timed-out scan does not restart
  command(0x0c03);
  auto inquiry = [&](uint8_t length, uint8_t count = 0, uint8_t status = 0) {
    send_bytes(tx, {1,1,4,5,0x33,0x8b,0x9e,length,count});
    assert(event(rx) == Bytes({4,15,4,status,1,1,4}));
  };
  auto accept_inquiry = [&] {
    assert(ready(server));
    int fd = accept(server, nullptr, nullptr);
    assert(fd >= 0 && ready(fd) && read(fd, &byte, 1) == 1 && byte == 'I');
    return fd;
  };
  auto ended = [&](int fd) {
    assert(ready(fd) && read(fd, &byte, 1) == 0);
    close(fd);
  };
  inquiry(0, 0, 0x12);
  inquiry(49, 0, 0x12);
  assert(!ready(server, 0));
  command(0x0c45, {2});
  inquiry(1);
  assert(!ready(server, 25));  // Extended Inquiry Result is masked at reset.
  command(0x0402);
  command(0x0c01, {3,0,0,0,2,64,0,32});
  inquiry(4, 64);  // 24B156 Settings
  int br = accept_inquiry();
  inquiry(4, 64, 0x0c);
  assert(!ready(server, 25));
  Bytes audio{1,2,3,4,5,6,0x18,4,0x24,200,'B','T'};
  send_bytes(br, Bytes(259, 'X'));
  send_bytes(br, Bytes(audio.begin(), audio.begin() + 10));
  send_bytes(br, {1,2,3,4,5,6,0x18,4,0x24,127,'B','T'});
  for (int i : {6,9,10}) {
    Bytes bad = audio;
    bad[i] = i == 6 ? 1 : i == 9 ? 128 : 0;
    send_bytes(br, bad);
  }
  send_bytes(br, audio);
  Bytes expected{4,47,255,1,6,5,4,3,2,1,1,0,0x18,4,0x24,0,0,200,3,9,'B','T'};
  expected.resize(258);
  assert(event(rx) == expected);
  // Incomplete UTF-8 at the EIR boundary must not reach bluetoothd.
  Bytes large(audio.begin(), audio.begin() + 10);
  large.resize(10 + 237, 'X');
  large.insert(large.end(), {0xe9,0x9f,0xb3});
  send_bytes(br, large);
  auto eir = event(rx);
  assert(eir.size() == 258 && eir[18] == 238 && eir[19] == 8 && eir[256] == 'X' && !eir[257]);
  // The LE stream stays up when Classic Inquiry ends.
  command(0x2001, {2,0,0,0,0,0,0,0});
  command(0x200c, {1,0});
  assert(ready(server));
  peer = accept(server, nullptr, nullptr);
  assert(peer >= 0);
  command(0x0402);
  ended(br);
  command(0x0402, {}, 0x0c);
  send_bytes(peer, {1,2,3,4,5,6,1,1,197,2,1,6});
  assert(event(rx) == Bytes({4,62,15,2,1,0,1,6,5,4,3,2,1,3,2,1,6,197}));
  command(0x200c, {0,0});
  ended(peer);
  for (uint8_t mode : {0,1,2}) {
    command(0x0c45, {mode});
    inquiry(4, 1);
    br = accept_inquiry();
    send_bytes(br, audio);
    if (mode == 0) assert(event(rx) == Bytes({4,2,15,1,6,5,4,3,2,1,1,0,0,0x18,4,0x24,0,0}));
    if (mode == 1) assert(event(rx) == Bytes({4,34,15,1,6,5,4,3,2,1,1,0,0x18,4,0x24,0,0,200}));
    if (mode == 2) assert(event(rx) == expected);
    assert(event(rx) == Bytes({4,1,1,0}));  // hit response limit, no 5 s wait
    ended(br);
  }
  inquiry(4);
  br = accept_inquiry();
  command(0x0c03);
  ended(br);
  inquiry(1);
  br = accept_inquiry();
  assert(event(rx) == Bytes({4,1,1,0}));
  ended(br);
  // Settings' visibility offer requires both page scan and Inquiry.
  // Never forward the guest's name or change inquiry results.
  auto accept_offer = [&] {
    assert(ready(server));
    int fd = accept(server, nullptr, nullptr);
    uint8_t notice[2];
    assert(fd >= 0 && ready(fd) && read(fd, notice, sizeof notice) == 1 && notice[0] == 'V');
    return fd;
  };
  command(0x0c01, {3,0,0,0,2,64,0,32});
  command(0x0c45, {2});
  command(0x0c13, Bytes(248, 'Z'));
  command(0x0c1a, {2});
  assert(!ready(server, 25));
  inquiry(1);
  int offer = accept_offer();
  br = accept_inquiry();
  assert(!ready(offer, 25));  // a system dialog must not preempt the search
  assert(event(rx) == Bytes({4,1,1,0}));
  ended(br);
  assert(ready(offer) && read(offer, &byte, 1) == 1 && byte == 'D');
  inquiry(4, 1);
  br = accept_inquiry();
  assert(!ready(server, 25));
  send_bytes(br, audio);
  assert(event(rx) == expected);
  assert(event(rx) == Bytes({4,1,1,0}));
  ended(br);
  assert(!ready(offer, 25));  // idle retries cannot renew visibility
  // With a saved peer, Settings cancels Inquiry on exit but can leave
  // page scan enabled. Re-entering must start with a fresh offer.
  inquiry(4);
  br = accept_inquiry();
  command(0x0402);
  ended(br);
  ended(offer);
  inquiry(4);
  offer = accept_offer();
  br = accept_inquiry();
  command(0x0402);  // exit before the first search has completed
  ended(br);
  ended(offer);
  command(0x0c1a, {0});
  // A visibility offer can report only one newly bonded peer. No link key
  // or sighting crosses this socket. Even a guest confirmation must be
  // followed by a fresh positive reply from the Android side.
  command(0x0c01, {0x5f,0,0xc0,0,2,64,0x27,32});
  const Bytes bond{1,2,3,4,5,6,12,1,0x38,'P','C'};
  auto visible = [&] {
    command(0x0c1a, {0});
    command(0x0c1a, {2});
    inquiry(1, 1);
    int fd = accept_offer();
    int search = accept_inquiry();
    send_bytes(search, audio);
    assert(event(rx) == expected);
    assert(event(rx) == Bytes({4,1,1,0}));
    ended(search);
    assert(ready(fd) && read(fd, &byte, 1) == 1 && byte == 'D');
    return fd;
  };
  offer = visible();
  send_bytes(offer, bond);  // SSP is off
  ended(offer);
  assert(!ready(rx, 25));
  command(0x0c56, {1});
  offer = visible();
  send_bytes(offer, Bytes(258, 'X'));
  ended(offer);
  assert(!ready(rx, 25));
  command(0x042c, {6,5,4,3,2,1}, 0x0c);
  offer = visible();
  send_bytes(offer, bond);
  assert(event(rx) == Bytes({4,4,10,6,5,4,3,2,1,12,1,0x38,1}));
  send_bytes(tx, {1,10,4,7,6,5,4,3,2,1,0x0f});
  assert(event(rx) == Bytes({4,15,4,0,1,10,4}));
  assert(event(rx) == Bytes({4,3,11,0x0f,0,0,6,5,4,3,2,1,1,0}));
  ended(offer);
  auto incoming = [&] {
    offer = visible();
    send_bytes(offer, bond);
    assert(event(rx) == Bytes({4,4,10,6,5,4,3,2,1,12,1,0x38,1}));
    send_bytes(tx, {1,9,4,7,1,2,3,4,5,6,1});  // wrong address
    assert(event(rx) == Bytes({4,15,4,2,1,9,4}));
    send_bytes(tx, {1,9,4,7,6,5,4,3,2,1,1});
    assert(event(rx) == Bytes({4,15,4,0,1,9,4}));
    assert(event(rx) == Bytes({4,3,11,0,1,0,6,5,4,3,2,1,1,0}));
    assert(event(rx) == Bytes({4,0x17,6,6,5,4,3,2,1}));
    command(0x040c, {6,5}, 0x12);
    command(0x042c, {6,5,4,3,2,1}, 0x0c);  // out of order
    assert(command(0x040c, {6,5,4,3,2,1}) == Bytes({4,14,10,1,12,4,0,6,5,4,3,2,1}));
    assert(event(rx) == Bytes({4,0x32,9,6,5,4,3,2,1,3,0,4}));
    assert(event(rx) == Bytes({4,0x31,6,6,5,4,3,2,1}));
    command(0x042b, {6,5,4,3,2,1,1,0,255}, 0x12);
    command(0x042b, {6,5,4,3,2,1,1,0,4});
    assert(event(rx) == Bytes({4,0x33,10,6,5,4,3,2,1,0,0,0,0}));
    // bluetoothd itself suspends the search for the incoming SSP prompt.
    inquiry(4);
    int search = accept_inquiry();
    command(0x0402);
    ended(search);
    assert(!ready(offer, 0));
    send_bytes(tx, {1,0x19,4,10,6,5,4,3,2,1,1,0,0,0});
    assert(event(rx) == Bytes({4,15,4,0,1,0x19,4}));
    Bytes name{4,7,255,0,6,5,4,3,2,1,'P','C'};
    name.resize(258);
    assert(event(rx) == name);
  };
  auto confirm = [&] {
    command(0x042c, {6,5,4,3,2,1});
    assert(ready(offer) && read(offer, &byte, 1) == 1 && byte == '?');
    assert(!ready(rx, 25));
  };
  const Bytes down{4,5,4,0,1,0,0x13};
  auto refused = [&] {
    assert(event(rx) == Bytes({4,0x36,7,5,6,5,4,3,2,1}));
    assert(event(rx) == down);
    assert(!ready(rx, 25));
  };
  incoming();
  command(0x042d, {6,5,4,3,2,1});
  refused();
  ended(offer);
  incoming();
  confirm();
  close(offer);  // Android revoked the bond or the panel stopped
  refused();
  incoming();
  send_bytes(offer, {'Y'});  // unsolicited approval
  refused();
  ended(offer);
  incoming();
  confirm();
  command(0x0c1a, {0});  // left the page during the final check
  refused();
  ended(offer);
  auto verifyKey = [&] {
    assert(event(rx) == Bytes({4,0x36,7,0,6,5,4,3,2,1}));
    auto key = event(rx);
    assert(key.size() == 26 && key.back() == 4);
    assert(Bytes(key.begin(), key.begin() + 9) == Bytes({4,0x18,23,6,5,4,3,2,1}));
  };
  auto approve = [&] {
    confirm();
    send_bytes(offer, {'Y'});
    verifyKey();
    ended(offer);
  };
  incoming();
  approve();
  assert(!ready(rx, 250));  // do not tear down the link in the key notification burst
  command(0x1009);  // the controller still responds during the grace period
  assert(event(rx) == down);
  incoming();
  approve();
  send_bytes(tx, {1,6,4,3,1,0,0x13});  // explicit disconnect takes precedence
  assert(event(rx) == Bytes({4,15,4,0,1,6,4}));
  assert(event(rx) == down);
  assert(!ready(rx, 25));
  // Tapping a Classic audio row asks the panel to pair only that peer.
  // Close the incoming offer; do not treat its response as an outbound bond.
  auto createClassic = [&](unsigned status) {
    send_bytes(tx, {1,5,4,13,6,5,4,3,2,1,0x18,0xcc,1,0,0,0,1});
    assert(event(rx) == Bytes({4,15,4,uint8_t(status),1,5,4}));
  };
  auto page = [&] {
    int previous = visible();
    createClassic(0);
    ended(previous);
    assert(ready(server));
    offer = accept(server, nullptr, nullptr);
    uint8_t target[8];
    assert(offer >= 0 && ready(offer) && read(offer, target, sizeof target) == 7);
    assert(Bytes(target, target + 7) == Bytes({'C',1,2,3,4,5,6}));
    assert(!ready(rx, 25));
  };
  command(0x0c1a, {0});
  createClassic(0x0c);
  send_bytes(tx, {1,5,4,0});
  assert(event(rx) == Bytes({4,15,4,0x12,1,5,4}));
  assert(!ready(server, 25));
  page();
  createClassic(0x0c);
  send_bytes(offer, {'B'});  // cancellation still works during route selection
  assert(!ready(rx, 25));
  command(0x0408, {5,5,4,3,2,1}, 2);
  command(0x0408, {6,5,4,3,2,1});
  assert(event(rx) == Bytes({4,3,11,2,0,0,6,5,4,3,2,1,1,0}));
  ended(offer);
  for (const auto& wrong : {bond, Bytes{7,2,3,4,5,6,4,4,0x24,'B'}, Bytes{'Y'}}) {
    page();
    send_bytes(offer, wrong);
    assert(event(rx) == Bytes({4,3,11,5,0,0,6,5,4,3,2,1,1,0}));
    ended(offer);
  }
  for (uint8_t invalid : {'B', 'R'}) {
    page();
    send_bytes(offer, {'B'});
    send_bytes(offer, {invalid});  // no renewal or switch to a saved key
    assert(event(rx) == Bytes({4,3,11,5,0,0,6,5,4,3,2,1,1,0}));
    ended(offer);
  }
  page();
  send_bytes(offer, {'B'});
  send_bytes(offer, {1,2,3,4,5,6,4,4,0x24,'B'});
  assert(event(rx) == Bytes({4,3,11,0,1,0,6,5,4,3,2,1,1,0}));
  assert(event(rx) == Bytes({4,0x17,6,6,5,4,3,2,1}));
  send_bytes(tx, {1,15,4,4,1,0,0x18,0xcc});
  assert(event(rx) == Bytes({4,15,4,0,1,15,4}));
  assert(event(rx) == Bytes({4,29,5,0,1,0,0x18,0xcc}));
  for (uint8_t op : {27,29}) {
    send_bytes(tx, {1,op,4,2,1,0});
    assert(event(rx) == Bytes({4,15,4,0,1,op,4}));
    auto reply = event(rx);
    assert(reply[1] == (op == 27 ? 11 : 12) && !reply[3] && reply[4] == 1 && !reply[5]);
  }
  command(0x0809, {9,0}, 2);
  assert(command(0x0809, {1,0}) == Bytes({4,14,7,1,9,8,0,1,0,0}));
  command(0x080d, {1,0,0,0});
  send_bytes(tx, {2,1,32,10,0,6,0,1,0,10,1,2,0,2,0});
  assert(event(rx) == Bytes({4,19,5,1,1,0,1,0}));
  command(0x040c, {6,5,4,3,2,1});
  assert(event(rx)[1] == 0x32);
  assert(event(rx)[1] == 0x31);
  command(0x042b, {6,5,4,3,2,1,1,0,4});
  assert(event(rx)[1] == 0x33);
  confirm();
  send_bytes(offer, {'A',16});
  verifyKey();
  auto fromGuest = [&](const Bytes& data) {
    Bytes packet(data.size() + 1);
    assert(ready(offer) && read(offer, packet.data(), packet.size()) == ssize_t(data.size()));
    assert(std::equal(data.begin(), data.end(), packet.begin()));
  };
  fromGuest({6,0,1,0,10,1,2,0,2,0});  // queued during SSP
  command(0x0c37, {1,0,0,32});
  command(0x1408, {1,0}, 0x0c);
  send_bytes(tx, {1,0x13,4,3,1,0,1});
  assert(event(rx) == Bytes({4,15,4,0,1,0x13,4}));
  assert(event(rx) == Bytes({4,8,4,0,1,0,1}));
  assert(command(0x1408, {1,0}).back() == 16);
  assert(command(0x0c27, {1,0}) == Bytes({4,14,8,1,0x27,12,0,1,0,0,0}));
  assert(command(0x0c28, {1,0,0xff,7}) == Bytes({4,14,6,1,0x28,12,0,1,0}));
  command(0x0c28, {1,0,0,8}, 0x12);
  command(0x0c28, {2,0,1,0}, 2);
  command(0x0c28, {1,0}, 0x12);
  assert(command(0x0c27, {1,0}) == Bytes({4,14,8,1,0x27,12,0,1,0,0xff,7}));
  send_bytes(tx, {2,1,32,6,0,5,0,66,0,11,12});
  assert(event(rx) == Bytes({4,19,5,1,1,0,1,0}));
  assert(!ready(offer, 25));
  send_bytes(tx, {2,1,16,3,0,13,14,15});
  assert(event(rx) == Bytes({4,19,5,1,1,0,1,0}));
  fromGuest({5,0,66,0,11,12,13,14,15});
  command(0x0c1a, {0});  // an audio route can outlive Settings
  command(0x0c03, {1}, 0x12);  // malformed Reset does not close it
  send_bytes(offer, {2,0,65,0,2,1});
  Bytes frame(11);
  assert(ready(rx) && read(rx, frame.data(), frame.size()) == 11);
  assert(frame == Bytes({2,1,32,6,0,2,0,65,0,2,1}));
  close(offer);
  assert(event(rx) == down);
  auto resume = [&](bool saved, bool reported = false) {
    page();
    if (reported) send_bytes(offer, {1,2,3,4,5,6,4,4,0x24,'B'});
    else send_bytes(offer, {'R'});
    assert(event(rx) == Bytes({4,3,11,0,1,0,6,5,4,3,2,1,1,0}));
    assert(event(rx) == Bytes({4,0x17,6,6,5,4,3,2,1}));
    Bytes key{6,5,4,3,2,1};
    if (saved) key.resize(22, 5);
    command(saved ? 0x040b : 0x040c, key);
    if (saved) fromGuest({'?'});
  };
  resume(false);  // an Android record alone must never create a guest key
  assert(event(rx) == down);
  ended(offer);
  resume(true, true);  // a saved row was also reported as the active sink
  send_bytes(offer, {'A',16});
  assert(!ready(rx, 30));
  assert(command(0x0c27, {1,0}) == Bytes({4,14,8,1,0x27,12,0,1,0,0,0}));
  send_bytes(tx, {2,1,32,5,0,1,0,66,0,0}); // media before Encryption Change
  assert(event(rx) == Bytes({4,19,5,1,1,0,1,0}));
  assert(event(rx) == down);
  ended(offer);
  for (Bytes invalid : {Bytes{'Y'}, Bytes{'A',0}, Bytes{'A',17}}) {
    resume(true);
    send_bytes(offer, invalid);
    assert(event(rx) == down);
    ended(offer);
  }
  resume(true);
  send_bytes(offer, {'A',16});
  assert(!ready(rx, 30));  // resuming does not replace the saved guest key
  send_bytes(tx, {2,1,16,1,0,0});  // continuation without a first fragment
  assert(event(rx) == Bytes({4,19,5,1,1,0,1,0}));
  assert(event(rx) == down);
  ended(offer);
  incoming();
  command(0x0c03);
  ended(offer);
  assert(!ready(rx, 25));
  command(0x0c01, {3,0,0,0,2,64,0,32});
  command(0x0c45, {2});
  // Inquiry first. The inquiry scan bit alone does not open the offer.
  inquiry(4);
  br = accept_inquiry();
  command(0x0c1a, {1});
  command(0x0c1a, {4}, 0x12);
  assert(!ready(server, 25));
  command(0x0c1a, {3});
  offer = accept_offer();
  command(0x0c03);
  ended(offer);
  ended(br);
  inquiry(4);
  br = accept_inquiry();
  command(0x0c1a, {2});
  offer = accept_offer();
  close(tx);
  ended(offer);
  ended(br);
  assert(ready(rx) && read(rx, &byte, 1) == 0);
  close(rx);
  tx = open_endpoint(true, O_WRONLY);
  rx = open_endpoint(false, O_RDONLY);
  power_on();
  command(0x0c03);
  assert(!ready(server, 25));  // a reset alone never asks for permission
  command(0x0c01, {0,0,0,0,0,0,0,32});
  command(0x2001, {2,2,0,0,0,0,0,0});
  assert(command(0x200f).back() == 1);
  Bytes create{1,0x43,0x20,42, 1,1,0,0,0,0,0,0,0,3};
  for (int i = 0; i < 2; ++i)
    create.insert(create.end(), {48,0,48,0,8,0,24,0,0,0,72,0,0,0,0,0});
  auto initiate = [&](uint8_t status) {
    send_bytes(tx, create);
    assert(event(rx) == Bytes({4,15,4,status,1,0x43,0x20}));
    if (status) return -1;
    assert(ready(server));
    int fd = accept(server, nullptr, nullptr);
    Bytes p(9);
    assert(fd >= 0 && ready(fd) && read(fd, p.data(), p.size()) == 8);
    assert(p == Bytes({'G',1,2,3,4,5,6,1,0}));
    return fd;
  };
  create[13] = 0;  // missing initiating PHY
  initiate(0x12);
  create[13] = 1;  // two parameter blocks for one PHY
  initiate(0x12);
  create[13] = 3;
  initiate(0x0c);
  command(0x2011, {2,6,5,4,3,2,1}, 0x12);
  command(0x2011, {1,6,5,4,3,2,1});
  command(0x2011, {1,6,5,4,3,2,2}, 7);
  assert(!ready(server, 25));
  int link = initiate(0);
  assert(!ready(rx, 25));  // wait for real connection and service discovery
  initiate(0x0c);
  command(0x200e);
  assert(event(rx)[4] == 2);
  ended(link);
  link = initiate(0);
  send_bytes(link, {'Y',1});
  ended(link);
  assert(!ready(rx, 25) && !ready(server, 25));  // unavailable, no retry
  initiate(0x0c);
  command(0x200e);
  assert(event(rx)[4] == 2);
  command(0x200e, {}, 0x0c);
  link = initiate(0);
  close(link);  // no matching advertised service
  assert(!ready(rx, 25));
  command(0x200e);
  assert(event(rx)[4] == 2);
  link = initiate(0);
  send_bytes(link, {'Y'});
  auto up = event(rx);
  assert(up.size() == 34 && up[1] == 62 && up[3] == 10 && up[4] == 0 && up[5] == 2);
  assert(Bytes(up.begin() + 8, up.begin() + 15) == Bytes({1,6,5,4,3,2,1}));
  command(0x200e, {}, 0x0c);
  command(0x2010);
  send_bytes(tx, {1,0x1d,4,2,1,0});
  assert(event(rx) == Bytes({4,15,4,2,1,0x1d,4}));  // wrong handle
  send_bytes(tx, {1,0x1d,4,2,2,0});
  assert(event(rx) == Bytes({4,15,4,0,1,0x1d,4}));
  assert(event(rx) == Bytes({4,12,8,0,2,0,9,255,255,0,0}));
  send_bytes(tx, {1,0x16,32,2,2,0});
  assert(event(rx) == Bytes({4,15,4,0,1,0x16,32}));
  assert(event(rx) == Bytes({4,62,12,4,0,2,0,0,0,0,0,0,0,0,0}));
  send_bytes(tx, {2,2,0x20,7,0,3,0,6,0,10,3,0});  // no SMP passthrough
  assert(event(rx) == Bytes({4,19,5,1,2,0,1,0}));
  assert(!ready(link, 25));
  send_bytes(tx, {2,2,0x20,7});
  send_bytes(tx, {0,3,0,4,0,10,3,0});
  assert(event(rx) == Bytes({4,19,5,1,2,0,1,0}));
  Bytes payload(6);
  assert(ready(link) && read(link, payload.data(), 6) == 3 && payload == Bytes({10,3,0,0,0,0}));
  send_bytes(link, {11,42,43});
  Bytes acl(12);
  assert(ready(rx) && read(rx, acl.data(), acl.size()) == 12);
  assert(acl == Bytes({2,2,0x20,7,0,3,0,4,0,11,42,43}));
  send_bytes(tx, {1,6,4,3,2,0,0x13});
  assert(event(rx) == Bytes({4,15,4,0,1,6,4}));
  assert(event(rx) == Bytes({4,5,4,0,2,0,0x16}));
  ended(link);
  initiate(0x0c);
  create[4] = 0;  // direct address, no filter entry
  for (int i = 0; i < 7; ++i) create[6 + i] = up[8 + i];
  link = initiate(0);
  send_bytes(link, {'Y'});
  assert(event(rx) == up);
  send_bytes(tx, {2,2,0x20,7,0,4,0,4,0,10,3,0});  // inconsistent L2CAP length
  assert(event(rx) == Bytes({4,19,5,1,2,0,1,0}));
  assert(event(rx) == Bytes({4,5,4,0,2,0,0x13}));
  ended(link);
  link = initiate(0);
  send_bytes(link, {'Y'});
  assert(event(rx) == up);
  send_bytes(link, Bytes(24, 11));  // oversized ATT must not be truncated
  assert(event(rx) == Bytes({4,5,4,0,2,0,0x13}));
  ended(link);
  create[4] = 1;
  command(0x2011, {1,6,5,4,3,2,1});
  link = initiate(0);
  command(0x0c03);
  ended(link);
  assert(!ready(rx, 25));
  close(rx);
  close(tx);
  close(server);
  assert(!unlink(socket_path) && !rmdir(dir));
  puts("bluetoothtest: ok");
}
