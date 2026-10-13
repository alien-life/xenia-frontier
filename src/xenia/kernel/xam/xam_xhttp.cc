/**
 ******************************************************************************
 * XeniaDestiny: XHttp (NetDll_XHttp*) for Destiny's HTTP client.             *
 ******************************************************************************
 * Upstream Xenia has no XHttp. Destiny (0x830711E0-0x83072DC0) drives it the  *
 * WinHTTP way: Connect / OpenRequest / SetStatusCallback / SendRequest /      *
 * WriteData / ReceiveResponse / QueryHeaders / ReadData, with completions     *
 * delivered to its status callback (0x83071AF0) from XHttpDoWork(session).    *
 *                                                                            *
 * Every request goes to the local server through the ServerRE TCP funnel     *
 * (XDR_SRE_STUB=1): the SRE1 preamble carries a fake address for the host    *
 * name, the original port and the host name; the request itself is always   *
 * plain HTTP/1.1 with the original Host header, also for https URLs (the     *
 * server sniffs plain HTTP on any port). Without stub mode every request     *
 * fails with a connection error (runs have no network).                      *
 *                                                                            *
 * I/O is synchronous on the calling guest thread (Destiny's HTTP worker,     *
 * which polls DoWork every 5 ms); completions are queued per session and     *
 * the guest callback runs inside XHttpDoWork, outside the lock, so it may    *
 * call back into XHttp.                                                      *
 *                                                                            *
 * QueryHeaders info levels as Destiny uses them (0x830718E8): 0xFFFE with    *
 * FLAG_NUMBER = status code (checked < 400), 9 with FLAG_NUMBER = content    *
 * length (checked against the buffer size). 19 / 5 (WinHTTP's numbers) are  *
 * accepted too; raw headers are 21 / 22. Unknown levels are logged.          *
 ******************************************************************************
 */

#include <algorithm>
#include <cctype>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "xenia/base/logging.h"
#include "xenia/cpu/processor.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/kernel/xam/xdr_net.h"
#include "xenia/kernel/xthread.h"
#include "xenia/xbox.h"

