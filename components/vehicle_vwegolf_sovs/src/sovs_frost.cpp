/*
;    Project:       SOVS-firmware
;    Subproject:    SOVS layer: frost protection for liquids left in the car
;
;    Drinks, washer fluid or medicine left in a parked car must not freeze.
;    The cabin temperature is only known while the comfort bus is awake, so the
;    module measures on its own schedule: it wakes the bus for a few seconds
;    (no HV system, like the official `wakeup`), reads the cabin temperature and
;    decides when to look again. At or below the threshold it starts the climate
;    for a short run. Any time the car is awake for another reason the reading
;    is taken for free.
;
;    Config (set by the app):
;      xvg frost_on       yes/no (default no)
;      xvg frost_temp     heat at or below this cabin temperature, °C (default 3, -10..15)
;      xvg frost_dur      climate run, minutes (default 10)
;      xvg frost_minsoc   no heating below this SOC unless the cable is in (default 20)
;      xvg frost_min12v   at or below this 12V reading (V x10, default 120 = 12.0 V;
;                         only when the module measures it) a measurement starts
;                         the climate instead of a bare wake-up: the DC/DC then
;                         charges the 12V battery
;      xvg frost_max_day  measurement wake-ups per rolling 24 h (default 12); the
;                         general wake budget (wake_min_s / wake_max_day) applies too
;
;    Next measurement: from the last two readings with the car parked and the
;    climate off the module estimates how fast the cabin cools and looks again
;    when half of the remaining margin should be used; without an estimate it
;    goes by the margin alone. Always between SOVS_FROST_MIN_S and SOVS_FROST_MAX_S.
;
;    xvg.frost = "<on|off>|<threshold>|<state>|<cabin>|<reading epoch>|<next epoch>"
;      state: off | watch | measure | heat | lowsoc | low12v (12V and SOC low) | limit
;      cabin "" and epochs 0 when unknown.
*/

#include "vehicle_vwegolf_sovs.h"

#include <cmath>
#include <cstdio>

#ifndef VWEGOLF_NATIVE_TEST
#include "ovms_config.h"
#include "ovms_notify.h"
#endif

#undef TAG
#define TAG "v-vwegolf-sovs"

void OvmsVehicleVWeGolfSovs::FrostInit() {
    m_ms_frost = MyMetrics.InitString("xvg.frost", SM_STALE_NONE, "off");
}

float OvmsVehicleVWeGolfSovs::Frost12V() const {
#ifdef VWEGOLF_NATIVE_TEST
    return m_frost_12v_test;
#else
    return StandardMetrics.ms_v_bat_12v_voltage->AsFloat();
#endif
}

// A cabin temperature frame the official decoder accepts (same sentinels).
// Called from the CAN task: only counts.
void OvmsVehicleVWeGolfSovs::FrostFrame(const CAN_frame_t* p_frame) {
    m_frost_kcan_rx_at = Now();
    if (p_frame->FIR.B.FF != CAN_frame_std) return;
    const uint8_t* d = p_frame->data.u8;
    if (p_frame->MsgID == 0x66E) {
        if (d[4] != 0xFE) m_frost_cabin_rx++;
    } else if (p_frame->MsgID == 0x5E1) {
        // Outside sensor, unfiltered (the official v.e.temp while the car is off).
        if (p_frame->FIR.B.DLC >= 1 && d[0] < 0xFD) {
            m_frost_outside      = d[0] * 0.5F - 50.0F;
            m_frost_have_outside = true;
        }
    } else if (p_frame->MsgID == 0x5EA) {
        uint16_t raw = ((uint16_t)(d[6] & 0xfc) >> 2) | ((uint16_t)(d[7] & 0xf) << 6);
        if (raw < 0x3FE) m_frost_cabin_rx++;
    }
}

int OvmsVehicleVWeGolfSovs::FrostInterval(float margin, float rate, float outside) const {
    int s;
    if (rate >= SOVS_FROST_MIN_RATE) {
        s = (int)(margin / rate * 3600.0F * 0.5F);   // half the time left at this rate
    } else if (margin < 3.0F) {
        s = 20 * 60;
    } else if (margin < 6.0F) {
        s = 45 * 60;
    } else if (margin < 10.0F) {
        s = 90 * 60;
    } else {
        s = 180 * 60;
    }
    // Mild outside (the last reading) and a comfortable margin: no hurry.
    if (rate < SOVS_FROST_MIN_RATE && margin >= 5.0F && outside > -40.0F &&
        outside >= m_frost_thr + 8.0F)
        s = SOVS_FROST_MAX_S;
    if (s < SOVS_FROST_MIN_S) s = SOVS_FROST_MIN_S;
    if (s > SOVS_FROST_MAX_S) s = SOVS_FROST_MAX_S;
    return s;
}

