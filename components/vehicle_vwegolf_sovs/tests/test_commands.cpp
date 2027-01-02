// Command feedback (xvg.v.cmd.ready / xvg.v.cmd.result), refusals, wake budget.
#include "test_util.hpp"

static void test_climate_on_ok() {
    printf("\ntest_climate_on_ok\n");
    Car c;
    c.tick();
    CHECK(c.ready(), "ready while idle and parked");
    size_t nm0 = c.nm_frames();
    CHECK(c.v->CommandClimateControl(true) == Success, "climate ON accepted");
    CHECK(c.result() == "climate:on:busy", "result busy while the command runs");
    CHECK(!c.ready(), "not ready while the command runs");
    CHECK(c.nm_frames() > nm0, "the official controller started its wake");
    c.tick(3);
    CHECK(c.result() == "climate:on:busy", "still busy until the car confirms");
    c.hvac(true);
    c.tick();
    CHECK(c.result() == "climate:on:ok", "ok once v.e.hvac is on");
    CHECK(!c.ready(), "not ready while the official controller finishes");
    c.tick(SOVS_CMD_SETTLE_S);
    CHECK(c.ready(), "ready again");
    CHECK(!g_events.empty() && g_events.back() == "xvg.climate.on", "event xvg.climate.on");
    c.settle();
    c.v->CommandClimateControl(false);
    c.hvac(false);
    c.tick();
    CHECK(c.result() == "climate:off:ok", "OFF confirmed");
    CHECK(g_events.back() == "xvg.climate.off", "event xvg.climate.off");
}

static void test_climate_timeout() {
    printf("\ntest_climate_timeout\n");
    Car c;
    c.v->CommandClimateControl(true);
    c.tick(SOVS_CMD_TIMEOUT_S - 1);
    CHECK(c.result() == "climate:on:busy", "busy until the timeout");
    c.tick(2);
    CHECK(c.result() == "climate:on:failed:timeout", "failed:timeout when the car never confirms");
    CHECK(c.ready(), "ready after the failure");
    CHECK(!c.v->RunActive(), "no climate run after a failed start");
}

static void test_refusals() {
    printf("\ntest_refusals\n");
    Car c;
    c.ignition(true);
    c.tick();
    CHECK(!c.ready(), "not ready while the car is on");
    size_t nm0 = c.nm_frames();
    CHECK(c.v->CommandClimateControl(true) == Fail, "climate refused while the car is on");
    CHECK(c.result() == "climate:on:refused:driving", "reason driving");
    CHECK(c.nm_frames() == nm0, "nothing sent on the bus");
    CHECK(c.v->CommandStartCharge() == Fail && c.result() == "charge:on:refused:driving",
          "charge refused while the car is on");
    c.ignition(false);
    StandardMetrics.ms_v_env_gear->SetValue(1);
    CHECK(c.v->CommandClimateControl(true) == Fail, "refused in gear");
    StandardMetrics.ms_v_env_gear->SetValue(0);

    CHECK(c.v->CommandStartCharge() == Fail && c.result() == "charge:on:refused:noplug",
          "charge refused without a cable");
    c.plug(true);
    CHECK(c.v->CommandStartCharge() == Success, "charge accepted with a cable");
    CHECK(c.v->CommandClimateControl(true) == Fail && c.result() == "climate:on:refused:busy",
          "a second command is refused while one runs");
    CHECK(c.v->CommandSetChargeCurrent(10) == Fail && c.result() == "climit:10:refused:busy",
          "charge current refused while one runs");
    c.charging(true);
    c.tick();
    CHECK(c.result() == "charge:on:ok", "charge ok once v.c.inprogress is on");
    c.settle();

    c.hvac(true);
    c.tick();
    CHECK(c.v->CommandStopCharge() == Fail && c.result() == "charge:off:refused:climate",
          "charge stop refused while climate runs");
    c.hvac(false);
    c.tick();
    CHECK(c.v->CommandStopCharge() == Success, "charge stop accepted");
    c.charging(false);
    c.tick();
    CHECK(c.result() == "charge:off:ok", "charge stop ok");
}

// The official controller refuses a second command while one runs, so the OFF waits.
static void test_off_cancels_start() {
    printf("\ntest_off_cancels_start\n");
    Car c;
    c.v->CommandClimateControl(true);
    c.tick(2);
    CHECK(c.v->CommandClimateControl(false) == Success, "OFF accepted while the ON is starting");
    CHECK(c.result() == "climate:off:busy", "OFF pending");
    CHECK(MyNotify.last_type != "alert", "no 'refused' alert from the official controller");
    c.tick(5);
    CHECK(c.result() == "climate:off:busy", "not reported done before it was sent");
    size_t nm0 = c.nm_frames();
    c.tick(SOVS_CMD_BASE_MAX_S);
    CHECK(c.nm_frames() > nm0, "OFF sent once the start is over");
    CHECK(c.result() == "climate:off:ok", "OFF ok (climate never came on)");
    CHECK(!c.v->RunActive(), "no run");
}

static void test_off_during_start_climate_comes_on() {
    printf("\ntest_off_during_start_climate_comes_on\n");
    Car c;
    c.cfg("cc_dur_manual", "30");
    c.v->CommandClimateControl(true);
    c.tick(15);
    c.v->CommandClimateControl(false);
    c.hvac(true);              // the start took after all
    c.tick(2);
    CHECK(c.result() == "climate:off:busy", "OFF still pending while the climate comes on");
    c.tick(8);
    CHECK(c.result() == "climate:off:busy", "sent, waiting for the car");
    c.hvac(false);
    c.tick();
    CHECK(c.result() == "climate:off:ok", "OFF confirmed");
    c.tick(300);
    CHECK(!c.v->RunActive() && c.result() == "climate:off:ok", "nothing restarts");
}

