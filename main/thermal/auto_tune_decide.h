#ifndef AUTO_TUNE_DECIDE_H_
#define AUTO_TUNE_DECIDE_H_

#include <stdbool.h>
#include <stdint.h>

/*
 * Pure autotune decision logic.
 *
 * No FreeRTOS / ESP-IDF dependencies on purpose: this module is unit-tested
 * with the on-device Unity test app (and can be compiled on a host). The
 * embedded auto_tune() task feeds tune_step() once every 30 s with the
 * current hashrate (used only as a "hash data exists" gate), the ASIC error
 * percentage, and the power-management limit state, and applies the
 * returned V/F pair to the hardware.
 *
 * Objective: maximize hashrate inside the user's power/temperature/fan
 * limits. Hashrate scales with frequency, so the tuner CLIMBS THE
 * FREQUENCY until a limit is hit, then settles at the limit. Voltage is a
 * reactive knob owned by the error guard (see below); the tuner never
 * raises it speculatively.
 *
 * Why the metric is NOT used for improve/hurt decisions (rev-2 redesign):
 * the only hashrate window smooth enough for ±1 % decisions is the
 * 10-minute one, and it lags a 30 s tick by ~10 minutes — a +10 MHz step
 * (worth ~+6 % hashrate) shows up as +0.3 %/tick, below the +1 % "improve"
 * threshold. Every step read as "flat", so the no-improvement ladder
 * (60 s flat -> phase 2, 60 s flat -> halve steps, 60 s flat -> converged)
 * converged the tuner 4-6 minutes after start, with the miner still far
 * under its limits (live: converged at 1118 mV / 445.75 MHz = 11.8 W /
 * 54.5 °C against 20 W / 68 °C limits). The trustworthy signals are the
 * limits themselves (can_increase / critical) and the ASIC error rate:
 *   - can_increase : power/temp/fan all under their limits -> climb
 *   - critical     : a limit + its overshoot margin exceeded -> back off
 *   - error_pct    : undervolt signature -> raise the voltage
 *
 * State machine:
 *   SLEEP -> PHASE1 (coarse +10 MHz climb) -> PHASE2 (fine +1 MHz around
 *   the limit) -> CONVERGED (persist V/F, stop).
 *
 * Phase 1: while can_increase, step the frequency +10 MHz every tick, no
 * questions asked. The phase 1 -> phase 2 transition happens on the first
 * tick at the limit (or on a critical backoff, so the settle uses fine
 * steps).
 *
 * Phase 2: while can_increase, step +1 MHz. At the limit (or with the
 * frequency pinned at the user ceiling), count settle ticks; after
 * TUNE_LIMIT_SETTLE_TICKS at-limit ticks (3 min when steady) the tuner
 * converges at the current point. Settle ticks are CUMULATIVE — a limit
 * that flickers with power noise still converges — and are only reset by a
 * critical backoff (the point just moved). A critical hit reverts the
 * pending upward frequency step (or steps the frequency down) and counts
 * as a phase-2 tick; TUNE_PHASE2_TICK_CAP phase-2 ticks (20 min) is a hard
 * time cap that converges the tuner no matter what, so a point oscillating
 * right against the limit (headroom/critical flicker) cannot run forever
 * without being persisted.
 *
 * CONVERGED: the persisted V/F point is kept, but the environment can drift
 * (rising ambient, dust, ...) so a limit that held at convergence can be
 * breached later. Every 30 s tick the tuner re-checks the critical limit:
 * if any limit + its overshoot margin is now exceeded, it backs the
 * frequency off one fine step and re-enters PHASE2 to re-settle at a lower
 * operating point; otherwise the point is kept untouched.
 *
 * If the frequency is pinned at the user ceiling with a healthy error, the
 * tuner settles and converges: extra voltage buys nothing there (the error
 * guard still bumps the voltage on the way if the error is elevated).
 *
 * The C2 error guard is ABSOLUTE (5 %) and voltage-first: an elevated
 * error rate is an undervolt signature, not a stability verdict. On a live
 * BM1370 the same chip measured 13–22 % error at 1050–1063 mV but only
 * 2–3 % at 1150 mV, so the recovery is to RAISE the voltage (reverting a
 * pending upward FREQUENCY change first, if any — a pending voltage change
 * is kept, so consecutive recovery bumps stack) until the error falls back
 * under the limit or the user voltage ceiling is reached — the same
 * behaviour the original (pre-rewrite) tuner had by climbing voltage as a
 * first-class knob. A baseline-relative threshold (added in an earlier
 * revision) misread the undervolt state as "the chip's own error floor"
 * and permanently accepted it; it is gone for that reason. If three
 * consecutive recovery bumps fail to reduce the error (or the ceiling is
 * reached while still over limit), the current error level latches as the
 * chip floor and the guard stands down — a genuinely degraded chip can
 * still be climbed on hashrate.
 */

/* ASIC error % above which the guard recovers (secondary guard, C2).
 * Absolute by design: a healthy miner has < 1 % error, and an elevated
 * reading at below-ceiling voltage is an undervolt signature — the fix is
 * more voltage, not acceptance (see the file header). */