void OvmsVehicleVWeGolfSovs::FrostSchedule(int now, time_t wall, int in_s) {
    m_frost_next_at    = now + in_s;
    m_frost_next_epoch = (wall >= SOVS_CLOCK_MIN_EPOCH) ? (long)wall + in_s : 0;
}

void OvmsVehicleVWeGolfSovs::FrostAlert(int now, const char* msg) {
    if (now - m_frost_alert_at >= 0 && now - m_frost_alert_at < SOVS_FROST_ALERT_S) return;
    m_frost_alert_at = now;
    ESP_LOGW(TAG, "%s", msg);
    MyNotify.NotifyString("alert", "xvg.climate", msg);
}

void OvmsVehicleVWeGolfSovs::FrostLogWake(int now) {
    m_frost_log[m_frost_log_head] = now;
    m_frost_log_head = (m_frost_log_head + 1) % SOVS_FROST_LOG_SIZE;
    if (m_frost_log_n < SOVS_FROST_LOG_SIZE) m_frost_log_n++;
}

int OvmsVehicleVWeGolfSovs::FrostWakesInDay(int now) const {
    int n = 0;
    for (int i = 0; i < m_frost_log_n; i++) {
        int age = now - m_frost_log[i];
        if (age >= 0 && age < 86400) n++;
    }
    return n;
}

void OvmsVehicleVWeGolfSovs::FrostSample(int now, time_t wall) {
    float cabin = StandardMetrics.ms_v_env_cabintemp->AsFloat();
    bool  quiet = !Driving() && !StandardMetrics.ms_v_env_hvac->AsBool() && !m_run.active;
    // Cooling rate from two quiet readings at least SOVS_FROST_RATE_GAP_S apart.
    // The anchor is the older of the two; heating or driving starts over.
    if (!quiet) {
        m_frost_rate      = 0.0F;
        m_frost_anchor_at = -1;
    } else if (m_frost_anchor_at < 0) {
        m_frost_anchor_at = now;
        m_frost_anchor    = cabin;
    } else if (now - m_frost_anchor_at >= SOVS_FROST_RATE_GAP_S) {
        m_frost_rate      = (m_frost_anchor - cabin) * 3600.0F / (float)(now - m_frost_anchor_at);
        m_frost_anchor_at = now;
        m_frost_anchor    = cabin;
    }
    m_frost_sample        = cabin;
    m_frost_sample_last   = now;
    m_frost_sample_epoch  = (wall >= SOVS_CLOCK_MIN_EPOCH) ? (long)wall : 0;
    m_frost_have_sample   = true;
    m_frost_wake_until    = 0;
    m_frost_fails         = 0;
    ESP_LOGD(TAG, "Frost protection: cabin %.1f C (cooling %.2f C/h)", cabin, m_frost_rate);
}

