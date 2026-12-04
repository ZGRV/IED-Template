
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdio.h>

#define GOOSE_T_MIN_MS        4     /* минимальный интервал, мс  */
#define GOOSE_T_MAX_MS        1000  /* максимальный интервал, мс */
#define GOOSE_MIN_REPEATS     4     /* повторов с T_min после события */
#define GOOSE_DOUBLINGS       3     /* сколько раз интервал удваивается */
#define GOOSE_STEADY          (GOOSE_MIN_REPEATS + GOOSE_DOUBLINGS + 1)

#include "mms_value.h"
#include "goose_publisher.h"
#include "hal_time.h"

#include "goose.h"

#define GOOSE_PUBLISH_INTERVAL_MS 1000

/* Полное определение контекста — деталь реализации модуля */
struct goose_ctx
{
    GoosePublisher publisher;               /* издатель libiec61850 */
    LinkedList     dataSet;                 /* набор данных: 4 MmsValue (BOOLEAN) */
    MmsValue      *values[GOOSE_PIN_COUNT]; /* быстрый доступ к элементам датасета */
    bool           pins[GOOSE_PIN_COUNT];   /* текущее состояние значений датасета */
    bool           started;                 /* был ли первый вызов tick */
    bool           eventPending;                /* данные изменились, нужно слать событие */
    unsigned       sent;                        /* сколько сообщений отправлено после события */
    uint32_t       curIntervalMs;               /* интервал до следующей отправки */
    uint64_t       lastPublishMs;           /* время последней отправки, мс */
};

/* Интервал до следующего сообщения; sent — число уже отправленных после события
 * (само событие = 1). */
static uint32_t next_interval_ms(unsigned sent)
{
    if (sent <= GOOSE_MIN_REPEATS)
        return GOOSE_T_MIN_MS;                      /* сообщения 2..5 */

    unsigned d = sent - GOOSE_MIN_REPEATS;          /* 1..3 */
    if (d <= GOOSE_DOUBLINGS) {
        uint32_t t = (uint32_t) GOOSE_T_MIN_MS << d;  /* 2x, 4x, 8x */
        return (t < GOOSE_T_MAX_MS) ? t : GOOSE_T_MAX_MS;
    }
    return GOOSE_T_MAX_MS;                          /* сообщения 9+ */
}

static void publish_now(goose_ctx *c, uint64_t now)
{
    if (c->sent < GOOSE_STEADY)
        c->sent++;

    c->curIntervalMs = next_interval_ms(c->sent);

    /* TAL должен перекрывать следующий интервал (обычно 2x) */
    GoosePublisher_setTimeAllowedToLive(c->publisher, 2 * c->curIntervalMs);

    if (GoosePublisher_publish(c->publisher, c->dataSet) == -1)
        printf("Error sending message!\n");

    c->lastPublishMs = now;
}

void *goose_init(const char *interface)
{
    goose_ctx *ctx = (goose_ctx *) calloc(1, sizeof(goose_ctx));
    if (ctx == NULL) {
        return NULL;
    }

    /* Датасет из 4 BOOLEAN, пока все false */
    ctx->dataSet = LinkedList_create();
    for (unsigned i = 0; i < GOOSE_PIN_COUNT; i++) {
        ctx->pins[i] = false;
        ctx->values[i] = MmsValue_newBoolean(false);
        LinkedList_add(ctx->dataSet, ctx->values[i]);
    }

    CommParameters gooseCommParameters;
    gooseCommParameters.appId = 1000;
    gooseCommParameters.dstAddress[0] = 0x01;
    gooseCommParameters.dstAddress[1] = 0x0c;
    gooseCommParameters.dstAddress[2] = 0xcd;
    gooseCommParameters.dstAddress[3] = 0x01;
    gooseCommParameters.dstAddress[4] = 0x00;
    gooseCommParameters.dstAddress[5] = 0x01;
    gooseCommParameters.vlanId = 0;
    gooseCommParameters.vlanPriority = 4;

    ctx->publisher = GoosePublisher_create(&gooseCommParameters, interface);

    if (ctx->publisher == NULL) {
        printf("Failed to create GOOSE publisher. Reason can be that the Ethernet "
               "interface doesn't exist or root permission are required.\n");
        LinkedList_destroyDeep(ctx->dataSet,
                               (LinkedListValueDeleteFunction) MmsValue_delete);
        free(ctx);
        return NULL;
    }

    GoosePublisher_setGoCbRef(ctx->publisher, "Talanov/LLN0$GO$gcbTalanov");
    GoosePublisher_setConfRev(ctx->publisher, 1);
    GoosePublisher_setDataSetRef(ctx->publisher, "Talanov/LLN0$GO$gcbTalanov");
    

    ctx->started       = false;
    ctx->eventPending  = false;
    ctx->sent          = GOOSE_STEADY;       /* старт — в установившемся режиме */
    ctx->curIntervalMs = GOOSE_T_MAX_MS;
    ctx->lastPublishMs = 0;

    return ctx;
}

void goose_set_pin(void *ctx, unsigned index, bool value)
{
    goose_ctx *c = (goose_ctx *) ctx;

    if (c == NULL) {
        return;
    }
    if (index >= GOOSE_PIN_COUNT) {
        printf("goose_set_pin: invalid index %u (expected 0..%d)\n",
               index, GOOSE_PIN_COUNT - 1);
        return;
    }

      if (c->pins[index] != value) {
        c->pins[index] = value;
        MmsValue_setBoolean(c->values[index], value);
        c->eventPending = true;
    }
}

bool goose_get_pin(const void *ctx, unsigned index)
{
    const goose_ctx *c = (const goose_ctx *) ctx;

    if (c == NULL) {
        return false;
    }
    if (index >= GOOSE_PIN_COUNT) {
        printf("goose_get_pin: invalid index %u (expected 0..%d)\n",
               index, GOOSE_PIN_COUNT - 1);
        return false;
    }

    return c->pins[index];
}

void goose_tick(void *ctx)
{
    goose_ctx *c = (goose_ctx *) ctx;
    if (c == NULL) return;

    uint64_t now = Hal_getTimeInMs();

    if (!c->started) {
        c->started = true;
        c->lastPublishMs = now;
        return;
    }

    if (c->eventPending) {
        c->eventPending = false;
        GoosePublisher_increaseStNum(c->publisher);  /* stNum++, sqNum = 0 */
        c->sent = 0;
        publish_now(c, now);                         /* сообщение-событие */
    }
    else if (now - c->lastPublishMs >= c->curIntervalMs) {
        publish_now(c, now);
    }
}

void goose_destroy(void *ctx)
{
    goose_ctx *c = (goose_ctx *) ctx;
    if (c == NULL) {
        return;
    }

    if (c->publisher) {
        GoosePublisher_destroy(c->publisher);
    }

    /* Удаляет и список, и все MmsValue внутри него */
    LinkedList_destroyDeep(c->dataSet, (LinkedListValueDeleteFunction) MmsValue_delete);

    free(c);
}