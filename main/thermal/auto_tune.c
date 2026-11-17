// auto_tune.c
//
// Embedded autotune driver: owns the 1 Hz / 30 s cadence, NVS persistence,
// dead-core detection (P5/P11), manual V/F change detection and the
// fan/temperature limit ratchets. All tuning DECISIONS live in the pure,
// unit-tested module auto_tune_decide.c — this file only wires it to
// global state.
//
// Cadence (called from the power management task at ~10 Hz):
//   * 1 Hz : fan/limit ratchets, manual V/F drift detection, dead-core check,
//            SLEEP countdown
//   * 30 s : one tuning tick — feed the limit/error state to the decision
//            module (auto_tune_decide.c) and apply the returned V/F
//
// Persistence: NVS is written only when the tuner converges (60 s debounce,
// P3). A manual V/F change anywhere (UI, BAP, overheat recovery) is detected
// via the NVS cache and restarts tuning from the new values (P12).

#include "auto_tune.h"
#include "auto_tune_decide.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "global_state.h"
#include "nvs_config.h"
#include <math.h>
#include <pthread.h>
#include <string.h>

static const char * TAG = "AutoTune";

// Tuning cadence
#define TUNE_PERIOD_MS        1000   // 1 Hz bookkeeping gate
#define TUNE_EVAL_PERIOD_MS   30000  // 30 s tuning tick (one change per tick)
#define WARMUP_DELAY_S        45     // SLEEP before phase 1 (old waitForStartUp)

// Dead-core detection (P5: 3 x 1 s confirmation)
#define DEAD_CORE_CONFIRM_TICKS 3
#define MAX_ASICS 6                  // clamp for the per-domain tick table
#define MAX_DOMAINS 8
#define DEAD_CORE_DEAD_PCT 0.10f     // domain < 10 % of its ASIC average

// NVS write debounce (P3)
#define NVS_WRITE_DEBOUNCE_MS 60000

// Manual-change detection: NVS V/F differs from the last-seen value
#define NVS_VOLTAGE_EPS_MV 0.5f
#define NVS_FREQUENCY_EPS_MHZ 0.5f

// Efficiency mode: only use hr/w when power is above this (avoid div-by-0
// and divide-by-tiny-number blow-ups at startup)
#define TUNE_POWER_GUARD_W 0.1f

auto_tune_settings AUTO_TUNE = {
    .voltage = 0,
    .frequency = 0,
    .power_limit = 0,
    .fan_limit = 0,
    .max_voltage_asic = 0,
    .max_frequency_asic = 0,
    .max_temp_asic = 0,
    .auto_tune_hashrate = false,
    .overshot_power_limit = 0,
    .overshot_fanspeed = 0,
    .max_temp_vr = 0,
    .tune_mode_efficiency = false
};

static GlobalState * GLOBAL_STATE;
static int waitCounter = 0;
static int64_t last_run_us = 0;
static int64_t last_eval_run_us = 0;
static uint8_t dead_core_ticks[MAX_ASICS][MAX_DOMAINS] = {0};
static float nvs_voltage_last_seen = 0;
static float nvs_frequency_last_seen = 0;
static int64_t last_nvs_write_ms = 0;

