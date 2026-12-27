/*
;    Project:       SOVS-firmware
;    Subproject:    SOVS layer on top of the official OVMS VW e-Golf module
;
;    Vehicle type VWEGS = the official OvmsVehicleVWeGolf (unmodified, from the
;    ovms/ submodule) plus the SOVS extras. Everything the official module does
;    (CAN decoding, BAP channel, wake, climate/charge start/stop, the car's
;    profiles and timers) is used as it is. This class only adds:
;
;      * command feedback for the app      xvg.v.cmd.ready / xvg.v.cmd.result
;      * refusals the official code lacks  (car driving, another command running)
;      * wake budget for automatic starts  config xvg wake_min_s / wake_max_day
;      * climate run time                  config xvg cc_dur_manual / cc_dur_timer:
;        auto-stop after N minutes, and automatic restart when the car ends its
;        own (about 10 min) run before that                 xvg.cc.end / xvg.cc.duration
;      * events xvg.climate.on / xvg.climate.off (push server trigger)
;      * frost protection: scheduled cabin readings, heating near freezing (sovs_frost.cpp)
*/

#ifndef __VEHICLE_VWEGOLF_SOVS_H__
#define __VEHICLE_VWEGOLF_SOVS_H__

#include <ctime>
#include <string>

#include "vehicle_vwegolf.h"
#ifndef VWEGOLF_NATIVE_TEST
#include "ovms_mutex.h"
#endif

// --- Command feedback -------------------------------------------------------
// A command counts as done when the official module's own metrics show the
// requested state (v.e.hvac, v.c.inprogress, v.c.climit). The official controller
// holds its wake for 20 s and then gives up; charging shows on 0x594 a few
// seconds after the car accepts it.
#define SOVS_CMD_TIMEOUT_S        45
// The official controller runs one command at a time and refuses the next one, with an
// alert, until it has released its wake: up to 3 s after the car confirmed, 20 s
// after the start when the car does not answer.
#define SOVS_CMD_SETTLE_S         3
#define SOVS_CMD_BASE_MAX_S       22
#define SOVS_AUTOSTOP_RETRY_S     10    // auto-stop refused: look again after this long

// --- Wake budget (automatic triggers) ---------------------------------------
// Every command wakes the comfort bus. Automatic starts (climate restart,
// keep-warm, charge plan) may only do that
//   * at least xvg wake_min_s seconds after the previous wake-up (default 30,
//     0 = off): a too-early trigger simply waits, and
//   * at most xvg wake_max_day times per rolling 24 h (default 48, 0 = off):
//     beyond that the start is skipped and reported as "refused:wakelimit".
// Manual commands and every OFF count as wake-ups but are never blocked. The log
// is kept in RAM (a module reboot resets the budget).
#define SOVS_WAKE_MIN_S_DEF       30
#define SOVS_WAKE_MAX_DAY_DEF     48
#define SOVS_WAKE_LOG_SIZE        96
#define SOVS_WAKE_REPORT_S        600   // "refused:wakelimit" at most this often per op

// --- Charge current ------------------------------------------------------------
// Only the values the car's own menu has are written: 5, 10, 13 and "Max" (32).
// (The official module takes 2..32 A since 2026-12.) Never anything above 32.
#define SOVS_CLIMIT_MAX_RAW       32

// --- Climate run -------------------------------------------------------------
#define SOVS_CC_DUR_MAX_MIN       60    // max auto-stop duration (min)
#define SOVS_CC_CARRUN_DEF        10    // the car's own remote-climate run time (min); xvg cc_carrun
#define SOVS_CC_RESTART_MAX       8     // max automatic restarts within one run
#define SOVS_CC_RESTART_MIN_LEFT  120   // no restart when less than this (s) is left
#define SOVS_CC_RESTART_PAUSE     60    // pause (s) between the car's stop and the restart
#define SOVS_CC_RESTART_RETRIES   2     // failed restart: try again this many times, 60 s apart
#define SOVS_STOP_DUR_DEF         10    // xvg cc_stop_dur default (min), keep-warm runs
// Wall clock before this (2024-01-01 00:00 UTC) = not set yet (no GPS/network time).
#define SOVS_CLOCK_MIN_EPOCH      1704067200L

