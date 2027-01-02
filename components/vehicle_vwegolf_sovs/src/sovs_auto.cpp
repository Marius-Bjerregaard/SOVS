/*
;    Project:       SOVS-firmware
;    Subproject:    SOVS layer: keep-warm on short stops, cheap-charging plan
;
;    Both only decide WHEN; the start/stop itself is the official module's
;    command (through this layer's ClimateControl / Charge).
*/

#include "vehicle_vwegolf_sovs.h"

#include <cmath>
#include <cstdio>

#ifndef VWEGOLF_NATIVE_TEST
#include "ovms_config.h"
#include "ovms_notify.h"
#endif

#undef TAG
#define TAG "v-vwegolf-sovs"

void OvmsVehicleVWeGolfSovs::AutoInit() {
    m_ms_cc_stop = MyMetrics.InitString("xvg.cc.stop", SM_STALE_NONE, "");
    m_ms_c_plan  = MyMetrics.InitString("xvg.c.plan", SM_STALE_NONE, "none");
    // A request left in the config from before a reboot is not a new request.
    m_stop_req_seen     = MyConfig.GetParamValue("xvg", "cc_stop_req", "");
    m_stop_prev_on      = StandardMetrics.ms_v_env_on->AsBool();
    m_plan_prev_plugged = PluggedIn();
}

// xvg.cc.stop = "<on>|<dur>|<windows>|<places>" (the keep-warm settings, for the app)
void OvmsVehicleVWeGolfSovs::PublishAutoSettings() {
    if (!m_ms_cc_stop) return;
    char sd[24];
    snprintf(sd, sizeof(sd), "%s|%d", CfgBool("cc_stop_on", false) ? "on" : "off",
             CfgInt("cc_stop_dur", SOVS_STOP_DUR_DEF, 1, SOVS_CC_DUR_MAX_MIN));
    std::string v = std::string(sd)
        + "|" + MyConfig.GetParamValue("xvg", "cc_stop_windows", "")
        + "|" + MyConfig.GetParamValue("xvg", "cc_stop_places", "");
    if (m_ms_cc_stop->AsString() != v) m_ms_cc_stop->SetValue(v);
}

// ---------------------------------------------------------------------------
// Keep-warm on short stops (a shop or a petrol station on the way).
//
// Config (set by the app, which learns the values from its trip log):
//   xvg cc_stop_on       yes/no - automatic keep-warm (default no)
//   xvg cc_stop_dur      minutes the climate runs (default 10, max 60)
//   xvg cc_stop_windows  "<days>:<HHMM>-<HHMM>,..." local-time windows when the
//                        owner is normally on the road; days = bitmask
//                        Mon=1 .. Sun=64. Empty = any time.
//   xvg cc_stop_places   "<lat>,<lon>[,<radius m>];..." known places (home,
//                        work) where a stop is NOT short: no keep-warm there.
//   xvg cc_stop_mindrive the car must have been on at least this many minutes
//                        (default 3): moving the car on the drive is no trip.
//   xvg cc_stop_maxdrive keep-warm only after a stop within the first this many
//                        minutes of the trip (default 15, 0 = no limit) ...
//   xvg cc_stop_tempdiff ... or, after a longer trip, when the cabin is more than
//                        this many degrees from the set temperature (default 5).
//   xvg cc_stop_req      any new value = start a keep-warm now (app button / Siri).
//
// Automatic: SOVS_STOP_DELAY_S after the car is switched off, if the rule
// applies, climate is started with the cc_stop_dur duration (auto-stop and
// restart as for any run). It keeps trying for SOVS_STOP_WAIT_S while a
// command is running or the car has not settled.
// ---------------------------------------------------------------------------
static float DistanceM(float lat1, float lon1, float lat2, float lon2) {
    const float r   = 6371000.0F;
    const float d2r = 0.01745329252F;
    float dlat = (lat2 - lat1) * d2r;
    float x    = (lon2 - lon1) * d2r * cosf((lat1 + lat2) * 0.5F * d2r);
    return r * sqrtf(x * x + dlat * dlat);   // fine for short distances
}

// Seconds since the position was last received.
static int PositionAge() {
#ifdef VWEGOLF_NATIVE_TEST
    const std::string& name = StandardMetrics.ms_v_pos_latitude->name;
    if (!g_metrics.write_count(name)) return 86400;
    return (int)((g_tick_count - g_metrics.written_ms[name]) / 1000);
#else
    return (int)StandardMetrics.ms_v_pos_latitude->Age();
#endif
}

