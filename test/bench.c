// Exercise QEMU's length-prefixed Ethernet stream without a VM.
#include <arpa/inet.h>
#include <err.h>
#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { HEADER = 14 + 20 + 8, FRAME = 1500, TEST_COUNT = 10000 };

struct reader {
  int fd;
  bool echo;
  unsigned test_size;
  double deadline;
  uint64_t limit, packets, bytes, gaps;
};

static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec * 1e-9;
}

static void report(const char *name, uint64_t packets, uint64_t bytes, double seconds) {
  printf("%s: %" PRIu64 " packets, %" PRIu64 " bytes, %.0f packets/s, %.3f Gbit/s wire, "
         "%.3f Gbit/s payload\n",
         name, packets, bytes, packets / seconds, (bytes + 4 * packets) * 8e-9 / seconds,
         bytes * 8e-9 / seconds);
}

static void put16(uint8_t *p, unsigned n) {
  p[0] = n >> 8;
  p[1] = n;
}

static void init_frame(uint8_t *frame, unsigned size) {
  memset(frame, 0, size);
  memset(frame, 0xff, 6);
  frame[6] = 2;
  frame[11] = 1;
  put16(frame + 12, 0x0800);
  uint8_t *ip = frame + 14;
  ip[0] = 0x45;
  put16(ip + 2, size - 14);
  ip[8] = 64;
  ip[9] = IPPROTO_UDP;
  // 192.0.2.1 to limited broadcast.
  ip[12] = 192;
  ip[14] = 2;
  ip[15] = 1;
  memset(ip + 16, 0xff, 4);
  unsigned sum = 0;
  for (int i = 0; i < 20; i += 2)
    sum += (ip[i] << 8) | ip[i + 1];
  while (sum >> 16)
    sum = (sum & 0xffff) + (sum >> 16);
  put16(ip + 10, ~sum);
  put16(ip + 20, 49152);
  put16(ip + 22, 49152);
  put16(ip + 24, size - 34);
  // Zero UDP checksum is valid for IPv4.
}

static void send_frame(int fd, uint8_t *frame, unsigned size) {
  uint32_t len = htonl(size);
  struct iovec vec[] = {
      {&len,  sizeof(len)},
      {frame, size       }
  };
  ssize_t n;
  do {
    n = writev(fd, vec, 2);
  } while (n < 0 && errno == EINTR);
  if (n < 0)
    err(1, "writev");
  if ((size_t)n != sizeof(len) + size)
    errx(1, "short frame write");
}

// Return false at EOF between frames or when the receive window expires.
static bool read_full(struct reader *r, void *buf, size_t size, bool header) {
  size_t off = 0;
  while (off < size) {
    if (r->deadline) {
      double left = r->deadline - now();
      if (left <= 0)
        return false;
      struct pollfd p = {.fd = r->fd, .events = POLLIN};
      int rc = poll(&p, 1, (int)(left * 1000) + 1);
      if (rc < 0 && errno == EINTR)
        continue;
      if (rc < 0)
        err(1, "poll");
      if (!rc)
        return false;
    }
    size_t chunk = size - off;
    // Force the first test header and body through multiple reads.
    if (r->test_size && !r->packets && !off)
      chunk = 1;
    ssize_t n = read(r->fd, (uint8_t *)buf + off, chunk);
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      err(1, "read");
    if (!n) {
      if (!header || off)
        errx(1, "truncated frame");
      return false;
    }
    off += n;
  }
  return true;
}

static void *receive(void *arg) {
  struct reader *r = arg;
  uint8_t frame[65536], expected[FRAME];
  uint64_t next = 0;
  bool seen = false;
  if (r->test_size)
    init_frame(expected, r->test_size);
  while (!r->limit || r->packets < r->limit) {
    uint32_t len;
    if (!read_full(r, &len, sizeof(len), true))
      break;
    unsigned size = ntohl(len);
    if (!size || size > sizeof(frame))
      errx(1, "invalid frame size %u", size);
    if (!read_full(r, frame, size, false))
      break;
    // Only interpret sequence numbers on benchmark traffic.
    if (size >= HEADER + 8 && !memcmp(frame + 6, "\x02\0\0\0\0\x01\x08\0\x45", 9) &&
        frame[23] == IPPROTO_UDP && !memcmp(frame + 34, "\xc0\0\xc0\0", 4)) {
      uint64_t seq = 0;
      for (int i = 0; i < 8; i++)
        seq = (seq << 8) | frame[HEADER + i];
      if (seen && seq != next)
        r->gaps++;
      next = seq + 1;
      seen = true;
    }
    if (r->test_size && (size != r->test_size || memcmp(frame, expected, HEADER) || !seen ||
                         next != r->packets + 1))
      errx(1, "bad test frame at packet %" PRIu64, r->packets);
    if (r->echo)
      send_frame(r->fd, frame, size);
    r->packets++;
    r->bytes += size;
  }
  if (r->test_size && (r->packets != TEST_COUNT || r->bytes != TEST_COUNT * r->test_size))
    errx(1, "incorrect test totals");
  if (r->gaps)
    warnx("%" PRIu64 " sequence discontinuities", r->gaps);
  return NULL;
}