void auto_tune_init(GlobalState * _GLOBAL_STATE)
{
    GLOBAL_STATE = _GLOBAL_STATE;
    AUTO_TUNE.power_limit = nvs_config_get_u16(NVS_CONFIG_KEY_POWER_LIMIT);
    AUTO_TUNE.fan_limit = nvs_config_get_u16(NVS_CONFIG_KEY_FAN_LIMIT);
    AUTO_TUNE.max_voltage_asic = nvs_config_get_u16(NVS_CONFIG_KEY_MAX_VOLTAGE_ASIC);
    AUTO_TUNE.max_frequency_asic = nvs_config_get_u16(NVS_CONFIG_KEY_MAX_FREQUENCY_ASIC);
    AUTO_TUNE.max_temp_asic = nvs_config_get_u16(NVS_CONFIG_KEY_MAX_TEMP_ASIC);
    AUTO_TUNE.auto_tune_hashrate = nvs_config_get_bool(NVS_CONFIG_KEY_AUTO_TUNE_ENABLE);
    AUTO_TUNE.overshot_power_limit = nvs_config_get_float(NVS_CONFIG_KEY_OVERSHOT_POWER_LIMIT);
    AUTO_TUNE.overshot_fanspeed = nvs_config_get_u16(NVS_CONFIG_KEY_OVERSHOT_FAN_LIMIT);
    AUTO_TUNE.max_temp_vr = nvs_config_get_u16(NVS_CONFIG_KEY_MAX_TEMP_VR);
    AUTO_TUNE.tune_mode_efficiency = nvs_config_get_bool(NVS_CONFIG_KEY_AUTO_TUNE_MODE);

    float v = (float) nvs_config_get_u16(NVS_CONFIG_ASIC_VOLTAGE);
    float f = nvs_config_get_float(NVS_CONFIG_ASIC_FREQUENCY);
    nvs_voltage_last_seen = v;
    nvs_frequency_last_seen = f;
    tune_ctx_init(&AUTO_TUNE.tune, v, f, AUTO_TUNE.max_voltage_asic, AUTO_TUNE.max_frequency_asic);
    AUTO_TUNE.voltage = AUTO_TUNE.tune.voltage;
    AUTO_TUNE.frequency = AUTO_TUNE.tune.frequency;

    waitCounter = WARMUP_DELAY_S;
    last_run_us = esp_timer_get_time();
    last_eval_run_us = last_run_us;
    last_nvs_write_ms = 0;
    memset(dead_core_ticks, 0, sizeof(dead_core_ticks));

    // Convergence survived the last reboot: adopt the stored point as-is
    // (the power task would apply those same NVS values anyway) and do not
    // re-tune until something changes (manual V/F edit, overheat, ...).
    if (AUTO_TUNE.auto_tune_hashrate && nvs_config_get_bool(NVS_CONFIG_KEY_AUTO_TUNE_COMPLETE)) {
        AUTO_TUNE.tune.state = TUNE_STATE_CONVERGED;
        ESP_LOGI(TAG, "tune_complete set: starting converged at %.0f mV / %.1f MHz", v, f);
    }
}

// Hashrate fed to the decision module: the 10-minute value.
//
// The module uses it ONLY as a "hash data exists" gate (metric <= 0 ->
// no-op); it deliberately makes NO improve/hurt decisions against it — the
// 10-min window lags a 30 s tick by ~10 min, so every step read as "flat"
// and the old metric-driven ladder converged the tuner minutes after start,
// far below the power limit (see auto_tune_decide.h, rev-2 header).
//
// Why not hashrate_1m even as a gate: it is a 12 s rolling average of a
// SHARE-driven counter that swings ±10 % tick-to-tick purely from pool
// variance (observed live: 785–961 MH/s with the ASIC pinned at one V/F).
// hashrate_10m is stable; (startup: it ramps up from 0 as the window
// fills, and the SLEEP->phase 1 transition already requires
// current_hashrate > 0).
static float tuning_metric(void)
{
    float hr = GLOBAL_STATE->SYSTEM_MODULE.hashrate_10m;
    if (hr <= 1.0f) {
        hr = GLOBAL_STATE->SYSTEM_MODULE.hashrate_1m; /* window not filled yet */
    }
    if (AUTO_TUNE.tune_mode_efficiency) {
        float pwr = GLOBAL_STATE->POWER_MANAGEMENT_MODULE.power;
        if (pwr > TUNE_POWER_GUARD_W) {
            return hr / pwr;
        }
    }
    return hr;
}

