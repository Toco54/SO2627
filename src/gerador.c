#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <sys/types.h>
#include "protocolo.h"
#include "utils.h"

// Flag mudada pelo handler do SIGTERM. É global porque o handler
// não recebe argumentos.
volatile sig_atomic_t terminar = 0;

// Tabela de locais usados para construir pedidos (palavras sem espaços, <= 15 caracteres)
#define NUM_LOCAIS 8
const char *locais[NUM_LOCAIS] = {
    "restaurante_ze", "isec", "estadio", "farmacia_lopes",
    "polo2", "baixa", "hospital", "estacao"
};


// Handler do SIGTERM: só muda a flag
void trata_sigterm(int s) {
    (void) s;
    terminar = 1;
}


// Devolve 0 se correu bem, -1 em erro
int configura_sinais(void) {
    struct sigaction sa;

    // SIGTERM: sem SA_RESTART, para interromper o sleep e o ciclo ver a flag
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = trata_sigterm;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGTERM, &sa, NULL) == -1)
        return -1;

    // SIGPIPE: ignorado. Se a central desaparecer, o write devolve
    // erro (EPIPE) em vez de terminar o gerador sem aviso
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_IGN;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGPIPE, &sa, NULL) == -1)
        return -1;

    return 0;
}


int main(int argc, char *argv[]) {
    int meu_id, intmin, intmax;
    int n = 1;
    int fd_pipe;
    long fflags;
    pid_t pid;
    char *endptr;
    char *central_pipe;
    char *env_intmin, *env_intmax;
    Mensagem msg;

    // ==========================================
    // 1. ARGUMENTOS E VARIÁVEIS DE AMBIENTE
    // ==========================================
    if (argc != 2) {
        fprintf(stderr, "Uso: %s <o-meu-id>\n", argv[0]);
        exit(EXIT_FAILURE);
    }

    meu_id = (int) strtol(argv[1], &endptr, 10);
    if (*endptr != '\0' || meu_id <= 0) {
        fprintf(stderr, "ERRO: o-meu-id tem de ser um inteiro positivo.\n");
        exit(EXIT_FAILURE);
    }

    central_pipe = getenv("CENTRAL_PIPE");
    if (central_pipe == NULL) {
        fprintf(stderr, "ERRO: Variavel de ambiente CENTRAL_PIPE e obrigatoria!\n");
        exit(EXIT_FAILURE);
    }

    env_intmin = getenv("INTMIN");
    env_intmax = getenv("INTMAX");
    intmin = (env_intmin) ? atoi(env_intmin) : DEF_INTMIN;
    intmax = (env_intmax) ? atoi(env_intmax) : DEF_INTMAX;

    if (intmin <= 0 || intmax < intmin) {
        fprintf(stderr, "ERRO: tem de ser INTMIN > 0 e INTMAX >= INTMIN.\n");
        exit(EXIT_FAILURE);
    }

    // ==========================================
    // 2. VERIFICAR A CENTRAL
    // ==========================================
    // O_NONBLOCK: o open não fica bloqueado à espera de um leitor.
    // Falha com ENOENT se o FIFO não existir, ou ENXIO se ninguém o tiver aberto para leitura.
    fd_pipe = open(central_pipe, O_WRONLY | O_NONBLOCK);
    if (fd_pipe == -1) {
        if (errno == ENOENT || errno == ENXIO)
            fprintf(stderr, "ERRO: A central nao esta em execucao.\n");
        else
            perror("ERRO ao abrir o CENTRAL_PIPE");
        exit(EXIT_FAILURE);
    }

    // Volta a pôr o pipe em modo bloqueante (como no exemplo do dicionário):
    // assim um write com o pipe cheio espera, em vez de falhar
    fflags = fcntl(fd_pipe, F_GETFL);
    fflags ^= O_NONBLOCK;
    fcntl(fd_pipe, F_SETFL, fflags);

    if (configura_sinais() == -1) {
        perror("ERRO ao configurar os sinais");
        close(fd_pipe);
        exit(EXIT_FAILURE);
    }

    // ==========================================
    // 3. PASSAR PARA BACKGROUND
    // ==========================================
    fflush(stdout);
    pid = fork();

    if (pid == -1) {
        perror("ERRO no fork");
        close(fd_pipe);
        exit(EXIT_FAILURE);
    }

    if (pid > 0) {
        // Processo pai: informa e termina, libertando a consola
        printf("Gerador %d a correr em background (PID %d).\n", meu_id, pid);
        exit(EXIT_SUCCESS);
    }

    // Processo filho: não lê nada do teclado
    close(STDIN_FILENO);

    // ==========================================
    // 4. CICLO DE GERAÇÃO DE PEDIDOS
    // ==========================================
    srand(time(NULL) ^ getpid());

    while (terminar == 0) {
        int id = meu_id * 1000 + n;
        int i_origem = rand() % NUM_LOCAIS;
        int i_destino = rand() % NUM_LOCAIS;
        float peso;

        // Origem e destino diferentes
        while (i_destino == i_origem)
            i_destino = rand() % NUM_LOCAIS;

        // Peso entre 0.5 e 25.0 kg, com uma casa decimal
        peso = (rand() % 246 + 5) / 10.0f;

        memset(&msg, 0, sizeof(msg));
        strncpy(msg.tipo, MSG_PEDIDO, TAM_TIPO - 1);
        snprintf(msg.corpo, TAM_CORPO, "%d %s %s %.1f",
                 id, locais[i_origem], locais[i_destino], peso);

        if (write_all(fd_pipe, &msg, sizeof(msg)) != sizeof(msg)) {
            // EPIPE: já ninguém lê o pipe (a central terminou)
            // EBADF: o descritor deixou de ser válido
            if (errno == EPIPE || errno == EBADF)
                fprintf(stderr, "\nGerador %d: a central terminou. A sair.\n", meu_id);
            break;
        }
        n++;

        if (terminar == 1)
            break;

        // Intervalo aleatório entre INTMIN e INTMAX segundos.
        // O SIGTERM interrompe o sleep.
        sleep(intmin + rand() % (intmax - intmin + 1));
    }

    // ==========================================
    // 5. ENCERRAMENTO
    // ==========================================
    close(fd_pipe);
    exit(EXIT_SUCCESS);
}