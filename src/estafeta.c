#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/select.h>
#include "estafeta.h"
#include "utils.h"

// Flag mudada pelo handler do SIGINT/SIGTERM. É global porque o
// handler não recebe argumentos.
volatile sig_atomic_t terminar_estafeta = 0;


// Handler do SIGINT e do SIGTERM: só muda a flag
void trata_sinal(int s) {
    (void) s;
    terminar_estafeta = 1;
}


// Devolve 0 se correu bem, -1 em erro
int configura_sinais(void) {
    struct sigaction sa;

    // SIGINT e SIGTERM: sem SA_RESTART, para que o select/open/pause
    // bloqueado seja interrompido e o programa veja a flag
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = trata_sinal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGINT, &sa, NULL) == -1)
        return -1;
    if (sigaction(SIGTERM, &sa, NULL) == -1)
        return -1;

    // SIGPIPE: ignorado. Um write para a central já desaparecida
    // devolve erro (EPIPE) em vez de terminar o estafeta sem limpar os pipes
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_IGN;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGPIPE, &sa, NULL) == -1)
        return -1;

    return 0;
}


void inicializa_estado(EstafetaState *e) {
    memset(e, 0, sizeof(EstafetaState));
    e->fd_c2e = -1;
    e->fd_e2c = -1;
    e->c2e_criado = 0;
    e->e2c_criado = 0;
}


// Fecha os descritores abertos e apaga os FIFOs que este estafeta criou
void liberta_recursos(EstafetaState *e) {
    if (e->fd_e2c != -1) {
        close(e->fd_e2c);
        e->fd_e2c = -1;
    }
    if (e->fd_c2e != -1) {
        close(e->fd_c2e);
        e->fd_c2e = -1;
    }
    if (e->e2c_criado) {
        unlink(e->pipe_e2c);
        e->e2c_criado = 0;
    }
    if (e->c2e_criado) {
        unlink(e->pipe_c2e);
        e->c2e_criado = 0;
    }
}


// Usada quando algo falha: liberta o que já foi criado e termina
void erro_e_encerra(EstafetaState *e, const char *msg) {
    fprintf(stderr, "ERRO: %s\n", msg);
    liberta_recursos(e);
    exit(EXIT_FAILURE);
}


// Devolve 1 se o username é válido, 0 se não
int valida_username(const char *username) {
    int tam = strlen(username);

    if (tam == 0 || tam >= MAX_USERNAME)
        return 0;
    if (strchr(username, ' ') != NULL)
        return 0;
    return 1;
}


