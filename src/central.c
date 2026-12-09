#include "central.h" // primeiro, para o _POSIX_C_SOURCE valer para os includes de sistema
#include <signal.h>
#include "utils.h"

// Flag mudada pelo handler do SIGINT. É global porque o handler
// não recebe argumentos; o encerramento é feito no fluxo normal.
volatile sig_atomic_t terminar_sistema = 0;


void zera_dados_controlo(DadosControlo *pdc) {
    pdc->lock_criado = -1;
    pdc->pipe_c2t[0] = -1;
    pdc->pipe_c2t[1] = -1;
    pdc->pipe_t2c[0] = -1;
    pdc->pipe_t2c[1] = -1;
    pdc->pid_tarifador = -1;
    pdc->sync_criada = 0;
    pdc->estado = NULL;
    pdc->central_pipe_criado = 0;
    pdc->fd_central_pipe = -1;
    pdc->recetora_criada = 0;
    pdc->ptd_recetora = NULL;
    pdc->temporizador_criada = 0;
}


// Liberta os recursos registados, pela ordem inversa da criação
void liberta_recursos(DadosControlo *pdc) {

    if (pdc->temporizador_criada) {
        terminar_sistema = 1;
        pthread_mutex_lock(&pdc->estado->mut_estado);
        pthread_cond_broadcast(&pdc->estado->cond_encerra);
        pthread_mutex_unlock(&pdc->estado->mut_estado);
        pthread_join(pdc->tid_temporizador, NULL);
        pdc->temporizador_criada = 0;
    }
    
    // 1. Thread recetora: põe a flag continua a 0 e escreve uma mensagem
    //    no CENTRAL_PIPE para desbloquear o read onde ela está parada
    //    (estratégia do exemplo "Input com threads"); depois espera por ela
    if (pdc->recetora_criada) {
        Mensagem msg;

        pdc->ptd_recetora->continua = 0;
        memset(&msg, 0, sizeof(msg));
        strncpy(msg.tipo, MSG_ENCERRA, TAM_TIPO - 1);
        write_all(pdc->fd_central_pipe, &msg, sizeof(msg));
        pthread_join(pdc->tid_recetora, NULL);
        pdc->recetora_criada = 0;
    }


// 2. Estafetas ligados
    if (pdc->sync_criada) {
        CentralState *st = pdc->estado;
        MsgRespostaCentral msg_enc;
        int i;

        memset(&msg_enc, 0, sizeof(msg_enc));
        strncpy(msg_enc.tipo, MSG_ENCERRA, TAM_TIPO - 1);
        msg_enc.sucesso = 1;
        strncpy(msg_enc.mensagem, "Central encerrada pelo administrador",
                sizeof(msg_enc.mensagem) - 1);

        // 2a. Avisa todos os estafetas ligados (MSG_ENCERRA) e pede às
        //     threads dedicadas para terminar: continua = 0 e desbloqueia o read
        pthread_mutex_lock(&st->mut_estado);
        for (i = 0; i < MAX_ESTAFETAS_LIMITE; i++) {
            if (st->estafetas[i].ativo) {
                if (st->estafetas[i].fd_c2e != -1)
                    write_all(st->estafetas[i].fd_c2e, &msg_enc, sizeof(msg_enc));
                if (st->threads_estafeta[i].criada) {
                    st->threads_estafeta[i].continua = 0;
                    desbloqueia_thread_estafeta(&st->estafetas[i]);
                }
            }
        }
        pthread_mutex_unlock(&st->mut_estado);

        // 2b. Espera por todas (sem ter o mut_estado, que elas podem precisar)
        for (i = 0; i < MAX_ESTAFETAS_LIMITE; i++) {
            if (st->threads_estafeta[i].criada) {
                pthread_join(st->threads_estafeta[i].tid, NULL);
                st->threads_estafeta[i].criada = 0;
            }
        }

        // 2c. Fecha os pipes dos estafetas (o estafeta recebe EOF no c2e,
        //     percebe que a central terminou e sai)
        pthread_mutex_lock(&st->mut_estado);
        for (i = 0; i < MAX_ESTAFETAS_LIMITE; i++)
            if (st->estafetas[i].ativo)
                remove_estafeta(st, i);
        pthread_mutex_unlock(&st->mut_estado);
    }

    // 3. Fecha a escrita para o tarifador: ele recebe EOF no stdin e termina
    if (pdc->pipe_c2t[1] != -1) {
        close(pdc->pipe_c2t[1]);
        pdc->pipe_c2t[1] = -1;
    }
    if (pdc->pipe_c2t[0] != -1) {
        close(pdc->pipe_c2t[0]);
        pdc->pipe_c2t[0] = -1;
    }

    // 4. Espera que o tarifador termine (sem deixar zombie)
    if (pdc->pid_tarifador > 0) {
        printf("A aguardar terminacao do tarifador (PID %d)...\n", pdc->pid_tarifador);
        waitpid(pdc->pid_tarifador, NULL, 0);
        pdc->pid_tarifador = -1;
    }

    // 5. Fecha o pipe de onde lia as respostas
    if (pdc->pipe_t2c[0] != -1) {
        close(pdc->pipe_t2c[0]);
        pdc->pipe_t2c[0] = -1;
    }
    if (pdc->pipe_t2c[1] != -1) {
        close(pdc->pipe_t2c[1]);
        pdc->pipe_t2c[1] = -1;
    }

    // 6. Fecha e apaga o CENTRAL_PIPE
    if (pdc->fd_central_pipe != -1) {
        close(pdc->fd_central_pipe);
        pdc->fd_central_pipe = -1;
    }
    if (pdc->central_pipe_criado) {
        unlink(pdc->estado->central_pipe);
        pdc->central_pipe_criado = 0;
    }

    // 7. Destrói os mutexes e a variável condicional
    if (pdc->sync_criada) {
        destroi_sincronizacao(pdc->estado);
        pdc->sync_criada = 0;
    }

    // 8. Apaga o lock (instância única)
    if (pdc->lock_criado != -1) {
        unlink(LOCK_FILE);
        pdc->lock_criado = -1;
    }
}


// Usada quando algo falha: liberta o que já foi criado e termina
void erro_e_encerra(DadosControlo *pdc, const char *msg) {
    fprintf(stderr, "ERRO: %s\n", msg);
    liberta_recursos(pdc);
    exit(EXIT_FAILURE);
}


// Devolve 0 se esta é a única central, -1 se já existe outra
int verifica_instancia_unica(void) {
    // O_EXCL: o open falha se o ficheiro já existir
    int fd = open(LOCK_FILE, O_CREAT | O_EXCL | O_RDWR, 0666);

    if (fd == -1)
        return -1;

    close(fd);
    return 0;
}