static void test_climit() {
    printf("\ntest_climit\n");
    Car c;
    StandardMetrics.ms_v_charge_climit->SetValue(13);
    CHECK(c.v->CommandSetChargeCurrent(10) == Success, "charge current accepted");
    CHECK(c.result() == "climit:10:busy", "busy");
    c.tick(2);
    StandardMetrics.ms_v_charge_climit->SetValue(10);
    c.tick();
    CHECK(c.result() == "climit:10:ok", "ok when v.c.climit shows the value");
    // Only the car's own steps are sent: report what the request became.
    c.settle();
    c.v->CommandSetChargeCurrent(12);
    CHECK(c.result() == "climit:13:busy", "12 A is sent as the car's 13 A step");
    StandardMetrics.ms_v_charge_climit->SetValue(13);
    c.tick();
    CHECK(c.result() == "climit:13:ok", "a snapped value is reported as the value the car took");
    for (int a : {1, 6, 7}) {
        c.settle();
        StandardMetrics.ms_v_charge_climit->SetValue(13);
        c.v->CommandSetChargeCurrent(a);
        CHECK(c.result() == "climit:5:busy", "7 A and below: 5 A");
        StandardMetrics.ms_v_charge_climit->SetValue(5);
        c.tick();
    }
    // 16 A is the car's "Max" setting (sent as 32, the charger itself gives 16 A).
    c.tick(60);
    CHECK(c.v->CommandSetChargeCurrent(16) == Success, "16 A accepted");
    CHECK(c.result() == "climit:16:busy", "16 A: busy shown as 16");
    c.tick(2);
    StandardMetrics.ms_v_charge_climit->SetValue(32);
    c.tick();
    CHECK(c.result() == "climit:16:ok", "16 A: ok when the car is on Max, shown as 16");
    c.tick(60);
    c.v->CommandSetChargeCurrent(13);
    c.tick(2);
    StandardMetrics.ms_v_charge_climit->SetValue(13);
    c.tick();
    CHECK(c.result() == "climit:13:ok", "back to 13 A");
}

static void test_seq_increments() {
    printf("\ntest_seq_increments\n");
    Car c;
    c.ignition(true);
    c.v->CommandClimateControl(true);
    std::string a = g_metrics.strings["xvg.v.cmd.result"];
    c.v->CommandClimateControl(true);
    std::string b = g_metrics.strings["xvg.v.cmd.result"];
    CHECK(a != b, "identical results still differ by <seq>");
}

static void test_wake_budget() {
    printf("\ntest_wake_budget\n");
    Car c;
    CHECK(c.v->AutoWakeBlocked() == OvmsVehicleVWeGolfSovs::WAKE_OK, "no wake-ups yet: ok");
    c.v->WakeNote();
    CHECK(c.v->AutoWakeBlocked() == OvmsVehicleVWeGolfSovs::WAKE_TOO_SOON, "too soon right after one");
    c.tick(SOVS_WAKE_MIN_S_DEF);
    CHECK(c.v->AutoWakeBlocked() == OvmsVehicleVWeGolfSovs::WAKE_OK, "ok after wake_min_s");
    c.cfg("wake_max_day", "3");
    c.v->WakeNote(); c.tick(40);
    c.v->WakeNote(); c.tick(40);
    CHECK(c.v->AutoWakeBlocked() == OvmsVehicleVWeGolfSovs::WAKE_DAY_LIMIT, "daily limit reached");
    c.v->WakeLimitResult(OvmsVehicleVWeGolfSovs::OP_CLIMATE);
    CHECK(c.result() == "climate:on:refused:wakelimit", "refused:wakelimit published");
    std::string first = g_metrics.strings["xvg.v.cmd.result"];
    c.v->WakeLimitResult(OvmsVehicleVWeGolfSovs::OP_CLIMATE);
    CHECK(g_metrics.strings["xvg.v.cmd.result"] == first, "...at most once per 10 min");
    // A manual command is never blocked, but counts.
    int n = c.v->WakeCount();
    CHECK(c.v->CommandClimateControl(true) == Success, "manual command not blocked by the budget");
    CHECK(c.v->WakeCount() == n + 1, "manual command counted");
    c.cfg("wake_max_day", "0");
    c.cfg("wake_min_s", "0");
    c.hvac(true); c.tick();
    CHECK(c.v->AutoWakeBlocked() == OvmsVehicleVWeGolfSovs::WAKE_OK, "0 switches both limits off");
}

static void test_ignition_on() {
    printf("\ntest_ignition_on\n");
    Car c;
    c.terminal15(true);          // ignition on, not ready to drive
    c.plug(true);
    c.tick();
    int n = c.v->WakeCount();
    CHECK(c.v->CommandClimateControl(true) == Fail, "climate start refused");
    CHECK(c.result() == "climate:on:refused:driving", "climate: the app is told why");
    CHECK(MyNotify.last_value.find("ignition") != std::string::npos, "the official alert is sent");
    CHECK(c.v->CommandStartCharge() == Fail, "charge start refused");
    CHECK(c.result() == "charge:on:refused:driving", "charge: the app is told why");
    CHECK(c.v->WakeCount() == n, "refused starts are no wake-ups");
    CHECK(c.v->CommandClimateControl(false) == Success, "climate OFF still goes out");
}

void run_command_tests() {
    test_ignition_on();
    test_climate_on_ok();
    test_climate_timeout();
    test_refusals();
    test_off_cancels_start();
    test_off_during_start_climate_comes_on();
    test_climit();
    test_seq_increments();
    test_wake_budget();
}
