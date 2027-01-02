/*
;    Project:       SOVS-firmware
;    Subproject:    SOVS layer: climate run time (auto-stop, automatic restart)
;
;    The car ends a remote climate by itself after about 10 minutes. A "run" is
;    what the user asked for: from the first confirmed ON until
;      * the chosen duration has passed (config xvg cc_dur_manual / cc_dur_timer /
;        cc_stop_dur, minutes; then the layer sends the OFF), or
;      * an OFF is confirmed, the car is switched on, or the car stops and no
;        restart applies.
;    While more than SOVS_CC_RESTART_MIN_LEFT of the duration is left and the car
;    stops, the climate is started again after a short pause (wake budget and
;    minimum SOC without cable respected). With no duration set (0) the run is
;    simply the car's own run time.
;
;    The run only follows climates started through this module. One started by
;    the car's own departure timer or the dashboard is the car's business.
*/

#include "vehicle_vwegolf_sovs.h"

#include <cstdio>

#ifndef VWEGOLF_NATIVE_TEST
#include "ovms_notify.h"
#endif

#undef TAG
#define TAG "v-vwegolf-sovs"

// A climate ON was confirmed by the car.
void OvmsVehicleVWeGolfSovs::RunConfirmedOn(int now, Origin origin) {
    m_run.activated_at     = now;
    m_run.restart_inflight = false;
    m_run.restart_fails    = 0;
    m_run.restart_due_at   = 0;
    m_run.off_requested    = false;
    if (m_run.active) return;    // a restart or a repeated ON: the run goes on unchanged

    m_run = Run();
    m_run.active       = true;
    m_run.origin       = origin;
    m_run.started_at   = now;
    m_run.activated_at = now;
    int dur = (origin == KEEPWARM) ? CfgInt("cc_stop_dur", SOVS_STOP_DUR_DEF, 0, SOVS_CC_DUR_MAX_MIN)
            : (origin == TIMER)    ? CfgInt("cc_dur_timer", 0, 0, SOVS_CC_DUR_MAX_MIN)
            : (origin == FROST)    ? CfgInt("frost_dur", SOVS_FROST_DUR_DEF, 1, SOVS_CC_DUR_MAX_MIN)
                                   : CfgInt("cc_dur_manual", 0, 0, SOVS_CC_DUR_MAX_MIN);
    if (dur > 0) {
        m_run.dur_min     = dur;
        m_run.autostop_at = now + dur * 60;
        ESP_LOGI(TAG, "Climate auto-stop armed: %d min", dur);
    }
}

void OvmsVehicleVWeGolfSovs::RunEnd(const char* why) {
    if (!m_run.active) return;
    ESP_LOGI(TAG, "Climate run ended (%s)", why);
    m_run = Run();
}

