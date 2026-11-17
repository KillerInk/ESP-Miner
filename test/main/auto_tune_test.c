/*
 * auto_tune_test.c — Unity tests for the pure autotune decision module
 * (main/thermal/auto_tune_decide.c), rev 2 (limit-driven).
 *
 * Covered: SLEEP/PHASE1/PHASE2/CONVERGED transitions, the limit-driven
 * frequency climb (phase 1 coarse, phase 2 fine), settle/convergence at a
 * steady limit, limit flicker, critical backoff, the phase-2 time cap,
 * the C2 absolute error-% guard (voltage-first recovery, pending-freq
 * revert, chip-floor latch, ceiling latch), freq-pinned-at-ceiling
 * settling, the external dead-core voltage bump, and boundary clamping.
 * The embedded glue (NVS persistence/debounce, overheat recovery,
 * dead-core hysteresis) is validated by the firmware build, not here.
 *
 * Each tick is one 30 s tune_step() call. The metric argument is only a
 * "hash data exists" gate in rev 2 — the tests deliberately feed it flat
 * and wildly noisy values to pin down that it no longer drives decisions.
 */

#include <math.h>
#include <string.h>

#include "unity.h"
#include "auto_tune_decide.h"

static tune_ctx_t ctx;

/* Standard context: 1200 mV / 600 MHz, ceilings 1400 mV / 1000 MHz */
static void init_phase1(void)
{
    tune_ctx_init(&ctx, 1200.0f, 600.0f, 1400.0f, 1000.0f);
    ctx.state = TUNE_STATE_PHASE1;
}

static void init_phase2(void)
{
    tune_ctx_init(&ctx, 1200.0f, 600.0f, 1400.0f, 1000.0f);
    ctx.state = TUNE_STATE_PHASE2;
}

TEST_CASE("autotune init defaults", "[auto_tune]")
{
    tune_ctx_init(&ctx, 1200.0f, 600.0f, 1400.0f, 1000.0f);
    TEST_ASSERT_EQUAL_INT(TUNE_STATE_SLEEP, ctx.state);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1200.0f, ctx.voltage);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 600.0f, ctx.frequency);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1400.0f, ctx.max_voltage);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1000.0f, ctx.max_frequency);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, TUNE_PHASE2_VOLT_STEP, ctx.voltage_step);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, TUNE_PHASE2_FREQ_STEP, ctx.frequency_step);
    TEST_ASSERT_EQUAL_INT(TUNE_KNOB_NONE, ctx.pending_knob);
    TEST_ASSERT_EQUAL_INT(0, ctx.limit_settle_ticks);
    TEST_ASSERT_EQUAL_INT(0, ctx.phase2_ticks);
    TEST_ASSERT_EQUAL_INT(0, ctx.error_ticks);
    TEST_ASSERT_FALSE(ctx.error_floor_latched);
}

TEST_CASE("autotune init clamps to floors and ceilings", "[auto_tune]")
{
    /* Below the hard floors */
    tune_ctx_init(&ctx, 500.0f, 200.0f, 1400.0f, 1000.0f);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, TUNE_MIN_VOLTAGE, ctx.voltage);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, TUNE_MIN_FREQUENCY, ctx.frequency);

    /* Above the user ceilings */
    tune_ctx_init(&ctx, 2000.0f, 2000.0f, 1400.0f, 1000.0f);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1400.0f, ctx.voltage);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1000.0f, ctx.frequency);

    /* Degenerate ceilings are pushed above the hard floors */
    tune_ctx_init(&ctx, 1200.0f, 600.0f, 1000.0f, 400.0f);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1100.0f, ctx.max_voltage);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 500.0f, ctx.max_frequency);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1100.0f, ctx.voltage);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 500.0f, ctx.frequency);
}

