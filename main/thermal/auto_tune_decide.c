#include "auto_tune_decide.h"

#include <math.h>
#include <string.h>

static inline float clampf(float value, float min, float max)
{
    return (value < min) ? min : ((value > max) ? max : value);
}

void tune_ctx_init(tune_ctx_t *ctx, float voltage, float frequency, float max_voltage, float max_frequency)
{
    memset(ctx, 0, sizeof(*ctx));
    ctx->state = TUNE_STATE_SLEEP;

    /* Sanity: the ceilings must stay above the hard floors, otherwise
     * clamping would invert (min > max) and produce nonsense. */
    if (max_voltage < TUNE_MIN_VOLTAGE + 1.0f) {
        max_voltage = TUNE_MIN_VOLTAGE + 100.0f;
    }
    if (max_frequency < TUNE_MIN_FREQUENCY + 1.0f) {
        max_frequency = TUNE_MIN_FREQUENCY + 100.0f;
    }

    ctx->voltage = clampf(voltage, TUNE_MIN_VOLTAGE, max_voltage);
    ctx->frequency = clampf(frequency, TUNE_MIN_FREQUENCY, max_frequency);
    ctx->max_voltage = max_voltage;
    ctx->max_frequency = max_frequency;
    ctx->voltage_step = TUNE_PHASE2_VOLT_STEP;
    ctx->frequency_step = TUNE_PHASE2_FREQ_STEP;
}

/*
 * Apply a signed delta to one knob, clamped to the hard floor / user ceiling.
 * Records the change as pending (so a critical backoff or the error guard
 * can revert an upward frequency step exactly) and flags the result so the
 * caller applies it to the hardware. A no-op (already clamped) does not
 * produce a pending change.
 */
static void apply_change(tune_ctx_t *ctx, tune_result_t *res, tune_knob_t knob, float signed_delta)
{
    float before;
    float after;

    if (knob == TUNE_KNOB_FREQ) {
        before = ctx->frequency;
        after = clampf(ctx->frequency + signed_delta, TUNE_MIN_FREQUENCY, ctx->max_frequency);
        ctx->frequency = after;
    } else {
        before = ctx->voltage;
        after = clampf(ctx->voltage + signed_delta, TUNE_MIN_VOLTAGE, ctx->max_voltage);
        ctx->voltage = after;
    }

    float actual = after - before;
    if (fabsf(actual) < 1e-3f) {
        return; /* pinned at a bound: nothing moved */
    }

    ctx->pending_knob = knob;
    ctx->pending_delta = actual;
    res->voltage = ctx->voltage;
    res->frequency = ctx->frequency;
    res->apply = true;
}

/* Undo a change exactly (inverse of the recorded delta) and make the revert
 * itself the new pending change. The knob and the original delta are passed
 * in because callers may already have consumed (cleared) the pending fields. */
static void revert_change(tune_ctx_t *ctx, tune_result_t *res, tune_knob_t knob, float orig_delta)
{
    if (knob == TUNE_KNOB_NONE || orig_delta == 0.0f) {
        return;
    }
    apply_change(ctx, res, knob, -orig_delta);
}

/* Revert a pending UPWARD frequency change (the only kind of pending change
 * that can have caused an error spike or a limit breach). Returns true if
 * something was reverted. */
static bool revert_pending_freq_up(tune_ctx_t *ctx, tune_result_t *res)
{
    if (ctx->pending_knob != TUNE_KNOB_FREQ || ctx->pending_delta <= 0.0f) {
        return false;
    }
    float delta = ctx->pending_delta;
    ctx->pending_knob = TUNE_KNOB_NONE;
    ctx->pending_delta = 0.0f;
    revert_change(ctx, res, TUNE_KNOB_FREQ, delta);
    return true;
}

/* Enter CONVERGED at the current point: the point where the limits hold is
 * the operating point (no metric-based best-point restore — the metric is
 * too laggy to rank points, see the header). */
static void converge(tune_ctx_t *ctx, tune_result_t *res)
{
    ctx->state = TUNE_STATE_CONVERGED;
    ctx->pending_knob = TUNE_KNOB_NONE;
    ctx->pending_delta = 0.0f;
    res->converged = true;
}

