#include "libc.h"

static int failed;

static void check(const char *name, int ok) {
    if (!ok) {
        print("sys: fail ");
        print(name);
        print("\n");
        failed = 1;
    }
}

int main(void) {
    char buf[8];
    long fd = open("/welcome.txt");

    check("seek end", lseek(fd, 0, SEEK_END) > 0);
    check("seek set", lseek(fd, 1, SEEK_SET) == 1 && read(fd, buf, 1) == 1 && buf[0] == 'e');
    check("seek cur", lseek(fd, -1, SEEK_CUR) == 1);
    check("seek negative", lseek(fd, -5, SEEK_SET) == -EINVAL);
    check("seek bad whence", lseek(fd, 0, 9) == -EINVAL);
    check("seek tty", lseek(1, 0, SEEK_SET) == -ESPIPE);
    check("seek bad fd", lseek(42, 0, SEEK_SET) == -EBADF);

    check("isatty console", ioctl(1, TCGETS, buf) == 0);
    check("isatty file", ioctl(fd, TCGETS, buf) == -ENOTTY);
    close(fd);

    struct timespec a, b;
    check("monotonic", clock_gettime(CLOCK_MONOTONIC, &a) == 0);
    sleep(50);
    check("monotonic moves", clock_gettime(CLOCK_MONOTONIC, &b) == 0
        && (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000 >= 40);
    // after 2020 and before 2100
    check("realtime", clock_gettime(CLOCK_REALTIME, &a) == 0 && a.tv_sec > 1577836800 && a.tv_sec < 4102444800);
    check("bad clock", clock_gettime(77, &a) == -EINVAL);
    check("bad timespec", clock_gettime(CLOCK_MONOTONIC, (struct timespec *)0x400000) == -EFAULT);

    int word = 5;
    check("futex changed", futex(&word, FUTEX_WAIT, 4) == -EAGAIN);
    check("futex wait", futex(&word, FUTEX_WAIT, 5) == 0);
    check("futex wake", futex(&word, FUTEX_WAKE, 1) == 0);
    check("futex unaligned", futex((int *)((char *)&word + 1), FUTEX_WAKE, 1) == -EFAULT);

    if (!failed)
        print("sys: ok\n");
    return failed;
}