TEST_CASE("autotune sleep and converged are no-ops", "[auto_tune]")
{
    tune_ctx_init(&ctx, 1200.0f, 600.0f, 1400.0f, 1000.0f);
    tune_result_t r = tune_step(&ctx, 10.0f, 0.0f, true, false);
    TEST_ASSERT_FALSE(r.apply);
    TEST_ASSERT_EQUAL_INT(TUNE_STATE_SLEEP, ctx.state);

    ctx.state = TUNE_STATE_CONVERGED;
    r = tune_step(&ctx, 10.0f, 0.0f, true, false);
    TEST_ASSERT_FALSE(r.apply);
    TEST_ASSERT_EQUAL_INT(TUNE_STATE_CONVERGED, ctx.state);

    /* Zero / negative metric (no hash data) is a no-op even while tuning */
    ctx.state = TUNE_STATE_PHASE1;
    r = tune_step(&ctx, 0.0f, 0.0f, true, false);
    TEST_ASSERT_FALSE(r.apply);
    r = tune_step(&ctx, -1.0f, 0.0f, true, false);
    TEST_ASSERT_FALSE(r.apply);
    TEST_ASSERT_EQUAL_INT(TUNE_KNOB_NONE, ctx.pending_knob);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 600.0f, ctx.frequency);
}

TEST_CASE("autotune converged throttles when a limit + overshoot is breached", "[auto_tune]")
{
    /* The live bug: a converged miner sat at 613.75 MHz while the fan ran
     * 99-100% (past the 80% limit + 5% overshoot = 85% critical) because the
     * CONVERGED state ignored the limits entirely. A critical hit while
     * converged must back the frequency off one fine step and re-enter
     * PHASE2 to re-settle at a lower operating point. */
    tune_ctx_init(&ctx, 1123.0f, 613.75f, 1400.0f, 1000.0f);
    ctx.state = TUNE_STATE_CONVERGED;

    /* Not critical: the converged point is kept untouched */
    tune_result_t r = tune_step(&ctx, 1262.0f, 3.0f, false, false);
    TEST_ASSERT_FALSE(r.apply);
    TEST_ASSERT_FALSE(r.phase2);
    TEST_ASSERT_EQUAL_INT(TUNE_STATE_CONVERGED, ctx.state);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 613.75f, ctx.frequency);

    /* Critical: back off one fine step and re-enter fine-tune */
    r = tune_step(&ctx, 1262.0f, 3.0f, false, true);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_TRUE(r.phase2);
    TEST_ASSERT_EQUAL_INT(TUNE_STATE_PHASE2, ctx.state);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 612.75f, ctx.frequency);
    TEST_ASSERT_EQUAL_INT(0, ctx.phase2_ticks);
    TEST_ASSERT_EQUAL_INT(0, ctx.limit_settle_ticks);

    /* Still critical on the next tick: keep walking down one fine step */
    r = tune_step(&ctx, 1262.0f, 3.0f, false, true);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 611.75f, ctx.frequency);

    /* Back under the critical level: hold and settle to convergence */
    int converged_tick = -1;
    for (int i = 1; i <= TUNE_LIMIT_SETTLE_TICKS + 3; i++) {
        r = tune_step(&ctx, 1262.0f, 3.0f, false, false);
        if (r.converged) {
            converged_tick = i;
            break;
        }
    }
    TEST_ASSERT_EQUAL_INT(TUNE_LIMIT_SETTLE_TICKS, converged_tick);
    TEST_ASSERT_EQUAL_INT(TUNE_STATE_CONVERGED, ctx.state);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 611.75f, ctx.frequency);
}

TEST_CASE("autotune converged at the frequency floor holds when critical", "[auto_tune]")
{
    /* Pinned at the hard frequency floor: a critical hit while converged has
     * nothing to back off, so it must not move the point (and it must not
     * crash / underflow the floor). */
    tune_ctx_init(&ctx, 1123.0f, 400.0f, 1400.0f, 1000.0f);
    ctx.state = TUNE_STATE_CONVERGED;

    tune_result_t r = tune_step(&ctx, 1262.0f, 3.0f, false, true);
    TEST_ASSERT_FALSE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 400.0f, ctx.frequency);
    TEST_ASSERT_EQUAL_INT(TUNE_STATE_PHASE2, ctx.state);
}

