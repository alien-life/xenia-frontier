/**
 * XeniaDestiny: a PINE-compatible memory IPC server inside Xenia (DESIGN_PORT.md
 * 2.3 / 3.4, WP2.3). Not part of upstream Xenia.
 *
 * Wire format (RPCS3's PINE, destiny_re/tools/pine.py), integers little-endian:
 *   request: u32 total_len | ops      reply: u32 total_len | u8 status | results
 *   0..3 Read8/16/32/64  (op, u32 addr)            -> value (the guest's number)
 *   4..7 Write8/16/32/64 (op, u32 addr, value)     -> nothing
 *   8 Version, 0xB Title, 0xC TitleID, 0xD UUID, 0xE GameVersion
 *                                                  -> u32 len (incl. NUL), bytes
 *   0xF Status -> u32 0 (running); Status ends a message.
 *   0x40 XDR_CALL, 0x41 XDR_SCRATCH, 0x42 XDR_CALLSTAT: xcall (xdr_xcall.cc,
 *   PLAN.md section 3); each is the only op of its message, the outcome is the
 *   reply's rc field, the batch status stays 0 unless the message is malformed.
 * Any failing op fails the whole batch (status 0xFF); writes before it stay
 * applied, as in RPCS3.
 *
 * Validity: an address below 0x10000 always fails (the client tools' poison
 * range for unmapped symbols). Otherwise both ends of the access must lie in
 * one guest heap and the guest page protection must allow the access
 * (BaseHeap::QueryProtect). The host access itself goes through
 * process_vm_readv / process_vm_writev on our own pid, so a host page that is
 * not accessible fails the op (EFAULT) instead of faulting Xenia.
 * Write policy: the host physical heap is refused, and so are read-only pages of the
 * XEX heap (code, .rdata: Xenia does not invalidate translated code, FINDINGS X92);
 * writable XEX data pages (globals) are allowed (W1). A
 * write into a guest physical heap stores through the physical alias and then
 * triggers the physical write-watch callbacks (as xfile.cc does for file
 * reads), so the GPU caches see the change.
 * Decommitted guest pages keep their protection bits in Xenia's page table
 * (BaseHeap::Decommit clears only the state), so a read of one succeeds with
 * the old contents; the PS3 tools tolerate that.
 */

#include "xenia/xdr_pine.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/logging.h"
#include "xenia/base/mutex.h"
#include "xenia/base/platform.h"
#include "xenia/emulator.h"
#include "xenia/memory.h"
#include "xenia/kernel/xam/xdr_roster.h"  // XeniaDestiny (PLAN_ROSTER)
#include "xenia/kernel/xam/xdr_mp.h"
#include "xenia/cpu/xdr_trace.h"
#include "xenia/xdr_xcall.h"  // XeniaDestiny: xcall ops 0x40-0x42

