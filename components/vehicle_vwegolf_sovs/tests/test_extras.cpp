// Extra metrics and reminders (sovs_extras.cpp).
#include "test_util.hpp"

#include <cmath>

static void frame(Car& c, uint32_t id, std::initializer_list<uint8_t> bytes) {
    CAN_frame_t f{};
    f.MsgID = id;
    f.origin = c.v->m_can3;
    f.FIR.B.DLC = 8;
    int i = 0;
    for (uint8_t b : bytes) f.data.u8[i++] = b;
    c.v->IncomingFrameCan3(&f);
}

// 0x5CA with the given energy content (kWh, 50 Wh steps).
static void soe(Car& c, float kwh) {
    uint16_t raw = (uint16_t)lroundf(kwh * 20.0F);
    frame(c, 0x5CA, {0, (uint8_t)((raw & 0x0F) << 4), (uint8_t)((raw >> 4) & 0x7F), 0, 0, 0, 0, 0});
}

// 0x5CA with energy left and full energy (kWh, 50 Wh steps).
static void soe_full(Car& c, float kwh, float full) {
    uint16_t raw = (uint16_t)lroundf(kwh * 20.0F), max = (uint16_t)lroundf(full * 20.0F);
    frame(c, 0x5CA, {0, (uint8_t)((raw & 0x0F) << 4), (uint8_t)((raw >> 4) & 0x7F), 0,
                     (uint8_t)(max & 0xFF), (uint8_t)((max >> 8) & 0x07), 0, 0});
}

static float num(const char* name) { return (float)g_metrics.numbers[name]; }