TEST_CASE("autotune phase1 climbs frequency until the limit, metric ignored", "[auto_tune]")
{
    /* The rev-1 regression: a +10 MHz step is worth ~+6 % hashrate, but
     * the 10-minute metric only reflects ~5 % of new data after one 30 s
     * tick, so the step read as "flat" (+0.3 % < +1 % improve threshold)
     * and the no-improvement ladder converged the tuner within minutes —
     * with the miner still ~40 % under its power limit. The rev-2 module
     * must ignore the metric entirely and keep climbing while the limits
     * allow it. */
    init_phase1();

    tune_result_t r = tune_step(&ctx, 10.0f, 0.0f, true, false);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 610.0f, ctx.frequency);
    TEST_ASSERT_EQUAL_INT(TUNE_KNOB_FREQ, ctx.pending_knob);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 10.0f, ctx.pending_delta);

    /* Flat metric: still climbs */
    r = tune_step(&ctx, 10.0f, 0.0f, true, false);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 620.0f, ctx.frequency);

    /* Metric down 20 % (pool/share noise): still climbs */
    r = tune_step(&ctx, 8.0f, 0.0f, true, false);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 630.0f, ctx.frequency);

    /* Metric up 40 %: still climbs */
    r = tune_step(&ctx, 11.2f, 0.0f, true, false);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 640.0f, ctx.frequency);
    TEST_ASSERT_EQUAL_INT(TUNE_STATE_PHASE1, ctx.state);
    TEST_ASSERT_FALSE(r.converged);
}

TEST_CASE("autotune limit hit transitions to phase2 and settles", "[auto_tune]")
{
    init_phase1();

    tune_result_t r = tune_step(&ctx, 10.0f, 0.0f, true, false);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 610.0f, ctx.frequency);

    /* First at-limit tick: transition, hold the point, settle = 1 */
    r = tune_step(&ctx, 10.0f, 0.0f, false, false);
    TEST_ASSERT_TRUE(r.phase2);
    TEST_ASSERT_EQUAL_INT(TUNE_STATE_PHASE2, ctx.state);
    TEST_ASSERT_FALSE(r.apply);
    TEST_ASSERT_FALSE(r.converged);
    TEST_ASSERT_EQUAL_INT(1, ctx.limit_settle_ticks);

    /* Holds the point while the settle counter runs to the limit */
    int converged_tick = -1;
    for (int i = 2; i <= TUNE_LIMIT_SETTLE_TICKS + 3; i++) {
        r = tune_step(&ctx, 10.0f, 0.0f, false, false);
        if (r.converged) {
            converged_tick = i;
            break;
        }
        TEST_ASSERT_FALSE(r.apply);
    }
    TEST_ASSERT_EQUAL_INT(TUNE_LIMIT_SETTLE_TICKS, converged_tick);
    TEST_ASSERT_EQUAL_INT(TUNE_STATE_CONVERGED, ctx.state);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 610.0f, ctx.frequency);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1200.0f, ctx.voltage);
}

TEST_CASE("autotune phase2 fine-climbs with 1 MHz steps", "[auto_tune]")
{
    init_phase2();

    tune_result_t r = tune_step(&ctx, 10.0f, 0.0f, true, false);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 601.0f, ctx.frequency);
    TEST_ASSERT_EQUAL_INT(TUNE_KNOB_FREQ, ctx.pending_knob);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1.0f, ctx.pending_delta);

    r = tune_step(&ctx, 10.0f, 0.0f, true, false);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 602.0f, ctx.frequency);
}

