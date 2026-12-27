/*
;    Project:       SOVS-firmware
;    Subproject:    SOVS layer: board bus mapping, extra metrics, reminders
;
;    Things the official e-Golf module has nothing for:
;      * the comfort bus on this board's can1 (see SovsKcanAlias),
;      * xvg.b.energy / xvg.b.capacity / v.c.kwh from the pack's energy
;        content (0x5CA),
;      * v.b.soh from the pack's full energy (0x5CA), over weeks,
;      * xvg.b.12v / v.b.12v.current from the car's DC/DC frame (0x3B1),
;      * v.e.handbrake from 0x3DC,
;      * v.e.locked from the door locks when 0x583 has no locking mode (this car),
;      * charge power / current from the BMS frame 0x191 on FCAN (can2), with the
;        current at the wall estimated from the power (see SOVS_AC_*),
;      * v.d.cp from the plug status in 0x594 (the official code only sees a cable
;        while the car asks for charge power),
;      * xvg.m.localtime (the module's clock, for the app),
;      * reminders: car left unlocked, cable in but not charging, window left open.
;    The official decoder always runs first and is left as it is.
*/

#include "vehicle_vwegolf_sovs.h"

#include <cmath>
#include <cstdio>
#include <map>
#include <memory>

#ifndef VWEGOLF_NATIVE_TEST
#include "ovms_config.h"
#include "ovms_notify.h"
#include "pcp.h"
#endif

#undef TAG
#define TAG "v-vwegolf-sovs"

// ---------------------------------------------------------------------------
// Comfort bus on this board
// ---------------------------------------------------------------------------
SovsKcanAlias::SovsKcanAlias() {
#ifndef VWEGOLF_NATIVE_TEST
    int bus = MyConfig.GetParamValueInt("xvg", "kcan_bus", 1);
    if (bus < 1 || bus > 2) return;   // 3 (or nonsense): as official OVMS has it
    char name[8];
    snprintf(name, sizeof(name), "can%d", bus);
    pcp* dev = MyPcpApp.FindDeviceByName(name);
    if (!dev) {
        ESP_LOGE(TAG, "Comfort bus %s not found: the car will not be seen", name);
        return;
    }
    // From here on a lookup of "can3" gives this board's comfort bus. (The bus
    // table of the poller keeps what it found first, so this must be in place
    // before any vehicle registers can3: it is, the name is set on every load.)
    MyPcpApp.m_map["can3"] = dev;
    ESP_LOGI(TAG, "Comfort bus: official code's can3 is %s on this board", name);
#endif
}

// ---------------------------------------------------------------------------
// Helpers for what upstream's host-test mock does not have
// ---------------------------------------------------------------------------
static OvmsMetricFloat* InitFloat(const char* name) {
#ifdef VWEGOLF_NATIVE_TEST
    static std::map<std::string, std::unique_ptr<OvmsMetricFloat>> registry;
    auto& slot = registry[name];
    if (!slot) slot.reset(new OvmsMetricFloat(name));
    slot->SetValue(0);
    return slot.get();
#else
    return MyMetrics.InitFloat(name, SM_STALE_NONE, 0);
#endif
}

// Standard metrics missing from the mock are only written on the module.
#ifdef VWEGOLF_NATIVE_TEST
#define SOVS_STD_SET(metric, ...) do {} while (0)
#else
#define SOVS_STD_SET(metric, ...) StandardMetrics.metric->SetValue(__VA_ARGS__)
#endif

static bool SohPlausible(float value, float nominal) {
    if (nominal <= 0.0F) return false;
    float soh = value * 100.0F / nominal;
    return soh >= SOVS_SOH_MIN && soh <= SOVS_SOH_MAX;
}

static void Notify(const char* type, const char* subtype, const char* text) {
    MyNotify.NotifyString(type, subtype, text);
}