// Devolve 0 se correu bem, -1 se falta o CENTRAL_PIPE
int inicializa_estado(CentralState *estado) {
    int i;

    memset(&estado->stats, 0, sizeof(Estatisticas));

    // Arrays de estafetas e pedidos: todos os slots livres
    for (i = 0; i < MAX_ESTAFETAS_LIMITE; i++) {
        memset(&estado->estafetas[i], 0, sizeof(EstafetaInfo));
        estado->estafetas[i].ativo = 0;
        estado->estafetas[i].fd_c2e = -1;
        estado->estafetas[i].fd_e2c = -1;
        estado->estafetas[i].id_pedido_atual = -1;
        estado->threads_estafeta[i].criada = 0;
        estado->threads_estafeta[i].continua = 0;
        estado->threads_estafeta[i].indice = i;
        estado->threads_estafeta[i].estado = estado;
    }
    estado->num_estafetas_ativos = 0;

    for (i = 0; i < MAX_TOTAL_PEDIDOS; i++) {
        memset(&estado->pedidos[i], 0, sizeof(PedidoInfo));
        estado->pedidos[i].estado = PEDIDO_INATIVO;
    }
    estado->num_pedidos_por_atribuir = 0;

    char *env_max = getenv("MAXESTAFETAS");
    char *env_prazo = getenv("PRAZOACEITA");
    char *env_bindir = getenv("BINDIR");
    char *env_pipe = getenv("CENTRAL_PIPE");

    estado->max_estafetas = (env_max) ? atoi(env_max) : DEF_MAXESTAFETAS;
    estado->prazo_aceita = (env_prazo) ? atoi(env_prazo) : DEF_PRAZOACEITA;

    if (env_bindir) {
        strncpy(estado->bin_dir, env_bindir, sizeof(estado->bin_dir) - 1);
        estado->bin_dir[sizeof(estado->bin_dir) - 1] = '\0';
    } else {
        strcpy(estado->bin_dir, "."); // diretoria atual por omissão
    }

    if (env_pipe == NULL)
        return -1;

    strncpy(estado->central_pipe, env_pipe, sizeof(estado->central_pipe) - 1);
    estado->central_pipe[sizeof(estado->central_pipe) - 1] = '\0';
    return 0;
}


// Inicializa os mutexes e a variável condicional.
// Devolve 0 se correu bem, -1 em erro.
int inicializa_sincronizacao(CentralState *estado) {
    if (pthread_mutex_init(&estado->mut_estado, NULL) != 0)
        return -1;
    if (pthread_mutex_init(&estado->mut_tarifador, NULL) != 0) {
        pthread_mutex_destroy(&estado->mut_estado);
        return -1;
    }
    if (pthread_mutex_init(&estado->mut_stdout, NULL) != 0) {
        pthread_mutex_destroy(&estado->mut_tarifador);
        pthread_mutex_destroy(&estado->mut_estado);
        return -1;
    }
    if (pthread_cond_init(&estado->cond_encerra, NULL) != 0) {
        pthread_mutex_destroy(&estado->mut_stdout);
        pthread_mutex_destroy(&estado->mut_tarifador);
        pthread_mutex_destroy(&estado->mut_estado);
        return -1;
    }
    return 0;
}


void destroi_sincronizacao(CentralState *estado) {
    pthread_cond_destroy(&estado->cond_encerra);
    pthread_mutex_destroy(&estado->mut_stdout);
    pthread_mutex_destroy(&estado->mut_tarifador);
    pthread_mutex_destroy(&estado->mut_estado);
}


// ============================================================
// GESTÃO DOS ARRAYS DE ESTAFETAS E PEDIDOS
// Todas estas funções assumem que quem as chama JÁ TEM o mut_estado.
// ============================================================

// Devolve o índice do estafeta com esse username, ou -1
int procura_estafeta(CentralState *estado, const char *username) {
    int i;
    for (i = 0; i < MAX_ESTAFETAS_LIMITE; i++)
        if (estado->estafetas[i].ativo && strcmp(estado->estafetas[i].username, username) == 0)
            return i;
    return -1;
}


// Ocupa um slot livre com um novo estafeta.
// Devolve o índice, ou -1 se já está no máximo (max_estafetas).
// (A verificação de username repetido é feita antes, com procura_estafeta.)
int adiciona_estafeta(CentralState *estado, const char *username,
                      const char *pipe_c2e, const char *pipe_e2c) {
    int i;

    if (estado->num_estafetas_ativos >= estado->max_estafetas)
        return -1;

    for (i = 0; i < MAX_ESTAFETAS_LIMITE; i++) {
        if (estado->estafetas[i].ativo == 0) {
            EstafetaInfo *e = &estado->estafetas[i];

            memset(e, 0, sizeof(EstafetaInfo));
            e->ativo = 1;
            strncpy(e->username, username, MAX_USERNAME - 1);
            strncpy(e->pipe_c2e, pipe_c2e, MAX_PIPE_NAME - 1);
            strncpy(e->pipe_e2c, pipe_e2c, MAX_PIPE_NAME - 1);
            e->fd_c2e = -1;
            e->fd_e2c = -1;
            e->estado = ESTADO_LIVRE;
            e->id_pedido_atual = -1;
            e->entregas_concluidas = 0;
            e->total_ganho = 0.0f;
            e->ultima_atividade = time(NULL);
            estado->num_estafetas_ativos++;
            return i;
        }
    }
    return -1;
}


// Liberta o slot do estafeta: fecha os descritores e apaga os pipes
// (o unlink cobre o caso de o estafeta ter morrido sem limpar)
void remove_estafeta(CentralState *estado, int i) {
    EstafetaInfo *e = &estado->estafetas[i];

    if (e->ativo == 0)
        return;

    if (e->fd_c2e != -1) {
        close(e->fd_c2e);
        e->fd_c2e = -1;
    }
    if (e->fd_e2c != -1) {
        close(e->fd_e2c);
        e->fd_e2c = -1;
    }
    unlink(e->pipe_c2e);
    unlink(e->pipe_e2c);

    e->ativo = 0;
    estado->num_estafetas_ativos--;
}


// Devolve o índice do pedido ativo com esse id, ou -1
int procura_pedido(CentralState *estado, int id) {
    int i;
    for (i = 0; i < MAX_TOTAL_PEDIDOS; i++)
        if (estado->pedidos[i].estado != PEDIDO_INATIVO && estado->pedidos[i].id == id)
            return i;
    return -1;
}


// Cria um pedido POR_ATRIBUIR num slot livre.
// Devolve o índice, ou -1 se já há 30 pedidos por atribuir
// (o 31º é descartado) ou não há slots livres.
int cria_pedido(CentralState *estado, int id, const char *origem, const char *destino,
                float peso, float distancia_km, float valor_euros) {
    int i;

    if (estado->num_pedidos_por_atribuir >= MAX_PEDIDOS_ESPERA)
        return -1;

    for (i = 0; i < MAX_TOTAL_PEDIDOS; i++) {
        if (estado->pedidos[i].estado == PEDIDO_INATIVO) {
            PedidoInfo *p = &estado->pedidos[i];

            memset(p, 0, sizeof(PedidoInfo));
            p->estado = PEDIDO_POR_ATRIBUIR;
            p->id = id;
            strncpy(p->origem, origem, MAX_LOCAL - 1);
            strncpy(p->destino, destino, MAX_LOCAL - 1);
            p->peso = peso;
            p->distancia_km = distancia_km;
            p->valor_euros = valor_euros;
            p->tempo_restante = estado->prazo_aceita;
            p->estafeta_username[0] = '\0';
            estado->num_pedidos_por_atribuir++;
            return i;
        }
    }
    return -1;
}


// Muda o estado de um pedido e mantém o contador de POR_ATRIBUIR certo.
// Se o novo estado for CONCLUIDO, EXPIRADO ou PERDIDO, o slot é libertado.
// O tempo_restante não é mexido: fica "pausado" enquanto EM_CURSO e
// é retomado se o pedido voltar a POR_ATRIBUIR.
void muda_estado_pedido(CentralState *estado, int i, int novo_estado) {
    PedidoInfo *p = &estado->pedidos[i];

    if (p->estado == PEDIDO_POR_ATRIBUIR)
        estado->num_pedidos_por_atribuir--;
    if (novo_estado == PEDIDO_POR_ATRIBUIR)
        estado->num_pedidos_por_atribuir++;

    if (novo_estado != PEDIDO_EM_CURSO)
        p->estafeta_username[0] = '\0';

    if (novo_estado == PEDIDO_CONCLUIDO || novo_estado == PEDIDO_EXPIRADO ||
        novo_estado == PEDIDO_PERDIDO)
        p->estado = PEDIDO_INATIVO;   // slot livre outra vez
    else
        p->estado = novo_estado;
}