TEST_CASE("autotune phase2 converges at a steady limit", "[auto_tune]")
{
    init_phase2();

    tune_result_t r;
    int converged_tick = -1;
    for (int i = 1; i <= TUNE_LIMIT_SETTLE_TICKS + 5; i++) {
        r = tune_step(&ctx, 10.0f, 0.0f, false, false);
        if (r.converged) {
            converged_tick = i;
            break;
        }
        TEST_ASSERT_FALSE(r.apply);
    }
    TEST_ASSERT_EQUAL_INT(TUNE_LIMIT_SETTLE_TICKS, converged_tick);
    TEST_ASSERT_EQUAL_INT(TUNE_STATE_CONVERGED, ctx.state);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 600.0f, ctx.frequency);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1200.0f, ctx.voltage);
}

TEST_CASE("autotune limit flicker still settles (cumulative ticks)", "[auto_tune]")
{
    /* Power measurement noise flickering can_increase around the limit:
     * the settle counter is cumulative (only a critical backoff resets
     * it), so the flicker must still end in convergence — not an endless
     * climb or stall. */
    init_phase2();

    tune_result_t r;
    int converged_tick = -1;
    for (int i = 1; i <= 40; i++) {
        bool ci = (i % 2 != 0); /* odd ticks: headroom, even: at limit */
        r = tune_step(&ctx, 10.0f, 0.0f, ci, false);
        if (r.converged) {
            converged_tick = i;
            break;
        }
    }
    TEST_ASSERT(converged_tick > 0);
    TEST_ASSERT_EQUAL_INT(TUNE_STATE_CONVERGED, ctx.state);
    /* Climbed a little while flickering, but stayed close to start */
    TEST_ASSERT(ctx.frequency >= 600.0f && ctx.frequency <= 610.0f);
}

TEST_CASE("autotune critical reverts the pending frequency step", "[auto_tune]")
{
    init_phase1();

    tune_result_t r = tune_step(&ctx, 10.0f, 0.0f, true, false);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 610.0f, ctx.frequency);

    r = tune_step(&ctx, 10.0f, 0.0f, false, true);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 600.0f, ctx.frequency);
    TEST_ASSERT_TRUE(r.phase2); /* settle with fine steps */
    TEST_ASSERT_EQUAL_INT(TUNE_STATE_PHASE2, ctx.state);
    TEST_ASSERT_FALSE(r.converged);
}

TEST_CASE("autotune critical backoff walks down to a stable point", "[auto_tune]")
{
    init_phase2();

    /* Repeated criticals with nothing pending: step the frequency down
     * one fine step each time */
    tune_result_t r = tune_step(&ctx, 10.0f, 0.0f, false, true);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 599.0f, ctx.frequency);

    r = tune_step(&ctx, 10.0f, 0.0f, false, true);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 598.0f, ctx.frequency);

    r = tune_step(&ctx, 10.0f, 0.0f, false, true);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 597.0f, ctx.frequency);

    /* Below the critical level now: hold and settle to convergence */
    int converged_tick = -1;
    for (int i = 1; i <= TUNE_LIMIT_SETTLE_TICKS + 3; i++) {
        r = tune_step(&ctx, 10.0f, 0.0f, false, false);
        if (r.converged) {
            converged_tick = i;
            break;
        }
    }
    TEST_ASSERT_EQUAL_INT(TUNE_LIMIT_SETTLE_TICKS, converged_tick);
    TEST_ASSERT_EQUAL_INT(TUNE_STATE_CONVERGED, ctx.state);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 597.0f, ctx.frequency);
}