#if XE_PLATFORM_LINUX
#include <errno.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace xe {
namespace kernel {
namespace xam {

namespace {

constexpr uint32_t kStatusSendRequestComplete = 0x00400000;
constexpr uint32_t kStatusWriteComplete = 0x00100000;
constexpr uint32_t kStatusHeadersAvailable = 0x00020000;
constexpr uint32_t kStatusReadComplete = 0x00080000;
constexpr uint32_t kStatusRequestError = 0x00200000;

constexpr uint32_t kErrConnection = 12030;  // ERROR_WINHTTP_CONNECTION_ERROR
constexpr uint32_t kErrTimeout = 12002;
constexpr uint32_t kErrInvalidResponse = 12152;
constexpr uint32_t kErrHeaderNotFound = 12150;
constexpr uint32_t kErrInvalidHandle = 6;  // ERROR_INVALID_HANDLE

enum class Kind { kSession, kConnect, kRequest };

struct HttpObj {
  Kind kind;
  uint32_t handle = 0;
  uint32_t parent = 0;   // connect -> session, request -> connect
  uint32_t session = 0;  // owning session (for the completion queue)
  // connect
  std::string host;
  uint16_t port = 80;
  bool secure = false;
  // request
  std::string verb, path;
  uint32_t callback = 0;
  uint32_t context = 0;
  xdr::SockFd fd = xdr::kNoSock;
  uint32_t scratch = 0;  // 16 guest bytes: +0 bytes written, +8 async result
  std::string url;
  std::vector<uint8_t> sent_body;
  int status = 0;
  std::string status_line;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string raw_headers;
  std::vector<uint8_t> body;
  size_t body_off = 0;
  int64_t content_length = -1;
};

struct Completion {
  uint32_t handle;
  uint32_t status;
  uint32_t info;
  uint32_t info_len;
};

std::mutex g_mutex;
std::unordered_map<uint32_t, std::shared_ptr<HttpObj>> g_objs;
std::unordered_map<uint32_t, std::deque<Completion>> g_queues;
uint32_t g_next_handle = 0x00A10001;
int g_request_seq = 0;

std::shared_ptr<HttpObj> Find(uint32_t h) {
  auto it = g_objs.find(h);
  return it == g_objs.end() ? nullptr : it->second;
}

uint32_t NewHandle(std::shared_ptr<HttpObj> o) {
  o->handle = g_next_handle++;
  g_objs[o->handle] = o;
  return o->handle;
}

void Queue(const HttpObj& r, uint32_t status, uint32_t info,
           uint32_t info_len) {
  g_queues[r.session].push_back({r.handle, status, info, info_len});
}

// Queues REQUEST_ERROR with a WINHTTP_ASYNC_RESULT {api, error} in scratch.
void QueueError(HttpObj& r, uint32_t api, uint32_t error) {
  auto* p = kernel_memory()->TranslateVirtual<uint8_t*>(r.scratch + 8);
  xe::store_and_swap<uint32_t>(p, api);
  xe::store_and_swap<uint32_t>(p + 4, error);
  Queue(r, kStatusRequestError, r.scratch + 8, 8);
  xdr::Event("http", "error")
      .Str("method", r.verb)
      .Str("url", r.url)
      .Num("api", api)
      .Num("error", error)
      .Emit();
}

bool SendAll(xdr::SockFd fd, const void* data, size_t len) {
  auto* p = static_cast<const uint8_t*>(data);
  while (len) {
    int64_t n = xdr::SockSend(fd, p, len);
    if (n <= 0) {
      if (n < 0 && xdr::SockErrInterrupted(xdr::SockErr())) continue;
      return false;
    }
    p += n;
    len -= static_cast<size_t>(n);
  }
  return true;
}

std::string Lower(std::string s) {
  for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

const std::string* FindHeader(const HttpObj& r, const std::string& name) {
  std::string n = Lower(name);
  for (auto& kv : r.headers) {
    if (Lower(kv.first) == n) return &kv.second;
  }
  return nullptr;
}

// Reads one HTTP response from r.fd. Returns 0 or a WinHTTP error.
uint32_t ReadResponse(HttpObj& r) {
  xdr::SockSetRecvTimeout(r.fd, 30);
  std::string buf;
  char tmp[8192];
  size_t hdr_end = std::string::npos;
  while ((hdr_end = buf.find("\r\n\r\n")) == std::string::npos) {
    int64_t n = xdr::SockRecv(r.fd, tmp, sizeof(tmp));
    int e = n < 0 ? xdr::SockErr() : 0;
    if (n < 0 && xdr::SockErrInterrupted(e)) continue;
    if (n <= 0) {
      return (n < 0 && xdr::SockErrTimedOut(e)) ? kErrTimeout : kErrConnection;
    }
    buf.append(tmp, static_cast<size_t>(n));
    if (buf.size() > (1u << 20)) return kErrInvalidResponse;
  }
  std::string head = buf.substr(0, hdr_end);
  std::string rest = buf.substr(hdr_end + 4);
  size_t eol = head.find("\r\n");
  r.status_line = head.substr(0, eol);
  if (r.status_line.compare(0, 5, "HTTP/") != 0) return kErrInvalidResponse;
  size_t sp = r.status_line.find(' ');
  r.status = sp == std::string::npos ? 0 : std::atoi(r.status_line.c_str() + sp + 1);
  r.headers.clear();
  size_t pos = eol == std::string::npos ? head.size() : eol + 2;
  while (pos < head.size()) {
    size_t e = head.find("\r\n", pos);
    if (e == std::string::npos) e = head.size();
    std::string line = head.substr(pos, e - pos);
    size_t c = line.find(':');
    if (c != std::string::npos) {
      std::string v = line.substr(c + 1);
      size_t b = v.find_first_not_of(" \t");
      r.headers.emplace_back(line.substr(0, c),
                             b == std::string::npos ? "" : v.substr(b));
    }
    pos = e + 2;
  }
  r.raw_headers = head + "\r\n\r\n";
  r.body.assign(rest.begin(), rest.end());
  const std::string* te = FindHeader(r, "Transfer-Encoding");
  const std::string* cl = FindHeader(r, "Content-Length");
  auto read_more = [&]() -> bool {
    int64_t n;
    do {
      n = xdr::SockRecv(r.fd, tmp, sizeof(tmp));
    } while (n < 0 && xdr::SockErrInterrupted(xdr::SockErr()));
    if (n <= 0) return false;
    r.body.insert(r.body.end(), tmp, tmp + n);
    return true;
  };
  if (te && Lower(*te).find("chunked") != std::string::npos) {
    // De-chunk into a plain body.
    std::vector<uint8_t> out;
    size_t off = 0;
    for (;;) {
      auto find_crlf = [&](size_t from) -> size_t {
        for (size_t i = from; i + 1 < r.body.size(); ++i) {
          if (r.body[i] == '\r' && r.body[i + 1] == '\n') return i;
        }
        return std::string::npos;
      };
      size_t e;
      while ((e = find_crlf(off)) == std::string::npos) {
        if (!read_more()) return kErrInvalidResponse;
      }
      size_t len = std::strtoul(
          std::string(r.body.begin() + off, r.body.begin() + e).c_str(),
          nullptr, 16);
      off = e + 2;
      while (r.body.size() < off + len + 2) {
        if (!read_more()) return kErrInvalidResponse;
      }
      if (!len) break;
      out.insert(out.end(), r.body.begin() + off, r.body.begin() + off + len);
      off += len + 2;
    }
    r.body = std::move(out);
    r.content_length = static_cast<int64_t>(r.body.size());
  } else if (cl) {
    r.content_length = std::atoll(cl->c_str());
    while (static_cast<int64_t>(r.body.size()) < r.content_length) {
      if (!read_more()) return kErrInvalidResponse;
    }
    r.body.resize(static_cast<size_t>(r.content_length));
  } else {
    while (read_more()) {
    }
    r.content_length = -1;
  }
  r.body_off = 0;
  return 0;
}

}  // namespace

dword_result_t NetDll_XHttpStartup_entry(dword_t caller, dword_t reserved,
                                         dword_t reserved_ptr) {
  xdr::Event("http", "XHttpStartup").Emit();
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpStartup, kNetworking, kImplemented);

dword_result_t NetDll_XHttpShutdown_entry(dword_t caller) { return 1; }
DECLARE_XAM_EXPORT1(NetDll_XHttpShutdown, kNetworking, kImplemented);

dword_result_t NetDll_XHttpOpen_entry(dword_t caller, lpstring_t user_agent,
                                      dword_t access_type, lpstring_t proxy,
                                      lpstring_t proxy_bypass, dword_t flags) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto o = std::make_shared<HttpObj>();
  o->kind = Kind::kSession;
  uint32_t h = NewHandle(o);
  o->session = h;
  xdr::Event("http", "XHttpOpen")
      .Str("user_agent", user_agent ? std::string(user_agent.value()) : "")
      .Hex("flags", flags)
      .Hex("handle", h)
      .Emit();
  return h;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpOpen, kNetworking, kImplemented);

dword_result_t NetDll_XHttpConnect_entry(dword_t caller, dword_t session,
                                         lpstring_t host, dword_t port,
                                         dword_t flags) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto s = Find(session);
  if (!s || s->kind != Kind::kSession || !host) {
    XThread::SetLastError(kErrInvalidHandle);
    return 0;
  }
  auto o = std::make_shared<HttpObj>();
  o->kind = Kind::kConnect;
  o->parent = session;
  o->session = session;
  o->host = std::string(host.value());
  o->secure = (flags & 0x00800000) != 0;
  o->port = static_cast<uint16_t>(port.value() ? port.value() : (o->secure ? 443u : 80u));
  uint32_t h = NewHandle(o);
  xdr::Event("http", "XHttpConnect")
      .Str("host", o->host)
      .Num("port", o->port)
      .Bool("secure", o->secure)
      .Hex("handle", h)
      .Emit();
  return h;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpConnect, kNetworking, kImplemented);

dword_result_t NetDll_XHttpOpenRequest_entry(dword_t caller, dword_t connect,
                                             lpstring_t verb, lpstring_t path,
                                             lpstring_t version,
                                             lpstring_t referrer,
                                             lpvoid_t accept_types,
                                             dword_t flags) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto c = Find(connect);
  if (!c || c->kind != Kind::kConnect) {
    XThread::SetLastError(kErrInvalidHandle);
    return 0;
  }
  auto o = std::make_shared<HttpObj>();
  o->kind = Kind::kRequest;
  o->parent = connect;
  o->session = c->session;
  o->host = c->host;
  o->port = c->port;
  o->secure = c->secure;
  o->verb = verb ? std::string(verb.value()) : "GET";
  o->path = path ? std::string(path.value()) : "/";
  if (o->path.empty() || o->path[0] != '/') o->path = "/" + o->path;
  o->scratch = kernel_memory()->SystemHeapAlloc(16);
  uint32_t h = NewHandle(o);
  bool def = o->port == (o->secure ? 443 : 80);
  o->url = std::string(o->secure ? "https://" : "http://") + o->host +
           (def ? "" : ":" + std::to_string(o->port)) + o->path;
  return h;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpOpenRequest, kNetworking, kImplemented);