// --- Reminders (minutes, 0 = off) ---------------------------------------------
#define SOVS_WARN_UNLOCK_DEF      10    // xvg warn_unlock_min: car off and unlocked
#define SOVS_WARN_PLUG_DEF        15    // xvg warn_plug_min: cable in, not charging
#define SOVS_WARN_PLUG_SOC_MAX    97.0F // no plug reminder at or above this SOC
#define SOVS_WARN_WINDOW_DEF      10    // xvg warn_window_min: car off, a window open

// --- Battery extras -------------------------------------------------------------
// 0x5CA has the energy LEFT in the pack (SOE) and, in bits 32-42, the energy a
// full pack holds. The latter is the only source of the SOH: never SOE / SOC,
// because that quotient follows the charge level (the two have different zero
// points), so the SOH fell while driving and rose while charging.
// The full energy also moves a little with the pack temperature (17.80 kWh at
// 10-14 degC, 18.4-18.5 kWh in earlier logs of this car), so the SOH is smoothed
// over weeks: a sample every SOVS_SOH_SAMPLE_S while the car sends it, weighted by
// the time since the one before (at most SOVS_SOH_GAP_S, so that one reading after
// a long pause does not decide). Kept in the config (xvg soh_wh, soh_time).
// SOH = smoothed full energy / xvg bat_nominal (kWh x10, default 212 = 21.2 kWh
// usable for a new 2016 car). Values outside SOVS_SOH_MIN..MAX % of it are not used
// (start-up fill pattern). xvg soh_days = time constant of the smoothing.
// xvg.b.capacity is the unsmoothed full energy, or SOE / SOC (above
// SOVS_CAP_MIN_SOC, smoothed) if the BMS does not send it.
#define SOVS_CAP_MIN_SOC          30.0F
#define SOVS_BAT_NOMINAL_DEF      212
#define SOVS_SOH_MIN              40.0F
#define SOVS_SOH_MAX              115.0F
#define SOVS_SOH_DAYS_DEF         21
#define SOVS_SOH_SAMPLE_S         (6 * 3600)
#define SOVS_SOH_GAP_S            (24 * 3600)
#define SOVS_CAP_SAVE_SECS        3600  // persist the estimate at most this often...
#define SOVS_CAP_SAVE_DELTA       0.1F  // ...and only when it moved this much (kWh)

// --- Charge power / current / plug ------------------------------------------------
// The pack current and voltage (BMS frame 0x191) are the official module's; on this
// car they come from FCAN (can2, MCP2515, listen-only; config xvg fcan, default yes).
// While charging v.c.power is the power into the pack and v.c.current the current
// at the wall, estimated from it (the car sends no AC values on these buses):
// P / (xvg ac_voltage x xvg ac_eff %); v.c.voltage is xvg ac_voltage.
// xvg.c.dc.current is the pack current.
#define SOVS_AC_VOLTAGE_DEF       230
#define SOVS_AC_EFF_DEF           92

// --- Keep-warm on short stops ---------------------------------------------------
#define SOVS_STOP_DELAY_S         20    // wait after switch-off (driver may restart)
#define SOVS_STOP_WAIT_S          90    // then keep trying this long (busy / car not settled)
#define SOVS_STOP_RADIUS_DEF      300   // m around a known place (xvg cc_stop_places)
#define SOVS_STOP_MINDRIVE_DEF    3     // xvg cc_stop_mindrive: car on at least this many min
#define SOVS_STOP_MAXDRIVE_DEF    15    // xvg cc_stop_maxdrive: longer trips only if the cabin is off
#define SOVS_STOP_TEMPDIFF_DEF    5     // xvg cc_stop_tempdiff: ... more than this many degrees from the set temp

