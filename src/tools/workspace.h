/* Host-only pinned-directory path resolution. No pathname is re-resolved. */
#ifndef MOTIRIS_WORKSPACE_H
#define MOTIRIS_WORKSPACE_H

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Open path below root without following the root, any ancestor, or the final
 * component. The returned fd refers to the pinned directory chain. Absolute
 * paths must be lexically below root; parent components are rejected. */
static int motiris_workspace_open(const char *root, const char *path,
                                  int flags) {
  if (!root || !*root || !path || !*path) { errno = EINVAL; return -1; }
  size_t rn = strlen(root), pn = strlen(path);
  if (rn >= PATH_MAX || pn >= PATH_MAX ||
      (path[0] != '/' && rn + pn + 2 > PATH_MAX)) {
    errno = ENAMETOOLONG;
    return -1;
  }
  while (rn > 1 && root[rn - 1] == '/') rn--;

  const char *rel = path;
  if (path[0] == '/') {
    char absolute[PATH_MAX], normalized[PATH_MAX];
    if (root[0] == '/') {
      snprintf(absolute, sizeof absolute, "%s", root);
    } else {
      char cwd[PATH_MAX];
      if (!getcwd(cwd, sizeof cwd)) return -1;
      int n = snprintf(absolute, sizeof absolute, "%s/%s", cwd, root);
      if (n < 0 || (size_t)n >= sizeof absolute) {
        errno = ENAMETOOLONG;
        return -1;
      }
    }

    /* Compare absolute inputs with a lexical root, never a realpath result. */
    normalized[0] = '/';
    size_t out = 1;
    const char *part = absolute;
    while (*part) {
      while (*part == '/') part++;
      if (!*part) break;
      const char *slash = strchr(part, '/');
      size_t n = slash ? (size_t)(slash - part) : strlen(part);
      if (n == 2 && part[0] == '.' && part[1] == '.') {
        while (out > 1 && normalized[out - 1] != '/') out--;
        if (out > 1) out--;
      } else if (n != 1 || part[0] != '.') {
        size_t extra = n + (out > 1);
        if (out + extra >= sizeof normalized) {
          errno = ENAMETOOLONG;
          return -1;
        }
        if (out > 1) normalized[out++] = '/';
        memcpy(normalized + out, part, n);
        out += n;
      }
      part = slash ? slash + 1 : part + n;
    }
    normalized[out] = '\0';
    rn = out;
    if ((rn == 1 ? path[0] != '/'
                 : strncmp(path, normalized, rn) ||
                   (path[rn] && path[rn] != '/'))) {
      errno = EACCES;
      return -1;
    }
    rel = path + rn;
    while (*rel == '/') rel++;
  }

  int fd = open(root[0] == '/' ? "/" : ".",
                O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return -1;
  {
    const char *part = root;
    while (*part) {
      while (*part == '/') part++;
      if (!*part) break;
      const char *slash = strchr(part, '/');
      size_t n = slash ? (size_t)(slash - part) : strlen(part);
      if (n > NAME_MAX) { close(fd); errno = ENAMETOOLONG; return -1; }
      char component[NAME_MAX + 1];
      memcpy(component, part, n);
      component[n] = '\0';
      int next = openat(fd, component,
          O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      if (next < 0) { close(fd); return -1; }
      close(fd);
      fd = next;
      part = slash ? slash + 1 : part + n;
    }
  }
  if (!*rel) return fd;

  while (*rel) {
    while (*rel == '/') rel++;
    if (!*rel) break;
    const char *slash = strchr(rel, '/');
    size_t n = slash ? (size_t)(slash - rel) : strlen(rel);
    if (n > NAME_MAX) { close(fd); errno = ENAMETOOLONG; return -1; }
    char part[NAME_MAX + 1];
    memcpy(part, rel, n);
    part[n] = '\0';
    if (!strcmp(part, "..")) { close(fd); errno = EACCES; return -1; }
    if (strcmp(part, ".")) {
      int next = openat(fd, part, slash
          ? O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC
          : flags | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
      if (next < 0) { close(fd); return -1; }
      close(fd);
      fd = next;
    }
    rel = slash ? slash + 1 : rel + n;
  }
  return fd;
}

#endif
