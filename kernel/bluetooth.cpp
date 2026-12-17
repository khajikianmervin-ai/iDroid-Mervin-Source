// SPDX-License-Identifier: GPL-3.0-or-later

// Discovery-only controller for bluetoothd's H4 transport. Standard command
// and event layouts: Bluetooth Core, Vol 4, Parts A and E. The virtual
// transport, module identity and vendor command shapes follow the 24B156
// observations by starfire-lzd in tiann/iDroid#1684.
#include "bluetooth.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <utility>

#include "signals.h"

namespace idroid::bluetooth {

bool supported(const char* machine, const char* build, const char* socket) {
  return !strcmp(machine, "iPhone14,7") && !strcmp(build, "24B156") &&
         socket && *socket == '/' && strlen(socket) < sizeof(sockaddr_un::sun_path);
}

namespace {

using Clock = std::chrono::steady_clock;
constexpr auto never = Clock::time_point::max();

struct Controller {
  uint8_t address[6] = {2, 0, 0, 0x7a, 0xd2, 2};  // fwprep registry, HCI byte order
  uint8_t name[248]{}, device_class[3]{}, eir[241]{};
  uint8_t inquiry_mode = 0, pairing = 0, page_scan = 0, le_host = 0;
  uint8_t remaining = 0;
  bool inquiry_complete = true, results[3] = {true, true, false};
  bool scanning = false, meta_events = false, reports = false;
  Clock::time_point inquiry = never;

