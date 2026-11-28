#ifndef UTILS_H
#define UTILS_H

#include <sys/types.h>

// Lê exatamente n bytes do fd, repetindo o read() se vier menos.
// Devolve o número de bytes lidos: n se correu bem,
// menos de n se o pipe fechou (EOF) ou houve erro a meio,
// -1 se o primeiro read() deu erro (ex.: interrompido por um sinal).
ssize_t read_all(int fd, void *buf, size_t n);

// Escreve exatamente n bytes no fd, repetindo o write() se escrever menos.
// Devolve n se correu bem, -1 em caso de erro.
ssize_t write_all(int fd, const void *buf, size_t n);

// Lê uma linha do fd, um byte de cada vez, até ao '\n'.
// O '\n' não é guardado e a string fica sempre terminada com '\0'.
// Devolve o número de caracteres lidos, 0 se EOF, -1 em caso de erro.
ssize_t read_line_fd(int fd, char *buf, size_t max);

#endif