#define TUNE_ERROR_LIMIT_PCT 5.0f
/* Consecutive bad-error ticks required before recovering */
#define TUNE_ERROR_CONFIRM_TICKS 2
/* Consecutive recovery voltage bumps that fail to reduce the error before
 * the current level latches as the chip's own error floor (degraded chip)
 * and the guard stands down. */
#define TUNE_ERROR_BUMP_NO_HELP 3

/* Phase 1 (coarse climb) fixed steps */
#define TUNE_PHASE1_FREQ_STEP 10.0f /* MHz */
#define TUNE_PHASE1_VOLT_STEP 5.0f  /* mV (error-guard recovery step) */

/* Phase 2 (fine settle around the limit) steps */
#define TUNE_PHASE2_FREQ_STEP 1.0f /* MHz */
#define TUNE_PHASE2_VOLT_STEP 1.0f /* mV (error-guard recovery step)  */

/* All counters are in 30 s tune ticks */
/* At-limit / freq-pinned ticks before the tuner converges at the current
 * point. Cumulative (reset only by a critical backoff), so a noisy limit
 * that flickers tick-to-tick still converges in ~6-12 min. 6 ticks =
 * 3 minutes when the limit is steady. */
#define TUNE_LIMIT_SETTLE_TICKS 6
/* Hard time cap for phase 2: converge after this many phase-2 ticks
 * regardless of state (20 minutes), so limit-edge oscillation cannot run
 * forever without being persisted. */
#define TUNE_PHASE2_TICK_CAP 40

#define TUNE_MIN_FREQUENCY 400.0f /* MHz hard floor */
#define TUNE_MIN_VOLTAGE 1000.0f  /* mV  hard floor */

typedef enum {
    TUNE_STATE_SLEEP = 0,
    TUNE_STATE_PHASE1,
    TUNE_STATE_PHASE2,
    TUNE_STATE_CONVERGED,
} tune_state_t;

typedef enum {
    TUNE_KNOB_NONE = 0,
    TUNE_KNOB_FREQ = 1,
    TUNE_KNOB_VOLT = 2,
} tune_knob_t;

typedef struct {
    tune_state_t state;

    /* Currently applied setting (mV / MHz) and user-configured ceilings */
    float voltage;
    float frequency;
    float max_voltage;
    float max_frequency;

    /* Phase 2 steps (mV / MHz); voltage_step is also the dead-core bump */
    float voltage_step;
    float frequency_step;

    /* The last applied change, kept so a critical backoff or the error
     * guard can revert an upward frequency step exactly.
     * pending_delta is signed (new - old). */
    tune_knob_t pending_knob;
    float pending_delta;

    uint8_t error_ticks;   /* consecutive ticks above the error guard */
    uint8_t limit_settle_ticks; /* at-limit / freq-pinned ticks (cumulative) */
    uint8_t phase2_ticks;  /* total phase-2 ticks (time cap) */

    /* Voltage-first error recovery (C2): error % recorded at the last
     * recovery bump and whether such a recording exists (to judge whether
     * the next bump helped), how many bumps in a row have failed to reduce
     * the error, and the latched chip floor (guard stands down once set). */
    float voltage_bump_error;
    bool has_bump_error;
    uint8_t voltage_bumps_no_help;
    bool error_floor_latched;
} tune_ctx_t;

typedef struct {
    float voltage;   /* setting to apply after this tick */
    float frequency;
    bool apply;      /* true if V/F changed and should hit the hardware */
    bool converged;  /* true if the state became CONVERGED on this tick */
    bool phase2;     /* true if the state became PHASE2 on this tick */
} tune_result_t;

/*
 * Initialize a context. voltage/frequency are the starting (NVS) values and
 * max_voltage/max_frequency the user-configured ceilings. State starts in
 * SLEEP; the caller moves it to PHASE1 once the miner is producing hashes.
 */
void tune_ctx_init(tune_ctx_t *ctx, float voltage, float frequency, float max_voltage, float max_frequency);

/*
 * One 30 s tuning tick.
 *  metric        : current hashrate; must be > 0 (no hash data yet) for any
 *                  action — it is NOT used for improve/hurt decisions
 *  error_pct     : ASIC error percentage (0..100)
 *  can_increase  : thermal/fan/power limits are currently OK to climb
 *  critical      : critical limit hit (immediate backoff)
 * Returns the V/F pair to apply (apply == true when it changed).
 */
tune_result_t tune_step(tune_ctx_t *ctx, float metric, float error_pct, bool can_increase, bool critical);

/*
 * Apply a voltage bump from outside the state machine (dead-core recovery)
 * and record it as the pending change so a critical backoff can see it.
 * Returns the new voltage (may be lower than bump_mv + old if the user
 * ceiling clamped it). No-op in SLEEP / CONVERGED or for bump_mv <= 0.
 */
float tune_record_external_voltage(tune_ctx_t *ctx, float bump_mv);

/* Human-readable state name for logging/API */
const char *tune_state_name(tune_state_t state);

#endif /* AUTO_TUNE_DECIDE_H_ */