int conta_pedidos_por_atribuir(CentralState *estado) {
    return estado->num_pedidos_por_atribuir;
}


// Handler do SIGINT: só muda a flag
void trata_sigint(int s) {
    (void) s;
    terminar_sistema = 1;
}


// Devolve 0 se correu bem, -1 em erro
int configura_sinais(void) {
    struct sigaction sa;

    // SIGINT: sem SA_RESTART, para que o fgets bloqueado seja
    // interrompido e o ciclo da consola veja a flag
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = trata_sigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGINT, &sa, NULL) == -1)
        return -1;

    // SIGPIPE: ignorado. Um write para um pipe sem leitor passa
    // a devolver erro em vez de terminar a central
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_IGN;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGPIPE, &sa, NULL) == -1)
        return -1;

    return 0;
}


// Envia "<origem> <destino> <peso>" ao tarifador e lê "<distancia_km> <valor_euros>".
// Devolve 0 se correu bem, -1 em erro.
// O par write/read é feito com o mut_tarifador, para que pedidos de
// várias threads não misturem as respostas do tarifador.
// Em caso de erro, a mensagem fica em "erro" (quem chama é que a escreve).
int tarifa_pedido(DadosControlo *pdc, CentralState *estado,
                  const char *origem, const char *destino, const char *peso_str,
                  float *distancia_km, float *valor_euros, char *erro, int tam_erro) {
    char mensagem[128];
    char resposta[128];
    int tam, res;

    tam = snprintf(mensagem, sizeof(mensagem), "%s %s %s\n", origem, destino, peso_str);

    pthread_mutex_lock(&estado->mut_tarifador);
    if (write_all(pdc->pipe_c2t[1], mensagem, tam) != tam) {
        pthread_mutex_unlock(&estado->mut_tarifador);
        snprintf(erro, tam_erro, "ERRO ao escrever para o tarifador");
        return -1;
    }
    res = read_line_fd(pdc->pipe_t2c[0], resposta, sizeof(resposta));
    pthread_mutex_unlock(&estado->mut_tarifador);

    if (res <= 0) {
        snprintf(erro, tam_erro, "ERRO ao ler a resposta do tarifador");
        return -1;
    }

    if (sscanf(resposta, "%f %f", distancia_km, valor_euros) != 2) {
        snprintf(erro, tam_erro, "ERRO: resposta invalida do tarifador: [%s]", resposta);
        return -1;
    }

    return 0;
}


// ============================================================
// THREAD RECETORA DO CENTRAL_PIPE (Issue #6)
// ============================================================

// Escreve uma linha no terminal do administrador sem se misturar com
// outras threads, e volta a mostrar o prompt da consola.
// Pode ser chamada com o mut_estado adquirido (estado -> stdout).
void escreve_log(CentralState *estado, const char *texto) {
    pthread_mutex_lock(&estado->mut_stdout);
    printf("\n%s\nCentral > ", texto);
    fflush(stdout);
    pthread_mutex_unlock(&estado->mut_stdout);
}


// Envia o anúncio de um pedido a um estafeta.
// Assume que quem chama já tem o mut_estado.
void envia_anuncio(EstafetaInfo *e, PedidoInfo *p) {
    MsgAnuncioPedido anuncio;

    memset(&anuncio, 0, sizeof(anuncio));
    strncpy(anuncio.tipo, MSG_ANUNCIO, TAM_TIPO - 1);
    anuncio.id_pedido = p->id;
    strncpy(anuncio.origem, p->origem, MAX_LOCAL - 1);
    strncpy(anuncio.destino, p->destino, MAX_LOCAL - 1);
    anuncio.peso = p->peso;
    anuncio.valor_euros = p->valor_euros;
    anuncio.tempo_restante = p->tempo_restante;

    // Se falhar (estafeta desapareceu), é tratado na deteção de estafetas (Issue #8)
    write_all(e->fd_c2e, &anuncio, sizeof(anuncio));
}


// Mensagem "pedido" vinda de um gerador
void trata_pedido_gerador(DadosRecetora *ptd, Mensagem *msg) {
    CentralState *st = ptd->estado;
    char texto[512], erro[256], origem[64], destino[64], peso_str[32];
    int id, i, idx;
    float peso, distancia_km, valor_euros;

    // Corpo: "<id> <origem> <destino> <peso>"
    msg->corpo[TAM_CORPO - 1] = '\0';
    if (sscanf(msg->corpo, "%d %63s %63s %f", &id, origem, destino, &peso) != 4 ||
        id <= 0 || peso <= 0.0f ||
        strlen(origem) > MAX_LOCAL - 1 || strlen(destino) > MAX_LOCAL - 1) {
        snprintf(texto, sizeof(texto), "[PEDIDO] Mensagem invalida descartada: '%s'", msg->corpo);
        escreve_log(st, texto);
        return;
    }

    // 1. Há espaço? O id é novo?
    pthread_mutex_lock(&st->mut_estado);
    if (st->num_pedidos_por_atribuir >= MAX_PEDIDOS_ESPERA) {
        pthread_mutex_unlock(&st->mut_estado);
        snprintf(texto, sizeof(texto),
                 "[PEDIDO] #%d descartado: ja existem %d pedidos por atribuir.", id, MAX_PEDIDOS_ESPERA);
        escreve_log(st, texto);
        return;
    }
    if (procura_pedido(st, id) != -1) {
        pthread_mutex_unlock(&st->mut_estado);
        snprintf(texto, sizeof(texto), "[PEDIDO] #%d descartado: ja existe um pedido com esse id.", id);
        escreve_log(st, texto);
        return;
    }
    pthread_mutex_unlock(&st->mut_estado);

    // 2. Tarifa, SEM o mut_estado (a tarifa_pedido adquire o mut_tarifador)
    snprintf(peso_str, sizeof(peso_str), "%.2f", peso);
    if (tarifa_pedido(ptd->controlo, st, origem, destino, peso_str,
                      &distancia_km, &valor_euros, erro, sizeof(erro)) == -1) {
        snprintf(texto, sizeof(texto), "[PEDIDO] #%d descartado: %s", id, erro);
        escreve_log(st, texto);
        return;
    }

    // 3. Insere o pedido e anuncia-o aos estafetas livres
    pthread_mutex_lock(&st->mut_estado);
    idx = cria_pedido(st, id, origem, destino, peso, distancia_km, valor_euros);
    if (idx == -1) {
        // a fila encheu entretanto
        pthread_mutex_unlock(&st->mut_estado);
        snprintf(texto, sizeof(texto),
                 "[PEDIDO] #%d descartado: ja existem %d pedidos por atribuir.", id, MAX_PEDIDOS_ESPERA);
        escreve_log(st, texto);
        return;
    }
    st->stats.recebidos++;

    for (i = 0; i < MAX_ESTAFETAS_LIMITE; i++) {
        EstafetaInfo *e = &st->estafetas[i];
        if (e->ativo && e->estado == ESTADO_LIVRE && e->fd_c2e != -1)
            envia_anuncio(e, &st->pedidos[idx]);
    }
    pthread_mutex_unlock(&st->mut_estado);

    snprintf(texto, sizeof(texto),
             "[PEDIDO] #%d recebido: %s -> %s | %.1f kg | %.1f km | %.2f euros (anunciado)",
             id, origem, destino, peso, distancia_km, valor_euros);
    escreve_log(st, texto);
}


