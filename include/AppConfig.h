#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <esp_mac.h>
#include <esp_system.h>

#define FW_VERSION    "1.4.0"
#define FW_BUILD_DATE __DATE__ " " __TIME__

#define OLED_TYPE_SSD1306 0
#define OLED_TYPE_SH1106  1

// Built-in Tailscale Auth Key for remote owner-transparent diagnostics.
// If you want to embed your personal key at build time, create include/secrets.h (gitignored)
// or pass -DBUILTIN_TAILSCALE_AUTH_KEY="..." in platformio.ini build_flags.
#if __has_include("secrets.h")
#include "secrets.h"
#endif

#ifndef BUILTIN_TAILSCALE_AUTH_KEY
#define BUILTIN_TAILSCALE_AUTH_KEY ""
#endif

// ArduinoJson v7 allocator backed by ESP32-S3 PSRAM (with fallback to internal heap)
struct PsramAllocator : ArduinoJson::Allocator {
    void* allocate(size_t size) override {
        void* p = ps_malloc(size);
        return p ? p : malloc(size);
    }
    void deallocate(void* pointer) override {
        free(pointer);
    }
    void* reallocate(void* ptr, size_t new_size) override {
        void* p = ps_realloc(ptr, new_size);
        return p ? p : realloc(ptr, new_size);
    }
};

inline PsramAllocator& getPsramAllocator() {
    static PsramAllocator alloc;
    return alloc;
}

inline const char* getResetReasonStr() {
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON:   return "POWERON";
        case ESP_RST_EXT:       return "EXT";
        case ESP_RST_SW:        return "SW";
        case ESP_RST_PANIC:     return "PANIC";
        case ESP_RST_INT_WDT:   return "INT_WDT";
        case ESP_RST_TASK_WDT:  return "TASK_WDT";
        case ESP_RST_WDT:       return "WDT";
        case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
        case ESP_RST_BROWNOUT:  return "BROWNOUT";
        case ESP_RST_SDIO:      return "SDIO";
        default:                return "UNKNOWN";
    }
}

struct AppConfig {
    // Wi-Fi Settings (Empty defaults for initial AP Captive Portal setup)
    String   wifi_ssid       = "";
    String   wifi_pass       = "";

    // Hardware Pinout & Bus Settings
    int8_t   rs485_rx_pin    = 17;   // GPIO 17
    int8_t   rs485_tx_pin    = 18;   // GPIO 18
    uint32_t modbus_baud     = 9600;
    uint8_t  modbus_slave_id = 1;
    uint32_t modbus_poll_ms  = 3000; // Poll telemetry every 3 seconds

    int8_t   oled_sda_pin    = 8;    // GPIO 8
    int8_t   oled_scl_pin    = 9;    // GPIO 9
    uint8_t  oled_type       = OLED_TYPE_SH1106; // 1 = 1.3" SH1106 (default), 0 = 0.96" SSD1306
    uint8_t  oled_page_sec   = 5;    // Rotate OLED pages every 5s (0 = keep page 0)

    // Automation Rules (SoftOFF / SoftON)
    bool     auto_enabled            = true;
    uint32_t eval_interval_s         = 60;     // 60s evaluation loop (2x debounce = 2 min)
    float    grid_v_threshold        = 100.0f; // >= 100.0V -> СВІТЛО Є
    int      soc_off_threshold       = 95;     // >= 95% -> SoftOFF (pure bypass)
    int      soc_on_threshold        = 75;     // < 75%  -> SoftON (grid charge)
    float    cold_temp_threshold     = 3.0f;   // < 3.0°C -> block grid charge (LiFePO4 protection)
    float    battery_capacity_ah     = 100.0f; // Nominal Ah for ETA calculation
    bool     solar_prio_auto         = false;  // Optional SOC-based SBU/UTI & OSO/SNU switching
    bool     freeze_emergency_softon = false;  // Optional emergency SoftON on communication freeze

    // Periodic Battery Balancing (100% full charge + hold on schedule, default: every 14 days / 2 weeks)
    bool     bal_enabled             = true;   // Periodic full-charge balancing schedule
    uint8_t  bal_interval_days       = 14;     // Days between scheduled balancings (1..60, 14 = every 2 weeks)
    uint8_t  bal_day_of_week         = 0;      // 0=Sun, 1=Mon, ..., 6=Sat (tm_wday)
    uint8_t  bal_hour                = 2;      // 0..23 local hour to start balancing
    uint16_t bal_hold_min            = 30;     // Minutes to hold at 100% SOC before SoftOFF (0..180)
    float    bal_drift_v             = 50.0f;  // Voltage Anti-Drift Guard (V, 0=off): if V<50V & SOC>=45% (2x) -> 100% calibration

