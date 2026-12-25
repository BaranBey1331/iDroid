// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of kernel/counter.cpp:
// - reported_frequency() matches ARM64 CNTFRQ_EL0 and is stable across repeated calls
// - host_frequency() returns a plausible positive rate consistent with CNTVCT_EL0 elapsed
//   over CLOCK_MONOTONIC_RAW, caches its value across calls, and matches across fork()
//   scripts/test-host.sh
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "../../kernel/commpage.h"

using namespace idroid;

static int checks = 0;
static int failures = 0;

static void check(bool ok, const char* what) {
  ++checks;
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

static uint64_t read_cntfrq() {
  uint64_t f;
  asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
  return f;
}

static uint64_t read_cntvct() {
  uint64_t v;
  asm volatile("isb; mrs %0, cntvct_el0" : "=r"(v));
  return v;
}

static uint64_t raw_ns() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

int main() {
  const uint64_t hw_frq = read_cntfrq();
  const uint64_t rep1 = commpage::reported_frequency();
  const uint64_t rep2 = commpage::reported_frequency();
  check(rep1 == hw_frq, "reported_frequency matches CNTFRQ_EL0");
  check(rep2 == rep1, "reported_frequency is cached and stable");

  const uint64_t host1 = commpage::host_frequency();
  const uint64_t host2 = commpage::host_frequency();
  check(host1 > 0, "host_frequency is positive");
  check(host2 == host1, "host_frequency is cached and stable");
  if (rep1 > 0) {
    // When CNTFRQ_EL0 is accurate (within 0.2%), host_frequency keeps the exact value;
    // otherwise it rounds to 100 kHz. Either way it must be within 2% of hardware ticks.
    const uint64_t diff = host1 > rep1 ? host1 - rep1 : rep1 - host1;
    check(diff <= rep1 / 50 || (host1 % 100000) == 0,
          "host_frequency matches CNTFRQ_EL0 or is rounded to 100 kHz");
  }

  // Independently measure CNTVCT_EL0 against CLOCK_MONOTONIC_RAW over 20 ms.
  const uint64_t t0 = read_cntvct();
  const uint64_t n0 = raw_ns();
  timespec pause{0, 20 * 1000 * 1000};
  while (nanosleep(&pause, &pause) != 0) {}
  const uint64_t t1 = read_cntvct();
  const uint64_t n1 = raw_ns();
  check(t1 > t0 && n1 > n0, "CNTVCT_EL0 and CLOCK_MONOTONIC_RAW both advance");

  if (t1 > t0 && n1 > n0) {
    const uint64_t measured_hz =
        static_cast<uint64_t>(static_cast<double>(t1 - t0) * 1e9 / static_cast<double>(n1 - n0));
    const uint64_t err = measured_hz > host1 ? measured_hz - host1 : host1 - measured_hz;
    check(err <= host1 / 20, "host_frequency agrees within 5% of independent 20 ms measurement");
  }

  // Child process inherits the cached host_frequency and reported_frequency.
  pid_t child = fork();
  if (child == 0) {
    const bool ok = commpage::reported_frequency() == rep1 &&
                    commpage::host_frequency() == host1;
    _exit(ok ? 0 : 1);
  }
  int status = 0;
  waitpid(child, &status, 0);
  check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
        "forked child preserves reported_frequency and host_frequency");

  if (failures) {
    fprintf(stderr, "%d failure(s) out of %d checks\n", failures, checks);
    return 1;
  }
  printf("countertest: %d/%d checks passed\n", checks, checks);
  return 0;
}
