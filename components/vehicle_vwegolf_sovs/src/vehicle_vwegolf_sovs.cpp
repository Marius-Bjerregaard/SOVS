/*
;    Project:       SOVS-firmware
;    Subproject:    SOVS layer on top of the official OVMS VW e-Golf module
;
;    See vehicle_vwegolf_sovs.h. This file: registration, command entry points,
;    command feedback (xvg.v.cmd.*), wake budget and the 1 s tick.
;    The climate run (auto-stop / restart) is in sovs_climate.cpp.
*/

#include "vehicle_vwegolf_sovs.h"

#include <cstdio>
#include <cstdlib>

#ifndef VWEGOLF_NATIVE_TEST
#include "esp_system.h"
#include "ovms_events.h"
#include "ovms_notify.h"
#endif

#undef TAG
#define TAG "v-vwegolf-sovs"

// ---------------------------------------------------------------------------
// Construction / registration
// ---------------------------------------------------------------------------
OvmsVehicleVWeGolfSovs::OvmsVehicleVWeGolfSovs() {
    ESP_LOGI(TAG, "Start SOVS layer on VW e-Golf");
    m_ms_cmd_ready   = MyMetrics.InitBool("xvg.v.cmd.ready", SM_STALE_NONE, true);
    m_ms_cmd_result  = MyMetrics.InitString("xvg.v.cmd.result", SM_STALE_NONE, "");
    m_ms_cc_end      = MyMetrics.InitString("xvg.cc.end", SM_STALE_NONE, "0");
    m_ms_cc_duration = MyMetrics.InitString("xvg.cc.duration", SM_STALE_NONE, "0|0");
    // <seq> starts at a random per-boot offset: the app drops a result whose <seq>
    // equals the last one it handled, so a count restarting at 1 after a module
    // reboot could hide the first result.
#ifndef VWEGOLF_NATIVE_TEST
    m_cmd_seq = esp_random() % 50000u;
#endif
    m_hvac_last = StandardMetrics.ms_v_env_hvac->AsBool();
    ExtrasInit();
    AutoInit();
    FrostInit();
    PublishSettings();
}

OvmsVehicleVWeGolfSovs::~OvmsVehicleVWeGolfSovs() {
    ESP_LOGI(TAG, "Stop SOVS layer");
}

class OvmsVehicleVWeGolfSovsInit {
 public:
    OvmsVehicleVWeGolfSovsInit();
} MyOvmsVehicleVWeGolfSovsInit __attribute__((init_priority(9000)));

