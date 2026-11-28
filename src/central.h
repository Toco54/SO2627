#ifndef CENTRAL_H
#define CENTRAL_H

#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <errno.h>

#include "protocolo.h"

// Constantes específicas da central
#define LOCK_FILE "/tmp/central_so2627.lock"

typedef struct {
    int recebidos;
    int atribuidos;
    int concluidos;
    int expirados;
    int perdidos;
    float valor_total;
} Estatisticas;

typedef struct {
    int max_estafetas;
    int prazo_aceita;
    char bin_dir[256];
    char central_pipe[256];
    Estatisticas stats;
} CentralState;

// "Livro de registo" dos recursos criados/abertos pela central.
// -1 = ainda não criado/aberto. Ao encerrar, liberta-se só o que
// foi criado, pela ordem inversa da criação.
typedef struct {
    int lock_criado;
    int pipe_c2t[2];      // Central -> Tarifador
    int pipe_t2c[2];      // Tarifador -> Central
    pid_t pid_tarifador;
} DadosControlo;

int verifica_instancia_unica(void);
int inicializa_estado(CentralState *estado);

#endif