// Headroom check: only raise values while all limits are respected (P2).
static bool can_increase_values(void)
{
    return GLOBAL_STATE->POWER_MANAGEMENT_MODULE.fan_perc < AUTO_TUNE.fan_limit &&
           GLOBAL_STATE->POWER_MANAGEMENT_MODULE.power < AUTO_TUNE.power_limit &&
           GLOBAL_STATE->POWER_MANAGEMENT_MODULE.chip_temp_avg < AUTO_TUNE.max_temp_asic &&
           GLOBAL_STATE->POWER_MANAGEMENT_MODULE.chip_temp2_avg < AUTO_TUNE.max_temp_asic &&
           GLOBAL_STATE->POWER_MANAGEMENT_MODULE.vr_temp < AUTO_TUNE.max_temp_vr;
}

// Critical headroom loss: an immediate back-off is required (P9).
static bool critical_limithit(void)
{
    return GLOBAL_STATE->POWER_MANAGEMENT_MODULE.chip_temp_avg > AUTO_TUNE.max_temp_asic ||
           GLOBAL_STATE->POWER_MANAGEMENT_MODULE.chip_temp2_avg > AUTO_TUNE.max_temp_asic ||
           GLOBAL_STATE->POWER_MANAGEMENT_MODULE.power >= AUTO_TUNE.power_limit + AUTO_TUNE.overshot_power_limit ||
           GLOBAL_STATE->POWER_MANAGEMENT_MODULE.fan_perc >= AUTO_TUNE.fan_limit + AUTO_TUNE.overshot_fanspeed ||
           GLOBAL_STATE->POWER_MANAGEMENT_MODULE.vr_temp > AUTO_TUNE.max_temp_vr;
}

// Re-seed the state machine from the persisted V/F values and go back to
// SLEEP. Called on manual change detection and by auto_tune_reset_state().
static void reset_tune_state(void)
{
    float v = (float) nvs_config_get_u16(NVS_CONFIG_ASIC_VOLTAGE);
    float f = nvs_config_get_float(NVS_CONFIG_ASIC_FREQUENCY);
    nvs_voltage_last_seen = v;
    nvs_frequency_last_seen = f;
    tune_ctx_init(&AUTO_TUNE.tune, v, f, AUTO_TUNE.max_voltage_asic, AUTO_TUNE.max_frequency_asic);
    AUTO_TUNE.voltage = AUTO_TUNE.tune.voltage;
    AUTO_TUNE.frequency = AUTO_TUNE.tune.frequency;
    waitCounter = WARMUP_DELAY_S;
    memset(dead_core_ticks, 0, sizeof(dead_core_ticks));
    nvs_config_set_bool(NVS_CONFIG_KEY_AUTO_TUNE_COMPLETE, false);
    ESP_LOGI(TAG, "Autotune reset: re-tuning from %.0f mV / %.1f MHz", v, f);
}

void auto_tune_reset_state(void)
{
    if (GLOBAL_STATE == NULL) return;
    reset_tune_state();
}

// Persist the converged values + tune_complete (only called from the
// convergence branch, i.e. never during tuning — P3).
static void persist_tuned_values(void)
{
    int64_t now_ms = esp_timer_get_time() / 1000;
    if (last_nvs_write_ms != 0 && (now_ms - last_nvs_write_ms) < NVS_WRITE_DEBOUNCE_MS) {
        ESP_LOGW(TAG, "Convergence persist debounced (< 60 s since last NVS write)");
        return;
    }
    uint16_t v = (uint16_t) lroundf(AUTO_TUNE.voltage);
    float f = AUTO_TUNE.frequency;
    nvs_config_set_u16(NVS_CONFIG_ASIC_VOLTAGE, v);
    nvs_config_set_float(NVS_CONFIG_ASIC_FREQUENCY, f);
    nvs_config_set_bool(NVS_CONFIG_KEY_AUTO_TUNE_COMPLETE, true);
    last_nvs_write_ms = now_ms;
    // The cache now matches what we just wrote — sync last_seen so the
    // drift check does not treat our own write as a manual change.
    nvs_voltage_last_seen = (float) v;
    nvs_frequency_last_seen = f;
    ESP_LOGI(TAG, "Persisted tuned values: %u mV / %.1f MHz (tune_complete = true)", v, f);
}