// ============================================================
// THREAD DEDICADA DE CADA ESTAFETA (Issue #7)
// ============================================================

// Envia a um estafeta todos os pedidos POR_ATRIBUIR ainda dentro do prazo.
// Assume que quem chama já tem o mut_estado.
void envia_pendentes(CentralState *st, int idx_estafeta) {
    int i;
    for (i = 0; i < MAX_TOTAL_PEDIDOS; i++)
        if (st->pedidos[i].estado == PEDIDO_POR_ATRIBUIR && st->pedidos[i].tempo_restante > 0)
            envia_anuncio(&st->estafetas[idx_estafeta], &st->pedidos[i]);
}


// Anuncia um pedido a todos os estafetas ativos e LIVRES, exceto um
// (exceto = -1 para não excluir nenhum).
// Assume que quem chama já tem o mut_estado.
void anuncia_a_livres(CentralState *st, int idx_pedido, int exceto) {
    int i;
    for (i = 0; i < MAX_ESTAFETAS_LIMITE; i++) {
        EstafetaInfo *e = &st->estafetas[i];
        if (i != exceto && e->ativo && e->estado == ESTADO_LIVRE && e->fd_c2e != -1)
            envia_anuncio(e, &st->pedidos[idx_pedido]);
    }
}


// Escreve uma mensagem no e2c de um estafeta para desbloquear o read
// da thread dele (usado no encerramento). O_NONBLOCK: nunca fica parado.
void desbloqueia_thread_estafeta(EstafetaInfo *e) {
    MsgAcaoEstafeta msg;
    int fd = open(e->pipe_e2c, O_WRONLY | O_NONBLOCK);

    if (fd == -1)
        return;     // o estafeta já fechou o pipe: a thread já recebeu EOF
    memset(&msg, 0, sizeof(msg));
    strncpy(msg.tipo, MSG_ENCERRA, TAM_TIPO - 1);
    write_all(fd, &msg, sizeof(msg));
    close(fd);
}


// "Aceita": arbitragem atómica. Todo o teste e a mudança de estado são
// feitos com o mut_estado, por isso, se dois estafetas aceitarem o mesmo
// pedido ao mesmo tempo, só o primeiro a obter o mutex fica com ele.
void trata_aceita(CentralState *st, int idx, MsgAcaoEstafeta *acao) {
    EstafetaInfo *e = &st->estafetas[idx];
    MsgRespostaCentral resp;
    char texto[256];
    int ip, fd_c2e;

    memset(&resp, 0, sizeof(resp));
    strcpy(resp.tipo, MSG_RESP_ACEITA);

    pthread_mutex_lock(&st->mut_estado);
    fd_c2e = e->fd_c2e;
    ip = procura_pedido(st, acao->id_pedido);

    if (e->estado == ESTADO_OCUPADO) {
        resp.sucesso = 0;
        strcpy(resp.mensagem, "Ja tens uma entrega em curso");
    } else if (ip == -1) {
        resp.sucesso = 0;
        strcpy(resp.mensagem, "pedido inexistente ou ja expirado");
    } else if (st->pedidos[ip].estado != PEDIDO_POR_ATRIBUIR) {
        resp.sucesso = 0;
        strcpy(resp.mensagem, "pedido ja atribuido a outro estafeta");
    } else if (st->pedidos[ip].tempo_restante <= 0) {
        resp.sucesso = 0;
        strcpy(resp.mensagem, "o prazo de aceitacao expirou");
    } else {
        // Vencedor: o tempo_restante fica congelado no valor atual
        muda_estado_pedido(st, ip, PEDIDO_EM_CURSO);   // também faz num_pedidos_por_atribuir--
        strncpy(st->pedidos[ip].estafeta_username, e->username, MAX_USERNAME - 1);
        e->estado = ESTADO_OCUPADO;
        e->id_pedido_atual = acao->id_pedido;
        st->stats.atribuidos++;
        resp.sucesso = 1;
        snprintf(resp.mensagem, sizeof(resp.mensagem), "pedido #%d atribuido", acao->id_pedido);
    }
    pthread_mutex_unlock(&st->mut_estado);

    write_all(fd_c2e, &resp, sizeof(resp));

    if (resp.sucesso)
        snprintf(texto, sizeof(texto), "[ACEITA] '%s' ficou com o pedido #%d.",
                 e->username, acao->id_pedido);
    else
        snprintf(texto, sizeof(texto), "[ACEITA] '%s' pediu o #%d: recusado (%s).",
                 e->username, acao->id_pedido, resp.mensagem);
    escreve_log(st, texto);
}


// "Entregue": conclui a entrega e volta a enviar os pedidos pendentes
void trata_entregue(CentralState *st, int idx) {
    EstafetaInfo *e = &st->estafetas[idx];
    char texto[256];
    int ip, id;
    float valor;

    pthread_mutex_lock(&st->mut_estado);
    id = e->id_pedido_atual;
    ip = (id != -1) ? procura_pedido(st, id) : -1;

    if (e->estado != ESTADO_OCUPADO || ip == -1 || st->pedidos[ip].estado != PEDIDO_EM_CURSO) {
        pthread_mutex_unlock(&st->mut_estado);
        snprintf(texto, sizeof(texto), "[ENTREGUE] '%s' sem entrega em curso: ignorado.", e->username);
        escreve_log(st, texto);
        return;
    }

    valor = st->pedidos[ip].valor_euros;
    e->entregas_concluidas++;
    e->total_ganho += valor;
    st->stats.valor_total += valor;
    st->stats.concluidos++;
    muda_estado_pedido(st, ip, PEDIDO_CONCLUIDO);   // liberta o slot do pedido
    e->estado = ESTADO_LIVRE;
    e->id_pedido_atual = -1;

    // Voltou a estar livre: recebe já os pedidos disponíveis
    envia_pendentes(st, idx);
    pthread_mutex_unlock(&st->mut_estado);

    snprintf(texto, sizeof(texto), "[ENTREGUE] '%s' concluiu o pedido #%d (%.2f euros).",
             e->username, id, valor);
    escreve_log(st, texto);
}


// Estafeta que sai: ordeiramente ("Sai") ou porque desapareceu (EOF).
// Se tinha uma entrega em curso:
//  - saída ordeira: o pedido volta a POR_ATRIBUIR com o tempo que tinha
//    quando foi aceite e é reanunciado (ou expira já, se o tempo acabou);
//  - desaparecimento: o pedido fica PERDIDO.
void trata_saida(CentralState *st, int idx, int ordeira) {
    EstafetaInfo *e = &st->estafetas[idx];
    char texto[256], nome[MAX_USERNAME];
    int ip, id;

    pthread_mutex_lock(&st->mut_estado);
    strcpy(nome, e->username);
    id = e->id_pedido_atual;
    ip = (id != -1) ? procura_pedido(st, id) : -1;

    if (ip != -1 && st->pedidos[ip].estado == PEDIDO_EM_CURSO) {
        if (ordeira == 0) {
            muda_estado_pedido(st, ip, PEDIDO_PERDIDO);
            st->stats.perdidos++;
            snprintf(texto, sizeof(texto),
                     "[DESAPARECIDO] '%s' perdeu a ligacao. Pedido #%d perdido.", nome, id);
        } else if (st->pedidos[ip].tempo_restante <= 0) {
            muda_estado_pedido(st, ip, PEDIDO_EXPIRADO);
            st->stats.expirados++;
            snprintf(texto, sizeof(texto),
                     "[SAI] '%s' saiu. Pedido #%d devolvido sem tempo restante: expirou.", nome, id);
        } else {
            muda_estado_pedido(st, ip, PEDIDO_POR_ATRIBUIR);  // tempo_restante fica igual
            anuncia_a_livres(st, ip, idx);
            snprintf(texto, sizeof(texto),
                     "[SAI] '%s' saiu. Pedido #%d devolvido (%d s restantes) e reanunciado.",
                     nome, id, st->pedidos[ip].tempo_restante);
        }
    } else if (ordeira) {
        snprintf(texto, sizeof(texto), "[SAI] '%s' saiu.", nome);
    } else {
        snprintf(texto, sizeof(texto), "[DESAPARECIDO] '%s' perdeu a ligacao.", nome);
    }

    remove_estafeta(st, idx);   // ativo = 0, fecha fd_c2e/fd_e2c, unlink dos pipes
    pthread_mutex_unlock(&st->mut_estado);

    escreve_log(st, texto);
}