void test_extras() {
    printf("\n== extras: energy, capacity, 12 V ==\n");
    {
        Car c;
        StandardMetrics.ms_v_bat_soc->SetValue(50.0F);
        soe(c, 10.0F);
        CHECK(fabsf(num("xvg.b.energy") - 10.0F) < 0.01F, "0x5CA gives xvg.b.energy (kWh left)");
        CHECK(fabsf(num("xvg.b.capacity") - 20.0F) < 0.11F, "capacity estimate = energy / SOC");
        CHECK(fabsf(num("ms_v_bat_capacity") - 10.0F) < 0.01F, "official decoding still runs first");

        frame(c, 0x5CA, {0, 0xF0, 0x7F, 0, 0, 0, 0, 0});
        CHECK(fabsf(num("xvg.b.energy") - 10.0F) < 0.01F, "start-up sentinel ignored");

        StandardMetrics.ms_v_bat_soc->SetValue(10.0F);
        float before = c.v->CapEstForTest();
        soe(c, 3.0F);
        CHECK(c.v->CapEstForTest() == before, "no capacity estimate at low SOC");

        frame(c, 0x3B1, {0, 0, 0, 0, 0x84, 0, 0, 0});
        CHECK(fabsf(num("xvg.b.12v") - 13.2F) < 0.01F, "0x3B1 gives xvg.b.12v");
    }
    {
        Car c;
        c.cfg("cap_est", "19500");
        OvmsVehicleVWeGolfSovs v2;
        CHECK(fabsf(v2.CapEstForTest() - 19.5F) < 0.01F, "saved capacity estimate loaded at start");
    }
    {
        Car c;
        StandardMetrics.ms_v_bat_soc->SetValue(60.0F);
        soe(c, 12.0F);
        c.tick(SOVS_CAP_SAVE_SECS + 2);
        CHECK(MyConfig.GetParamValueInt("xvg", "cap_est", 0) == 20000, "capacity estimate saved to config");
    }

    printf("\n== extras: state of health ==\n");
    {
        const time_t t0 = 1798383600;   // 2026-12-27
        const int day = 86400;
        Car c;
        StandardMetrics.ms_v_bat_soc->SetValue(90.0F);
        soe(c, 15.5F);
        c.v->SohTickForTest(t0);
        CHECK(c.v->SohForTest() == 0.0F, "no SOH from energy / SOC");
        frame(c, 0x5CA, {0, 0xF0, 0x7F, 0xFF, 0xFE, 0x07, 0, 0});
        c.v->SohTickForTest(t0);
        CHECK(c.v->SohForTest() == 0.0F, "start-up pattern (102.3 kWh) ignored");

        // As logged on this car, 68 % and 11.5 degC average.
        StandardMetrics.ms_v_bat_soc->SetValue(68.0F);
        frame(c, 0x59E, {0, 0, 0x64, 0, 0, 0, 0x67, 0});
        soe_full(c, 11.75F, 17.8F);
        c.v->SohTickForTest(1000);
        CHECK(c.v->SohForTest() == 0.0F, "no sample before the clock is set");
        soe_full(c, 11.75F, 17.8F);
        c.v->SohTickForTest(t0);
        CHECK(c.v->SohForTest() == 84.0F, "first sample: 17.8 of 21.2 kWh = 84 %");
        CHECK(fabsf(num("xvg.b.capacity") - 17.8F) < 0.01F, "xvg.b.capacity is the full energy");
        CHECK(fabsf(num("xvg.b.temp.avg") - 11.5F) < 0.01F, "0x59E d[6] = average temperature");
        CHECK(MyNotify.last_type == "data" &&
              MyNotify.last_value == "XVG-LOG-SOH,1,63072000,17.80,11.5,68.0,17.800,84",
              "logged with temperature and SOC");

        StandardMetrics.ms_v_bat_soc->SetValue(30.0F);
        soe_full(c, 4.9F, 17.8F);
        c.v->SohTickForTest(t0 + day);
        CHECK(c.v->SohForTest() == 84.0F, "driven down to 30 %: SOH unchanged");

        int logged = MyNotify.count;
        soe_full(c, 4.9F, 18.5F);
        c.v->SohTickForTest(t0 + day + 3600);
        CHECK(MyNotify.count == logged && fabsf(num("xvg.b.cap.avg") - 17.8F) < 0.001F,
              "no new sample within 6 hours");
        c.v->SohTickForTest(t0 + 2 * day);
        CHECK(MyNotify.count == logged, "no sample without a new frame");

        soe_full(c, 4.9F, 18.5F);
        c.v->SohTickForTest(t0 + 60 * day);
        CHECK(c.v->SohForTest() == 84.0F && fabsf(num("xvg.b.cap.avg") - 17.83F) < 0.011F,
              "one warm reading after a long pause hardly moves it");
        for (int d = 61; d <= 81; d++) {
            soe_full(c, 4.9F, 18.5F);
            c.v->SohTickForTest(t0 + d * day);
        }
        CHECK(fabsf(num("xvg.b.cap.avg") - 18.25F) < 0.02F, "after 3 weeks about 63 % of the way");

        OvmsVehicleVWeGolfSovs v2;
        CHECK(v2.SohForTest() == c.v->SohForTest(), "SOH kept over a restart");
    }
    {
        Car c;
        CAN_frame_t f{};
        f.origin = c.v->m_can2;
        f.FIR.B.DLC = 8;
        f.MsgID = 0x5CA;   // 11.75 of 17.8 kWh
        const uint8_t e[8] = {0, 0xB0, 0x0E, 0, 0x64, 0x01, 0, 0};
        for (int i = 0; i < 8; i++) f.data.u8[i] = e[i];
        c.v->IncomingFrameCan2(&f);
        c.v->SohTickForTest(1798383600);
        CHECK(c.v->SohForTest() == 84.0F, "SOH from FCAN too (comfort bus asleep while charging)");
    }

    printf("\n== extras: cable from the plug status in 0x594 ==\n");
    {
        // d[5]/d[6] as this car sends them (24 kWh, 2026-12-27); decoded by the official code.
        Car c;
        auto cp = [] { return StandardMetrics.ms_v_door_chargeport->AsBool(); };
        frame(c, 0x594, {0, 0, 0, 0, 0, 0x00, 0x10, 0});
        CHECK(!cp() && num("xvg.c.plug") == 1, "no plug");
        frame(c, 0x594, {0, 0, 0, 0, 0, 0x0C, 0x10, 0});
        CHECK(!cp(), "charge type 3 (climate on) is not a cable");
        frame(c, 0x594, {0, 0, 0, 0, 0, 0x30, 0x30, 0});
        CHECK(cp() && num("xvg.c.plug") == 3, "plug locked: cable in");
        frame(c, 0x594, {0, 0, 0, 0x20, 0, 0x34, 0x30, 0});
        CHECK(cp(), "charging");
        frame(c, 0x594, {0, 0, 0, 0, 0, 0x30, 0x20, 0});
        CHECK(cp(), "charge stopped, plug unlocked: cable still in");
        frame(c, 0x594, {0, 0, 0, 0, 0, 0x00, 0x00, 0});
        CHECK(cp(), "status 0 (wake-up): stands");
        frame(c, 0x594, {0, 0, 0, 0, 0, 0x10, 0x10, 0});
        CHECK(!cp(), "unplugged");
    }

    printf("\n== extras: energy charged ==\n");
    {
        Car c;
        StandardMetrics.ms_v_bat_soc->SetValue(40.0F);
        soe(c, 8.0F);
        c.plug(true);
        c.charging(true);
        c.tick();
        soe(c, 9.5F);
        c.tick();
        CHECK(fabsf(c.v->ChargeKwhForTest() - 1.5F) < 0.01F, "kWh charged follows the energy content");
        c.charging(false);
        c.tick();
        CHECK(fabsf(c.v->ChargeKwhForTest() - 1.5F) < 0.01F, "kept after the charge ends");
        c.charging(true);
        c.tick();
        CHECK(c.v->ChargeKwhForTest() == 0.0F, "next charge starts from zero");
    }

    printf("\n== extras: local time ==\n");
    {
        Car c;
        c.v->LocalTimeForTest(1000);
        CHECK(g_metrics.strings["xvg.m.localtime"].empty(), "no local time before the clock is set");
        c.v->LocalTimeForTest(1765000000);
        CHECK(g_metrics.strings["xvg.m.localtime"].rfind("2025-12-0", 0) == 0, "local time published");
    }

    // Frames from this car (DUMP/låsning.txt, oplåsning.txt): 0x583 d[7] is 0x00
    // locked and unlocked alike, so the official code never sets v.e.locked.
    printf("\n== extras: locked without a locking mode in 0x583 ==\n");
    {
        Car c;
        auto locked = [] { return StandardMetrics.ms_v_env_locked->AsBool(); };
        frame(c, 0x583, {0x00, 0x00, 0x0A, 0x00, 0x00, 0x04, 0x54, 0x00});  // fob lock
        CHECK(!locked(), "front doors not seen yet: not set");
        frame(c, 0x3D0, {0x02, 0x00, 0x00, 0xC1, 0x80, 0x00, 0x00, 0x00});
        CHECK(!locked(), "passenger's door not seen yet: not set");
        frame(c, 0x3D1, {0x02, 0x00, 0x00, 0xC1, 0x80, 0x00, 0x00, 0x00});
        CHECK(locked(), "no mode, all four doors locked: locked");
        frame(c, 0x3D0, {0x00, 0x00, 0x00, 0xC1, 0x80, 0x00, 0x00, 0x00});
        CHECK(!locked(), "driver's door unlocked: unlocked");
        frame(c, 0x3D0, {0x02, 0x00, 0x00, 0xC1, 0x80, 0x00, 0x00, 0x00});
        CHECK(locked(), "locked again");
        frame(c, 0x583, {0x00, 0x00, 0x80, 0x00, 0x00, 0x04, 0x40, 0x00});  // unlocked
        CHECK(!locked(), "rear doors unlocked: unlocked");
    }
    {
        Car c;
        auto locked = [] { return StandardMetrics.ms_v_env_locked->AsBool(); };
        frame(c, 0x3D0, {0x02, 0x00, 0x00, 0xC1, 0x80, 0x00, 0x10, 0x00});
        frame(c, 0x3D1, {0x02, 0x00, 0x01, 0xC1, 0x80, 0x00, 0x00, 0x30});
        frame(c, 0x583, {0x00, 0x00, 0x40, 0x00, 0x00, 0x08, 0x57, 0x40});  // mode: unlocked
        CHECK(!locked(), "a car that sends the mode: the official value stands");
        frame(c, 0x583, {0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x57, 0x00});
        CHECK(!locked(), "and a later frame without a mode does not override it");
        frame(c, 0x583, {0x00, 0x00, 0x0A, 0x00, 0x00, 0x08, 0x57, 0x80});  // mode: locked
        CHECK(locked(), "mode locked, all doors locked: locked");
    }

    printf("\n== reminders ==\n");
    {
        Car c;
        StandardMetrics.ms_v_env_locked->SetValue(true);
        c.tick(11 * 60);
        CHECK(MyNotify.count == 0, "locked car: no reminder");
        StandardMetrics.ms_v_env_locked->SetValue(false);
        c.tick(9 * 60);
        CHECK(MyNotify.count == 0, "unlocked 9 min: not yet");
        c.tick(70);
        CHECK(MyNotify.count == 1 && MyNotify.last_subtype == "xvg.lock", "unlocked 10 min: reminder");
        c.tick(30 * 60);
        CHECK(MyNotify.count == 1, "only one reminder per occasion");
        StandardMetrics.ms_v_env_locked->SetValue(true);
        c.tick(5);
        StandardMetrics.ms_v_env_locked->SetValue(false);
        c.tick(10 * 60 + 5);
        CHECK(MyNotify.count == 2, "locked and unlocked again: new reminder");
    }
    {
        Car c;
        c.cfg("warn_unlock_min", "0");
        c.tick(30 * 60);
        CHECK(MyNotify.count == 0, "warn_unlock_min 0: reminder off");
    }
    {
        Car c;
        StandardMetrics.ms_v_env_locked->SetValue(true);
        StandardMetrics.ms_v_bat_soc->SetValue(55.0F);
        c.plug(true);
        c.tick(14 * 60);
        CHECK(MyNotify.count == 0, "plugged, idle 14 min: not yet");
        c.tick(70);
        CHECK(MyNotify.count == 1 && MyNotify.last_subtype == "xvg.charge", "plugged, idle 15 min: reminder");
        c.tick(60 * 60);
        CHECK(MyNotify.count == 1, "once per plug-in");
    }
    {
        Car c;
        StandardMetrics.ms_v_env_locked->SetValue(true);
        StandardMetrics.ms_v_bat_soc->SetValue(55.0F);
        c.plug(true);
        c.charging(true);
        c.tick(20 * 60);
        CHECK(MyNotify.count == 0, "charging: no reminder");
        c.charging(false);
        c.v->m_auto_tick_off = true;
        c.v->PlanPausedForTest(true);
        c.tick(20 * 60);
        CHECK(MyNotify.count == 0, "held back by the charge plan: no reminder");
        c.v->PlanPausedForTest(false);
        StandardMetrics.ms_v_bat_soc->SetValue(99.0F);
        c.tick(20 * 60);
        CHECK(MyNotify.count == 0, "battery full: no reminder");
    }
    // Rear door unit frames as in the official tests: d[3] = position, d[4] bit 7 = valid.
    {
        Car c;
        StandardMetrics.ms_v_env_locked->SetValue(true);
        c.tick(11 * 60);
        CHECK(MyNotify.count == 0, "windows not seen: no reminder");
        frame(c, 0x3CE, {0x00, 0x00, 0x00, 0x02, 0x84, 0x00, 0x00, 0x00});
        c.tick(11 * 60);
        CHECK(MyNotify.count == 0, "window closed: no reminder");
        frame(c, 0x3CE, {0x00, 0x00, 0x00, 0xC4, 0x80, 0x00, 0x00, 0x00});
        c.tick(9 * 60);
        CHECK(MyNotify.count == 0, "window open 9 min: not yet");
        c.tick(70);
        CHECK(MyNotify.count == 1 && MyNotify.last_subtype == "xvg.window", "window open 10 min: reminder");
        c.tick(30 * 60);
        CHECK(MyNotify.count == 1, "only one reminder per occasion");
        StandardMetrics.ms_v_env_on->SetValue(true);
        c.tick(5);
        StandardMetrics.ms_v_env_on->SetValue(false);
        c.tick(10 * 60 + 5);
        CHECK(MyNotify.count == 2, "driven and parked with it still open: new reminder");
        frame(c, 0x3CE, {0x00, 0x00, 0x00, 0x02, 0x84, 0x00, 0x00, 0x00});
        c.tick(30 * 60);
        CHECK(MyNotify.count == 2, "window closed again: quiet");
    }
    {
        Car c;
        StandardMetrics.ms_v_env_locked->SetValue(true);
        c.cfg("warn_window_min", "0");
        frame(c, 0x3CE, {0x00, 0x00, 0x00, 0xC4, 0x80, 0x00, 0x00, 0x00});
        c.tick(30 * 60);
        CHECK(MyNotify.count == 0, "warn_window_min 0: reminder off");
    }

    printf("\n== extras: FCAN 0x191, charge power / current, plug ==\n");
    {
        Car c;
        CHECK(c.v->m_can2 != nullptr, "FCAN (can2) registered by default");
        c.cfg("fcan", "no");
        OvmsVehicleVWeGolfSovs v2;
        CHECK(v2.m_can2 == nullptr, "xvg fcan no: no FCAN");
    }
    {
        Car c;
        // 0x594: charging (d[3] bit 5), Type 2 (d[5] bits 2-3), plug locked (d[6] bits 4-5).
        frame(c, 0x594, {0, 0, 0, 0x20, 0, 0x04, 0x30, 0});
        CHECK(StandardMetrics.ms_v_charge_inprogress->AsBool(), "0x594: charging (official)");
        // 0x191 on FCAN: -10 A (into the pack) at 350 V.
        CAN_frame_t f{};
        f.MsgID = 0x191;
        f.origin = c.v->m_can2;
        f.FIR.B.DLC = 8;
        uint8_t bms[8] = {0, 0x90, 0x80, 0x78, 0x05, 0, 0, 0};
        for (int i = 0; i < 8; i++) f.data.u8[i] = bms[i];
        c.v->IncomingFrameCan2(&f);
        CHECK(fabsf(num("ms_v_bat_current") + 10.0F) < 0.01F, "FCAN 0x191: pack current (output-positive)");
        CHECK(fabsf(num("ms_v_bat_voltage") - 350.0F) < 0.01F, "FCAN 0x191: pack voltage");
        CHECK(fabsf(num("ms_v_charge_power") - 3.5F) < 0.01F, "v.c.power = power into the pack");
        CHECK(fabsf(num("ms_v_charge_current") - 16.5F) < 0.01F, "v.c.current = AC estimate (230 V, 92 %)");
        CHECK(fabsf(num("ms_v_charge_voltage") - 230.0F) < 0.01F, "v.c.voltage = xvg ac_voltage");
        CHECK(fabsf(num("xvg.c.dc.current") - 10.0F) < 0.01F, "xvg.c.dc.current = pack current");
        frame(c, 0x594, {0, 0, 0, 0x20, 0, 0x04, 0x30, 0});
        CHECK(fabsf(num("ms_v_charge_voltage") - 230.0F) < 0.01F, "next 0x594 keeps the AC voltage");

        // Charge stopped, cable still in: charge type 0, plug status 3.
        frame(c, 0x594, {0, 0, 0, 0x00, 0, 0x00, 0x30, 0});
        CHECK(!StandardMetrics.ms_v_charge_inprogress->AsBool(), "stopped");
        CHECK(StandardMetrics.ms_v_door_chargeport->AsBool(), "cable still seen from the plug status");
        CHECK(num("xvg.c.plug") == 3.0F, "xvg.c.plug = raw plug status");
        CHECK(num("ms_v_charge_current") == 0.0F && num("ms_v_charge_power") == 0.0F,
              "charge current / power zeroed when the charge ends");
        CHECK(num("xvg.c.dc.current") == 0.0F, "pack charge current zeroed too");
        c.v->IncomingFrameCan2(&f);
        CHECK(num("ms_v_charge_current") == 0.0F, "no charge current while not charging");

        // No plug.
        frame(c, 0x594, {0, 0, 0, 0x00, 0, 0x00, 0x10, 0});
        CHECK(!StandardMetrics.ms_v_door_chargeport->AsBool(), "plug status 1: no cable");
    }
    {
        // Comfort bus asleep during AC charging: the same extras from the FCAN copies.
        Car c;
        StandardMetrics.ms_v_bat_soc->SetValue(50.0F);
        auto fcan = [&c](uint32_t id, std::initializer_list<uint8_t> bytes) {
            CAN_frame_t f{};
            f.MsgID = id;
            f.origin = c.v->m_can2;
            f.FIR.B.DLC = 8;
            int i = 0;
            for (uint8_t b : bytes) f.data.u8[i++] = b;
            c.v->IncomingFrameCan2(&f);
        };
        c.bus = false;
        c.tick(30);
        fcan(0x594, {0, 0, 0, 0x20, 0, 0x34, 0x30, 0});
        fcan(0x191, {0, 0x90, 0x80, 0x78, 0x05, 0, 0, 0});
        CHECK(fabsf(num("ms_v_charge_current") - 16.5F) < 0.01F, "KCAN asleep: charge current live");
        CHECK(num("xvg.c.plug") == 3.0F, "KCAN asleep: plug status");
        fcan(0x5CA, {0, 0x80, 0x0C, 0, 0, 0, 0, 0});   // 200 x 50 Wh
        CHECK(fabsf(num("xvg.b.energy") - 10.0F) < 0.01F, "KCAN asleep: energy content");
    }

    printf("\n== extras: OBD diagnostics stay off (can1 is the comfort bus) ==\n");
    {
        Car c;
        c.cfg("obd.enable", "yes");
        OvmsVehicleVWeGolfSovs v2;
        CHECK(!MyConfig.GetParamValueBool("xvg", "obd.enable", false), "switched off at start");
        c.cfg("obd.enable", "yes");
        v2.ConfigChanged(nullptr);
        CHECK(!MyConfig.GetParamValueBool("xvg", "obd.enable", false), "switched off when set later");
        CHECK(v2.m_can1 == nullptr, "can1 never registered for OBD");
        c.cfg("kcan_bus", "3");
        c.cfg("obd.enable", "yes");
        v2.ConfigChanged(nullptr);
        CHECK(MyConfig.GetParamValueBool("xvg", "obd.enable", false), "allowed with the comfort bus on can3");
    }
}