  // Command Complete contains one status byte followed by at most 251
  // bytes of return parameters. Do not advertise any working connections.
  unsigned command(unsigned opcode, const uint8_t* p, unsigned n, uint8_t* event) {
    event[0] = 4;
    event[1] = 0x0e;
    event[2] = 4;
    event[3] = 1;
    event[4] = opcode;
    event[5] = opcode >> 8;
    auto& status = event[6];
    uint8_t* data = event + 7;
    auto read = [&](const void* bytes, unsigned size) {
      if (n) status = 0x12;
      else {
        memcpy(data, bytes, size);
        event[2] += size;
      }
    };
    auto write = [&](void* dest, unsigned size) {
      if (n != size) status = 0x12;
      else memcpy(dest, p, n);
    };
    auto set = [&](uint8_t& dest, uint8_t max) {
      if (n != 1 || *p > max) status = 0x12;
      else dest = *p;
    };
    auto required = [&](unsigned size) {
      if (n != size) status = 0x12;
      return !status;
    };
    switch (opcode) {
      case 0x0c03:  // Reset retains the controller address.
        if (required(0)) {
          Controller reset;
          memcpy(reset.address, address, sizeof address);
          *this = reset;
        }
        break;
      case 0x1001: {  // Local version
        constexpr uint8_t version[] = {9, 0, 0, 9, 15, 0, 0, 0};
        read(version, sizeof version);
        break;
      }
      case 0x1002:  // Supported Commands (Vol 4 E, 6.27)
        if (required(0)) {
          // 24B156 skips LE setup as well if Inquiry/Cancel are missing.
          data[0] = 0x03;   // Inquiry and Inquiry Cancel
          data[5] = 0xc0;   // Set Event Mask, Reset
          data[7] = 0xc3;   // local name and scan enable
          data[9] = 0x03;   // class of device
          data[10] = 0x60;  // flow control, host buffer size
          data[12] = 0xc0;  // inquiry mode
          data[14] = 0xe8;  // local version/features, buffer size
          data[15] = 0x02;  // local address
          data[17] = 0x63;  // extended inquiry response, simple pairing mode
          data[18] = 0x08;  // default erroneous data reporting
          data[24] = 0x40;  // LE host support
          data[25] = 0x17;  // LE event mask, buffer, local features, random address
          data[26] = 0xcc;  // LE scan parameters/enable, empty filter list
          data[27] = 0x80;  // LE Rand
          data[28] = 0x08;  // LE supported states
          event[2] += 64;
        }
        break;
      case 0x1003: case 0x1004: {  // Local [extended] features
        bool extended = opcode == 0x1004;
        if (!required(extended ? 1 : 0)) break;
        unsigned page = extended ? p[0] : 0;
        if (page > 2) { status = 0x12; break; }
        if (extended) {
          *data++ = page;
          *data++ = 2;
          event[2] += 2;
        }
        if (!page) {
          data[3] = 0x40;  // inquiry with RSSI
          data[4] = 0x40;  // LE
          data[6] = 1;     // extended inquiry
          data[7] = 0x80;  // feature pages
        } else if (page == 1) data[0] = pairing | le_host;
        event[2] += 8;
        break;
      }
      case 0x1005: case 0x2002:  // Buffer size
        if (required(0)) {
          data[0] = 251;
          data[opcode == 0x1005 ? 3 : 2] = 4;
          event[2] += opcode == 0x1005 ? 7 : 3;
        }
        break;
      case 0x1009: read(address, sizeof address); break;
      case 0x0c01:
        if (required(8)) {
          inquiry_complete = p[0] & 1;
          results[0] = p[0] & 2;     // Inquiry Result
          results[1] = p[4] & 2;     // Inquiry Result with RSSI
          results[2] = p[5] & 0x40;  // Extended Inquiry Result
          meta_events = p[7] & 0x20;
        }
        break;
      case 0x2001:
        if (required(8)) reports = p[0] & 2;
        break;
      case 0x0c13: write(name, sizeof name); break;
      case 0x0c14: read(name, sizeof name); break;
      case 0x0c19: read(&page_scan, 1); break;
      case 0x0c1a: set(page_scan, 3); break;
      case 0x0c23: read(device_class, sizeof device_class); break;
      case 0x0c24: write(device_class, sizeof device_class); break;
      case 0x0c31: case 0x0c5b: required(1); break;
      case 0x0c33: required(7); break;
      case 0x0c44: read(&inquiry_mode, 1); break;
      case 0x0c45: set(inquiry_mode, 2); break;
      case 0x0c51: read(eir, sizeof eir); break;
      case 0x0c52: write(eir, sizeof eir); break;
      case 0x0c55: read(&pairing, 1); break;
      case 0x0c56: set(pairing, 1); break;
      case 0x0c6d:
        if (required(2)) {
          if (p[0] > 1 || p[1] > 1) status = 0x12;
          else le_host = (p[0] << 1) | (p[1] << 2);
        }
        break;
      case 0x2003: case 0x201c:
        if (required(0)) {
          if (opcode == 0x201c) data[0] = 0x30;  // passive and active scanning
          event[2] += 8;
        }
        break;
      case 0x2005: required(6); break;
      case 0x200f:
        if (required(0)) ++event[2];
        break;
      case 0x2010: required(0); break;
      case 0x2018:
        if (required(0)) {
          if (getrandom(data, 8, 0) != 8) status = 3;
          event[2] += 8;
        }
        break;
      case 0x200b:  // LE Set Scan Parameters
        if (required(7)) {
          unsigned interval = p[1] | p[2] << 8;
          unsigned window = p[3] | p[4] << 8;
          if (scanning) status = 0x0c;
          else if (*p > 1 || interval > 0x4000 || window < 4 || window > interval || p[5] > 1 || p[6])
            status = 0x12;
        }
        break;
      case 0x200c:
        if (required(2)) {
          if (*p > 1 || p[1] > 1) status = 0x12;
          else scanning = *p;
        }
        break;
      case 0x0401:  // Inquiry is asynchronous: Command Status now, completion later.
        if (!required(5) || !p[3] || p[3] > 0x30) status = 0x12;
        else if (inquiry != never) status = 0x0c;
        else {
          inquiry = Clock::now() + std::chrono::milliseconds(1280 * p[3]);
          remaining = p[4];  // zero means there is no response limit
        }
        event[1] = 0x0f;
        event[3] = status;
        event[4] = 1;
        event[5] = 1;
        event[6] = 4;
        break;
      case 0x0402:
        if (required(0)) {
          if (inquiry == never) status = 0x0c;
          inquiry = never;
        }
        break;
      // Firmware-specific setup. Nothing is sent to the physical controller.
      case 0xfc01: write(address, sizeof address); break;
      case 0xfce2:
        if (n < 4 || n > 251) status = 0x12;
        else { memcpy(data, p, n); event[2] += n; }
        break;
      case 0xfe29:  // 24B156's LE scan enable
        if (required(9)) {
          if (p[0] > 1) status = 0x12;
          else scanning = p[0];
        }
        break;
      case 0xfe37: required(12); break;  // low-power scan parameters
      case 0xfe3b:
        if (required(1)) event[2] += 248;
        break;
      default: status = 1;  // Unknown HCI Command
    }
    return 3u + event[2];
  }

  bool discovering() const { return scanning && meta_events && reports; }
  bool inquiring() const { return inquiry != never && results[inquiry_mode]; }
};

// One connection for the power-on notice, then one per scan. A closing peer
// ends a scan. Android never sends HCI commands.
int connect_panel(char notice = 0) {
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (!socket_path || strlen(socket_path) >= sizeof addr.sun_path) return -1;
  strcpy(addr.sun_path, socket_path);
  int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (fd < 0) return -1;
  ucred peer{};
  socklen_t size = sizeof peer;
  if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) ||
      getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) || peer.uid != getuid() ||
      (notice && send(fd, &notice, 1, MSG_NOSIGNAL) != 1)) {
    close(fd);
    return -1;
  }
  return fd;
}