// If the persisted V/F values changed outside the tuner (UI, BAP, or the
// overheat-recovery path writing reduced values), re-tune from the new
// values. All writers go through nvs_config_set_*, which updates the RAM
// cache immediately, so this one check covers every path (P12).
static void check_nvs_drift(void)
{
    float v = (float) nvs_config_get_u16(NVS_CONFIG_ASIC_VOLTAGE);
    float f = nvs_config_get_float(NVS_CONFIG_ASIC_FREQUENCY);
    if (fabsf(v - nvs_voltage_last_seen) > NVS_VOLTAGE_EPS_MV ||
        fabsf(f - nvs_frequency_last_seen) > NVS_FREQUENCY_EPS_MHZ) {
        ESP_LOGI(TAG, "Persisted V/F changed (%.0f mV / %.1f MHz -> %.0f mV / %.1f MHz), restarting autotune",
                 nvs_voltage_last_seen, nvs_frequency_last_seen, v, f);
        reset_tune_state();
        return;
    }
    nvs_voltage_last_seen = v;
    nvs_frequency_last_seen = f;
}

// Dead-core detection (P5/P11): a domain producing < 10 % of its ASIC's
// domain average for 3 consecutive 1 s checks is confirmed dead; respond by
// bumping the voltage by one adaptive step (recorded as a pending change so
// the next 30 s tick reverts it if it hurt). The domain data is read under
// the monitor task's lock — the old code read it from another task without
// synchronization.
static void check_dead_cores(void)
{
    HashrateMonitorModule * mon = &GLOBAL_STATE->HASHRATE_MONITOR_MODULE;
    if (!mon->is_initialized) return;

    int asic_count = GLOBAL_STATE->DEVICE_CONFIG.family.asic_count;
    int domains = GLOBAL_STATE->DEVICE_CONFIG.family.asic.hash_domains;
    if (asic_count > MAX_ASICS) asic_count = MAX_ASICS;
    if (domains > MAX_DOMAINS) domains = MAX_DOMAINS;
    if (asic_count <= 0 || domains <= 0) return;

    bool core_died = false;
    pthread_mutex_lock(&mon->lock);
    for (int i = 0; i < asic_count; i++) {
        float avg_hash = 0;
        for (int d = 0; d < domains; d++) {
            avg_hash += mon->domain_measurements[i][d].hashrate;
        }
        avg_hash /= domains;
        for (int d = 0; d < domains; d++) {
            if (mon->domain_measurements[i][d].hashrate <= avg_hash * DEAD_CORE_DEAD_PCT) {
                if (dead_core_ticks[i][d] < 255) dead_core_ticks[i][d]++;
                if (dead_core_ticks[i][d] >= DEAD_CORE_CONFIRM_TICKS) core_died = true;
            } else {
                dead_core_ticks[i][d] = 0;
            }
        }
    }
    pthread_mutex_unlock(&mon->lock);

    if (core_died) {
        AUTO_TUNE.voltage = tune_record_external_voltage(&AUTO_TUNE.tune, AUTO_TUNE.tune.voltage_step);
        ESP_LOGW(TAG, "Dead core confirmed, voltage bumped to %.0f mV", AUTO_TUNE.voltage);
    }
}

