#ifndef AUTO_TUNE_H_
#define AUTO_TUNE_H_
#include <stdbool.h>
#include <stdint.h>
#include "global_state.h"
#include "auto_tune_decide.h"

typedef struct
{
    /* User-configurable limits (autotune page) */
    float power_limit;            /* W   */
    uint16_t fan_limit;           /* %   */
    uint16_t max_voltage_asic;    /* mV  */
    uint16_t max_frequency_asic;  /* MHz */
    uint8_t max_temp_asic;        /* °C  */
    uint16_t max_temp_vr;         /* °C  */
    float overshot_power_limit;   /* W, margin before critical backoff */
    uint16_t overshot_fanspeed;   /* %, margin before critical backoff */
    bool auto_tune_hashrate;      /* master enable */
    bool tune_mode_efficiency;    /* true: optimize hashrate/watt, false: max hashrate */

    /* Currently applied setting (mirrors AUTO_TUNE.tune after every tick) */
    float voltage;    /* mV  */
    float frequency;  /* MHz */

    /* State machine (pure logic in auto_tune_decide.c) */
    tune_ctx_t tune;
} auto_tune_settings;

extern auto_tune_settings AUTO_TUNE;

void auto_tune_init(GlobalState * gs);

/* 100 ms entry point (gates itself: 1 Hz bookkeeping, 30 s tuning ticks,
 * 10 s dead-core checks). Must be called from the power management task. */
void auto_tune();

/*
 * Reset the state machine and re-tune from the current NVS V/F values,
 * clearing the tune-complete flag. Called after overheat safe-mode recovery
 * (P12) and from the HTTP "reset tune" endpoint.
 */
void auto_tune_reset_state(void);

float auto_tune_get_frequency();
float auto_tune_get_voltage();
bool auto_tune_get_auto_tune_hashrate();
void auto_tune_set_auto_tune_hashrate(bool enable);

#endif