// One legacy Android ScanRecord can contain both advertising and scan
// response data. Split only at AD structure boundaries. HCI LE Advertising
// Report (Vol 4 E, 7.7.65.2) uses a little-endian address and at most
// 31 octets per report. Drop truncated records, not a prefix of a field.
unsigned advertisement(const uint8_t* record, size_t n, uint8_t* out) {
  if (n < 9 || n > 9 + 62 || record[6] > 1 || record[7] > 1) return 0;
  const int rssi = static_cast<int8_t>(record[8]);
  if (rssi < -127 || (rssi > 20 && rssi != 127)) return 0;
  const uint8_t* p = record + 9;
  const uint8_t* end = record + n;
  unsigned length = 0;
  for (unsigned part = 0; part < 2; ++part) {
    const uint8_t* start = p;
    while (p < end && *p) {
      unsigned field = 1u + *p;
      if (field > 31 || field > static_cast<unsigned>(end - p)) return 0;
      if ((p - start) + field > 31) break;
      p += field;
    }
    unsigned size = p - start;
    // A controller can pad even an empty first PDU to 31 bytes. The
    // peripheral's only identifying fields may be in its scan response.
    if (!part && end - start > 31 && !*p &&
        std::all_of(p, start + 31, [](uint8_t b) { return b == 0; }))
      p = start + 31;
    const bool response = p < end && *p;
    if (!size && !response) break;
    if (part && response) return 0;
    uint8_t* event = out + length;
    event[0] = 4;
    event[1] = 0x3e;
    event[2] = 12 + size;
    event[3] = 2;
    event[4] = 1;
    if (part) event[5] = 4;            // SCAN_RSP
    else if (record[7]) event[5] = 0;  // ADV_IND
    else event[5] = response ? 2 : 3;  // ADV_SCAN_IND or ADV_NONCONN_IND
    event[6] = record[6];
    std::reverse_copy(record, record + 6, event + 7);
    event[13] = size;
    memcpy(event + 14, start, size);
    event[14 + size] = record[8];
    length += 15 + size;
    if (!response) break;
  }
  return length;
}

// Inquiry Result, Inquiry Result with RSSI and Extended Inquiry Result
// (Vol 4 E, 7.7.2, 7.7.33 and 7.7.38). The panel supplies data, never
// packet headers or EIR fields. Only the last mode carries a device name.
unsigned inquiry_result(unsigned mode, const uint8_t* record, size_t n, uint8_t* out) {
  if (n <= 10 || n > 10 + 248 || (record[6] & 3)) return 0;
  int rssi = static_cast<int8_t>(record[9]);
  if (rssi < -127 || rssi > 20) return 0;
  if (std::all_of(record, record + 6, [](uint8_t b) { return b == 0; }) ||
      std::all_of(record, record + 6, [](uint8_t b) { return b == 0xff; }) ||
      std::any_of(record + 10, record + n, [](uint8_t b) { return b < 32 || b == 127; })) return 0;
  out[0] = 4;
  out[1] = mode == 2 ? 0x2f : mode == 1 ? 0x22 : 2;
  out[2] = mode == 2 ? 255 : 15;
  out[3] = 1;
  std::reverse_copy(record, record + 6, out + 4);
  out[10] = 1;  // page scan repetition mode R1
  memcpy(out + (mode ? 12 : 13), record + 6, 3);  // class of device
  if (mode) out[17] = record[9];
  if (mode == 2) {
    const uint8_t* name = record + 10;
    size_t length = n - 10;
    // 240 EIR octets include length and AD type. Cut only between UTF-8 characters.
    if (length > 238) {
      length = 238;
      while (length && (name[length] & 0xc0) == 0x80) --length;
      if (!length) return 0;
    }
    out[18] = 1 + length;
    out[19] = length == n - 10 ? 9 : 8;  // complete or shortened local name
    memcpy(out + 20, name, length);
  }
  return 3u + out[2];
}

// Every event fits in PIPE_BUF, so a write sends the whole event or fails.
// Host threads block SIGPIPE (create_host_thread).
bool send_event(int fd, const uint8_t* p, size_t n) {
  ssize_t k;
  do { k = write(fd, p, n); } while (k < 0 && errno == EINTR);
  return k == static_cast<ssize_t>(n);
}

struct Transport { int commands, events; };

