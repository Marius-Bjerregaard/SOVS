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

class OvmsVehicleVWeGolfSovs : public OvmsVehicleVWeGolf {
 public:
    OvmsVehicleVWeGolfSovs();
    ~OvmsVehicleVWeGolfSovs();

    // Who asked for a command. Everything but MANUAL is "automatic".
    enum Origin : uint8_t { MANUAL = 0, AUTO_STOP, RESTART, TIMER, KEEPWARM, PLAN };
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

    // Test access.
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

    // --- command in flight ---
    struct Cmd {
        Op      op = OP_NONE;
        bool    on = false;       // climate / charge target
        int     amps = 0;         // climit target
        float   climit_before = 0;
        int     deadline = 0;     // monotonic s
        Origin  origin = MANUAL;
    } m_cmd;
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
    long     m_cc_end_epoch = 0;
    bool     m_hvac_last = false;
    int      m_settings_tick = 0;
};

#endif  // __VEHICLE_VWEGOLF_SOVS_H__
