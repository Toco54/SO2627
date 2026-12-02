#ifndef PROTOCOLO_H
#define PROTOCOLO_H

// ============================================================
// PROTOCOLO COMUM - ENTREGA-SO
// Constantes e mensagens partilhadas por central, estafeta e gerador
// ============================================================

// ---------- Limites do sistema ----------
#define MAX_USERNAME 32
#define MAX_LOCAL 16            // 15 caracteres + '\0'
#define MAX_PIPE_NAME 128
#define MAX_ESTAFETAS_LIMITE 20
#define MAX_PEDIDOS_ESPERA 30
#define TIMEOUT_CENTRAL_SEG 10

// ---------- Valores por omissão ----------
#define DEF_MAXESTAFETAS 10
#define DEF_PRAZOACEITA 30
#define DEF_INTMIN 2
#define DEF_INTMAX 10

// ---------- Estados de um estafeta (usados na central e no estafeta) ----------
#define ESTADO_LIVRE 0
#define ESTADO_OCUPADO 1

// ---------- Tamanhos dos campos comuns ----------
#define TAM_TIPO 12
#define TAM_CORPO 50

// ---------- Identificadores de tipo (campo char tipo[12]) ----------
#define MSG_PEDIDO "pedido"
#define MSG_REGISTO_EST "RegistoEst"
#define MSG_RESP_REGISTO "RespRegisto"
#define MSG_ANUNCIO "Anuncio"
#define MSG_ACEITA "Aceita"
#define MSG_RESP_ACEITA "RespAceita"
#define MSG_ENTREGUE "Entregue"
#define MSG_SAI "Sai"
#define MSG_PING "Ping"
#define MSG_ENCERRA "Encerra"

// ============================================================
// MENSAGENS QUE PASSAM NO CENTRAL_PIPE
// A central lê primeiro os 12 bytes do tipo e só depois o resto.
// Por isso, o "resto" de cada mensagem está numa sub-estrutura
// separada, lida diretamente com read_all(fd, &msg.dados, sizeof(...)).
// Estas sub-estruturas só têm campos char, logo não há padding
// entre o tipo[12] e os dados: o que o emissor escreve a seguir
// aos 12 bytes do tipo é exatamente o que o recetor lê.
// ============================================================

// Gerador -> Central (estrutura dada no enunciado, de uso obrigatório)
typedef struct {
    char tipo[TAM_TIPO];   // "pedido"
    char corpo[TAM_CORPO]; // "<id> <origem> <destino> <peso>"
} Mensagem;

// Estafeta -> Central (registo inicial)
typedef struct {
    char username[MAX_USERNAME];
    char pipe_c2e[MAX_PIPE_NAME]; // Named pipe Central -> Estafeta
    char pipe_e2c[MAX_PIPE_NAME]; // Named pipe Estafeta -> Central
} DadosRegisto;

typedef struct {
    char tipo[TAM_TIPO]; // "RegistoEst"
    DadosRegisto dados;
} MsgRegistoEstafeta;

// ============================================================
// MENSAGENS QUE PASSAM NOS PIPES DE CADA ESTAFETA
// ============================================================

// Central -> Estafeta (resposta ao registo)
typedef struct {
    char tipo[TAM_TIPO]; // "RespRegisto"
    int aceite;          // 1 = sucesso, 0 = erro (nome duplicado / lotação cheia)
    char motivo[64];
} MsgRespostaRegisto;

// Central -> Estafeta (anúncio de pedido)
typedef struct {
    char tipo[TAM_TIPO]; // "Anuncio"
    int id_pedido;
    char origem[MAX_LOCAL];
    char destino[MAX_LOCAL];
    float peso;
    float valor_euros;
    int tempo_restante;
} MsgAnuncioPedido;

// Estafeta -> Central (ações do colaborador)
typedef struct {
    char tipo[TAM_TIPO]; // "Aceita", "Entregue", "Sai" ou "Ping"
    char username[MAX_USERNAME];
    int id_pedido;
} MsgAcaoEstafeta;

// Central -> Estafeta (respostas e controlo)
typedef struct {
    char tipo[TAM_TIPO]; // "RespAceita" ou "Encerra"
    int sucesso;
    char mensagem[64];
} MsgRespostaCentral;

#endif