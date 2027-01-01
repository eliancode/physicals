// open_beneath for the systems without Linux's openat2: the path is walked here, one folder at a time, each opened
// below the one before without following a link. A link that is met is read and its target walked instead, so what is
// opened can only ever be something inside the folder.
#include "base/os.h"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#ifndef __linux__
enum { MAX_DEPTH = 128, MAX_LINKS = 40 };

int open_beneath(int root, const char *path, int flags) {
    int open_dirs[MAX_DEPTH], depth = 0, links = 0, result = -1, error = 0;
    char *left = strdup(path);
    if (!left) die("out of memory");
    char *at = left;
    for (;;) {
        while (*at == '/') at++;
        size_t len = strcspn(at, "/");
        const char *rest = at + len;
        while (*rest == '/') rest++;
        bool last = !*rest;
        int here = depth ? open_dirs[depth - 1] : root;
        if (!len || (len == 1 && at[0] == '.')) {
            if (last) {
                // The folder that was reached. A copy, since this one is closed below.
                result = openat(here, ".", flags | O_CLOEXEC);
                error = errno;
                break;
            }
        } else if (len == 2 && at[0] == '.' && at[1] == '.') {
            if (!depth) {
                error = EXDEV; // as openat2 says it
                break;
            }
            close(open_dirs[--depth]);
            if (last) {
                result = openat(depth ? open_dirs[depth - 1] : root, ".", flags | O_CLOEXEC);
                error = errno;
                break;
            }
        } else {
            char name[256];
            if (len >= sizeof name) {
                error = ENAMETOOLONG;
                break;
            }
            memcpy(name, at, len);
            name[len] = '\0';
            char target[4096];
            ssize_t n = readlinkat(here, name, target, sizeof target - 1);
            if (n >= 0) {
                target[n] = '\0';
                if (path_is_absolute(str_from(target)) || (flags & O_NOFOLLOW && last)) {
                    error = flags & O_NOFOLLOW && last ? ELOOP : EXDEV;
                    break;
                }
                if (++links > MAX_LINKS) {
                    error = ELOOP;
                    break;
                }
                char *joined = xmalloc((size_t)n + strlen(rest) + 2);
                memcpy(joined, target, (size_t)n);
                joined[n] = '/';
                memcpy(joined + n + 1, rest, strlen(rest) + 1);
                if (last) joined[n] = '\0';
                free(left);
                at = left = joined;
                continue;
            }
            if (last) {
                result = openat(here, name, flags | O_NOFOLLOW | O_CLOEXEC);
                error = errno;
                break;
            }
            if (depth == MAX_DEPTH) {
                error = ENAMETOOLONG;
                break;
            }
            // Not a link a moment ago. If it is one by now, this fails.
            int next = openat(here, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (next < 0) {
                error = errno;
                break;
            }
            open_dirs[depth++] = next;
        }
        at = (char *)rest;
    }
    while (depth) close(open_dirs[--depth]);
    free(left);
    errno = error;
    return result;
}
#endif