bool OvmsVehicleVWeGolfSovs::StopRuleApplies(time_t wall, float lat, float lon, bool gps,
                                             const char** why) {
    *why = "";
    std::string places = MyConfig.GetParamValue("xvg", "cc_stop_places", "");
    if (!places.empty()) {
        if (!gps || (lat == 0.0F && lon == 0.0F)) { *why = "position unknown"; return false; }
        size_t pos = 0;
        while (pos < places.size()) {
            size_t end = places.find(';', pos);
            if (end == std::string::npos) end = places.size();
            std::string p = places.substr(pos, end - pos);
            pos = end + 1;
            float plat = 0, plon = 0, prad = SOVS_STOP_RADIUS_DEF;
            if (sscanf(p.c_str(), "%f,%f,%f", &plat, &plon, &prad) < 2) continue;
            if (prad < 50.0F || prad > 5000.0F) prad = SOVS_STOP_RADIUS_DEF;
            if (DistanceM(lat, lon, plat, plon) <= prad) { *why = "at a known place"; return false; }
        }
    }
    std::string windows = MyConfig.GetParamValue("xvg", "cc_stop_windows", "");
    if (windows.empty()) return true;
    struct tm lt;
    if (wall < SOVS_CLOCK_MIN_EPOCH || localtime_r(&wall, &lt) == NULL) {
        *why = "clock not set";
        return false;
    }
    int wd     = (lt.tm_wday + 6) % 7;            // 0 = Mon .. 6 = Sun
    int nowmin = lt.tm_hour * 60 + lt.tm_min;
    size_t pos = 0;
    while (pos < windows.size()) {
        size_t end = windows.find(',', pos);
        if (end == std::string::npos) end = windows.size();
        std::string w = windows.substr(pos, end - pos);
        pos = end + 1;
        int days = 0, a = 0, b = 0;
        if (sscanf(w.c_str(), "%d:%d-%d", &days, &a, &b) != 3) continue;
        if (!(days & (1 << wd))) continue;
        int from = (a / 100) * 60 + a % 100;
        int to   = (b / 100) * 60 + b % 100;
        bool inside = (from <= to) ? (nowmin >= from && nowmin <= to)
                                   : (nowmin >= from || nowmin <= to);   // over midnight
        if (inside) return true;
    }
    *why = "outside the usual driving times";
    return false;
}

// Only within the first cc_stop_maxdrive minutes of a trip, or when the cabin is
// more than cc_stop_tempdiff degrees from the set temperature. The set
// temperature is 15.5..29.5 when the car has sent it; below 10 it is unknown
// and only the trip length counts.
bool OvmsVehicleVWeGolfSovs::StopTripApplies(int drove_s, float cabin, float setpoint,
                                             const char** why) {
    *why = "";
    int maxdrive = CfgInt("cc_stop_maxdrive", SOVS_STOP_MAXDRIVE_DEF, 0, 600);
    if (maxdrive == 0 || drove_s <= maxdrive * 60) return true;
    int diff = CfgInt("cc_stop_tempdiff", SOVS_STOP_TEMPDIFF_DEF, 1, 30);
    if (setpoint >= 10.0F && fabsf(cabin - setpoint) > (float)diff) return true;
    *why = "trip longer than cc_stop_maxdrive and the cabin is near the set temperature";
    return false;
}

