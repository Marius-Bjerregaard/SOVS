// Climate run: auto-stop after the chosen duration, automatic restart, xvg.cc.end.
#include "test_util.hpp"

static void test_no_duration() {
    printf("\ntest_no_duration\n");
    Car c;
    c.climate_on_confirmed();
    CHECK(c.v->RunActive(), "run active after a confirmed ON");
    CHECK(c.v->RunAutostopAt() == 0, "no auto-stop without cc_dur_manual");
    CHECK(c.cc_end() != "0", "xvg.cc.end = start + the car's own run time");
    c.tick(300);
    c.hvac(false);     // the car ends its run
    c.tick();
    CHECK(!c.v->RunActive(), "run over when the car stops");
    CHECK(c.result() == "climate:on:ok", "no extra command sent");
    CHECK(c.cc_end() == "0", "xvg.cc.end back to 0");
}

static void test_autostop() {
    printf("\ntest_autostop\n");
    Car c;
    c.cfg("cc_dur_manual", "5");
    c.tick(10);
    CHECK(g_metrics.strings["xvg.cc.duration"] == "0|5", "xvg.cc.duration mirrors the config");
    c.climate_on_confirmed();
    CHECK(c.v->RunAutostopAt() > 0, "auto-stop armed");
    c.tick(5 * 60 - 3);
    CHECK(c.result() == "climate:on:ok", "nothing before the duration has passed");
    c.tick(4);
    CHECK(c.result() == "climate:off:busy", "OFF sent when the duration has passed");
    CHECK(MyNotify.last_value == "Auto-stop after 5 min", "info notification");
    c.hvac(false);
    c.tick();
    CHECK(c.result() == "climate:off:ok", "OFF confirmed");
    CHECK(!c.v->RunActive(), "run over");
}

static void test_restart() {
    printf("\ntest_restart\n");
    Car c;
    c.cfg("cc_dur_manual", "30");
    c.climate_on_confirmed();
    int stop_at = c.v->RunAutostopAt();
    c.tick(10 * 60);
    c.hvac(false);                 // the car's own 10 min are over
    c.tick();
    CHECK(c.v->RunActive(), "run stays active: 20 min of the duration left");
    c.tick(SOVS_CC_RESTART_PAUSE - 2);
    CHECK(c.result() == "climate:on:ok", "no restart during the pause");
    c.tick(3);
    CHECK(c.result() == "climate:on:busy", "restart sent after the pause");
    CHECK(c.v->RunRestarts() == 1, "counted as restart 1");
    c.hvac(true);
    c.tick();
    CHECK(c.result() == "climate:on:ok", "restart confirmed");
    CHECK(c.v->RunAutostopAt() == stop_at, "a restart does not move the auto-stop");
    // Ends at the chosen time.
    c.tick(stop_at - c.now + 1);
    CHECK(c.result() == "climate:off:busy", "auto-stop at the original time");
}

static void test_no_restart_near_end() {
    printf("\ntest_no_restart_near_end\n");
    Car c;
    c.cfg("cc_dur_manual", "11");
    c.climate_on_confirmed();
    c.tick(10 * 60);               // 1 min left: not worth a restart
    c.hvac(false);
    c.tick(2);
    CHECK(!c.v->RunActive(), "run ends when the car stops with < 2 min left");
    c.tick(120);
    CHECK(c.result() == "climate:on:ok", "no restart, no OFF");
}

static void test_no_restart_ignition_on() {
    printf("\ntest_no_restart_ignition_on\n");
    Car c;
    c.cfg("cc_dur_manual", "30");
    c.climate_on_confirmed();
    c.tick(5 * 60);
    MyNotify = OvmsNotify{};
    c.terminal15(true);
    c.hvac(false);
    c.tick(SOVS_CC_RESTART_PAUSE + 5);
    CHECK(!c.v->RunActive() && c.result() == "climate:on:ok", "ignition on: no restart, run over");
    CHECK(MyNotify.last_subtype != "xvg.climate", "...and no alert");
}

static void test_restart_failed_retry() {
    printf("\ntest_restart_failed_retry\n");
    Car c;
    c.cfg("cc_dur_manual", "30");
    c.climate_on_confirmed();
    c.tick(10 * 60);
    c.hvac(false);
    c.tick(SOVS_CC_RESTART_PAUSE + 2);
    CHECK(c.result() == "climate:on:busy", "restart sent");
    c.tick(SOVS_CMD_TIMEOUT_S + 1);            // the car never confirms
    CHECK(c.result() == "climate:on:failed:timeout", "restart failed");
    CHECK(c.v->RunActive(), "run still active: a retry is scheduled");
    c.tick(61);
    CHECK(c.result() == "climate:on:busy", "retry after 60 s");
    c.hvac(true);
    c.tick();
    CHECK(c.result() == "climate:on:ok" && c.v->RunActive(), "retry took");
}

