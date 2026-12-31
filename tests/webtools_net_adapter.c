/* Test-only public-address substitute for tests/webtools.py.
 *
 * The web_fetch policy must see a publicly routable address, while the actual
 * TCP connection stays on the loopback test server.  Only the exact public
 * IPv4 address and port selected by the test are remapped; no packet is sent
 * to that public address.  This file is never linked into motiris.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <sys/socket.h>

int connect(int fd, const struct sockaddr *address, socklen_t length) {
  static int (*real_connect)(int, const struct sockaddr *, socklen_t);
  if (!real_connect)
    real_connect = dlsym(RTLD_NEXT, "connect");
  if (!real_connect) {
    errno = ENOSYS;
    return -1;
  }

  if (address && address->sa_family == AF_INET &&
      length >= (socklen_t)sizeof(struct sockaddr_in)) {
    const struct sockaddr_in *remote = (const struct sockaddr_in *)address;
    const char *ip = getenv("WEBTOOLS_TEST_PUBLIC_IP");
    const char *port = getenv("WEBTOOLS_TEST_PORT");
    if (ip && port && *ip && *port) {
      char *end = NULL;
      long number = strtol(port, &end, 10);
      struct in_addr expected;
      if (end && !*end && number > 0 && number <= 65535 &&
          remote->sin_port == htons((unsigned short)number) &&
          inet_pton(AF_INET, ip, &expected) == 1 &&
          remote->sin_addr.s_addr == expected.s_addr) {
        struct sockaddr_in local = *remote;
        if (inet_pton(AF_INET, "127.0.0.1", &local.sin_addr) == 1)
          return real_connect(fd, (const struct sockaddr *)&local,
                              (socklen_t)sizeof local);
      }
    }
  }
  return real_connect(fd, address, length);
}