void OvmsVehicleVWeGolfSovs::KeepWarmTick(int now, time_t wall) {
    bool on = StandardMetrics.ms_v_env_on->AsBool();

    if (on && !m_stop_prev_on) {
        m_stop_on_at = now;
        m_stop_armed = false;
    } else if (!on && m_stop_prev_on) {
        m_stop_off_at = now;
        int mindrive = CfgInt("cc_stop_mindrive", SOVS_STOP_MINDRIVE_DEF, 0, 600);
        int drove = (m_stop_on_at >= 0) ? now - m_stop_on_at : 0;
        m_stop_drove = drove;
        m_stop_armed = CfgBool("cc_stop_on", false) && drove >= mindrive * 60;
        // The official code drops v.p.gpslock a few seconds after the infotainment goes
        // off, which can be before the decision below. The position itself stays.
        m_stop_pos_ok = PositionAge() <= SOVS_STOP_POS_MAX_AGE_S;
    }
    m_stop_prev_on = on;

    // Request from the app: any new value of xvg cc_stop_req (it writes a timestamp).
    std::string req = MyConfig.GetParamValue("xvg", "cc_stop_req", "");
    if (req != m_stop_req_seen) {
        m_stop_req_seen = req;
        if (!req.empty()) {
            m_stop_manual    = true;
            m_stop_manual_at = now;
            ESP_LOGI(TAG, "Keep-warm requested by the app");
        }
    }

    bool busy = CmdBusy();

    if (m_stop_manual) {
        if (busy && now - m_stop_manual_at < 30) return;   // let a running command finish
        m_stop_manual = false;
        m_stop_armed  = false;
        ESP_LOGI(TAG, "Keep-warm (app): starting climate");
        // Asked for by a person: refusals are reported as for a manual start, the
        // run time is the keep-warm one.
        if (Driving())
            MyNotify.NotifyString("alert", "xvg.climate",
                                  "Ignored: only available while the car is parked and off");
        ClimateControl(true, KEEPWARM);
        return;
    }

    if (!m_stop_armed) return;
    if (on) { m_stop_armed = false; return; }
    int since = now - m_stop_off_at;
    if (since < SOVS_STOP_DELAY_S) return;
    if (since > SOVS_STOP_DELAY_S + SOVS_STOP_WAIT_S) {
        ESP_LOGI(TAG, "Keep-warm: gave up (a command was running or the car had not settled)");
        m_stop_armed = false;
        return;
    }
    if (StandardMetrics.ms_v_env_hvac->AsBool()) { m_stop_armed = false; return; }   // already on

    const char* why = "";
    if (!StopRuleApplies(wall, StandardMetrics.ms_v_pos_latitude->AsFloat(),
                         StandardMetrics.ms_v_pos_longitude->AsFloat(),
                         m_stop_pos_ok || StandardMetrics.ms_v_pos_gpslock->AsBool(), &why)) {
        ESP_LOGI(TAG, "Keep-warm: not started (%s)", why);
        m_stop_armed = false;
        return;
    }
    if (!StopTripApplies(m_stop_drove, StandardMetrics.ms_v_env_cabintemp->AsFloat(),
                         StandardMetrics.ms_v_env_cabinsetpoint->AsFloat(), &why)) {
        ESP_LOGI(TAG, "Keep-warm: not started (%s)", why);
        m_stop_armed = false;
        return;
    }
    if (busy || Driving() || IgnitionOn()) return;   // try again next second
    WakeVerdict wake = AutoWakeBlocked();
    if (wake == WAKE_TOO_SOON) return;
    if (wake == WAKE_DAY_LIMIT) {
        WakeLimitResult(OP_CLIMATE);
        m_stop_armed = false;
        return;
    }
    int   minsoc = CfgInt("cc_timer_minsoc", 0, 0, 100);
    float soc    = StandardMetrics.ms_v_bat_soc->AsFloat();
    if (minsoc > 0 && !PluggedIn() && soc > 0.0F && soc < (float)minsoc) {
        ESP_LOGI(TAG, "Keep-warm: not started (SOC %.0f%% below %d%%)", soc, minsoc);
        m_stop_armed = false;
        return;
    }
    m_stop_armed = false;
    int dur = CfgInt("cc_stop_dur", SOVS_STOP_DUR_DEF, 1, SOVS_CC_DUR_MAX_MIN);
    char msg[64];
    snprintf(msg, sizeof(msg), "Short stop: keeping the climate on for %d min", dur);
    ESP_LOGI(TAG, "Keep-warm: %s", msg);
    MyNotify.NotifyString("info", "xvg.climate", msg);
    ClimateControl(true, KEEPWARM);
}