// --- Frost protection (sovs_frost.cpp) ------------------------------------------
#define SOVS_FROST_TEMP_DEF       3     // xvg frost_temp: heat at or below (°C)
#define SOVS_FROST_DUR_DEF        10    // xvg frost_dur: climate run (min)
#define SOVS_FROST_MINSOC_DEF     20    // xvg frost_minsoc (%), cable in: no limit
#define SOVS_FROST_MIN12V_DEF     120   // xvg frost_min12v (V x10)
#define SOVS_FROST_MAX_DAY_DEF    12    // xvg frost_max_day: measurement wake-ups per 24 h
#define SOVS_FROST_LOG_SIZE       48
#define SOVS_FROST_MIN_S          (20 * 60)   // shortest time between measurements
#define SOVS_FROST_MAX_S          (4 * 3600)  // longest
#define SOVS_FROST_AFTER_HEAT_S   (30 * 60)   // look again this long after a run / a drive
#define SOVS_FROST_RATE_GAP_S     (15 * 60)   // readings at least this far apart for a cooling rate
#define SOVS_FROST_MIN_RATE       0.2F        // °C/h; slower = no usable trend
#define SOVS_FROST_WAIT_S         30          // wait this long for a reading after a wake-up
#define SOVS_FROST_BUS_IDLE_S     15          // no KCAN frame this long = bus asleep
#define SOVS_FROST_FRESH_S        120         // a reading this old still counts
#define SOVS_FROST_ALERT_S        (12 * 3600) // the same kind of alert at most this often

// --- Cheap-charging plan ---------------------------------------------------------
#define SOVS_PLAN_MAX_ATTEMPTS    3     // start/stop attempts per plan change
#define SOVS_PLAN_RETRY_S         60    // seconds between attempts

// The official module talks to the comfort bus as "can3" (second MCP2515 of the
// standard OVMS box). The T-Call board has the comfort bus on the ESP32's own
// CAN ("can1") and no can3 at all. This helper is constructed BEFORE the
// official vehicle class and makes the name "can3" resolve to can1, so the
// unmodified official code runs on this board. Config xvg kcan_bus (default 1)
// names the real bus; 3 = leave everything as official OVMS has it.
struct SovsKcanAlias {
    SovsKcanAlias();
    static void ObdOff();   // the official OBD diagnostics would take can1 over
};

class OvmsVehicleVWeGolfSovs : private SovsKcanAlias, public OvmsVehicleVWeGolf {
 public:
    OvmsVehicleVWeGolfSovs();
    ~OvmsVehicleVWeGolfSovs();

    // Who asked for a command. Everything but MANUAL is "automatic".
    enum Origin : uint8_t { MANUAL = 0, AUTO_STOP, RESTART, TIMER, KEEPWARM, PLAN, FROST };
    enum Op : uint8_t { OP_NONE = 0, OP_CLIMATE, OP_CHARGE, OP_CLIMIT, OP_WAKEUP };
    enum WakeVerdict : uint8_t { WAKE_OK = 0, WAKE_TOO_SOON, WAKE_DAY_LIMIT };

    // Manual entry points (app, shell, server).
    vehicle_command_t CommandWakeup() override;
    vehicle_command_t CommandClimateControl(bool enable) override;
    vehicle_command_t CommandStartCharge() override;
    vehicle_command_t CommandStopCharge() override;
    vehicle_command_t CommandSetChargeCurrent(uint16_t limit) override;

    // The same commands with their origin (the automatic features use these).
    vehicle_command_t ClimateControl(bool on, Origin origin);
    vehicle_command_t Charge(bool on, Origin origin);

    // True if the car is on / in gear / moving: no remote command then.
    bool Driving() const;
    // True if a charge cable is in the inlet.
    bool PluggedIn() const;

    // Wake budget.
    WakeVerdict AutoWakeBlocked();
    void WakeNote();
    void WakeLimitResult(Op op);

    // Publish xvg.v.cmd.result = "<seq>:<op>:<target>:<result>[:<reason>]"
    //   op     climate | charge | climit | wakeup
    //   target on | off | <amps>
    //   result busy (running) | ok | failed | refused
    //   reason driving | noplug | busy | climate | timeout | wakelimit | cancelled
    void SetCmdResult(const char* op, const char* target, const char* result,
                      const char* reason = "");

