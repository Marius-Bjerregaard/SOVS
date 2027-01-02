// Frost protection (sovs_frost.cpp).
#include "test_util.hpp"

// A cabin temperature frame (0x66E InnenTemp, d[4] = raw x 0.5 - 50 °C).
static void cabin_frame(Car& c, float t) {
    CAN_frame_t f{};
    f.MsgID = 0x66E;
    f.origin = c.v->m_can3;
    f.FIR.B.DLC = 8;
    f.data.u8[4] = (uint8_t)((t + 50.0F) * 2.0F);
    c.v->IncomingFrameCan3(&f);
}

// An outside temperature frame (0x5E1, d[0] = raw x 0.5 - 50 °C).
static void outside_frame(Car& c, float t) {
    CAN_frame_t f{};
    f.MsgID = 0x5E1;
    f.origin = c.v->m_can3;
    f.FIR.B.DLC = 8;
    f.data.u8[0] = (uint8_t)((t + 50.0F) * 2.0F);
    c.v->IncomingFrameCan3(&f);
}

// Frost on, bus asleep; the first own wake-up has happened.
static void frost_on(Car& c) {
    c.bus = false;
    c.tick(SOVS_FROST_BUS_IDLE_S + 1);
    c.cfg("frost_on", "yes");
}

void test_frost() {
    printf("\n== frost protection ==\n");
    {
        Car c;
        c.bus = false;
        c.tick(60);
        CHECK(c.nm_frames() == 0, "off by default: no wake-up");
        CHECK(g_metrics.strings["xvg.frost"].rfind("off|", 0) == 0, "xvg.frost says off");
    }
    {
        Car c;
        frost_on(c);
        size_t nm0 = c.nm_frames();
        c.tick();
        CHECK(c.nm_frames() > nm0, "switched on: wakes the car for a reading");
        CHECK(c.v->FrostStateForTest() == "measure", "state measure");
        cabin_frame(c, 10.0F);
        c.tick();
        CHECK(c.v->FrostStateForTest() == "watch", "reading taken: watch");
        int next = c.v->FrostNextInForTest();
        CHECK(next > 85 * 60 && next <= 90 * 60, "7 degrees margin, no trend: next in 90 min");
        CHECK(!c.v->CmdPending(), "no heating at 10 C");
    }
    {
        Car c;
        frost_on(c);
        c.tick();
        cabin_frame(c, 20.0F);
        outside_frame(c, 15.0F);
        c.tick();
        CHECK(c.v->FrostNextInForTest() > 3 * 3600 + 3500, "mild outside, warm cabin: 4 h");
    }
    {
        Car c;
        frost_on(c);
        c.tick();
        cabin_frame(c, 2.0F);
        c.tick();
        CHECK(!c.v->CmdPending(), "2 C: waits for the wake budget's gap first");
        c.tick(SOVS_WAKE_MIN_S_DEF);
        CHECK(c.v->CmdPending() && c.result() == "climate:on:busy", "2 C: climate started");
        CHECK(MyNotify.last_type == "info" && MyNotify.last_subtype == "xvg.climate", "info notification");
        c.bus = true;                  // the car is awake while the climate runs
        c.hvac(true);
        c.tick();
        CHECK(c.v->RunActive() && c.v->RunAutostopAt() - c.now == SOVS_FROST_DUR_DEF * 60,
              "runs for frost_dur");
        CHECK(c.v->FrostStateForTest() == "heat", "state heat");
        int next = c.v->FrostNextInForTest();
        CHECK(next > SOVS_FROST_DUR_DEF * 60 + 29 * 60, "next reading after the run plus 30 min");
    }
    {
        Car c;
        frost_on(c);
        c.cfg("wake_min_s", "0");
        c.bus = true;
        c.terminal15(true);
        c.tick(2);
        cabin_frame(c, 2.0F);
        c.tick(60);
        CHECK(!c.v->CmdPending() && MyNotify.last_subtype != "xvg.climate", "2 C, ignition on: waits, no alert");
        c.terminal15(false);
        c.tick(11 * 60);
        cabin_frame(c, 2.0F);
        c.tick(2);
        CHECK(c.v->CmdPending(), "2 C, ignition off: climate started");
    }
    {
        Car c;
        frost_on(c);
        c.cfg("wake_min_s", "0");
        c.tick();
        cabin_frame(c, 12.0F);
        c.tick();
        c.tick(c.v->FrostNextInForTest());
        CHECK(c.v->FrostStateForTest() == "measure", "second reading: woke again");
        cabin_frame(c, 8.0F);
        c.tick();
        float rate = c.v->FrostRateForTest();
        CHECK(rate > 2.5F && rate < 2.8F, "cooling rate from two readings (4 C in 90 min)");
        int next = c.v->FrostNextInForTest();
        // 5 C margin at ~2.67 C/h = 112 min; half = 56 min.
        CHECK(next > 50 * 60 && next < 60 * 60, "next reading at half the time left");
    }
    {
        Car c;
        frost_on(c);
        c.cfg("wake_min_s", "0");
        StandardMetrics.ms_v_bat_soc->SetValue(10.0F);
        c.tick();
        cabin_frame(c, 1.0F);
        c.tick(2);
        CHECK(!c.v->CmdPending(), "SOC 10 % unplugged: no heating");
        CHECK(c.v->FrostStateForTest() == "lowsoc", "state lowsoc");
        CHECK(MyNotify.last_type == "alert", "alert sent");
    }
    {
        Car c;
        frost_on(c);
        c.cfg("wake_min_s", "0");
        StandardMetrics.ms_v_bat_soc->SetValue(10.0F);
        c.plug(true);
        c.tick();
        cabin_frame(c, 1.0F);
        c.tick(2);
        CHECK(c.v->CmdPending(), "SOC 10 % with the cable in: heats");
    }
    {
        Car c;
        c.v->m_frost_12v_test = 11.6F;
        frost_on(c);
        c.tick();
        CHECK(c.v->CmdPending() && c.result() == "climate:on:busy",
              "12V at 11.6 V: starts the climate instead of a bare wake-up");
        CHECK(c.v->FrostStateForTest() == "heat", "state heat");
        CHECK(MyNotify.last_type == "info", "info notification");
    }
    {
        Car c;
        c.v->m_frost_12v_test = 11.6F;
        StandardMetrics.ms_v_bat_soc->SetValue(10.0F);
        frost_on(c);
        size_t nm0 = c.nm_frames();
        c.tick(5);
        CHECK(c.nm_frames() == nm0 && !c.v->CmdPending(), "12V and SOC low: nothing");
        CHECK(c.v->FrostStateForTest() == "low12v", "state low12v");
    }
    {
        Car c;
        frost_on(c);
        c.tick();
        c.tick(SOVS_FROST_WAIT_S + 1);
        CHECK(c.v->FrostStateForTest() == "watch", "no reading after the wake-up: gives up");
        int next = c.v->FrostNextInForTest();
        CHECK(next > SOVS_FROST_MIN_S - 5 && next <= SOVS_FROST_MIN_S, "tries again in 20 min");
    }
    {
        Car c;
        frost_on(c);
        c.cfg("frost_max_day", "2");
        c.cfg("wake_min_s", "0");
        for (int i = 0; i < 2; i++) {
            c.tick();
            cabin_frame(c, 15.0F);
            c.tick();
            c.tick(c.v->FrostNextInForTest());
        }
        CHECK(c.v->FrostStateForTest() == "limit", "frost_max_day reached: no third wake-up");
    }
    {
        Car c;
        c.cfg("frost_on", "yes");      // bus awake (the car is awake by itself)
        size_t nm0 = c.nm_frames();
        c.tick(3);
        cabin_frame(c, 9.0F);
        c.tick();
        CHECK(c.nm_frames() == nm0, "car already awake: reading without a wake-up");
        CHECK(c.v->FrostStateForTest() == "watch", "reading taken");
    }
    {
        Car c;
        frost_on(c);
        c.cfg("wake_min_s", "0");
        c.bus = true;
        c.ignition(true);
        c.tick();
        cabin_frame(c, 1.0F);
        c.tick(5);
        CHECK(!c.v->CmdPending(), "driving: never heats");
    }
}