TEST_CASE("autotune critical at the frequency floor still converges", "[auto_tune]")
{
    tune_ctx_init(&ctx, 1200.0f, 400.0f, 1400.0f, 1000.0f);
    ctx.state = TUNE_STATE_PHASE2;

    /* Nothing to back off (pinned at the hard floor): just hold and
     * settle */
    tune_result_t r = tune_step(&ctx, 10.0f, 0.0f, false, true);
    TEST_ASSERT_FALSE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 400.0f, ctx.frequency);

    int converged_tick = -1;
    for (int i = 1; i <= TUNE_LIMIT_SETTLE_TICKS + 3; i++) {
        r = tune_step(&ctx, 10.0f, 0.0f, false, false);
        if (r.converged) {
            converged_tick = i;
            break;
        }
    }
    TEST_ASSERT_EQUAL_INT(TUNE_LIMIT_SETTLE_TICKS, converged_tick);
    TEST_ASSERT_EQUAL_INT(TUNE_STATE_CONVERGED, ctx.state);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 400.0f, ctx.frequency);
}

TEST_CASE("autotune headroom/critical oscillation hits the phase2 time cap", "[auto_tune]")
{
    /* A point pinned right against the limit: every headroom tick steps
     * up, the next critical reverts it. No settle tick ever completes a
     * run, so the phase-2 time cap must bound the oscillation (the rev-1
     * tuner flip-flopped 422.5 <-> 425 MHz forever in this situation). */
    init_phase2();

    tune_result_t r;
    int converged_tick = -1;
    for (int i = 1; i <= TUNE_PHASE2_TICK_CAP + 5; i++) {
        bool headroom = (i % 2 != 0);
        r = tune_step(&ctx, 10.0f, 0.0f, headroom, !headroom);
        if (r.converged) {
            converged_tick = i;
            break;
        }
    }
    TEST_ASSERT_EQUAL_INT(TUNE_PHASE2_TICK_CAP, converged_tick);
    TEST_ASSERT_EQUAL_INT(TUNE_STATE_CONVERGED, ctx.state);
    /* Oscillated around the start point, did not wander away */
    TEST_ASSERT(ctx.frequency >= 595.0f && ctx.frequency <= 605.0f);
}

TEST_CASE("autotune error guard raises voltage after two ticks", "[auto_tune]")
{
    init_phase1();

    /* Tick 1: error 6 % > 5 % -> counted, but one confirming tick is needed */
    tune_result_t r = tune_step(&ctx, 10.0f, 6.0f, true, false);
    TEST_ASSERT_FALSE(r.apply);
    TEST_ASSERT_EQUAL_INT(1, ctx.error_ticks);

    /* Tick 2: still over -> elevated error is an undervolt signature:
     * nothing pending to revert, so raise the voltage one phase-1 step.
     * The frequency is left alone. */
    r = tune_step(&ctx, 10.0f, 6.0f, true, false);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 600.0f, ctx.frequency);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1205.0f, ctx.voltage);
    TEST_ASSERT_EQUAL_INT(0, ctx.error_ticks);
    TEST_ASSERT_EQUAL_INT(TUNE_KNOB_VOLT, ctx.pending_knob);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 5.0f, ctx.pending_delta);
    TEST_ASSERT_FALSE(ctx.error_floor_latched);
}

TEST_CASE("autotune error guard reverts pending frequency then raises voltage", "[auto_tune]")
{
    init_phase2();

    /* Tick 1: +1 MHz (601), pending */
    tune_result_t r = tune_step(&ctx, 10.0f, 0.0f, true, false);
    TEST_ASSERT_TRUE(r.apply);

    /* Tick 2: error spike starts */
    r = tune_step(&ctx, 10.0f, 7.0f, true, false);
    TEST_ASSERT_FALSE(r.apply);

    /* Tick 3: confirmed -> the pending upward FREQUENCY change (the likely
     * cause) is reverted, and the voltage is raised by the phase-2 step */
    r = tune_step(&ctx, 10.0f, 7.0f, true, false);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 600.0f, ctx.frequency);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1201.0f, ctx.voltage);
    /* The voltage bump is now the pending change (the revert was consumed) */
    TEST_ASSERT_EQUAL_INT(TUNE_KNOB_VOLT, ctx.pending_knob);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1.0f, ctx.pending_delta);
}