dword_result_t NetDll_XHttpSetStatusCallback_entry(dword_t caller,
                                                   dword_t handle,
                                                   dword_t callback,
                                                   dword_t flags,
                                                   dword_t reserved) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto o = Find(handle);
  if (!o) {
    XThread::SetLastError(kErrInvalidHandle);
    return 0xFFFFFFFF;
  }
  uint32_t prev = o->callback;
  o->callback = callback;
  return prev;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpSetStatusCallback, kNetworking,
                    kImplemented);

dword_result_t NetDll_XHttpSendRequest_entry(dword_t caller, dword_t handle,
                                             lpvoid_t headers,
                                             dword_t headers_len,
                                             lpvoid_t optional,
                                             dword_t optional_len,
                                             dword_t total_len,
                                             dword_t context) {
  std::unique_lock<std::mutex> lock(g_mutex);
  auto r = Find(handle);
  if (!r || r->kind != Kind::kRequest) {
    XThread::SetLastError(kErrInvalidHandle);
    return 0;
  }
  r->context = context;
  std::string guest_headers;
  if (headers) {
    const char* h = headers.as<const char*>();
    size_t n = headers_len == 0xFFFFFFFFu ? std::strlen(h)
                                          : static_cast<size_t>(headers_len);
    guest_headers.assign(h, strnlen(h, n));
  }
  if (!guest_headers.empty() &&
      (guest_headers.size() < 2 ||
       guest_headers.compare(guest_headers.size() - 2, 2, "\r\n") != 0)) {
    guest_headers += "\r\n";
  }
  std::string lower = Lower(guest_headers);
  std::string req = r->verb + " " + r->path + " HTTP/1.1\r\n";
  if (lower.find("host:") == std::string::npos) {
    bool def = r->port == (r->secure ? 443 : 80);
    req += "Host: " + r->host + (def ? "" : ":" + std::to_string(r->port)) +
           "\r\n";
  }
  req += guest_headers;
  if (lower.find("content-length:") == std::string::npos &&
      lower.find("transfer-encoding:") == std::string::npos &&
      (total_len || optional_len || r->verb == "POST" || r->verb == "PUT")) {
    req += "Content-Length: " +
           std::to_string(std::max<uint32_t>(total_len, optional_len)) + "\r\n";
  }
  req += "\r\n";
  const uint8_t* opt = optional ? optional.as<const uint8_t*>() : nullptr;
  r->sent_body.assign(opt, opt ? opt + optional_len : opt);
  ++g_request_seq;
  xdr::Event("http", "request")
      .Num("seq", g_request_seq)
      .Str("method", r->verb)
      .Str("url", r->url)
      .Str("host", r->host)
      .Num("port", r->port)
      .Bool("secure", r->secure)
      .Str("headers", guest_headers)
      .Num("total_len", total_len)
      .DataKey("body_hex", opt, optional_len)
      .Emit();
  if (!xdr::Config().stub) {
    QueueError(*r, 5, kErrConnection);  // API_SEND_REQUEST
    return 1;
  }
  if (r->fd != xdr::kNoSock) {
    xdr::SockClose(r->fd);
    r->fd = xdr::kNoSock;
  }
  std::vector<uint8_t> opt_copy(r->sent_body);
  lock.unlock();  // connect + send outside the lock
  xdr::SockFd fd =
      xdr::FunnelTcpOpen(xdr::FakeIpForHost(r->host), r->port, r->host,
                         static_cast<int>(r->handle & 0xFFFF));
  bool ok = fd != xdr::kNoSock && SendAll(fd, req.data(), req.size()) &&
            (opt_copy.empty() || SendAll(fd, opt_copy.data(), opt_copy.size()));
  lock.lock();
  if (fd != xdr::kNoSock) r->fd = fd;
  if (!ok) {
    QueueError(*r, 5, kErrConnection);
    return 1;
  }
  Queue(*r, kStatusSendRequestComplete, 0, 0);
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpSendRequest, kNetworking, kImplemented);

