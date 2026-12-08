/*
;    Project:       SOVS-firmware
;    Subproject:    SOVS layer: board bus mapping, extra metrics, reminders
;
;    Things the official e-Golf module has nothing for:
;      * the comfort bus on this board's can1 (see SovsKcanAlias),
;      * xvg.b.energy / xvg.b.capacity / v.b.soh / v.c.kwh from the pack's
;        energy content (0x5CA),
;      * xvg.b.12v / v.b.12v.current from the car's DC/DC frame (0x3B1),
;      * v.e.handbrake from 0x3DC,
;      * v.e.locked from the door locks when 0x583 has no locking mode (this car),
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

static void Notify(const char* type, const char* subtype, const char* text) {
    MyNotify.NotifyString(type, subtype, text);
}

// ---------------------------------------------------------------------------
// Init
// ---------------------------------------------------------------------------
void OvmsVehicleVWeGolfSovs::ExtrasInit() {
    m_ms_b_energy   = InitFloat("xvg.b.energy");
    m_ms_b_capacity = InitFloat("xvg.b.capacity");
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
    OvmsVehicleVWeGolf::IncomingFrameCan3(p_frame);

    if (p_frame->FIR.B.FF != CAN_frame_std) return;
    const uint8_t* d = p_frame->data.u8;
    switch (p_frame->MsgID) {
        case 0x5CA: {  // HV battery energy content, 11 bit, 50 Wh per step
            if ((d[2] & 0x7F) == 0x7F) break;   // start-up sentinel
            uint16_t raw = ((uint16_t)(d[1] & 0xF0) >> 4) | ((uint16_t)(d[2] & 0x7F) << 4);
            float soe = (float)raw * 50.0F / 1000.0F;
            m_soe = soe;
            m_ms_b_energy->SetValue(soe);
            float soc = StandardMetrics.ms_v_bat_soc->AsFloat();
            if (soc >= SOVS_CAP_MIN_SOC && soc <= 100.0F && soe > 1.0F) {
                float cap = soe * 100.0F / soc;
                m_cap_est = (m_cap_est <= 0.0F) ? cap : (m_cap_est * 0.98F + cap * 0.02F);
                m_ms_b_capacity->SetValue(roundf(m_cap_est * 10.0F) / 10.0F);
                float nominal = (float)MyConfig.GetParamValueInt("xvg", "bat_nominal",
                                                                 SOVS_BAT_NOMINAL_DEF) / 10.0F;
                if (nominal > 5.0F) {
                    float soh = m_cap_est * 100.0F / nominal;
                    if (soh > 100.0F) soh = 100.0F;
                    SOVS_STD_SET(ms_v_bat_soh, roundf(soh));
                }
            }
            break;
        }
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