OvmsVehicleVWeGolfSovsInit::OvmsVehicleVWeGolfSovsInit() {
    ESP_LOGI(TAG, "Registering Vehicle: VW e-Golf + SOVS (9000)");
    MyVehicleFactory.RegisterVehicle<OvmsVehicleVWeGolfSovs>("VWEGS", "VW e-Golf (SOVS)");
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
// (upstream's host-test mock names the int accessor differently)
static inline int MetricInt(OvmsMetricInt* m) {
#ifdef VWEGOLF_NATIVE_TEST
    return m->AsValue();
#else
    return m->AsInt();
#endif
}

int OvmsVehicleVWeGolfSovs::Now() {
    return MetricInt(StandardMetrics.ms_m_monotonic);
}

int OvmsVehicleVWeGolfSovs::CfgInt(const char* key, int def, int lo, int hi) {
    int v = MyConfig.GetParamValueInt("xvg", key, def);
    return (v < lo || v > hi) ? def : v;
}

// (yes/no the way OVMS config stores it; upstream's host-test mock has no bool parser)
bool OvmsVehicleVWeGolfSovs::CfgBool(const char* key, bool def) {
    std::string v = MyConfig.GetParamValue("xvg", key, "");
    if (v.empty()) return def;
    return v == "yes" || v == "1" || v == "true" || v == "on";
}

// Remote climate/charge is only for a parked, switched-off car. The official
// controller only refuses starts, and only for the ignition (IgnitionOn()).
bool OvmsVehicleVWeGolfSovs::Driving() const {
    if (StandardMetrics.ms_v_env_on->AsBool()) return true;             // ready to drive
    if (StandardMetrics.ms_v_pos_speed->AsFloat() > 0.5F) return true;  // moving
    if (MetricInt(StandardMetrics.ms_v_env_gear) != 0) return true;     // R / D / B
    return false;
}

// The official module sets v.d.chargeport from the car's own "connector present".
bool OvmsVehicleVWeGolfSovs::PluggedIn() const {
    return StandardMetrics.ms_v_door_chargeport->AsBool();
}

// ---------------------------------------------------------------------------
// Wake budget
// ---------------------------------------------------------------------------
void OvmsVehicleVWeGolfSovs::WakeNote() {
    m_wake_log[m_wake_log_head] = Now();
    m_wake_log_head = (m_wake_log_head + 1) % SOVS_WAKE_LOG_SIZE;
    if (m_wake_log_n < SOVS_WAKE_LOG_SIZE) m_wake_log_n++;
}

OvmsVehicleVWeGolfSovs::WakeVerdict OvmsVehicleVWeGolfSovs::AutoWakeBlocked() {
    // A command is already holding the bus awake: starting from it is no new wake-up.
    if (m_cmd.op != OP_NONE) return WAKE_OK;
    int min_s   = CfgInt("wake_min_s", SOVS_WAKE_MIN_S_DEF, 0, 3600);
    int max_day = CfgInt("wake_max_day", SOVS_WAKE_MAX_DAY_DEF, 0, SOVS_WAKE_LOG_SIZE);
    int now = Now();
    int in_day = 0, newest = -1;
    for (int i = 0; i < m_wake_log_n; i++) {
        int age = now - m_wake_log[i];
        if (age < 0) continue;
        if (age < 86400) in_day++;
        if (newest < 0 || age < newest) newest = age;
    }
    if (max_day > 0 && in_day >= max_day) return WAKE_DAY_LIMIT;
    if (min_s > 0 && newest >= 0 && newest < min_s) return WAKE_TOO_SOON;
    return WAKE_OK;
}

void OvmsVehicleVWeGolfSovs::WakeLimitResult(Op op) {
    int now = Now();
    int i = (op == OP_CHARGE) ? 1 : 0;
    if (now - m_wake_reported_at[i] >= 0 && now - m_wake_reported_at[i] < SOVS_WAKE_REPORT_S) return;
    m_wake_reported_at[i] = now;
    ESP_LOGW(TAG, "Automatic %s start skipped: wake-up budget for 24 h used up (xvg wake_max_day)",
             i ? "charge" : "climate");
    SetCmdResult(i ? "charge" : "climate", "on", "refused", "wakelimit");
}

// ---------------------------------------------------------------------------
// Command feedback
// ---------------------------------------------------------------------------
void OvmsVehicleVWeGolfSovs::SetCmdResult(const char* op, const char* target,
                                          const char* result, const char* reason) {
    char buf[80];
    m_cmd_seq++;
    if (reason && *reason)
        snprintf(buf, sizeof(buf), "%u:%s:%s:%s:%s", m_cmd_seq, op, target, result, reason);
    else
        snprintf(buf, sizeof(buf), "%u:%s:%s:%s", m_cmd_seq, op, target, result);
    m_ms_cmd_result->SetValue(buf);
    ESP_LOGI(TAG, "cmd result: %s", buf);
}

// Result for the command in flight (op / target from m_cmd).
void OvmsVehicleVWeGolfSovs::CmdResult(const char* result, const char* reason) {
    char amps[8];
    switch (m_cmd.op) {
        case OP_CLIMATE: SetCmdResult("climate", m_cmd.on ? "on" : "off", result, reason); break;
        case OP_CHARGE:  SetCmdResult("charge", m_cmd.on ? "on" : "off", result, reason); break;
        case OP_CLIMIT:
            // "Max" is reported as the current that was asked for (16, not 32).
            snprintf(amps, sizeof(amps), "%d",
                     (m_cmd.amps == SOVS_CLIMIT_MAX_RAW && m_climit_req > 13 &&
                      m_climit_req < SOVS_CLIMIT_MAX_RAW) ? m_climit_req : m_cmd.amps);
            SetCmdResult("climit", amps, result, reason);
            break;
        case OP_WAKEUP:  SetCmdResult("wakeup", "on", result, reason); break;
        default: break;
    }
}

// 1 = ready for a new remote command, 0 = a command is running or the car is
// being driven (commands are refused then). The app greys out its buttons on 0.
void OvmsVehicleVWeGolfSovs::UpdateReady() {
    m_ms_cmd_ready->SetValue(!CmdBusy() && !Driving());
}

bool OvmsVehicleVWeGolfSovs::CmdBegin(Op op, bool on, int amps, Origin origin) {
    m_cmd.op       = op;
    m_cmd.on       = on;
    m_cmd.amps     = amps;
    m_cmd.origin   = origin;
    m_cmd.started_at = Now();
    m_cmd.deadline = m_cmd.started_at + SOVS_CMD_TIMEOUT_S;
    m_cmd.send_at  = 0;
    m_cmd.climit_before = StandardMetrics.ms_v_charge_climit->AsFloat();
    CmdResult("busy");
    UpdateReady();
    return true;
}

void OvmsVehicleVWeGolfSovs::CmdDone(bool ok, const char* reason) {
    Op     op     = m_cmd.op;
    bool   on     = m_cmd.on;
    Origin origin = m_cmd.origin;
    CmdResult(ok ? "ok" : "failed", reason);
    m_cmd.op = OP_NONE;
    int now = Now();
    if (ok) m_cmd_settle_until = now + SOVS_CMD_SETTLE_S;
    if (op == OP_CLIMATE) {
        if (ok && on) {
            RunConfirmedOn(now, origin);
        } else if (ok && !on) {
            RunEnd("OFF confirmed");
        } else if (!ok && on && m_run.active && m_run.restart_inflight) {
            // A restart that did not take: the car may need a pause before it
            // accepts a new start. Try again in a minute while enough is left.
            m_run.restart_inflight = false;
            if (m_run.restart_fails < SOVS_CC_RESTART_RETRIES &&
                m_run.restarts < SOVS_CC_RESTART_MAX &&
                m_run.autostop_at - now > SOVS_CC_RESTART_MIN_LEFT + 60) {
                m_run.restart_fails++;
                m_run.restart_due_at = now + 60;
                ESP_LOGW(TAG, "Climate restart failed, trying again in 60 s (retry %d)",
                         m_run.restart_fails);
            } else {
                ESP_LOGW(TAG, "Climate restart failed: run ended before the chosen duration");
                MyNotify.NotifyString("alert", "xvg.climate",
                                      "Climate stopped before the chosen time (restart failed)");
                RunEnd("restart failed");
            }
        } else if (!ok && !on) {
            m_run.off_requested = false;   // the OFF did not take: the run goes on
        }
    }
    UpdateReady();
}

// Watch the official module's metrics for the outcome of the command in flight.
void OvmsVehicleVWeGolfSovs::CmdTick(int now) {
    if (m_cmd.op == OP_NONE) return;
    if (m_cmd.send_at) {
        // An OFF that replaced a start: the official controller takes it once the start
        // is done, a few seconds after the climate came on.
        if (StandardMetrics.ms_v_env_hvac->AsBool() && m_cmd.send_at > now + SOVS_CMD_SETTLE_S)
            m_cmd.send_at = now + SOVS_CMD_SETTLE_S;
        if (now < m_cmd.send_at) return;
        bool sent = (OvmsVehicleVWeGolf::CommandClimateControl(false) == Success);
        if (!sent && now < m_cmd.send_latest) {   // still not finished with the start
            m_cmd.send_at = m_cmd.send_latest;
            return;
        }
        m_cmd.send_at  = 0;
        m_cmd.deadline = now + SOVS_CMD_TIMEOUT_S;
        if (!sent) CmdDone(false, "");
        return;
    }
    bool done = false;
    switch (m_cmd.op) {
        case OP_CLIMATE:
            done = (StandardMetrics.ms_v_env_hvac->AsBool() == m_cmd.on);
            break;
        case OP_CHARGE:
            done = (StandardMetrics.ms_v_charge_inprogress->AsBool() == m_cmd.on);
            break;
        case OP_CLIMIT: {
            // The official controller snaps the value to a step the car accepts and
            // publishes what the car echoed in v.c.climit.
            float cl = StandardMetrics.ms_v_charge_climit->AsFloat();
            done = ((int)(cl + 0.5F) == m_cmd.amps) || (cl != m_cmd.climit_before);
            if (done) m_cmd.amps = (int)(cl + 0.5F);
            break;
        }
        default:
            done = true;
            break;
    }
    if (done)
        CmdDone(true, "");
    else if (now >= m_cmd.deadline)
        CmdDone(false, "timeout");
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------
OvmsVehicle::vehicle_command_t OvmsVehicleVWeGolfSovs::CommandClimateControl(bool enable) {
    return ClimateControl(enable, MANUAL);
}

// The official code did not take the command. With the ignition on it refuses every
// start; the app knows that as "driving".
void OvmsVehicleVWeGolfSovs::StartFailed(const char* op, bool on) {
    if (on && IgnitionOn())
        SetCmdResult(op, "on", "refused", "driving");
    else
        SetCmdResult(op, on ? "on" : "off", "failed");
}

OvmsVehicle::vehicle_command_t OvmsVehicleVWeGolfSovs::ClimateControl(bool on, Origin origin) {
    OvmsRecMutexLock lock(&m_mutex);
    const char* target = on ? "on" : "off";
    if (Driving()) {
        ESP_LOGW(TAG, "Climate %s refused: car is on / moving", target);
        if (origin == MANUAL)
            MyNotify.NotifyString("alert", "xvg.climate",
                                  "Ignored: only available while the car is parked and off");
        SetCmdResult("climate", target, "refused", "driving");
        return Fail;
    }
    int send_at = 0;
    if (CmdBusy()) {
        // An OFF may replace a climate ON that is still starting; anything else waits.
        bool cancel_start = (!on && m_cmd.op == OP_CLIMATE && m_cmd.on);
        if (!cancel_start) {
            SetCmdResult("climate", target, "refused", "busy");
            return Fail;
        }
        CmdResult("failed", "cancelled");
        m_cmd.op = OP_NONE;
        // The official controller refuses the OFF until its start is finished.
        send_at = m_cmd.started_at + SOVS_CMD_BASE_MAX_S;
        if (send_at <= Now()) send_at = 0;
    }
    if (!on && m_run.active) {
        // The run ends here whatever happens next: no restart, no auto-stop.
        m_run.off_requested    = true;
        m_run.restart_due_at   = 0;
        m_run.restart_inflight = false;
    }
    if (!send_at && OvmsVehicleVWeGolf::CommandClimateControl(on) != Success) {
        StartFailed("climate", on);
        if (!on) m_run.off_requested = false;
        return Fail;
    }
    WakeNote();   // not before: a refused command wakes nothing
    CmdBegin(OP_CLIMATE, on, 0, origin);
    m_cmd.send_at = m_cmd.send_latest = send_at;   // sent by CmdTick when set
    return Success;
}

OvmsVehicle::vehicle_command_t OvmsVehicleVWeGolfSovs::CommandStartCharge() {
    return Charge(true, MANUAL);
}

OvmsVehicle::vehicle_command_t OvmsVehicleVWeGolfSovs::CommandStopCharge() {
    return Charge(false, MANUAL);
}

OvmsVehicle::vehicle_command_t OvmsVehicleVWeGolfSovs::Charge(bool on, Origin origin) {
    OvmsRecMutexLock lock(&m_mutex);
    const char* target = on ? "on" : "off";
    const char* refuse = nullptr;
    if (Driving())                 refuse = "driving";
    else if (!PluggedIn())         refuse = "noplug";
    else if (CmdBusy())            refuse = "busy";
    // The official charge stop re-arms the profile for charge only, which would
    // end a running climate. It refuses that itself; say why.
    else if (!on && StandardMetrics.ms_v_env_hvac->AsBool()) refuse = "climate";
    if (refuse) {
        ESP_LOGW(TAG, "Charge %s refused: %s", target, refuse);
        SetCmdResult("charge", target, "refused", refuse);
        return Fail;
    }
    vehicle_command_t res = on ? OvmsVehicleVWeGolf::CommandStartCharge()
                               : OvmsVehicleVWeGolf::CommandStopCharge();
    if (res != Success) {
        StartFailed("charge", on);
        return Fail;
    }
    WakeNote();
    CmdBegin(OP_CHARGE, on, 0, origin);
    return Success;
}

OvmsVehicle::vehicle_command_t OvmsVehicleVWeGolfSovs::CommandSetChargeCurrent(uint16_t limit) {
    OvmsRecMutexLock lock(&m_mutex);
    char amps[8];
    snprintf(amps, sizeof(amps), "%u", (unsigned)limit);
    const char* refuse = nullptr;
    if (Driving())                 refuse = "driving";
    else if (CmdBusy())            refuse = "busy";
    if (refuse) {
        SetCmdResult("climit", amps, "refused", refuse);
        return Fail;
    }
    // The car's own menu has 5, 10, 13 and "Max" (sent as 32); with "Max" it charges
    // with what its on-board charger can do, 16 A on this car. A request above 13 A
    // therefore means "Max", anything lower the nearest step. The official code
    // would write any value from 2 to 32 as it is.
    uint16_t send = (limit > 13) ? SOVS_CLIMIT_MAX_RAW
                  : (limit > 11) ? 13
                  : (limit > 7)  ? 10 : 5;
    if (OvmsVehicleVWeGolf::CommandSetChargeCurrent(send) != Success) {
        SetCmdResult("climit", amps, "failed", "");
        return Fail;
    }
    WakeNote();
    m_climit_req = (int)limit;
    CmdBegin(OP_CLIMIT, true, (int)send, MANUAL);
    return Success;
}

OvmsVehicle::vehicle_command_t OvmsVehicleVWeGolfSovs::CommandWakeup() {
    {
        OvmsRecMutexLock lock(&m_mutex);
        if (CmdBusy()) {
            SetCmdResult("wakeup", "on", "refused", "busy");
            return Fail;
        }
        WakeNote();
        SetCmdResult("wakeup", "on", "busy");
    }
    // The official wakeup blocks until the car answers (or a few seconds pass):
    // not under the lock, the 1 s tick must keep running.
    vehicle_command_t res = OvmsVehicleVWeGolf::CommandWakeup();
    OvmsRecMutexLock lock(&m_mutex);
    SetCmdResult("wakeup", "on", res == Success ? "ok" : "failed");
    return res;
}

// ---------------------------------------------------------------------------
// 1 s tick
// ---------------------------------------------------------------------------
void OvmsVehicleVWeGolfSovs::Ticker1(uint32_t ticker) {
    OvmsVehicleVWeGolf::Ticker1(ticker);

    OvmsRecMutexLock lock(&m_mutex);

    int now = Now();
    CmdTick(now);
    RunTick(now);
    ExtrasTick(now);
    if (!m_auto_tick_off) {
        time_t wall = time(NULL);
        KeepWarmTick(now, wall);
        PlanTick(now, wall);
        FrostTick(now, wall);
    }

    // An event the instant climate starts or stops, from any source (app, the
    // car's own timer, the dashboard). The V3 server forwards events, and the
    // push server uses xvg/climate/on|off to notify without waiting for a poll.
    bool hvac = StandardMetrics.ms_v_env_hvac->AsBool();
    if (hvac != m_hvac_last) {
        m_hvac_last = hvac;
        MyEvents.SignalEvent(hvac ? "xvg.climate.on" : "xvg.climate.off", NULL);
    }

    PublishEnd(now, time(NULL));
    if (++m_settings_tick >= 10) {   // config edits show up within 10 s
        m_settings_tick = 0;
        PublishSettings();
    }
    UpdateReady();
}