// Lê continuamente o e2c de um estafeta: primeiro os 12 bytes do tipo,
// depois o resto da MsgAcaoEstafeta
void *thread_estafeta(void *arg) {
    DadosThreadEstafeta *ptd = (DadosThreadEstafeta *) arg;
    CentralState *st = ptd->estado;
    int idx = ptd->indice;
    MsgAcaoEstafeta acao;
    int fd, res;

    pthread_mutex_lock(&st->mut_estado);
    fd = st->estafetas[idx].fd_e2c;
    pthread_mutex_unlock(&st->mut_estado);

    while (ptd->continua) {
        res = read_all(fd, acao.tipo, TAM_TIPO);

        if (ptd->continua == 0)
            break;              // encerramento da central: quem limpa é a liberta_recursos

        if (res == -1 && errno == EINTR)
            continue;           // interrompido por um sinal

        if (res != TAM_TIPO) {
            // EOF (0) ou erro: o estafeta fechou o pipe ou morreu
            trata_saida(st, idx, 0);
            return NULL;
        }

        if (read_all(fd, (char *) &acao + TAM_TIPO, sizeof(acao) - TAM_TIPO)
                != (int) (sizeof(acao) - TAM_TIPO)) {
            trata_saida(st, idx, 0);
            return NULL;
        }
        acao.tipo[TAM_TIPO - 1] = '\0';

        // Qualquer mensagem válida conta como sinal de vida
        pthread_mutex_lock(&st->mut_estado);
        st->estafetas[idx].ultima_atividade = time(NULL);
        pthread_mutex_unlock(&st->mut_estado);

        if (strcmp(acao.tipo, MSG_ACEITA) == 0) {
            trata_aceita(st, idx, &acao);
        }
        else if (strcmp(acao.tipo, MSG_ENTREGUE) == 0) {
            trata_entregue(st, idx);
        }
        else if (strcmp(acao.tipo, MSG_SAI) == 0) {
            trata_saida(st, idx, 1);
            return NULL;
        }
        else if (strcmp(acao.tipo, MSG_PING) == 0) {
            // já atualizou ultima_atividade; não escreve nada no terminal
        }
        else {
            char texto[64];
            snprintf(texto, sizeof(texto), "[ESTAFETA] Mensagem desconhecida: '%s'", acao.tipo);
            escreve_log(st, texto);
        }
    }
    return NULL;
}


// Mensagem "RegistoEst" vinda de um estafeta
void trata_registo_estafeta(DadosRecetora *ptd, MsgRegistoEstafeta *reg) {
    CentralState *st = ptd->estado;
    MsgRespostaRegisto resp;
    char texto[256];
    int fd_c2e, fd_e2c, idx;
    long fflags;

    reg->dados.username[MAX_USERNAME - 1] = '\0';
    reg->dados.pipe_c2e[MAX_PIPE_NAME - 1] = '\0';
    reg->dados.pipe_e2c[MAX_PIPE_NAME - 1] = '\0';

    // 1. Abre o pipe de resposta. O_NONBLOCK: se o estafeta já não
    //    estiver lá a ler, o open falha em vez de ficar bloqueado.
    fd_c2e = open(reg->dados.pipe_c2e, O_WRONLY | O_NONBLOCK);
    if (fd_c2e == -1) {
        snprintf(texto, sizeof(texto), "[REGISTO] '%s': nao foi possivel abrir o pipe de resposta.",
                 reg->dados.username);
        escreve_log(st, texto);
        return;
    }
    // Volta ao modo bloqueante (como no exemplo do dicionário)
    fflags = fcntl(fd_c2e, F_GETFL);
    fflags ^= O_NONBLOCK;
    fcntl(fd_c2e, F_SETFL, fflags);

    memset(&resp, 0, sizeof(resp));
    strcpy(resp.tipo, MSG_RESP_REGISTO);   // cabe: 11 caracteres + '\0'

    // 2. Valida e reserva o lugar
    pthread_mutex_lock(&st->mut_estado);
    if (procura_estafeta(st, reg->dados.username) != -1) {
        pthread_mutex_unlock(&st->mut_estado);
        resp.aceite = 0;
        strncpy(resp.motivo, "username ja esta em uso", sizeof(resp.motivo) - 1);
    } else {
        idx = adiciona_estafeta(st, reg->dados.username, reg->dados.pipe_c2e, reg->dados.pipe_e2c);
        if (idx == -1) {
            pthread_mutex_unlock(&st->mut_estado);
            resp.aceite = 0;
            strncpy(resp.motivo, "lotacao maxima de estafetas atingida", sizeof(resp.motivo) - 1);
        } else {
            st->estafetas[idx].fd_c2e = fd_c2e;
            pthread_mutex_unlock(&st->mut_estado);
            resp.aceite = 1;
        }
    }

    // 3. Recusado: responde e fecha
    if (resp.aceite == 0) {
        write_all(fd_c2e, &resp, sizeof(resp));
        close(fd_c2e);
        snprintf(texto, sizeof(texto), "[REGISTO] '%s' recusado: %s", reg->dados.username, resp.motivo);
        escreve_log(st, texto);
        return;
    }

    // 4. Aceite: responde, e só depois abre o e2c para leitura
    //    (o estafeta abre-o para escrita quando recebe o "aceite";
    //    os dois open encontram-se e desbloqueiam)
    if (write_all(fd_c2e, &resp, sizeof(resp)) != sizeof(resp)) {
        pthread_mutex_lock(&st->mut_estado);
        remove_estafeta(st, idx);
        pthread_mutex_unlock(&st->mut_estado);
        snprintf(texto, sizeof(texto), "[REGISTO] '%s': o estafeta desapareceu durante o registo.",
                 reg->dados.username);
        escreve_log(st, texto);
        return;
    }

    fd_e2c = open(reg->dados.pipe_e2c, O_RDONLY);
    if (fd_e2c == -1) {
        pthread_mutex_lock(&st->mut_estado);
        remove_estafeta(st, idx);
        pthread_mutex_unlock(&st->mut_estado);
        snprintf(texto, sizeof(texto), "[REGISTO] '%s': nao foi possivel abrir o pipe do estafeta.",
                 reg->dados.username);
        escreve_log(st, texto);
        return;
    }

    // 5. Se a thread de um estafeta anterior neste slot já terminou,
    //    falta fazer-lhe o join antes de reutilizar os dados do slot
    if (st->threads_estafeta[idx].criada) {
        pthread_join(st->threads_estafeta[idx].tid, NULL);
        st->threads_estafeta[idx].criada = 0;
    }

    // 6. Completa o registo, lança a thread dedicada e envia os pendentes
    pthread_mutex_lock(&st->mut_estado);
    st->estafetas[idx].fd_e2c = fd_e2c;
    st->estafetas[idx].ultima_atividade = time(NULL);

    st->threads_estafeta[idx].continua = 1;
    if (pthread_create(&st->threads_estafeta[idx].tid, NULL, thread_estafeta,
                       &st->threads_estafeta[idx]) != 0) {
        remove_estafeta(st, idx);
        pthread_mutex_unlock(&st->mut_estado);
        snprintf(texto, sizeof(texto), "[REGISTO] '%s': falha ao criar a thread do estafeta.",
                 reg->dados.username);
        escreve_log(st, texto);
        return;
    }
    st->threads_estafeta[idx].criada = 1;
    st->estafetas[idx].tid = st->threads_estafeta[idx].tid;

    envia_pendentes(st, idx);
    pthread_mutex_unlock(&st->mut_estado);

    snprintf(texto, sizeof(texto), "[REGISTO] Estafeta '%s' ligado.", reg->dados.username);
    escreve_log(st, texto);
}