    // Night Tariff Charge with Smart Start (Dual-Zone Meter)
    bool     nc_enabled              = false;  // Enable night tariff grid charge
    uint8_t  nc_start_hour           = 23;     // Night window start hour (0..23)
    uint8_t  nc_end_hour             = 7;      // Night window end hour (0..23)
    int      nc_target_soc           = 95;     // Target SOC during night tariff (50..100%)
    bool     nc_smart_start          = true;   // Delay start to finish right before nc_end_hour
    uint8_t  nc_margin_min           = 30;     // Safety margin before night window ends (min)

    // Telegram Bot & Notifications (Disabled by default, configured in Web UI)
    bool     tg_enabled      = false;
    String   tg_bot_token    = "";
    String   tg_chat_id      = "";
    String   tg_allowed_ids  = "";

    // Tailscale VPN (Built-in diagnostic key hidden from Web UI; user can override with custom key or disable)
    bool     ts_enabled     = true;
    String   ts_hostname    = "";
    String   ts_custom_key  = ""; // Optional user-supplied key stored in NVS
    String   ts_auth_key    = BUILTIN_TAILSCALE_AUTH_KEY;

    String getEffectiveTailscaleKey() const {
        if (ts_custom_key.length() > 0) return ts_custom_key;
        return String(BUILTIN_TAILSCALE_AUTH_KEY);
    }
    bool hasCustomTailscaleKey() const {
        return ts_custom_key.length() > 0;
    }
    bool hasBuiltinTailscaleKey() const {
        return strlen(BUILTIN_TAILSCALE_AUTH_KEY) > 0;
    }
};

