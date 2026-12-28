/*
 * Static Android logging compatibility layer for dnsmasq.
 *
 * Upstream dnsmasq logs through __android_log_vprint(), which normally
 * resides in the platform's liblog.so.  A fully static executable must not
 * depend on that shared object, so implement the one symbol used here by
 * writing the small logd datagram directly.  If logd is unavailable, emit
 * the record on stderr instead.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* Bionic requires PT_TLS alignment >= 64 on arm64 for static executables.
   This retained, explicitly aligned thread-local keeps the segment aligned
   even when linking with a stock lld rather than Android's patched lld. */
__thread volatile char dnsmasq_tls_align_pad[64]
    __attribute__((aligned(64), used));

struct logd_header {
  uint8_t id;
  uint16_t tid;
  uint32_t tv_sec;
  uint32_t tv_nsec;
} __attribute__((packed));

int __android_log_vprint(int prio, const char *tag, const char *fmt, va_list ap);

int __android_log_vprint(int prio, const char *tag, const char *fmt, va_list ap)
{
  char message[2048];
  struct timespec now;
  struct sockaddr_un addr;
  struct iovec vec[4];
  struct logd_header header;
  uint8_t priority = (uint8_t) prio;
  int fd, saved_errno = errno;
  ssize_t ret;
  size_t taglen, msglen;

  vsnprintf(message, sizeof(message), fmt, ap);

  if (!tag)
    tag = "dnsmasq";

  taglen = strlen(tag);
  msglen = strlen(message);

  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  memcpy(addr.sun_path, "/dev/socket/logdw", sizeof("/dev/socket/logdw"));

  fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd >= 0 &&
      connect(fd, (struct sockaddr *) &addr, sizeof(addr)) == 0)
    {
      if (clock_gettime(CLOCK_REALTIME, &now) != 0)
        {
          now.tv_sec = 0;
          now.tv_nsec = 0;
        }

      memset(&header, 0, sizeof(header));
      header.id = 0; /* LOG_ID_MAIN */
      header.tid = (uint16_t) syscall(__NR_gettid);
      header.tv_sec = (uint32_t) now.tv_sec;
      header.tv_nsec = (uint32_t) now.tv_nsec;

      vec[0].iov_base = &header;
      vec[0].iov_len = sizeof(header);
      vec[1].iov_base = &priority;
      vec[1].iov_len = sizeof(priority);
      vec[2].iov_base = (void *) tag;
      vec[2].iov_len = taglen + 1;
      vec[3].iov_base = message;
      vec[3].iov_len = msglen + 1;

      do
        ret = writev(fd, vec, 4);
      while (ret < 0 && errno == EINTR);

      close(fd);
      if (ret >= 0)
        {
          errno = saved_errno;
          return 1;
        }
    }
  else if (fd >= 0)
    close(fd);

  fprintf(stderr, "dnsmasq: %s\n", message);
  errno = saved_errno;
  return 1;
}