void OvmsVehicleVWeGolfSovs::FrostHeat(int now, time_t wall) {
    if (CmdBusy()) { FrostSchedule(now, wall, 15); return; }
    if (IgnitionOn()) { FrostSchedule(now, wall, 10 * 60); return; }   // refused until it is off
    int   minsoc = CfgInt("frost_minsoc", SOVS_FROST_MINSOC_DEF, 0, 100);
    float soc    = StandardMetrics.ms_v_bat_soc->AsFloat();
    if (minsoc > 0 && !PluggedIn() && soc > 0.0F && soc < (float)minsoc) {
        m_frost_state = "lowsoc";
        char msg[96];
        snprintf(msg, sizeof(msg), "Frost protection: cabin %.0f °C, but SOC %.0f%% is too low to heat",
                 m_frost_sample, soc);
        FrostAlert(now, msg);
        FrostSchedule(now, wall, 60 * 60);
        return;
    }
    WakeVerdict wake = AutoWakeBlocked();
    if (wake == WAKE_TOO_SOON) { FrostSchedule(now, wall, 5); return; }   // reading stays fresh
    if (wake == WAKE_DAY_LIMIT) {
        m_frost_state = "limit";
        WakeLimitResult(OP_CLIMATE);
        FrostAlert(now, "Frost protection: cabin below the limit, but the daily wake-up limit is reached");
        FrostSchedule(now, wall, 60 * 60);
        return;
    }
    int dur = CfgInt("frost_dur", SOVS_FROST_DUR_DEF, 1, SOVS_CC_DUR_MAX_MIN);
    ESP_LOGI(TAG, "Frost protection: cabin %.1f C at or below %.1f C, heating for %d min",
             m_frost_sample, m_frost_thr, dur);
    if (ClimateControl(true, FROST) != Success) {
        FrostSchedule(now, wall, 10 * 60);
        return;
    }
    m_frost_state = "heat";
    if (!m_frost_heat_notified) {
        m_frost_heat_notified = true;
        char msg[96];
        snprintf(msg, sizeof(msg), "Frost protection: cabin %.0f °C, heating for %d min",
                 m_frost_sample, dur);
        MyNotify.NotifyString("info", "xvg.climate", msg);
    }
    // Look again once the run is over and the cabin has had time to settle.
    FrostSchedule(now, wall, dur * 60 + SOVS_FROST_AFTER_HEAT_S);
}

void OvmsVehicleVWeGolfSovs::FrostDecide(int now, time_t wall) {
    float margin = m_frost_sample - m_frost_thr;
    bool parked = !Driving();
    bool heating = StandardMetrics.ms_v_env_hvac->AsBool() || m_run.active;
    if (margin <= 0.0F && parked && !heating) {
        FrostHeat(now, wall);
        return;
    }
    m_frost_state = (m_run.active && m_run.origin == FROST) ? "heat" : "watch";
    float outside = m_frost_have_outside ? m_frost_outside : -100.0F;
    FrostSchedule(now, wall, heating || !parked ? SOVS_FROST_AFTER_HEAT_S
                                                : FrostInterval(margin, m_frost_rate, outside));
}