TEST_CASE("autotune error guard recovers undervolt by climbing voltage", "[auto_tune]")
{
    /* The live case: a BM1370 at 1050 mV reads 13-22% error, but the same
     * silicon reads 2-3% around 1150 mV. The guard must keep climbing the
     * voltage (bumps STACK on the previous pending bump) until the error
     * falls back under the absolute 5% limit, then resume climbing the
     * frequency. */
    tune_ctx_init(&ctx, 1050.0f, 425.0f, 1400.0f, 1000.0f);
    ctx.state = TUNE_STATE_PHASE1;

    /* Tick 1: 16% -> counted, not yet acting */
    tune_result_t r = tune_step(&ctx, 100.0f, 16.0f, true, false);
    TEST_ASSERT_FALSE(r.apply);
    TEST_ASSERT_FALSE(ctx.error_floor_latched);

    /* Tick 2: confirmed -> +5 mV (1055) */
    r = tune_step(&ctx, 100.0f, 16.0f, true, false);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1055.0f, ctx.voltage);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 425.0f, ctx.frequency);
    TEST_ASSERT_EQUAL_INT(0, ctx.voltage_bumps_no_help);

    /* Tick 3: still high while the bump settles -> counted */
    r = tune_step(&ctx, 100.0f, 15.0f, true, false);
    TEST_ASSERT_FALSE(r.apply);

    /* Tick 4: confirmed, the error improved (15 < 16) -> +5 mV ON TOP of
     * the still-pending bump (1055 -> 1060), no "no help" counting */
    r = tune_step(&ctx, 100.0f, 15.0f, true, false);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1060.0f, ctx.voltage);
    TEST_ASSERT_EQUAL_INT(0, ctx.voltage_bumps_no_help);
    TEST_ASSERT_FALSE(ctx.error_floor_latched);

    /* Tick 5: 4% -> healthy again: the recovery sequence counts as solved
     * and the frequency climb resumes */
    r = tune_step(&ctx, 100.0f, 4.0f, true, false);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1060.0f, ctx.voltage);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 435.0f, ctx.frequency);
    TEST_ASSERT_EQUAL_INT(0, ctx.voltage_bumps_no_help);
    TEST_ASSERT_EQUAL_INT(0, ctx.error_ticks);
    TEST_ASSERT_FALSE(ctx.error_floor_latched);
}

TEST_CASE("autotune error guard keeps a pending frequency backoff", "[auto_tune]")
{
    /* A pending frequency DOWN step (a critical backoff) can only help the
     * error, so the guard must keep it and raise the voltage on top
     * instead of "reverting" it back up. */
    init_phase2();

    tune_result_t r = tune_step(&ctx, 10.0f, 0.0f, false, true);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 599.0f, ctx.frequency);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, -1.0f, ctx.pending_delta);

    /* Error spike starts (the backoff itself may cause a brief spike) */
    r = tune_step(&ctx, 10.0f, 7.0f, true, false);
    TEST_ASSERT_FALSE(r.apply);

    /* Confirmed: the backoff is kept, the voltage is raised */
    r = tune_step(&ctx, 10.0f, 7.0f, true, false);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 599.0f, ctx.frequency);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1201.0f, ctx.voltage);
    TEST_ASSERT_EQUAL_INT(TUNE_KNOB_VOLT, ctx.pending_knob);
}

