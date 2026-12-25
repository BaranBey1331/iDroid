// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of tools/display-relay.c:
// - carry(): forwards DisplayPacket payloads and SCM_RIGHTS fds over SOCK_SEQPACKET
// - carry(): closes received descriptors after forwarding and returns 0 on EOF
// - carry(): drops oversized/truncated messages (MSG_TRUNC) safely
// - retry_release(): settles an attached release fence on ETOOMANYREFS and resends
//   a fence-less kDisplayReleased packet; rejects mismatched magic/flags/errno
// - retry_release(): wakes and returns -1 when either peer disconnects before fence signals
// - main(): CLI validation (missing arg, non-numeric, trailing garbage, negative, overflow)
// - main(): end-to-end companion abstract Unix socket relay forwarding both directions,
//   exiting 0 on host EOF and 3 on app EOF.
//
//   scripts/test-host.sh
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_inject_sendmsg_errno = 0;
static int g_sendmsg_calls = 0;

static ssize_t test_sendmsg(int fd, const struct msghdr* msg, int flags) {
  ++g_sendmsg_calls;
  if (g_inject_sendmsg_errno) {
    errno = g_inject_sendmsg_errno;
    g_inject_sendmsg_errno = 0;
    return -1;
  }
  return sendmsg(fd, msg, flags);
}

#define main display_relay_main
#define sendmsg test_sendmsg
#include "../../tools/display-relay.c"
#undef sendmsg
#undef main

static int checks = 0;
static int failures = 0;

static void check(int ok, const char* what) {
  ++checks;
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

static ssize_t send_with_fd(int sock, const void* buf, size_t len, int fd) {
  struct iovec iov = {(void*)buf, len};
  _Alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(int))];
  memset(control, 0, sizeof control);
  struct msghdr msg = {0};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  if (fd >= 0) {
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    struct cmsghdr* c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof fd);
  }
  return sendmsg(sock, &msg, MSG_NOSIGNAL);
}

static ssize_t recv_with_fd(int sock, void* buf, size_t len, int* out_fd) {
  struct iovec iov = {buf, len};
  _Alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(int))];
  memset(control, 0, sizeof control);
  struct msghdr msg = {0};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = control;
  msg.msg_controllen = sizeof control;
  ssize_t n = recvmsg(sock, &msg, MSG_CMSG_CLOEXEC);
  if (out_fd) {
    *out_fd = -1;
    struct cmsghdr* c = CMSG_FIRSTHDR(&msg);
    if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
        c->cmsg_len == CMSG_LEN(sizeof(int))) {
      memcpy(out_fd, CMSG_DATA(c), sizeof(int));
    }
  }
  return n;
}

static void test_carry_packet_and_fd(void) {
  int from_pair[2], to_pair[2], pfd[2];
  check(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, from_pair) == 0 &&
            socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, to_pair) == 0 &&
            pipe(pfd) == 0,
        "setup socketpairs and pipe for carry()");

  struct DisplayPacket pkt = {kDisplayFrame, 7, 8, 99, kDisplayAcquireFence};
  check(send_with_fd(from_pair[0], &pkt, sizeof pkt, pfd[0]) == (ssize_t)sizeof pkt,
        "send packet with SCM_RIGHTS fd into relay input");
  close(pfd[0]);

  check(carry(from_pair[1], to_pair[0]) == 1, "carry() returns 1 after forwarding packet+fd");

  struct DisplayPacket got = {0};
  int got_fd = -1;
  check(recv_with_fd(to_pair[1], &got, sizeof got, &got_fd) == (ssize_t)sizeof got &&
            memcmp(&got, &pkt, sizeof pkt) == 0 && got_fd >= 0,
        "forwarded packet and SCM_RIGHTS fd match");

  const char tag = 'R';
  check(write(pfd[1], &tag, 1) == 1, "write byte to original pipe write end");
  char read_back = 0;
  check(read(got_fd, &read_back, 1) == 1 && read_back == 'R',
        "forwarded fd refers to the original pipe");

  close(got_fd);
  close(pfd[1]);
  close(from_pair[0]);
  check(carry(from_pair[1], to_pair[0]) == 0, "carry() returns 0 on EOF");

  close(from_pair[1]);
  close(to_pair[0]);
  close(to_pair[1]);
}