    // Extra decoding on top of the official one (which runs first, unchanged).
    void IncomingFrameCan3(CAN_frame_t* p_frame) override;
    void IncomingFrameCan2(CAN_frame_t* p_frame) override;
    void ConfigChanged(OvmsConfigParam* param) override;

    // Test access.
    float SoeForTest() const { return m_soe; }
    float CapEstForTest() const { return m_cap_est; }
    float SohForTest() const { return m_soh; }
    void  SohTickForTest(time_t wall) { SohTick(wall); }
    float ChargeKwhForTest() const { return m_chg_kwh; }
    void  LocalTimeForTest(time_t t) { PublishLocalTime(t); }
    void  PlanPausedForTest(bool p) { m_plan_paused = p; }
    void  AutoTickForTest(int now, time_t wall) { KeepWarmTick(now, wall); PlanTick(now, wall); }
    void  FrostTickForTest(int now, time_t wall) { FrostTick(now, wall); }
    bool  StopRuleForTest(time_t wall, float lat, float lon, bool gps) {
        const char* why; return StopRuleApplies(wall, lat, lon, gps, &why);
    }
    float m_frost_12v_test = 0.0F;   // the module's 12V reading in host tests
    float FrostRateForTest() const { return m_frost_rate; }
    int   FrostNextInForTest() const { return m_frost_next_at - Now(); }
    std::string FrostStateForTest() const { return m_frost_state; }
    // Tests drive the automatic features with their own clock.
    bool  m_auto_tick_off = false;
    bool CmdPending() const { return m_cmd.op != OP_NONE; }
    bool RunActive() const { return m_run.active; }
    int  RunAutostopAt() const { return m_run.autostop_at; }
    int  RunRestarts() const { return m_run.restarts; }
    int  WakeCount() const { return m_wake_log_n; }
    void TickForTest() { Ticker1(0); }

 protected:
    void Ticker1(uint32_t ticker) override;

 private:
    // Commands arrive on other tasks than the 1 s tick: one lock for all layer state.
    OvmsRecMutex m_mutex;

    static int Now();                         // monotonic seconds
    static int CfgInt(const char* key, int def, int lo, int hi);
    static bool CfgBool(const char* key, bool def);

    // --- command in flight ---
    struct Cmd {
        Op      op = OP_NONE;
        bool    on = false;       // climate / charge target
        int     amps = 0;         // climit target
        float   climit_before = 0;
        int     started_at = 0;   // monotonic s
        int     deadline = 0;     // monotonic s
        int     send_at = 0;      // OFF waiting for the start before it to finish; 0 = sent
        int     send_latest = 0;  // by then the official controller is free for certain
        Origin  origin = MANUAL;
    } m_cmd;
    int  m_cmd_settle_until = 0;  // the official controller may still be finishing
    bool CmdBusy() const { return m_cmd.op != OP_NONE || Now() < m_cmd_settle_until; }
    bool CmdBegin(Op op, bool on, int amps, Origin origin);
    void CmdTick(int now);
    void CmdDone(bool ok, const char* reason);
    void CmdResult(const char* result, const char* reason = "");
    void UpdateReady();

    // --- climate run (from a confirmed ON until it ends) ---
    struct Run {
        bool   active = false;
        Origin origin = MANUAL;
        int    started_at = 0;        // first confirmed ON of the run
        int    activated_at = 0;      // latest confirmed ON (start or restart)
        int    dur_min = 0;           // auto-stop duration, 0 = the car's own run time
        int    autostop_at = 0;       // monotonic s, 0 = none
        int    autostop_retry_at = 0;
        int    restarts = 0;
        int    restart_due_at = 0;    // 0 = none scheduled
        bool   restart_inflight = false;
        int    restart_fails = 0;
        bool   off_requested = false; // an OFF is on its way: the stop is ours, not the car's
    } m_run;
    void RunConfirmedOn(int now, Origin origin);
    void RunEnd(const char* why);
    void RunTick(int now);
    void PublishEnd(int now, time_t wall);
    void PublishSettings();