TEST_CASE("autotune error guard latches the chip floor after failed bumps", "[auto_tune]")
{
    /* A genuinely degraded chip: no amount of voltage reduces the error.
     * After TUNE_ERROR_BUMP_NO_HELP ineffective bumps the current level
     * latches as the chip floor and the guard stands down so the tuner
     * can still climb. */
    init_phase1();

    /* Tick 1: 20% -> counted */
    tune_result_t r = tune_step(&ctx, 10.0f, 20.0f, true, false);
    TEST_ASSERT_FALSE(r.apply);
    TEST_ASSERT_FALSE(ctx.error_floor_latched);

    /* Tick 2: confirmed -> +5 mV (1205); no previous bump to judge yet */
    r = tune_step(&ctx, 10.0f, 20.0f, true, false);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1205.0f, ctx.voltage);
    TEST_ASSERT_EQUAL_INT(0, ctx.voltage_bumps_no_help);

    /* Tick 3: counted */
    r = tune_step(&ctx, 10.0f, 20.0f, true, false);
    TEST_ASSERT_FALSE(r.apply);

    /* Tick 4: confirmed -> 20 == 20 (no help, #1), +5 mV (1210) */
    r = tune_step(&ctx, 10.0f, 20.0f, true, false);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1210.0f, ctx.voltage);
    TEST_ASSERT_EQUAL_INT(1, ctx.voltage_bumps_no_help);

    /* Tick 5: counted */
    r = tune_step(&ctx, 10.0f, 20.0f, true, false);
    TEST_ASSERT_FALSE(r.apply);

    /* Tick 6: confirmed -> no help #2, +5 mV (1215) */
    r = tune_step(&ctx, 10.0f, 20.0f, true, false);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1215.0f, ctx.voltage);
    TEST_ASSERT_EQUAL_INT(2, ctx.voltage_bumps_no_help);
    TEST_ASSERT_FALSE(ctx.error_floor_latched);

    /* Tick 7: counted */
    r = tune_step(&ctx, 10.0f, 20.0f, true, false);
    TEST_ASSERT_FALSE(r.apply);

    /* Tick 8: confirmed -> no help #3 -> the floor latches */
    r = tune_step(&ctx, 10.0f, 20.0f, true, false);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1220.0f, ctx.voltage);
    TEST_ASSERT_EQUAL_INT(3, ctx.voltage_bumps_no_help);
    TEST_ASSERT_TRUE(ctx.error_floor_latched);

    /* Latched: the guard is fully stood down even though the error is
     * still 20%, and the frequency climb continues */
    r = tune_step(&ctx, 10.0f, 20.0f, true, false);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_TRUE(ctx.error_floor_latched);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 610.0f, ctx.frequency);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1220.0f, ctx.voltage);
}

TEST_CASE("autotune error guard latches at the voltage ceiling", "[auto_tune]")
{
    /* Error stays over the limit and the voltage is already at the user
     * ceiling: there is nothing more to give -> latch the chip floor. */
    tune_ctx_init(&ctx, 1400.0f, 600.0f, 1400.0f, 1000.0f);
    ctx.state = TUNE_STATE_PHASE1;

    tune_result_t r = tune_step(&ctx, 10.0f, 20.0f, true, false);
    TEST_ASSERT_FALSE(r.apply);
    TEST_ASSERT_FALSE(ctx.error_floor_latched);

    r = tune_step(&ctx, 10.0f, 20.0f, true, false);
    TEST_ASSERT_FALSE(r.apply);
    TEST_ASSERT_TRUE(ctx.error_floor_latched);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1400.0f, ctx.voltage);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 600.0f, ctx.frequency);
}

