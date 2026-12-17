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
  assert(command(0x1002).size() == 71);
  assert(command(0x0c14).size() == 255);
  assert(command(0xfce2, Bytes(251, 7)).size() == 258);
  command(0xfce2, Bytes(252), 0x12);
  command(0x200d, {}, 1);  // no LE connections
  command(0xfe29, {1}, 0x12);
  command(0xfe29, {2,0,0,0,0,0,0,0,0}, 0x12);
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
  send_bytes(tx, {1,1,4,5,0x33,0x8b,0x9e,1,0});
  assert(event(rx) == Bytes({4,15,4,0,1,1,4}));
  command(0x0402);
  command(0x0402, {}, 0x0c);
  send_bytes(tx, {1,1,4,5,0x33,0x8b,0x9e,1,0});
  assert(event(rx) == Bytes({4,15,4,0,1,1,4}));
  assert(event(rx) == Bytes({4,1,1,0}));
  close(tx);
  assert(ready(rx) && read(rx, &byte, 1) == 0);
  close(rx);
  tx = open_endpoint(true, O_WRONLY);
  rx = open_endpoint(false, O_RDONLY);
  power_on();
  command(0x0c03);
  assert(!ready(server, 25));  // a reset alone never asks for permission
  close(rx);
  close(tx);
  close(server);
  assert(!unlink(socket_path) && !rmdir(dir));
  puts("bluetoothtest: ok");
}