static void test_restart_gives_up() {
    printf("\ntest_restart_gives_up\n");
    Car c;
    c.cfg("cc_dur_manual", "60");
    c.climate_on_confirmed();
    c.tick(10 * 60);
    c.hvac(false);
    // restart + 2 retries, none confirmed
    c.tick(SOVS_CC_RESTART_PAUSE + 2 + 3 * (SOVS_CMD_TIMEOUT_S + 62));
    CHECK(!c.v->RunActive(), "run ended after the retries");
    CHECK(MyNotify.last_type == "alert" &&
          MyNotify.last_value.find("restart failed") != std::string::npos, "alert sent");
}

static void test_manual_off_ends_run() {
    printf("\ntest_manual_off_ends_run\n");
    Car c;
    c.cfg("cc_dur_manual", "30");
    c.climate_on_confirmed();
    c.tick(60);
    c.v->CommandClimateControl(false);
    c.hvac(false);
    c.tick();
    CHECK(!c.v->RunActive(), "manual OFF ends the run");
    c.tick(200);
    CHECK(c.result() == "climate:off:ok", "no restart after a manual OFF");
}

static void test_off_during_restart_pause() {
    printf("\ntest_off_during_restart_pause\n");
    Car c;
    c.cfg("cc_dur_manual", "30");
    c.climate_on_confirmed();
    c.tick(10 * 60);
    c.hvac(false);
    c.tick(10);                    // restart pending
    c.v->CommandClimateControl(false);
    c.tick(120);
    CHECK(!c.v->RunActive(), "OFF during the pause ends the run");
    CHECK(c.result() == "climate:off:ok", "no restart afterwards");
}

static void test_car_switched_on() {
    printf("\ntest_car_switched_on\n");
    Car c;
    c.cfg("cc_dur_manual", "30");
    c.climate_on_confirmed();
    c.ignition(true);
    c.tick();
    CHECK(!c.v->RunActive(), "switching the car on ends the run");
    c.tick(31 * 60);
    CHECK(c.result() == "climate:on:ok", "no auto-stop command while driving");
}

static void test_restart_wake_limit() {
    printf("\ntest_restart_wake_limit\n");
    Car c;
    c.cfg("cc_dur_manual", "30");
    c.cfg("wake_max_day", "1");
    c.climate_on_confirmed();      // uses the one wake-up of the day
    c.tick(10 * 60);
    c.hvac(false);
    c.tick(SOVS_CC_RESTART_PAUSE + 3);
    CHECK(c.result() == "climate:on:refused:wakelimit", "restart refused by the wake budget");
    CHECK(!c.v->RunActive(), "run ended");
}

static void test_restart_minsoc() {
    printf("\ntest_restart_minsoc\n");
    Car c;
    c.cfg("cc_dur_manual", "30");
    c.cfg("cc_timer_minsoc", "40");
    StandardMetrics.ms_v_bat_soc->SetValue(35);
    c.climate_on_confirmed();
    c.tick(10 * 60);
    c.hvac(false);
    c.tick(SOVS_CC_RESTART_PAUSE + 3);
    CHECK(!c.v->RunActive() && c.result() == "climate:on:ok",
          "no restart below the minimum SOC without a cable");
    CHECK(MyNotify.last_value.find("battery below the minimum") != std::string::npos, "info sent");
}

static void test_keepwarm_and_timer_durations() {
    printf("\ntest_keepwarm_and_timer_durations\n");
    Car c;
    c.cfg("cc_dur_manual", "20");
    c.cfg("cc_dur_timer", "15");
    c.v->ClimateControl(true, OvmsVehicleVWeGolfSovs::KEEPWARM);
    c.hvac(true);
    c.tick();
    CHECK(c.v->RunAutostopAt() - c.now == SOVS_STOP_DUR_DEF * 60, "keep-warm run uses cc_stop_dur (default 10)");
    c.settle();
    c.v->CommandClimateControl(false); c.hvac(false); c.tick();
    c.settle();
    c.v->ClimateControl(true, OvmsVehicleVWeGolfSovs::TIMER);
    c.hvac(true);
    c.tick();
    CHECK(c.v->RunAutostopAt() - c.now == 15 * 60, "timer run uses cc_dur_timer");
}

void run_climate_run_tests() {
    test_no_duration();
    test_autostop();
    test_restart();
    test_no_restart_near_end();
    test_no_restart_ignition_on();
    test_restart_failed_retry();
    test_restart_gives_up();
    test_manual_off_ends_run();
    test_off_during_restart_pause();
    test_car_switched_on();
    test_restart_wake_limit();
    test_restart_minsoc();
    test_keepwarm_and_timer_durations();
}