dword_result_t NetDll_XHttpWriteData_entry(dword_t caller, dword_t handle,
                                           lpvoid_t buffer, dword_t len,
                                           lpdword_t written_ptr) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto r = Find(handle);
  if (!r || r->kind != Kind::kRequest || r->fd == xdr::kNoSock) {
    XThread::SetLastError(kErrInvalidHandle);
    return 0;
  }
  const uint8_t* p = buffer.as<const uint8_t*>();
  if (len && !SendAll(r->fd, p, len)) {
    QueueError(*r, 4, kErrConnection);  // API_WRITE_DATA
    return 1;
  }
  if (r->sent_body.size() < 65536) r->sent_body.insert(r->sent_body.end(), p, p + len);
  xe::store_and_swap<uint32_t>(
      kernel_memory()->TranslateVirtual<uint8_t*>(r->scratch), len);
  if (written_ptr) *written_ptr = len.value();
  Queue(*r, kStatusWriteComplete, r->scratch, 4);
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpWriteData, kNetworking, kImplemented);

dword_result_t NetDll_XHttpReceiveResponse_entry(dword_t caller,
                                                 dword_t handle,
                                                 lpvoid_t reserved) {
  std::unique_lock<std::mutex> lock(g_mutex);
  auto r = Find(handle);
  if (!r || r->kind != Kind::kRequest || r->fd == xdr::kNoSock) {
    XThread::SetLastError(kErrInvalidHandle);
    return 0;
  }
  lock.unlock();  // the response is read outside the lock (up to 30 s)
  uint32_t err = ReadResponse(*r);
  lock.lock();
  xdr::Event ev("http", "response");
  ev.Num("seq", g_request_seq)
      .Str("method", r->verb)
      .Str("url", r->url)
      .Str("host", r->host)
      .DataKey("sent_body_hex", r->sent_body.data(), r->sent_body.size())
      .Num("status", r->status)
      .Num("len", static_cast<int64_t>(r->body.size()))
      .Num("error", err)
      .Str("headers", r->raw_headers)
      .DataKey("body_hex", r->body.data(), r->body.size());
  ev.Emit();
  if (err) {
    QueueError(*r, 1, err);  // API_RECEIVE_RESPONSE
    return 1;
  }
  Queue(*r, kStatusHeadersAvailable, 0, 0);
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpReceiveResponse, kNetworking, kImplemented);

