// Keep-warm on short stops and the cheap-charging plan (sovs_auto.cpp).
#include "test_util.hpp"

// 2025-12-10 (Wednesday) 12:00 UTC.
static const time_t WED_NOON = 1765368000;

// A drive of the given length, then switched off.
static void drive(Car& c, int seconds) {
    c.ignition(true);
    c.tick(seconds);
    c.ignition(false);
}

// One second with the GPS frames of the infotainment: a 3D fix at 55.7 N 12.5 E.
static void gps_tick(Car& c, uint32_t utc) {
    CAN_frame_t f{};
    f.origin = c.v->m_can3;
    f.FIR.B.DLC = 8;
    f.MsgID = 0x485;
    f.data.u64 = (uint64_t)utc << 32;
    c.v->IncomingFrameCan3(&f);
    f.MsgID = 0x486;
    f.data.u64 = 55700000ULL | (12500000ULL << 27) | (9ULL << 57) | (3ULL << 62);
    c.v->IncomingFrameCan3(&f);
    c.tick();
}

void test_auto() {
    printf("\n== keep-warm: automatic ==\n");
    {
        Car c;
        c.cfg("cc_stop_on", "yes");
        drive(c, 5 * 60);
        c.tick(SOVS_STOP_DELAY_S - 2);
        CHECK(!c.v->CmdPending(), "waits after switch-off");
        c.tick(4);
        CHECK(c.v->CmdPending() && c.result() == "climate:on:busy", "short stop: climate started");
        CHECK(MyNotify.last_type == "info" && MyNotify.last_subtype == "xvg.climate", "info notification");
        c.hvac(true);
        c.tick();
        CHECK(c.v->RunActive() && c.v->RunAutostopAt() > 0, "runs with the keep-warm duration");
    }
    {
        Car c;
        drive(c, 5 * 60);
        c.tick(60);
        CHECK(!c.v->CmdPending(), "cc_stop_on off: nothing");
    }
    {
        Car c;
        c.cfg("cc_stop_on", "yes");
        drive(c, 60);
        c.tick(60);
        CHECK(!c.v->CmdPending(), "drive shorter than cc_stop_mindrive: nothing");
    }
    {
        Car c;
        c.cfg("cc_stop_on", "yes");
        StandardMetrics.ms_v_env_cabinsetpoint->SetValue(21.0F);
        StandardMetrics.ms_v_env_cabintemp->SetValue(19.0F);
        drive(c, 20 * 60);
        c.tick(60);
        CHECK(!c.v->CmdPending(), "trip over 15 min, cabin within 5 degrees: nothing");
        StandardMetrics.ms_v_env_cabintemp->SetValue(14.0F);
        drive(c, 20 * 60);
        c.tick(30);
        CHECK(c.v->CmdPending(), "trip over 15 min, cabin 7 degrees below: started");
    }
    {
        Car c;
        c.cfg("cc_stop_on", "yes");
        StandardMetrics.ms_v_env_cabinsetpoint->SetValue(21.0F);
        StandardMetrics.ms_v_env_cabintemp->SetValue(28.0F);
        drive(c, 20 * 60);
        c.tick(30);
        CHECK(c.v->CmdPending(), "trip over 15 min, cabin 7 degrees above: started");
    }
    {
        Car c;
        c.cfg("cc_stop_on", "yes");
        StandardMetrics.ms_v_env_cabinsetpoint->SetValue(21.0F);
        StandardMetrics.ms_v_env_cabintemp->SetValue(21.0F);
        drive(c, 14 * 60);
        c.tick(30);
        CHECK(c.v->CmdPending(), "trip within 15 min, cabin at set temp: started");
    }
    {
        Car c;
        c.cfg("cc_stop_on", "yes");
        c.cfg("cc_stop_maxdrive", "0");
        StandardMetrics.ms_v_env_cabinsetpoint->SetValue(21.0F);
        StandardMetrics.ms_v_env_cabintemp->SetValue(21.0F);
        drive(c, 40 * 60);
        c.tick(30);
        CHECK(c.v->CmdPending(), "cc_stop_maxdrive 0: no trip limit");
        StandardMetrics.ms_v_env_cabinsetpoint->SetValue(0.0F);
        StandardMetrics.ms_v_env_cabintemp->SetValue(0.0F);
    }
    {
        Car c;
        c.cfg("cc_stop_on", "yes");
        c.cfg("cc_stop_places", "55.6000,12.5000,300");
        StandardMetrics.ms_v_pos_gpslock->SetValue(true);
        StandardMetrics.ms_v_pos_latitude->SetValue(55.6005F);
        StandardMetrics.ms_v_pos_longitude->SetValue(12.5005F);
        drive(c, 5 * 60);
        c.tick(60);
        CHECK(!c.v->CmdPending(), "at a known place: nothing");
        StandardMetrics.ms_v_pos_latitude->SetValue(55.7000F);
        drive(c, 5 * 60);
        c.tick(30);
        CHECK(c.v->CmdPending(), "away from known places: started");
    }
    {
        Car c;
        c.cfg("cc_stop_on", "yes");
        c.cfg("cc_stop_places", "55.6000,12.5000,300");
        c.ignition(true);
        for (int i = 0; i < 5 * 60; i++) gps_tick(c, (uint32_t)WED_NOON + i);
        CHECK(StandardMetrics.ms_v_pos_gpslock->AsBool(), "GPS lock while driving");
        c.ignition(false);
        c.tick(SOVS_STOP_DELAY_S - 2);   // the infotainment is off: no more GPS frames
        CHECK(!StandardMetrics.ms_v_pos_gpslock->AsBool(), "GPS lock gone before the decision");
        c.tick(4);
        CHECK(c.v->CmdPending(), "position from just before the stop still counts: started");
    }
    {
        Car c;
        c.cfg("cc_stop_on", "yes");
        c.cfg("cc_stop_places", "55.6000,12.5000,300");
        gps_tick(c, (uint32_t)WED_NOON);
        drive(c, SOVS_STOP_POS_MAX_AGE_S + 60);
        c.tick(60);
        CHECK(!c.v->CmdPending(), "position too old at the stop: nothing");
    }
    {
        Car c;
        c.cfg("cc_stop_on", "yes");
        drive(c, 5 * 60);
        c.terminal15(true);
        c.tick(40);
        CHECK(!c.v->CmdPending() && MyNotify.last_subtype != "xvg.climate", "ignition still on: waits");
        c.terminal15(false);
        c.tick(2);
        CHECK(c.v->CmdPending(), "ignition off: started");
    }
    {
        Car c;
        c.cfg("cc_stop_on", "yes");
        c.cfg("cc_timer_minsoc", "30");
        StandardMetrics.ms_v_bat_soc->SetValue(20.0F);
        drive(c, 5 * 60);
        c.tick(60);
        CHECK(!c.v->CmdPending(), "SOC below the minimum without cable: nothing");
    }

    printf("\n== keep-warm: rule ==\n");
    {
        Car c;
        struct tm lt;
        localtime_r(&WED_NOON, &lt);
        int wd = (lt.tm_wday + 6) % 7;
        char in[40], out[40], otherday[40];
        int hhmm = lt.tm_hour * 100 + lt.tm_min;
        snprintf(in, sizeof(in), "%d:%04d-%04d", 1 << wd, (hhmm + 2400 - 100) % 2400, (hhmm + 100) % 2400);
        snprintf(out, sizeof(out), "%d:%04d-%04d", 1 << wd, (hhmm + 200) % 2400, (hhmm + 300) % 2400);
        snprintf(otherday, sizeof(otherday), "%d:0000-2359", 1 << ((wd + 1) % 7));
        CHECK(c.v->StopRuleForTest(WED_NOON, 0, 0, false), "no windows, no places: applies");
        c.cfg("cc_stop_windows", in);
        CHECK(c.v->StopRuleForTest(WED_NOON, 0, 0, false), "inside a window: applies");
        c.cfg("cc_stop_windows", out);
        CHECK(!c.v->StopRuleForTest(WED_NOON, 0, 0, false), "outside the windows: not");
        c.cfg("cc_stop_windows", otherday);
        CHECK(!c.v->StopRuleForTest(WED_NOON, 0, 0, false), "another weekday: not");
        c.cfg("cc_stop_windows", in);
        CHECK(!c.v->StopRuleForTest(1000, 0, 0, false), "clock not set: not");
        c.cfg("cc_stop_windows", "");
        c.cfg("cc_stop_places", "55.6,12.5");
        CHECK(!c.v->StopRuleForTest(WED_NOON, 0, 0, false), "places set but no GPS: not");
    }

    printf("\n== keep-warm: app request ==\n");
    {
        Car c;
        c.tick(5);
        CHECK(!c.v->CmdPending(), "no request: nothing");
        c.cfg("cc_stop_req", "1765368000");
        c.tick(2);
        CHECK(c.v->CmdPending() && c.result() == "climate:on:busy", "new cc_stop_req value: climate started");
        c.hvac(true);
        c.tick();
        c.v->CommandClimateControl(false);
        c.hvac(false);
        c.tick(3);
        CHECK(!c.v->CmdPending(), "same request value is not repeated");
    }
    {
        Car c;
        c.cfg("cc_stop_req", "42");
        OvmsVehicleVWeGolfSovs v2;
        v2.TickForTest();
        CHECK(!v2.CmdPending(), "request left from before a reboot is ignored");
    }
    {
        Car c;
        c.ignition(true);
        c.tick(2);
        c.cfg("cc_stop_req", "7");
        c.tick(2);
        CHECK(c.result() == "climate:on:refused:driving", "request while driving: refused");
    }

    printf("\n== charge plan ==\n");
    {
        Car c;
        c.v->m_auto_tick_off = true;
        StandardMetrics.ms_v_env_locked->SetValue(true);
        StandardMetrics.ms_v_bat_soc->SetValue(50.0F);
        char plan[64];
        snprintf(plan, sizeof(plan), "%ld-%ld", (long)WED_NOON + 3600, (long)WED_NOON + 7200);
        c.cfg("chg_plan", plan);
        c.v->AutoTickForTest(c.now, WED_NOON);
        CHECK(g_metrics.strings["xvg.c.plan"] == "none", "no cable: plan inactive");

        c.plug(true);
        c.charging(true);
        c.v->AutoTickForTest(c.now, WED_NOON);
        CHECK(g_metrics.strings["xvg.c.plan"] == "pause", "before the slot: pause");
        CHECK(c.result() == "charge:off:busy", "charging paused outside the cheap slot");
        c.charging(false);
        c.tick(2);
        CHECK(!c.v->CmdPending(), "pause confirmed");
        c.tick(20 * 60);
        CHECK(MyNotify.last_value.find("Plugged in") == std::string::npos, "no plug reminder while the plan holds the charge back");

        c.v->AutoTickForTest(c.now, WED_NOON + 3700);
        CHECK(g_metrics.strings["xvg.c.plan"] == "charge", "in the slot: charge");
        CHECK(c.result() == "charge:on:busy", "charge started in the cheap slot");
        c.charging(true);
        c.tick(2);
        c.v->AutoTickForTest(c.now, WED_NOON + 3800);
        CHECK(!c.v->CmdPending(), "charging in the slot: nothing more to do");

        c.v->AutoTickForTest(c.now, WED_NOON + 7300);
        CHECK(g_metrics.strings["xvg.c.plan"] == "none", "plan over: inactive, charge left alone");
        CHECK(!c.v->CmdPending(), "no command after the plan");
    }
    {
        Car c;
        c.v->m_auto_tick_off = true;
        auto substate = [] { return StandardMetrics.ms_v_charge_substate->AsString(); };
        StandardMetrics.ms_v_env_locked->SetValue(true);
        StandardMetrics.ms_v_bat_soc->SetValue(50.0F);
        char plan[64];
        snprintf(plan, sizeof(plan), "%ld-%ld", (long)WED_NOON + 3600, (long)WED_NOON + 7200);
        c.cfg("chg_plan", plan);
        c.plug(true);
        c.charging(true);
        c.v->AutoTickForTest(c.now, WED_NOON);
        c.tick(2);
        CHECK(substate() == "scheduledstop", "plan pause: the stop is a planned one");
        c.charging(false);
        c.tick(60);
        CHECK(substate() == "scheduledstop", "and stays so while paused");
        c.v->AutoTickForTest(c.now, WED_NOON + 3700);
        c.charging(true);
        c.tick(2);
        CHECK(substate().empty(), "charging again: a later stop is an alert");
    }
    {
        Car c;
        c.v->m_auto_tick_off = true;
        StandardMetrics.ms_v_bat_soc->SetValue(50.0F);
        char plan[64];
        snprintf(plan, sizeof(plan), "%ld-%ld", (long)WED_NOON, (long)WED_NOON + 3600);
        c.cfg("chg_plan", plan);
        c.plug(true);
        size_t tries = 0;
        for (int i = 0; i < 6; i++) {
            c.v->AutoTickForTest(c.now, WED_NOON + 10);
            if (c.v->CmdPending()) tries++;
            c.tick(SOVS_CMD_TIMEOUT_S + SOVS_PLAN_RETRY_S);   // never confirmed
        }
        CHECK(tries == SOVS_PLAN_MAX_ATTEMPTS, "start that never takes: limited attempts");
    }
    {
        Car c;
        c.v->m_auto_tick_off = true;
        StandardMetrics.ms_v_bat_soc->SetValue(50.0F);
        char plan[64];
        snprintf(plan, sizeof(plan), "%ld-%ld", (long)WED_NOON, (long)WED_NOON + 3600);
        c.cfg("chg_plan", plan);
        c.plug(true);
        c.terminal15(true);
        for (int i = 0; i < SOVS_PLAN_MAX_ATTEMPTS + 2; i++) {
            c.v->AutoTickForTest(c.now, WED_NOON + 10);
            c.tick(SOVS_PLAN_RETRY_S);
        }
        CHECK(!c.v->CmdPending() && MyNotify.last_subtype != "xvg.charge", "ignition on: the plan waits, no alert");
        c.terminal15(false);
        c.v->AutoTickForTest(c.now, WED_NOON + 400);
        CHECK(c.v->CmdPending() && c.result() == "charge:on:busy", "ignition off: charge started");
    }
    {
        Car c;
        c.v->m_auto_tick_off = true;
        char plan[64];
        snprintf(plan, sizeof(plan), "%ld-%ld", (long)WED_NOON + 3600, (long)WED_NOON + 7200);
        c.cfg("chg_plan", plan);
        c.plug(true);
        c.charging(true);
        c.hvac(true);
        c.v->AutoTickForTest(c.now, WED_NOON);
        CHECK(!c.v->CmdPending(), "climate running: the pause waits");
        c.v->AutoTickForTest(c.now, 1000);
        CHECK(g_metrics.strings["xvg.c.plan"] == "none", "clock not set: plan inactive");
    }
}
