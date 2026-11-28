#include <unistd.h>
#include "utils.h"

ssize_t read_all(int fd, void *buf, size_t n) {
    char *p = (char *) buf;
    size_t total = 0;
    ssize_t res;

    while (total < n) {
        res = read(fd, p + total, n - total);
        if (res == -1 && total == 0)
            return -1;      // erro logo no início (ex.: sinal)
        if (res <= 0)
            break;          // EOF (0) ou erro a meio: devolve o que leu
        total += res;
    }
    return total;
}

ssize_t write_all(int fd, const void *buf, size_t n) {
    const char *p = (const char *) buf;
    size_t total = 0;
    ssize_t res;

    while (total < n) {
        res = write(fd, p + total, n - total);
        if (res == -1)
            return -1;      // ex.: EPIPE se já ninguém lê o pipe
        total += res;
    }
    return total;
}

ssize_t read_line_fd(int fd, char *buf, size_t max) {
    size_t total = 0;
    ssize_t res;
    char c;

    while (total < max - 1) {
        res = read(fd, &c, 1);
        if (res == -1)
            return -1;
        if (res == 0 || c == '\n')
            break;          // EOF ou fim da linha
        buf[total] = c;
        total++;
    }
    buf[total] = '\0';
    return total;
}
