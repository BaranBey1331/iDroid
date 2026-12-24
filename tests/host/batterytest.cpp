// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the battery gauge (kernel/battery.cpp): enabled state, wait timeout
// and prompt wakeup on first report, full_charge estimation and independent invalid-
// value guards, IOKit interest notification payload layout, multi-client delivery,
// automatic removal of dead notifiers, and fork isolation in a child process.
//   scripts/test-host.sh
#include <pthread.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "../../kernel/battery.h"
#include "../../kernel/shm.h"

namespace idroid {

bool thread_ending() { return false; }

int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*main)(void*), void* arg) {
  return pthread_create(t, attr, main, arg);
}

void logf(const char*, ...) {}

[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}

struct SentNotice {
  uint64_t notifier;
  uint32_t msg_id;
  std::vector<uint8_t> body;
};

static std::mutex g_ipc_lock;
static std::condition_variable g_ipc_cv;
static uint64_t g_next_notifier = 1;
static bool g_fail_create = false;
static uint64_t g_drop_notifier = 0;
static std::vector<SentNotice> g_sent;
static std::vector<uint64_t> g_cancelled;

namespace ipc {
uint64_t io_interest_create(uint32_t, uint64_t) {
  std::lock_guard<std::mutex> hold(g_ipc_lock);
  if (g_fail_create) return 0;
  return g_next_notifier++;
}
void io_interest_cancel(uint64_t notifier) {
  std::lock_guard<std::mutex> hold(g_ipc_lock);
  g_cancelled.push_back(notifier);
}
bool io_interest_notify(uint64_t notifier, uint32_t msg_id, const void* body, uint32_t len) {
  std::lock_guard<std::mutex> hold(g_ipc_lock);
  if (notifier == g_drop_notifier) return false;
  const auto* p = static_cast<const uint8_t*>(body);
  g_sent.push_back({notifier, msg_id, std::vector<uint8_t>(p, p + len)});
  g_ipc_cv.notify_all();
  return true;
}
}  // namespace ipc

}  // namespace idroid

using namespace idroid;

namespace {

constexpr uint32_t kOSNotificationMessageID = 53;
constexpr uint32_t kIOServiceMessageNotificationType = 160;
constexpr uint32_t kIOPMMessageBatteryStatusHasChanged = 0xe0024100;

struct __attribute__((packed)) InterestBody {
  uint32_t content_size, notification_type;
  uint64_t refs[8];
  uint32_t message;
  uint64_t argument;
};
static_assert(sizeof(InterestBody) == 84);

int g_failures = 0;

void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++g_failures;
  } else {
    printf("ok %s\n", what);
  }
}

bool wait_for_sent(size_t want) {
  std::unique_lock<std::mutex> hold(g_ipc_lock);
  return g_ipc_cv.wait_for(hold, std::chrono::seconds(2), [&] { return g_sent.size() >= want; });
}

void clear_sent() {
  std::lock_guard<std::mutex> hold(g_ipc_lock);
  g_sent.clear();
  g_cancelled.clear();
}

}  // namespace