void OvmsVehicleVWeGolfSovs::RunTick(int now) {
    if (!m_run.active) return;
    if (StandardMetrics.ms_v_env_on->AsBool()) { RunEnd("car switched on"); return; }
    if (CmdBusy()) return;                     // a command is running: its outcome comes first

    bool hvac = StandardMetrics.ms_v_env_hvac->AsBool();
    int  left = m_run.autostop_at > 0 ? m_run.autostop_at - now : 0;

    // The chosen duration has passed.
    if (m_run.autostop_at > 0 && left <= 0) {
        if (!hvac) { RunEnd("duration passed"); return; }
        if (now < m_run.autostop_retry_at) return;
        m_run.autostop_retry_at = now + SOVS_AUTOSTOP_RETRY_S;
        char msg[40];
        snprintf(msg, sizeof(msg), "Auto-stop after %d min", m_run.dur_min);
        if (ClimateControl(false, AUTO_STOP) == Success) {
            ESP_LOGI(TAG, "Climate auto-stop after %d min", m_run.dur_min);
            MyNotify.NotifyString("info", "xvg.climate", msg);
        }
        return;                                // refused (e.g. driving): look again later
    }

    if (hvac) return;                          // running, nothing to do

    // The car stopped the climate by itself.
    bool wanted = (m_run.autostop_at > 0 && left > SOVS_CC_RESTART_MIN_LEFT &&
                   m_run.restarts < SOVS_CC_RESTART_MAX && !m_run.off_requested);
    if (!wanted) { RunEnd("car stopped climate"); return; }
    if (m_run.restart_due_at == 0) {
        m_run.restart_due_at = now + SOVS_CC_RESTART_PAUSE;
        ESP_LOGI(TAG, "Climate ended by the car with %d s of the duration left: restart in %d s",
                 left, SOVS_CC_RESTART_PAUSE);
        return;
    }
    if (now < m_run.restart_due_at) return;
    if (IgnitionOn()) { RunEnd("ignition on"); return; }   // someone is using the car

    // Restart: an AUTOMATIC start.
    const char* blocked = nullptr;
    int   minsoc = CfgInt("cc_timer_minsoc", 0, 0, 100);
    float soc    = StandardMetrics.ms_v_bat_soc->AsFloat();
    if (minsoc > 0 && !PluggedIn() && soc > 0.0F && soc < (float)minsoc)
        blocked = "battery below the minimum, no cable";
    if (!blocked) {
        WakeVerdict wake = AutoWakeBlocked();
        if (wake == WAKE_TOO_SOON) return;     // not an attempt: look again next second
        if (wake == WAKE_DAY_LIMIT) {
            blocked = "daily wake-up limit reached";
            WakeLimitResult(OP_CLIMATE);
        }
    }
    if (!blocked) {
        m_run.restarts++;
        m_run.restart_due_at   = 0;
        m_run.restart_inflight = true;
        ESP_LOGI(TAG, "Climate restart %d, %d s of the duration left", m_run.restarts, left);
        if (ClimateControl(true, RESTART) == Success) return;
        m_run.restart_inflight = false;
        blocked = "the car did not accept it";
    }
    ESP_LOGW(TAG, "Climate not restarted: %s", blocked);
    char msg[80];
    snprintf(msg, sizeof(msg), "Climate not restarted (%s)", blocked);
    MyNotify.NotifyString("info", "xvg.climate", msg);
    RunEnd("restart blocked");
}

// ---------------------------------------------------------------------------
// xvg.cc.end: when the running climate is expected to end, as UTC epoch seconds
// in a string ("0" = no run / module clock not set), so the app can show a
// countdown without knowing the module's settings.
//   * duration armed  -> the auto-stop time (restarts do not move it)
//   * no duration     -> start + the car's own run time (config xvg cc_carrun,
//                        default 10 min), an estimate; "0" once that has passed
// Re-published when the value moves by more than 2 s, so a wall-clock correction
// is followed without publishing every second.
// ---------------------------------------------------------------------------
void OvmsVehicleVWeGolfSovs::PublishEnd(int now, time_t wall) {
    long epoch = 0;
    if (m_run.active && (long)wall >= SOVS_CLOCK_MIN_EPOCH) {
        int end = m_run.autostop_at;
        if (end <= 0)
            end = m_run.started_at + CfgInt("cc_carrun", SOVS_CC_CARRUN_DEF, 5, 30) * 60;
        if (end > now) epoch = (long)wall + (long)(end - now);
    }
    long diff = epoch - m_cc_end_epoch;
    if (diff < 0) diff = -diff;
    if ((epoch == 0) == (m_cc_end_epoch == 0) && diff <= 2) return;
    m_cc_end_epoch = epoch;
    char buf[16];
    snprintf(buf, sizeof(buf), "%ld", epoch);
    m_ms_cc_end->SetValue(buf);
}

// Settings the app shows, mirrored from config so it can read them over MQTT.
//   xvg.cc.duration = "<timer>|<manual>" auto-stop minutes (0 = the car's own time)
void OvmsVehicleVWeGolfSovs::PublishSettings() {
    char buf[24];
    snprintf(buf, sizeof(buf), "%d|%d", CfgInt("cc_dur_timer", 0, 0, SOVS_CC_DUR_MAX_MIN),
             CfgInt("cc_dur_manual", 0, 0, SOVS_CC_DUR_MAX_MIN));
    if (m_ms_cc_duration->AsString() != buf) m_ms_cc_duration->SetValue(buf);
    PublishAutoSettings();
}