// ---------------------------------------------------------------------------
// Init
// ---------------------------------------------------------------------------
void OvmsVehicleVWeGolfSovs::ExtrasInit() {
    m_ms_b_energy   = InitFloat("xvg.b.energy");
    m_ms_b_capacity = InitFloat("xvg.b.capacity");
    m_ms_b_cap_kwh  = InitFloat("xvg.b.cap.kwh");
    m_ms_b_cap_avg  = InitFloat("xvg.b.cap.avg");
    m_ms_b_temp_avg = InitFloat("xvg.b.temp.avg");
    m_ms_b_12v      = InitFloat("xvg.b.12v");
    m_ms_localtime  = MyMetrics.InitString("xvg.m.localtime", SM_STALE_NONE, "");
    // The official module's own door lock metrics (see LockFromDoors).
    static const char* const door_lock[4] = {"xvg.v.d.lock.fl", "xvg.v.d.lock.fr",
                                             "xvg.v.d.lock.rl", "xvg.v.d.lock.rr"};
    for (int i = 0; i < 4; i++)
        m_ms_door_lock[i] = MyMetrics.InitBool(door_lock[i], SM_STALE_HIGH, false);
    // ...and its window positions (% open, -1 = not seen), for the window reminder.
    static const char* const window[4] = {"xvg.v.d.window.fl", "xvg.v.d.window.fr",
                                          "xvg.v.d.window.rl", "xvg.v.d.window.rr"};
    for (int i = 0; i < 4; i++)
        m_ms_window[i] = MyMetrics.InitInt(window[i], SM_STALE_HIGH, -1, Percentage);
    m_ms_c_plug       = MyMetrics.InitInt("xvg.c.plug", SM_STALE_HIGH, 0);
    m_ms_c_dc_current = InitFloat("xvg.c.dc.current");

    // FCAN for 0x191 (listen-only, never sends). Not when the comfort bus itself
    // is can2 (xvg kcan_bus 2).
    if (CfgBool("fcan", true) && CfgInt("kcan_bus", 1, 1, 3) != 2)
        RegisterCanBus(2, CAN_MODE_LISTEN, CAN_SPEED_500KBPS);

    // Smoothed full energy behind the SOH, from an earlier run.
    m_soh_kwh  = (float)MyConfig.GetParamValueInt("xvg", "soh_wh", 0) / 1000.0F;
    m_soh_time = (time_t)MyConfig.GetParamValueInt("xvg", "soh_time", 0);
    if (m_soh_kwh < 5.0F || m_soh_kwh > 40.0F || m_soh_time < SOVS_CLOCK_MIN_EPOCH) {
        m_soh_kwh  = 0.0F;
        m_soh_time = 0;
    }
    PublishSoh();

    // Capacity estimate saved by an earlier run (Wh).
    int wh = MyConfig.GetParamValueInt("xvg", "cap_est", 0);
    if (wh > 5000 && wh < 40000) {
        m_cap_est = m_cap_saved = (float)wh / 1000.0F;
        m_ms_b_capacity->SetValue(roundf(m_cap_est * 10.0F) / 10.0F);
    }
}