    // --- extras (sovs_extras.cpp) ---
    void ExtrasInit();
    void ExtrasTick(int now);
    void CheckReminders(int now);
    void PublishLocalTime(time_t wall);
    void LockFromDoors(const CAN_frame_t* p_frame);
    void SohTick(time_t wall);
    void PublishSoh();
    void ChargeFrame(const CAN_frame_t* p_frame);
    void ChargeFromPack();
    OvmsMetricInt*   m_ms_c_plug = nullptr;        // xvg.c.plug: 0x594 plug status, raw 0..3
    OvmsMetricFloat* m_ms_c_dc_current = nullptr;  // xvg.c.dc.current: pack current while charging (A)
    bool    m_lock_mode_sent = false; // 0x583 d[7] carries a locking mode (not on this car)
    uint8_t m_lock_seen = 0;          // bit 0: 0x583, bit 1: 0x3D0, bit 2: 0x3D1 received
    OvmsMetricBool* m_ms_door_lock[4] = {};       // the official xvg.v.d.lock.fl|fr|rl|rr
    OvmsMetricInt*  m_ms_window[4] = {};          // the official xvg.v.d.window.fl|fr|rl|rr
    float m_soe = 0.0F;               // energy left (kWh), from 0x5CA
    float m_cap_est = 0.0F;           // smoothed full-capacity estimate (kWh)
    float m_cap_saved = 0.0F;
    bool  m_cap_bms = false;          // m_cap_est is the BMS's own value (0x5CA)
    float m_full = 0.0F;              // last plausible full energy from 0x5CA (kWh)
    volatile bool m_full_new = false; // ...received since the last tick
    float m_soh_kwh = 0.0F;           // full energy smoothed over weeks, 0 = none yet
    time_t m_soh_time = 0;            // wall clock of its last sample
    float m_temp_avg = 0.0F;          // average pack temperature from 0x59E (degC)
    bool  m_temp_seen = false;
    float m_soh = 0.0F;               // last v.b.soh (%), 0 = none yet
    int   m_cap_saved_at = -SOVS_CAP_SAVE_SECS;
    bool  m_chg_active = false;       // v.c.kwh: energy added in this charge
    float m_chg_soe_start = 0.0F;
    float m_chg_kwh = 0.0F;
    int   m_warn_unlock_since = 0;
    bool  m_warn_unlock_sent = false;
    int   m_warn_plug_since = 0;
    bool  m_warn_plug_sent = false;
    int   m_warn_window_since = 0;
    bool  m_warn_window_sent = false;
    bool  m_plan_paused = false;      // the charge plan is holding the charge back
    int   m_clock_last_min = -1;
    OvmsMetricFloat*  m_ms_b_energy = nullptr;    // xvg.b.energy (kWh left)
    OvmsMetricFloat*  m_ms_b_capacity = nullptr;  // xvg.b.capacity (kWh, estimated full)
    OvmsMetricFloat*  m_ms_b_cap_kwh = nullptr;   // xvg.b.cap.kwh (kWh, 0x5CA full energy as received)
    OvmsMetricFloat*  m_ms_b_cap_avg = nullptr;   // xvg.b.cap.avg (kWh, smoothed over weeks: the SOH)
    OvmsMetricFloat*  m_ms_b_temp_avg = nullptr;  // xvg.b.temp.avg (degC, average of the pack)
    OvmsMetricFloat*  m_ms_b_12v = nullptr;       // xvg.b.12v (V, the car's own reading)
    OvmsMetricString* m_ms_localtime = nullptr;   // xvg.m.localtime

