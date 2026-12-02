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
#include <time.h>
#include "estafeta.h"
#include "utils.h"

// Flag mudada pelo handler do SIGINT/SIGTERM. É global porque o
// handler não recebe argumentos.
volatile sig_atomic_t terminar_estafeta = 0;

// Intervalo (segundos) entre sinais de vida (Ping) enviados à central
#define INTERVALO_PING 3

// Cache dos últimos anúncios recebidos: quando o colaborador faz
// "aceita <id>", os dados do pedido vêm daqui
#define MAX_CACHE MAX_PEDIDOS_ESPERA

typedef struct {
    MsgAnuncioPedido anuncios[MAX_CACHE];
    int total;          // quantos lugares já estão ocupados (até MAX_CACHE)
    int proximo;        // posição onde entra o próximo anúncio (circular)
    int id_pendente;    // pedido aceite à espera de resposta (-1 = nenhum)
} CacheAnuncios;


// Handler do SIGINT e do SIGTERM: só muda a flag
void trata_sinal(int s) {
    (void) s;
    terminar_estafeta = 1;
}


// Devolve 0 se correu bem, -1 em erro
int configura_sinais(void) {
    struct sigaction sa;

    // SIGINT e SIGTERM: sem SA_RESTART, para que o select/open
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


// ============================================================
// FUNÇÕES DO CICLO PRINCIPAL (Issue #4)
// ============================================================

void mostra_prompt(void) {
    printf("> ");
    fflush(stdout);
}


// Envia uma MsgAcaoEstafeta à central pelo pipe e2c.
// Devolve 0 se correu bem, -1 se falhou (ex.: EPIPE = central morreu)
int envia_acao(EstafetaState *e, const char *tipo, int id_pedido) {
    MsgAcaoEstafeta acao;

    memset(&acao, 0, sizeof(acao));
    strncpy(acao.tipo, tipo, TAM_TIPO - 1);
    strncpy(acao.username, e->username, MAX_USERNAME - 1);
    acao.id_pedido = id_pedido;

    if (write_all(e->fd_e2c, &acao, sizeof(acao)) != sizeof(acao))
        return -1;
    return 0;
}


void guarda_na_cache(CacheAnuncios *c, MsgAnuncioPedido *a) {
    c->anuncios[c->proximo] = *a;
    c->proximo = (c->proximo + 1) % MAX_CACHE;
    if (c->total < MAX_CACHE)
        c->total++;
}


// Devolve o anúncio com esse id, ou NULL se não estiver na cache
MsgAnuncioPedido *procura_na_cache(CacheAnuncios *c, int id) {
    int i;
    for (i = 0; i < c->total; i++)
        if (c->anuncios[i].id_pedido == id)
            return &c->anuncios[i];
    return NULL;
}


// Lê e trata uma mensagem do pipe c2e.
// Primeiro lê os 12 bytes do tipo e, conforme o tipo, lê o resto
// da estrutura para a posição a seguir ao tipo.
// Devolve 0 para continuar, 1 para terminar o estafeta.
int trata_mensagem_central(EstafetaState *e, CacheAnuncios *c) {
    char tipo[TAM_TIPO];
    int res;

    res = read_all(e->fd_c2e, tipo, TAM_TIPO);

    if (res == -1 && errno == EINTR)
        return 0;   // interrompido por sinal: o ciclo vê a flag

    if (res != TAM_TIPO) {
        // EOF (0) ou erro: todos os escritores fecharam o pipe
        // -> a central terminou (inclusive com kill -9)
        printf("\nLigacao da central perdida. A terminar...\n");
        return 1;
    }

    if (strcmp(tipo, MSG_ANUNCIO) == 0) {
        MsgAnuncioPedido anuncio;
        memcpy(anuncio.tipo, tipo, TAM_TIPO);
        if (read_all(e->fd_c2e, (char *) &anuncio + TAM_TIPO,
                     sizeof(anuncio) - TAM_TIPO) != (int) (sizeof(anuncio) - TAM_TIPO)) {
            printf("\nLigacao da central perdida. A terminar...\n");
            return 1;
        }

        guarda_na_cache(c, &anuncio);

        // Só mostra anúncios a quem está livre
        if (e->estado == ESTADO_LIVRE) {
            printf("\n[NOVO PEDIDO] #%d: %s -> %s | %.1f kg | %.2f euros | aceitar em %d s\n",
                   anuncio.id_pedido, anuncio.origem, anuncio.destino,
                   anuncio.peso, anuncio.valor_euros, anuncio.tempo_restante);
            mostra_prompt();
        }
    }
    else if (strcmp(tipo, MSG_RESP_ACEITA) == 0 || strcmp(tipo, MSG_ENCERRA) == 0) {
        MsgRespostaCentral resp;
        memcpy(resp.tipo, tipo, TAM_TIPO);
        if (read_all(e->fd_c2e, (char *) &resp + TAM_TIPO,
                     sizeof(resp) - TAM_TIPO) != (int) (sizeof(resp) - TAM_TIPO)) {
            printf("\nLigacao da central perdida. A terminar...\n");
            return 1;
        }

        if (strcmp(tipo, MSG_ENCERRA) == 0) {
            printf("\nA central encerrou: %s\n", resp.mensagem);
            return 1;
        }

        // Resposta a um "aceita"
        if (resp.sucesso == 1) {
            MsgAnuncioPedido *a = procura_na_cache(c, c->id_pendente);

            memset(&e->entrega_atual, 0, sizeof(EntregaAtual));
            e->entrega_atual.id_pedido = c->id_pendente;
            if (a != NULL) {
                strcpy(e->entrega_atual.origem, a->origem);
                strcpy(e->entrega_atual.destino, a->destino);
                e->entrega_atual.peso = a->peso;
                e->entrega_atual.valor_euros = a->valor_euros;
            }
            e->estado = ESTADO_OCUPADO;
            printf("\nPedido #%d atribuido! Boa entrega.\n", c->id_pendente);
        } else {
            printf("\nPedido #%d nao atribuido: %s\n", c->id_pendente, resp.mensagem);
        }
        c->id_pendente = -1;
        mostra_prompt();
    }
    else {
        printf("\nMensagem desconhecida da central: '%s'\n", tipo);
        mostra_prompt();
    }

    return 0;
}


// Lê e executa um comando do colaborador.
// Devolve 0 para continuar, 1 para terminar o estafeta.
int trata_comando(EstafetaState *e, CacheAnuncios *c) {
    char linha[256];
    char *comando, *arg, *extra;

    if (fgets(linha, sizeof(linha), stdin) == NULL) {
        // EOF (Ctrl+D) ou interrompido por sinal
        if (terminar_estafeta)
            return 0;
        printf("\nFim do input. A sair...\n");
        envia_acao(e, MSG_SAI, (e->estado == ESTADO_OCUPADO) ? e->entrega_atual.id_pedido : -1);
        return 1;
    }

    linha[strcspn(linha, "\n")] = '\0';

    comando = strtok(linha, " ");
    if (comando == NULL) {
        mostra_prompt();
        return 0;
    }
    arg = strtok(NULL, " ");
    extra = strtok(NULL, " ");

    if (strcmp(comando, "aceita") == 0) {
        char *endptr;
        long id;

        if (arg == NULL || extra != NULL) {
            printf("ERRO: Uso: aceita <id>\n");
        } else {
            id = strtol(arg, &endptr, 10);
            if (*endptr != '\0' || id <= 0) {
                printf("ERRO: O id tem de ser um inteiro positivo.\n");
            } else if (e->estado == ESTADO_OCUPADO) {
                printf("ERRO: Ja tem uma entrega em curso (#%d). Termine-a primeiro.\n",
                       e->entrega_atual.id_pedido);
            } else if (c->id_pendente != -1) {
                printf("ERRO: Aguarde a resposta ao pedido #%d.\n", c->id_pendente);
            } else {
                c->id_pendente = (int) id;
                if (envia_acao(e, MSG_ACEITA, (int) id) == -1) {
                    printf("Ligacao da central perdida. A terminar...\n");
                    return 1;
                }
                printf("Pedido de aceitacao do #%ld enviado. A aguardar resposta...\n", id);
            }
        }
    }
    else if (strcmp(comando, "entregue") == 0) {
        if (arg != NULL) {
            printf("ERRO: O comando 'entregue' nao aceita parametros.\n");
        } else if (e->estado != ESTADO_OCUPADO) {
            printf("ERRO: Nao tem nenhuma entrega em curso.\n");
        } else {
            if (envia_acao(e, MSG_ENTREGUE, e->entrega_atual.id_pedido) == -1) {
                printf("Ligacao da central perdida. A terminar...\n");
                return 1;
            }
            e->ganhos_totais += e->entrega_atual.valor_euros;
            e->entregas_concluidas++;
            e->estado = ESTADO_LIVRE;
            printf("Entrega #%d concluida. Ganhou %.2f euros.\n",
                   e->entrega_atual.id_pedido, e->entrega_atual.valor_euros);
        }
    }
    else if (strcmp(comando, "estado") == 0) {
        if (arg != NULL) {
            printf("ERRO: O comando 'estado' nao aceita parametros.\n");
        } else if (e->estado == ESTADO_LIVRE) {
            printf("Estado: LIVRE\n");
        } else {
            printf("Estado: OCUPADO - pedido #%d: %s -> %s | %.1f kg | %.2f euros\n",
                   e->entrega_atual.id_pedido, e->entrega_atual.origem,
                   e->entrega_atual.destino, e->entrega_atual.peso,
                   e->entrega_atual.valor_euros);
        }
    }
    else if (strcmp(comando, "ganhos") == 0) {
        if (arg != NULL) {
            printf("ERRO: O comando 'ganhos' nao aceita parametros.\n");
        } else {
            printf("Entregas concluidas: %d | Ganhos totais: %.2f euros\n",
                   e->entregas_concluidas, e->ganhos_totais);
        }
    }
    else if (strcmp(comando, "sai") == 0) {
        if (arg != NULL) {
            printf("ERRO: O comando 'sai' nao aceita parametros.\n");
        } else {
            int id = (e->estado == ESTADO_OCUPADO) ? e->entrega_atual.id_pedido : -1;
            envia_acao(e, MSG_SAI, id);   // se falhar, sai na mesma
            if (id != -1)
                printf("A central foi avisada de que a entrega #%d nao sera concluida.\n", id);
            printf("A sair...\n");
            return 1;
        }
    }
    else {
        printf("ERRO: Comando desconhecido '%s'\n", comando);
    }

    mostra_prompt();
    return 0;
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
    // 5. CICLO PRINCIPAL (Issue #4)
    // select sobre o teclado (stdin) e o pipe c2e, com timeout,
    // para atender os dois sem espera ativa
    // ==========================================
    CacheAnuncios cache;
    time_t ultimo_ping = time(NULL);
    int sair = 0;

    memset(&cache, 0, sizeof(cache));
    cache.id_pendente = -1;

    printf("Comandos: aceita <id> | entregue | estado | ganhos | sai\n");
    mostra_prompt();

    while (sair == 0 && terminar_estafeta == 0) {
        FD_ZERO(&fds);
        FD_SET(STDIN_FILENO, &fds);
        FD_SET(estado.fd_c2e, &fds);
        tempo.tv_sec = INTERVALO_PING;
        tempo.tv_usec = 0;

        res = select(estado.fd_c2e + 1, &fds, NULL, NULL, &tempo);

        if (res == -1) {
            if (errno == EINTR)
                continue;           // sinal: o while vê a flag
            perror("ERRO no select");
            break;
        }

        if (res > 0) {
            if (FD_ISSET(estado.fd_c2e, &fds))
                sair = trata_mensagem_central(&estado, &cache);

            if (sair == 0 && FD_ISSET(STDIN_FILENO, &fds))
                sair = trata_comando(&estado, &cache);
        }

        // Sinal de vida: a cada INTERVALO_PING segundos, haja ou não
        // atividade (assim a central recebe-o mesmo com muitos anúncios)
        if (sair == 0 && time(NULL) - ultimo_ping >= INTERVALO_PING) {
            if (envia_acao(&estado, MSG_PING, -1) == -1) {
                printf("\nLigacao da central perdida. A terminar...\n");
                sair = 1;
            }
            ultimo_ping = time(NULL);
        }
    }

    if (terminar_estafeta)
        printf("\nSinal recebido. A sair...\n");

    // ==========================================
    // 6. ENCERRAMENTO
    // ==========================================
    liberta_recursos(&estado);
    exit(EXIT_SUCCESS);
}