#pragma once
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A API da face mantem o nome antigo para nao alterar a inicializacao existente. */
typedef enum {
    JUVENAL_FACE_WAKE = 1,      /* Sustinho + tres piscadas de LED verde */
    JUVENAL_FACE_SENDING = 2,   /* Ouvindo/concluindo captura: LED azul */
    JUVENAL_FACE_SUCCESS = 3,   /* Uma piscadinha + sorriso, LED verde */
    JUVENAL_FACE_ERROR = 4,     /* Rostinho triste, LED vermelho */
    JUVENAL_FACE_SOUND_WAKE = 5, /* Acordar por som, sem acao/LED verde */
    JUVENAL_FACE_TEST_RECORDING = 6, /* Audio teste web: apenas azul */
    JUVENAL_FACE_IDLE = 7,      /* Voltar ao repouso */
    JUVENAL_FACE_LISTENING = 8  /* Escuta conversacional, sem nova wake */
} juvenal_face_event_t;

esp_err_t juvenal_face_neutral_init(void);
/* Seguro chamar de outra task: apenas publica o evento atomico.
   Nunca chama API LVGL nem escreve no LED diretamente. */
void juvenal_face_event(juvenal_face_event_t event);
/* Mantem o rosto dormindo enquanto a pausa do botao estiver ativa. */
void juvenal_face_set_paused(bool paused);
/* Seguro chamar da task I2S para despertar apenas quando dormindo. */
bool juvenal_face_is_sleeping(void);
#define JUVENAL_FACE_SLEEP_TIMEOUT_MAX_SECONDS 86400U
bool juvenal_face_set_sleep_timeout(unsigned seconds);
unsigned juvenal_face_get_sleep_timeout(void);
/* Expressoes pedidas por eventos, independentes do estado operacional e do LED. */
const char *juvenal_face_expression_name(unsigned index);
int juvenal_face_expression_id(const char *name);
unsigned juvenal_face_reaction_duration_ms(int index);
void juvenal_face_expression_set(int index, bool visual_only);
bool juvenal_face_expression_presented(void);

#ifdef __cplusplus
}
#endif