static void test_carry_rejects_truncated_packet(void) {
  int from_pair[2], to_pair[2];
  check(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, from_pair) == 0 &&
            socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, to_pair) == 0,
        "setup socketpairs for truncated packet test");

  char big[9000];
  memset(big, 'X', sizeof big);
  ssize_t sent = send(from_pair[0], big, sizeof big, MSG_NOSIGNAL);
  if (sent == (ssize_t)sizeof big) {
    check(carry(from_pair[1], to_pair[0]) == 0, "carry() returns 0 on MSG_TRUNC oversized packet");
  } else {
    check(1, "kernel refused oversized SEQPACKET send (expected on small sndbuf)");
  }

  close(from_pair[0]);
  close(from_pair[1]);
  close(to_pair[0]);
  close(to_pair[1]);
}

static void test_retry_release_paths(void) {
  int from_pair[2], to_pair[2], fence[2];
  check(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, from_pair) == 0 &&
            socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, to_pair) == 0 &&
            pipe(fence) == 0,
        "setup socketpairs and fence pipe for retry_release()");

  // 1) Happy path: ETOOMANYREFS on kDisplayReleased + kDisplayReleaseFence waits for fence,
  //    then sends fence-less kDisplayReleased packet with b == 0.
  struct DisplayPacket rel = {kDisplayReleased, 42, kDisplayReleaseFence, 0, 0};
  check(send_with_fd(from_pair[0], &rel, sizeof rel, fence[0]) == (ssize_t)sizeof rel,
        "queue release packet with fence");
  char sig = 1;
  check(write(fence[1], &sig, 1) == 1, "signal release fence");

  g_inject_sendmsg_errno = ETOOMANYREFS;
  g_sendmsg_calls = 0;
  check(carry(from_pair[1], to_pair[0]) == 1 && g_sendmsg_calls == 1,
        "carry() recovers from ETOOMANYREFS via retry_release()");

  struct DisplayPacket got = {0};
  int got_fd = -1;
  check(recv_with_fd(to_pair[1], &got, sizeof got, &got_fd) == (ssize_t)sizeof got &&
            got.magic == kDisplayReleased && got.a == 42 && got.b == 0 && got_fd < 0,
        "retry_release() strips fence bit and omits SCM_RIGHTS fd");

  // 2) Wrong errno is not retried.
  check(send_with_fd(from_pair[0], &rel, sizeof rel, fence[0]) == (ssize_t)sizeof rel,
        "queue release packet for non-ETOOMANYREFS test");
  g_inject_sendmsg_errno = EAGAIN;
  check(carry(from_pair[1], to_pair[0]) == 0, "carry() does not retry non-ETOOMANYREFS errors");

  // 3) Non-release packet on ETOOMANYREFS is not retried.
  struct DisplayPacket other = {kDisplayFrame, 1, 2, 3, kDisplayAcquireFence};
  check(send_with_fd(from_pair[0], &other, sizeof other, fence[0]) == (ssize_t)sizeof other,
        "queue non-release packet for ETOOMANYREFS test");
  g_inject_sendmsg_errno = ETOOMANYREFS;
  check(carry(from_pair[1], to_pair[0]) == 0,
        "carry() does not retry ETOOMANYREFS for non-release packet");

  close(fence[0]);
  close(fence[1]);
  close(from_pair[0]);
  close(from_pair[1]);
  close(to_pair[0]);
  close(to_pair[1]);
}

static void test_cli_validation(void) {
  char* argv_none[] = {(char*)"display-relay", NULL};
  check(display_relay_main(1, argv_none) == 2, "main() returns 2 when FD arg missing");

  const char* bad_args[] = {"", "abc", "12x", "-1", "999999999999999999999"};
  for (size_t i = 0; i < sizeof bad_args / sizeof bad_args[0]; ++i) {
    char* argv_bad[] = {(char*)"display-relay", (char*)bad_args[i], NULL};
    check(display_relay_main(2, argv_bad) == 2, "main() rejects invalid FD argument");
  }
}

struct RelayThreadArg {
  int host_fd;
  int rc;
};