// ---------------------------------------------------------------------------
// Cheap-charging plan.
//
// The app picks the cheapest hours before the departure from the day-ahead
// electricity prices and writes them as xvg chg_plan =
// "<start>-<end>,<start>-<end>,..." (epoch seconds, UTC). While a cable is in
// and the plan still has a slot in the future, the module charges only inside
// the slots: at a slot start it starts the charge, outside the slots it pauses
// it. Each change gets at most SOVS_PLAN_MAX_ATTEMPTS attempts. When the last
// slot has passed (or the plan is empty) nothing is done: the car charges as
// it normally would, so a stale plan can never leave the car uncharged.
// How full the battery gets is the car's own target (its charge profile).
//   xvg.c.plan = none | charge | pause
// ---------------------------------------------------------------------------
void OvmsVehicleVWeGolfSovs::PlanTick(int now, time_t wall) {
    bool plugged = PluggedIn();
    if (plugged != m_plan_prev_plugged) {
        m_plan_prev_plugged = plugged;
        m_plan_desired  = -1;
        m_plan_attempts = 0;
    }
    std::string plan = MyConfig.GetParamValue("xvg", "chg_plan", "");
    bool in_slot = false, future = false;
    if (wall >= SOVS_CLOCK_MIN_EPOCH) {
        size_t pos = 0;
        while (pos < plan.size()) {
            size_t end = plan.find(',', pos);
            if (end == std::string::npos) end = plan.size();
            std::string sl = plan.substr(pos, end - pos);
            pos = end + 1;
            long a = 0, b = 0;
            if (sscanf(sl.c_str(), "%ld-%ld", &a, &b) != 2 || b <= a) continue;
            if ((long)wall < b) future = true;
            if ((long)wall >= a && (long)wall < b) in_slot = true;
        }
    }
    if (!plugged || !future) {
        if (m_plan_desired != -1)
            ESP_LOGI(TAG, "Charge plan: inactive (%s)", plugged ? "plan over" : "unplugged");
        m_plan_desired = -1;
        m_plan_paused  = false;
        if (m_ms_c_plan->AsString() != "none") m_ms_c_plan->SetValue("none");
        return;
    }
    int desired = in_slot ? 1 : 0;
    if (desired != m_plan_desired) {
        ESP_LOGI(TAG, "Charge plan: %s", desired ? "cheap slot, charge" : "outside the cheap slots, pause");
        m_plan_desired    = desired;
        m_plan_attempts   = 0;
        m_plan_attempt_at = 0;
    }
    m_plan_paused = (desired == 0);
    const char* state = desired ? "charge" : "pause";
    if (m_ms_c_plan->AsString() != state) m_ms_c_plan->SetValue(state);

    bool  charging = StandardMetrics.ms_v_charge_inprogress->AsBool();
    float soc      = StandardMetrics.ms_v_bat_soc->AsFloat();
    bool want_start = desired == 1 && !charging && soc < 99.5F;
    bool want_stop  = desired == 0 && charging;
    if (!want_start && !want_stop) { m_plan_attempts = 0; return; }
    if (m_plan_attempts >= SOVS_PLAN_MAX_ATTEMPTS) return;   // gave up for this change
    if (m_plan_attempts > 0 && now - m_plan_attempt_at < SOVS_PLAN_RETRY_S) return;
    if (CmdBusy()) return;                                   // another command runs
    if (Driving()) return;
    // The official charge stop would end a running climate: wait for it.
    if (want_stop && StandardMetrics.ms_v_env_hvac->AsBool()) return;
    if (want_start && IgnitionOn()) return;                  // refused until it is off
    if (want_start) {
        // Wake budget (a pause is an OFF and is never held back).
        WakeVerdict wake = AutoWakeBlocked();
        if (wake == WAKE_TOO_SOON) return;
        if (wake == WAKE_DAY_LIMIT) {
            m_plan_attempts = SOVS_PLAN_MAX_ATTEMPTS;
            WakeLimitResult(OP_CHARGE);
            MyNotify.NotifyString("alert", "xvg.charge",
                                  "Cheap hours: charging not started (daily wake-up limit reached)");
            return;
        }
    }
    m_plan_attempts++;
    m_plan_attempt_at = now;
    if (want_start) {
        ESP_LOGI(TAG, "Charge plan: starting charge (attempt %d)", m_plan_attempts);
        if (m_plan_attempts == 1)
            MyNotify.NotifyString("info", "xvg.charge", "Cheap hours: charging starts");
        Charge(true, PLAN);
    } else {
        ESP_LOGI(TAG, "Charge plan: pausing charge (attempt %d)", m_plan_attempts);
        // "scheduledstop": the OVMS core then reports the stop as info, not as an alert.
        StandardMetrics.ms_v_charge_substate->SetValue("scheduledstop");
        if (m_plan_attempts == 1)
            MyNotify.NotifyString("info", "xvg.charge", "Waiting for cheaper hours: charging paused");
        Charge(false, PLAN);
    }
}
