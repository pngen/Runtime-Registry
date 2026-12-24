#include <vector>
#include <runtimeregistry/tcp.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <cstring>

namespace runtimeregistry {

void TcpSocket::startup() {
  WSADATA d;
  WSAStartup(MAKEWORD(2, 2), &d);
}
void TcpSocket::cleanup() { WSACleanup(); }

TcpSocket::TcpSocket(TcpSocket&& other) noexcept : handle_(other.handle_) { other.handle_ = kInvalid; }
TcpSocket& TcpSocket::operator=(TcpSocket&& other) noexcept {
  if (this != &other) { reset(); handle_ = other.handle_; other.handle_ = kInvalid; }
  return *this;
}
TcpSocket::~TcpSocket() { reset(); }
void TcpSocket::reset() noexcept {
  if (handle_ != kInvalid) { closesocket(handle_); handle_ = kInvalid; }
}
TcpSocket TcpSocket::from_raw(int handle) noexcept {
  TcpSocket s; s.handle_ = handle; return s;
}

int TcpSocket::recv(void* buf, std::size_t len) {
  if (handle_ == kInvalid) return -1;
  return ::recv(handle_, reinterpret_cast<char*>(buf), static_cast<int>(len), 0);
}
bool TcpSocket::send(const void* buf, std::size_t len) {
  if (handle_ == kInvalid) return false;
  const char* p = reinterpret_cast<const char*>(buf);
  std::size_t total = 0;
  while (total < len) {
    int n = ::send(handle_, p + total, static_cast<int>(len - total), 0);
    if (n <= 0) return false;
    total += static_cast<std::size_t>(n);
  }
  return true;
}

TcpServer::~TcpServer() { listener_.reset(); }

bool TcpServer::listen(std::uint16_t port) {
  listener_.reset();
  SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == INVALID_SOCKET) return false;
  listener_ = TcpSocket::from_raw(static_cast<int>(s));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  const int on = 1;  // no other process may take the port over
  setsockopt(listener_.raw(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&on), sizeof(on));
  if (::bind(listener_.raw(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) { listener_.reset(); return false; }
  if (::listen(listener_.raw(), SOMAXCONN) != 0) { listener_.reset(); return false; }
  int len = sizeof(addr);
  if (::getsockname(listener_.raw(), reinterpret_cast<sockaddr*>(&addr), &len) != 0) { listener_.reset(); return false; }
  port_ = ntohs(addr.sin_port);  // the system chooses one for port 0
  return true;
}

TcpSocket TcpServer::accept() {
  if (listener_.raw() == -1) return TcpSocket{};
  SOCKET s = INVALID_SOCKET;
  do {  // a client that gave up before it was accepted ends nothing.
    s = ::accept(listener_.raw(), nullptr, nullptr);
  } while (s == INVALID_SOCKET && WSAGetLastError() == WSAECONNRESET);
  if (s == INVALID_SOCKET) return TcpSocket{};
  return TcpSocket::from_raw(static_cast<int>(s));
}

std::optional<Frame> receive_frame(TcpSocket& socket) {
  constexpr std::size_t kHead = 10, kCrc = 4;
  std::vector<std::uint8_t> bytes(kHead);
  const auto fill = [&](std::size_t from) {
    while (from < bytes.size()) {
      const int n = socket.recv(bytes.data() + from, bytes.size() - from);
      if (n <= 0) return false;
      from += static_cast<std::size_t>(n);
    }
    return true;
  };
  if (!fill(0)) return std::nullopt;
  const std::uint32_t len = static_cast<std::uint32_t>(bytes[6]) | (static_cast<std::uint32_t>(bytes[7]) << 8) |
                            (static_cast<std::uint32_t>(bytes[8]) << 16) | (static_cast<std::uint32_t>(bytes[9]) << 24);
  if (len > kMaxPayload) return std::nullopt;
  bytes.resize(kHead + len + kCrc);
  if (!fill(kHead)) return std::nullopt;
  return decode_frame(bytes.data(), bytes.size());
}

bool send_frame(TcpSocket& socket, const Frame& frame) {
  const std::vector<std::uint8_t> bytes = encode_frame(frame);
  return !bytes.empty() && socket.send(bytes.data(), bytes.size());
}

bool tcp_connect(TcpSocket& out, std::uint16_t port, int timeout_ms) {
  SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == INVALID_SOCKET) return false;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  u_long nonblocking = 1, blocking = 0;
  if (::ioctlsocket(s, FIONBIO, &nonblocking) != 0) { closesocket(s); return false; }
  bool connected = ::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
  if (!connected && WSAGetLastError() == WSAEWOULDBLOCK) {
    fd_set done, failed;
    FD_ZERO(&done); FD_SET(s, &done);
    FD_ZERO(&failed); FD_SET(s, &failed);
    const timeval limit{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    connected = ::select(0, nullptr, &done, &failed, timeout_ms < 0 ? nullptr : &limit) > 0 && FD_ISSET(s, &done);
  }
  if (!connected || ::ioctlsocket(s, FIONBIO, &blocking) != 0) { closesocket(s); return false; }
  out = TcpSocket::from_raw(static_cast<int>(s));
  return true;
}

}  // namespace runtimeregistry
