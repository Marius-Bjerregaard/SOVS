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

// 0x5A2 on FCAN with the given raw capacity (0.2 Ah steps), other bits set.
static void cap_ah(Car& c, uint16_t raw) {
    CAN_frame_t f{};
    f.MsgID = 0x5A2;
    f.origin = c.v->m_can2;
    f.FIR.B.DLC = 8;
    f.data.u8[2] = (uint8_t)(0x7F | ((raw & 1) << 7));
    f.data.u8[3] = (uint8_t)(raw >> 1);
    f.data.u8[4] = (uint8_t)(0xFC | ((raw >> 9) & 0x03));
    c.v->IncomingFrameCan2(&f);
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
        Car c;
        StandardMetrics.ms_v_bat_soc->SetValue(90.0F);
        soe(c, 17.0F);
        CHECK(c.v->SohForTest() == 0.0F, "no SOH from energy / SOC");

        soe_full(c, 17.0F, 18.0F);
        CHECK(c.v->SohForTest() == 85.0F, "0x5CA full energy gives the SOH (18.0 of 21.2 kWh)");
        CHECK(fabsf(num("xvg.b.capacity") - 18.0F) < 0.01F, "... and xvg.b.capacity");
        StandardMetrics.ms_v_bat_soc->SetValue(35.0F);
        soe_full(c, 4.5F, 18.0F);
        CHECK(c.v->SohForTest() == 85.0F && fabsf(num("xvg.b.capacity") - 18.0F) < 0.01F,
              "driven down to 35 %: SOH and capacity unchanged");

        cap_ah(c, 0);
        cap_ah(c, 0x7FF);
        CHECK(c.v->SohForTest() == 85.0F, "0x5A2 with 0 / fill pattern ignored");
        cap_ah(c, 330);
        CHECK(fabsf(num("xvg.b.cap.ah") - 66.0F) < 0.01F, "0x5A2 capacity in Ah");
        CHECK(c.v->SohForTest() == 88.0F, "0x5A2 gives the SOH (66 of 75 Ah)");
        soe_full(c, 4.5F, 18.0F);
        CHECK(c.v->SohForTest() == 88.0F, "0x5CA does not override 0x5A2");
        cap_ah(c, 385);
        CHECK(c.v->SohForTest() == 100.0F, "limited to 100 %");
    }

    printf("\n== extras: charge type 3 in 0x594 is not a cable ==\n");
    {
        // d[5] bits 2-3 = charge type, d[6] bits 4-5 = plug status (0 init, 1 none).
        Car c;
        auto cp = [] { return StandardMetrics.ms_v_door_chargeport->AsBool(); };
        frame(c, 0x594, {0, 0, 0, 0, 0, 0x00, 0x00, 0});
        CHECK(!cp(), "type 0, plug status init: no cable");
        frame(c, 0x594, {0, 0, 0, 0, 0, 0x0C, 0x00, 0});
        CHECK(!cp(), "type 3 (climate on) with v.d.cp off does not set it");
        frame(c, 0x594, {0, 0, 0, 0, 0, 0x0C, 0x10, 0});
        CHECK(!cp(), "type 3 with plug status 'no plug' neither");
        frame(c, 0x594, {0, 0, 0, 0, 0, 0x04, 0x00, 0});
        CHECK(cp(), "type 1 = Type 2 cable sets v.d.cp");
        frame(c, 0x594, {0, 0, 0, 0, 0, 0x0C, 0x00, 0});
        CHECK(cp(), "type 3 after a cable, plug status init: v.d.cp stands (charge complete)");
        frame(c, 0x594, {0, 0, 0, 0, 0, 0x0C, 0x10, 0});
        CHECK(!cp(), "type 3 but plug status 'no plug': unplugged while the climate runs");
        frame(c, 0x594, {0, 0, 0, 0, 0, 0x0C, 0x30, 0});
        CHECK(cp(), "type 3 with plug locked: cable in");
        frame(c, 0x594, {0, 0, 0, 0, 0, 0x00, 0x00, 0});
        CHECK(!cp(), "type 0 clears it again");
    }

    printf("\n== extras: climate running, no cable ==\n");
    {
        Car c;
        auto cp = [] { return StandardMetrics.ms_v_door_chargeport->AsBool(); };
        frame(c, 0x594, {0, 0, 0, 0, 0, 0x00, 0x10, 0});
        CHECK(!cp(), "no cable before the climate");
        StandardMetrics.ms_v_env_hvac->SetValue(true);
        frame(c, 0x594, {0, 0, 0, 0, 0, 0x1C, 0x00, 0});
        CHECK(!cp(), "climate on: type 3 + grid bit, plug status init: no cable");
        frame(c, 0x594, {0, 0, 0, 0, 0, 0x14, 0x10, 0});
        CHECK(!cp(), "climate on: type 1 + grid bit, plug status 'no plug': no cable");
        frame(c, 0x594, {0, 0, 0, 0, 0, 0x1C, 0x20, 0});
        CHECK(cp(), "climate on: plug status 'detected': cable in");
        frame(c, 0x594, {0, 0, 0, 0, 0, 0x0C, 0x00, 0});
        CHECK(cp(), "climate on: plug status init after a cable: stands");
        frame(c, 0x594, {0, 0, 0, 0, 0, 0x0C, 0x10, 0});
        CHECK(!cp(), "climate on: unplugged");
        frame(c, 0x594, {0, 0, 0, 0x20, 0, 0x04, 0x00, 0});
        CHECK(cp(), "climate on but charging: the charge type counts");
        StandardMetrics.ms_v_env_hvac->SetValue(false);
        frame(c, 0x594, {0, 0, 0, 0, 0, 0x00, 0x10, 0});
        CHECK(!cp(), "climate off, no cable");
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

        // Grid connected (d[5] bit 4) alone is a cable too.
        frame(c, 0x594, {0, 0, 0, 0x00, 0, 0x10, 0x00, 0});
        CHECK(StandardMetrics.ms_v_door_chargeport->AsBool(), "grid connected: cable in");
        // No plug.
        frame(c, 0x594, {0, 0, 0, 0x00, 0, 0x00, 0x10, 0});
        CHECK(!StandardMetrics.ms_v_door_chargeport->AsBool(), "plug status 1: no cable");
    }
}
