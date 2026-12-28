/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "src/xenia/kernel/xsocket.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/platform.h"
#include "xenia/base/threading.h"
#include "xenia/kernel/XLiveAPI.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/nexia_transport.h"
#include "xenia/kernel/xam/xam_module.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_threading.h"

// Network thread priority setting
DEFINE_int32(network_priority, 3,
             "Network thread priority setting: 0 - Leave Alone, 1 - Below "
             "Normal, 2 - Above Normal, 3 - High",
             "Live");

DECLARE_bool(nexiahub_transport);
DECLARE_bool(bind_interface);

using namespace std::chrono_literals;

namespace xe {
namespace kernel {

namespace {
// TEMPORARILY DISABLED. Flip either back to true to re-enable; every code path
// below is intact and gated on these two switches only.
//
//  * kEnableVdpIdentityTag - append/strip the 18-byte XUID:Port trailer on VDP
//    game traffic (the "3rd buffer"). Off = packets go out plain, exactly as
//    upstream sends them, and nothing is stripped on receive.
//  * kEnableHubPortRemap   - hub-coordinated bind port (AllocateHostPort) and
//    the PortMap neighbour walk on EADDRINUSE. Off = the guest's requested port
//    is bound as-is and the advertised player port is never moved.
constexpr bool kEnableVdpIdentityTag = false;
constexpr bool kEnableHubPortRemap = false;

// Nexia in-packet identity trailer for VDP game traffic:
//   [8 x 0x00][be64 sender XUID][be16 sender port]
// Appended after the VDP voice data on send (to peers confirmed capable), and
// stripped on receive. The sender tells the peer who it is AND which port to
// reach it on (the peer can't derive the port from the shared public IP). The
// sentinel + XUID range check keeps it distinguishable; untagged packets
// (old/real peers) pass through untouched.
constexpr uint32_t kVdpTagSize = 18;

bool IsPlausibleXuid(uint64_t x) {
  const uint16_t hi = uint16_t(x >> 48);
  return x != 0 && (hi == 0x0009 || (hi & 0xF000) == 0xE000);
}

// Build the tag (local XUID + local reachable port) into out (kVdpTagSize).
void BuildVdpTag(uint64_t xuid, uint16_t port, uint8_t* out) {
  std::memset(out, 0, 8);
  xe::be<uint64_t> be_xuid = xuid;
  std::memcpy(out + 8, &be_xuid, sizeof(be_xuid));
  xe::be<uint16_t> be_port = port;
  std::memcpy(out + 16, &be_port, sizeof(be_port));
}

// Validate the gathered tail. On a valid tag, fills *xuid/*port and returns
// true; otherwise returns false.
bool ParseVdpTag(const uint8_t* tail, uint64_t* xuid, uint16_t* port) {
  for (int i = 0; i < 8; i++) {
    if (tail[i] != 0) {
      return false;
    }
  }
  xe::be<uint64_t> be_xuid;
  std::memcpy(&be_xuid, tail + 8, sizeof(be_xuid));
  if (!IsPlausibleXuid(be_xuid)) {
    return false;
  }
  xe::be<uint16_t> be_port;
  std::memcpy(&be_port, tail + 16, sizeof(be_port));
  *xuid = be_xuid;
  *port = be_port;
  return true;
}

// Copy the last kVdpTagSize logical bytes of a scattered datagram into out16,
// crossing native scatter-buffer boundaries (the tag can straddle two buffers).
// seg_ptr(i)/seg_len(i) describe the native segments in fill order; `total` is
// bytes actually received. No copy of the payload — only the 16-byte tail.
template <typename PtrFn, typename LenFn>
bool GatherVdpTail(PtrFn seg_ptr, LenFn seg_len, uint32_t num_segs,
                   size_t total, uint8_t* out16) {
  if (total < kVdpTagSize) {
    return false;
  }
  const size_t start = total - kVdpTagSize;
  size_t seen = 0, produced = 0;
  for (uint32_t i = 0; i < num_segs && produced < kVdpTagSize; i++) {
    const size_t fill = std::min<size_t>(seg_len(i), total - seen);
    if (seen + fill > start) {
      const size_t from = start > seen ? start - seen : 0;
      const uint8_t* p = seg_ptr(i);
      for (size_t j = from; j < fill && produced < kVdpTagSize; j++) {
        out16[produced++] = p[j];
      }
    }
    seen += fill;
    if (seen >= total) {
      break;
    }
  }
  return produced == kVdpTagSize;
}

// One scatter/gather segment for the async send path, mapped onto the native
// type. sendmsg() with an iovec array gathers exactly like WSASendTo() with a
// WSABUF array - one datagram, identical bytes on the wire - so the on-wire
// format (including the VDP identity trailer) is the same on both platforms.
#if XE_PLATFORM_WIN32
using XeSendSeg = WSABUF;
#else
using XeSendSeg = iovec;
#endif

inline void SetSendSeg(XeSendSeg& seg, void* data, size_t length) {
#if XE_PLATFORM_WIN32
  seg.buf = reinterpret_cast<CHAR*>(data);
  seg.len = static_cast<ULONG>(length);
#else
  seg.iov_base = data;
  seg.iov_len = length;
#endif
}
}  // namespace

// Translate socket options to native
// Note:
// SO_DONTLINGER = ~SO_LINGER
// SO_EXCLUSIVEADDRUSE = ~SO_REUSEADDR
// TODO: Check SO_DONTLINGER and SO_EXCLUSIVEADDRUSE usage on linux
const std::map<uint32_t, uint32_t> supported_socket_options = {
    {0x0004, SO_REUSEADDR}, {0x0020, SO_BROADCAST}, {0x0080, SO_LINGER},
    {0x1001, SO_SNDBUF},    {0x1002, SO_RCVBUF},    {0x1005, SO_SNDTIMEO},
    {0x1006, SO_RCVTIMEO},  {~0x0080, ~SO_LINGER},  {~0x0004, ~SO_REUSEADDR}};

// Translate socket TCP options to native
const std::map<uint32_t, uint32_t> supported_tcp_options = {
    {0x0001, TCP_NODELAY}};

// Translate socket levels to native
const std::map<uint32_t, uint32_t> supported_levels = {{0xFFFF, SOL_SOCKET},
                                                       {0x6, IPPROTO_TCP}};

// Translate ioctl commands to native
const std::map<uint32_t, uint32_t> supported_controls = {
    {0x8004667E, FIONBIO}, {0x4004667F, FIONREAD}};

XSocket::XSocket(KernelState* kernel_state)
    : XObject(kernel_state, kObjectType) {}

XSocket::XSocket(KernelState* kernel_state, uint64_t native_handle)
    : XObject(kernel_state, kObjectType), native_handle_(native_handle) {}

XSocket::~XSocket() {
  if (!socket_closed_) {
    Close();
  }
  // Close() stops it on the normal path; this covers a socket that was already
  // closed by other means. The thread must not outlive the socket it sends on.
  StopSendThread();
  StopEventSelect();
}

X_STATUS XSocket::Initialize(AddressFamily af, Type type, Protocol proto) {
  af_ = af;
  type_ = type;
  proto_ = proto;
  vdp_ = false;

  if (!type) {
    if (proto == X_IPPROTO_UDP || proto == X_IPPROTO_VDP) {
      type_ = X_SOCK_DGRAM;
    } else if (proto == X_IPPROTO_TCP) {
      type_ = X_SOCK_STREAM;
    }
  }

  if (!proto) {
    if (type_ == X_SOCK_DGRAM) {
      proto_ = X_IPPROTO_UDP;
    } else if (type_ == X_SOCK_STREAM) {
      proto_ = X_IPPROTO_TCP;
    }
  } else if (proto == X_IPPROTO_VDP) {
    // VDP is a layer on top of UDP.
    proto_ = X_IPPROTO_UDP;
    vdp_ = true;
  }

  if (!type && !proto) {
    type_ = X_SOCK_STREAM;
    proto_ = X_IPPROTO_TCP;
  }

  native_handle_ = socket(af, type_, proto_);
  if (native_handle_ == X_INVALID_SOCKET) {
    return X_STATUS_UNSUCCESSFUL;
  }

  return X_STATUS_SUCCESS;
}

void XSocket::CleanupCompletedTasks(std::vector<std::future<int>>& tasks) {
  tasks.erase(std::remove_if(tasks.begin(), tasks.end(),
                             [](std::future<int>& f) {
                               return !f.valid() ||
                                      f.wait_for(0ms) ==
                                          std::future_status::ready;
                             }),
              tasks.end());
}

uint64_t XSocket::ResolveTransportDestination(uint32_t handle) const {
  auto* api = kernel_state()->GetXboxLiveAPI();
  if (api && api->IsTitleServerAddress(handle)) {
    return XLiveAPI::TitleServerXuid(handle);
  }

  if (const uint64_t xuid = XLiveAPI::XuidForHandle(handle)) {
    return xuid;
  }

  // Unresolved handle: fall back to the session host. In a hosted game every
  // peer is reached through the host, and a joining client addresses the host
  // before it has learned anyone else.
  return XLiveAPI::session_host_xuid;
}

bool XSocket::GetRelayDestination(uint32_t handle, uint64_t* out_xuid) const {
  if (!IsTransportEligible()) {
    return false;
  }
  const uint64_t xuid = ResolveTransportDestination(handle);
  if (XLiveAPI::IsTitleServerXuid(xuid)) {
    return false;
  }
  *out_xuid = xuid;
  return true;
}

bool XSocket::IsTransportEligible() const {
  if (!cvars::nexiahub_transport) {
    return false;
  }

  // An insecure socket carries raw IP to an address the title worked out for
  // itself. The relay has no XUID to send that to, so it stays on the host
  // stack.
  if (marked_insecure_) {
    return false;
  }

  // Datagram protocols only - a frame carries one datagram, so a byte stream
  // pushed through it would be reframed.
  if (proto_ != X_IPPROTO_UDP && proto_ != X_IPPROTO_VDP) {
    return false;
  }

  if (type_ == X_SOCK_STREAM) {
    return false;
  }

  auto* transport = kernel_state()->GetXboxLiveAPI()->transport();
  return transport && transport->is_ready();
}

void XSocket::ClaimTransportPort() {
  if (!bound_port_ || claimed_transport_port_) {
    return;
  }

  auto* transport = kernel_state()->GetXboxLiveAPI()->transport();
  if (!transport) {
    return;
  }

  claimed_transport_port_ = htons(bound_port_.get());
  transport->ClaimPort(claimed_transport_port_);
}

void XSocket::SetMarkedInsecure(bool value, uint32_t optname) {
  if (optname == SO_GRANTINSECURE) {
    grant_insecure_ = value;
  } else {
    mark_insecure_ = value;
  }

  // Either option alone takes the socket off the relay, so clearing one while
  // the other still stands must not put it back.
  const bool effective = mark_insecure_ || grant_insecure_;
  if (marked_insecure_ == effective) {
    return;
  }

  // Ask BEFORE flipping the flag: this is what says whether the socket had
  // already been set up the relay's way.
  const bool was_relayed = IsTransportEligible();
  marked_insecure_ = effective;

  XELOGD("XSocket: {} {} on port {} (was relayed: {})",
         optname == SO_GRANTINSECURE ? "SO_GRANTINSECURE" : "SO_MARKINSECURE",
         value ? "set" : "cleared", uint32_t(bound_port_.get()), was_relayed);

  if (!effective || !was_relayed) {
    return;
  }

  // THE RELAY NEVER BOUND THE HOST HANDLE. Bind() short-circuits for an
  // eligible socket - it records the port, claims a relay port and returns
  // without touching the host socket. A title that marks the socket insecure
  // after binding would then be left with a handle that is not bound to
  // anything and receives nothing at all. Hand the relay port back and do the
  // bind for real; IsTransportEligible() is false now, so Bind takes the
  // normal path, UPnP and interface forcing included.
  ReleaseTransportPort();

  if (bound_) {
    const xe::be<uint16_t> port = bound_port_;
    bound_ = false;
    XSOCKADDR_IN sa = {};
    sa.address_family = 2;  // AF_INET
    sa.address_port = port;
    sa.address_ip.s_addr = 0;
    Bind(&sa, sizeof(sa));
  }
}

void XSocket::ReleaseTransportPort() {
  if (!claimed_transport_port_) {
    return;
  }

  auto* transport = kernel_state()->GetXboxLiveAPI()->transport();
  if (transport) {
    transport->ReleasePort(claimed_transport_port_);
  }

  claimed_transport_port_ = 0;
}

int XSocket::Close() {
  // Hand the port back before anything else, so nothing queues for a socket
  // that is on its way out.
  ReleaseTransportPort();

  // Drain and stop this socket's send worker before the handle goes away -
  // otherwise it would keep sending on a closed socket.
  StopSendThread();

  // Same for the event-select watcher: it polls this descriptor.
  StopEventSelect();

  // Latch the drop before the handle is destroyed, not after. socket_closed_
  // is only set at the end of this function, which would leave a window where
  // a send could still start a fresh worker on an already-closed handle.
  send_socket_dead_.store(true, std::memory_order_release);

  // Anything queued after the drain (or racing it) is never going out.
  AbortQueuedSends();

  std::unique_lock lock(receive_mutex_);
  if (active_overlapped_ &&
      !(active_overlapped_->offset_high & WSAInfo::complete)) {
    active_overlapped_->offset_high |= WSAInfo::closed;
  }
  lock.unlock();

  std::unique_lock socket_lock(receive_socket_mutex_);

  int ret = X_ERROR_SUCCESS;

#if XE_PLATFORM_WIN32
  ret = closesocket(static_cast<SOCKET>(native_handle_));
#else
  ret = close(static_cast<int>(native_handle_));
#endif
  socket_lock.unlock();

  if (ret == X_ERROR_SUCCESS) {
    socket_closed_ = true;
  } else {
    XELOGE("Socket close failed: {}", GetLastWSAErrorStatic());
  }

  return ret;
}

X_STATUS XSocket::GetOption(uint32_t level, uint32_t optname, void* optval_ptr,
                            uint32_t* optlen) {
  int ret =
      getsockopt(native_handle_, level, optname, static_cast<char*>(optval_ptr),
                 reinterpret_cast<socklen_t*>(optlen));
  if (ret < 0) {
    // TODO: WSAGetLastError()
    return X_STATUS_UNSUCCESSFUL;
  }

  // Because values provided in optval_ptr are in LE we must to somehow save
  // them in BE.
  switch (*optlen) {
    case 1:
      xe::copy_and_swap<uint8_t>((uint8_t*)optval_ptr, (uint8_t*)optval_ptr, 1);
      break;
    case 4:
      xe::copy_and_swap<uint32_t>((uint32_t*)optval_ptr, (uint32_t*)optval_ptr,
                                  1);
      break;
    case 8:
      xe::copy_and_swap<uint64_t>((uint64_t*)optval_ptr, (uint64_t*)optval_ptr,
                                  1);
      break;
    default:
      XELOGE("XSocket::GetOption - Unhandled optlen: {}", *optlen);
      break;
  }

  return X_STATUS_SUCCESS;
}

int XSocket::SetOption(uint32_t level, uint32_t optname, void* optval_ptr,
                       uint32_t optlen) {
  if (level == 0xFFFF && (optname == SO_MARKINSECURE || optname == SO_PRIVATE ||
                          optname == SO_GRANTINSECURE)) {
    // Disable socket encryption. These have no host equivalent, so they are
    // answered here rather than passed to setsockopt.
    // MARKINSECURE is the outbound half, GRANTINSECURE the inbound one. Either
    // says this socket carries raw IP rather than XNet-addressed traffic, and
    // the relay cannot carry that, so both take it off the relay.
    if (optname == SO_MARKINSECURE || optname == SO_GRANTINSECURE) {
      // The value is a BOOL and a title may pass FALSE to un-mark, so test it
      // rather than the call. A nonzero test over the whole word needs no
      // byte-swap.
      const bool enable = optlen >= sizeof(uint32_t) && optval_ptr &&
                          *reinterpret_cast<const uint32_t*>(optval_ptr) != 0;
      SetMarkedInsecure(enable, optname);
    }
    return X_ERROR_SUCCESS;
  }

  int native_level = level;

  assert_false(!supported_levels.contains(level));

  if (supported_levels.contains(level)) {
    native_level = supported_levels.at(level);
  }

  int native_optname = optname;

  if (level == 0xFFFF) {
    assert_false(!supported_socket_options.contains(optname));

    if (supported_socket_options.contains(optname)) {
      native_optname = supported_socket_options.at(optname);
    }
  }

  if (level == IPPROTO_TCP) {
    assert_false(!supported_tcp_options.contains(optname));

    if (supported_tcp_options.contains(optname)) {
      native_optname = supported_tcp_options.at(optname);
    }
  }

  void* proper_ptr =
      GetOptValueWithProperEndianness(optval_ptr, optname, optlen);

  int ret = setsockopt(native_handle_, native_level, native_optname,
                       static_cast<const char*>(proper_ptr), optlen);

  // Cheezy way to check if we created some additional allocation.
  if (optval_ptr != proper_ptr) {
    free(proper_ptr);
  }

  if (ret < 0) {
    // TODO: WSAGetLastError()
    XELOGE("XSocket::SetOption: failed with error {:08X}", GetLastWSAError());
    return X_SOCKET_ERROR;
  }

  if (level == 0xFFFF && optname == 0x0020) {
    broadcast_socket_ = true;
  }

  return X_ERROR_SUCCESS;
}

X_STATUS XSocket::IOControl(uint32_t cmd, uint32_t* arg_ptr) {
#ifdef XE_PLATFORM_WIN32
  const u_long initial_param = xe::load_and_swap<uint32_t>(arg_ptr);
  u_long param = initial_param;

  int ret = ioctlsocket(native_handle_, cmd, &param);

  // Parameter was written to therefore byte swap output
  if (initial_param != param) {
    xe::store_and_swap(arg_ptr, static_cast<uint32_t>(param));
  }

  if (ret < 0) {
    // TODO: Get last error
    return X_STATUS_UNSUCCESSFUL;
  }
  return X_STATUS_SUCCESS;
#else
  int native_cmd = cmd;

  assert_false(!supported_controls.contains(cmd));

  if (supported_controls.contains(cmd)) {
    native_cmd = supported_controls.at(cmd);
  }

  int ret = ioctl(native_handle_, native_cmd, arg_ptr);

  if (ret < 0) {
    return X_STATUS_UNSUCCESSFUL;
  }

  return X_STATUS_SUCCESS;
#endif
}

X_STATUS XSocket::Connect(const XSOCKADDR_IN* name, int name_len) {
  XSOCKADDR_IN sa_in = *name;

  // A relayed socket has no host connection to make - the peer is reached by
  // XUID. Record it, since Send() has no destination argument and getpeername()
  // on a never-connected socket fails.
  if (IsTransportEligible()) {
    connected_peer_ip_ = name->address_ip.s_addr;
    connected_peer_port_ = htons(name->address_port);

    // Implicit bind, but to OUR port - not the peer's. The old assignment below
    // stamps the destination port as our source, which would tell peers to
    // answer on a port we are not listening on.
    if (!bound_port_) {
      bound_port_ = GetImplicitlyBoundPort();
      bound_ = true;
      ClaimTransportPort();
    }

    return X_STATUS_SUCCESS;
  }

  const auto upnp = kernel_state()->emulator()->GetUPnP();

  if (upnp) {
    sa_in.address_port = upnp->GetMappedConnectPort(name->address_port);
  }

  sockaddr addr = sa_in.to_host();

  int ret = connect(native_handle_, &addr, name_len);

  // Implicit Bind
  bound_port_ = sa_in.address_port;
  bound_ = true;

  if (ret < 0) {
    return X_STATUS_UNSUCCESSFUL;
  }

  return X_STATUS_SUCCESS;
}

X_STATUS XSocket::Bind(const XSOCKADDR_IN* name, int name_len) {
  XSOCKADDR_IN sa_in = *name;

  // Relayed sockets do not bind locally: every packet enters and leaves through
  // the transport's own socket, so there is nothing to reserve, and binding
  // anyway makes a second instance on this machine fail with WSAEADDRINUSE.
  // The guest's requested port is kept as bound_port_ - that is the port peers
  // know from the XNADDR.
  if (IsTransportEligible()) {
    bound_port_ = name->address_port;
    bound_ = true;
    ClaimTransportPort();

    auto* api = kernel_state()->GetXboxLiveAPI();
    if (vdp_ && bound_port_ && api &&
        api->GetLocalPlayerPort() != bound_port_) {
      api->SetPlayerPort(bound_port_.get());
    }

    return X_STATUS_SUCCESS;
  }

  const auto upnp = kernel_state()->emulator()->GetUPnP();

  if (upnp) {
    sa_in.address_port = upnp->GetMappedBindPort(name->address_port);
  }

  // Hub-coordinated allocation for netplay (VDP) host sockets: reserve a free
  // (public-IP, port) with the hub BEFORE binding, so two hosts behind one
  // public IP get distinct ports (neither the local bind nor UPnP can
  // coordinate across separate machines). Bind that port, map the game's
  // requested port onto it, and advertise it.
  auto* xlive_api = kernel_state()->GetXboxLiveAPI();
  if (kEnableHubPortRemap && vdp_ && xlive_api &&
      xlive_api->IsConnectedToServer()) {
    const uint16_t guest_port = name->address_port;
    const uint16_t hub_port = xlive_api->AllocateHostPort();
    sa_in.address_port = hub_port;
    if (upnp) {
      upnp->AddMappedBindPort(guest_port, hub_port);
    }
    if (guest_port == xlive_api->GetLocalPlayerPort()) {
      xlive_api->SetPlayerPort(hub_port);
    }
  }

  sockaddr addr = sa_in.to_host();

  // Force socket to bind to the IP of the selected interface
  const bool force_interface = cvars::bind_interface;
  in_addr forced_interface_addr = {};

  if (force_interface) {
    sockaddr_in* addr_in = reinterpret_cast<sockaddr_in*>(&addr);

    const auto network_adapter =
        kernel_state()->emulator()->GetNetworkAdapterManager();

    forced_interface_addr =
        network_adapter->GetSelectedAdapterLocalIP().sin_addr;

    // Title wants to bind to and interface but is it our bound interface?
    if (name->address_ip.s_addr) {
      assert_true(name->address_ip.s_addr == forced_interface_addr.s_addr);
    }

    addr_in->sin_addr = forced_interface_addr;
  } else {
    // Check if title tried to bind an interface
    assert_zero(name->address_ip.s_addr);
  }

  int ret = bind(native_handle_, &addr, name_len);

  // PortMap: the port is already taken by a sibling instance on this host (two
  // consoles, one PC). Walk to a free neighbor port, bind it, remap UPnP to it,
  // and — if this is the primary online (player) socket — advertise the
  // neighbor so remote peers reach us there. The guest transparently gets a
  // working port instead of a bind failure.
  if (kEnableHubPortRemap && ret < 0 && upnp &&
      GetLastWSAError() == (uint32_t)X_WSAError::X_WSAEADDRINUSE) {
    const uint16_t base = sa_in.address_port;        // port we tried to bind
    const uint16_t guest_port = name->address_port;  // guest's requested port
    for (uint16_t off = 1; off <= 32 && ret < 0; off++) {
      const uint16_t cand = base + off;
      sa_in.address_port = cand;
      addr = sa_in.to_host();
      if (force_interface) {
        reinterpret_cast<sockaddr_in*>(&addr)->sin_addr = forced_interface_addr;
      }
      ret = bind(native_handle_, &addr, name_len);
      if (ret >= 0) {
        upnp->AddMappedBindPort(guest_port, cand);
        upnp->TrackPort(cand, GetProtocolUPnPString());
        if (xlive_api && guest_port == xlive_api->GetLocalPlayerPort()) {
          xlive_api->SetPlayerPort(cand);
        }
        XELOGI("PortMap: bind port {} in use; bound neighbor {}", base, cand);
      }
    }
  }

  if (ret < 0) {
    return X_STATUS_UNSUCCESSFUL;
  }

  bound_port_ = sa_in.address_port;

  if (!bound_port_) {
    bound_port_ = GetImplicitlyBoundPort();
  }

  // Advertise the port we actually bound. The player port used to be a
  // hardcoded 36000, so peers were told to reach us on a port nothing was
  // listening on. ports.json only maps guest->external and never says which
  // socket is the player one, so the VDP bind is the authoritative source.
  if (vdp_ && bound_port_ && xlive_api &&
      xlive_api->GetLocalPlayerPort() != bound_port_) {
    XELOGD("Player port: advertising bound VDP port {} (was {})",
           bound_port_.get(), xlive_api->GetLocalPlayerPort());
    xlive_api->SetPlayerPort(bound_port_);
  }

  bound_ = true;

  return X_STATUS_SUCCESS;
}

uint16_t XSocket::GetImplicitlyBoundPort() const {
  // Relayed sockets are never bound on the host, so getsockname would fail or
  // return an unrelated ephemeral port. Use the port we advertise.
  if (IsTransportEligible()) {
    auto* api = kernel_state()->GetXboxLiveAPI();
    return api ? api->GetLocalPlayerPort() : 0;
  }

  sockaddr_storage storage = {};
  socklen_t addr_len = sizeof(storage);

  if (getsockname(native_handle_, reinterpret_cast<sockaddr*>(&storage),
                  &addr_len) == 0) {
    if (storage.ss_family == AF_INET) {
      const sockaddr_in* sockaddr = reinterpret_cast<sockaddr_in*>(&storage);
      return xe::byte_swap(sockaddr->sin_port);
    }
  }

  assert_always();
  return 0;
}

X_STATUS XSocket::Listen(int backlog) {
  int ret = listen(native_handle_, backlog);
  if (ret < 0) {
    return X_STATUS_UNSUCCESSFUL;
  }

  return X_STATUS_SUCCESS;
}

object_ref<XSocket> XSocket::Accept(XSOCKADDR_IN* name, int* name_len) {
  sockaddr sa = {};
  socklen_t addrlen = 0;
  const bool is_name_and_name_len_available = name && name_len;

  if (is_name_and_name_len_available) {
    addrlen = xe::byte_swap(*name_len);
  }

  const uint64_t socket_handle = accept(native_handle_, name ? &sa : nullptr,
                                        name_len ? &addrlen : nullptr);
  if (socket_handle == X_INVALID_SOCKET) {
    return nullptr;
  }

  if (is_name_and_name_len_available) {
    name->to_guest(&sa);
    *name_len = xe::byte_swap(addrlen);
  }

  // Create a kernel object to represent the new socket, and copy parameters
  // over.
  auto socket = object_ref<XSocket>(new XSocket(kernel_state_, socket_handle));
  socket->af_ = af_;
  socket->type_ = type_;
  socket->proto_ = proto_;
  socket->vdp_ = vdp_;

  // Implicit Bind
  socket->bound_port_ = bound_port_ = GetImplicitlyBoundPort();
  socket->bound_ = true;

  return socket;
}

int XSocket::Shutdown(int how) { return shutdown(native_handle_, how); }

int XSocket::Recv(uint8_t* buf, uint32_t buf_len, uint32_t flags) {
  // Counterpart to the relayed Send: while relaying, this socket receives
  // nothing - everything arrives on the transport's socket instead.
  if (IsTransportEligible() && buf && buf_len) {
    auto* transport = kernel_state()->GetXboxLiveAPI()->transport();
    ClaimTransportPort();

    NexiaTransport::Datagram relayed;
    if (!transport->PopDatagram(TransportPort(), &relayed)) {
      SetLastWSAError(X_WSAError::X_WSAEWOULDBLOCK);
      return -1;
    }

    XLiveAPI::RegisterXuidHandle(relayed.xuid);
    const size_t copied =
        std::min(static_cast<size_t>(buf_len), relayed.payload_size());
    std::memcpy(buf, relayed.payload(), copied);
    transport->ReturnBuffer(std::move(relayed.data));
    return static_cast<int>(copied);
  }

  return recv(native_handle_, reinterpret_cast<char*>(buf), buf_len, flags);
}

int XSocket::RecvFrom(uint8_t* buf, uint32_t buf_len, uint32_t flags,
                      XSOCKADDR_IN* from, socklen_t* from_len) {
  sockaddr sa = {};

  if (from) {
    sa = from->to_host();
  }

  // Mirror of the send side: relayed traffic arrives on the transport's own
  // socket, so this one carries nothing while relaying.
  if (IsTransportEligible() && buf && buf_len) {
    auto* transport = kernel_state()->GetXboxLiveAPI()->transport();
    ClaimTransportPort();

    NexiaTransport::Datagram relayed;
    if (!transport->PopDatagram(TransportPort(), &relayed)) {
      SetLastWSAError(X_WSAError::X_WSAEWOULDBLOCK);
      return -1;
    }

    const size_t copied =
        std::min(static_cast<size_t>(buf_len), relayed.payload_size());
    std::memcpy(buf, relayed.payload(), copied);
    XLiveAPI::RegisterXuidHandle(relayed.xuid);

    if (from) {
      // The wire carries no address, only the sender's XUID - so hand the guest
      // the same synthetic address that peer advertises. Both sides derive it
      // from the XUID, so it matches what the title already has cached.
      auto* sin = reinterpret_cast<sockaddr_in*>(&sa);
      sin->sin_family = AF_INET;
      sin->sin_addr.s_addr = XLiveAPI::SyntheticOnlineIP(relayed.xuid);
      sin->sin_port = relayed.port_be;
      from->to_guest(&sa);
    }

    transport->ReturnBuffer(std::move(relayed.data));
    return static_cast<int>(copied);
  }

  int ret = recvfrom(native_handle_, reinterpret_cast<char*>(buf), buf_len,
                     flags, from ? &sa : nullptr, from_len);

  // 555307EE expects port even with TCP, include IP anyway.
  // Verified on console.
  if (proto_ == X_IPPROTO_TCP) {
    socklen_t peer_addr_len = sizeof(sockaddr);
    getpeername(native_handle_, &sa, &peer_addr_len);
  }

  if (from) {
    from->to_guest(&sa);
  }

  // Strip a Nexia VDP identity tag if present (single flat buffer). Untagged
  // packets fall through unchanged.
  if (kEnableVdpIdentityTag && vdp_ && ret >= (int)kVdpTagSize) {
    uint64_t xuid;
    uint16_t tag_port;
    if (ParseVdpTag(buf + ret - kVdpTagSize, &xuid, &tag_port)) {
      auto* sin = reinterpret_cast<sockaddr_in*>(&sa);
      XLiveAPI::CachePacketXuid(uint32_t(sin->sin_addr.s_addr), tag_port, xuid);
      ret -= (int)kVdpTagSize;  // guest never sees the trailer
      // Present the sender at its ADVERTISED port so the guest matches it to
      // the peer's XNADDR (the raw UDP source port differs under port mapping).
      if (from) {
        from->address_port = tag_port;
      }
    }
  }

  return ret;
}

int XSocket::WSASendTo(XWSABUF* buffers, uint32_t num_buffers,
                       xe::be<uint32_t>* num_bytes_sent_ptr, uint32_t flags,
                       XSOCKADDR_IN* to_ptr, uint32_t to_len,
                       XWSAOVERLAPPED* overlapped_ptr,
                       uint32_t completion_routine,
                       uint32_t overlapped_guest_ptr) {
  if (!buffers || !num_buffers || !num_bytes_sent_ptr ||
      (to_ptr && (to_len < sizeof(XSOCKADDR_IN) ||
                  to_ptr->address_family != X_AF_INET))) {
    SetLastWSAError(X_WSAError::X_WSA_INVALID_PARAMETER);
    return -1;
  }
  WSASendToData send_async_data = {};
  send_async_data.buffers = buffers;
  send_async_data.num_buffers = num_buffers;
  send_async_data.flags = flags;
  send_async_data.to = to_ptr;
  send_async_data.to_len = to_len;
  send_async_data.heap_allocated = false;
  // Use a temporary overlapped for the synchronous probe to avoid
  // races with async workers writing to the real overlapped.
  XWSAOVERLAPPED probe_overlapped = {};
  if (overlapped_ptr) {
    overlapped_ptr->offset_high |= WSAInfo::sendto_flag;
  }
  send_async_data.overlapped = &probe_overlapped;
  int ret = PushWSASendTo(false, send_async_data);
  if (ret < 0) {
    auto wsa_error = probe_overlapped.internal_high.get();
    SetLastWSAError((X_WSAError)wsa_error);
    if (overlapped_ptr && wsa_error == (uint32_t)X_WSAError::X_WSAEWOULDBLOCK) {
      // Hand it to this socket's own send worker. Nothing is dropped and the
      // worker drains the queue in order, so packets leave in the order the
      // guest issued them - previously each send became its own task, which
      // left ordering undefined between peers sharing the socket.
      send_async_data.overlapped = overlapped_ptr;
      send_async_data.buffers = new XWSABUF[num_buffers];
      std::memcpy(send_async_data.buffers, buffers,
                  num_buffers * sizeof(XWSABUF));
      if (to_ptr) {
        auto* to_copy = new XSOCKADDR_IN;
        std::memcpy(to_copy, to_ptr, sizeof(XSOCKADDR_IN));
        send_async_data.to = to_copy;
      }
      send_async_data.heap_allocated = true;
      send_async_data.completion_routine = completion_routine;
      send_async_data.overlapped_guest_ptr = overlapped_guest_ptr;
      if (completion_routine) {
        send_async_data.calling_thread =
            retain_object(XThread::GetCurrentThread());
      }
      overlapped_ptr->offset_high &= ~WSAInfo::complete;
      overlapped_ptr->offset_high |= WSAInfo::sendto_flag;
      if (overlapped_ptr->event_handle) {
        xboxkrnl::xeNtClearEvent(overlapped_ptr->event_handle);
      }

      EnqueueSend(send_async_data);

      SetLastWSAError(X_WSAError::X_WSA_IO_PENDING);
      if (num_bytes_sent_ptr) {
        *num_bytes_sent_ptr = 0;
      }
      return 0;
    }
  } else {
    // Synchronous success — copy probe results to real overlapped.
    if (overlapped_ptr) {
      overlapped_ptr->internal = probe_overlapped.internal;
      overlapped_ptr->internal_high = probe_overlapped.internal_high;
      overlapped_ptr->offset = probe_overlapped.offset;
      overlapped_ptr->offset_high |= WSAInfo::complete;
      if (overlapped_ptr->event_handle) {
        xboxkrnl::xeNtSetEvent(overlapped_ptr->event_handle, nullptr);
      }
    }
    if (num_bytes_sent_ptr) {
      *num_bytes_sent_ptr = probe_overlapped.internal;
    }
  }
  return ret;
}

void XSocket::EnqueueSend(const WSASendToData& send_async_data) {
  {
    std::lock_guard lock(send_mutex_);

    // Nothing more goes on a socket that is stopping, already closed, or has
    // been dropped underneath us - and the worker may already have retired,
    // in which case a queued request would never be picked up at all.
    if (send_thread_stopping_ || socket_closed_ ||
        send_socket_dead_.load(std::memory_order_acquire)) {
      // Fall through to the abort below, outside the lock.
    } else {
      if (!send_thread_started_) {
        send_thread_started_ = true;
        send_thread_ = std::thread(&XSocket::SendThreadMain, this);
      }

      send_queue_.push_back(send_async_data);
      send_cv_.notify_one();
      return;
    }
  }

  // Retire the request rather than dropping it silently: the caller has
  // already been told X_WSA_IO_PENDING, so something has to complete it.
  WSASendToData aborted = send_async_data;
  CompleteSendAborted(aborted);
}

void XSocket::SendThreadMain() {
  xe::threading::set_name(
      fmt::format("XSocket Send {:X}", uint32_t(native_handle_)));

  while (true) {
    WSASendToData data;
    {
      std::unique_lock lock(send_mutex_);
      send_cv_.wait(lock, [this]() {
        return send_thread_stopping_ || !send_queue_.empty();
      });

      if (send_queue_.empty()) {
        // Stopping and drained.
        return;
      }

      data = send_queue_.front();
      send_queue_.pop_front();
    }

    // Blocking send, one at a time, in queue order.
    PushWSASendTo(true, data);

    // The socket went away underneath that send. Retire rather than keep
    // draining onto a dead handle: every remaining request would fail the
    // same way, and each failure costs a full poll timeout.
    if (send_socket_dead_.load(std::memory_order_acquire)) {
      {
        std::lock_guard lock(send_mutex_);
        send_thread_stopping_ = true;
      }
      XELOGW("XSocket send worker retiring - socket dropped");
      AbortQueuedSends();
      return;
    }
  }
}

void XSocket::AbortQueuedSends() {
  std::deque<WSASendToData> abandoned;
  {
    std::lock_guard lock(send_mutex_);
    abandoned.swap(send_queue_);
  }

  // Completed outside the lock: retiring a request signals a guest event and
  // can enqueue an APC, and neither should run with the send lock held.
  for (auto& data : abandoned) {
    CompleteSendAborted(data);
  }
}

void XSocket::CompleteSendAborted(WSASendToData& send_async_data) {
  if (send_async_data.heap_allocated) {
    delete[] send_async_data.buffers;
    delete send_async_data.to;
  }

  if (!send_async_data.overlapped) {
    return;
  }

  send_async_data.overlapped->internal = 0;
  send_async_data.overlapped->internal_high =
      (uint32_t)X_WSAError::X_WSA_OPERATION_ABORTED;

  // Same publish order as the normal completion path: every field write must
  // be visible before the complete flag is (paired with the acquire fence in
  // WSAGetOverlappedResult).
  std::atomic_thread_fence(std::memory_order_release);
  send_async_data.overlapped->offset_high |= WSAInfo::complete;

  if (send_async_data.overlapped->event_handle) {
    auto ev = kernel_state()->object_table()->LookupObject<XEvent>(
        send_async_data.overlapped->event_handle);
    if (ev) {
      xboxkrnl::xeNtSetEvent(send_async_data.overlapped->event_handle, nullptr);
    }
  }

  if (send_async_data.completion_routine && send_async_data.calling_thread) {
    send_async_data.calling_thread->EnqueueApc(
        send_async_data.completion_routine,
        send_async_data.overlapped->internal_high, 0,
        send_async_data.overlapped_guest_ptr);
  }

  send_cv_.notify_all();
}

void XSocket::StopSendThread() {
  {
    std::lock_guard lock(send_mutex_);
    if (!send_thread_started_) {
      return;
    }
    send_thread_stopping_ = true;
  }
  send_cv_.notify_all();

  if (send_thread_.joinable()) {
    send_thread_.join();
  }
}

int XSocket::PushWSASendTo(bool wait, WSASendToData send_async_data) {
  // Set thread priority for async operations based on config
  if (cvars::network_priority > 0) {
#ifdef XE_PLATFORM_WIN32
    if (wait) {
      switch (cvars::network_priority) {
        case 1:  // Below Normal
          SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
          break;
        case 2:  // Above Normal
          SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
          break;
        case 3:  // High
          SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
          break;
      }
    }
#elif defined(XE_PLATFORM_LINUX)
    if (wait) {
      struct sched_param param;
      param.sched_priority = 0;
      switch (cvars::network_priority) {
        case 1:  // Below Normal
          if (sched_setscheduler(0, SCHED_OTHER, &param) == -1) {
            nice(10);  // Adjust nice value to make thread less important
          }
          break;
        case 2:  // Above Normal
          if (sched_setscheduler(0, SCHED_OTHER, &param) == -1) {
            nice(-5);  // Adjust nice value to make thread more important
          }
          break;
        case 3:  // High
          if (sched_setscheduler(0, SCHED_FIFO, &param) == -1) {
            nice(-10);  // Adjust nice value to make thread very important
          }
          break;
      }
    }
#endif
  }

  send_async_data.overlapped->internal_high = 0;
#if XE_PLATFORM_WIN32
  WSAPOLLFD fds = {};
#else
  pollfd fds = {};
#endif
  fds.fd = native_handle_;
  fds.events = POLLOUT;
  uint32_t bytes_sent = 0;
  uint32_t flags = send_async_data.flags;
  XeSendSeg* buffers = nullptr;
  sockaddr addr = {};
  if (send_async_data.to) {
    addr = send_async_data.to->to_host();
  }
  int ret;
  // Identity-tag decision up front, before any `goto threadexit`, so its
  // initialization is never skipped. `tag` is filled just before the send.
  const bool do_tag = kEnableVdpIdentityTag && vdp_ && send_async_data.to &&
                      XLiveAPI::local_online_xuid &&
                      XLiveAPI::PeerSupportsTag(
                          uint32_t(send_async_data.to->address_ip.s_addr));
  uint8_t tag[kVdpTagSize];

  // Relay-only by design: with the transport enabled every peer is reached
  // through the allocation, so there is no direct path to race and no
  // fallback timer. The relay owns its own socket, so the datagram is
  // assembled here and handed over whole rather than sent from this one.
  auto* turn = kernel_state()->GetXboxLiveAPI()->transport();
  const bool relay = IsTransportEligible() && send_async_data.to;

  const uint32_t send_count = send_async_data.num_buffers + (do_tag ? 1 : 0);
  const uint32_t payload_base = 0;
  do {
#if XE_PLATFORM_WIN32
    ret = WSAPoll(&fds, 1, wait ? 1000 : 0);
#else
    ret = poll(&fds, 1, wait ? 1000 : 0);
#endif
    if (send_async_data.overlapped->offset_high & WSAInfo::closed) {
      send_async_data.overlapped->internal_high =
          (uint32_t)X_WSAError::X_WSA_OPERATION_ABORTED;
      send_socket_dead_.store(true, std::memory_order_release);
      ret = -1;
      goto threadexit;
    }
  } while (ret == 0 && wait);
  if (ret < 0) {
    // Normalize through the shared host->Xbox mapping so the classification
    // below is identical on Windows and POSIX.
    const uint32_t poll_err = GetLastWSAErrorStatic();
    if (poll_err == (uint32_t)X_WSAError::X_WSAENOTSOCK ||
        poll_err == (uint32_t)X_WSAError::X_WSAEINVAL) {
      // Socket closed while we were polling — abort cleanly.
      send_async_data.overlapped->internal_high =
          (uint32_t)X_WSAError::X_WSA_OPERATION_ABORTED;
      send_socket_dead_.store(true, std::memory_order_release);
    } else {
      XELOGE("XSocket send thread failed polling with error {}", poll_err);
      send_async_data.overlapped->internal_high =
          (uint32_t)X_WSAError::X_WSAENETDOWN;
    }
    ret = -1;
    goto threadexit;
  } else if (ret == 0) {
    send_async_data.overlapped->internal_high =
        (uint32_t)X_WSAError::X_WSAEWOULDBLOCK;
    ret = -1;
    goto threadexit;
  }
  // Append the identity tag as one extra scatter segment (no payload copy) for
  // VDP peers confirmed capable (do_tag decided above the poll loop).
  buffers = new XeSendSeg[send_count];
  for (uint32_t i = 0; i < send_async_data.num_buffers; i++) {
    SetSendSeg(buffers[payload_base + i],
               kernel_state()->memory()->TranslateVirtual(
                   send_async_data.buffers[i].buf_ptr),
               send_async_data.buffers[i].len);
  }
  if (do_tag) {
    BuildVdpTag(XLiveAPI::local_online_xuid,
                kernel_state()->GetXboxLiveAPI()->GetPlayerPort(), tag);
    SetSendSeg(buffers[payload_base + send_async_data.num_buffers], tag,
               kVdpTagSize);
  }

  // Relayed: flatten the scatter segments and hand the datagram to the relay,
  // which frames it as ChannelData and sends from its own socket.
  if (relay) {
    ClaimTransportPort();
    // Sized once and filled, rather than grown segment by segment. This is the
    // path the title actually sends on - voice rides in the same datagram as
    // game data - so a reallocating vector here means the allocator is hit
    // several times for every packet leaving the machine. The buffer comes
    // from the relay's pool and goes straight back, so the steady state does
    // not allocate at all.
    size_t total = do_tag ? kVdpTagSize : 0;
    for (uint32_t i = 0; i < send_async_data.num_buffers; i++) {
      total += send_async_data.buffers[i].len;
    }

    std::vector<uint8_t> payload = turn->TakeBuffer();
    payload.resize(total);

    size_t offset = 0;
    for (uint32_t i = 0; i < send_async_data.num_buffers; i++) {
      const auto* segment = reinterpret_cast<const uint8_t*>(
          kernel_state()->memory()->TranslateVirtual(
              send_async_data.buffers[i].buf_ptr));
      const uint32_t len = send_async_data.buffers[i].len;
      std::memcpy(payload.data() + offset, segment, len);
      offset += len;
    }
    if (do_tag) {
      std::memcpy(payload.data() + offset, tag, kVdpTagSize);
    }

    // Source port is this socket's own, so several sockets multiplex over one
    // transport connection. Routing is on the destination XUID.
    const uint32_t dest_ip = send_async_data.to->address_ip.s_addr;
    const uint16_t dest_port = htons(send_async_data.to->address_port);
    const bool sent = turn->SendTo(ResolveTransportDestination(dest_ip),
                                   htons(bound_port_.get()), dest_port,
                                   payload.data(), payload.size());

    delete[] buffers;
    buffers = nullptr;

    if (!sent) {
      XELOGE("Transport: relayed WSASendTo failed");
      send_async_data.overlapped->internal_high =
          (uint32_t)X_WSAError::X_WSAENETDOWN;
      ret = -1;
    } else {
      bytes_sent = static_cast<uint32_t>(payload.size());
      ret = 0;
    }

    turn->ReturnBuffer(std::move(payload));
    goto relayed_done;
  }

  for (int send_retry = 0; send_retry < 5; send_retry++) {
#if XE_PLATFORM_WIN32
    DWORD win_bytes_sent = 0;
    ret = ::WSASendTo(
        native_handle_, buffers, send_count, &win_bytes_sent,
        send_async_data.flags, send_async_data.to ? &addr : nullptr,
        send_async_data.to ? send_async_data.to_len : 0, nullptr, nullptr);
    if (ret >= 0) {
      bytes_sent = win_bytes_sent;
      break;
    }
#else
    // sendmsg() gathers the same segments into the same single datagram.
    msghdr msg = {};
    msg.msg_name = send_async_data.to ? &addr : nullptr;
    msg.msg_namelen = send_async_data.to ? send_async_data.to_len : 0;
    msg.msg_iov = buffers;
    msg.msg_iovlen = send_count;
    const ssize_t sent = ::sendmsg(native_handle_, &msg,
                                   static_cast<int>(send_async_data.flags));
    if (sent >= 0) {
      bytes_sent = static_cast<uint32_t>(sent);
      ret = 0;
      break;
    }
    ret = -1;
#endif
    const uint32_t host_err = GetLastWSAErrorStatic();
    // Retryable errors: reestablish socket and retry up to 5 times.
    if (host_err == (uint32_t)X_WSAError::X_WSAENETRESET ||
        host_err == (uint32_t)X_WSAError::X_WSAECONNRESET ||
        host_err == (uint32_t)X_WSAError::X_WSAETIMEDOUT) {
      XELOGW("WSASendTo retry {}/5 after error {}", send_retry + 1, host_err);
      // Reestablish the socket.
      {
        std::lock_guard lock(send_socket_mutex_);
        const uint64_t old = native_handle_;
        // vdp_ sockets are UDP underneath; proto_ already reflects that.
        const auto fresh = socket(af_, type_, proto_);
        if (fresh != -1) {
#if XE_PLATFORM_WIN32
          closesocket(old);
#else
          close(static_cast<int>(old));
#endif
          native_handle_ = fresh;
          fds.fd = native_handle_;
          // Re-bind if previously bound.
          if (bound_ && bound_port_) {
            sockaddr_in bind_addr = {};
            bind_addr.sin_family = AF_INET;
            bind_addr.sin_port = htons(bound_port_);
            bind_addr.sin_addr.s_addr = INADDR_ANY;
            ::bind(native_handle_, (sockaddr*)&bind_addr, sizeof(bind_addr));
          }
        }
      }
      xe::threading::Sleep(std::chrono::milliseconds(10 * (send_retry + 1)));
      continue;
    }
    // Non-retryable errors. Compared against the Xbox codes so the behaviour is
    // identical on Windows and POSIX.
    switch ((X_WSAError)host_err) {
      case X_WSAError::X_WSAEWOULDBLOCK:
        send_async_data.overlapped->internal_high =
            (uint32_t)X_WSAError::X_WSAEWOULDBLOCK;
        break;
      case X_WSAError::X_WSAENOTSOCK:
      case X_WSAError::X_WSAEINVAL:
        send_async_data.overlapped->internal_high =
            (uint32_t)X_WSAError::X_WSA_OPERATION_ABORTED;
        send_socket_dead_.store(true, std::memory_order_release);
        delete[] buffers;
        buffers = nullptr;
        goto threadexit;
      case X_WSAError::X_WSAEMSGSIZE:
        send_async_data.overlapped->internal_high =
            (uint32_t)X_WSAError::X_WSAEMSGSIZE;
        break;
      case X_WSAError::X_WSAENETDOWN:
        send_async_data.overlapped->internal_high =
            (uint32_t)X_WSAError::X_WSAENETDOWN;
        break;
      case X_WSAError::X_WSAEHOSTDOWN:
      case X_WSAError::X_WSAEHOSTUNREACH:
      case X_WSAError::X_WSAECONNABORTED:
      case X_WSAError::X_WSAENOTCONN:
      case X_WSAError::X_WSAESHUTDOWN:
        XELOGE("WSASendTo failed with network error {}", host_err);
        send_async_data.overlapped->internal_high =
            (uint32_t)X_WSAError::X_WSAENETDOWN;
        break;
      default:
        XELOGW("WSASendTo unknown host error {}", host_err);
        send_async_data.overlapped->internal_high = 0;
        ret = 0;
        break;
    }
    break;  // Non-retryable — exit loop.
  }
relayed_done:
  if (ret >= 0) {
    send_async_data.overlapped->internal_high = 0;
    send_async_data.overlapped->internal =
        bytes_sent - (do_tag && bytes_sent >= kVdpTagSize ? kVdpTagSize : 0);
  }
  send_async_data.overlapped->offset = flags;
  delete[] buffers;
  buffers = nullptr;
threadexit:
  if (send_async_data.heap_allocated) {
    delete[] send_async_data.buffers;
    delete send_async_data.to;
  }
  // Ensure all overlapped field writes are visible before setting complete.
  // Publish every write made above before the completion flag becomes visible
  // (paired with the acquire fence in WSAGetOverlappedResult).
  std::atomic_thread_fence(std::memory_order_release);
  send_async_data.overlapped->offset_high |= WSAInfo::complete;
  if (send_async_data.overlapped->event_handle) {
    auto ev = kernel_state()->object_table()->LookupObject<XEvent>(
        send_async_data.overlapped->event_handle);
    if (ev) {
      xboxkrnl::xeNtSetEvent(send_async_data.overlapped->event_handle, nullptr);
    }
  }
  // Fire completion routine APC if one was provided.
  if (wait && send_async_data.completion_routine &&
      send_async_data.calling_thread) {
    // WSA completion routine: void CALLBACK(DWORD dwError, DWORD cbTransferred,
    //                                       LPWSAOVERLAPPED lpOverlapped,
    //                                       DWORD dwFlags)
    send_async_data.calling_thread->EnqueueApc(
        send_async_data.completion_routine,
        send_async_data.overlapped->internal_high,  // dwError
        send_async_data.overlapped->internal,       // cbTransferred
        send_async_data.overlapped_guest_ptr);      // lpOverlapped
  }
  send_cv_.notify_all();
  return ret;
}

struct WSARecvFromData {
  XWSABUF* buffers;
  uint32_t num_buffers;
  uint32_t flags;
  XSOCKADDR_IN* from;
  xe::be<uint32_t>* from_len;
  XWSAOVERLAPPED* overlapped;
  uint32_t completion_routine;    // guest function pointer for APC callback
  uint32_t overlapped_guest_ptr;  // guest address of overlapped struct
  object_ref<XThread> calling_thread;  // thread to enqueue APC to
};

int XSocket::PollWSARecvFrom(bool wait, WSARecvFromData receive_async_data) {
  receive_async_data.overlapped->internal_high = 0;

  struct pollfd fds[1];
  fds->fd = native_handle_;
  fds->events = POLLIN;

  uint32_t bytes_received = 0;
  uint32_t flags = receive_async_data.flags;
  // Same scatter segment type as the send path (WSABUF / iovec).
  auto buffers = new XeSendSeg[receive_async_data.num_buffers];

  int ret;

  // Relayed sockets are polled on the queue, not the host socket - that socket
  // never receives in relay mode, so polling it would always report no data.
  const bool poll_relay = IsTransportEligible();

  do {
    if (poll_relay) {
      auto* transport = kernel_state()->GetXboxLiveAPI()->transport();
      ret = transport->HasDatagram(TransportPort()) ? 1 : 0;

      if (!ret && wait) {
        // Match the poll timeout being replaced rather than spinning.
        xe::threading::Sleep(std::chrono::milliseconds(1));
      }
    } else {
#ifdef XE_PLATFORM_WIN32
      ret = WSAPoll(fds, 1, wait ? 1000 : 0);
#else
      ret = poll(fds, 1, wait ? 1000 : 0);
#endif
    }

    if (receive_async_data.overlapped->offset_high & WSAInfo::closed) {
      receive_async_data.overlapped->internal_high =
          (uint32_t)X_WSAError::X_WSA_OPERATION_ABORTED;
      ret = -1;
      goto threadexit;
    }
  } while (ret == 0 && wait);

  if (ret < 0) {
    receive_async_data.overlapped->internal_high = GetLastWSAErrorStatic();
    XELOGE("XSocket receive thread failed polling with error {}",
           static_cast<uint32_t>(receive_async_data.overlapped->internal_high));
    goto threadexit;
  } else if (ret == 0) {
    receive_async_data.overlapped->internal_high =
        (uint32_t)X_WSAError::X_WSAEWOULDBLOCK;
    ret = -1;
    goto threadexit;
  }

#ifdef XE_PLATFORM_WIN32
  for (auto i = 0u; i < receive_async_data.num_buffers; i++) {
    buffers[i].len = receive_async_data.buffers[i].len;
    buffers[i].buf =
        reinterpret_cast<CHAR*>(kernel_state()->memory()->TranslateVirtual(
            receive_async_data.buffers[i].buf_ptr));
  }

  {
    std::unique_lock socket_lock(receive_socket_mutex_);

    sockaddr* sa = nullptr;
    sockaddr addr = {};
    if (receive_async_data.from) {
      addr = receive_async_data.from->to_host();
      sa = &addr;
    }

    // WSARecvFrom wants LPDWORD (unsigned long*), not uint32_t*.
    DWORD win_bytes_received = 0;
    DWORD win_flags = flags;

    auto* turn = kernel_state()->GetXboxLiveAPI()->transport();
    const bool relay = IsTransportEligible();
    if (relay) {
      ClaimTransportPort();
    }

    // Deliberately NOT gated on `sa`: the from-address is optional to
    // WSARecvFrom, and requiring it meant a title that does not ask for the
    // sender never popped anything - the queue grew forever while every recv
    // returned WOULDBLOCK.
    NexiaTransport::Datagram relayed;
    if (relay && receive_async_data.num_buffers &&
        turn->PopDatagram(TransportPort(), &relayed)) {
      // Relayed traffic never touches this socket - the relay client owns its
      // own. Copy the payload into the guest's buffers and report the peer as
      // the sender so the title cannot tell the difference.
      size_t copied = 0;
      for (uint32_t i = 0; i < receive_async_data.num_buffers &&
                           copied < relayed.payload_size();
           i++) {
        const size_t take = std::min(static_cast<size_t>(buffers[i].len),
                                     relayed.payload_size() - copied);
        std::memcpy(buffers[i].buf, relayed.payload() + copied, take);
        copied += take;
      }

      win_bytes_received = static_cast<DWORD>(copied);
      ret = 0;
      XLiveAPI::RegisterXuidHandle(relayed.xuid);

      // No address on the wire - the sender's handle is derived from the XUID
      // it identified itself with, which is the same handle the title already
      // has.
      if (sa) {
        auto* rewritten = reinterpret_cast<sockaddr_in*>(sa);
        rewritten->sin_family = AF_INET;
        rewritten->sin_addr.s_addr = XLiveAPI::SyntheticOnlineIP(relayed.xuid);
        rewritten->sin_port = relayed.port_be;
      }

      turn->ReturnBuffer(std::move(relayed.data));
    } else if (relay) {
      // Relaying with nothing queued: report "would block" rather than
      // reading this socket, which carries no game traffic in relay mode.
      ret = -1;
      SetLastWSAError(X_WSAError::X_WSAEWOULDBLOCK);
    } else {
      ret =
          ::WSARecvFrom(native_handle_, buffers, receive_async_data.num_buffers,
                        &win_bytes_received, &win_flags, sa,
                        (LPINT)receive_async_data.from_len, nullptr, nullptr);
    }

    bytes_received = win_bytes_received;
    flags = win_flags;
    if (ret < 0) {
      receive_async_data.overlapped->internal_high = GetLastWSAError();
    } else {
      receive_async_data.overlapped->internal = bytes_received;
    }
    if (receive_async_data.from && sa) {
      receive_async_data.from->to_guest(sa);
    }
    socket_lock.unlock();
  }

  receive_async_data.overlapped->offset = flags;
#else
  for (auto i = 0u; i < receive_async_data.num_buffers; i++) {
    buffers[i].iov_len = receive_async_data.buffers[i].len;
    buffers[i].iov_base = kernel_state()->memory()->TranslateVirtual(
        receive_async_data.buffers[i].buf_ptr);
  }

  // Left uninitialized on purpose: the polling failures above jump to
  // threadexit, and a jump may not cross an initialization in this scope.
  sockaddr from_address;
  socklen_t from_address_length;
  std::memset(&from_address, 0, sizeof(from_address));
  from_address_length = sizeof(from_address);
  if (receive_async_data.from) {
    from_address = receive_async_data.from->to_host();
  }

  msghdr msg;
  std::memset(&msg, 0, sizeof(msg));
  msg.msg_name = &from_address;
  msg.msg_namelen = from_address_length;
  msg.msg_iov = buffers;
  msg.msg_iovlen = receive_async_data.num_buffers;

  {
    std::unique_lock socket_lock(receive_socket_mutex_);

    auto* turn = kernel_state()->GetXboxLiveAPI()->transport();
    const bool relay = IsTransportEligible();
    if (relay) {
      ClaimTransportPort();
    }

    // Same contract as the Windows branch above: the from-address is
    // optional, so a title that never asks for the sender must still pop the
    // relay queue or it grows forever.
    NexiaTransport::Datagram relayed;
    if (relay && receive_async_data.num_buffers &&
        turn->PopDatagram(TransportPort(), &relayed)) {
      size_t copied = 0;
      for (uint32_t i = 0; i < receive_async_data.num_buffers &&
                           copied < relayed.payload_size();
           i++) {
        const size_t take = std::min(static_cast<size_t>(buffers[i].iov_len),
                                     relayed.payload_size() - copied);
        std::memcpy(buffers[i].iov_base, relayed.payload() + copied, take);
        copied += take;
      }

      ret = static_cast<int>(copied);
      receive_async_data.overlapped->internal = static_cast<uint32_t>(copied);
      XLiveAPI::RegisterXuidHandle(relayed.xuid);

      auto* rewritten = reinterpret_cast<sockaddr_in*>(&from_address);
      rewritten->sin_family = AF_INET;
      rewritten->sin_addr.s_addr = XLiveAPI::SyntheticOnlineIP(relayed.xuid);
      rewritten->sin_port = relayed.port_be;

      turn->ReturnBuffer(std::move(relayed.data));
    } else if (relay) {
      // Relaying with nothing queued: report "would block" rather than
      // reading this socket, which carries no game traffic in relay mode.
      ret = -1;
      SetLastWSAError(X_WSAError::X_WSAEWOULDBLOCK);
      receive_async_data.overlapped->internal_high =
          static_cast<uint32_t>(X_WSAError::X_WSAEWOULDBLOCK);
    } else {
      ret = recvmsg(native_handle_, &msg, receive_async_data.flags);
      if (ret < 0) {
        receive_async_data.overlapped->internal_high = GetLastWSAError();
      } else {
        receive_async_data.overlapped->internal = ret;
      }
    }

    if (receive_async_data.from && ret >= 0) {
      receive_async_data.from->to_guest(&from_address);
    }

    socket_lock.unlock();
  }

  flags = 0;
  if (msg.msg_flags & MSG_TRUNC) {
    // Winsock's MSG_PARTIAL, which is the value the title is looking for.
    // There is no POSIX spelling of it.
    flags |= 0x8000;
  }
  if (msg.msg_flags & MSG_OOB) {
    flags |= MSG_OOB;
  }
  receive_async_data.overlapped->offset = flags;

  if (ret >= 0) {
    SetLastWSAError((X_WSAError)0);
    ret = 0;
  }
#endif
  delete[] buffers;

threadexit:
  std::unique_lock lock(receive_mutex_);
  if (wait) {
    delete[] receive_async_data.buffers;
  }

  receive_async_data.overlapped->offset_high |= WSAInfo::complete;

  if (wait && receive_async_data.overlapped->event_handle) {
    xboxkrnl::xeNtSetEvent(receive_async_data.overlapped->event_handle,
                           nullptr);
  }

  // Fire completion routine APC if one was provided. A title that uses a
  // completion routine instead of waiting on the event gets no notification
  // otherwise, and waits forever.
  if (wait && receive_async_data.completion_routine &&
      receive_async_data.calling_thread) {
    receive_async_data.calling_thread->EnqueueApc(
        receive_async_data.completion_routine,
        receive_async_data.overlapped->internal_high,  // dwError
        receive_async_data.overlapped->internal,       // cbTransferred
        receive_async_data.overlapped_guest_ptr);      // lpOverlapped
  }

  receive_cv_.notify_all();
  lock.unlock();

  return ret;
}

int XSocket::WSARecvFrom(XWSABUF* buffers, uint32_t num_buffers,
                         xe::be<uint32_t>* num_bytes_recv_ptr,
                         xe::be<uint32_t>* flags_ptr, XSOCKADDR_IN* from_ptr,
                         xe::be<uint32_t>* fromlen_ptr,
                         XWSAOVERLAPPED* overlapped_ptr,
                         uint32_t completion_routine,
                         uint32_t overlapped_guest_ptr) {
  if (!buffers || !flags_ptr || (from_ptr && !fromlen_ptr)) {
    SetLastWSAError(X_WSAError::X_WSA_INVALID_PARAMETER);
    return -1;
  }

  // On win32 we could pipe all this directly to WSARecvFrom.
  // We would however need find a way to call the completion callback without
  // relying on the caller to set the "alertable" flag to true when waiting. We
  // also need to do our own async handling anyway for Linux so we might as well
  // make the code paths the same to improve symmetry in behaviour.

  if (overlapped_ptr) {
    overlapped_ptr->offset_high |= WSAInfo::recvfrom_flag;
  }

  // Direct non-blocking recv. No async worker — the game polls us directly.
  // This avoids the async worker stealing packets from the game thread.
  WSARecvFromData receive_async_data = {};
  receive_async_data.buffers = buffers;
  receive_async_data.num_buffers = num_buffers;
  receive_async_data.flags = *flags_ptr;
  receive_async_data.from = from_ptr;
  receive_async_data.from_len = fromlen_ptr;

  XWSAOVERLAPPED probe_overlapped;
  std::memset(&probe_overlapped, 0, sizeof(probe_overlapped));
  receive_async_data.overlapped = &probe_overlapped;

  int ret = PollWSARecvFrom(false, receive_async_data);

  if (ret < 0) {
    auto wsa_error = probe_overlapped.internal_high.get();
    if (wsa_error == (uint32_t)X_WSAError::X_WSAEWOULDBLOCK) {
      // No data available — return 0 with 0 bytes so the game keeps polling.
      if (overlapped_ptr) {
        overlapped_ptr->internal = 0;
        overlapped_ptr->internal_high = 0;
      }
      if (num_bytes_recv_ptr) {
        *num_bytes_recv_ptr = 0;
      }
      SetLastWSAError(X_WSAError::X_WSAEWOULDBLOCK);
      return 0;
    }

    // Real error — propagate.
    SetLastWSAError((X_WSAError)wsa_error);
    return -1;
  }

  // Got data — copy probe results to real overlapped and return.
  if (overlapped_ptr) {
    overlapped_ptr->internal = probe_overlapped.internal;
    overlapped_ptr->internal_high = probe_overlapped.internal_high;
    overlapped_ptr->offset = probe_overlapped.offset;
    overlapped_ptr->offset_high |= WSAInfo::complete;
    std::atomic_thread_fence(std::memory_order_release);
    if (overlapped_ptr->event_handle) {
      xboxkrnl::xeNtSetEvent(overlapped_ptr->event_handle, nullptr);
    }
  }

  if (num_bytes_recv_ptr) {
    *num_bytes_recv_ptr = probe_overlapped.internal;
  }
  *flags_ptr = probe_overlapped.offset;

  return 0;
}

bool XSocket::WSAGetOverlappedResult(XWSAOVERLAPPED* overlapped_ptr,
                                     xe::be<uint32_t>* bytes_transferred,
                                     bool wait, xe::be<uint32_t>* flags_ptr) {
  if (!overlapped_ptr || !bytes_transferred || !flags_ptr) {
    SetLastWSAError(X_WSAError::X_WSA_INVALID_PARAMETER);
    return false;
  }

  // A send and a receive overlap are distinguished by the operation bit, so
  // each waits on its own condition variable.
  if (overlapped_ptr->offset_high & WSAInfo::sendto_flag) {
    std::unique_lock lock(send_mutex_);
    if (!(overlapped_ptr->offset_high & WSAInfo::complete)) {
      if (wait) {
        send_cv_.wait(lock, [&] {
          return (overlapped_ptr->offset_high & WSAInfo::complete) != 0;
        });
      } else {
        SetLastWSAError(X_WSAError::X_WSA_IO_INCOMPLETE);
        return false;
      }
    }

    // Pair with the release fence in PushWSASendTo before it set complete.
    std::atomic_thread_fence(std::memory_order_acquire);

    if (overlapped_ptr->internal_high != 0) {
      SetLastWSAError((X_WSAError)overlapped_ptr->internal_high.get());
      // Operation complete with error.
      return false;
    }

    *bytes_transferred = overlapped_ptr->internal;
    *flags_ptr = overlapped_ptr->offset;
  }

  if (overlapped_ptr->offset_high & WSAInfo::recvfrom_flag) {
    std::unique_lock lock(receive_mutex_);
    if (!(overlapped_ptr->offset_high & WSAInfo::complete)) {
      if (wait) {
        receive_cv_.wait(lock, [&] {
          return (overlapped_ptr->offset_high & WSAInfo::complete) != 0;
        });
      } else {
        SetLastWSAError(X_WSAError::X_WSA_IO_INCOMPLETE);
        return false;
      }
    }

    std::atomic_thread_fence(std::memory_order_acquire);

    if (overlapped_ptr->internal_high != 0) {
      SetLastWSAError((X_WSAError)overlapped_ptr->internal_high.get());
      active_overlapped_ = nullptr;
      return false;
    }

    *bytes_transferred = overlapped_ptr->internal;
    *flags_ptr = overlapped_ptr->offset;

    active_overlapped_ = nullptr;
  }

  return true;
}

int XSocket::Send(const uint8_t* buf, uint32_t buf_len, uint32_t flags) {
  // A connected socket carries no destination in the call, so take it from the
  // connection itself. Without this a title that connect()s and then send()s
  // bypasses the relay entirely.
  if (IsTransportEligible() && buf && buf_len) {
    auto* transport = kernel_state()->GetXboxLiveAPI()->transport();

    // The peer comes from the recorded Connect(), not getpeername(): the host
    // socket is never connected under the relay, so getpeername() fails and
    // every connected-socket send would fall through unrelayed.
    if (!connected_peer_ip_) {
      XELOGE("Transport: send on a socket that never connected - not relayed");
      SetLastWSAError(X_WSAError::X_WSAENOTCONN);
      return -1;
    }

    if (!bound_port_) {
      bound_port_ = GetImplicitlyBoundPort();
      bound_ = true;
      ClaimTransportPort();
    }

    if (transport->SendTo(ResolveTransportDestination(connected_peer_ip_),
                          htons(bound_port_.get()), connected_peer_port_, buf,
                          buf_len)) {
      return static_cast<int>(buf_len);
    }

    XELOGE("Transport: relayed send failed");
    SetLastWSAError(X_WSAError::X_WSAENETDOWN);
    return -1;
  }

  return send(native_handle_, reinterpret_cast<const char*>(buf), buf_len,
              flags);
}

int XSocket::SendTo(uint8_t* buf, uint32_t buf_len, uint32_t flags,
                    XSOCKADDR_IN* to, uint32_t to_len) {
  const auto upnp = kernel_state()->emulator()->GetUPnP();

  if (upnp) {
    to->address_port = upnp->GetMappedBindPort(to->address_port);
  }

  // Relay the synchronous path too. Titles that use plain sendto never touch
  // WSASendTo, so wiring only that one left the transport carrying heartbeats
  // and no game traffic at all.
  if (IsTransportEligible() && to && buf && buf_len) {
    auto* xlive_api = kernel_state()->GetXboxLiveAPI();
    auto* transport = xlive_api->transport();

    // A socket that has only ever sent has no bound port yet (see the implicit
    // bind below), so resolve it now - the source port must not be zero or the
    // peer cannot answer, and claim it so the answer has somewhere to land.
    if (!bound_port_) {
      bound_port_ = GetImplicitlyBoundPort();
      bound_ = true;
      ClaimTransportPort();
    }

    const uint32_t dest_ip = to->address_ip.s_addr;
    const uint16_t dest_port = htons(to->address_port);

    if (transport->SendTo(ResolveTransportDestination(dest_ip),
                          htons(bound_port_.get()), dest_port, buf, buf_len)) {
      // The guest must see its own byte count.
      return static_cast<int>(buf_len);
    }

    XELOGE("Transport: relayed sendto failed");
    SetLastWSAError(X_WSAError::X_WSAENETDOWN);
    return -1;
  }

  sockaddr addr = to->to_host();

  // Ensure the bound interface can route to the loopback interface/itself
  if (cvars::bind_interface) {
    sockaddr_in* addr_in = reinterpret_cast<sockaddr_in*>(&addr);

    if (addr_in->sin_addr.s_addr == xe::byte_swap(LOOPBACK)) {
      const auto network_adapter =
          kernel_state()->emulator()->GetNetworkAdapterManager();

      addr_in->sin_addr = network_adapter->GetSelectedAdapterLocalIP().sin_addr;
    }
  }

  int ret;

  // Append the local player's identity tag only to a peer positively confirmed
  // (hub-capable + advertised version) to strip it. Everything else is plain.
  if (kEnableVdpIdentityTag && vdp_ && to && XLiveAPI::local_online_xuid &&
      XLiveAPI::PeerSupportsTag(uint32_t(to->address_ip.s_addr))) {
    std::vector<uint8_t> tagged;
    tagged.reserve(buf_len + kVdpTagSize);
    tagged.assign(buf, buf + buf_len);
    uint8_t tag[kVdpTagSize];
    BuildVdpTag(XLiveAPI::local_online_xuid,
                kernel_state()->GetXboxLiveAPI()->GetPlayerPort(), tag);
    tagged.insert(tagged.end(), tag, tag + kVdpTagSize);

    const int sent =
        sendto(native_handle_, reinterpret_cast<char*>(tagged.data()),
               int(tagged.size()), flags, &addr, to_len);
    // Report the guest's own byte count - it must never see the trailer.
    ret = sent < 0 ? sent : int(buf_len);
  } else {
    ret = sendto(native_handle_, reinterpret_cast<char*>(buf), buf_len, flags,
                 to ? &addr : nullptr, to_len);
  }

  // Implicit Bind
  if (!bound_port_) {
    bound_port_ = GetImplicitlyBoundPort();
    bound_ = true;
  }

  return ret;
}

// The states Winsock can report. The console uses the same bits.
static constexpr uint32_t kFdRead = 0x01;
static constexpr uint32_t kFdWrite = 0x02;
static constexpr uint32_t kFdOob = 0x04;
static constexpr uint32_t kFdAccept = 0x08;
static constexpr uint32_t kFdConnect = 0x10;
static constexpr uint32_t kFdClose = 0x20;

int XSocket::WSAEventSelect(object_ref<XEvent> event, uint32_t flags) {
#ifdef XE_PLATFORM_WIN32
  const HANDLE hEvent =
      reinterpret_cast<HANDLE>(static_cast<uintptr_t>(event->native_handle()));
  return ::WSAEventSelect(static_cast<SOCKET>(native_handle_), hEvent, flags);
#else
  // An event here is a condition variable rather than something the kernel
  // can attach to a descriptor, so the association Winsock makes inside the
  // stack is made by a thread instead: it polls the socket and sets the event
  // itself. WSACreateEvent makes a manual-reset event and the title re-arms
  // with WSAResetEvent, so the watcher is level-triggered - it keeps setting
  // the event for as long as the state holds.
  StopEventSelect();

  // Winsock cancels the association for flags of 0, and so does this.
  if (!flags || !event) {
    return 0;
  }

  // WSAEventSelect puts the socket into non-blocking mode. A title that asks
  // for notifications expects not to block on the recv that follows one.
  int non_blocking = 1;
  ioctl(static_cast<int>(native_handle_), FIONBIO, &non_blocking);

  std::lock_guard<std::mutex> lock(event_select_mutex_);
  event_select_cancel_ = std::promise<void>();
  event_select_event_ = event;
  event_select_thread_ =
      std::thread(&XSocket::EventSelectThreadMain, this,
                  event_select_cancel_.get_future(), event, flags);
  return 0;
#endif
}

void XSocket::StopEventSelect() {
  std::lock_guard<std::mutex> lock(event_select_mutex_);
  if (event_select_thread_.joinable()) {
    event_select_cancel_.set_value();
    event_select_thread_.join();
    event_select_thread_ = std::thread();
  }
  event_select_event_.reset();
}

void XSocket::EventSelectThreadMain(std::future<void> cancelled,
                                    object_ref<XEvent> event, uint32_t flags) {
#ifndef XE_PLATFORM_WIN32
  xe::threading::set_name("XSocket WSAEventSelect");

  short wanted = 0;
  if (flags & (kFdRead | kFdAccept | kFdClose)) {
    wanted |= POLLIN;
  }
  if (flags & (kFdWrite | kFdConnect)) {
    wanted |= POLLOUT;
  }
  if (flags & kFdOob) {
    wanted |= POLLPRI;
  }

  // Short enough that a notification is not perceptibly late, long enough
  // that an undrained socket does not turn the loop into a spin.
  constexpr int kPollMs = 20;

  while (cancelled.wait_for(std::chrono::seconds(0)) !=
         std::future_status::ready) {
    pollfd fd = {};
    fd.fd = static_cast<int>(native_handle_);
    fd.events = wanted;

    const int ready = poll(&fd, 1, kPollMs);
    if (ready < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if (!ready) {
      continue;
    }
    if (fd.revents & POLLNVAL) {
      // The descriptor went away under us; there is nothing left to watch.
      break;
    }

    bool matched = (fd.revents & wanted) != 0;
    if ((flags & kFdClose) && (fd.revents & (POLLHUP | POLLERR))) {
      matched = true;
    }
    if (!matched) {
      continue;
    }

    event->Set(0, false);

    // The state holds until the title consumes it and calls WSAResetEvent, so
    // polling again straight away would return immediately, every time. Wait
    // out one interval instead - fulfilling the promise cuts it short, which
    // is what makes a cancel or a close prompt.
    cancelled.wait_for(std::chrono::milliseconds(kPollMs));
  }
#endif
}

bool XSocket::QueuePacket(uint32_t src_ip, uint16_t src_port,
                          const uint8_t* buf, size_t len) {
  packet* pkt = reinterpret_cast<packet*>(new uint8_t[sizeof(packet) + len]);
  pkt->src_ip = src_ip;
  pkt->src_port = src_port;

  pkt->data_len = (uint16_t)len;
  std::memcpy(pkt->data, buf, len);

  std::lock_guard<std::mutex> lock(incoming_packet_mutex_);
  incoming_packets_.push((uint8_t*)pkt);

  // TODO: Limit on number of incoming packets?
  return true;
}

X_STATUS XSocket::GetPeerName(XSOCKADDR_IN* name, int* name_len) {
  sockaddr addr = name->to_host();

#ifdef XE_PLATFORM_WIN32
  int ret = getpeername(native_handle_, &addr, name_len);
#else
  socklen_t addr_len = static_cast<socklen_t>(*name_len);
  int ret = getpeername(native_handle_, &addr, &addr_len);
  *name_len = static_cast<int>(addr_len);
#endif
  if (ret < 0) {
    return X_STATUS_UNSUCCESSFUL;
  }

  name->to_guest(&addr);
  return X_STATUS_SUCCESS;
}

X_STATUS XSocket::GetSockName(XSOCKADDR_IN* name, int* name_len) {
  if (IsTransportEligible() && bound_port_) {
    std::memset(name, 0, sizeof(XSOCKADDR_IN));
    name->address_family = AF_INET;
    name->address_port = bound_port_.get();
    *name_len = sizeof(XSOCKADDR_IN);
    return X_STATUS_SUCCESS;
  }

  sockaddr addr = name->to_host();

#ifdef XE_PLATFORM_WIN32
  int ret = getsockname(native_handle_, &addr, name_len);
#else
  socklen_t addr_len = static_cast<socklen_t>(*name_len);
  int ret = getsockname(native_handle_, &addr, &addr_len);
  *name_len = static_cast<int>(addr_len);
#endif
  if (ret < 0) {
    return X_STATUS_UNSUCCESSFUL;
  }

  name->to_guest(&addr);
  return X_STATUS_SUCCESS;
}

uint32_t XSocket::GetLastWSAError() const {
  // Prefer the stored error — WSAGetLastError() is thread-local and can be
  // cleared by any intervening Windows API call (mutex, alloc, etc.).
  uint32_t stored = last_wsa_error_.exchange(0);
  if (stored != 0) {
    return stored;
  }
  return GetLastWSAErrorStatic();
}
// Socketless translation of the current host WSA/errno value, used where there
// is no XSocket instance (e.g. Canary's DNS lookup). Shares the exact mapping
// with the per-socket GetLastWSAError() above.
uint32_t XSocket::GetLastWSAErrorStatic() {
#ifdef XE_PLATFORM_WIN32
  int host_err = WSAGetLastError();
#else
  int host_err = errno;
#endif
  // Map host OS error codes to Xbox 360 WSA error codes.
  switch (host_err) {
    case 0:
      return 0;
#ifdef XE_PLATFORM_WIN32
    case WSAEINTR:
      return (uint32_t)X_WSAError::X_WSAEINTR;
    case WSAEBADF:
      return (uint32_t)X_WSAError::X_WSAEBADF;
    case WSAEACCES:
      return (uint32_t)X_WSAError::X_WSAEACCES;
    case WSAEFAULT:
      return (uint32_t)X_WSAError::X_WSAEFAULT;
    case WSAEINVAL:
      return (uint32_t)X_WSAError::X_WSAEINVAL;
    case WSAEMFILE:
      return (uint32_t)X_WSAError::X_WSAEMFILE;
    case WSAEWOULDBLOCK:
      return (uint32_t)X_WSAError::X_WSAEWOULDBLOCK;
    case WSAEINPROGRESS:
      return (uint32_t)X_WSAError::X_WSAEINPROGRESS;
    case WSAEALREADY:
      return (uint32_t)X_WSAError::X_WSAEALREADY;
    case WSAENOTSOCK:
      return (uint32_t)X_WSAError::X_WSAENOTSOCK;
    case WSAEDESTADDRREQ:
      return (uint32_t)X_WSAError::X_WSAEDESTADDRREQ;
    case WSAEMSGSIZE:
      return (uint32_t)X_WSAError::X_WSAEMSGSIZE;
    case WSAEPROTOTYPE:
      return (uint32_t)X_WSAError::X_WSAEPROTOTYPE;
    case WSAENOPROTOOPT:
      return (uint32_t)X_WSAError::X_WSAENOPROTOOPT;
    case WSAEPROTONOSUPPORT:
      return (uint32_t)X_WSAError::X_WSAEPROTONOSUPPORT;
    case WSAESOCKTNOSUPPORT:
      return (uint32_t)X_WSAError::X_WSAESOCKTNOSUPPORT;
    case WSAEOPNOTSUPP:
      return (uint32_t)X_WSAError::X_WSAEOPNOTSUPP;
    case WSAEPFNOSUPPORT:
      return (uint32_t)X_WSAError::X_WSAEPFNOSUPPORT;
    case WSAEAFNOSUPPORT:
      return (uint32_t)X_WSAError::X_WSAEAFNOSUPPORT;
    case WSAEADDRINUSE:
      return (uint32_t)X_WSAError::X_WSAEADDRINUSE;
    case WSAEADDRNOTAVAIL:
      return (uint32_t)X_WSAError::X_WSAEADDRNOTAVAIL;
    case WSAENETDOWN:
      return (uint32_t)X_WSAError::X_WSAENETDOWN;
    case WSAENETUNREACH:
      return (uint32_t)X_WSAError::X_WSAENETUNREACH;
    case WSAENETRESET:
      return (uint32_t)X_WSAError::X_WSAENETRESET;
    case WSAECONNABORTED:
      return (uint32_t)X_WSAError::X_WSAECONNABORTED;
    case WSAECONNRESET:
      return (uint32_t)X_WSAError::X_WSAECONNRESET;
    case WSAENOBUFS:
      return (uint32_t)X_WSAError::X_WSAENOBUFS;
    case WSAEISCONN:
      return (uint32_t)X_WSAError::X_WSAEISCONN;
    case WSAENOTCONN:
      return (uint32_t)X_WSAError::X_WSAENOTCONN;
    case WSAESHUTDOWN:
      return (uint32_t)X_WSAError::X_WSAESHUTDOWN;
    case WSAETIMEDOUT:
      return (uint32_t)X_WSAError::X_WSAETIMEDOUT;
    case WSAECONNREFUSED:
      return (uint32_t)X_WSAError::X_WSAECONNREFUSED;
    case WSAEHOSTDOWN:
      return (uint32_t)X_WSAError::X_WSAEHOSTDOWN;
    case WSAEHOSTUNREACH:
      return (uint32_t)X_WSAError::X_WSAEHOSTUNREACH;
    case WSAEPROCLIM:
      return (uint32_t)X_WSAError::X_WSAEPROCLIM;
    case WSANOTINITIALISED:
      return (uint32_t)X_WSAError::X_WSANOTINITIALISED;
    case WSAEDISCON:
      return (uint32_t)X_WSAError::X_WSAEDISCON;
    case WSA_IO_PENDING:
      return (uint32_t)X_WSAError::X_WSA_IO_PENDING;
    case WSA_IO_INCOMPLETE:
      return (uint32_t)X_WSAError::X_WSA_IO_INCOMPLETE;
    case WSA_OPERATION_ABORTED:
      return (uint32_t)X_WSAError::X_WSA_OPERATION_ABORTED;
    case ERROR_INVALID_PARAMETER:
      return (uint32_t)X_WSAError::X_WSA_INVALID_PARAMETER;
#else
    case EACCES:
      return (uint32_t)X_WSAError::X_WSAEACCES;
    case EFAULT:
      return (uint32_t)X_WSAError::X_WSAEFAULT;
    case EINVAL:
      return (uint32_t)X_WSAError::X_WSAEINVAL;
    case EWOULDBLOCK:
      return (uint32_t)X_WSAError::X_WSAEWOULDBLOCK;
    case ENOTSOCK:
      return (uint32_t)X_WSAError::X_WSAENOTSOCK;
    case EMSGSIZE:
      return (uint32_t)X_WSAError::X_WSAEMSGSIZE;
    case ENETDOWN:
      return (uint32_t)X_WSAError::X_WSAENETDOWN;
    case EADDRINUSE:
      return (uint32_t)X_WSAError::X_WSAEADDRINUSE;
    // The async send path classifies retryable vs fatal failures off these, so
    // they must map on POSIX too (otherwise they fall through to the raw errno
    // and no send is ever retried).
    case EINTR:
      return (uint32_t)X_WSAError::X_WSAEINTR;
    case EINPROGRESS:
      return (uint32_t)X_WSAError::X_WSAEINPROGRESS;
    case ENETRESET:
      return (uint32_t)X_WSAError::X_WSAENETRESET;
    case ECONNRESET:
      return (uint32_t)X_WSAError::X_WSAECONNRESET;
    case ECONNABORTED:
      return (uint32_t)X_WSAError::X_WSAECONNABORTED;
    case ETIMEDOUT:
      return (uint32_t)X_WSAError::X_WSAETIMEDOUT;
    case ECONNREFUSED:
      return (uint32_t)X_WSAError::X_WSAECONNREFUSED;
    case EHOSTDOWN:
      return (uint32_t)X_WSAError::X_WSAEHOSTDOWN;
    case EHOSTUNREACH:
      return (uint32_t)X_WSAError::X_WSAEHOSTUNREACH;
    case ENETUNREACH:
      return (uint32_t)X_WSAError::X_WSAENETUNREACH;
    case ENOTCONN:
      return (uint32_t)X_WSAError::X_WSAENOTCONN;
    case ESHUTDOWN:
      return (uint32_t)X_WSAError::X_WSAESHUTDOWN;
    case ENOBUFS:
      return (uint32_t)X_WSAError::X_WSAENOBUFS;
    case EISCONN:
      return (uint32_t)X_WSAError::X_WSAEISCONN;
    case EDESTADDRREQ:
      return (uint32_t)X_WSAError::X_WSAEDESTADDRREQ;
    case EAFNOSUPPORT:
      return (uint32_t)X_WSAError::X_WSAEAFNOSUPPORT;
    case EOPNOTSUPP:
      return (uint32_t)X_WSAError::X_WSAEOPNOTSUPP;
#endif
    default:
      XELOGW("XSocket::GetLastWSAError unmapped host error: {}", host_err);
      return (uint32_t)host_err;
  }
}
void XSocket::SetLastWSAError(X_WSAError error) const {
  last_wsa_error_ = (uint32_t)error;
#ifdef XE_PLATFORM_WIN32
  WSASetLastError((int)error);
#endif
  errno = (int)error;
}

}  // namespace kernel
}  // namespace xe