void OvmsVehicleVWeGolfSovs::FrostTick(int now, time_t wall) {
    if (!CfgBool("frost_on", false)) {
        if (m_frost_active) {
            ESP_LOGI(TAG, "Frost protection: off");
            m_frost_active = false;
        }
        m_frost_state = "off";
        PublishFrost();
        return;
    }
    m_frost_thr = (float)CfgInt("frost_temp", SOVS_FROST_TEMP_DEF, -10, 15);
    if (!m_frost_active) {
        ESP_LOGI(TAG, "Frost protection: on (heat at %.0f C)", m_frost_thr);
        m_frost_active        = true;
        m_frost_heat_notified = false;
        m_frost_wake_until    = 0;
        m_frost_state         = "watch";
        FrostSchedule(now, wall, 0);   // a reading right away
    }

    // A reading whenever the car sends one, at most once a minute.
    unsigned rx = m_frost_cabin_rx;
    if (rx != m_frost_cabin_seen) {
        m_frost_cabin_seen = rx;
        if (m_frost_wake_until || !m_frost_have_sample || now - m_frost_sample_last >= 60) {
            bool waited = (m_frost_wake_until != 0);
            FrostSample(now, wall);
            if (waited || !Driving()) FrostDecide(now, wall);
        }
    }

    if (m_frost_wake_until) {
        if (now < m_frost_wake_until) { PublishFrost(); return; }
        m_frost_wake_until = 0;
        m_frost_fails++;
        m_frost_state = "watch";
        ESP_LOGW(TAG, "Frost protection: no cabin temperature after the wake-up (%d)", m_frost_fails);
        if (m_frost_fails == 3)
            FrostAlert(now, "Frost protection: the car sends no cabin temperature after a wake-up");
        FrostSchedule(now, wall, SOVS_FROST_MIN_S);
    }

    if (now < m_frost_next_at || Driving()) { PublishFrost(); return; }

    // The reading is still fresh (just taken, waiting for the wake budget): decide on it.
    if (m_frost_have_sample && now - m_frost_sample_last <= SOVS_FROST_FRESH_S) {
        FrostDecide(now, wall);
        PublishFrost();
        return;
    }
    if (CmdBusy()) { PublishFrost(); return; }

    // Bus already awake: the next cabin frame is the reading.
    if (now - m_frost_kcan_rx_at < SOVS_FROST_BUS_IDLE_S) {
        m_frost_wake_until = now + SOVS_FROST_WAIT_S;
        m_frost_state = "measure";
        PublishFrost();
        return;
    }

    // Our own wake-up.
    int max_day = CfgInt("frost_max_day", SOVS_FROST_MAX_DAY_DEF, 1, SOVS_FROST_LOG_SIZE);
    WakeVerdict wake = AutoWakeBlocked();
    if (wake == WAKE_TOO_SOON) { PublishFrost(); return; }
    if (wake == WAKE_DAY_LIMIT || FrostWakesInDay(now) >= max_day) {
        m_frost_state = "limit";
        FrostAlert(now, "Frost protection: daily wake-up limit reached, no measurement for now");
        FrostSchedule(now, wall, 60 * 60);
        PublishFrost();
        return;
    }

    // 12V battery low: a bare wake-up would only drain it further. Start the
    // climate instead: the HV system comes up and the DC/DC charges the 12V
    // battery, and the cabin reading arrives while it runs (Marius, 2026-12-16).
    float v12 = Frost12V();
    float min12 = CfgInt("frost_min12v", SOVS_FROST_MIN12V_DEF, 0, 150) * 0.1F;
    if (v12 > 5.0F && v12 <= min12) {
        int   minsoc = CfgInt("frost_minsoc", SOVS_FROST_MINSOC_DEF, 0, 100);
        float soc    = StandardMetrics.ms_v_bat_soc->AsFloat();
        char msg[112];
        if (minsoc > 0 && !PluggedIn() && soc > 0.0F && soc < (float)minsoc) {
            m_frost_state = "low12v";
            snprintf(msg, sizeof(msg),
                     "Frost protection paused: 12V battery at %.1f V and SOC %.0f%% too low for the climate",
                     v12, soc);
            FrostAlert(now, msg);
            FrostSchedule(now, wall, 2 * 3600);
            PublishFrost();
            return;
        }
        FrostLogWake(now);
        int dur = CfgInt("frost_dur", SOVS_FROST_DUR_DEF, 1, SOVS_CC_DUR_MAX_MIN);
        ESP_LOGI(TAG, "Frost protection: 12V at %.1f V, starting the climate instead of a bare wake-up", v12);
        if (ClimateControl(true, FROST) != Success) {
            FrostSchedule(now, wall, SOVS_FROST_MIN_S);
            PublishFrost();
            return;
        }
        m_frost_state = "heat";
        snprintf(msg, sizeof(msg), "Frost protection: 12V battery at %.1f V, running the climate for %d min to charge it",
                 v12, dur);
        MyNotify.NotifyString("info", "xvg.climate", msg);
        FrostSchedule(now, wall, dur * 60 + SOVS_FROST_AFTER_HEAT_S);
        PublishFrost();
        return;
    }

    ESP_LOGI(TAG, "Frost protection: waking the car to read the cabin temperature");
    WakeNote();
    FrostLogWake(now);
    m_frost_state = "measure";
    if (!OvmsVehicleVWeGolf::WakeKcanBus()) {
        m_frost_fails++;
        FrostSchedule(now, wall, SOVS_FROST_MIN_S);
    } else {
        m_frost_wake_until = now + SOVS_FROST_WAIT_S;
    }
    PublishFrost();
}

void OvmsVehicleVWeGolfSovs::PublishFrost() {
    if (!m_ms_frost) return;
    char buf[96];
    if (m_frost_state == "off") {
        snprintf(buf, sizeof(buf), "off|%d|off||0|0", CfgInt("frost_temp", SOVS_FROST_TEMP_DEF, -10, 15));
    } else {
        char cabin[12] = "";
        if (m_frost_have_sample) snprintf(cabin, sizeof(cabin), "%.1f", m_frost_sample);
        snprintf(buf, sizeof(buf), "on|%.0f|%s|%s|%ld|%ld", m_frost_thr, m_frost_state.c_str(), cabin,
                 m_frost_sample_epoch, m_frost_next_epoch);
    }
    if (m_ms_frost->AsString() != buf) m_ms_frost->SetValue(buf);
}