void auto_tune()
{
    int64_t now_us = esp_timer_get_time();
    if (now_us - last_run_us < TUNE_PERIOD_MS * 1000LL) return;
    last_run_us = now_us;

    // ---- 1 Hz bookkeeping --------------------------------------------------

    // Fan/temperature limit ratchets: track manual fan page changes
    bool pid_active = nvs_config_get_bool(NVS_CONFIG_AUTO_FAN_SPEED);
    if (!pid_active) {
        int8_t manspeed = GLOBAL_STATE->POWER_MANAGEMENT_MODULE.fan_perc;
        int8_t page_limit = nvs_config_get_u16(NVS_CONFIG_KEY_FAN_LIMIT);
        if (page_limit < manspeed + 1) {
            AUTO_TUNE.fan_limit = (manspeed + 1 > page_limit) ? (uint16_t) (manspeed + 1) : page_limit;
        }
    } else {
        int targettemp = nvs_config_get_u16(NVS_CONFIG_TEMP_TARGET);
        int page_limit = nvs_config_get_u16(NVS_CONFIG_KEY_MAX_TEMP_ASIC);
        if (page_limit < targettemp + 1) {
            AUTO_TUNE.max_temp_asic = (targettemp + 1 > page_limit) ? (uint8_t) (targettemp + 1) : page_limit;
        }
    }

    // Manual V/F change (or overheat recovery) -> restart tuning (P12)
    check_nvs_drift();

    // SLEEP: countdown, then start phase 1 once the ASIC is actually hashing
    if (AUTO_TUNE.tune.state == TUNE_STATE_SLEEP) {
        if (waitCounter > 0) {
            waitCounter--;
            return;
        }
        if (GLOBAL_STATE->SYSTEM_MODULE.current_hashrate > 0.0f) {
            AUTO_TUNE.tune.state = TUNE_STATE_PHASE1;
            ESP_LOGI(TAG, "Autotune phase 1 starting at %.0f mV / %.1f MHz", AUTO_TUNE.tune.voltage, AUTO_TUNE.tune.frequency);
        }
        return;
    }

    // CONVERGED: keep the point unless a limit + overshoot is breached; if
    // breached, fall through to the 30 s tick so tune_step throttles.
    if (AUTO_TUNE.tune.state == TUNE_STATE_CONVERGED && !critical_limithit()) {
        return;
    }

    // Dead-core check (1 Hz, 3-tick hysteresis)
    check_dead_cores();

    // ---- 30 s tuning tick ---------------------------------------------------
    if (now_us - last_eval_run_us < TUNE_EVAL_PERIOD_MS * 1000LL) return;
    last_eval_run_us = now_us;

    float metric = tuning_metric();
    if (metric <= 0.0f) return;

    float error_pct = GLOBAL_STATE->SYSTEM_MODULE.error_percentage;
    tune_result_t res = tune_step(&AUTO_TUNE.tune, metric, error_pct,
                                  can_increase_values(), critical_limithit());
    AUTO_TUNE.voltage = AUTO_TUNE.tune.voltage;
    AUTO_TUNE.frequency = AUTO_TUNE.tune.frequency;

    if (res.phase2) {
        ESP_LOGI(TAG, "Autotune: phase 1 -> phase 2 (fine tune)");
    }
    if (res.apply) {
        ESP_LOGI(TAG, "Autotune: %.0f mV / %.1f MHz (%s, metric %.4f)",
                 AUTO_TUNE.voltage, AUTO_TUNE.frequency,
                 tune_state_name(AUTO_TUNE.tune.state), metric);
    }
    if (res.converged) {
        ESP_LOGI(TAG, "Autotune converged: %.0f mV / %.1f MHz (metric %.4f)",
                 AUTO_TUNE.voltage, AUTO_TUNE.frequency, metric);
        persist_tuned_values();
    }
}

float auto_tune_get_frequency()
{
    return AUTO_TUNE.frequency;
}

float auto_tune_get_voltage()
{
    return AUTO_TUNE.voltage;
}

bool auto_tune_get_auto_tune_hashrate()
{
    return AUTO_TUNE.auto_tune_hashrate;
}

void auto_tune_set_auto_tune_hashrate(bool enable)
{
    AUTO_TUNE.auto_tune_hashrate = enable;
}