static int open_socket(const char *path, bool server) {
  struct sockaddr_un addr = {.sun_family = AF_UNIX};
  if (strlen(path) >= sizeof(addr.sun_path))
    errx(1, "socket path too long");
  strcpy(addr.sun_path, path);
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0)
    err(1, "socket");
  if (server) {
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) || listen(fd, 1))
      err(1, "listen %s", path);
  } else if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)))
    err(1, "connect %s", path);
  return fd;
}

static void serve(int listener, bool echo, unsigned test_size) {
  struct reader r = {.fd = accept(listener, NULL, NULL), .echo = echo, .test_size = test_size};
  if (r.fd < 0)
    err(1, "accept");
  close(listener);
  double start = now();
  receive(&r);
  if (!test_size)
    report("rx", r.packets, r.bytes, now() - start);
  close(r.fd);
}

static void transmit(int fd, unsigned seconds, uint64_t limit, unsigned test_size) {
  unsigned size = test_size ? test_size : FRAME;
  uint8_t frame[FRAME];
  init_frame(frame, size);
  struct reader r = {.fd = fd, .test_size = test_size};
  pthread_t thread;
  int rc = pthread_create(&thread, NULL, receive, &r);
  if (rc)
    errx(1, "pthread_create: %s", strerror(rc));
  double start = now();
  uint64_t count = 0;
  while (limit ? count < limit : now() - start < seconds) {
    for (int i = 0; i < 8; i++)
      frame[HEADER + i] = count >> (56 - 8 * i);
    send_frame(fd, frame, size);
    count++;
  }
  double elapsed = now() - start;
  // Signal EOF to the daemon or echo server, then drain outstanding replies.
  shutdown(fd, SHUT_WR);
  pthread_join(thread, NULL);
  report("tx", count, count * size, elapsed);
  report("rx", r.packets, r.bytes, now() - start);
  close(fd);
}

static void self_test(void) {
  char dir[] = "/tmp/socket_vmnet.XXXXXX";
  if (!mkdtemp(dir))
    err(1, "mkdtemp");
  char path[sizeof(dir) + 5];
  snprintf(path, sizeof(path), "%s/echo", dir);
  unsigned sizes[] = {64, 512, FRAME};
  for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
    int listener = open_socket(path, true);
    pid_t child = fork();
    if (child < 0)
      err(1, "fork");
    if (!child) {
      serve(listener, true, sizes[i]);
      _exit(0);
    }
    close(listener);
    int fd = open_socket(path, false);
    unlink(path);
    transmit(fd, 0, TEST_COUNT, sizes[i]);
    int status;
    if (waitpid(child, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status))
      errx(1, "echo test failed");
  }
  rmdir(dir);
  puts("self-test passed");
}

static void usage(void) {
  errx(1, "usage: socket_vmnet_bench [--recv] [--time SECONDS | --packets N] PATH\n"
          "       socket_vmnet_bench --listen PATH [--echo]\n"
          "       socket_vmnet_bench --self-test");
}

int main(int argc, char **argv) {
  static const struct option opts[] = {
      {"recv",      no_argument,       NULL, 'r'},
      {"listen",    required_argument, NULL, 'l'},
      {"echo",      no_argument,       NULL, 'e'},
      {"self-test", no_argument,       NULL, 's'},
      {"time",      required_argument, NULL, 't'},
      {"packets",   required_argument, NULL, 'p'},
      {NULL,        0,                 NULL, 0  }
  };
  signal(SIGPIPE, SIG_IGN);
  bool recv_only = false, echo = false;
  const char *path = NULL;
  unsigned seconds = 0;
  uint64_t limit = 0;
  int opt;
  while ((opt = getopt_long(argc, argv, "", opts, NULL)) != -1) {
    switch (opt) {
    case 's':
      if (argc != 2)
        usage();
      self_test();
      return 0;
    case 'r':
      recv_only = true;
      break;
    case 'e':
      echo = true;
      break;
    case 'l':
      path = optarg;
      break;
    case 't':
    case 'p': {
      errno = 0;
      uint64_t n = strtoull(optarg, NULL, 10);
      if (seconds || limit || errno || !n || optarg[strspn(optarg, "0123456789")])
        usage();
      if (opt == 't') {
        if (n >= INT_MAX / 1000)
          usage();
        seconds = n;
      } else
        limit = n;
      break;
    }
    default:
      usage();
    }
  }
  if (path) {
    if (optind != argc || recv_only || seconds || limit)
      usage();
    serve(open_socket(path, true), echo, 0);
    unlink(path);
    return 0;
  }
  if (echo || optind + 1 != argc)
    usage();
  int fd = open_socket(argv[optind], false);
  if (!seconds && !limit)
    seconds = 10;
  if (recv_only) {
    double start = now();
    struct reader r = {.fd = fd, .limit = limit, .deadline = seconds ? start + seconds : 0};
    receive(&r);
    report("rx", r.packets, r.bytes, now() - start);
    close(fd);
  } else
    transmit(fd, seconds, limit, 0);
  return 0;
}
