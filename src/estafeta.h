#ifndef ESTAFETA_H
#define ESTAFETA_H

#include "protocolo.h"

// Estados possíveis de um estafeta
#define ESTADO_LIVRE 0
#define ESTADO_OCUPADO 1

// Estrutura para guardar os dados da entrega atual do estafeta
typedef struct {
    int id_pedido;
    char origem[MAX_LOCAL];
    char destino[MAX_LOCAL];
    float peso;
    float distancia_km;
    float valor_euros;
} EntregaAtual;

// Estrutura principal de estado e configuração do programa estafeta
typedef struct {
    char username[MAX_USERNAME];
    char central_pipe[MAX_PIPE_NAME];
    char pipe_c2e[MAX_PIPE_NAME]; // Named pipe Central -> Estafeta
    char pipe_e2c[MAX_PIPE_NAME]; // Named pipe Estafeta -> Central
    int estado;                   // ESTADO_LIVRE ou ESTADO_OCUPADO
    int entregas_concluidas;
    float ganhos_totais;
    EntregaAtual entrega_atual;

    // Registo dos recursos abertos/criados (para libertar ao sair)
    int fd_c2e;                   // descritor do pipe c2e (-1 = fechado)
    int fd_e2c;                   // descritor do pipe e2c (-1 = fechado)
    int c2e_criado;               // 1 se o FIFO c2e foi criado com mkfifo
    int e2c_criado;               // 1 se o FIFO e2c foi criado com mkfifo
} EstafetaState;

#endif