int main(int argc, char *argv[]) {
    EstafetaState estado;
    MsgRegistoEstafeta registo;
    MsgRespostaRegisto resposta;
    char *env_pipe;
    int fd_central;
    int res;
    long fflags;
    fd_set fds;
    struct timeval tempo;

    inicializa_estado(&estado);

    // ==========================================
    // 1. ARGUMENTOS E VARIÁVEIS DE AMBIENTE
    // ==========================================
    if (argc != 2) {
        fprintf(stderr, "Uso: %s <username>\n", argv[0]);
        exit(EXIT_FAILURE);
    }

    if (valida_username(argv[1]) == 0) {
        fprintf(stderr, "ERRO: O username tem de ter entre 1 e %d caracteres, sem espacos.\n",
                MAX_USERNAME - 1);
        exit(EXIT_FAILURE);
    }
    strcpy(estado.username, argv[1]);

    env_pipe = getenv("CENTRAL_PIPE");
    if (env_pipe == NULL) {
        fprintf(stderr, "ERRO: Variavel de ambiente CENTRAL_PIPE e obrigatoria!\n");
        exit(EXIT_FAILURE);
    }
    if (strlen(env_pipe) >= MAX_PIPE_NAME) {
        fprintf(stderr, "ERRO: O nome do CENTRAL_PIPE e demasiado longo.\n");
        exit(EXIT_FAILURE);
    }
    strcpy(estado.central_pipe, env_pipe);

    // Sinais configurados antes de criar recursos: um Ctrl+C a meio
    // do arranque também acaba por limpar os pipes
    if (configura_sinais() == -1) {
        perror("ERRO ao configurar os sinais");
        exit(EXIT_FAILURE);
    }

    // ==========================================
    // 2. CRIAÇÃO DOS NAMED PIPES PRIVADOS
    // ==========================================
    // Nomes únicos: username + PID
    snprintf(estado.pipe_c2e, MAX_PIPE_NAME, "/tmp/entrega_c2e_%s_%d", estado.username, getpid());
    snprintf(estado.pipe_e2c, MAX_PIPE_NAME, "/tmp/entrega_e2c_%s_%d", estado.username, getpid());

    if (mkfifo(estado.pipe_c2e, 0666) == -1)
        erro_e_encerra(&estado, "Falha ao criar o pipe Central->Estafeta");
    estado.c2e_criado = 1;

    if (mkfifo(estado.pipe_e2c, 0666) == -1)
        erro_e_encerra(&estado, "Falha ao criar o pipe Estafeta->Central");
    estado.e2c_criado = 1;

    // Abre o c2e para leitura ANTES de enviar o registo.
    // O_NONBLOCK: o open não fica à espera de que a central o abra para escrita
    estado.fd_c2e = open(estado.pipe_c2e, O_RDONLY | O_NONBLOCK);
    if (estado.fd_c2e == -1)
        erro_e_encerra(&estado, "Falha ao abrir o pipe Central->Estafeta");

    // ==========================================
    // 3. ENVIO DO PEDIDO DE REGISTO
    // ==========================================
    // O_NONBLOCK: falha com ENOENT se o FIFO não existir,
    // ou ENXIO se ninguém o tiver aberto para leitura
    fd_central = open(estado.central_pipe, O_WRONLY | O_NONBLOCK);
    if (fd_central == -1) {
        if (errno == ENOENT || errno == ENXIO)
            erro_e_encerra(&estado, "A central nao esta em execucao.");
        else
            erro_e_encerra(&estado, "Falha ao abrir o CENTRAL_PIPE");
    }

    memset(&registo, 0, sizeof(registo));
    strncpy(registo.tipo, MSG_REGISTO_EST, TAM_TIPO - 1);
    strncpy(registo.dados.username, estado.username, MAX_USERNAME - 1);
    strncpy(registo.dados.pipe_c2e, estado.pipe_c2e, MAX_PIPE_NAME - 1);
    strncpy(registo.dados.pipe_e2c, estado.pipe_e2c, MAX_PIPE_NAME - 1);

    res = write_all(fd_central, &registo, sizeof(registo));
    close(fd_central); // a partir daqui só se usa o par c2e/e2c

    if (res != sizeof(registo))
        erro_e_encerra(&estado, "Falha ao enviar o registo para a central");

    printf("A aguardar resposta da central...\n");

    // ==========================================
    // 4. RECEÇÃO DA RESPOSTA DE REGISTO
    // ==========================================
    // select com timeout: se a central morrer durante o registo,
    // o estafeta não fica bloqueado para sempre
    FD_ZERO(&fds);
    FD_SET(estado.fd_c2e, &fds);
    tempo.tv_sec = TIMEOUT_CENTRAL_SEG;
    tempo.tv_usec = 0;

    res = select(estado.fd_c2e + 1, &fds, NULL, NULL, &tempo);

    if (res == -1) {
        if (terminar_estafeta)
            erro_e_encerra(&estado, "Arranque interrompido pelo utilizador.");
        erro_e_encerra(&estado, "Falha no select");
    }
    if (res == 0)
        erro_e_encerra(&estado, "A central nao respondeu ao registo.");

    // Há dados: volta a pôr o c2e em modo bloqueante para ler
    // a resposta completa (como no exemplo do dicionário)
    fflags = fcntl(estado.fd_c2e, F_GETFL);
    fflags ^= O_NONBLOCK;
    fcntl(estado.fd_c2e, F_SETFL, fflags);

    if (read_all(estado.fd_c2e, &resposta, sizeof(resposta)) != sizeof(resposta))
        erro_e_encerra(&estado, "Resposta incompleta da central.");

    if (strcmp(resposta.tipo, MSG_RESP_REGISTO) != 0)
        erro_e_encerra(&estado, "Resposta inesperada da central.");

    if (resposta.aceite == 0) {
        // Recusado (username em uso, MAXESTAFETAS atingido, ...)
        fprintf(stderr, "Registo recusado pela central: %s\n", resposta.motivo);
        liberta_recursos(&estado);
        exit(EXIT_FAILURE);
    }

    // Aceite: a central já abriu (ou vai abrir) o e2c para leitura.
    // Este open bloqueia até haver leitor; um Ctrl+C interrompe-o.
    estado.fd_e2c = open(estado.pipe_e2c, O_WRONLY);
    if (estado.fd_e2c == -1) {
        if (terminar_estafeta)
            erro_e_encerra(&estado, "Arranque interrompido pelo utilizador.");
        erro_e_encerra(&estado, "Falha ao abrir o pipe Estafeta->Central");
    }

    estado.estado = ESTADO_LIVRE;
    estado.entregas_concluidas = 0;
    estado.ganhos_totais = 0.0f;

    printf("Ligado a central como '%s'. Pronto para receber pedidos.\n", estado.username);

    // ==========================================
    // CICLO PRINCIPAL -> Issue #4
    // Por agora o estafeta fica só à espera de SIGINT/SIGTERM.
    // ==========================================
    while (terminar_estafeta == 0)
        pause();

    printf("\nA sair...\n");
    liberta_recursos(&estado);
    return 0;
}