// ---------------------------------------------------------------------------
// Extra decoding (CAN RX task: metrics and plain values only, no flash writes)
// ---------------------------------------------------------------------------
void OvmsVehicleVWeGolfSovs::IncomingFrameCan3(CAN_frame_t* p_frame) {
    FrostFrame(p_frame);
    if (p_frame->FIR.B.FF == CAN_frame_std && p_frame->MsgID == 0x594) {
        // The official code takes "cable in" (v.d.cp) from the charge type in
        // d[5] bits 2-3, which is 0 as soon as the car stops asking for power: after
        // a charge is stopped the cable reads as gone. The plug status in d[6]
        // bits 4-5 (0 init, 1 no plug, 2 plug detected, 3 detected + locked) and
        // "grid connected" (d[5] bit 4) still see it. The official decoder gets a
        // copy with the charge type set to 3 ("cable in, no charge needed") then,
        // so it sets v.d.cp itself and the metric does not flap on every frame.
        //
        // The other way round, charge type 3 is NOT a cable on this car: it
        // follows the climate (2026-12-08: v.d.cp went yes/no with climate
        // on/off, cable out). With no cable seen from plug status / grid, 3 is
        // cleared to 0 when the plug status says "no plug" (1) or v.d.cp is
        // already off; otherwise (plug status 0 = init, cable last seen) it stands.
        CAN_frame_t f = *p_frame;
        bool in = CableIn594(f.data.u8);
        uint8_t type = (f.data.u8[5] >> 2) & 0x3;
        uint8_t plug = (f.data.u8[6] >> 4) & 0x3;
        m_ms_c_plug->SetValue((int)plug);
        bool charging = (f.data.u8[3] & 0x20) != 0;
        if (StandardMetrics.ms_v_env_hvac->AsBool() && !charging) {
            // Climate running, not charging: the charge type and "grid connected"
            // both follow the climate on this car (2026-12-16: still "plugged in"
            // with the climate on, cable out). Only the plug status decides then;
            // with plug status 0 (init) the last value stands.
            bool cable = plug >= 2 ||
                         (plug == 0 && StandardMetrics.ms_v_door_chargeport->AsBool());
            f.data.u8[5] = (uint8_t)((f.data.u8[5] & ~0x0C) | (cable ? 0x0C : 0x00));
        } else if (in && type == 0) {
            f.data.u8[5] |= 0x0C;
        } else if (type == 3 && !in &&
                   (plug == 1 || !StandardMetrics.ms_v_door_chargeport->AsBool())) {
            f.data.u8[5] &= (uint8_t)~0x0C;
        }
        OvmsVehicleVWeGolf::IncomingFrameCan3(&f);
        ChargeFromPack();
        return;
    }
    OvmsVehicleVWeGolf::IncomingFrameCan3(p_frame);

    if (p_frame->FIR.B.FF != CAN_frame_std) return;
    const uint8_t* d = p_frame->data.u8;
    switch (p_frame->MsgID) {
        case 0x191:    // in case a car has it on the comfort bus: decoded officially
            ChargeFromPack();
            break;
        case 0x5CA: {  // HV battery energy content, 11 bit, 50 Wh per step
            if ((d[2] & 0x7F) == 0x7F) break;   // start-up sentinel
            uint16_t raw = ((uint16_t)(d[1] & 0xF0) >> 4) | ((uint16_t)(d[2] & 0x7F) << 4);
            float soe = (float)raw * 50.0F / 1000.0F;
            m_soe = soe;
            m_ms_b_energy->SetValue(soe);
            // Full energy, 11 bit from bit 32, 50 Wh per step.
            float full = (float)((uint16_t)d[4] | ((uint16_t)(d[5] & 0x07) << 8)) * 50.0F / 1000.0F;
            m_ms_b_cap_kwh->SetValue(full);
            float nominal = (float)MyConfig.GetParamValueInt("xvg", "bat_nominal",
                                                             SOVS_BAT_NOMINAL_DEF) / 10.0F;
            float soc = StandardMetrics.ms_v_bat_soc->AsFloat();
            if (SohPlausible(full, nominal)) {
                m_cap_bms = true;
                m_cap_est = full;
                m_ms_b_capacity->SetValue(roundf(m_cap_est * 10.0F) / 10.0F);
                m_full = full;
                m_full_new = true;
            } else if (!m_cap_bms && soc >= SOVS_CAP_MIN_SOC && soc <= 100.0F && soe > 1.0F) {
                // Good enough for a charge time estimate, not for the SOH.
                float cap = soe * 100.0F / soc;
                m_cap_est = (m_cap_est <= 0.0F) ? cap : (m_cap_est * 0.98F + cap * 0.02F);
                m_ms_b_capacity->SetValue(roundf(m_cap_est * 10.0F) / 10.0F);
            }
            break;
        }
        case 0x59E:    // pack temperature: d[2] coldest sensor (v.b.temp), d[6] average
            if (p_frame->FIR.B.DLC < 7 || d[6] >= 0xFE) break;   // start-up sentinel
            m_temp_avg = (float)d[6] * 0.5F - 40.0F;
            m_temp_seen = true;
            m_ms_b_temp_avg->SetValue(m_temp_avg);
            break;
        case 0x3B1: {  // DC/DC: 12 V battery current and voltage
            uint16_t lv_i = ((uint16_t)(d[1] >> 4) & 0x0F) | ((uint16_t)(d[2] & 0x3F) << 4);
            (void)lv_i;
            SOVS_STD_SET(ms_v_bat_12v_current, (float)lv_i - 511.0F);
            m_ms_b_12v->SetValue((float)d[4] * 0.1F);
            break;
        }
        case 0x3DC: {  // gateway: electric parking brake, d[6] bits 5-7 (1 = applied)
            uint8_t epb = (d[6] >> 5) & 0x7;
            (void)epb;
            SOVS_STD_SET(ms_v_env_handbrake, epb == 1);
            break;
        }
        case 0x583:  // central locking: locking mode (not on this car), rear door locks
        case 0x3D0:  // driver's door lock
        case 0x3D1:  // passenger's door lock
            LockFromDoors(p_frame);
            break;
        default:
            break;
    }
}

