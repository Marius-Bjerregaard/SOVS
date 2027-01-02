// Shared helpers for the SOVS layer host tests.
#pragma once

#include "../src/vehicle_vwegolf_sovs.h"

#include <cstdio>
#include <string>

extern int tests_run;
extern int tests_passed;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); } \
} while(0)

struct Car {
    OvmsVehicleVWeGolfSovs* v;
    int now = 1000;
    bool bus = true;   // false: the comfort bus is asleep (no frames)

    Car() {
        g_metrics    = MetricStore{};
        g_tick_count = 0;
        g_delay_hook = nullptr;
        MyNotify     = OvmsNotify{};
        MyConfig.store.clear();
        MyEvents = OvmsEvents{};
        g_events.clear();
        for (const char* e : {"xvg.climate.on", "xvg.climate.off"})
            MyEvents.RegisterEvent("test", e, [](std::string ev, void*) { g_events.push_back(ev); });
        StandardMetrics.ms_m_monotonic->SetValue(now);
        v = new OvmsVehicleVWeGolfSovs();
    }
    ~Car() { delete v; }

    // One second. A KCAN frame the module does not decode keeps the bus "alive",
    // so the official code leaves v.e.hvac to the test.
    void tick(int n = 1) {
        for (int i = 0; i < n; i++) {
            now++;
            g_tick_count += 1000;
            StandardMetrics.ms_m_monotonic->SetValue(now);
            if (bus) {
                CAN_frame_t f{};
                f.MsgID = 0x7FE;
                f.origin = v->m_can3;
                f.FIR.B.DLC = 8;
                v->IncomingFrameCan3(&f);
            }
            v->TickForTest();
        }
    }
    void hvac(bool on)     { StandardMetrics.ms_v_env_hvac->SetValue(on); }
    void charging(bool on) { StandardMetrics.ms_v_charge_inprogress->SetValue(on); }
    void plug(bool in)     { StandardMetrics.ms_v_door_chargeport->SetValue(in); }
    void ignition(bool on) { StandardMetrics.ms_v_env_on->SetValue(on); }
    void terminal15(bool on) { StandardMetrics.ms_v_env_awake->SetValue(on); }   // ignition, not ready yet
    void cfg(const char* key, const char* val) { MyConfig.SetParamValue("xvg", key, val); }

    // xvg.v.cmd.result without the leading "<seq>:".
    std::string result() const {
        std::string r = g_metrics.strings["xvg.v.cmd.result"];
        size_t p = r.find(':');
        return p == std::string::npos ? r : r.substr(p + 1);
    }
    bool ready() const { return g_metrics.numbers["xvg.v.cmd.ready"] != 0.0; }
    std::string cc_end() const { return g_metrics.strings["xvg.cc.end"]; }
    // Number of NM wake frames (spare node 0x7D) the official code has sent.
    size_t nm_frames() const {
        size_t n = 0;
        for (auto& r : v->m_can3->tx_log) if (r.extended && r.id == 0x1B00007D) n++;
        return n;
    }

    // No battery control unit answers here, so the official controller holds each command
    // until its own limit. Wait for that before the next command.
    void settle() { tick(SOVS_CMD_BASE_MAX_S); }

    // Start a climate and let the car confirm it.
    void climate_on_confirmed() {
        v->CommandClimateControl(true);
        tick();
        hvac(true);
        tick();
    }
};