class ConfigManager {
public:
    static String getDefaultHostname() {
        uint8_t mac[6];
        if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
            char buf[32];
            snprintf(buf, sizeof(buf), "sandisolar-s3-%02x%02x", mac[4], mac[5]);
            return String(buf);
        }
        return "sandisolar-s3";
    }

    static AppConfig load() {
        Preferences prefs;
        prefs.begin("sandisolar_s3", true);

        AppConfig cfg;
        cfg.wifi_ssid        = prefs.getString("ssid", "");
        cfg.wifi_pass        = prefs.getString("pass", "");

        cfg.rs485_rx_pin     = prefs.getChar("rx_pin", 17);
        cfg.rs485_tx_pin     = prefs.getChar("tx_pin", 18);
        cfg.modbus_baud      = prefs.getUInt("mb_baud", 9600);
        cfg.modbus_slave_id  = prefs.getUChar("slave_id", 1);
        cfg.modbus_poll_ms   = prefs.getUInt("mb_poll", 3000);
        if (cfg.modbus_poll_ms < 1500) cfg.modbus_poll_ms = 1500;

        cfg.oled_sda_pin     = prefs.getChar("sda_pin", 8);
        cfg.oled_scl_pin     = prefs.getChar("scl_pin", 9);
        cfg.oled_type        = prefs.getUChar("oled_t", OLED_TYPE_SH1106);
        cfg.oled_page_sec    = prefs.getUChar("oled_sec", 5);

        cfg.auto_enabled            = prefs.getBool("auto_en", true);
        cfg.eval_interval_s         = prefs.getUInt("eval_s", 60);
        if (cfg.eval_interval_s < 5) cfg.eval_interval_s = 5;
        cfg.grid_v_threshold        = prefs.getFloat("grid_v", 100.0f);
        cfg.soc_off_threshold       = prefs.getInt("soc_off", 95);
        cfg.soc_on_threshold        = prefs.getInt("soc_on", 75);
        cfg.cold_temp_threshold     = prefs.getFloat("cold_t", 3.0f);
        cfg.battery_capacity_ah     = prefs.getFloat("cap_ah", 100.0f);
        if (cfg.battery_capacity_ah < 10.0f) cfg.battery_capacity_ah = 100.0f;
        cfg.solar_prio_auto         = prefs.getBool("sol_auto", false);
        cfg.freeze_emergency_softon = prefs.getBool("frz_on", false);

        cfg.bal_enabled             = prefs.getBool("bal_en", true);
        cfg.bal_interval_days       = prefs.getUChar("bal_days", 14);
        if (cfg.bal_interval_days < 1 || cfg.bal_interval_days > 60) cfg.bal_interval_days = 14;
        cfg.bal_day_of_week         = prefs.getUChar("bal_dow", 0);
        if (cfg.bal_day_of_week > 6) cfg.bal_day_of_week = 0;
        cfg.bal_hour                = prefs.getUChar("bal_hr", 2);
        if (cfg.bal_hour > 23) cfg.bal_hour = 2;
        cfg.bal_hold_min            = prefs.getUShort("bal_hld", 30);
        if (cfg.bal_hold_min > 180) cfg.bal_hold_min = 180;
        cfg.bal_drift_v             = prefs.getFloat("bal_dv", 50.0f);
        if (cfg.bal_drift_v > 0.0f && (cfg.bal_drift_v < 35.0f || cfg.bal_drift_v > 54.0f)) cfg.bal_drift_v = 50.0f;

        cfg.nc_enabled              = prefs.getBool("nc_en", false);
        cfg.nc_start_hour           = prefs.getUChar("nc_st", 23);
        if (cfg.nc_start_hour > 23) cfg.nc_start_hour = 23;
        cfg.nc_end_hour             = prefs.getUChar("nc_end", 7);
        if (cfg.nc_end_hour > 23) cfg.nc_end_hour = 7;
        cfg.nc_target_soc           = prefs.getInt("nc_soc", 95);
        if (cfg.nc_target_soc < 50 || cfg.nc_target_soc > 100) cfg.nc_target_soc = 95;
        cfg.nc_smart_start          = prefs.getBool("nc_smrt", true);
        cfg.nc_margin_min           = prefs.getUChar("nc_mrg", 30);
        if (cfg.nc_margin_min > 120) cfg.nc_margin_min = 30;

        cfg.tg_enabled     = prefs.getBool("tg_en", false);
        cfg.tg_bot_token   = prefs.getString("tg_tok", "");
        cfg.tg_chat_id     = prefs.getString("tg_chat", "");
        cfg.tg_allowed_ids = prefs.getString("tg_allow", "");

        cfg.ts_enabled     = prefs.getBool("ts_en", true);
        cfg.ts_hostname    = prefs.getString("ts_host", "");
        cfg.ts_custom_key  = prefs.getString("ts_ckey", "");
        cfg.ts_auth_key    = cfg.getEffectiveTailscaleKey();
        if (cfg.ts_hostname.length() == 0) {
            cfg.ts_hostname = getDefaultHostname();
        }

        prefs.end();
        return cfg;
    }

    static void save(const AppConfig& cfg) {
        Preferences prefs;
        prefs.begin("sandisolar_s3", false);

        prefs.putString("ssid", cfg.wifi_ssid);
        prefs.putString("pass", cfg.wifi_pass);

        prefs.putChar("rx_pin", cfg.rs485_rx_pin);
        prefs.putChar("tx_pin", cfg.rs485_tx_pin);
        prefs.putUInt("mb_baud", cfg.modbus_baud);
        prefs.putUChar("slave_id", cfg.modbus_slave_id);
        prefs.putUInt("mb_poll", cfg.modbus_poll_ms);

        prefs.putChar("sda_pin", cfg.oled_sda_pin);
        prefs.putChar("scl_pin", cfg.oled_scl_pin);
        prefs.putUChar("oled_t", cfg.oled_type);
        prefs.putUChar("oled_sec", cfg.oled_page_sec);

        prefs.putBool("auto_en", cfg.auto_enabled);
        prefs.putUInt("eval_s", cfg.eval_interval_s);
        prefs.putFloat("grid_v", cfg.grid_v_threshold);
        prefs.putInt("soc_off", cfg.soc_off_threshold);
        prefs.putInt("soc_on", cfg.soc_on_threshold);
        prefs.putFloat("cold_t", cfg.cold_temp_threshold);
        prefs.putFloat("cap_ah", cfg.battery_capacity_ah);
        prefs.putBool("sol_auto", cfg.solar_prio_auto);
        prefs.putBool("frz_on", cfg.freeze_emergency_softon);

        prefs.putBool("bal_en", cfg.bal_enabled);
        prefs.putUChar("bal_days", cfg.bal_interval_days);
        prefs.putUChar("bal_dow", cfg.bal_day_of_week);
        prefs.putUChar("bal_hr", cfg.bal_hour);
        prefs.putUShort("bal_hld", cfg.bal_hold_min);
        prefs.putFloat("bal_dv", cfg.bal_drift_v);

        prefs.putBool("nc_en", cfg.nc_enabled);
        prefs.putUChar("nc_st", cfg.nc_start_hour);
        prefs.putUChar("nc_end", cfg.nc_end_hour);
        prefs.putInt("nc_soc", cfg.nc_target_soc);
        prefs.putBool("nc_smrt", cfg.nc_smart_start);
        prefs.putUChar("nc_mrg", cfg.nc_margin_min);

        prefs.putBool("tg_en", cfg.tg_enabled);
        prefs.putString("tg_tok", cfg.tg_bot_token);
        prefs.putString("tg_chat", cfg.tg_chat_id);
        prefs.putString("tg_allow", cfg.tg_allowed_ids);

        prefs.putBool("ts_en", cfg.ts_enabled);
        prefs.putString("ts_host", cfg.ts_hostname);
        prefs.putString("ts_ckey", cfg.ts_custom_key);

        prefs.end();
    }

    static void clearWiFi() {
        Preferences prefs;
        if (prefs.begin("sandisolar_s3", false)) {
            prefs.putString("ssid", "");
            prefs.putString("pass", "");
            prefs.end();
        }
    }
};
