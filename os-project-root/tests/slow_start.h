/* Test only. Makes each player process slow to start waiting for its turn,
 * so a missed wake-up shows up every time instead of once in a while.
 * Used with: gcc -include tests/slow_start.h ... */
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static inline ssize_t slow_send(int fd, const void *buf, size_t len, int flags) {
    ssize_t sent = send(fd, buf, len, flags);
    if (len >= 7 && memcmp(buf, "Welcome", 7) == 0) {
        sleep(3);
    }
    return sent;
}
#define send slow_send