dword_result_t NetDll_XHttpQueryHeaders_entry(dword_t caller, dword_t handle,
                                              dword_t info_level,
                                              lpstring_t name, lpvoid_t buffer,
                                              lpdword_t buffer_len,
                                              lpdword_t index) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto r = Find(handle);
  if (!r || r->kind != Kind::kRequest || !r->status) {
    XThread::SetLastError(kErrInvalidHandle);
    return 0;
  }
  const uint32_t level = info_level & 0xFFFF;
  const bool number = (info_level & 0x20000000) != 0;
  bool have = false, is_num = false;
  uint32_t num = 0;
  std::string str;
  switch (level) {
    case 0xFFFE:
    case 19:
      is_num = true;
      have = true;
      num = static_cast<uint32_t>(r->status);
      str = std::to_string(r->status);
      break;
    case 9:
    case 5:
      if (r->content_length >= 0) {
        is_num = true;
        have = true;
        num = static_cast<uint32_t>(r->content_length);
        str = std::to_string(r->content_length);
      }
      break;
    case 21:
    case 22:
      have = true;
      str = r->raw_headers;
      break;
    case 0xFFFF:
      if (name) {
        if (const std::string* v = FindHeader(*r, std::string(name.value()))) {
          have = true;
          str = *v;
          num = static_cast<uint32_t>(std::strtoul(v->c_str(), nullptr, 10));
        }
      }
      break;
    default:
      break;
  }
  static uint32_t logged_levels[16] = {};
  bool seen = false;
  for (auto l : logged_levels) seen |= l == info_level;
  if (!seen) {
    for (auto& l : logged_levels) {
      if (!l) {
        l = info_level;
        break;
      }
    }
    xdr::Event("http", "XHttpQueryHeaders")
        .Hex("info_level", info_level)
        .Bool("answered", have)
        .Str("value", str.substr(0, 64))
        .Emit();
  }
  if (!have) {
    XThread::SetLastError(kErrHeaderNotFound);
    return 0;
  }
  if (number) {
    if (!buffer || !buffer_len || *buffer_len < 4) {
      if (buffer_len) *buffer_len = 4;
      XThread::SetLastError(122);  // ERROR_INSUFFICIENT_BUFFER
      return 0;
    }
    xe::store_and_swap<uint32_t>(buffer.as<uint8_t*>(),
                                 is_num ? num : static_cast<uint32_t>(std::strtoul(str.c_str(), nullptr, 10)));
    *buffer_len = 4;
    return 1;
  }
  if (!buffer_len || !buffer || *buffer_len < str.size() + 1) {
    if (buffer_len) *buffer_len = static_cast<uint32_t>(str.size() + 1);
    XThread::SetLastError(122);
    return 0;
  }
  std::memcpy(buffer.as<char*>(), str.c_str(), str.size() + 1);
  *buffer_len = static_cast<uint32_t>(str.size());
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpQueryHeaders, kNetworking, kImplemented);

