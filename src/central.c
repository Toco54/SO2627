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
}


// Liberta os recursos registados, pela ordem inversa da criação
void liberta_recursos(DadosControlo *pdc) {
    // 1. Fecha a escrita para o tarifador: ele recebe EOF no stdin e termina
    if (pdc->pipe_c2t[1] != -1) {
        close(pdc->pipe_c2t[1]);
        pdc->pipe_c2t[1] = -1;
    }
    if (pdc->pipe_c2t[0] != -1) {
        close(pdc->pipe_c2t[0]);
        pdc->pipe_c2t[0] = -1;
    }

    // 2. Espera que o tarifador termine (sem deixar zombie)
    if (pdc->pid_tarifador > 0) {
        printf("A aguardar terminacao do tarifador (PID %d)...\n", pdc->pid_tarifador);
        waitpid(pdc->pid_tarifador, NULL, 0);
        pdc->pid_tarifador = -1;
    }

    // 3. Fecha o pipe de onde lia as respostas
    if (pdc->pipe_t2c[0] != -1) {
        close(pdc->pipe_t2c[0]);
        pdc->pipe_t2c[0] = -1;
    }
    if (pdc->pipe_t2c[1] != -1) {
        close(pdc->pipe_t2c[1]);
        pdc->pipe_t2c[1] = -1;
    }

    // 4. Destrói os mutexes e a variável condicional
    if (pdc->sync_criada) {
        destroi_sincronizacao(pdc->estado);
        pdc->sync_criada = 0;
    }

    // 5. Apaga o lock (instância única)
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


int main(int argc, char *argv[]) {
    DadosControlo controlo;
    CentralState estado_central;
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
    char resposta[512];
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
        else if (strcmp(comando, "pedido") == 0) {
            char *origem = strtok(NULL, " ");
            char *destino = strtok(NULL, " ");
            char *peso_str = strtok(NULL, " ");
            char *extra = strtok(NULL, " ");

            if (origem == NULL || destino == NULL || peso_str == NULL || extra != NULL) {
                snprintf(resposta, sizeof(resposta), "ERRO: Formato incorreto. Uso: pedido <origem> <destino> <peso>\n");
            } else {
                char *endptr;
                float peso = strtof(peso_str, &endptr);

                if (*endptr != '\0' || peso <= 0.0f) {
                    snprintf(resposta, sizeof(resposta), "ERRO: Peso invalido. Deve ser um valor numerico positivo.\n");
                } else if (strlen(origem) > MAX_LOCAL - 1 || strlen(destino) > MAX_LOCAL - 1) {
                    snprintf(resposta, sizeof(resposta), "ERRO: Origem e destino nao podem exceder 15 caracteres.\n");
                } else {
                    float distancia_km, valor_euros;
                    char erro[256];

                    // Sem nenhum mutex: a tarifa_pedido adquire o mut_tarifador
                    if (tarifa_pedido(&controlo, &estado_central, origem, destino, peso_str,
                                      &distancia_km, &valor_euros, erro, sizeof(erro)) == 0) {
                        pthread_mutex_lock(&estado_central.mut_estado);
                        estado_central.stats.recebidos++;
                        pthread_mutex_unlock(&estado_central.mut_estado);

                        snprintf(resposta, sizeof(resposta),
                                 "PEDIDO TARIFADO -> %s -> %s (%.2f kg): distancia %.1f km, valor %.2f euros\n",
                                 origem, destino, peso, distancia_km, valor_euros);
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