#if XE_PLATFORM_LINUX
#include <errno.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace xe {
namespace xdr_pine {

#if XE_PLATFORM_LINUX
namespace {

constexpr uint32_t kMinAddr = 0x10000;
constexpr uint32_t kMaxRequest = 650000;
constexpr uint32_t kMaxReply = 450000;
constexpr uint8_t kOpVersion = 0x8, kOpTitle = 0xB, kOpTitleId = 0xC,
                  kOpUuid = 0xD, kOpGameVersion = 0xE, kOpStatus = 0xF;

struct Server {
  Emulator* emulator = nullptr;
  std::string path;
  int listen_fd = -1;
  std::atomic<bool> stopping{false};
  std::thread acceptor;
  std::thread xcall_selftest;
  std::mutex clients_mutex;
  std::vector<int> client_fds;
  std::atomic<int> active_clients{0};
  std::atomic<uint64_t> requests{0};
  std::atomic<uint64_t> failures{0};
  std::atomic<uint64_t> writes{0};
  std::atomic<bool> vm_io{true};
};

Server* g_server = nullptr;

void NoteFailure(Server* s, uint8_t op, uint32_t addr, const char* why) {
  uint64_t n = ++s->failures;
  if (n <= 20 || n == 100 || n == 1000 || n == 10000) {
    XELOGI("XDR: pine op {:X} addr {:08X} failed: {} (#{})", op, addr, why, n);
  }
}

bool HostRead(Server* s, void* dst, const void* src, size_t n) {
  if (s->vm_io) {
    iovec local{dst, n};
    iovec remote{const_cast<void*>(src), n};
    ssize_t r = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    if (r == ssize_t(n)) {
      return true;
    }
    if (r >= 0 || errno == EFAULT) {
      return false;
    }
    s->vm_io = false;
    XELOGW("XDR: pine: process_vm_readv unavailable (errno {}); plain copies",
           errno);
  }
  auto lock = xe::global_critical_region::AcquireDirect();
  std::memcpy(dst, src, n);
  return true;
}

bool HostWrite(Server* s, void* dst, const void* src, size_t n) {
  if (s->vm_io) {
    iovec local{const_cast<void*>(src), n};
    iovec remote{dst, n};
    ssize_t r = process_vm_writev(getpid(), &local, 1, &remote, 1, 0);
    if (r == ssize_t(n)) {
      return true;
    }
    if (r >= 0 || errno == EFAULT) {
      return false;
    }
    s->vm_io = false;
    XELOGW("XDR: pine: process_vm_writev unavailable (errno {}); plain copies",
           errno);
  }
  auto lock = xe::global_critical_region::AcquireDirect();
  std::memcpy(dst, src, n);
  return true;
}

// Host pointer for the guest range [addr, addr + n), or nullptr (why set).
// For a write into a guest physical heap, *physical_heap is set and the
// pointer is the physical alias (not write-watched).
uint8_t* Resolve(Memory* memory, uint32_t addr, uint32_t n, bool write,
                 PhysicalHeap** physical_heap, const char** why) {
  *physical_heap = nullptr;
  if (addr < kMinAddr || uint64_t(addr) + n > 0x100000000ull) {
    *why = "address below 0x10000 or past 4 GB";
    return nullptr;
  }
  uint32_t last = addr + n - 1;
  BaseHeap* heap = memory->LookupHeap(addr);
  if (!heap || heap != memory->LookupHeap(last)) {
    *why = "no guest heap (or the access crosses heaps)";
    return nullptr;
  }
  uint32_t protect_first = 0, protect_last = 0;
  if (!heap->QueryProtect(addr, &protect_first) ||
      !heap->QueryProtect(last, &protect_last)) {
    *why = "page query failed";
    return nullptr;
  }
  uint32_t need = write ? kMemoryProtectWrite : kMemoryProtectRead;
  if (!(protect_first & need) || !(protect_last & need)) {
    *why = write ? "page not writable" : "page not readable";
    return nullptr;
  }
  if (write) {
    switch (heap->heap_type()) {
      case HeapType::kGuestXex:
        // XeniaDestiny (W1 refinement): the XEX loader (xex_module.cc, "Setup memory
        // protection") makes code and read-only data pages read-only and data pages
        // read/write, and the protect check above already required Write: so only
        // data pages (globals) are writable, code still refuses (no JIT invalidation).
        break;
      case HeapType::kHostPhysical:
        *why = "write into the host physical heap refused";
        return nullptr;
      case HeapType::kGuestPhysical: {
        auto ph = static_cast<PhysicalHeap*>(heap);
        uint32_t pa = ph->GetPhysicalAddress(addr);
        if (pa == UINT32_MAX) {
          *why = "no physical address";
          return nullptr;
        }
        *physical_heap = ph;
        return memory->TranslatePhysical<uint8_t*>(pa);
      }
      default:
        break;
    }
  }
  return memory->TranslateVirtual<uint8_t*>(addr);
}

void PutU32(std::vector<uint8_t>& out, uint32_t v) {
  for (int i = 0; i < 4; ++i) {
    out.push_back(uint8_t(v >> (8 * i)));
  }
}

void PutU64(std::vector<uint8_t>& out, uint64_t v) {
  for (int i = 0; i < 8; ++i) {
    out.push_back(uint8_t(v >> (8 * i)));
  }
}

void PutString(std::vector<uint8_t>& out, const std::string& s) {
  PutU32(out, uint32_t(s.size() + 1));
  out.insert(out.end(), s.begin(), s.end());
  out.push_back(0);
}

struct PendingTrigger {
  PhysicalHeap* heap;
  uint32_t address;
  uint32_t length;
};

// One request body (without its length word) -> reply body (status + results).
std::vector<uint8_t> Handle(Server* s, const uint8_t* body, size_t size) {
  ++s->requests;
  Memory* memory = s->emulator->memory();
  std::vector<uint8_t> out;
  out.push_back(0);
  std::vector<PendingTrigger> triggers;
  bool ok = true;
  size_t i = 0;
  while (ok && i < size) {
    uint8_t op = body[i];
    if (op <= 7) {
      bool write = op >= 4;
      uint32_t n = 1u << (op & 3);
      if (i + 5 + (write ? n : 0) > size) {
        NoteFailure(s, op, 0, "truncated op");
        ok = false;
        break;
      }
      uint32_t addr;
      std::memcpy(&addr, body + i + 1, 4);  // little-endian host
      PhysicalHeap* ph = nullptr;
      const char* why = "";
      uint8_t* host = Resolve(memory, addr, n, write, &ph, &why);
      if (!host) {
        NoteFailure(s, op, addr, why);
        ok = false;
        break;
      }
      uint8_t bytes[8];
      if (write) {
        // the value arrives as a little-endian number; the guest is big-endian
        for (uint32_t k = 0; k < n; ++k) {
          bytes[k] = body[i + 5 + (n - 1 - k)];
        }
        if (!HostWrite(s, host, bytes, n)) {
          NoteFailure(s, op, addr, "host write failed (EFAULT)");
          ok = false;
          break;
        }
        ++s->writes;
        if (ph) {
          triggers.push_back({ph, addr, n});
        }
        i += 5 + n;
      } else {
        if (!HostRead(s, bytes, host, n)) {
          NoteFailure(s, op, addr, "host read failed (EFAULT)");
          ok = false;
          break;
        }
        for (uint32_t k = 0; k < n; ++k) {
          out.push_back(bytes[n - 1 - k]);
        }
        i += 5;
      }
    } else if (op == kOpVersion || op == kOpTitle || op == kOpTitleId ||
               op == kOpUuid || op == kOpGameVersion) {
      std::string v;
      switch (op) {
        case kOpVersion:
          v = "xenia-xdr pine 1 (" __DATE__ " " __TIME__ ")";
          break;
        case kOpTitle:
          v = s->emulator->title_name();
          if (v.empty()) {
            v = "Destiny";
          }
          break;
        case kOpTitleId:
          v = fmt::format("{:08X}", s->emulator->title_id());
          break;
        case kOpGameVersion:
          v = s->emulator->title_version();
          break;
        default:
          break;
      }
      PutString(out, v);
      i += 1;
    } else if (op >= 0x40 && op <= 0x43) {
      // XeniaDestiny: xcall. The op must be alone in its message.
      if (op == 0x43) {
        // XDR_SAFEWRITE: validate every entry, then store them all at one safe point.
        struct Ent { uint32_t addr, len; size_t off; };
        std::vector<Ent> ents;
        uint32_t timeout_ms = 0, count = 0;
        bool parsed = i == 0 && size >= 9 && size <= 16384;
        if (parsed) {
          std::memcpy(&timeout_ms, body + 1, 4);
          std::memcpy(&count, body + 5, 4);
          parsed = count >= 1 && count <= 64;
        }
        size_t at = 9;
        for (uint32_t k = 0; parsed && k < count; ++k) {
          Ent en;
          if (at + 8 > size) { parsed = false; break; }
          std::memcpy(&en.addr, body + at, 4);
          std::memcpy(&en.len, body + at + 4, 4);
          at += 8;
          if (en.len < 1 || en.len > 256 || at + en.len > size) { parsed = false; break; }
          en.off = at;
          at += en.len;
          ents.push_back(en);
        }
        if (!parsed || at != size) {
          NoteFailure(s, op, 0, "safewrite malformed");
          ok = false;
          break;
        }
        uint32_t rc = 0, failed = 0xFFFFFFFF, wait_ms = 0;
        for (uint32_t k = 0; k < count; ++k) {
          PhysicalHeap* ph = nullptr;
          const char* why = "";
          if (!Resolve(memory, ents[k].addr, ents[k].len, true, &ph, &why)) {
            NoteFailure(s, op, ents[k].addr, why);
            rc = xdr_xcall::kRcBadWrite;
            failed = k;
            break;
          }
        }
        if (timeout_ms < 1 || timeout_ms > 10000) {
          rc = xdr_xcall::kRcMalformed;
          failed = 0xFFFFFFFF;
        }
        if (rc == 0) {
          std::vector<uint8_t> data(body, body + size);
          xdr_xcall::CallResult rs;
          xdr_xcall::SubmitWork(
              [s, memory, ents, data]() {
                std::vector<PendingTrigger> trig;
                for (const auto& en : ents) {
                  PhysicalHeap* ph = nullptr;
                  const char* why = "";
                  uint8_t* host = Resolve(memory, en.addr, en.len, true, &ph, &why);
                  if (!host || !HostWrite(s, host, data.data() + en.off, en.len)) {
                    NoteFailure(s, 0x43, en.addr, "write failed at the safe point");
                    continue;
                  }
                  ++s->writes;
                  if (ph) {
                    trig.push_back({ph, en.addr, en.len});
                  }
                }
                for (const auto& t : trig) {
                  t.heap->TriggerCallbacks(xe::global_critical_region::AcquireDirect(),
                                           t.address, t.length, true, true);
                }
              },
              timeout_ms, &rs);
          rc = rs.rc;
          wait_ms = rs.wait_ms;
        }
        PutU32(out, rc);
        PutU32(out, wait_ms);
        PutU32(out, failed);
        break;
      }
      size_t want = (op == 0x40) ? 109 : 1;
      if (i != 0 || size != want) {
        NoteFailure(s, op, 0, "xcall op malformed (not alone / wrong length)");
        ok = false;
        break;
      }
      if (op == 0x40) {
        xdr_xcall::CallRequest rq;
        const uint8_t* p = body + 1;
        std::memcpy(&rq.target, p, 4);
        std::memcpy(&rq.flags, p + 4, 4);
        std::memcpy(&rq.timeout_ms, p + 8, 4);
        std::memcpy(rq.gpr, p + 12, 64);
        std::memcpy(rq.fpr, p + 76, 32);
        xdr_xcall::CallResult rs;
        xdr_xcall::Submit(rq, &rs);
        PutU32(out, rs.rc);
        PutU64(out, rs.r3);
        uint64_t fbits;
        std::memcpy(&fbits, &rs.f1, 8);
        PutU64(out, fbits);
        PutU32(out, rs.wait_ms);
        PutU32(out, rs.exec_us);
      } else if (op == 0x41) {
        uint32_t rc, base, sz;
        xdr_xcall::GetScratch(&rc, &base, &sz);
        PutU32(out, rc);
        PutU32(out, base);
        PutU32(out, sz);
      } else {
        uint32_t st[6];
        xdr_xcall::GetStat(st);
        for (uint32_t v : st) {
          PutU32(out, v);
        }
      }
      break;
    } else if (op == kOpStatus) {
      PutU32(out, 0);
      break;  // Status ends a message (RPCS3's server skips 4 bytes after it)
    } else {
      NoteFailure(s, op, 0, "unknown op");
      ok = false;
    }
    if (out.size() > kMaxReply) {
      NoteFailure(s, op, 0, "reply too long");
      ok = false;
    }
  }
  for (const auto& t : triggers) {
    t.heap->TriggerCallbacks(xe::global_critical_region::AcquireDirect(),
                             t.address, t.length, true, true);
  }
  if (!ok) {
    return std::vector<uint8_t>{0xFF};
  }
  return out;
}

bool RecvAll(int fd, uint8_t* buf, size_t n) {
  size_t got = 0;
  while (got < n) {
    ssize_t r = recv(fd, buf + got, n - got, 0);
    if (r <= 0) {
      if (r < 0 && errno == EINTR) {
        continue;
      }
      return false;
    }
    got += size_t(r);
  }
  return true;
}

bool SendAll(int fd, const uint8_t* buf, size_t n) {
  size_t sent = 0;
  while (sent < n) {
    ssize_t r = send(fd, buf + sent, n - sent, MSG_NOSIGNAL);
    if (r <= 0) {
      if (r < 0 && errno == EINTR) {
        continue;
      }
      return false;
    }
    sent += size_t(r);
  }
  return true;
}

void ServeClient(Server* s, int fd) {
  std::vector<uint8_t> body;
  while (!s->stopping) {
    uint8_t hdr[4];
    if (!RecvAll(fd, hdr, 4)) {
      break;
    }
    uint32_t total;
    std::memcpy(&total, hdr, 4);
    if (total < 4 || total > kMaxRequest) {
      break;
    }
    body.resize(total - 4);
    if (!RecvAll(fd, body.data(), body.size())) {
      break;
    }
    std::vector<uint8_t> reply = Handle(s, body.data(), body.size());
    std::vector<uint8_t> msg;
    msg.reserve(reply.size() + 4);
    PutU32(msg, uint32_t(reply.size() + 4));
    msg.insert(msg.end(), reply.begin(), reply.end());
    if (!SendAll(fd, msg.data(), msg.size())) {
      break;
    }
  }
  {
    std::lock_guard<std::mutex> lock(s->clients_mutex);
    for (auto it = s->client_fds.begin(); it != s->client_fds.end(); ++it) {
      if (*it == fd) {
        s->client_fds.erase(it);
        break;
      }
    }
    close(fd);
  }
  --s->active_clients;
}

void AcceptLoop(Server* s) {
  while (!s->stopping) {
    pollfd p{s->listen_fd, POLLIN, 0};
    int r = poll(&p, 1, 200);
    xdr_xcall::Tick();  // XeniaDestiny: xcall counter line every 10 s
    if (r <= 0 || !(p.revents & POLLIN)) {
      continue;
    }
    int fd = accept(s->listen_fd, nullptr, nullptr);
    if (fd < 0) {
      continue;
    }
    std::lock_guard<std::mutex> lock(s->clients_mutex);
    s->client_fds.push_back(fd);
    ++s->active_clients;
    std::thread(ServeClient, s, fd).detach();
  }
}

// ---- self-test (XDR_PINE_SELFTEST=1) ----------------------------------------
std::vector<uint8_t> Xfer(int fd, const std::vector<uint8_t>& ops) {
  std::vector<uint8_t> msg;
  PutU32(msg, uint32_t(ops.size() + 4));
  msg.insert(msg.end(), ops.begin(), ops.end());
  if (!SendAll(fd, msg.data(), msg.size())) {
    return {};
  }
  uint8_t hdr[4];
  if (!RecvAll(fd, hdr, 4)) {
    return {};
  }
  uint32_t total;
  std::memcpy(&total, hdr, 4);
  if (total < 5) {
    return {};
  }
  std::vector<uint8_t> rep(total - 4);
  if (!RecvAll(fd, rep.data(), rep.size())) {
    return {};
  }
  return rep;
}

void OpAddr(std::vector<uint8_t>& ops, uint8_t op, uint32_t addr) {
  ops.push_back(op);
  PutU32(ops, addr);
}

uint32_t ReplyU32(const std::vector<uint8_t>& rep, size_t at) {
  uint32_t v = 0;
  if (rep.size() >= at + 4) {
    std::memcpy(&v, rep.data() + at, 4);
  }
  return v;
}

std::atomic<int> g_selftest_fired{0};

std::pair<uint32_t, uint32_t> SelfTestCallback(void*, uint32_t, uint32_t,
                                               bool) {
  ++g_selftest_fired;
  return {0, UINT32_MAX};
}

void SelfTest(Server* s) {
  Memory* memory = s->emulator->memory();
  std::vector<std::string> fails;
  int checks = 0;
  auto check = [&fails, &checks](bool cond, const char* what) {
    ++checks;
    if (!cond) {
      fails.push_back(what);
    }
  };
  uint32_t va = memory->SystemHeapAlloc(4096, 4096, kSystemHeapVirtual);
  BaseHeap* pheap = memory->LookupHeapByType(true, 64 * 1024);
  uint32_t pva = 0;
  bool palloc = pheap->Alloc(
      0x10000, 0x10000, kMemoryAllocationReserve | kMemoryAllocationCommit,
      kMemoryProtectRead | kMemoryProtectWrite, false, &pva);
  check(va != 0, "virtual page allocated");
  check(palloc, "physical page allocated");
  void* cb = memory->RegisterPhysicalMemoryInvalidationCallback(
      SelfTestCallback, nullptr);
  uint32_t pa = palloc ? static_cast<PhysicalHeap*>(pheap)->GetPhysicalAddress(pva)
                       : 0;
  if (palloc) {
    memory->EnablePhysicalMemoryAccessCallbacks(pa, 0x1000, true, false);
  }
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  sockaddr_un sa{};
  sa.sun_family = AF_UNIX;
  std::strncpy(sa.sun_path, s->path.c_str(), sizeof(sa.sun_path) - 1);
  bool connected =
      fd >= 0 && connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) == 0;
  check(connected, "connect to own socket");
  if (connected && va && palloc) {
    // 1. virtual page: w32 then r32 / r8 / r64, and the guest byte order
    std::vector<uint8_t> ops;
    OpAddr(ops, 6, va);
    PutU32(ops, 0x11223344);
    auto rep = Xfer(fd, ops);
    check(rep.size() == 1 && rep[0] == 0, "w32 virtual ok");
    const uint8_t* g = memory->TranslateVirtual<const uint8_t*>(va);
    check(g[0] == 0x11 && g[1] == 0x22 && g[2] == 0x33 && g[3] == 0x44,
          "guest bytes big-endian");
    ops.clear();
    OpAddr(ops, 2, va);
    OpAddr(ops, 0, va);
    rep = Xfer(fd, ops);
    check(rep.size() == 6 && rep[0] == 0 && ReplyU32(rep, 1) == 0x11223344 &&
              rep[5] == 0x11,
          "r32 / r8 virtual read back");
    // 2. physical page: the write fires the write-watch callback
    int before = g_selftest_fired;
    ops.clear();
    OpAddr(ops, 6, pva);
    PutU32(ops, 0xA5A5F00D);
    rep = Xfer(fd, ops);
    check(rep.size() == 1 && rep[0] == 0, "w32 physical ok");
    check(g_selftest_fired > before, "physical write fired the write-watch");
    ops.clear();
    OpAddr(ops, 2, pva);
    rep = Xfer(fd, ops);
    check(rep.size() == 5 && rep[0] == 0 && ReplyU32(rep, 1) == 0xA5A5F00D,
          "r32 physical read back");
    // 3. a write into the XEX heap is refused
    ops.clear();
    OpAddr(ops, 6, 0x82000000);
    PutU32(ops, 0);
    rep = Xfer(fd, ops);
    check(rep.size() == 1 && rep[0] == 0xFF, "w32 0x82000000 refused");
    // 4. a read at 0x100 fails, and fails a whole batch
    ops.clear();
    OpAddr(ops, 2, 0x100);
    rep = Xfer(fd, ops);
    check(rep.size() == 1 && rep[0] == 0xFF, "r32 0x100 fails");
    ops.clear();
    OpAddr(ops, 2, va);
    OpAddr(ops, 2, 0x100);
    rep = Xfer(fd, ops);
    check(rep.size() == 1 && rep[0] == 0xFF, "batch with 0x100 fails whole");
    // 5. strings and Status
    ops.clear();
    ops.push_back(kOpVersion);
    ops.push_back(kOpStatus);
    rep = Xfer(fd, ops);
    check(rep.size() > 9 && rep[0] == 0, "Version + Status");
  }
  if (fd >= 0) {
    close(fd);
  }
  memory->UnregisterPhysicalMemoryInvalidationCallback(cb);
  if (palloc) {
    pheap->Release(pva);
  }
  if (va) {
    memory->SystemHeapFree(va);
  }
  if (fails.empty()) {
    XELOGI("XDR: pine selftest {} checks PASS (process_vm io {})", checks,
           s->vm_io ? "on" : "off");
  } else {
    std::string all;
    for (const auto& f : fails) {
      all += (all.empty() ? "" : "; ") + f;
    }
    XELOGE("XDR: pine selftest FAIL ({} of {} checks): {}", fails.size(),
           checks, all);
  }
}

// ---- xcall self-test (XDR_PINE_SELFTEST=1): runs on its own thread because the
// calls only complete at the game's first safe point (the hooked export). ----
struct XcallReply {
  bool ok = false;
  uint32_t rc = 0xFFFF;
  uint64_t r3 = 0;
  double f1 = 0;
  uint32_t wait_ms = 0, exec_us = 0;
};

XcallReply XcallOp(int fd, uint32_t target, uint32_t flags, uint32_t timeout_ms,
                   const uint64_t gpr[8], const double fpr[4]) {
  std::vector<uint8_t> ops;
  ops.push_back(0x40);
  PutU32(ops, target);
  PutU32(ops, flags);
  PutU32(ops, timeout_ms);
  for (int i = 0; i < 8; ++i) {
    PutU64(ops, gpr[i]);
  }
  for (int i = 0; i < 4; ++i) {
    uint64_t b;
    std::memcpy(&b, &fpr[i], 8);
    PutU64(ops, b);
  }
  auto rep = Xfer(fd, ops);
  XcallReply r;
  if (rep.size() != 29 || rep[0] != 0) {
    return r;
  }
  r.ok = true;
  std::memcpy(&r.rc, &rep[1], 4);
  std::memcpy(&r.r3, &rep[5], 8);
  std::memcpy(&r.f1, &rep[13], 8);
  std::memcpy(&r.wait_ms, &rep[21], 4);
  std::memcpy(&r.exec_us, &rep[25], 4);
  return r;
}

void XcallSelfTest(Server* s) {
  std::vector<std::string> fails;
  int checks = 0;
  auto check = [&fails, &checks](bool cond, const char* what) {
    ++checks;
    if (!cond) {
      fails.push_back(what);
    }
  };
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  sockaddr_un sa{};
  sa.sun_family = AF_UNIX;
  std::strncpy(sa.sun_path, s->path.c_str(), sizeof(sa.sun_path) - 1);
  bool connected =
      fd >= 0 && connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) == 0;
  check(connected, "xcall: connect to own socket");
  uint32_t stat[7] = {0};
  bool have_sp = false;
  if (connected) {
    // wait (up to 900 s) for the first safe point
    for (int k = 0; k < 9000 && !s->stopping; ++k) {
      std::vector<uint8_t> ops{0x42};
      auto rep = Xfer(fd, ops);
      if (rep.size() == 25 && rep[0] == 0) {
        for (int j = 0; j < 6; ++j) {
          stat[j] = ReplyU32(rep, 1 + 4 * j);
        }
        if (stat[1] > 0 && stat[2] != 0) {
          have_sp = true;
          break;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }
  check(have_sp, "xcall: a safe point was seen");
  if (have_sp) {
    std::vector<uint8_t> ops{0x41};
    auto rep = Xfer(fd, ops);
    uint32_t rc = ReplyU32(rep, 1), base = ReplyU32(rep, 5), size = ReplyU32(rep, 9);
    check(rep.size() == 13 && rep[0] == 0 && rc == 0 && size >= 65536 &&
              (base & 15) == 0,
          "xcall: scratch >= 64 KB, 16-byte aligned");
    // strings "ABCDEFGH" / "ABCDEFGZ" written over PINE into the scratch area
    const char* a = "ABCDEFGH";
    const char* b = "ABCDEFGZ";
    ops.clear();
    for (int k = 0; k < 9; ++k) {
      OpAddr(ops, 4, base + k);
      ops.push_back(uint8_t(a[k]));
    }
    for (int k = 0; k < 9; ++k) {
      OpAddr(ops, 4, base + 0x40 + k);
      ops.push_back(uint8_t(b[k]));
    }
    rep = Xfer(fd, ops);
    check(rep.size() == 1 && rep[0] == 0, "xcall: strings written into scratch");
    uint64_t trace0 = xe::cpu::xdr_trace::Hits(0x83127F40);
    uint64_t g[8] = {base, base + 0x40, 8, 0, 0, 0, 0, 0};
    double f[4] = {0, 0, 0, 0};
    auto r = XcallOp(fd, 0x83127F40, 0, 5000, g, f);  // CRT strncmp
    check(r.ok && r.rc == 0 && uint32_t(r.r3) == uint32_t(0x48 - 0x5A),
          "xcall: strncmp('ABCDEFGH','ABCDEFGZ',8) == 'H'-'Z'");
    XELOGI("XDR: xcall selftest strncmp rc {} r3 {:016X} wait {} ms exec {} us",
           r.rc, r.r3, r.wait_ms, r.exec_us);
    g[2] = 7;
    r = XcallOp(fd, 0x83127F40, 0, 5000, g, f);
    check(r.ok && r.rc == 0 && uint32_t(r.r3) == 0, "xcall: strncmp n=7 == 0");
    double f2[4] = {1.5, 2.25, 0, 0};
    uint64_t g0[8] = {0};
    r = XcallOp(fd, 0x8319D430, 0, 5000, g0, f2);  // fadds f1, f1, f2
    check(r.ok && r.rc == 0 && r.f1 == 3.75, "xcall: fadds 1.5 + 2.25 == 3.75");
    r = XcallOp(fd, 0x10000000, 0, 1000, g0, f2);
    check(r.ok && r.rc == 1, "xcall: target outside the image refused (rc 1)");
    r = XcallOp(fd, 0x8319D430, 0, 0, g0, f2);
    check(r.ok && r.rc == 5, "xcall: timeout 0 is malformed (rc 5)");
    r = XcallOp(fd, 0x8319D430, 4, 1000, g0, f2);
    check(r.ok && r.rc == 5, "xcall: unknown flag bit is malformed (rc 5)");
    // guards: u32 at base+0x100 is 0xDEADBEEF (written by the safewrite check below); use base+0x40 ('ABCD' = 0x41424344)
    uint64_t gg1[8] = {base, base + 0x40, 7, 0, 0, 0, base + 0x40, 0x41424344};
    r = XcallOp(fd, 0x83127F40, 1, 5000, gg1, f);
    check(r.ok && r.rc == 0 && uint32_t(r.r3) == 0, "xcall: guard == V passes, call runs");
    gg1[7] = 0x41424345;
    r = XcallOp(fd, 0x83127F40, 1, 5000, gg1, f);
    check(r.ok && r.rc == 8 && r.r3 == 0x41424344, "xcall: guard == V fails: rc 8, r3 = value read");
    r = XcallOp(fd, 0x83127F40, 3, 5000, gg1, f);
    check(r.ok && r.rc == 0, "xcall: guard != 0 passes");
    gg1[6] = base + 0x3F0;
    r = XcallOp(fd, 0x83127F40, 3, 5000, gg1, f);
    check(r.ok && r.rc == 8 && r.r3 == 0, "xcall: guard != 0 fails on a zero word");
    // 0x40 combined with another op: the whole message fails
    ops.assign(1, 0x42);
    OpAddr(ops, 2, base);
    rep = Xfer(fd, ops);
    check(rep.size() == 1 && rep[0] == 0xFF, "xcall: 0x42 + read in one message fails");
    // XDR_SAFEWRITE: two entries into scratch at one safe point, read back; a bad entry writes nothing
    {
      std::vector<uint8_t> w;
      w.push_back(0x43);
      PutU32(w, 5000);
      PutU32(w, 2);
      PutU32(w, base + 0x100);
      PutU32(w, 4);
      for (uint8_t v : {0xDE, 0xAD, 0xBE, 0xEF}) w.push_back(v);
      PutU32(w, base + 0x200);
      PutU32(w, 2);
      w.push_back(0x12);
      w.push_back(0x34);
      rep = Xfer(fd, w);
      check(rep.size() == 13 && rep[0] == 0 && ReplyU32(rep, 1) == 0 &&
                ReplyU32(rep, 9) == 0xFFFFFFFF,
            "xcall: safewrite 2 entries rc 0");
      ops.clear();
      OpAddr(ops, 2, base + 0x100);
      OpAddr(ops, 1, base + 0x200);
      rep = Xfer(fd, ops);
      check(rep.size() == 7 && rep[0] == 0 && ReplyU32(rep, 1) == 0xDEADBEEF &&
                rep[5] == 0x34 && rep[6] == 0x12,
            "xcall: safewrite bytes read back in guest order");
      w.clear();
      w.push_back(0x43);
      PutU32(w, 1000);
      PutU32(w, 2);
      PutU32(w, base + 0x300);
      PutU32(w, 1);
      w.push_back(0x77);
      PutU32(w, 0x82000000);  // XEX heap: refused
      PutU32(w, 1);
      w.push_back(0x77);
      rep = Xfer(fd, w);
      check(rep.size() == 13 && ReplyU32(rep, 1) == 7 && ReplyU32(rep, 9) == 1,
            "xcall: safewrite with a XEX-heap entry: rc 7, failed_index 1");
      ops.clear();
      OpAddr(ops, 0, base + 0x300);
      rep = Xfer(fd, ops);
      check(rep.size() == 2 && rep[1] == 0, "xcall: nothing written by the failed safewrite");
    }
    // five calls in a row come back in order with their own results
    bool seq_ok = true;
    for (uint64_t n = 1; n <= 5; ++n) {
      uint64_t gg[8] = {base, base + 0x40, n, 0, 0, 0, 0, 0};
      auto q = XcallOp(fd, 0x83127F40, 0, 5000, gg, f);
      bool want_zero = n <= 7;
      seq_ok = seq_ok && q.ok && q.rc == 0 && (uint32_t(q.r3) == 0) == want_zero;
    }
    check(seq_ok, "xcall: five calls in a row");
    // XDR_TRACE_ADDRS hook (the self-test traces strncmp): 2 + 2 guarded passes + 5 calls
    check(xe::cpu::xdr_trace::Hits(0x83127F40) >= trace0 + 9, "trace hook fired for every strncmp call");
    ops.assign(1, 0x42);
    rep = Xfer(fd, ops);
    check(rep.size() == 25 && rep[0] == 0 && ReplyU32(rep, 13) >= 9,
          "xcall: CALLSTAT calls_done >= 9");
  }
  if (fd >= 0) {
    close(fd);
  }
  if (fails.empty()) {
    XELOGI("XDR: xcall selftest {} checks PASS", checks);
  } else {
    std::string all;
    for (const auto& f : fails) {
      all += (all.empty() ? "" : "; ") + f;
    }
    XELOGE("XDR: xcall selftest FAIL ({} of {} checks): {}", fails.size(), checks,
           all);
  }
}

}  // namespace

void StartFromEnv(Emulator* emulator) {
  const char* path = std::getenv("XDR_PINE_SOCK");
  if (!path || !*path || g_server) {
    return;
  }
  auto s = new Server();
  s->emulator = emulator;
  s->path = path;
  sockaddr_un sa{};
  sa.sun_family = AF_UNIX;
  if (s->path.size() >= sizeof(sa.sun_path)) {
    XELOGE("XDR: pine: socket path too long: {}", s->path);
    delete s;
    return;
  }
  std::strncpy(sa.sun_path, s->path.c_str(), sizeof(sa.sun_path) - 1);
  unlink(s->path.c_str());
  s->listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (s->listen_fd < 0 ||
      bind(s->listen_fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0 ||
      listen(s->listen_fd, 8) != 0) {
    XELOGE("XDR: pine: cannot listen on {} (errno {})", s->path, errno);
    if (s->listen_fd >= 0) {
      close(s->listen_fd);
    }
    delete s;
    return;
  }
  chmod(s->path.c_str(), 0666);
  g_server = s;
  s->acceptor = std::thread(AcceptLoop, s);
  XELOGI("XDR: pine listening {} (read/write; XEX heap writes refused)",
         s->path);
  xdr_xcall::Enable(emulator);  // XeniaDestiny: xcall (scratch area, safe-point hook)
  if (const char* st = std::getenv("XDR_PINE_SELFTEST"); st && *st == '1') {
    SelfTest(s);
    xe::kernel::xam::xdr::mp::SelfTest();  // XeniaDestiny: PLAN_MP360 pieces
    xe::kernel::xam::xdr::roster::SelfTest();  // XeniaDestiny: PLAN_ROSTER X1 / X2
    s->xcall_selftest = std::thread(XcallSelfTest, s);
  }
}

void Stop() {
  Server* s = g_server;
  if (!s) {
    return;
  }
  g_server = nullptr;
  s->stopping = true;
  xdr_xcall::Disable();
  if (s->acceptor.joinable()) {
    s->acceptor.join();
  }
  close(s->listen_fd);
  {
    std::lock_guard<std::mutex> lock(s->clients_mutex);
    for (int fd : s->client_fds) {
      shutdown(fd, SHUT_RDWR);
    }
  }
  if (s->xcall_selftest.joinable()) {
    s->xcall_selftest.join();  // its socket is shut down: its reads fail fast
  }
  for (int i = 0; i < 200 && s->active_clients > 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  unlink(s->path.c_str());
  XELOGI("XDR: pine stopped after {} requests ({} failed, {} writes)",
         uint64_t(s->requests), uint64_t(s->failures), uint64_t(s->writes));
  if (s->active_clients == 0) {
    delete s;  // else a client thread still runs: leave the object (exit is near)
  }
}

#else  // !XE_PLATFORM_LINUX

void StartFromEnv(Emulator*) {}
void Stop() {}

#endif  // XE_PLATFORM_LINUX

}  // namespace xdr_pine
}  // namespace xe