dword_result_t NetDll_XHttpReadData_entry(dword_t caller, dword_t handle,
                                          lpvoid_t buffer, dword_t size,
                                          lpdword_t read_ptr) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto r = Find(handle);
  if (!r || r->kind != Kind::kRequest || !r->status) {
    XThread::SetLastError(kErrInvalidHandle);
    return 0;
  }
  size_t left = r->body.size() - r->body_off;
  size_t n = std::min<size_t>(left, size);
  if (n) {
    std::memcpy(buffer.as<uint8_t*>(), r->body.data() + r->body_off, n);
    r->body_off += n;
  }
  if (read_ptr) *read_ptr = static_cast<uint32_t>(n);
  Queue(*r, kStatusReadComplete, buffer.guest_address(),
        static_cast<uint32_t>(n));
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpReadData, kNetworking, kImplemented);

dword_result_t NetDll_XHttpCloseHandle_entry(dword_t caller, dword_t handle) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto o = Find(handle);
  if (!o) {
    XThread::SetLastError(kErrInvalidHandle);
    return 0;
  }
  if (o->fd != xdr::kNoSock) xdr::SockClose(o->fd);
  if (o->scratch) kernel_memory()->SystemHeapFree(o->scratch);
  auto qit = g_queues.find(o->session);
  if (qit != g_queues.end()) {
    auto& q = qit->second;
    q.erase(std::remove_if(q.begin(), q.end(),
                           [&](const Completion& c) { return c.handle == handle; }),
            q.end());
  }
  if (o->kind == Kind::kSession) g_queues.erase(handle);
  g_objs.erase(handle);
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpCloseHandle, kNetworking, kImplemented);

dword_result_t NetDll_XHttpDoWork_entry(dword_t caller, dword_t session,
                                        dword_t timeout_ms) {
  std::deque<Completion> work;
  std::vector<std::pair<uint32_t, uint32_t>> cbs;  // callback, context
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_queues.find(session);
    if (it != g_queues.end()) work.swap(it->second);
    for (auto& c : work) {
      auto o = Find(c.handle);
      cbs.emplace_back(o ? o->callback : 0, o ? o->context : 0);
    }
  }
  auto* thread = XThread::GetCurrentThread();
  for (size_t i = 0; i < work.size(); ++i) {
    const auto& c = work[i];
    if (!cbs[i].first || !thread) continue;
    uint64_t args[] = {c.handle, cbs[i].second, c.status, c.info, c.info_len};
    kernel_state()->processor()->Execute(thread->thread_state(), cbs[i].first,
                                         args, xe::countof(args));
  }
  return 1;
}
DECLARE_XAM_EXPORT2(NetDll_XHttpDoWork, kNetworking, kImplemented,
                    kHighFrequency);

