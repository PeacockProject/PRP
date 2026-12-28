// FunctionFS byte streams for the browser installer. Only the local recovery
// SSH server (protocol 1) or the paired setup service (protocol 2) is
// reachable.
#include <arpa/inet.h>
#include <sys/time.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>


#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef PROTOCOL
#error Define PROTOCOL as 1 (PRP) or 2 (OOBE)
#endif
#define DESCRIPTORS(lo, hi)                                                    \
  9, 4, 0, 0, 2, 255, 80, PROTOCOL, 1, 7, 5, 1, 2, lo, hi, 0, 7, 5, 129, 2,    \
      lo, hi, 0
// FunctionFS v2 on little-endian targets. Interface 0 is local to FFS,
// which maps it to the composite interface number after RNDIS.
static const uint8_t legacy[] = {
    3,0,0,0, 66,0,0,0, 3,0,0,0, 3,0,0,0, 3,0,0,0,
    DESCRIPTORS(64,0), DESCRIPTORS(0,2)
};

// Linux converts these NUL-terminated strings to UTF-16 on the wire.
// Use the singular REG_SZ form supported by composite.c and Chromium.
static const struct __attribute__((packed)) {
  uint8_t header[70];
  uint8_t compatible[35];
  uint8_t property[21];
  char name[20];
  uint32_t data_length;
  char guid[39];
} descriptors = {
    // FS | HS | MS_OS, three descriptors per speed, two OS records.
    .header = {3,0,0,0, sizeof descriptors,0,0,0, 11,0,0,0,
               3,0,0,0, 3,0,0,0, 2,0,0,0,
               DESCRIPTORS(64,0), DESCRIPTORS(0,2)},
    // Older Android kernels require bcdVersion 1 in the FFS input.
    // The gadget core supplies 0x0100 in the host-facing descriptor.
    .compatible = {0, 35,0,0,0, 1,0, 4,0, 1,0,
                   0,1, 'W','I','N','U','S','B'},
    .property = {0, 84,0,0,0, 1,0, 5,0, 1,0,
                 73,0,0,0, 1,0,0,0, 20,0},
    .name = "DeviceInterfaceGUID",
    .data_length = 39,
    .guid = "{62BE45B3-A31F-45E0-A240-4CFF61B6B53D}",
};
_Static_assert(sizeof descriptors == 189 && sizeof legacy == 66,
               "invalid USB descriptor length");
static const uint8_t strings[] = {2,   0,   0,   0,   26,  0,   0,   0, 1,
                                  0,   0,   0,   1,   0,   0,   0,   9, 4,
                                  'P', 'e', 'a', 'c', 'o', 'c', 'k', 0};
// One short-terminated bulk transfer per frame. Bytes 0..3 are the
// stream id, 4 is the operation, and 5..6 hold the payload length.
enum { OPEN = 1, DATA, CLOSE, RESET, LIMIT = 24, SIZE = 16384 };
static int input, output, queue[2];
static void *reader(void *arg) {
  (void)arg;
  uint8_t frame[SIZE];
  for (;;) {
    ssize_t n = read(input, frame, sizeof frame);
    if (n <= 0 || send(queue[0], frame, n, 0) != n)
      _exit(1);
  }
}
static void reply(uint8_t *frame, int op, size_t len) {
  frame[4] = op;
  frame[5] = len;
  frame[6] = len >> 8;
  size_t size = 7 + len;
  if (size % 64 == 0)
    frame[size++] = 0;
  if (write(output, frame, size) != (ssize_t)size)
    _exit(1);
}
static int connect_service(void) {
  struct sockaddr_in addr = {.sin_family = AF_INET,
                             .sin_port = htons(PROTOCOL == 1 ? 22 : 4242)};
  inet_pton(AF_INET, "172.16.42.1", &addr.sin_addr);
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return -1;
  struct timeval timeout = {.tv_sec = 10};
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
  if (bind(fd, (struct sockaddr *)&(struct sockaddr_in){.sin_family=AF_INET,.sin_addr=addr.sin_addr}, sizeof addr) < 0 ||
      connect(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
    close(fd);
    return -1;
  }
  return fd;
}
static void serve(void) {
  pthread_t thread;
  uint8_t frame[SIZE], ids[LIMIT + 1][4];
  struct pollfd p[LIMIT + 1];
  if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, queue) ||
      pthread_create(&thread, NULL, reader, NULL))
    _exit(1);
  for (int i = 0; i <= LIMIT; i++)
    p[i] = (struct pollfd){.fd = -1, .events = POLLIN};
  p[0].fd = queue[1];
  while (poll(p, LIMIT + 1, -1) > 0) {
    for (int i = 1; i <= LIMIT; i++)
      if (p[i].revents) {
        ssize_t n = read(p[i].fd, frame + 7, SIZE - 8);
        memcpy(frame, ids[i], 4);
        if (n > 0)
          reply(frame, DATA, n);
        else {
          close(p[i].fd);
          p[i].fd = -1;
          reply(frame, CLOSE, 0);
        }
      }
    if (!p[0].revents)
      continue;
    ssize_t n = recv(queue[1], frame, SIZE, 0);
    if (n < 7)
      continue;
    int op = frame[4], len = frame[5] + 256 * frame[6];
    if (len + 7 > n)
      continue;
    int i = 1;
    if (op == RESET) {
      for (; i <= LIMIT; i++)
        if (p[i].fd >= 0) {
          close(p[i].fd);
          p[i].fd = -1;
        }
      continue;
    }
    for (; i <= LIMIT; i++)
      if (p[i].fd >= 0 && !memcmp(ids[i], frame, 4))
        break;
    if (op == OPEN && i > LIMIT) {
      for (i = 1; i <= LIMIT && p[i].fd >= 0; i++) {}
      if (i <= LIMIT && (p[i].fd = connect_service()) >= 0) {
        memcpy(ids[i], frame, 4);
        reply(frame, OPEN, 0);
      } else
        reply(frame, CLOSE, 0);
    } else if (i <= LIMIT) {
      if (op == DATA) {
        int sent = 0;
        while (sent < len) {
          ssize_t count = write(p[i].fd,frame + 7 + sent,len - sent);
          if (count <= 0) break;
          sent += count;
        }
        if (sent == len) continue;
      }
      close(p[i].fd);
      p[i].fd = -1;
      reply(frame, CLOSE, 0);
    }
  }
  _exit(1);
}
int main(void) {
  signal(SIGPIPE, SIG_IGN);
  if (chdir("/dev/ffs-peacock"))
    return 1;
  int control = open("ep0", O_RDWR);
  if (control < 0 ||
      (write(control, &descriptors, sizeof descriptors) != sizeof descriptors &&
       write(control, legacy, sizeof legacy) != sizeof legacy) ||
      write(control, strings, sizeof strings) != sizeof strings)
    return 1;
  input = open("ep1", O_RDONLY);
  output = open("ep2", O_WRONLY);
  if (input < 0 || output < 0)
    return 1;
  pid_t child = 0;
  uint8_t event[12];
  while (read(control, event, 12) == 12) {
    if (event[8] > 3)
      continue;
    if (child > 0) {
      kill(child, SIGKILL);
      waitpid(child, NULL, 0);
      child = 0;
    }
    if (event[8] == 2 && (child = fork()) == 0)
      serve();
  }
  if (child > 0)
    kill(child, SIGKILL);
  return 1;
}