int main() {
  shm::init();
  battery::init();

  check(!battery::enabled(), "battery starts disabled");
  battery::enable();
  check(battery::enabled(), "enable() marks battery active");

  battery::Report out{};
  int64_t full = -1;
  check(!battery::current(&out, &full), "current() returns false before first report");

  // Past deadline times out immediately without hanging.
  auto past = std::chrono::steady_clock::now() - std::chrono::milliseconds(10);
  check(!battery::wait_for_report_until(past), "wait_for_report_until times out on past deadline");

  // wait_for_report_until wakes promptly on first report (well before the 2s deadline).
  std::atomic<bool> waiter_started{false};
  std::atomic<bool> waited_ok{false};
  std::atomic<int64_t> wait_ms{-1};
  std::thread waiter([&] {
    auto start = std::chrono::steady_clock::now();
    auto deadline = start + std::chrono::seconds(2);
    waiter_started.store(true, std::memory_order_release);
    bool ok = battery::wait_for_report_until(deadline);
    wait_ms.store(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - start)
                      .count(),
                  std::memory_order_release);
    waited_ok.store(ok, std::memory_order_release);
  });
  while (!waiter_started.load(std::memory_order_acquire)) std::this_thread::yield();
  std::this_thread::sleep_for(std::chrono::milliseconds(20));

  battery::Report r1{50, battery::kStatusCharging, 1, 1, 310, 4100, 1200, 2250, 42};
  battery::report(r1);
  waiter.join();
  check(waited_ok.load() && wait_ms.load() < 1000,
        "wait_for_report_until wakes promptly on first report before timeout");

  check(battery::current(&out, &full), "current() succeeds after first report");
  check(out.percent == 50 && out.status == battery::kStatusCharging && out.plugged == 1 &&
            out.voltage == 4100 && out.current == 1200 && out.charge == 2250 && out.cycles == 42,
        "current() returns exact report fields");
  check(full == 4500, "full_charge computed as charge * 100 / percent (4500 mAh)");

  // Test each full_charge guard independently so neither can mask the other.
  battery::Report r_unknown_charge{60, battery::kStatusCharging, 1, 1, 300, 4000, 500, -1, 42};
  battery::report(r_unknown_charge);
  check(battery::current(&out, &full) && out.percent == 60 && full == 4500,
        "unknown charge (-1) with positive percent preserves previous full_charge");

  battery::Report r_zero_charge{60, battery::kStatusCharging, 1, 1, 300, 4000, 500, 0, 42};
  battery::report(r_zero_charge);
  check(battery::current(&out, &full) && out.charge == 0 && full == 4500,
        "zero charge with positive percent preserves previous full_charge");

  battery::Report r_zero_pct{0, 0, 0, 1, 300, 3900, -500, 2000, 42};
  battery::report(r_zero_pct);
  check(battery::current(&out, &full) && out.percent == 0 && full == 4500,
        "zero percent with positive charge preserves previous full_charge");

  // Interest creation failure returns 0 cleanly.
  g_fail_create = true;
  uint64_t refs_a[8] = {11, 22, 33, 44, 55, 66, 77, 88};
  check(battery::add_interest(1, refs_a, 100) == 0, "add_interest returns 0 when notifier creation fails");
  g_fail_create = false;

  // Register two clients at current generation; baseline reading must not fire.
  clear_sent();
  uint64_t refs_b[8] = {101, 102, 103, 104, 105, 106, 107, 108};
  uint64_t n1 = battery::add_interest(1, refs_a, 100);
  uint64_t n2 = battery::add_interest(2, refs_b, 100);
  check(n1 != 0 && n2 != 0 && n1 != n2, "add_interest registers distinct notifiers");
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  {
    std::lock_guard<std::mutex> hold(g_ipc_lock);
    check(g_sent.empty(), "baseline reading does not trigger interest notification");
  }

  // New reading delivers exact 84-byte InterestBody to both clients.
  battery::Report r2{80, battery::kStatusCharging, 1, 1, 320, 4200, 800, 4000, 43};
  battery::report(r2);
  check(wait_for_sent(2), "new reading notifies both registered clients");
  check(battery::current(&out, &full) && full == 5000, "full_charge updates on valid reading (5000 mAh)");

  {
    std::lock_guard<std::mutex> hold(g_ipc_lock);
    bool seen_n1 = false, seen_n2 = false;
    for (const auto& s : g_sent) {
      bool size_ok = s.msg_id == kOSNotificationMessageID && s.body.size() == sizeof(InterestBody);
      check(size_ok, "notification msg_id and 84-byte body size match ABI");
      if (s.body.size() != sizeof(InterestBody)) continue;
      InterestBody body{};
      memcpy(&body, s.body.data(), sizeof body);
      check(body.content_size == 12 && body.notification_type == kIOServiceMessageNotificationType &&
                body.message == kIOPMMessageBatteryStatusHasChanged && body.argument == 0,
            "InterestBody header and IOPM message match");
      if (s.notifier == n1 && memcmp(body.refs, refs_a, sizeof refs_a) == 0) seen_n1 = true;
      if (s.notifier == n2 && memcmp(body.refs, refs_b, sizeof refs_b) == 0) seen_n2 = true;
    }
    check(seen_n1 && seen_n2, "each client receives its own preserved refs[8]");
  }

  // Dead notifier (notify returns false) is automatically dropped while survivor keeps receiving.
  clear_sent();
  {
    std::lock_guard<std::mutex> hold(g_ipc_lock);
    g_drop_notifier = n1;
  }
  battery::Report r3{85, battery::kStatusCharging, 1, 1, 320, 4210, 700, 4250, 43};
  battery::report(r3);
  check(wait_for_sent(1), "surviving client still notified when another returns false");
  std::this_thread::sleep_for(std::chrono::milliseconds(30));

  clear_sent();
  {
    std::lock_guard<std::mutex> hold(g_ipc_lock);
    g_drop_notifier = 0;
  }
  battery::Report r4{90, battery::kStatusCharging, 1, 1, 320, 4220, 600, 4500, 43};
  battery::report(r4);
  check(wait_for_sent(1), "subsequent reading notifies surviving client");
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  {
    std::lock_guard<std::mutex> hold(g_ipc_lock);
    check(g_sent.size() == 1 && g_sent[0].notifier == n2, "dropped client is not notified again");
  }

  // Real fork() isolation: child loses the parent's watcher thread, clears inherited
  // clients via after_fork(true), and receives only its own freshly registered notifier.
  clear_sent();
  fflush(stdout);
  fflush(stderr);
  battery::before_fork();
  pid_t child = fork();
  if (child < 0) {
    battery::after_fork(false);
    check(false, "fork() succeeded for child isolation test");
  } else if (child == 0) {
    battery::after_fork(true);
    uint64_t refs_c[8] = {201, 202, 203, 204, 205, 206, 207, 208};
    uint64_t n3 = battery::add_interest(3, refs_c, 100);
    if (!n3) _exit(2);
    battery::Report r5{100, battery::kStatusFull, 1, 1, 300, 4350, 0, 5000, 43};
    battery::report(r5);
    if (!wait_for_sent(1)) _exit(3);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    std::lock_guard<std::mutex> hold(g_ipc_lock);
    bool ok = g_sent.size() == 1 && g_sent[0].notifier == n3 && g_sent[0].body.size() == sizeof(InterestBody);
    if (ok) {
      InterestBody body{};
      memcpy(&body, g_sent[0].body.data(), sizeof body);
      ok = memcmp(body.refs, refs_c, sizeof refs_c) == 0;
    }
    _exit(ok ? 0 : 4);
  } else {
    battery::after_fork(false);
    int status = 0;
    pid_t wr = waitpid(child, &status, 0);
    check(wr == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "forked child resets clients/watcher and delivers only to its fresh notifier");
    // Synchronize with the parent's detached watcher woken by the child's report(r5).
    check(wait_for_sent(1), "parent watcher observes child's shared report");
    {
      std::lock_guard<std::mutex> hold(g_ipc_lock);
      check(g_sent.size() == 1 && g_sent[0].notifier == n2,
            "parent watcher notifies only its own surviving client");
    }
  }

  if (g_failures) {
    fprintf(stderr, "%d failure(s)\n", g_failures);
    fflush(stdout);
    fflush(stderr);
    _exit(1);
  }
  puts("all battery tests passed");
  fflush(stdout);
  fflush(stderr);
  _exit(0);
}
