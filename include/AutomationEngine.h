#pragma once

#include <Arduino.h>
#include <WiFi.h>
#include <time.h>
#include <math.h>
#include <vector>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include "AppConfig.h"
#include "SandisolarRegisters.h"
#include "SandisolarModbus.h"
#include "DebugLogger.h"

struct AutoEventLog {
    uint32_t timestamp_ms;
    String   wall_time;
    String   event_type;
    String   message;
};

class AutomationEngine {
public:
    AutomationEngine(SandisolarModbus& modbus, AppConfig& config)
        : m_modbus(modbus), m_config(config) {
        m_queueMutex = xSemaphoreCreateMutex();
        m_logMutex   = xSemaphoreCreateMutex();
    }

    void enqueueTelegram(const String& htmlMsg) {
        if (!m_config.tg_enabled || m_config.tg_bot_token.length() == 0) return;
        if (xSemaphoreTake(m_queueMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            // Deduplicate consecutive identical alert headers (first line) to prevent burst spam
            int nl = htmlMsg.indexOf('\n');
            String hdr = (nl > 0) ? htmlMsg.substring(0, nl) : htmlMsg;
            if (!m_tgOutbox.empty()) {
                int lastNl = m_tgOutbox.back().indexOf('\n');
                String lastHdr = (lastNl > 0) ? m_tgOutbox.back().substring(0, lastNl) : m_tgOutbox.back();
                if (hdr == lastHdr) {
                    m_tgOutbox.back() = htmlMsg; // Keep latest timestamp/details instead of piling duplicates
                    xSemaphoreGive(m_queueMutex);
                    return;
                }
            }
            if (m_tgOutbox.size() >= 12) {
                m_tgOutbox.erase(m_tgOutbox.begin());
            }
            m_tgOutbox.push_back(htmlMsg);
            xSemaphoreGive(m_queueMutex);
        }
    }

    bool popTelegramMessage(String& outMsg) {
        bool found = false;
        if (xSemaphoreTake(m_queueMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            if (!m_tgOutbox.empty()) {
                outMsg = m_tgOutbox.front();
                m_tgOutbox.erase(m_tgOutbox.begin());
                found = true;
            }
            xSemaphoreGive(m_queueMutex);
        }
        return found;
    }

    void notifyManualPowerSwitch(bool turnedOn) {
        m_prevRunningState = turnedOn;
        m_lastCmdErrTgMs   = 0;
    }

    void addEventLog(const String& eventType, const String& msg) {
        bool isNoisyStatus = (eventType == "trigger_inverter_off_skipped" ||
                              eventType == "trigger_inverter_on_skipped" ||
                              eventType == "trigger_inverter_off_blocked" ||
                              eventType == "trigger_inverter_off_blocked_bal" ||
                              eventType == "trigger_inverter_off_blocked_night");
        String wTime = DebugLogger::getFormattedTime();
        uint32_t nowMs = millis();

        if (xSemaphoreTake(m_logMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            // Avoid flooding DebugLogger & event history when eval_interval_s is short (e.g. 5s)
            if (isNoisyStatus && !m_eventLogs.empty() &&
                m_eventLogs.front().event_type == eventType &&
                (nowMs - m_eventLogs.front().timestamp_ms) < 120000UL) {
                m_eventLogs.front().wall_time = wTime;
                m_eventLogs.front().message   = msg;
                m_lastActionText = msg;
                m_lastEventType  = eventType;
                m_lastEventTime  = wTime;
                xSemaphoreGive(m_logMutex);
                return;
            }

            AutoEventLog item;
            item.timestamp_ms = nowMs;
            item.wall_time    = wTime;
            item.event_type   = eventType;
            item.message      = msg;
            m_eventLogs.insert(m_eventLogs.begin(), item);
            if (m_eventLogs.size() > 40) {
                m_eventLogs.pop_back();
            }
            m_lastActionText = msg;
            m_lastEventType  = eventType;
            m_lastEventTime  = wTime;
            xSemaphoreGive(m_logMutex);
        }
        DebugLogger::info("AUTO", "[" + eventType + "] " + msg);
    }

    std::vector<AutoEventLog> getEventLogs() const {
        std::vector<AutoEventLog> copy;
        if (xSemaphoreTake(m_logMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            copy = m_eventLogs;
            xSemaphoreGive(m_logMutex);
        }
        return copy;
    }

    String getLastAction() const { return m_lastActionText; }
    String getLastEventType() const { return m_lastEventType; }
    String getLastEventTime() const { return m_lastEventTime; }
    bool   isFrozen() const { return m_isFrozen; }
    int    getConsecutiveCount() const { return m_consecutiveCount; }
    String getStableStatus() const { return m_stableStatus; }
    bool   isColdBlocked() const { return m_coldBatteryAlertSent; }
    bool   isAutomationEnabled() const { return m_config.auto_enabled; }
    bool   isForceFullChargeActive() const { return m_forceFullCharge; }
    bool   isBalancingPending() const { return m_balPending; }
    void   triggerImmediateEval() { m_triggerImmediate = true; }
    String getForceFullSource() const { return m_forceFullSource; }
    String getBalanceStatusText() const { return m_balStatusText; }
    String getNightChargeState() const { return m_ncState; }
    String getNightChargeStatusText() const { return m_ncStatusText; }
    String getNightPlannedStartStr() const { return m_ncPlannedStart; }

    void deferBalancingUntilGrid(const String& source = "scheduled", const String& reason = "no_grid") {
        bool alreadyPending = m_balPending;
        m_forceFullCharge  = false;
        m_forceFullSource  = "";
        m_balHoldStartMs   = 0;
        m_balPending       = true;
        m_balPendingSource = source;
        m_balStatusText    = "⏳ Відкладено до появи світла (100% + " + String(m_config.bal_hold_min) + " хв)";
        m_triggerImmediate = true;
        saveBalancingStateToNvs();

        if (alreadyPending && reason == "no_grid") return;

        String srcLabel = (source != "manual")
            ? ("Планове балансування (раз на " + String(m_config.bal_interval_days) + " дн)")
            : "Примусовий заряд до 100%";
        String title = (reason == "outage_during")
            ? "БАЛАНСУВАННЯ ПРИЗУПИНЕНО (ЗНИКЛО СВІТЛО)"
            : (source == "drift_calib" ? "КАЛІБРУВАННЯ BMS ВІДКЛАДЕНО (НЕМАЄ СВІТЛА)"
                                       : "БАЛАНСУВАННЯ ВІДКЛАДЕНО (НЕМАЄ СВІТЛА)");
        String desc = (reason == "outage_during")
            ? (srcLabel + " перервано через відсутність мережі та перенесено.")
            : (source == "drift_calib" ? "Виявлено розкалібрування SOC BMS (низька напруга АКБ при високому SOC) — калібрувальний заряд поставлено в чергу."
                                       : (srcLabel + " поставлено в чергу — зараз відсутня міська мережа."));
        String evType = (reason == "outage_during") ? "bal_paused_outage"
                      : (source == "drift_calib" ? "bal_deferred_drift" : "bal_deferred_no_grid");

        addEventLog(evType, "⏳ " + title);
        enqueueTelegram("⏳ <b>" + title + "</b>\n\n" +
                        desc + "\n"
                        "🎯 Заряд до <b>100% SOC + " + String(m_config.bal_hold_min) + " хв</b> автоматично запуститься, щойно з'явиться світло.\n"
                        "🕒 Час: " + DebugLogger::getFormattedTime());
    }

    void startForceFullCharge(const String& source = "manual", bool resumed = false) {
        SandisolarTelemetry t = m_modbus.getTelemetry();
        // If grid is absent right now (and not being resumed on grid return), defer until grid returns
        if (!resumed && t.online && t.grid_voltage < m_config.grid_v_threshold) {
            deferBalancingUntilGrid(source, "no_grid");
            return;
        }

        m_forceFullCharge  = true;
        m_forceFullSource  = source;
        m_forceFullStartMs = millis();
        m_balHoldStartMs   = 0;
        m_balPending       = false;
        m_balPendingSource = "";
        m_triggerImmediate = true;
        saveBalancingStateToNvs();

        String reg139Note = "";
        if (m_savedChargeStopSoc >= 10 && m_savedChargeStopSoc < 100) {
            reg139Note = "⚙️ Ліміт інвертора (Reg 139): тимчасово <b>" + String(m_savedChargeStopSoc) + "% → 100%</b> (відновиться автоматично)\n";
        } else if (t.online && t.battery_charge_stop_soc >= 10 && t.battery_charge_stop_soc < 100) {
            reg139Note = "⚙️ Ліміт інвертора (Reg 139): піднімається <b>" + String(t.battery_charge_stop_soc) + "% → 100%</b> (відновиться після завершення)\n";
        }

        String title;
        String evType;
        if (resumed) {
            title  = "ВІДНОВЛЕННЯ БАЛАНСУВАННЯ АКБ (СВІТЛО З'ЯВИЛОСЬ)";
            evType = "bal_resumed";
        } else if (source == "drift_calib") {
            title  = "КАЛІБРУВАЛЬНИЙ ЗАРЯД 100% (ДРЕЙФ SOC BMS)";
            evType = "drift_calib_start";
        } else if (source != "manual") {
            title  = "ПЛАНОВЕ БАЛАНСУВАННЯ АКБ (РАЗ НА " + String(m_config.bal_interval_days) + " ДН)";
            evType = "scheduled_bal_start";
        } else {
            title  = "ПРИМУСОВИЙ ЗАРЯД ДО 100%";
            evType = "force_100_start";
        }

        String label = "⚖️ " + title + " (витримка " + String(m_config.bal_hold_min) + " хв)";
        addEventLog(evType, label);
        enqueueTelegram("🔋 <b>" + title + "</b>\n\n"
                        "🎯 Ціль: <b>100% SOC</b> + витримка <b>" + String(m_config.bal_hold_min) + " хв</b>\n" +
                        reg139Note +
                        "🔌 SoftOFF тимчасово заблоковано до завершення балансування.\n"
                        "🕒 Час: " + DebugLogger::getFormattedTime());
    }

    void cancelForceFullCharge() {
        if (!m_forceFullCharge && !m_balPending) return;
        m_forceFullCharge  = false;
        m_forceFullSource  = "";
        m_balHoldStartMs   = 0;
        m_balPending       = false;
        m_balPendingSource = "";
        m_triggerImmediate = true;
        saveBalancingStateToNvs();
        String reg139Note = (m_savedChargeStopSoc >= 10 && m_savedChargeStopSoc < 100)
            ? ("⚙️ Ліміт інвертора (Reg 139) повертається до <b>" + String(m_savedChargeStopSoc) + "%</b>.\n")
            : "";
        addEventLog("force_100_cancel", "✖️ ПРИМУСОВИЙ ЗАРЯД ДО 100%: Скасовано, повернення до штатної автоматики");
        enqueueTelegram("✖️ <b>ЗАРЯД ДО 100% / БАЛАНСУВАННЯ СКАСОВАНО</b>\n\n" +
                        reg139Note +
                        "Повернення до штатних порогів автоматики (SoftOFF ≥ " + String(m_config.soc_off_threshold) + "%).\n"
                        "🕒 Час: " + DebugLogger::getFormattedTime());
    }

    static String dayOfWeekNameUk(uint8_t dow) {
        static const char* names[7] = {"Нд", "Пн", "Вт", "Ср", "Чт", "Пт", "Сб"};
        return (dow < 7) ? String(names[dow]) : "Нд";
    }

    void setAutomationEnabled(bool en) {
        m_config.auto_enabled = en;
        ConfigManager::save(m_config);
        addEventLog(en ? "auto_resumed" : "auto_paused",
                    en ? "▶️ АВТОМАТИКА: Відновлено автоматичний режим керування"
                       : "⏸️ АВТОМАТИКА: Призупинено (режим тільки моніторинг)");
    }

    uint32_t getSecondsUntilNextEval() const {
        if (m_lastEvalMs == 0) return 0;
        uint32_t elapsed = (millis() - m_lastEvalMs) / 1000;
        if (elapsed >= m_config.eval_interval_s) return 0;
        return m_config.eval_interval_s - elapsed;
    }

    void notifyStartup(const String& vpnIp = "") {
        if (m_startupNotified) return;
        SandisolarTelemetry t = m_modbus.getTelemetry();
        if (!t.online) return; // Wait for first valid Modbus read

        m_startupNotified = true;
        bool hasGrid = (t.grid_voltage >= m_config.grid_v_threshold);
        String invStr = t.power_switch ? "ON (Увімкнено / Генерація)" : "OFF (Вимкнено / Байпас)";

        String msg = "🚀 <b>ESP32-S3 SandiSolar контролер онлайн!</b>\n"
                     "<i>Автономний RS-485 Modbus RTU шлюз (без MQTT/сервера)</i>\n\n"
                     "⚡ <b>Мережа:</b> " + String(t.grid_voltage, 1) + " В (" + (hasGrid ? "🟢 СВІТЛО Є" : "🔴 СВІТЛА НЕМАЄ") + ")\n"
                     "🔋 <b>Батарея:</b> " + String(t.battery_soc) + "% (" + String(t.battery_voltage, 1) + " В, " + String(t.battery_current, 1) + " А)\n"
                     "🔌 <b>Інвертор:</b> " + invStr + " [" + t.inverter_mode_str + "]\n"
                     "🏠 <b>Навантаження:</b> " + String(t.power_out_load, 0) + " Вт | ☀️ <b>Сонце:</b> " + String(t.pv1_power, 0) + " Вт\n"
                     "🌡️ <b>Температури:</b> T1=" + String(t.temp_inverter, 1) + "°C | T2=" + String(t.temp_boost, 1) + "°C | T3=" + String(t.temp_llc, 1) + "°C | T4(АКБ)=" + String(t.bms_battery_temp, 1) + "°C\n"
                     "🌐 <b>LAN Web UI:</b> http://" + WiFi.localIP().toString() + "/\n";
        if (vpnIp.length() > 0) {
            msg += "🔒 <b>Tailscale VPN:</b> http://" + vpnIp + "/\n";
        }
        msg += "⚙️ <b>Автоматика:</b> " + String(m_config.auto_enabled ? "Активна" : "На паузі") +
               " (SoftOFF ≥ " + String(m_config.soc_off_threshold) + "%, Заряд &lt; " + String(m_config.soc_on_threshold) + "%, Цикл " + String(m_config.eval_interval_s) + "с)";
        enqueueTelegram(msg);
    }

    // Immediate evaluation trigger
    void evaluateNow() {
        m_lastEvalMs = millis();
        SandisolarTelemetry t = m_modbus.getTelemetry();
        String nowStr = DebugLogger::getFormattedTime();

        // 1. Check Freeze State (RS-485 communication lost / stale > 20s)
        bool stale = (!t.online) || (t.last_success_ms == 0) || ((millis() - t.last_success_ms) > 20000);
        if (stale) {
            m_freezeCount++;
            m_isFrozen = true;
            if (m_freezeCount == 1) {
                addEventLog("freeze_warn", "⚠️ Freeze State (1/2): Немає відповіді RS-485 від інвертора (" + t.last_error + ")");
                return;
            }
            if (!m_freezeNotified) {
                m_freezeNotified = true;
                String msg = "⚠️ <b>FREEZE STATE: ВТРАЧЕНО ЗВ'ЯЗОК RS-485 З ІНВЕРТОРОМ</b>\n\n"
                             "Помилка: <code>" + t.last_error + "</code>\n"
                             "Автоматичні перемикання тимчасово заблоковано, лічильники дебаунсу заморожено.";
                if (m_config.auto_enabled && m_config.freeze_emergency_softon) {
                    if (m_modbus.setPowerSwitch(true)) {
                        msg += "\n⚡ <b>Виконано аварійний SoftON!</b>";
                    }
                }
                msg += "\n🕒 Час: " + nowStr;
                enqueueTelegram(msg);
                addEventLog("freeze_active", "⚠️ FREEZE STATE: Стійка втрата RS-485 зв'язку з інвертором");
            }
            return;
        }

        // Recovered from Freeze State
        if (m_freezeNotified) {
            m_freezeNotified = false;
            enqueueTelegram("🟢 <b>ЗВ'ЯЗОК RS-485 З ІНВЕРТОРОМ ВІДНОВЛЕНО</b>\n\n"
                            "Автоматику розморожено. Повернення до штатного режиму.\n"
                            "🕒 Час: " + nowStr);
            addEventLog("freeze_recovered", "🟢 Зв'язок RS-485 відновлено, автоматику розморожено");
        }
        m_freezeCount = 0;
        m_isFrozen = false;

        float v       = t.grid_voltage;
        int   soc     = t.battery_soc;
        float tempBms = t.bms_battery_temp;
        bool  running = t.power_switch;

        // 2. Check Inverter Fault state (status == 3)
        if (t.inverter_status == 3 && !m_faultAlertSent) {
            m_faultAlertSent = true;
            enqueueTelegram("🚨 <b>АВАРІЯ ІНВЕРТОРА (FAULT MODE)!</b>\n\n"
                            "Інвертор перейшов у стан <b>Fault (код статусу 3)</b>!\n"
                            "⚡ Мережа: " + String(v, 1) + " В\n"
                            "🔋 Батарея: " + String(soc) + "% (" + String(t.battery_voltage, 1) + " В)\n"
                            "🌡️ T1=" + String(t.temp_inverter, 1) + "°C | T2=" + String(t.temp_boost, 1) + "°C | T3=" + String(t.temp_llc, 1) + "°C | T4=" + String(tempBms, 1) + "°C\n"
                            "🕒 Час: " + nowStr);
            addEventLog("inverter_fault", "🚨 АВАРІЯ: Інвертор у стані FAULT!");
        } else if (t.inverter_status != 3) {
            m_faultAlertSent = false;
        }

        // 3. Initial state capture on first evaluation
        bool isGridOn = (v >= m_config.grid_v_threshold);
        String sampleText = isGridOn ? "СВІТЛО Є" : "СВІТЛА НЕМАЄ";

        if (!m_initialized) {
            m_initialized       = true;
            m_lastSampleGridOn  = isGridOn;
            m_consecutiveCount  = 1;
            m_stableStatus      = sampleText;
            m_prevRunningState  = running;
            m_outageAlertSent   = !isGridOn;
            m_restoredAlertSent = isGridOn;
            loadSavedReg139FromNvsOnce();
            if (!m_forceFullCharge) {
                restoreChargeStopSocIfNeeded("boot_recovery");
            }
            addEventLog("init", "Ініціалізація: " + sampleText + " (1/2) | Мережа: " + String(v, 1) +
                                " В | АКБ: " + String(soc) + "% | Інвертор: " + (running ? "ON" : "OFF"));
            return;
        }

        // 4. External state change check (button or HaiPower app)
        if (running != m_prevRunningState) {
            m_prevRunningState = running;
            if (running) {
                enqueueTelegram("⚡ <b>СТАН ЗМІНЕНО: ІНВЕРТОР УВІМКНЕНО (RUNNING)</b>\n\n"
                                "⚡ Мережа: " + String(v, 1) + " В\n"
                                "🔋 Батарея: " + String(soc) + "%\n"
                                "🔌 Генерація 220В активна (зовнішня зміна стану)\n"
                                "🕒 Час: " + nowStr);
                addEventLog("ext_state_on", "Зовнішня зміна стану інвертора на ON (RUNNING)");
            } else {
                enqueueTelegram("🔌 <b>СТАН ЗМІНЕНО: ІНВЕРТОР ВИМКНЕНО (SoftOFF / БАЙПАС)</b>\n\n"
                                "⚡ Мережа: " + String(v, 1) + " В\n"
                                "🔋 Батарея: " + String(soc) + "%\n"
                                "🔌 Працює транзит мережі (зовнішня зміна стану)\n"
                                "🕒 Час: " + nowStr);
                addEventLog("ext_state_off", "Зовнішня зміна стану інвертора на OFF (SoftOFF)");
            }
        }

        // 5. Low Battery Step Alert Ladder (<= 50%, 40%, 30%, 20%, 10%)
        const int LOW_STEPS[5] = {50, 40, 30, 20, 10};
        int currentStep = -1;
        for (int i = 0; i < 5; i++) {
            if (soc <= LOW_STEPS[i]) {
                currentStep = LOW_STEPS[i];
            }
        }
        // Wait: in mqtt_power_monitor.py, it picks the lowest step that soc <= step!
        // Let's match exact logic: if soc=48 -> <=50 (step 50); if soc=18 -> <=20 (step 20).
        currentStep = -1;
        for (int i = 4; i >= 0; i--) {
            if (soc <= LOW_STEPS[i]) {
                currentStep = LOW_STEPS[i];
                break;
            }
        }

        if (currentStep != -1) {
            if (m_lastBatteryAlertStep == -1 || currentStep < m_lastBatteryAlertStep) {
                m_lastBatteryAlertStep = currentStep;
                String emoji = (currentStep <= 20) ? "🪫" : "⚠️";
                String desc  = (currentStep <= 20) ? "Критичний рівень заряду" : "Низький рівень заряду";
                String msg = emoji + " <b>" + desc + ": АКБ ≤ " + String(currentStep) + "% (" + String(soc) + "%)</b>\n\n"
                             "🔋 Поточний заряд: <b>" + String(soc) + "%</b> (" + String(t.battery_voltage, 1) + " В)\n"
                             "⚡ Мережа: " + sampleText + " (" + String(v, 1) + " В)\n"
                             "🔌 Інвертор: " + String(running ? "Увімкнено (генерація)" : "Вимкнено (байпас)") + "\n"
                             "🕒 Час: " + nowStr;
                enqueueTelegram(msg);
                addEventLog("low_battery_alert", emoji + " Сповіщення про розряд АКБ: " + String(soc) + "% (поріг ≤" + String(currentStep) + "%)");
            }
        } else {
            if (soc > 53) {
                m_lastBatteryAlertStep = -1;
            }
        }
        if (m_lastBatteryAlertStep != -1 && currentStep != -1 && currentStep > m_lastBatteryAlertStep) {
            if (soc >= currentStep + 4) {
                m_lastBatteryAlertStep = currentStep;
            }
        }

        // 6. Optional Solar Priority Switching (from sandisolar.yml)
        if (m_config.auto_enabled && m_config.solar_prio_auto) {
            evaluateSolarPriorities(t);
        }

        if (!m_config.auto_enabled) {
            evaluateBalancingAndNightCharge(t, soc, tempBms, isGridOn, isGridOn, !isGridOn, nowStr);
            return;
        }

        // 7. Debounce Counter (2x consecutive samples)
        // Fast 8s debounce on grid OUTAGE so the house gets backup power quickly;
        // 45s debounce on grid RETURN to protect against brief grid flicker.
        uint32_t minDebounceMs = isGridOn ? 45000UL : 8000UL;
        if (isGridOn == m_lastSampleGridOn) {
            if (m_consecutiveCount >= 2 || (millis() - m_lastDebounceMs) >= minDebounceMs || m_lastDebounceMs == 0) {
                m_consecutiveCount++;
                m_lastDebounceMs = millis();
            }
        } else {
            m_consecutiveCount = 1;
            m_lastSampleGridOn = isGridOn;
            m_lastDebounceMs   = millis();
            addEventLog("debounce_1", (isGridOn ? "Мережа з'явилася (1/2): " : "Мережа зникла (1/2): ") +
                                      String(v, 1) + " В | АКБ: " + String(soc) + "%");
        }

        if (m_consecutiveCount >= 2) {
            m_stableStatus = sampleText;
        }

        // 7.5. Periodic Balancing (bi-weekly) + Outage Deferral + Force 100% + Night Charge Smart Start
        bool gridConfirmedOn  = (m_consecutiveCount >= 2 && m_stableStatus == "СВІТЛО Є");
        bool gridConfirmedOff = (m_consecutiveCount >= 2 && m_stableStatus == "СВІТЛА НЕМАЄ");
        bool nightChargeDemand = evaluateBalancingAndNightCharge(t, soc, tempBms, isGridOn, gridConfirmedOn, gridConfirmedOff, nowStr);

        if (m_consecutiveCount < 2) {
            return;
        }

        // Reset opposite alert flags
        if (m_stableStatus == "СВІТЛО Є") {
            m_outageAlertSent = false;
        } else if (m_stableStatus == "СВІТЛА НЕМАЄ") {
            m_restoredAlertSent = false;
        }

        // 8. Decision Matrix on 2x Consecutive Stable State
        if (!isGridOn && m_consecutiveCount >= 2) {
            // === 2x СВІТЛА НЕМАЄ (OUTAGE) ===
            if (running) {
                addEventLog("trigger_inverter_on_skipped", "SKIP: 2× СВІТЛА НЕМАЄ, інвертор вже працює (SOC " + String(soc) + "%)");
                if (!m_outageAlertSent) {
                    m_outageAlertSent = true;
                    String msg = "⚡ <b>ЗНИКНЕННЯ СВІТЛА (ІНВЕРТОР ВЖЕ ПРАЦЮЄ)</b>\n\n"
                                 "Причина: 2× «СВІТЛА НЕМАЄ» (зникнення живлення)\n"
                                 "Датчик: Power (RS-485)\n"
                                 "Статус: СВІТЛА НЕМАЄ (" + String(v, 1) + "V)\n"
                                 "Інвертор: Увімкнений (живить дім)\n"
                                 "Батарея: " + String(soc) + "%\n"
                                 "Час: " + nowStr;
                    enqueueTelegram(msg);
                }
            } else {
                addEventLog("trigger_inverter_on", "ACTION: 2× СВІТЛА НЕМАЄ → Увімкнення інвертора (SoftON)...");
                if (m_modbus.setPowerSwitch(true)) {
                    m_prevRunningState = true;
                    m_outageAlertSent  = true;
                    m_lastCmdErrTgMs   = 0;
                    addEventLog("trigger_inverter_on_ok", "SUCCESS: Інвертор увімкнено (SoftON), живлення будинку від АКБ");
                    String msg = "⚡ <b>ІНВЕРТОР УВІМКНЕНО</b>\n\n"
                                 "Причина: 2× «СВІТЛА НЕМАЄ» (зникнення живлення)\n"
                                 "Датчик: Power (RS-485)\n"
                                 "Статус: СВІТЛА НЕМАЄ (" + String(v, 1) + "V)\n"
                                 "Інвертор був: off\n"
                                 "Батарея: " + String(soc) + "%\n"
                                 "Час: " + nowStr;
                    enqueueTelegram(msg);
                } else {
                    String err = m_modbus.getTelemetry().last_error;
                    addEventLog("trigger_inverter_on_failed", "❌ Помилка SoftON при аварії мережі: " + err);
                    if (m_lastCmdErrTgMs == 0 || (millis() - m_lastCmdErrTgMs) >= 300000UL) {
                        m_lastCmdErrTgMs = millis();
                        enqueueTelegram("❌ <b>ПОМИЛКА УВІМКНЕННЯ ІНВЕРТОРА</b>\n\n"
                                        "Причина: 2× «СВІТЛА НЕМАЄ» (зникнення живлення)\n"
                                        "Помилка: " + err + "\n"
                                        "Час: " + nowStr);
                    }
                }
            }
        } else if (isGridOn && m_consecutiveCount >= 2) {
            // === 2x СВІТЛО Є (GRID PRESENT / RESTORED) ===
            if (!running) {
                // Inverter is currently OFF (SoftOFF / Bypass)
                bool needChargeLowSoc = (soc < m_config.soc_on_threshold);
                bool needChargeForce  = m_forceFullCharge;
                bool needChargeNight  = (!needChargeForce && nightChargeDemand);

                if (needChargeLowSoc || needChargeForce || needChargeNight) {
                    String reasonShort = needChargeForce
                        ? (m_forceFullSource != "manual" ? ("Планове балансування 100% (раз на " + String(m_config.bal_interval_days) + " дн)") : "Примусовий заряд до 100%")
                        : (needChargeNight
                            ? ("Нічний тариф (ціль " + String(m_config.nc_target_soc) + "%)")
                            : ("АКБ " + String(soc) + "% < " + String(m_config.soc_on_threshold) + "%"));
                    String reasonHtml = reasonShort;
                    reasonHtml.replace("<", "&lt;");
                    reasonHtml.replace(">", "&gt;");

                    // Check Winter Cold Battery Protection (< 3.0°C)
                    if (tempBms > -30.0f && tempBms < m_config.cold_temp_threshold) {
                        addEventLog("trigger_inverter_on_grid_charge_blocked_cold",
                                    "❄️ Холодний захист АКБ (" + String(tempBms, 1) + "°C < " + String(m_config.cold_temp_threshold, 1) + "°C): заряд заблоковано [" + reasonShort + "]");
                        if (!m_coldBatteryAlertSent) {
                            m_coldBatteryAlertSent = true;
                            String msg = "❄️ <b>ХОЛОДНИЙ ЗАХИСТ АКБ: ЗАРЯДКУ ВІД МЕРЕЖІ ЗАБЛОКОВАНО</b>\n\n"
                                         "🌡️ Температура АКБ: <b>" + String(tempBms, 1) + " °C</b> (поріг безпеки: &lt; " + String(m_config.cold_temp_threshold, 1) + " °C)\n"
                                         "🔋 Рівень заряду: <b>" + String(soc) + "%</b> | Причина: " + reasonHtml + "\n"
                                         "⚡ Мережа: СВІТЛО Є (" + String(v, 1) + "V)\n"
                                         "🛡️ <i>Захист LiFePO4: заряджання літієвих осередків при температурі нижче +3 °C викликає незворотну деградацію (металізацію літію).</i>\n"
                                         "🕒 Автозарядка відновиться після прогріву батареї до ≥ " + String(m_config.cold_temp_threshold + 1.0f, 1) + " °C.\n"
                                         "Час: " + nowStr;
                            enqueueTelegram(msg);
                        }
                    } else {
                        if (tempBms >= m_config.cold_temp_threshold + 1.0f) {
                            m_coldBatteryAlertSent = false;
                        }
                        addEventLog("trigger_inverter_on_grid_charge",
                                    "ACTION: Світло є + " + reasonShort + " → SoftON для зарядки");
                        if (m_modbus.setPowerSwitch(true)) {
                            m_prevRunningState  = true;
                            m_restoredAlertSent = true;
                            m_lastCmdErrTgMs    = 0;
                            addEventLog("trigger_inverter_on_grid_charge_ok", "SUCCESS: Інвертор увімкнено для зарядки (" + reasonShort + ")");
                            String msg = "🔋 <b>ІНВЕРТОР УВІМКНЕНО (ЗАРЯДКА ВІД МЕРЕЖІ)</b>\n\n"
                                         "Причина: " + reasonHtml + "\n"
                                         "Датчик: Power (RS-485)\n"
                                         "Статус: СВІТЛО Є (" + String(v, 1) + "V)\n"
                                         "Інвертор був: off\n"
                                         "Батарея: " + String(soc) + "%\n"
                                         "🌡️ Температура АКБ: " + String(tempBms, 1) + " °C\n"
                                         "Час: " + nowStr;
                            enqueueTelegram(msg);
                        } else {
                            String err = m_modbus.getTelemetry().last_error;
                            addEventLog("trigger_inverter_on_grid_charge_failed", "❌ Помилка SoftON для зарядки: " + err);
                            if (m_lastCmdErrTgMs == 0 || (millis() - m_lastCmdErrTgMs) >= 300000UL) {
                                m_lastCmdErrTgMs = millis();
                                enqueueTelegram("❌ <b>ПОМИЛКА УВІМКНЕННЯ ІНВЕРТОРА (ЗАРЯДКА)</b>\n\n"
                                                "Причина: " + reasonHtml + "\n"
                                                "Помилка: " + err + "\n"
                                                "Час: " + nowStr);
                            }
                        }
                    }
                } else {
                    // Inverter is OFF and no charge trigger active (pure bypass)
                    if (tempBms >= m_config.cold_temp_threshold + 1.0f) {
                        m_coldBatteryAlertSent = false;
                    }
                    addEventLog("trigger_inverter_off_skipped",
                                "SKIP: Світло є (" + String(v, 1) + " В), інвертор у SoftOFF/байпасі, АКБ " + String(soc) + "%");
                    if (!m_restoredAlertSent) {
                        m_restoredAlertSent = true;
                        String msg = "🟢 <b>СВІТЛО З'ЯВИЛОСЯ (МЕРЕЖА ВІДНОВЛЕНА)</b>\n\n"
                                     "Причина: 2× «СВІТЛО Є» (напруга мережі повернулася)\n"
                                     "Датчик: Power (RS-485)\n"
                                     "Статус: СВІТЛО Є (" + String(v, 1) + "V)\n"
                                     "Інвертор: Вимкнено (режим очікування/байпас)\n"
                                     "Батарея: " + String(soc) + "%\n"
                                     "Час: " + nowStr;
                        enqueueTelegram(msg);
                    }
                }
            } else {
                // Inverter is currently ON (Running)
                if (m_forceFullCharge) {
                    // Force 100% / Weekly Balancing active -> Block SoftOFF until 100% + hold complete
                    addEventLog("trigger_inverter_off_blocked_bal",
                                "BLOCK: " + m_balStatusText + " (АКБ " + String(soc) + "%, I=" + String(t.battery_current, 1) + "А)");
                } else if (nightChargeDemand) {
                    // Night Tariff Charge active -> Block SoftOFF until nc_target_soc reached
                    addEventLog("trigger_inverter_off_blocked_night",
                                "BLOCK: 🌙 Нічний заряд триває (АКБ " + String(soc) + "% < цілі " + String(m_config.nc_target_soc) + "%)");
                } else if (soc >= m_config.soc_off_threshold) {
                    if (m_config.bal_drift_v > 35.0f && t.battery_voltage > 35.0f && t.battery_voltage < m_config.bal_drift_v) {
                        addEventLog("trigger_inverter_off_blocked_drift",
                                    "🩺 SoftOFF заблоковано (захист від дрейфу SOC): V=" + String(t.battery_voltage, 2) +
                                    "В < " + String(m_config.bal_drift_v, 1) + "В при SOC=" + String(soc) + "%");
                    } else {
                        // SOC >= 95% -> Turn OFF (SoftOFF)
                        addEventLog("trigger_inverter_off",
                                    "ACTION: 2× СВІТЛО Є + АКБ " + String(soc) + "% ≥ " + String(m_config.soc_off_threshold) + "% → Вимкнення (SoftOFF)...");
                        if (m_modbus.setPowerSwitch(false)) {
                            m_prevRunningState  = false;
                            m_restoredAlertSent = true;
                            m_lastCmdErrTgMs    = 0;
                            addEventLog("trigger_inverter_off_ok", "SUCCESS: Інвертор переведено в SoftOFF (чистий байпас мережі)");
                            String msg = "🔌 <b>ІНВЕРТОР ВИМКНЕНО (SoftOFF)</b>\n\n"
                                         "Причина: 2× «СВІТЛО Є» + Running + SOC≥" + String(m_config.soc_off_threshold) + "%\n"
                                         "Датчик: Power (RS-485)\n"
                                         "Статус: СВІТЛО Є (" + String(v, 1) + "V)\n"
                                         "Інвертор був: running\n"
                                         "Батарея: " + String(soc) + "%\n"
                                         "Час: " + nowStr;
                            enqueueTelegram(msg);
                        } else {
                            String err = m_modbus.getTelemetry().last_error;
                            addEventLog("trigger_inverter_off_failed", "❌ Помилка команди SoftOFF: " + err);
                            if (m_lastCmdErrTgMs == 0 || (millis() - m_lastCmdErrTgMs) >= 300000UL) {
                                m_lastCmdErrTgMs = millis();
                                enqueueTelegram("❌ <b>ПОМИЛКА ВИМКНЕННЯ ІНВЕРТОРА</b>\n\n"
                                                "Причина: 2× «СВІТЛО Є» + Running\n"
                                                "Помилка: " + err + "\n"
                                                "Час: " + nowStr);
                            }
                        }
                    }
                } else {
                    // SOC < 95% -> Block SoftOFF while charging
                    addEventLog("trigger_inverter_off_blocked",
                                "BLOCK: Світло є (" + String(v, 1) + " В), триває зарядка АКБ (" + String(soc) + "% < " + String(m_config.soc_off_threshold) + "%)");
                    if (!m_restoredAlertSent) {
                        m_restoredAlertSent = true;
                        String msg = "🟢 <b>СВІТЛО З'ЯВИЛОСЯ (МЕРЕЖА ВІДНОВЛЕНА)</b>\n\n"
                                     "Причина: 2× «СВІТЛО Є» (напруга мережі повернулася)\n"
                                     "Датчик: Power (RS-485)\n"
                                     "Статус: СВІТЛО Є (" + String(v, 1) + "V)\n"
                                     "Інвертор: Залишається УВІМКНЕНИМ (триває зарядка АКБ)\n"
                                     "Батарея: " + String(soc) + "% (автовимкнення при досягненні ≥ " + String(m_config.soc_off_threshold) + "%)\n"
                                     "Час: " + nowStr;
                        enqueueTelegram(msg);
                    }
                }
            }
        }
    }

    void loop() {
        uint32_t intervalMs = m_config.eval_interval_s * 1000UL;
        if (m_isFrozen && intervalMs > 15000UL) {
            intervalMs = 15000UL; // Faster 15s check when frozen
        }
        if (m_triggerImmediate || m_lastEvalMs == 0 || (millis() - m_lastEvalMs >= intervalMs)) {
            m_triggerImmediate = false;
            evaluateNow();
        }
    }

private:
    void loadSavedReg139FromNvsOnce() {
        if (m_reg139NvsLoaded) return;
        m_reg139NvsLoaded = true;
        Preferences prefs;
        if (prefs.begin("sandisolar_s3", true)) {
            int val = prefs.getInt("bal_r139", 0);
            if (val >= 10 && val < 100) {
                m_savedChargeStopSoc = val;
            }
            m_balPending       = prefs.getBool("bal_pend", false);
            m_balPendingSource = prefs.getString("bal_psrc", "");
            m_lastBalDoneEpoch = prefs.getLong64("bal_last", 0);
            prefs.end();
            if (m_savedChargeStopSoc > 0 || m_balPending || m_lastBalDoneEpoch > 0) {
                DebugLogger::info("AUTO", "NVS балансування: saved_r139=" + String(m_savedChargeStopSoc) +
                                  "%, pending=" + String(m_balPending ? "1" : "0") +
                                  ", last_done=" + String((long long)m_lastBalDoneEpoch));
            }
        }
    }

    void saveBalancingStateToNvs() {
        Preferences prefs;
        if (prefs.begin("sandisolar_s3", false)) {
            if (m_savedChargeStopSoc >= 10 && m_savedChargeStopSoc < 100) {
                prefs.putInt("bal_r139", m_savedChargeStopSoc);
            } else {
                prefs.remove("bal_r139");
            }
            prefs.putBool("bal_pend", m_balPending);
            prefs.putString("bal_psrc", m_balPending ? m_balPendingSource : "");
            prefs.putLong64("bal_last", m_lastBalDoneEpoch);
            prefs.end();
        }
    }

    bool isBalancingDue(time_t nowEpoch) const {
        if (m_lastBalDoneEpoch <= 0) return true;
        int64_t intervalSec = (int64_t)m_config.bal_interval_days * 86400LL;
        int64_t graceSec    = (m_config.bal_interval_days >= 2) ? 43200LL : 3600LL;
        return ((int64_t)nowEpoch - m_lastBalDoneEpoch) >= (intervalSec - graceSec);
    }

    void ensureChargeStopSoc100(const SandisolarTelemetry& t) {
        uint16_t rawReg = 0;
        int curVal = t.battery_charge_stop_soc;
        if (m_modbus.readRegisters(0x03, 139, 1, &rawReg)) {
            curVal = (int)rawReg;
        }
        if (curVal >= 100 || curVal < 10) return;

        if (m_savedChargeStopSoc == 0) {
            m_savedChargeStopSoc = curVal;
            saveBalancingStateToNvs();
        }
        if (m_modbus.writeSingleRegister(139, 100)) {
            addEventLog("reg139_raised", "⬆️ Reg 139 (SOC стоп-заряду) тимчасово піднято: " +
                        String(m_savedChargeStopSoc) + "% → 100%");
        } else {
            addEventLog("reg139_raise_retry", "⚠️ Не вдалося записати Reg 139 = 100% (повтор на наступному циклі)");
        }
    }

    int restoreChargeStopSocIfNeeded(const String& reason) {
        if (m_savedChargeStopSoc < 10 || m_savedChargeStopSoc >= 100) return 0;
        int targetVal = m_savedChargeStopSoc;

        uint16_t rawReg = 0;
        if (m_modbus.readRegisters(0x03, 139, 1, &rawReg) && (int)rawReg == targetVal) {
            m_savedChargeStopSoc = 0;
            saveBalancingStateToNvs();
            addEventLog("reg139_restored", "✅ Reg 139 (SOC стоп-заряду) вже на збереженому значенні " + String(targetVal) + "%");
            return targetVal;
        }

        if (m_modbus.writeSingleRegister(139, (uint16_t)targetVal)) {
            m_savedChargeStopSoc = 0;
            saveBalancingStateToNvs();
            addEventLog("reg139_restored", "⬇️ Reg 139 (SOC стоп-заряду) відновлено: 100% → " +
                        String(targetVal) + "% (" + reason + ")");
            return targetVal;
        } else {
            addEventLog("reg139_restore_retry", "⚠️ Не вдалося відновити Reg 139 → " +
                        String(targetVal) + "% (повтор на наступному циклі)");
            return 0;
        }
    }

    bool evaluateBalancingAndNightCharge(const SandisolarTelemetry& t, int soc, float tempBms,
                                         bool isGridOn, bool gridConfirmedOn, bool gridConfirmedOff,
                                         const String& nowStr) {
        loadSavedReg139FromNvsOnce();
        time_t nowEpoch = time(nullptr);
        bool hasNtp = (nowEpoch > 1700000000);
        struct tm tmNow;
        if (hasNtp) {
            localtime_r(&nowEpoch, &tmNow);
        }

        // --- A. Periodic Balancing (default every 14 days), Outage Deferral & Manual Force 100% ---
        if (m_forceFullCharge) {
            // If grid outage confirmed during balancing -> defer until grid returns
            if (gridConfirmedOff) {
                String src = m_forceFullSource.length() > 0 ? m_forceFullSource : "scheduled";
                deferBalancingUntilGrid(src, "outage_during");
                restoreChargeStopSocIfNeeded("paused_outage");
            }
            // 24h safety timeout (only while grid is present)
            else if ((millis() - m_forceFullStartMs) >= 86400000UL) {
                m_forceFullCharge = false;
                m_forceFullSource = "";
                m_balHoldStartMs  = 0;
                int restoredSoc = restoreChargeStopSocIfNeeded("24h_timeout");
                String reg139Line = (restoredSoc > 0) ? ("⚙️ Ліміт інвертора (Reg 139) відновлено: <b>" + String(restoredSoc) + "%</b>\n") : "";
                addEventLog("force_100_timeout", "⏱️ Таймаут 24 год: примусовий заряд до 100% завершено автоматично");
                enqueueTelegram("⏱️ <b>ТАЙМАУТ ЗАРЯДУ ДО 100% (24 ГОД)</b>\n" + reg139Line + "Повернення до штатної автоматики.\n🕒 Час: " + nowStr);
            } else if (soc >= 100) {
                if (m_balHoldStartMs == 0) {
                    m_balHoldStartMs = millis();
                    addEventLog("bal_hold_start", "⚖️ Досягнуто 100% SOC — витримка балансування (" + String(m_config.bal_hold_min) + " хв)");
                }
                uint32_t heldMin = (millis() - m_balHoldStartMs) / 60000UL;
                bool tailDone = (heldMin >= 10 && fabsf(t.battery_current) < 1.5f);
                if (m_config.bal_hold_min == 0 || heldMin >= m_config.bal_hold_min || tailDone) {
                    String srcLabel = (m_forceFullSource != "manual")
                        ? ("Планове балансування (раз на " + String(m_config.bal_interval_days) + " дн)")
                        : "Примусовий заряд до 100%";
                    m_forceFullCharge  = false;
                    m_forceFullSource  = "";
                    m_balHoldStartMs   = 0;
                    m_balPending       = false;
                    m_balPendingSource = "";
                    if (hasNtp) {
                        m_lastBalDoneEpoch = (int64_t)nowEpoch;
                    }
                    saveBalancingStateToNvs();
                    int restoredSoc = restoreChargeStopSocIfNeeded("completed");
                    String reg139Line = (restoredSoc > 0) ? ("⚙️ Ліміт інвертора (Reg 139) відновлено: <b>" + String(restoredSoc) + "%</b>\n") : "";
                    addEventLog("force_100_done", "✅ " + srcLabel + " завершено (100%, витримка " + String(heldMin) + " хв)");
                    enqueueTelegram("✅ <b>" + srcLabel + " ЗАВЕРШЕНО!</b>\n\n"
                                    "🔋 Батарея: <b>100%</b> (" + String(t.battery_voltage, 2) + " В, " + String(t.battery_current, 1) + " А)\n"
                                    "⏱️ Витримка балансування: <b>" + String(heldMin) + " хв</b>\n" +
                                    reg139Line +
                                    "📅 Наступне планове балансування: через <b>" + String(m_config.bal_interval_days) + " дн</b>\n"
                                    "🔌 Повернення до штатного режиму SoftOFF.\n"
                                    "🕒 Час: " + nowStr);
                } else {
                    ensureChargeStopSoc100(t);
                    m_balStatusText = "⚖️ Балансування 100% (" + String(heldMin) + "/" + String(m_config.bal_hold_min) + " хв)";
                }
            } else {
                ensureChargeStopSoc100(t);
                if (soc < 98) m_balHoldStartMs = 0;
                m_balStatusText = (m_forceFullSource != "manual")
                    ? ("⚖️ Планове балансування → 100% (зараз " + String(soc) + "%)")
                    : ("⚡ Заряд до 100% (ручний, зараз " + String(soc) + "%)");
            }
        }

        // Resume deferred balancing as soon as grid power returns (and battery is not cold-blocked)
        if (!m_forceFullCharge && m_balPending) {
            bool coldBlocked = (tempBms > -30.0f && tempBms < m_config.cold_temp_threshold);
            if (gridConfirmedOn && !coldBlocked) {
                String src = m_balPendingSource.length() > 0 ? m_balPendingSource : "scheduled";
                startForceFullCharge(src, true);
                ensureChargeStopSoc100(t);
            } else if (coldBlocked && gridConfirmedOn) {
                m_balStatusText = "❄️ Відкладено (холод АКБ " + String(tempBms, 1) + "°C < " + String(m_config.cold_temp_threshold, 1) + "°C)";
            } else {
                m_balStatusText = "⏳ Відкладено до появи світла (100% + " + String(m_config.bal_hold_min) + " хв)";
            }
        }

        // Check BMS SOC Drift Guard (Voltage Anti-Drift Protection for JK-PB / Coulomb-counter BMS)
        if (m_config.bal_drift_v > 35.0f && t.battery_voltage > 35.0f) {
            if (t.battery_voltage < m_config.bal_drift_v && soc >= 45) {
                m_driftCount++;
                if (m_driftCount >= 2 && !m_forceFullCharge && !m_balPending && !m_driftAlertSent) {
                    m_driftAlertSent = true;
                    addEventLog("bms_soc_drift_detected",
                                "⚠️ РОЗКАЛІБРУВАННЯ SOC BMS: V=" + String(t.battery_voltage, 2) + "В (< " +
                                String(m_config.bal_drift_v, 1) + "В) при SOC=" + String(soc) + "% → калібрування 100%");
                    enqueueTelegram("⚠️ <b>ПІДОЗРА НА РОЗКАЛІБРУВАННЯ SOC BMS!</b>\n\n"
                                    "🔋 BMS показує: <b>" + String(soc) + "%</b>, але реальна напруга АКБ вже <b>" +
                                    String(t.battery_voltage, 2) + " В</b> (&lt; " + String(m_config.bal_drift_v, 1) + " В)\n"
                                    "🩺 <i>Ймовірний дрейф кулонометра BMS (типово для JK BMS без повних циклів до 100%).</i>\n"
                                    "⚡ Автоматично ініційовано позачерговий калібрувальний заряд до <b>100% + " +
                                    String(m_config.bal_hold_min) + " хв</b>.\n"
                                    "🕒 Час: " + nowStr);
                    if (isGridOn) {
                        startForceFullCharge("drift_calib");
                        ensureChargeStopSoc100(t);
                    } else {
                        deferBalancingUntilGrid("drift_calib", "no_grid");
                    }
                }
            } else {
                m_driftCount = 0;
                if (t.battery_voltage >= m_config.bal_drift_v + 1.5f && !m_forceFullCharge && !m_balPending) {
                    m_driftAlertSent = false;
                }
            }
        }

        // Check periodic schedule trigger (default: every 14 days / 2 weeks)
        if (!m_forceFullCharge && !m_balPending) {
            if (m_config.bal_enabled) {
                char schedBuf[32];
                snprintf(schedBuf, sizeof(schedBuf), "%s %02u:00", dayOfWeekNameUk(m_config.bal_day_of_week).c_str(), (unsigned)m_config.bal_hour);
                if (!hasNtp) {
                    m_balStatusText = "Очікування NTP (раз на " + String(m_config.bal_interval_days) + " дн, " + String(schedBuf) + ")";
                } else {
                    bool due = isBalancingDue(nowEpoch);
                    bool onSlot = (tmNow.tm_wday == m_config.bal_day_of_week &&
                                   tmNow.tm_hour == m_config.bal_hour &&
                                   m_lastBalYday != tmNow.tm_yday);
                    bool overdueCatchup = (m_lastBalDoneEpoch > 0 &&
                                           ((int64_t)nowEpoch - m_lastBalDoneEpoch) >= (int64_t)(m_config.bal_interval_days + 1) * 86400LL &&
                                           m_lastBalYday != tmNow.tm_yday);
                    if (m_config.auto_enabled && due && (onSlot || overdueCatchup)) {
                        m_lastBalYday = tmNow.tm_yday;
                        if (isGridOn) {
                            startForceFullCharge("scheduled");
                            ensureChargeStopSoc100(t);
                            m_balStatusText = "⚖️ Планове балансування → 100%";
                        } else {
                            deferBalancingUntilGrid("scheduled", "no_grid");
                        }
                    } else {
                        String nextHint = "";
                        if (m_lastBalDoneEpoch > 0) {
                            int elapsedDays = (int)(((int64_t)nowEpoch - m_lastBalDoneEpoch) / 86400LL);
                            int daysLeft = (int)m_config.bal_interval_days - elapsedDays;
                            if (daysLeft > 0) nextHint = ", через ~" + String(daysLeft) + " дн";
                            else nextHint = ", скоро";
                        }
                        m_balStatusText = "Раз на " + String(m_config.bal_interval_days) + " дн (" +
                                          String(schedBuf) + nextHint + ", +" + String(m_config.bal_hold_min) + "хв)";
                    }
                }
            } else {
                m_balStatusText = "Вимкнено";
            }
        }

        // If balancing is NOT active, restore any saved Reg 139 override (handles cancel / pause / reboot / retry)
        if (!m_forceFullCharge) {
            restoreChargeStopSocIfNeeded("inactive");
        }

        // --- B. Night Tariff Charge with Smart Start ---
        bool nightChargeDemand = false;
        if (!m_config.nc_enabled) {
            m_ncState = "OFF";
            m_ncStatusText = "Вимкнено";
            m_ncPlannedStart = "—";
            return false;
        }
        if (!hasNtp) {
            m_ncState = "NO_NTP";
            m_ncStatusText = "Очікування NTP";
            m_ncPlannedStart = "—";
            return false;
        }

        int nowMin   = tmNow.tm_hour * 60 + tmNow.tm_min;
        int startMin = (int)m_config.nc_start_hour * 60;
        int endMin   = (int)m_config.nc_end_hour * 60;
        bool inNightWindow = false;
        if (startMin < endMin) {
            inNightWindow = (nowMin >= startMin && nowMin < endMin);
        } else if (startMin > endMin) {
            inNightWindow = (nowMin >= startMin || nowMin < endMin);
        } else {
            inNightWindow = true;
        }

        char winBuf[24];
        snprintf(winBuf, sizeof(winBuf), "%02u:00–%02u:00", (unsigned)m_config.nc_start_hour, (unsigned)m_config.nc_end_hour);

        if (!inNightWindow) {
            m_ncState = "DAY";
            m_ncStatusText = "☀️ День (ніч " + String(winBuf) + ")";
            m_ncPlannedStart = "—";
            return false;
        }

        if (soc >= m_config.nc_target_soc) {
            m_ncState = "DONE";
            m_ncStatusText = "✅ Ціль " + String(m_config.nc_target_soc) + "% досягнуто";
            m_ncPlannedStart = "—";
            return false;
        }

        int remMin = (endMin - nowMin + 1440) % 1440;
        if (remMin == 0) remMin = 1440;

        float effA = (t.ac_grid_charge_a >= 5.0f) ? t.ac_grid_charge_a : 20.0f;
        if (t.bms_max_charge_a >= 5.0f && t.bms_max_charge_a < effA) {
            effA = t.bms_max_charge_a;
        }
        float neededAh  = ((float)(m_config.nc_target_soc - soc) / 100.0f) * m_config.battery_capacity_ah;
        float neededMin = (neededAh / effA) * 60.0f + (float)m_config.nc_margin_min;

        int planStartMin = (endMin - ((int)ceilf(neededMin) % 1440) + 1440) % 1440;
        char planBuf[16];
        snprintf(planBuf, sizeof(planBuf), "%02d:%02d", planStartMin / 60, planStartMin % 60);
        m_ncPlannedStart = String(planBuf);

        if (!m_config.nc_smart_start || (float)remMin <= neededMin) {
            nightChargeDemand = true;
            m_ncState = "CHARGING";
            m_ncStatusText = "🌙 Нічний заряд → " + String(m_config.nc_target_soc) + "% (I≈" + String(effA, 0) + "А)";
        } else {
            m_ncState = "WAITING";
            m_ncStatusText = "⏳ Розумний старт ~" + m_ncPlannedStart + " (ціль " + String(m_config.nc_target_soc) + "%)";
        }

        return nightChargeDemand;
    }

    void evaluateSolarPriorities(const SandisolarTelemetry& t) {
        int soc = t.battery_soc;
        // 1. SOC < 25% -> Output Priority to UTI (1)
        if (soc < 25 && t.output_priority != 1) {
            if (m_modbus.writeSingleRegister(182, 1)) {
                addEventLog("solar_prio_uti", "SOC < 25%: Пріоритет виходу перемкнено на UTI (Grid First)");
            }
        }
        // 2. SOC < 15% -> Charge Priority to SNU (1)
        if (soc < 15 && t.charge_priority != 1) {
            if (m_modbus.writeSingleRegister(181, 1)) {
                addEventLog("solar_prio_snu", "SOC < 15%: Пріоритет заряду перемкнено на SNU (Solar + Grid)");
            }
        }
        // 3. SOC > 40% -> Charge Priority back to OSO (2) if it was SNU (1)
        if (soc > 40 && t.charge_priority == 1) {
            if (m_modbus.writeSingleRegister(181, 2)) {
                addEventLog("solar_prio_oso", "SOC > 40%: Пріоритет заряду відновлено на OSO (Only Solar)");
            }
        }
        // 4. SOC > 50% -> Output Priority back to SBU (2) if it was UTI (1)
        if (soc > 50 && t.output_priority == 1) {
            if (m_modbus.writeSingleRegister(182, 2)) {
                addEventLog("solar_prio_sbu", "SOC > 50%: Пріоритет виходу відновлено на SBU (Solar-Battery-Utility)");
            }
        }
    }

    SandisolarModbus& m_modbus;
    AppConfig&        m_config;

    SemaphoreHandle_t m_queueMutex = nullptr;
    mutable SemaphoreHandle_t m_logMutex = nullptr;
    std::vector<String>       m_tgOutbox;
    std::vector<AutoEventLog> m_eventLogs;

    uint32_t m_lastEvalMs          = 0;
    bool     m_initialized         = false;
    bool     m_startupNotified     = false;
    bool     m_lastSampleGridOn    = false;
    int      m_consecutiveCount    = 0;
    String   m_stableStatus        = "unknown";
    bool     m_prevRunningState    = false;
    bool     m_outageAlertSent     = false;
    bool     m_restoredAlertSent   = true;
    int      m_lastBatteryAlertStep = -1;
    bool     m_coldBatteryAlertSent = false;
    bool     m_faultAlertSent       = false;
    bool     m_isFrozen            = false;
    int      m_freezeCount         = 0;
    bool     m_freezeNotified      = false;

    String   m_lastActionText      = "Очікування першого циклу автоматики...";
    String   m_lastEventType       = "init";
    String   m_lastEventTime       = "—";

    // Periodic Balancing & Force 100% state
    uint32_t m_lastDebounceMs      = 0;
    uint32_t m_lastCmdErrTgMs      = 0;      // 5-min cooldown for SoftON/SoftOFF failure TG alerts
    bool     m_forceFullCharge     = false;
    String   m_forceFullSource     = "";
    uint32_t m_forceFullStartMs    = 0;
    uint32_t m_balHoldStartMs      = 0;
    bool     m_balPending          = false;
    String   m_balPendingSource    = "";
    int64_t  m_lastBalDoneEpoch    = 0;
    int      m_lastBalYday         = -1;
    bool     m_triggerImmediate    = false;
    String   m_balStatusText       = "Вимкнено";
    int      m_savedChargeStopSoc  = 0;      // Saved Reg 139 value (10..99) to restore after 100% balancing
    bool     m_reg139NvsLoaded     = false;
    int      m_driftCount          = 0;      // Consecutive low-voltage + high-SOC samples
    bool     m_driftAlertSent      = false;  // Latch until voltage recovers above bal_drift_v + 1.5V

    // Night Tariff Charge state
    String   m_ncState             = "OFF";
    String   m_ncStatusText        = "Вимкнено";
    String   m_ncPlannedStart      = "—";
};