TEST_CASE("autotune freq pinned at ceiling settles and converges", "[auto_tune]")
{
    /* Low max_freq live case: start 2.5 MHz below the ceiling. Climb to
     * the ceiling once; with the frequency pinned the error guard owns
     * the voltage and the tuner settles at the point. */
    tune_ctx_init(&ctx, 1050.0f, 422.5f, 1400.0f, 425.0f);
    ctx.state = TUNE_STATE_PHASE1;

    /* Climb to the ceiling (the +10 step clamps to +2.5) */
    tune_result_t r = tune_step(&ctx, 100.0f, 2.0f, true, false);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 425.0f, ctx.frequency);

    /* Error elevated at the pin: tick 1 is only counted */
    r = tune_step(&ctx, 100.0f, 8.0f, true, false);
    TEST_ASSERT_FALSE(r.apply);

    /* Confirmed: the pending +2.5 MHz step (the one that pinned us to the
     * ceiling) is reverted, and the voltage is raised on top */
    r = tune_step(&ctx, 100.0f, 8.0f, true, false);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 422.5f, ctx.frequency);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1055.0f, ctx.voltage);
    TEST_ASSERT_EQUAL_INT(TUNE_KNOB_VOLT, ctx.pending_knob);

    /* Error healthy: the frequency climbs back to the ceiling (clamped
     * again to +2.5) ... */
    r = tune_step(&ctx, 100.0f, 2.0f, true, false);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 425.0f, ctx.frequency);

    /* ... then nothing more to climb -> settle to convergence at the
     * ceiling, voltage held by the guard */
    int converged_tick = -1;
    for (int i = 1; i <= TUNE_LIMIT_SETTLE_TICKS + 3; i++) {
        r = tune_step(&ctx, 100.0f, 2.0f, true, false);
        if (r.converged) {
            converged_tick = i;
            break;
        }
        TEST_ASSERT_FLOAT_WITHIN(0.001f, 425.0f, ctx.frequency);
        TEST_ASSERT_FLOAT_WITHIN(0.001f, 1055.0f, ctx.voltage);
    }
    TEST_ASSERT_EQUAL_INT(TUNE_LIMIT_SETTLE_TICKS, converged_tick);
    TEST_ASSERT_EQUAL_INT(TUNE_STATE_CONVERGED, ctx.state);
}

TEST_CASE("autotune external voltage bump is recorded as pending", "[auto_tune]")
{
    init_phase1();

    float v = tune_record_external_voltage(&ctx, 5.0f);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1205.0f, v);
    TEST_ASSERT_EQUAL_INT(TUNE_KNOB_VOLT, ctx.pending_knob);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 5.0f, ctx.pending_delta);

    /* The bump sticks: the next tick just resumes the frequency climb on
     * top of it (rev 2 makes no metric-based revert of voltage changes) */
    tune_result_t r = tune_step(&ctx, 10.0f, 0.0f, true, false);
    TEST_ASSERT_TRUE(r.apply);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1205.0f, ctx.voltage);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 610.0f, ctx.frequency);
    TEST_ASSERT_EQUAL_INT(TUNE_KNOB_FREQ, ctx.pending_knob);
}

TEST_CASE("autotune external voltage bump edges", "[auto_tune]")
{
    tune_ctx_init(&ctx, 1200.0f, 600.0f, 1400.0f, 1000.0f); /* SLEEP */
    float v = tune_record_external_voltage(&ctx, 5.0f);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1200.0f, v); /* no-op in SLEEP */

    ctx.state = TUNE_STATE_PHASE1;
    v = tune_record_external_voltage(&ctx, 0.0f);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1200.0f, v); /* zero bump is a no-op */

    /* Clamped at the user ceiling: 1398 + 5 -> 1400 (delta 2) */
    ctx.voltage = 1398.0f;
    v = tune_record_external_voltage(&ctx, 5.0f);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1400.0f, v);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 2.0f, ctx.pending_delta);
}

TEST_CASE("autotune state names", "[auto_tune]")
{
    TEST_ASSERT_EQUAL_STRING("sleep", tune_state_name(TUNE_STATE_SLEEP));
    TEST_ASSERT_EQUAL_STRING("bisect", tune_state_name(TUNE_STATE_PHASE1));
    TEST_ASSERT_EQUAL_STRING("fine_tune", tune_state_name(TUNE_STATE_PHASE2));
    TEST_ASSERT_EQUAL_STRING("converged", tune_state_name(TUNE_STATE_CONVERGED));
    TEST_ASSERT_EQUAL_STRING("unknown", tune_state_name((tune_state_t) 99));
}