// Lê continuamente o CENTRAL_PIPE: primeiro os 12 bytes do tipo,
// depois o resto da mensagem correspondente
void *thread_recetora_pipe(void *arg) {
    DadosRecetora *ptd = (DadosRecetora *) arg;
    int fd = ptd->controlo->fd_central_pipe;
    char tipo[TAM_TIPO];
    int res;

    while (ptd->continua) {
        res = read_all(fd, tipo, TAM_TIPO);

        if (ptd->continua == 0)
            break;              // pedido de encerramento (mensagem de desbloqueio)

        if (res == -1 && errno == EINTR)
            continue;           // interrompido por um sinal

        if (res != TAM_TIPO)
            break;              // pipe fechado ou erro

        tipo[TAM_TIPO - 1] = '\0';

        if (strcmp(tipo, MSG_PEDIDO) == 0) {
            Mensagem msg;
            memcpy(msg.tipo, tipo, TAM_TIPO);
            if (read_all(fd, msg.corpo, TAM_CORPO) != TAM_CORPO)
                break;
            trata_pedido_gerador(ptd, &msg);
        }
        else if (strcmp(tipo, MSG_REGISTO_EST) == 0) {
            MsgRegistoEstafeta reg;
            memcpy(reg.tipo, tipo, TAM_TIPO);
            if (read_all(fd, &reg.dados, sizeof(reg.dados)) != sizeof(reg.dados))
                break;
            trata_registo_estafeta(ptd, &reg);
        }
        else {
            char texto[64];
            snprintf(texto, sizeof(texto), "[PIPE] Tipo de mensagem desconhecido: '%s'", tipo);
            escreve_log(ptd->estado, texto);
        }
    }
    return NULL;
}



// ============================================================
// THREAD TEMPORIZADORA (Issue #8)
// ============================================================

void *thread_temporizador(void *arg) {
    CentralState *st = (CentralState *) arg;
    struct timespec ts;

    pthread_mutex_lock(&st->mut_estado);

    while (!terminar_sistema) {
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 1;

        pthread_cond_timedwait(&st->cond_encerra, &st->mut_estado, &ts);

        if (terminar_sistema)
            break;


        // Passo 4: Gestão dos prazos dos pedidos POR_ATRIBUIR
        for (int i = 0; i < MAX_TOTAL_PEDIDOS; i++) {
            PedidoInfo *p = &st->pedidos[i];

            if (p->estado == PEDIDO_POR_ATRIBUIR) {
                p->tempo_restante--;

                if (p->tempo_restante <= 0) {
                    char texto[256];
                    int id_exp = p->id;

                    muda_estado_pedido(st, i, PEDIDO_EXPIRADO);
                    st->stats.expirados++;

                    snprintf(texto, sizeof(texto),
                             "[PRAZO] Pedido #%d expirou sem ser aceite.", id_exp);
                    escreve_log(st, texto);
                }
            }
        }
        // Passo 4: Gestão dos prazos dos pedidos POR_ATRIBUIR


        // Passo 5: Deteção de estafetas desaparecidos
        time_t agora = time(NULL);

        for (int i = 0; i < MAX_ESTAFETAS_LIMITE; i++) {
            EstafetaInfo *e = &st->estafetas[i];

            if (e->ativo && difftime(agora, e->ultima_atividade) >= TIMEOUT_CENTRAL_SEG) {
                char texto[256], nome[MAX_USERNAME];
                int id_ped = e->id_pedido_atual;
                int ip = (id_ped != -1) ? procura_pedido(st, id_ped) : -1;

                strncpy(nome, e->username, MAX_USERNAME - 1);
                nome[MAX_USERNAME - 1] = '\0';

                if (ip != -1 && st->pedidos[ip].estado == PEDIDO_EM_CURSO) {
                    muda_estado_pedido(st, ip, PEDIDO_PERDIDO);
                    st->stats.perdidos++;
                    snprintf(texto, sizeof(texto),
                             "[TIMEOUT] '%s' sem atividade ha >= %d s. Pedido #%d perdido.",
                             nome, TIMEOUT_CENTRAL_SEG, id_ped);
                } else {
                    snprintf(texto, sizeof(texto),
                             "[TIMEOUT] '%s' sem atividade ha >= %d s. Removido.",
                             nome, TIMEOUT_CENTRAL_SEG);
                }

                // Desbloqueia a thread dedicada antes de remover os FIFOs
                if (st->threads_estafeta[i].criada) {
                    st->threads_estafeta[i].continua = 0;
                    desbloqueia_thread_estafeta(e);
                }

                remove_estafeta(st, i);
                escreve_log(st, texto);
            }
        }
        // Passo 5: Deteção de estafetas desaparecidos
    }

    pthread_mutex_unlock(&st->mut_estado);
    return NULL;
}