// v.e.locked on a car whose 0x583 carries no locking mode. The official code
// needs the mode in d[7] bits 7:6 (0x80 locked / 0x40 unlocked) and every
// door's own lock bit. This car (2016) sends d[7] = 0x00 locked and unlocked
// alike (captures 2026-05; on the module 2026-12-07: all four xvg.v.d.lock.*
// "yes", v.e.locked "no"), so the official code never sets v.e.locked at all.
// As long as no frame has carried a mode, the four door lock bits, decoded by
// the official code just before, decide. Once a mode is seen the official
// value stands. Nothing is set before 0x583 and both front doors have reported
// (after a module start their lock metrics are still the default "no").
void OvmsVehicleVWeGolfSovs::LockFromDoors(const CAN_frame_t* p_frame) {
    if (p_frame->MsgID == 0x583) {
        uint8_t mode = p_frame->data.u8[7] & 0xC0;
        if (mode == 0x80 || mode == 0x40) m_lock_mode_sent = true;
        m_lock_seen |= 0x1;
    } else {
        if (p_frame->FIR.B.DLC < 5) return;   // as the official decoder
        m_lock_seen |= (p_frame->MsgID == 0x3D0) ? 0x2 : 0x4;
    }
    if (m_lock_mode_sent || m_lock_seen != 0x7) return;
    bool locked = true;
    for (OvmsMetricBool* door : m_ms_door_lock)
        locked = locked && door->AsBool();
    StandardMetrics.ms_v_env_locked->SetValue(locked);
}

// A cable in the inlet (0x594): grid connected, or the plug status says detected.
bool OvmsVehicleVWeGolfSovs::CableIn594(const uint8_t* d) {
    return (d[5] & 0x10) != 0 || ((d[6] >> 4) & 0x3) >= 2;
}

// FCAN. Only the BMS frame is used; everything else FCAN carries is read from the
// comfort bus by the official code (two sources for one metric would fight).
void OvmsVehicleVWeGolfSovs::IncomingFrameCan2(CAN_frame_t* p_frame) {
    if (p_frame->FIR.B.FF != CAN_frame_std || p_frame->MsgID != 0x191) return;
    Bms191(p_frame->data.u8);
    ChargeFromPack();
}

// v.b.soh and xvg.b.cap.avg from the smoothed full energy.
void OvmsVehicleVWeGolfSovs::PublishSoh() {
    float nominal = (float)MyConfig.GetParamValueInt("xvg", "bat_nominal",
                                                     SOVS_BAT_NOMINAL_DEF) / 10.0F;
    if (!SohPlausible(m_soh_kwh, nominal)) return;
    m_soh = roundf(m_soh_kwh * 100.0F / nominal);
    if (m_soh > 100.0F) m_soh = 100.0F;
    SOVS_STD_SET(ms_v_bat_soh, m_soh);
    m_ms_b_cap_avg->SetValue(roundf(m_soh_kwh * 100.0F) / 100.0F);
}

// A sample of the full energy into the smoothed value (see SOVS_SOH_*), and into
// the server's history together with the pack temperature:
//   XVG-LOG-SOH,1,<keep s>,<full kWh>,<average degC>,<SOC %>,<smoothed kWh>,<SOH %>
void OvmsVehicleVWeGolfSovs::SohTick(time_t wall) {
    if (!m_full_new) return;
    m_full_new = false;
    if (wall < SOVS_CLOCK_MIN_EPOCH) return;   // clock not set yet
    float full = m_full;
    if (m_soh_kwh <= 0.0F) {
        m_soh_kwh = full;
    } else {
        long dt = (long)(wall - m_soh_time);
        if (dt >= 0 && dt < SOVS_SOH_SAMPLE_S) return;
        if (dt < 0) dt = SOVS_SOH_SAMPLE_S;    // the clock was ahead: start again from here
        if (dt > SOVS_SOH_GAP_S) dt = SOVS_SOH_GAP_S;
        float tau = (float)CfgInt("soh_days", SOVS_SOH_DAYS_DEF, 1, 365) * 86400.0F;
        m_soh_kwh += (full - m_soh_kwh) * (1.0F - expf(-(float)dt / tau));
    }
    m_soh_time = wall;
    PublishSoh();

    char buf[120];
    snprintf(buf, sizeof(buf), "%d", (int)roundf(m_soh_kwh * 1000.0F));
    MyConfig.SetParamValue("xvg", "soh_wh", buf);
    snprintf(buf, sizeof(buf), "%ld", (long)wall);
    MyConfig.SetParamValue("xvg", "soh_time", buf);

    char temp[12] = "";
    if (m_temp_seen) snprintf(temp, sizeof(temp), "%.1f", m_temp_avg);
    snprintf(buf, sizeof(buf), "XVG-LOG-SOH,1,%d,%.2f,%s,%.1f,%.3f,%.0f", 2 * 365 * 86400, full, temp,
             StandardMetrics.ms_v_bat_soc->AsFloat(), m_soh_kwh, m_soh);
    Notify("data", "xvg.log.soh", buf);
}