    // --- automatic features (sovs_auto.cpp) ---
    void AutoInit();
    void PublishAutoSettings();
    bool StopRuleApplies(time_t wall, float lat, float lon, bool gps, const char** why);
    bool StopTripApplies(int drove_s, float cabin, float setpoint, const char** why);
    void KeepWarmTick(int now, time_t wall);
    void PlanTick(int now, time_t wall);
    bool        m_stop_prev_on = false;
    int         m_stop_on_at = -1;
    int         m_stop_off_at = 0;
    int         m_stop_drove = 0;     // seconds the car was on before the stop
    bool        m_stop_armed = false;
    bool        m_stop_manual = false;
    int         m_stop_manual_at = 0;
    std::string m_stop_req_seen;
    bool        m_plan_prev_plugged = false;
    int         m_plan_desired = -1;      // -1 no plan, 0 pause, 1 charge
    int         m_plan_attempts = 0;
    int         m_plan_attempt_at = 0;
    OvmsMetricString* m_ms_cc_stop = nullptr;   // xvg.cc.stop "<on>|<dur>|<windows>|<places>"
    OvmsMetricString* m_ms_c_plan = nullptr;    // xvg.c.plan none | charge | pause

    // --- frost protection (sovs_frost.cpp) ---
    void FrostInit();
    void FrostFrame(const CAN_frame_t* p_frame);
    void FrostTick(int now, time_t wall);
    void FrostSample(int now, time_t wall);
    void FrostDecide(int now, time_t wall);
    void FrostHeat(int now, time_t wall);
    void FrostSchedule(int now, time_t wall, int in_s);
    void FrostAlert(int now, const char* msg);
    int  FrostInterval(float margin, float rate, float outside) const;
    int  FrostWakesInDay(int now) const;
    void FrostLogWake(int now);
    float Frost12V() const;
    void PublishFrost();
    bool  m_frost_active = false;
    float m_frost_thr = SOVS_FROST_TEMP_DEF;
    std::string m_frost_state = "off";
    volatile int      m_frost_kcan_rx_at = -1000;   // last KCAN frame (monotonic s)
    volatile unsigned m_frost_cabin_rx = 0;         // cabin temperature frames received
    unsigned m_frost_cabin_seen = 0;
    bool  m_frost_have_sample = false;
    float m_frost_sample = 0.0F;      // latest cabin reading
    int   m_frost_sample_last = 0;
    long  m_frost_sample_epoch = 0;
    int   m_frost_anchor_at = -1;     // older quiet reading for the cooling rate
    float m_frost_anchor = 0.0F;
    float m_frost_rate = 0.0F;        // °C/h cooling, 0 = unknown
    volatile float m_frost_outside = 0.0F;     // outside sensor (0x5E1), latest
    volatile bool  m_frost_have_outside = false;
    int   m_frost_next_at = 0;
    long  m_frost_next_epoch = 0;
    int   m_frost_wake_until = 0;     // waiting for a reading until (0 = not waiting)
    int   m_frost_fails = 0;
    bool  m_frost_heat_notified = false;
    int   m_frost_alert_at = -SOVS_FROST_ALERT_S;
    int   m_frost_log[SOVS_FROST_LOG_SIZE] = {};
    int   m_frost_log_n = 0;
    int   m_frost_log_head = 0;
    OvmsMetricString* m_ms_frost = nullptr;     // xvg.frost

    // --- wake budget ---
    int m_wake_log[SOVS_WAKE_LOG_SIZE] = {};
    int m_wake_log_n = 0;
    int m_wake_log_head = 0;
    int m_wake_reported_at[2] = {-SOVS_WAKE_REPORT_S, -SOVS_WAKE_REPORT_S};  // [climate, charge]

    // --- metrics ---
    OvmsMetricBool*   m_ms_cmd_ready = nullptr;    // xvg.v.cmd.ready
    OvmsMetricString* m_ms_cmd_result = nullptr;   // xvg.v.cmd.result
    OvmsMetricString* m_ms_cc_end = nullptr;       // xvg.cc.end (UTC epoch s, "0" = none)
    OvmsMetricString* m_ms_cc_duration = nullptr;  // xvg.cc.duration "<timer>|<manual>" (min)
    unsigned m_cmd_seq = 0;
    int      m_climit_req = 0;         // amps asked for by the last charge-current command
    long     m_cc_end_epoch = 0;
    bool     m_hvac_last = false;
    int      m_settings_tick = 0;
};

#endif  // __VEHICLE_VWEGOLF_SOVS_H__
