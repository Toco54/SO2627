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

    // 4. Apaga o lock (instância única)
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
    memset(&estado->stats, 0, sizeof(Estatisticas));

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
int tarifa_pedido(DadosControlo *pdc, const char *origem, const char *destino,
                  const char *peso_str, float *distancia_km, float *valor_euros) {
    char mensagem[128];
    char resposta[128];
    int tam;

    tam = snprintf(mensagem, sizeof(mensagem), "%s %s %s\n", origem, destino, peso_str);

    if (write_all(pdc->pipe_c2t[1], mensagem, tam) != tam) {
        printf("ERRO ao escrever para o tarifador\n");
        return -1;
    }

    if (read_line_fd(pdc->pipe_t2c[0], resposta, sizeof(resposta)) <= 0) {
        printf("ERRO ao ler a resposta do tarifador\n");
        return -1;
    }

    if (sscanf(resposta, "%f %f", distancia_km, valor_euros) != 2) {
        printf("ERRO: resposta invalida do tarifador: [%s]\n", resposta);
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
    // ==========================================
    char linha[256];
    char *comando;

    printf("\n--- Consola de Administracao Pronta ---\n");

    while (terminar_sistema == 0) {
        printf("Central > ");
        fflush(stdout);

        // Devolve NULL em EOF (Ctrl+D) ou se o Ctrl+C interromper a leitura
        if (fgets(linha, sizeof(linha), stdin) == NULL)
            break;

        linha[strcspn(linha, "\n")] = '\0';

        comando = strtok(linha, " ");
        if (comando == NULL)
            continue;

        if (strcmp(comando, "encerra") == 0) {
            if (strtok(NULL, " ") != NULL)
                printf("ERRO: O comando 'encerra' nao aceita parametros.\n");
            else
                terminar_sistema = 1;
        }
        else if (strcmp(comando, "stats") == 0) {
            if (strtok(NULL, " ") != NULL) {
                printf("ERRO: O comando 'stats' nao aceita parametros.\n");
            } else {
                printf("\n--- ESTATISTICAS DA CENTRAL ---\n");
                printf("Pedidos recebidos:  %d\n", estado_central.stats.recebidos);
                printf("Pedidos atribuidos: %d\n", estado_central.stats.atribuidos);
                printf("Pedidos concluidos: %d\n", estado_central.stats.concluidos);
                printf("Pedidos expirados:  %d\n", estado_central.stats.expirados);
                printf("Pedidos perdidos:   %d\n", estado_central.stats.perdidos);
                printf("Valor total:        %.2f euros\n", estado_central.stats.valor_total);
                printf("-------------------------------\n");
            }
        }
        else if (strcmp(comando, "pedido") == 0) {
            char *origem = strtok(NULL, " ");
            char *destino = strtok(NULL, " ");
            char *peso_str = strtok(NULL, " ");
            char *extra = strtok(NULL, " ");

            if (origem == NULL || destino == NULL || peso_str == NULL || extra != NULL) {
                printf("ERRO: Formato incorreto. Uso: pedido <origem> <destino> <peso>\n");
            } else {
                char *endptr;
                float peso = strtof(peso_str, &endptr);

                if (*endptr != '\0' || peso <= 0.0f) {
                    printf("ERRO: Peso invalido. Deve ser um valor numerico positivo.\n");
                } else if (strlen(origem) > MAX_LOCAL - 1 || strlen(destino) > MAX_LOCAL - 1) {
                    printf("ERRO: Origem e destino nao podem exceder 15 caracteres.\n");
                } else {
                    float distancia_km, valor_euros;

                    if (tarifa_pedido(&controlo, origem, destino, peso_str,
                                      &distancia_km, &valor_euros) == 0) {
                        printf("PEDIDO TARIFADO -> %s -> %s (%.2f kg): distancia %.1f km, valor %.2f euros\n",
                               origem, destino, peso, distancia_km, valor_euros);
                        estado_central.stats.recebidos++;
                    }
                }
            }
        }
        else {
            printf("ERRO: Comando desconhecido '%s'\n", comando);
        }
    }

    printf("\nA encerrar a Central ordeiramente...\n");
    liberta_recursos(&controlo);
    printf("Recursos libertados com sucesso. Obrigado!\n");
    return 0;
}
