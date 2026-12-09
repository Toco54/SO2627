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
#include <time.h>
#include <pthread.h>
#include <sys/stat.h>

#include "protocolo.h"

// Constantes específicas da central
#define LOCK_FILE "/tmp/central_so2627.lock"

// Até 30 pedidos POR_ATRIBUIR + 1 pedido EM_CURSO por estafeta
#define MAX_TOTAL_PEDIDOS (MAX_PEDIDOS_ESPERA + MAX_ESTAFETAS_LIMITE)

// ---------- Estados do ciclo de vida de um pedido ----------
#define PEDIDO_INATIVO 0       // slot livre no array
#define PEDIDO_POR_ATRIBUIR 1
#define PEDIDO_EM_CURSO 2
#define PEDIDO_CONCLUIDO 3
#define PEDIDO_EXPIRADO 4
#define PEDIDO_PERDIDO 5

typedef struct {
    int recebidos;
    int atribuidos;
    int concluidos;
    int expirados;
    int perdidos;
    float valor_total;
} Estatisticas;

// Um colaborador (estafeta) ligado à central
typedef struct {
    int ativo;                        // 1 = slot ocupado, 0 = slot livre
    char username[MAX_USERNAME];
    char pipe_c2e[MAX_PIPE_NAME];     // Central -> Estafeta
    char pipe_e2c[MAX_PIPE_NAME];     // Estafeta -> Central
    int fd_c2e;
    int fd_e2c;
    int estado;                       // ESTADO_LIVRE ou ESTADO_OCUPADO
    int id_pedido_atual;              // -1 se livre
    int entregas_concluidas;
    float total_ganho;
    time_t ultima_atividade;          // última mensagem/Ping recebido
    pthread_t tid;                    // thread que atende este estafeta
} EstafetaInfo;

// Um pedido de entrega
typedef struct {
    int estado;                       // PEDIDO_INATIVO, PEDIDO_POR_ATRIBUIR, ...
    int id;
    char origem[MAX_LOCAL];
    char destino[MAX_LOCAL];
    float peso;
    float distancia_km;
    float valor_euros;
    int tempo_restante;               // segundos até expirar (só conta em POR_ATRIBUIR)
    char estafeta_username[MAX_USERNAME]; // "" se não está EM_CURSO
} PedidoInfo;

struct CentralState;

// Dados passados à thread dedicada de cada estafeta (Issue #7).
// Ficam guardados no CentralState, um por slot de estafeta.
typedef struct {
    int continua;               // 0 = a thread deve terminar (encerramento)
    int indice;                 // posição do estafeta no array
    int criada;                 // 1 = thread criada e ainda sem pthread_join
    pthread_t tid;
    struct CentralState *estado;
} DadosThreadEstafeta;

// ============================================================
// HIERARQUIA DE AQUISIÇÃO DOS MUTEXES (evita deadlocks)
//
//      mut_tarifador  ->  mut_estado  ->  mut_stdout
//
// Quando uma thread precisa de mais do que um mutex, adquire-os
// SEMPRE por esta ordem e liberta-os pela ordem inversa.
// Exemplos:
//  - Quem tem mut_estado pode pedir mut_stdout (para escrever).
//  - Quem tem mut_estado NUNCA pede mut_tarifador.
//  - Quem tem mut_stdout NÃO pede mais nenhum mutex.
// A variável condicional cond_encerra usa o mut_estado.
// ============================================================

typedef struct CentralState {
    int max_estafetas;
    int prazo_aceita;                 // pode mudar em execução (comando prazo)
    char bin_dir[256];
    char central_pipe[256];
    Estatisticas stats;

    // Estafetas ligados (até MAX_ESTAFETAS_LIMITE)
    EstafetaInfo estafetas[MAX_ESTAFETAS_LIMITE];
    int num_estafetas_ativos;
    DadosThreadEstafeta threads_estafeta[MAX_ESTAFETAS_LIMITE]; // uma thread por estafeta

    // Pedidos (até 30 POR_ATRIBUIR + os EM_CURSO)
    PedidoInfo pedidos[MAX_TOTAL_PEDIDOS];
    int num_pedidos_por_atribuir;

    // Sincronização
    pthread_mutex_t mut_estado;       // arrays, estatísticas e prazo_aceita
    pthread_mutex_t mut_tarifador;    // par write/read com o tarifador
    pthread_mutex_t mut_stdout;       // escrita no terminal do administrador
    pthread_cond_t cond_encerra;      // acorda threads em espera no encerramento
} CentralState;

typedef struct DadosRecetora DadosRecetora;

// "Livro de registo" dos recursos criados/abertos pela central.
// -1 / 0 = ainda não criado. Ao encerrar, liberta-se só o que
// foi criado, pela ordem inversa da criação.
typedef struct {
    int lock_criado;
    int pipe_c2t[2];      // Central -> Tarifador
    int pipe_t2c[2];      // Tarifador -> Central
    pid_t pid_tarifador;
    int sync_criada;      // 1 se os mutexes/cond foram inicializados
    CentralState *estado; // para destruir os mutexes/cond no fim
    int central_pipe_criado;      // 1 se o CENTRAL_PIPE foi criado com mkfifo
    int fd_central_pipe;          // descritor do CENTRAL_PIPE (-1 = fechado)
    int recetora_criada;          // 1 se a thread recetora está a correr
    pthread_t tid_recetora;
    DadosRecetora *ptd_recetora;  // dados da thread recetora (flag continua)
    int temporizador_criada;      // 1 se a thread temporizadora está a correr
    pthread_t tid_temporizador;
} DadosControlo;

// Dados passados à thread recetora do CENTRAL_PIPE
struct DadosRecetora {
    int continua;               // 0 = a thread deve terminar
    CentralState *estado;
    DadosControlo *controlo;    // para chegar ao tarifador e ao CENTRAL_PIPE
};

int verifica_instancia_unica(void);
int inicializa_estado(CentralState *estado);
int inicializa_sincronizacao(CentralState *estado);
void destroi_sincronizacao(CentralState *estado);

// Funções de gestão dos arrays.
// TODAS assumem que quem as chama já tem o mut_estado.
int procura_estafeta(CentralState *estado, const char *username);
int adiciona_estafeta(CentralState *estado, const char *username,
                      const char *pipe_c2e, const char *pipe_e2c);
void remove_estafeta(CentralState *estado, int i);

int procura_pedido(CentralState *estado, int id);
int cria_pedido(CentralState *estado, int id, const char *origem, const char *destino,
                float peso, float distancia_km, float valor_euros);
void muda_estado_pedido(CentralState *estado, int i, int novo_estado);
int conta_pedidos_por_atribuir(CentralState *estado);

void *thread_recetora_pipe(void *arg);
void *thread_estafeta(void *arg);
void *thread_temporizador(void *arg);
void desbloqueia_thread_estafeta(EstafetaInfo *e);

#endif