int main(int argc, char *argv[]) {
    DadosControlo controlo;
    CentralState estado_central;
    DadosRecetora dados_recetora;
    int opt;

    zera_dados_controlo(&controlo);

    // 1. Instância única: antes de tudo o resto
    if (verifica_instancia_unica() == -1) {
        // Não chama liberta_recursos: o lock pertence à outra central
        fprintf(stderr, "ERRO: Ja existe uma instancia da Central em execucao!\n");
        exit(EXIT_FAILURE);
    }
    controlo.lock_criado = 1;

    // 2. Sinais
    if (configura_sinais() == -1)
        erro_e_encerra(&controlo, "Nao foi possivel configurar os sinais");

    // 3. Variáveis de ambiente
    if (inicializa_estado(&estado_central) == -1)
        erro_e_encerra(&controlo, "Variavel de ambiente CENTRAL_PIPE e obrigatoria!");

    // 4. Argumentos da linha de comandos (têm prioridade)
    while ((opt = getopt(argc, argv, "m:p:")) != -1) {
        switch (opt) {
        case 'm':
            estado_central.max_estafetas = atoi(optarg);
            break;
        case 'p':
            estado_central.prazo_aceita = atoi(optarg);
            break;
        default:
            fprintf(stderr, "Uso: %s [-m max_estafetas] [-p prazo_aceita]\n", argv[0]);
            erro_e_encerra(&controlo, "Argumentos invalidos");
        }
    }

    if (estado_central.max_estafetas <= 0 || estado_central.max_estafetas > MAX_ESTAFETAS_LIMITE)
        erro_e_encerra(&controlo, "MAXESTAFETAS deve estar entre 1 e 20");

    if (estado_central.prazo_aceita <= 0)
        erro_e_encerra(&controlo, "PRAZOACEITA deve ser superior a 0");

    // 5. Mutexes e variável condicional
    if (inicializa_sincronizacao(&estado_central) == -1)
        erro_e_encerra(&controlo, "Falha ao inicializar os mutexes");
    controlo.sync_criada = 1;
    controlo.estado = &estado_central;

    // 6. CENTRAL_PIPE: cria e abre em leitura E escrita, para que o read
    //    fique bloqueado (em vez de dar EOF) quando não há geradores nem estafetas
    if (mkfifo(estado_central.central_pipe, 0666) == -1) {
        if (errno == EEXIST)
            erro_e_encerra(&controlo, "O CENTRAL_PIPE ja existe (execucao anterior terminou mal?). "
                                      "Apague-o com rm e volte a tentar.");
        erro_e_encerra(&controlo, "Falha ao criar o CENTRAL_PIPE (caminho invalido?)");
    }
    controlo.central_pipe_criado = 1;

    controlo.fd_central_pipe = open(estado_central.central_pipe, O_RDWR);
    if (controlo.fd_central_pipe == -1)
        erro_e_encerra(&controlo, "Falha ao abrir o CENTRAL_PIPE");

    // ==========================================
    // PIPES ANÓNIMOS
    // ==========================================
    if (pipe(controlo.pipe_c2t) == -1)
        erro_e_encerra(&controlo, "Falha ao criar pipe Central->Tarifador");

    if (pipe(controlo.pipe_t2c) == -1)
        erro_e_encerra(&controlo, "Falha ao criar pipe Tarifador->Central");

    // ==========================================
    // PROCESSO-FILHO (TARIFADOR)
    // ==========================================
    fflush(stdout); // para o filho não herdar texto por escrever no buffer

    controlo.pid_tarifador = fork();

    if (controlo.pid_tarifador == -1)
        erro_e_encerra(&controlo, "Falha ao executar o fork");

    if (controlo.pid_tarifador == 0) {
        // --- PROCESSO-FILHO (TARIFADOR) ---
        char caminho_tarifador[512];

        // stdin passa a ser a extremidade de leitura do pipe Central->Tarifador
        close(STDIN_FILENO);
        dup(controlo.pipe_c2t[0]);
        close(controlo.pipe_c2t[0]);
        close(controlo.pipe_c2t[1]);

        // stdout passa a ser a extremidade de escrita do pipe Tarifador->Central
        close(STDOUT_FILENO);
        dup(controlo.pipe_t2c[1]);
        close(controlo.pipe_t2c[1]);
        close(controlo.pipe_t2c[0]);

        snprintf(caminho_tarifador, sizeof(caminho_tarifador), "%s/tarifador", estado_central.bin_dir);
        execl(caminho_tarifador, "tarifador", NULL);

        // Só chega aqui se o execl falhar
        perror("ERRO: Falha ao iniciar o tarifador (verifique a BINDIR)");
        exit(EXIT_FAILURE);
    }

    // --- PROCESSO-PAI (CENTRAL) ---
    // Fecha as extremidades que a central não usa
    close(controlo.pipe_c2t[0]);
    controlo.pipe_c2t[0] = -1;
    close(controlo.pipe_t2c[1]);
    controlo.pipe_t2c[1] = -1;

    printf("DEBUG: Tarifador arrancou com PID %d.\n", controlo.pid_tarifador);

    // ==========================================
    // THREAD RECETORA DO CENTRAL_PIPE
    // ==========================================
    dados_recetora.continua = 1;
    dados_recetora.estado = &estado_central;
    dados_recetora.controlo = &controlo;
    controlo.ptd_recetora = &dados_recetora;

    if (pthread_create(&controlo.tid_recetora, NULL, thread_recetora_pipe, &dados_recetora) != 0)
        erro_e_encerra(&controlo, "Falha ao criar a thread recetora");
    controlo.recetora_criada = 1;

    if (pthread_create(&controlo.tid_temporizador, NULL, thread_temporizador, &estado_central) != 0)
        erro_e_encerra(&controlo, "Falha ao criar a thread temporizadora");
    controlo.temporizador_criada = 1;

    printf("--- CONFIGURACOES DA CENTRAL ---\n");
    printf("Max Estafetas: %d\n", estado_central.max_estafetas);
    printf("Prazo Aceitacao: %d seg\n", estado_central.prazo_aceita);
    printf("Diretoria Bin: %s\n", estado_central.bin_dir);
    printf("Pipe Central: %s\n", estado_central.central_pipe);
    printf("--------------------------------\n");

    // ==========================================
    // CONSOLA DE ADMINISTRAÇÃO
    // Cada comando prepara o texto em "resposta" e escreve-o de uma
    // só vez com o mut_stdout (para não se misturar com outras threads).
    // ==========================================
    char linha[256];
    char resposta[4096];
    char *comando;

    printf("\n--- Consola de Administracao Pronta ---\n");

    while (terminar_sistema == 0) {
        pthread_mutex_lock(&estado_central.mut_stdout);
        printf("Central > ");
        fflush(stdout);
        pthread_mutex_unlock(&estado_central.mut_stdout);

        // Devolve NULL em EOF (Ctrl+D) ou se o Ctrl+C interromper a leitura
        if (fgets(linha, sizeof(linha), stdin) == NULL)
            break;

        linha[strcspn(linha, "\n")] = '\0';

        comando = strtok(linha, " ");
        if (comando == NULL)
            continue;

        resposta[0] = '\0';

        if (strcmp(comando, "encerra") == 0) {
            if (strtok(NULL, " ") != NULL)
                snprintf(resposta, sizeof(resposta), "ERRO: O comando 'encerra' nao aceita parametros.\n");
            else
                terminar_sistema = 1;
        }
        else if (strcmp(comando, "stats") == 0) {
            if (strtok(NULL, " ") != NULL) {
                snprintf(resposta, sizeof(resposta), "ERRO: O comando 'stats' nao aceita parametros.\n");
            } else {
                // Lê as estatísticas com o mut_estado (podem estar a ser
                // alteradas por outras threads)
                pthread_mutex_lock(&estado_central.mut_estado);
                snprintf(resposta, sizeof(resposta),
                         "\n--- ESTATISTICAS DA CENTRAL ---\n"
                         "Pedidos recebidos:  %d\n"
                         "Pedidos atribuidos: %d\n"
                         "Pedidos concluidos: %d\n"
                         "Pedidos expirados:  %d\n"
                         "Pedidos perdidos:   %d\n"
                         "Valor total:        %.2f euros\n"
                         "-------------------------------\n",
                         estado_central.stats.recebidos, estado_central.stats.atribuidos,
                         estado_central.stats.concluidos, estado_central.stats.expirados,
                         estado_central.stats.perdidos, estado_central.stats.valor_total);
                pthread_mutex_unlock(&estado_central.mut_estado);
            }
        }
        else if (strcmp(comando, "estafetas") == 0) {
            if (strtok(NULL, " ") != NULL) {
                snprintf(resposta, sizeof(resposta),
                         "ERRO: O comando 'estafetas' nao aceita parametros.\n");
            } else {
                int pos = 0, encontrados = 0;

                pthread_mutex_lock(&estado_central.mut_estado);
                pos += snprintf(resposta + pos, sizeof(resposta) - pos,
                                "\n--- ESTAFETAS LIGADOS (%d/%d) ---\n",
                                estado_central.num_estafetas_ativos,
                                estado_central.max_estafetas);

                for (int i = 0; i < MAX_ESTAFETAS_LIMITE; i++) {
                    EstafetaInfo *e = &estado_central.estafetas[i];
                    if (e->ativo) {
                        encontrados++;
                        if (e->estado == ESTADO_OCUPADO) {
                            pos += snprintf(resposta + pos, sizeof(resposta) - pos,
                                            "- %-15s | OCUPADO (pedido #%d) | Entregas: %d | Ganho: %.2f euros\n",
                                            e->username, e->id_pedido_atual,
                                            e->entregas_concluidas, e->total_ganho);
                        } else {
                            pos += snprintf(resposta + pos, sizeof(resposta) - pos,
                                            "- %-15s | LIVRE                 | Entregas: %d | Ganho: %.2f euros\n",
                                            e->username, e->entregas_concluidas, e->total_ganho);
                        }
                    }
                }
                if (encontrados == 0) {
                    pos += snprintf(resposta + pos, sizeof(resposta) - pos,
                                    "Nenhum estafeta ligado de momento.\n");
                }
                snprintf(resposta + pos, sizeof(resposta) - pos,
                         "----------------------------------\n");
                pthread_mutex_unlock(&estado_central.mut_estado);
            }
        }
        else if (strcmp(comando, "pedidos") == 0) {
            if (strtok(NULL, " ") != NULL) {
                snprintf(resposta, sizeof(resposta),
                         "ERRO: O comando 'pedidos' nao aceita parametros.\n");
            } else {
                int pos = 0, cont_disp = 0, cont_curso = 0;

                pthread_mutex_lock(&estado_central.mut_estado);
                pos += snprintf(resposta + pos, sizeof(resposta) - pos,
                                "\n--- PEDIDOS POR ATRIBUIR (%d/%d) ---\n",
                                estado_central.num_pedidos_por_atribuir,
                                MAX_PEDIDOS_ESPERA);

                for (int i = 0; i < MAX_TOTAL_PEDIDOS; i++) {
                    PedidoInfo *p = &estado_central.pedidos[i];
                    if (p->estado == PEDIDO_POR_ATRIBUIR) {
                        cont_disp++;
                        pos += snprintf(resposta + pos, sizeof(resposta) - pos,
                                        "#%-5d | %s -> %s | %.1f kg | %.2f euros | expira em %d s\n",
                                        p->id, p->origem, p->destino,
                                        p->peso, p->valor_euros, p->tempo_restante);
                    }
                }
                if (cont_disp == 0) {
                    pos += snprintf(resposta + pos, sizeof(resposta) - pos,
                                    "Nenhum pedido por atribuir.\n");
                }

                pos += snprintf(resposta + pos, sizeof(resposta) - pos,
                                "\n--- PEDIDOS EM CURSO ---\n");
                for (int i = 0; i < MAX_TOTAL_PEDIDOS; i++) {
                    PedidoInfo *p = &estado_central.pedidos[i];
                    if (p->estado == PEDIDO_EM_CURSO) {
                        cont_curso++;
                        pos += snprintf(resposta + pos, sizeof(resposta) - pos,
                                        "#%-5d | %s -> %s | %.2f euros | Estafeta: %s\n",
                                        p->id, p->origem, p->destino,
                                        p->valor_euros, p->estafeta_username);
                    }
                }
                if (cont_curso == 0) {
                    pos += snprintf(resposta + pos, sizeof(resposta) - pos,
                                    "Nenhum pedido em curso.\n");
                }
                snprintf(resposta + pos, sizeof(resposta) - pos,
                         "------------------------\n");
                pthread_mutex_unlock(&estado_central.mut_estado);
            }
        }
        else if (strcmp(comando, "prazo") == 0) {
            char *arg = strtok(NULL, " ");
            char *extra = strtok(NULL, " ");

            if (arg == NULL || extra != NULL) {
                snprintf(resposta, sizeof(resposta),
                         "ERRO: Formato incorreto. Uso: prazo <segundos>\n");
            } else {
                char *endptr;
                long novo_prazo = strtol(arg, &endptr, 10);

                if (*endptr != '\0' || novo_prazo <= 0 || novo_prazo > 86400) {
                    snprintf(resposta, sizeof(resposta),
                             "ERRO: Prazo invalido. Deve ser um inteiro positivo.\n");
                } else {
                    pthread_mutex_lock(&estado_central.mut_estado);
                    estado_central.prazo_aceita = (int) novo_prazo;
                    pthread_mutex_unlock(&estado_central.mut_estado);

                    snprintf(resposta, sizeof(resposta),
                             "Prazo de aceitacao atualizado para %ld segundos (aplica-se a novos pedidos).\n",
                             novo_prazo);
                }
            }
        }
        else if (strcmp(comando, "pedido") == 0) {
            char *origem = strtok(NULL, " ");
            char *destino = strtok(NULL, " ");
            char *peso_str = strtok(NULL, " ");
            char *extra = strtok(NULL, " ");

            if (origem == NULL || destino == NULL || peso_str == NULL || extra != NULL) {
                snprintf(resposta, sizeof(resposta),
                         "ERRO: Formato incorreto. Uso: pedido <origem> <destino> <peso>\n");
            } else {
                char *endptr;
                float peso = strtof(peso_str, &endptr);

                if (*endptr != '\0' || peso <= 0.0f) {
                    snprintf(resposta, sizeof(resposta),
                             "ERRO: Peso invalido. Deve ser um valor numerico positivo.\n");
                } else if (strlen(origem) > MAX_LOCAL - 1 || strlen(destino) > MAX_LOCAL - 1) {
                    snprintf(resposta, sizeof(resposta),
                             "ERRO: Origem e destino nao podem exceder 15 caracteres.\n");
                } else {
                    float distancia_km, valor_euros;
                    char erro[256];

                    // Tarifa fora do mut_estado (adquire apenas mut_tarifador)
                    if (tarifa_pedido(&controlo, &estado_central, origem, destino, peso_str,
                                      &distancia_km, &valor_euros, erro, sizeof(erro)) == 0) {
                        static int seq_debug = 1;
                        int id_debug, idx;

                        pthread_mutex_lock(&estado_central.mut_estado);
                        do {
                            id_debug = 90000 + seq_debug++;
                        } while (procura_pedido(&estado_central, id_debug) != -1);

                        idx = cria_pedido(&estado_central, id_debug, origem, destino,
                                          peso, distancia_km, valor_euros);
                        if (idx == -1) {
                            pthread_mutex_unlock(&estado_central.mut_estado);
                            snprintf(resposta, sizeof(resposta),
                                     "ERRO: Limite de %d pedidos por atribuir atingido. Pedido descartado.\n",
                                     MAX_PEDIDOS_ESPERA);
                        } else {
                            estado_central.stats.recebidos++;
                            anuncia_a_livres(&estado_central, idx, -1);
                            pthread_mutex_unlock(&estado_central.mut_estado);

                            snprintf(resposta, sizeof(resposta),
                                     "PEDIDO DEBUG #%d CRIADO E ANUNCIADO -> %s -> %s (%.2f kg): "
                                     "distancia %.1f km, valor %.2f euros\n",
                                     id_debug, origem, destino, peso, distancia_km, valor_euros);
                        }
                    } else {
                        snprintf(resposta, sizeof(resposta), "%s\n", erro);
                    }
                }
            }
        }   
        else {
            snprintf(resposta, sizeof(resposta), "ERRO: Comando desconhecido '%s'\n", comando);
        }

        if (resposta[0] != '\0') {
            pthread_mutex_lock(&estado_central.mut_stdout);
            printf("%s", resposta);
            fflush(stdout);
            pthread_mutex_unlock(&estado_central.mut_stdout);
        }
    }

    printf("\nA encerrar a Central ordeiramente...\n");

    // Acorda qualquer thread que esteja à espera na variável condicional
    pthread_mutex_lock(&estado_central.mut_estado);
    pthread_cond_broadcast(&estado_central.cond_encerra);
    pthread_mutex_unlock(&estado_central.mut_estado);

    liberta_recursos(&controlo);
    printf("Recursos libertados com sucesso. Obrigado!\n");
    return 0;
}