void* serve(void* opaque) {
  auto* transport = static_cast<Transport*>(opaque);
  const auto [commands, events] = *transport;
  delete transport;
  Controller state;
  // On 24B156 Settings off resets and closes the transport. A subsequent
  // power-on opens it afresh. Ordinary scan/filter changes must never bring
  // up Android's permission UI. The panel also ignores this notice at boot.
  int power = connect_panel('P');
  if (power >= 0) close(power);
  int scan = -1, inquiry = -1;
  uint8_t packet[259];
  size_t have = 0;
  while (true) {
    int timeout = -1;
    if (state.inquiry != never) {
      auto now = Clock::now();
      if (now >= state.inquiry) {
        if (inquiry >= 0) close(std::exchange(inquiry, -1));
        constexpr uint8_t complete[] = {4, 1, 1, 0};
        if (state.inquiry_complete && !send_event(events, complete, sizeof complete)) break;
        state.inquiry = never;
      } else timeout = std::chrono::ceil<std::chrono::milliseconds>(state.inquiry - now).count();
    }
    pollfd fds[] = {{commands, POLLIN, 0}, {scan, POLLIN, 0}, {events, 0, 0}, {inquiry, POLLIN, 0}};
    int r = poll(fds, 4, timeout);
    if (r < 0 && errno == EINTR) continue;
    if (r < 0 || fds[2].revents) break;
    if (!fds[0].revents) {
      if (fds[3].revents) {
        uint8_t record[10 + 248], result[258]{};
        ssize_t n = recv(inquiry, record, sizeof record, MSG_TRUNC);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n <= 0) close(std::exchange(inquiry, -1));
        else if (Clock::now() < state.inquiry) {
          unsigned size = inquiry_result(state.inquiry_mode, record, n, result);
          if (size && send_event(events, result, size)) {
            if (state.remaining && !--state.remaining) state.inquiry = Clock::now();
          } else if (size && errno != EAGAIN) break;
        }
      }
      if (fds[1].revents) {
        uint8_t record[9 + 62], reports[2 * (15 + 31)];
        ssize_t n = recv(scan, record, sizeof record, MSG_TRUNC);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n <= 0) {
          close(scan);
          scan = -1;
        } else {
          unsigned size = advertisement(record, n, reports);
          if (size && !send_event(events, reports, size) && errno != EAGAIN) break;
        }
      }
      continue;
    }
    size_t need = have < 4 ? 4 : 4 + packet[3];
    ssize_t n = read(commands, packet + have, need - have);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    have += n;
    if (packet[0] != 1) break;
    if (have < 4 || have < 4u + packet[3]) continue;
    uint8_t event[258]{};
    const unsigned op = packet[1] | (packet[2] << 8);
    bool active = state.discovering();
    bool searching = state.inquiring();
    unsigned size = state.command(op, packet + 4, packet[3], event);
    if (!send_event(events, event, size)) break;
    if (searching != state.inquiring()) {
      if (inquiry >= 0) close(inquiry);
      inquiry = state.inquiring() ? connect_panel('I') : -1;
    }
    if (active != state.discovering()) {
      if (scan >= 0) close(scan);
      scan = state.discovering() ? connect_panel() : -1;
    }
    have = 0;
  }
  if (scan >= 0) close(scan);
  if (inquiry >= 0) close(inquiry);
  close(commands);
  close(events);
  return nullptr;
}

}  // namespace

// On 24B156 bluetoothd opens -in for writing, then -out for nonblocking
// reads. Separate pipes keep their file status flags independent. Closing
// the command side ends the worker and wakes a reader waiting for events.
int open_endpoint(bool commands, int flags) {
  static std::mutex endpoints;
  static int pending = -1;
  std::lock_guard<std::mutex> hold(endpoints);
  if (!commands && pending < 0) { errno = ENXIO; return -1; }
  int fds[2];
  if (pipe2(fds, O_CLOEXEC)) return -1;
  // A stalled reader must not keep a worker alive after the session ends.
  if ((!commands && fcntl(fds[1], F_SETFL, O_NONBLOCK) < 0) ||
      ((flags & O_NONBLOCK) && fcntl(fds[commands ? 1 : 0], F_SETFL, O_NONBLOCK) < 0)) {
    int error = errno;
    close(fds[0]);
    close(fds[1]);
    errno = error;
    return -1;
  }
  if (commands) {
    if (pending >= 0) close(pending);
    pending = fds[0];
    return fds[1];
  }
  auto* transport = new Transport{std::exchange(pending, -1), fds[1]};
  pthread_t t;
  int error = create_host_thread(&t, nullptr, serve, transport);
  if (error) {
    close(transport->commands);
    delete transport;
    close(fds[0]);
    close(fds[1]);
    errno = error;
    return -1;
  }
  pthread_detach(t);
  return fds[0];
}

}  // namespace idroid::bluetooth