// XHTTP_URL_COMPONENTS (0x3C): +0 size, +4/+8 scheme ptr/len, +C scheme,
// +10/+14 host ptr/len, +18 port (u16), +1C/+20 user, +24/+28 password,
// +2C/+30 path, +34/+38 extra info.
dword_result_t NetDll_XHttpCrackUrl_entry(dword_t caller, lpvoid_t url_ptr,
                                          dword_t url_len, dword_t flags,
                                          lpvoid_t comps) {
  if (!url_ptr || !comps ||
      xe::load_and_swap<uint32_t>(comps.as<uint8_t*>()) != 0x3C) {
    XThread::SetLastError(87);
    return 0;
  }
  const char* u = url_ptr.as<const char*>();
  size_t n = url_len ? static_cast<size_t>(url_len) : std::strlen(u);
  n = strnlen(u, n);
  std::string url(u, n);
  size_t se = url.find("://");
  if (se == std::string::npos) {
    XThread::SetLastError(12006);  // ERROR_WINHTTP_UNRECOGNIZED_SCHEME
    return 0;
  }
  std::string scheme = Lower(url.substr(0, se));
  uint32_t scheme_id = scheme == "https" ? 2 : scheme == "http" ? 1 : 0;
  if (!scheme_id) {
    XThread::SetLastError(12006);
    return 0;
  }
  size_t hs = se + 3;
  size_t he = url.find_first_of(":/?#", hs);
  if (he == std::string::npos) he = n;
  uint16_t port = scheme_id == 2 ? 443 : 80;
  size_t ps = he;
  if (he < n && url[he] == ':') {
    ps = url.find_first_of("/?#", he + 1);
    if (ps == std::string::npos) ps = n;
    port = static_cast<uint16_t>(std::atoi(url.substr(he + 1, ps - he - 1).c_str()));
  }
  size_t qs = url.find_first_of("?#", ps);
  if (qs == std::string::npos) qs = n;
  uint8_t* c = comps.as<uint8_t*>();
  bool insufficient = false;
  auto put = [&](uint32_t off, size_t start, size_t len) {
    uint32_t ptr = xe::load_and_swap<uint32_t>(c + off);
    uint32_t cap = xe::load_and_swap<uint32_t>(c + off + 4);
    if (ptr) {
      if (cap < len + 1) {
        xe::store_and_swap<uint32_t>(c + off + 4, static_cast<uint32_t>(len + 1));
        insufficient = true;
        return;
      }
      char* dst = kernel_memory()->TranslateVirtual<char*>(ptr);
      std::memcpy(dst, u + start, len);
      dst[len] = 0;
      xe::store_and_swap<uint32_t>(c + off + 4, static_cast<uint32_t>(len));
    } else if (cap) {
      xe::store_and_swap<uint32_t>(c + off,
                                   url_ptr.guest_address() + static_cast<uint32_t>(start));
      xe::store_and_swap<uint32_t>(c + off + 4, static_cast<uint32_t>(len));
    }
  };
  put(0x04, 0, se);
  xe::store_and_swap<uint32_t>(c + 0x0C, scheme_id);
  put(0x10, hs, he - hs);
  xe::store_and_swap<uint16_t>(c + 0x18, port);
  put(0x1C, hs, 0);
  put(0x24, hs, 0);
  put(0x2C, ps, qs - ps);
  put(0x34, qs, n - qs);
  xdr::Event("http", "XHttpCrackUrl")
      .Str("url", url)
      .Str("host", url.substr(hs, he - hs))
      .Num("port", port)
      .Bool("ok", !insufficient)
      .Emit();
  if (insufficient) {
    XThread::SetLastError(122);
    return 0;
  }
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpCrackUrl, kNetworking, kImplemented);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

DECLARE_XAM_EMPTY_REGISTER_EXPORTS(XHttp);