// 0x191 exactly as the official decoder reads it on the comfort bus
// (OvmsVehicleVWeGolf::IncomingFrameCan3; that one cannot be called for an FCAN
// frame, it would count FCAN traffic as comfort bus activity).
void OvmsVehicleVWeGolfSovs::Bms191(const uint8_t* d) {
    if (d[2] == 0xFF) return;   // start-up sentinel
    // 12 bit, 1 A, raw value charge-positive -> output-positive (OVMS convention).
    uint16_t raw_i = ((uint16_t)(d[1] & 0xF0) >> 4) | ((uint16_t)d[2] << 4);
    float i = 2047.0F - (float)raw_i;
    // 12 bit, 0.25 V.
    uint16_t raw_u = (uint16_t)d[3] | ((uint16_t)(d[4] & 0x0F) << 8);
    float u = (float)raw_u * 0.25F;
    StandardMetrics.ms_v_bat_current->SetValue(i);
    StandardMetrics.ms_v_bat_voltage->SetValue(u);
    StandardMetrics.ms_v_bat_power->SetValue(u * i / 1000.0F);
}

// Charge metrics from the pack values while charging (v.c.inprogress is the
// official one, from 0x594). The official code zeroes power and current when a
// charge ends.
void OvmsVehicleVWeGolfSovs::ChargeFromPack() {
    if (!StandardMetrics.ms_v_charge_inprogress->AsBool()) {
        m_ms_c_dc_current->SetValue(0.0F);
        return;
    }
    float p = -StandardMetrics.ms_v_bat_power->AsFloat();      // into the pack, kW
    float i = -StandardMetrics.ms_v_bat_current->AsFloat();
    if (p < 0.0F) p = 0.0F;   // climate running on the cable can draw more than the charge
    if (i < 0.0F) i = 0.0F;
    float u_ac = (float)CfgInt("ac_voltage", SOVS_AC_VOLTAGE_DEF, 100, 400);
    float eff  = (float)CfgInt("ac_eff", SOVS_AC_EFF_DEF, 50, 100) / 100.0F;
    StandardMetrics.ms_v_charge_power->SetValue(p);
    StandardMetrics.ms_v_charge_voltage->SetValue(u_ac);
    StandardMetrics.ms_v_charge_current->SetValue(roundf(p * 1000.0F / (u_ac * eff) * 10.0F) / 10.0F);
    m_ms_c_dc_current->SetValue(i);
}

// ---------------------------------------------------------------------------
// 1 s tick
// ---------------------------------------------------------------------------
void OvmsVehicleVWeGolfSovs::ExtrasTick(int now) {
    // Energy added in this charge = rise of the pack's energy content since the
    // charge began. Kept after the charge ends, until the next one starts.
    bool charging = StandardMetrics.ms_v_charge_inprogress->AsBool();
    if (charging && !m_chg_active) {
        m_chg_active    = (m_soe > 0.0F);
        m_chg_soe_start = m_soe;
        m_chg_kwh       = 0.0F;
        SOVS_STD_SET(ms_v_charge_kwh, 0.0F);
    } else if (!charging) {
        m_chg_active = false;
    }
    if (m_chg_active) {
        float kwh = m_soe - m_chg_soe_start;
        if (kwh < 0.0F) kwh = 0.0F;
        if (kwh != m_chg_kwh) {
            m_chg_kwh = kwh;
            SOVS_STD_SET(ms_v_charge_kwh, kwh);
        }
    }

    // Save the capacity estimate now and then (flash wear: rarely, and only
    // when it moved).
    if (m_cap_est > 0.0F && fabsf(m_cap_est - m_cap_saved) >= SOVS_CAP_SAVE_DELTA &&
        now - m_cap_saved_at >= SOVS_CAP_SAVE_SECS) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%d", (int)(m_cap_est * 1000.0F));
        MyConfig.SetParamValue("xvg", "cap_est", buf);
        m_cap_saved    = m_cap_est;
        m_cap_saved_at = now;
    }

    SohTick(time(NULL));
    PublishLocalTime(time(NULL));
    CheckReminders(now);
}