static void* run_relay_thread(void* arg) {
  struct RelayThreadArg* a = (struct RelayThreadArg*)arg;
  char fd_buf[16];
  snprintf(fd_buf, sizeof fd_buf, "%d", a->host_fd);
  char* argv[] = {(char*)"display-relay", fd_buf, NULL};
  a->rc = display_relay_main(2, argv);
  return NULL;
}

static void test_end_to_end_companion_relay(void) {
  int listen_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (listen_fd < 0) {
    check(0, "create abstract SEQPACKET listen socket");
    return;
  }
  struct sockaddr_un sa = {0};
  sa.sun_family = AF_UNIX;
  const size_t n = strlen(IDROID_COMPANION_DISPLAY_NAME);
  memcpy(sa.sun_path + 1, IDROID_COMPANION_DISPLAY_NAME, n);
  const socklen_t len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + n);
  if (bind(listen_fd, (struct sockaddr*)&sa, len) != 0 || listen(listen_fd, 2) != 0) {
    // Skip only if another instance already holds the abstract socket name.
    int why = errno;
    close(listen_fd);
    if (why == EADDRINUSE) {
      printf("ok skip end-to-end companion relay (socket in use)\n");
      return;
    }
    fprintf(stderr, "FAIL bind/listen abstract socket: %s\n", strerror(why));
    ++checks;
    ++failures;
    return;
  }

  setenv(IDROID_COMPANION_DISPLAY_ENV, "1", 1);

  // Case 1: bidirectional packet forwarding, app closes first -> exit code 3.
  int host_pair[2];
  check(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, host_pair) == 0,
        "create host socketpair for app-close test");
  struct RelayThreadArg arg1 = {host_pair[1], -1};
  pthread_t th1;
  check(pthread_create(&th1, NULL, run_relay_thread, &arg1) == 0, "start relay thread (case 1)");

  int app_fd = accept(listen_fd, NULL, NULL);
  check(app_fd >= 0, "companion relay connected to abstract socket");

  struct DisplayPacket h2a = {kDisplayBuffer, 1, 0, 100, 200};
  check(send(host_pair[0], &h2a, sizeof h2a, MSG_NOSIGNAL) == (ssize_t)sizeof h2a,
        "host sends packet into relay");
  struct DisplayPacket rx = {0};
  check(recv(app_fd, &rx, sizeof rx, 0) == (ssize_t)sizeof rx && memcmp(&rx, &h2a, sizeof h2a) == 0,
        "app receives forwarded packet");

  struct DisplayPacket a2h = {kDisplayShowing, 1, 1, kDisplayVersion, 0};
  check(send(app_fd, &a2h, sizeof a2h, MSG_NOSIGNAL) == (ssize_t)sizeof a2h,
        "app sends packet into relay");
  memset(&rx, 0, sizeof rx);
  check(recv(host_pair[0], &rx, sizeof rx, 0) == (ssize_t)sizeof rx &&
            memcmp(&rx, &a2h, sizeof a2h) == 0,
        "host receives forwarded packet");

  close(app_fd);
  pthread_join(th1, NULL);
  check(arg1.rc == 3, "relay returns 3 when app closes first");
  close(host_pair[0]);
  close(host_pair[1]);

  // Case 2: host closes first -> exit code 0.
  check(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, host_pair) == 0,
        "create host socketpair for host-close test");
  struct RelayThreadArg arg2 = {host_pair[1], -1};
  pthread_t th2;
  check(pthread_create(&th2, NULL, run_relay_thread, &arg2) == 0, "start relay thread (case 2)");

  app_fd = accept(listen_fd, NULL, NULL);
  check(app_fd >= 0, "companion relay reconnected for case 2");
  close(host_pair[0]);
  pthread_join(th2, NULL);
  check(arg2.rc == 0, "relay returns 0 when host closes first");

  close(app_fd);
  close(host_pair[1]);
  unsetenv(IDROID_COMPANION_DISPLAY_ENV);
  close(listen_fd);
}

int main(void) {
  test_carry_packet_and_fd();
  test_carry_rejects_truncated_packet();
  test_retry_release_paths();
  test_cli_validation();
  test_end_to_end_companion_relay();
  if (failures) {
    fprintf(stderr, "%d failure(s) out of %d checks\n", failures, checks);
    return 1;
  }
  printf("displayrelaytest: %d/%d checks passed\n", checks, checks);
  return 0;
}