/* Phase 1 -> phase 2: settle at the limit with fine steps. */
static void to_phase2(tune_ctx_t *ctx, tune_result_t *res)
{
    if (ctx->state == TUNE_STATE_PHASE1) {
        ctx->state = TUNE_STATE_PHASE2;
        res->phase2 = true;
    }
}

/* Count one phase-2 tick (the time cap). Returns true once the cap is
 * reached. Error-guard ticks are not counted: a voltage recovery episode
 * must not be cut short by the cap. */
static bool phase2_tick(tune_ctx_t *ctx)
{
    if (ctx->state != TUNE_STATE_PHASE2) {
        return false;
    }
    if (ctx->phase2_ticks < 255) {
        ctx->phase2_ticks++;
    }
    return ctx->phase2_ticks >= TUNE_PHASE2_TICK_CAP;
}

tune_result_t tune_step(tune_ctx_t *ctx, float metric, float error_pct, bool can_increase, bool critical)
{
    tune_result_t res = {
        .voltage = ctx->voltage,
        .frequency = ctx->frequency,
        .apply = false,
        .converged = false,
        .phase2 = false,
    };

    if (ctx->state == TUNE_STATE_SLEEP) {
        return res;
    }

    /* CONVERGED: the point was valid when we settled, but the environment
     * drifts (rising ambient, dust, ...) so a limit that held at convergence
     * can be breached later. Throttle: if any limit + its overshoot margin
     * (critical) is now reached, back off the frequency one fine step and
     * re-enter fine-tune to re-settle at a lower operating point. Otherwise
     * keep the converged point. */
    if (ctx->state == TUNE_STATE_CONVERGED) {
        if (!critical) {
            return res;
        }
        ctx->state = TUNE_STATE_PHASE2;
        ctx->phase2_ticks = 0;
        ctx->limit_settle_ticks = 0;
        res.phase2 = true;
        float step = ctx->frequency_step;
        step = fminf(step, ctx->frequency - TUNE_MIN_FREQUENCY);
        if (step > 0.0f) {
            apply_change(ctx, &res, TUNE_KNOB_FREQ, -step);
        }
        return res;
    }
    if (metric <= 0.0f) {
        return res; /* no hash data yet */
    }

    /* --- C2: error-percentage guard, voltage-first --------------------
     * Two consecutive ticks above the ABSOLUTE limit mean the chip is
     * undervolted (a healthy miner has < 1 % error; on a live BM1370 the
     * same silicon read 13–22 % at 1050–1063 mV and 2–3 % at 1150 mV).
     * Recovery: undo the pending upward frequency step (if any) and RAISE
     * the voltage one step — the original (pre-rewrite) tuner's behaviour,
     * where voltage was a first-class knob — and repeat until the error
     * falls back under the limit or the user voltage ceiling is reached.
     *
     * Latch: if TUNE_ERROR_BUMP_NO_HELP consecutive recovery bumps fail to
     * reduce the error, or the ceiling is reached while still over limit,
     * the current level is the chip's own error floor (degraded ASIC /
     * dead cores) and the guard stands down so the tuner can still climb. */
    if (!ctx->error_floor_latched && error_pct > TUNE_ERROR_LIMIT_PCT) {
        if (ctx->error_ticks + 1 < TUNE_ERROR_CONFIRM_TICKS) {
            ctx->error_ticks++;
            return res; /* wait for the confirming tick */
        }
        ctx->error_ticks = 0;

        revert_pending_freq_up(ctx, &res);

        float headroom = ctx->max_voltage - ctx->voltage;
        if (headroom <= 1e-3f) {
            /* Ceiling reached while still over limit: chip floor. */
            ctx->error_floor_latched = true;
            return res;
        }

        float bump = (ctx->state == TUNE_STATE_PHASE1) ? TUNE_PHASE1_VOLT_STEP
                                                       : ctx->voltage_step;
        if (bump > headroom) {
            bump = headroom;
        }
        apply_change(ctx, &res, TUNE_KNOB_VOLT, bump);

        /* Judge the previous recovery bump: the error must have dropped
         * since it was recorded, otherwise count it as ineffective. (The
         * bump applied on this tick is still settling and is judged on the
         * next confirmation.) */
        if (ctx->has_bump_error) {
            if (error_pct < ctx->voltage_bump_error - 1e-6f) {
                ctx->voltage_bumps_no_help = 0;
            } else {
                ctx->voltage_bumps_no_help++;
                if (ctx->voltage_bumps_no_help >= TUNE_ERROR_BUMP_NO_HELP) {
                    ctx->error_floor_latched = true;
                }
            }
        }
        ctx->voltage_bump_error = error_pct;
        ctx->has_bump_error = true;
        return res;
    }
    ctx->error_ticks = 0;
    if (error_pct <= TUNE_ERROR_LIMIT_PCT) {
        /* Error is healthy again: a recovery sequence that was still
         * running counts as solved (a fresh episode starts from scratch). */
        ctx->voltage_bumps_no_help = 0;
        ctx->has_bump_error = false;
    }

    /* --- Critical thermal / power limit: immediate frequency backoff ---
     * Revert the pending upward step (or step down); the settle counter
     * restarts because the operating point just moved. */
    if (critical) {
        if (!revert_pending_freq_up(ctx, &res)) {
            float step = (ctx->state == TUNE_STATE_PHASE1) ? TUNE_PHASE1_FREQ_STEP
                                                           : ctx->frequency_step;
            step = fminf(step, ctx->frequency - TUNE_MIN_FREQUENCY);
            if (step > 0.0f) {
                apply_change(ctx, &res, TUNE_KNOB_FREQ, -step);
            }
            /* Pinned at the frequency floor: nothing left to back off. */
        }
        to_phase2(ctx, &res); /* settle at the limit with fine steps */
        ctx->limit_settle_ticks = 0;
        if (phase2_tick(ctx)) {
            converge(ctx, &res);
        }
        return res;
    }

    /* --- Frequency pinned at the user ceiling -------------------------
     * Nothing more to climb (voltage is owned by the error guard): settle
     * and converge, so a low max_freq config still reaches a stable point. */
    if (ctx->frequency >= ctx->max_frequency - 1e-3f) {
        if (ctx->limit_settle_ticks < 255) {
            ctx->limit_settle_ticks++;
        }
        if (ctx->limit_settle_ticks >= TUNE_LIMIT_SETTLE_TICKS || phase2_tick(ctx)) {
            converge(ctx, &res);
        }
        return res;
    }

    /* --- Headroom: climb the frequency (the only hashrate knob) -------
     * No metric judgement: the limit state (can_increase / critical) is
     * the backstop, and the error guard owns the voltage. */
    if (can_increase) {
        float step = (ctx->state == TUNE_STATE_PHASE1) ? TUNE_PHASE1_FREQ_STEP
                                                       : ctx->frequency_step;
        apply_change(ctx, &res, TUNE_KNOB_FREQ, step);
        if (phase2_tick(ctx)) {
            converge(ctx, &res);
        }
        return res;
    }

    /* --- At the limit (not critical): hold and settle ------------------
     * Settle ticks are cumulative (only a critical backoff resets them),
     * so a limit that flickers with power noise still converges. */
    to_phase2(ctx, &res);
    if (ctx->limit_settle_ticks < 255) {
        ctx->limit_settle_ticks++;
    }
    if (ctx->limit_settle_ticks >= TUNE_LIMIT_SETTLE_TICKS || phase2_tick(ctx)) {
        converge(ctx, &res);
    }
    return res;
}

float tune_record_external_voltage(tune_ctx_t *ctx, float bump_mv)
{
    tune_result_t res;
    memset(&res, 0, sizeof(res));
    if (ctx->state == TUNE_STATE_SLEEP || ctx->state == TUNE_STATE_CONVERGED) {
        return ctx->voltage;
    }
    if (bump_mv <= 0.0f) {
        return ctx->voltage;
    }
    apply_change(ctx, &res, TUNE_KNOB_VOLT, bump_mv);
    return ctx->voltage;
}

const char *tune_state_name(tune_state_t state)
{
    switch (state) {
    case TUNE_STATE_SLEEP:
        return "sleep";
    case TUNE_STATE_PHASE1:
        return "bisect";
    case TUNE_STATE_PHASE2:
        return "fine_tune";
    case TUNE_STATE_CONVERGED:
        return "converged";
    }
    return "unknown";
}