// The module's local time (config vehicle timezone), once a minute, so the app
// can show which clock the module follows.
void OvmsVehicleVWeGolfSovs::PublishLocalTime(time_t wall) {
    struct tm lt;
    if (wall < SOVS_CLOCK_MIN_EPOCH || localtime_r(&wall, &lt) == NULL) return;  // clock not set
    if (lt.tm_min == m_clock_last_min) return;
    m_clock_last_min = lt.tm_min;
    char buf[40];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M %Z", &lt);
    m_ms_localtime->SetValue(buf);
}

// ---------------------------------------------------------------------------
// Reminders: one alert per occasion.
//   xvg warn_unlock_min  car switched off and unlocked this long (default 10)
//   xvg warn_plug_min    cable in, car off, not charging, battery not full and
//                        not held back by the charge plan (default 15)
//   xvg warn_window_min  car switched off and a window open this long (default 10)
// ---------------------------------------------------------------------------
void OvmsVehicleVWeGolfSovs::CheckReminders(int now) {
    bool on = StandardMetrics.ms_v_env_on->AsBool();
    char msg[80];

    int ul = CfgInt("warn_unlock_min", SOVS_WARN_UNLOCK_DEF, 0, 1440);
    bool unlocked = !on && !StandardMetrics.ms_v_env_locked->AsBool();
    if (!unlocked || ul <= 0) {
        m_warn_unlock_since = 0;
        m_warn_unlock_sent  = false;
    } else if (m_warn_unlock_since == 0) {
        m_warn_unlock_since = now;
    } else if (!m_warn_unlock_sent && now - m_warn_unlock_since >= ul * 60) {
        m_warn_unlock_sent = true;
        snprintf(msg, sizeof(msg), "The car has been left unlocked for %d min", ul);
        ESP_LOGW(TAG, "Reminder: %s", msg);
        Notify("alert", "xvg.lock", msg);
    }

    int   pm  = CfgInt("warn_plug_min", SOVS_WARN_PLUG_DEF, 0, 1440);
    float soc = StandardMetrics.ms_v_bat_soc->AsFloat();
    bool  plugged = PluggedIn();
    if (!plugged) m_warn_plug_sent = false;   // once per plug-in
    bool idle_plug = plugged && !on && pm > 0 &&
                     !StandardMetrics.ms_v_charge_inprogress->AsBool() &&
                     !m_plan_paused &&
                     soc > 0.0F && soc < SOVS_WARN_PLUG_SOC_MAX;
    if (!idle_plug) {
        m_warn_plug_since = 0;
    } else if (m_warn_plug_since == 0) {
        m_warn_plug_since = now;
    } else if (!m_warn_plug_sent && now - m_warn_plug_since >= pm * 60) {
        m_warn_plug_sent = true;
        snprintf(msg, sizeof(msg), "Plugged in but not charging (battery %.0f%%)", soc);
        ESP_LOGW(TAG, "Reminder: %s", msg);
        Notify("alert", "xvg.charge", msg);
    }

    // The door units report the window positions until the car sleeps; the
    // last value stands while it does.
    int  wm = CfgInt("warn_window_min", SOVS_WARN_WINDOW_DEF, 0, 1440);
    bool window_open = false;
    for (OvmsMetricInt* window : m_ms_window)
        window_open = window_open || window->AsFloat() > 0.0F;   // -1 = not seen
    if (on || !window_open || wm <= 0) {
        m_warn_window_since = 0;
        m_warn_window_sent  = false;
    } else if (m_warn_window_since == 0) {
        m_warn_window_since = now;
    } else if (!m_warn_window_sent && now - m_warn_window_since >= wm * 60) {
        m_warn_window_sent = true;
        snprintf(msg, sizeof(msg), "A window has been left open for %d min", wm);
        ESP_LOGW(TAG, "Reminder: %s", msg);
        Notify("alert", "xvg.window", msg);
    }
}
