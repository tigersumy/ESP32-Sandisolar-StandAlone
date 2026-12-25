#pragma once

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include "AppConfig.h"
#include "SandisolarRegisters.h"
#include "SandisolarModbus.h"
#include "AutomationEngine.h"
#include "DebugLogger.h"

class TelegramBotManager {
public:
    TelegramBotManager(SandisolarModbus& modbus, AutomationEngine& engine, AppConfig& config)
        : m_modbus(modbus), m_engine(engine), m_config(config) {
        m_tlsMutex = xSemaphoreCreateMutex();
    }

    void begin() {
        xTaskCreatePinnedToCore(
            [](void* param) {
                TelegramBotManager* self = static_cast<TelegramBotManager*>(param);
                self->workerLoop();
            },
            "tg_worker",
            12288,
            this,
            1,
            &m_taskHandle,
            0 // Pin to Core 0 (Network Core)
        );
        DebugLogger::info("TELEGRAM", "Interactive Telegram Bot task started on Core 0 (12KB stack)");
    }

    void setTailscaleIp(const String& ip) {
        m_vpnIp = ip;
    }

    bool sendTestMessage(String& outErr) {
        if (m_config.tg_bot_token.length() == 0 || m_config.tg_chat_id.length() == 0) {
            outErr = "Не заповнено Token або Chat ID";
            return false;
        }
        if (WiFi.status() != WL_CONNECTED) {
            outErr = "Wi-Fi не підключено";
            return false;
        }
        String msg = buildStatusCard();
        msg = "🔔 <b>Тестове з'єднання з ESP32-S3 SandiSolar!</b>\n\n" + msg;
        return sendMessage(m_config.tg_chat_id, msg, true, &outErr);
    }

private:
    static String getMainKeyboardJson() {
        return R"rawliteral({"keyboard":[[{"text":"📊 Загальний статус"}],[{"text":"🔋 Батарея"},{"text":"⚡ Мережа"}],[{"text":"☀️ Сонце"},{"text":"🏠 Споживання"}],[{"text":"🌡 Температури"},{"text":"⚙️ Автоматика"}],[{"text":"🟢 SoftON"},{"text":"🛑 SoftOFF"}],[{"text":"⚖️ Зарядити до 100%"},{"text":"✖️ Скасувати 100%"}],[{"text":"🌙 Нічний УВІМК"},{"text":"🌙 Нічний ВИМК"}]],"resize_keyboard":true,"is_persistent":true})rawliteral";
    }

    bool isChatAuthorized(const String& chatId) const {
        if (chatId.length() == 0) return false;
        if (chatId == m_config.tg_chat_id) return true;
        String list = m_config.tg_allowed_ids;
        int start = 0;
        while (start < (int)list.length()) {
            int sep = list.indexOf(',', start);
            if (sep == -1) sep = list.indexOf(' ', start);
            if (sep == -1) sep = list.indexOf(';', start);
            if (sep == -1) sep = list.length();
            String token = list.substring(start, sep);
            token.trim();
            if (token.length() > 0 && token == chatId) return true;
            start = sep + 1;
        }
        return false;
    }

    bool sendMessage(const String& chatId, const String& htmlText, bool withKeyboard = true, String* outErr = nullptr) {
        if (m_config.tg_bot_token.length() == 0 || chatId.length() == 0) return false;
        if (WiFi.status() != WL_CONNECTED) return false;
        if (m_tlsMutex && xSemaphoreTake(m_tlsMutex, pdMS_TO_TICKS(10000)) != pdTRUE) {
            if (outErr) *outErr = "Telegram TLS busy";
            return false;
        }
        if (ESP.getFreeHeap() < 45000) {
            if (outErr) *outErr = "Low Heap (<45KB), skipped TLS";
            DebugLogger::warn("TELEGRAM", "Low Heap (" + String(ESP.getFreeHeap() / 1024) + " KB) — skipping sendMessage TLS");
            if (m_tlsMutex) xSemaphoreGive(m_tlsMutex);
            return false;
        }

        WiFiClientSecure client;
        client.setInsecure();
        client.setTimeout(8);

        HTTPClient http;
        http.setTimeout(8000);
        String url = "https://api.telegram.org/bot" + m_config.tg_bot_token + "/sendMessage";

        JsonDocument doc;
        doc["chat_id"] = chatId;
        doc["text"] = htmlText;
        doc["parse_mode"] = "HTML";
        doc["disable_web_page_preview"] = true;
        if (withKeyboard) {
            JsonDocument kbDoc;
            deserializeJson(kbDoc, getMainKeyboardJson());
            doc["reply_markup"] = kbDoc.as<JsonObject>();
        }

        String payload;
        serializeJson(doc, payload);

        bool ok = false;
        if (http.begin(client, url)) {
            http.addHeader("Content-Type", "application/json");
            int code = http.POST(payload);
            if (code == 200) {
                ok = true;
                m_backoffUntilMs = 0;
            } else {
                String resp = http.getString();
                if (outErr) *outErr = "HTTP " + String(code) + ": " + resp;
                DebugLogger::warn("TELEGRAM", "sendMessage failed HTTP " + String(code) + (resp.length() > 0 ? (": " + resp.substring(0, 120)) : ""));
                if (code == 401 || code == 404) {
                    m_backoffUntilMs = millis() + 60000UL;
                } else if (code <= 0) {
                    m_backoffUntilMs = millis() + 15000UL;
                }
            }
            http.end();
        } else {
            if (outErr) *outErr = "HTTPS begin failed";
            m_backoffUntilMs = millis() + 15000UL;
        }
        client.stop();
        if (m_tlsMutex) xSemaphoreGive(m_tlsMutex);
        return ok;
    }

    // --- Telemetry Cards (ported 1:1 from telegram_bot.py) ---
    String buildStatusCard() const {
        SandisolarTelemetry t = m_modbus.getTelemetry();
        String nowStr = DebugLogger::getFormattedTime();
        bool hasGrid = (t.grid_voltage >= m_config.grid_v_threshold);

        String battDir;
        if (t.battery_current > 1.0f) {
            battDir = "⏳ Заряджання (+" + String(t.battery_current, 1) + " А)";
        } else if (t.battery_current < -1.0f) {
            battDir = "⚡ Розряджання (" + String(t.battery_current, 1) + " А)";
        } else {
            battDir = "⏸ Очікування (0.0 А)";
        }

        String battIcon = (t.battery_soc >= 30) ? "🔋" : "🪫";
        String gridIcon = hasGrid ? "🟢 СВІТЛО Є" : "🔴 СВІТЛА НЕМАЄ";

        String faultBanner = "";
        if (t.inverter_status == 3) {
            faultBanner = "🚨 <b>УВАГА: Інвертор у стані FAULT / АВАРІЯ!</b>\n\n";
        } else if (!t.online) {
            faultBanner = "⚠️ <b>УВАГА: Немає зв'язку RS-485 з інвертором!</b>\n\n";
        }

        String t4Badge = (t.bms_battery_temp < m_config.cold_temp_threshold && t.bms_battery_temp > -30.0f)
                         ? ("❄️ T4: " + String(t.bms_battery_temp, 1) + "°C (Холод!)")
                         : ("T4: " + String(t.bms_battery_temp, 1) + "°C");

        BatteryEtaInfo eta = SandisolarTelemetry::calculateEta(t.battery_soc, t.battery_current, m_config.battery_capacity_ah);
        String etaInline = (eta.mode != "idle") ? (" | ⏳ " + eta.text) : "";

        String msg = faultBanner +
            "📊 <b>Загальний статус SandiSolar 6.5 Pro</b>\n"
            "🕒 <i>" + nowStr + "</i>\n\n"
            "⚡ <b>Мережа:</b> " + gridIcon + " (" + String(t.grid_voltage, 1) + " В, " + String(t.grid_frequency, 2) + " Гц)\n"
            "🔌 <b>Інвертор:</b> " + String(t.power_switch ? "Увімкнено (генерація)" : "Вимкнено (байпас/SoftOFF)") + " [<i>" + t.inverter_mode_str + "</i>]\n" +
            battIcon + " <b>АКБ:</b> <b>" + String(t.battery_soc) + "%</b> (" + String(t.battery_voltage, 1) + " В, " + battDir + etaInline + ")\n"
            "🏠 <b>Споживання будинку:</b> " + String(t.power_out_load, 0) + " Вт\n"
            "☀️ <b>Сонячні панелі:</b> " + String(t.pv1_power, 0) + " Вт (сьогодні: " + String(t.solar_gen_today, 2) + " кВт·год)\n"
            "🌡 <b>Температури:</b> T1: " + String(t.temp_inverter, 1) + "° | T2: " + String(t.temp_boost, 1) + "° | T3: " + String(t.temp_llc, 1) + "° | " + t4Badge + "\n"
            "🌐 <b>LAN:</b> <code>http://" + WiFi.localIP().toString() + "/</code>";
        if (m_vpnIp.length() > 0) {
            msg += "\n🔒 <b>Tailscale:</b> <code>http://" + m_vpnIp + "/</code>";
        }
        msg += "\n🧩 <b>FW:</b> <code>v" + String(FW_VERSION) + " (" + String(FW_BUILD_DATE) + ")</code>";
        return msg;
    }

    String buildBatteryCard() const {
        SandisolarTelemetry t = m_modbus.getTelemetry();
        String nowStr = DebugLogger::getFormattedTime();

        String dirText;
        if (t.battery_current > 1.0f) {
            dirText = "🟢 Заряджання (+" + String(t.battery_current, 1) + " А / +" + String(fabsf(t.battery_power), 0) + " Вт)";
        } else if (t.battery_current < -1.0f) {
            dirText = "🔴 Розряджання (" + String(t.battery_current, 1) + " А / -" + String(fabsf(t.battery_power), 0) + " Вт)";
        } else {
            dirText = "⚪ Очікування (буферний режим)";
        }

        String battIcon = (t.battery_soc >= 30) ? "🔋" : "🪫";
        BatteryEtaInfo eta = SandisolarTelemetry::calculateEta(t.battery_soc, t.battery_current, m_config.battery_capacity_ah);
        String etaSection;
        if (eta.mode == "charging") {
            etaSection = "⏱ <b>Прогноз заряду:</b> " + eta.text + " (+" + String(eta.speed_pct_hr, 1) + "%/год)\n";
        } else if (eta.mode == "discharging") {
            etaSection = "⏱ <b>Прогноз автономності:</b> " + eta.text + " (" + String(eta.speed_pct_hr, 1) + "%/год)\n";
        } else {
            etaSection = "⏱ <b>Режим батареї:</b> Буферний стан спокою\n";
        }

        String tempStatus = "";
        if (t.bms_battery_temp < m_config.cold_temp_threshold && t.bms_battery_temp > -30.0f) {
            tempStatus = "\n❄️ <b>Холодний захист:</b> Активний (&lt; " + String(m_config.cold_temp_threshold, 1) + " °C — заряд від мережі блокується для захисту LiFePO4)\n";
        } else if (t.bms_battery_temp < 10.0f && t.bms_battery_temp > -30.0f) {
            tempStatus = "\n🌡️ <b>Температурний стан:</b> Прохолодно (3–10 °C, рекомендовано ощадливий струм)\n";
        }

        String msg = battIcon + " <b>Стан акумуляторної батареї (BMS)</b>\n"
            "🕒 <i>" + nowStr + "</i>\n\n"
            "📊 <b>Заряд (SOC):</b> <b>" + String(t.battery_soc) + "%</b>\n"
            "⚡ <b>Напруга:</b> " + String(t.battery_voltage, 2) + " В\n"
            "🔄 <b>Режим струму:</b> " + dirText + "\n" +
            etaSection +
            "🩺 <b>Стан здоров'я (SOH):</b> " + String(t.battery_soh) + "%\n"
            "🌡 <b>Температура АКБ (T4 BMS):</b> " + String(t.bms_battery_temp, 1) + " °C\n" +
            tempStatus + "\n"
            "🛡 <b>Дозволені ліміти BMS / Налаштування:</b>\n"
            "  • Ліміт BMS заряд / розряд: " + String(t.bms_max_charge_a, 1) + " А / " + String(t.bms_max_discharge_a, 1) + " А\n"
            "  • Заряд від мережі (reg 189): " + String(t.ac_grid_charge_a, 0) + " А\n"
            "  • Макс. сумарний заряд (reg 129): " + String(t.battery_max_charge_a, 0) + " А\n"
            "  • Заряд сьогодні / всього: " + String(t.energy_charge_today, 1) + " / " + String(t.energy_charge_total, 1) + " кВт·год\n"
            "  • Розряд сьогодні / всього: " + String(t.energy_disch_today, 1) + " / " + String(t.energy_disch_total, 1) + " кВт·год";
        return msg;
    }

    String buildGridCard() const {
        SandisolarTelemetry t = m_modbus.getTelemetry();
        String nowStr = DebugLogger::getFormattedTime();
        bool hasGrid = (t.grid_voltage >= m_config.grid_v_threshold);
        String badge = hasGrid ? "🟢 СВІТЛО Є (Мережа підключена)" : "🔴 СВІТЛА НЕМАЄ (Аварія / Відключення)";

        return "⚡ <b>Параметри міської електромережі</b>\n"
               "🕒 <i>" + nowStr + "</i>\n\n"
               "💡 <b>Статус:</b> <b>" + badge + "</b>\n"
               "🔌 <b>Напруга:</b> " + String(t.grid_voltage, 1) + " В\n"
               "📈 <b>Вхідний струм:</b> " + String(t.grid_current, 2) + " А\n"
               "⚡ <b>Потужність на вході:</b> " + String(t.grid_power, 0) + " Вт\n"
               "〰️ <b>Частота мережі:</b> " + String(t.grid_frequency, 2) + " Гц\n"
               "🛡 <b>Режим чутливості AC (reg 209):</b> " + String(t.ac_input_type == 1 ? "UPS (170-280V)" : "APL (90-280V)");
    }

    String buildSolarCard() const {
        SandisolarTelemetry t = m_modbus.getTelemetry();
        String nowStr = DebugLogger::getFormattedTime();
        String icon = (t.pv1_power > 50.0f) ? "☀️" : "🌙";

        return icon + " <b>Сонячна генерація (PV1 Стринг)</b>\n"
               "🕒 <i>" + nowStr + "</i>\n\n"
               "⚡ <b>Поточна потужність:</b> <b>" + String(t.pv1_power, 0) + " Вт</b>\n"
               "🔌 <b>Напруга стринга:</b> " + String(t.pv1_voltage, 1) + " В\n"
               "📈 <b>Струм стринга:</b> " + String(t.pv1_current, 2) + " А\n"
               "📅 <b>Генерація за сьогодні:</b> " + String(t.solar_gen_today, 2) + " кВт·год\n"
               "🌐 <b>Загальна генерація:</b> " + String(t.solar_gen_total, 1) + " кВт·год\n"
               "⛽ <b>Вхід генератора:</b> " + String(t.generator_voltage, 1) + " В / " + String(t.generator_current, 1) + " А";
    }

    String buildLoadCard() const {
        SandisolarTelemetry t = m_modbus.getTelemetry();
        String nowStr = DebugLogger::getFormattedTime();
        String source = (t.grid_voltage >= m_config.grid_v_threshold && !t.power_switch)
                        ? "Міська мережа (Чистий Байпас / SoftOFF)"
                        : (t.grid_voltage >= m_config.grid_v_threshold ? "Мережа + Інвертор" : "Акумулятор (Автономна генерація 220В)");

        return "🏠 <b>Навантаження та споживання будинку</b>\n"
               "🕒 <i>" + nowStr + "</i>\n\n"
               "⚡ <b>Активна потужність дому:</b> <b>" + String(t.power_out_load, 0) + " Вт</b>\n"
               "🔌 <b>Повна потужність:</b> " + String(t.power_total_apparent, 0) + " ВА\n"
               "〰️ <b>Реактивна потужність:</b> " + String(t.power_total_reactive, 0) + " ВАр\n"
               "📐 <b>Коефіцієнт потужності (cos φ):</b> " + String(t.power_factor, 2) + "\n"
               "⚡ <b>Вихід інвертора / EPS:</b> " + String(t.inverter_voltage, 1) + " В / " + String(t.eps_voltage, 1) + " В\n"
               "🔋 <b>Джерело живлення:</b> " + source + "\n"
               "🕹 <b>Стан Power Switch (reg 0):</b> " + String(t.power_switch ? "ON (SoftON)" : "OFF (SoftOFF)");
    }

    static String tempBadge(float val, bool isBattery = false) {
        if (val <= -20.0f) return "⚪";
        if (isBattery) {
            if (val < 3.0f)  return "❄️";
            if (val < 10.0f) return "🔵";
            if (val < 45.0f) return "🟢";
            if (val < 55.0f) return "🟡";
            return "🔴";
        } else {
            if (val < 55.0f) return "🟢";
            if (val < 70.0f) return "🟡";
            return "🔴";
        }
    }

    String buildTempsCard() const {
        SandisolarTelemetry t = m_modbus.getTelemetry();
        String nowStr = DebugLogger::getFormattedTime();
        String coldWarn = "";
        if (t.bms_battery_temp < m_config.cold_temp_threshold && t.bms_battery_temp > -20.0f) {
            coldWarn = "\n❄️ <b>УВАГА:</b> Температура АКБ нижче +" + String(m_config.cold_temp_threshold, 1) +
                       " °C! Автоматика блокує заряд для захисту осередків LiFePO4.\n";
        }

        return "🌡 <b>Температурна діагностика системи (T1–T4)</b>\n"
               "🕒 <i>" + nowStr + "</i>\n\n" +
               tempBadge(t.temp_inverter) + " <b>T1 — Радіатор інвертора:</b> " + String(t.temp_inverter, 1) + " °C\n" +
               tempBadge(t.temp_boost) + " <b>T2 — Boost / IPM (DC-DC / IGBT):</b> " + String(t.temp_boost, 1) + " °C\n" +
               tempBadge(t.temp_llc) + " <b>T3 — LLC силовий трансформатор:</b> " + String(t.temp_llc, 1) + " °C\n" +
               tempBadge(t.bms_battery_temp, true) + " <b>T4 — Акумулятор (BMS сенсор):</b> " + String(t.bms_battery_temp, 1) + " °C\n"
               "🌀 <b>Оберти вентилятора:</b> " + String(t.fan_speed) + " RPM\n"
               "⏳ <b>Загальний час роботи:</b> " + String(t.total_operation_time, 1) + " год\n" +
               coldWarn + "\n"
               "ℹ️ <i>Нормальний діапазон інвертора: до 60–65 °C (захист &gt;85 °C). Безпечний заряд LiFePO4: від +3 °C до +45 °C.</i>";
    }

    String buildAutoCard() const {
        SandisolarTelemetry t = m_modbus.getTelemetry();
        String nowStr = DebugLogger::getFormattedTime();
        bool hasGrid = (t.grid_voltage >= m_config.grid_v_threshold);
        String coldState = (t.bms_battery_temp < m_config.cold_temp_threshold && t.bms_battery_temp > -20.0f)
                           ? "❄️ АКТИВНИЙ (заряд заблоковано)"
                           : "🟢 Норма (заряд дозволено)";

        String balSafe = m_engine.getBalanceStatusText();
        balSafe.replace("&", "&amp;");
        balSafe.replace("<", "&lt;");
        balSafe.replace(">", "&gt;");
        String actSafe = m_engine.getLastAction();
        actSafe.replace("&", "&amp;");
        actSafe.replace("<", "&lt;");
        actSafe.replace(">", "&gt;");

        return "⚙️ <b>Параметри та статус автоматики захисту (ESP32-S3)</b>\n"
               "🕒 <i>" + nowStr + "</i>\n\n"
               "🤖 <b>Ядро автоматики:</b> " + String(m_config.auto_enabled ? "🟢 Активне" : "⏸ На паузі (ручний режим)") + "\n"
               "⚡ <b>Мережевий статус:</b> " + String(hasGrid ? "СВІТЛО Є" : "СВІТЛА НЕМАЄ") + " (" + String(t.grid_voltage, 1) + " В, дебаунс " + String(m_engine.getConsecutiveCount()) + "/2)\n"
               "🔋 <b>Поточний заряд АКБ:</b> " + String(t.battery_soc) + "%\n"
               "🌡️ <b>Температура АКБ:</b> " + String(t.bms_battery_temp, 1) + " °C\n"
               "⏱ <b>Наступна перевірка через:</b> " + String(m_engine.getSecondsUntilNextEval()) + " с\n\n"
               "📋 <b>Встановлені пороги:</b>\n"
               "  • Вимкнення (SoftOFF) при поверненні світла: <b>SOC ≥ " + String(m_config.soc_off_threshold) + "%</b>\n"
               "  • Примусовий заряд при наявності світла: <b>SOC &lt; " + String(m_config.soc_on_threshold) + "%</b>\n"
               "  • Зимовий захист АКБ від холоду: <b>&lt; " + String(m_config.cold_temp_threshold, 1) + " °C</b> (" + coldState + ")\n"
               "  • 🩺 Захист від дрейфу SOC (JK BMS): <b>" + (m_config.bal_drift_v > 35.0f ? ("&lt; " + String(m_config.bal_drift_v, 1) + " В при SOC ≥ 45% → 100%") : String("Вимкнено")) + "</b>\n"
               "  • Поріг розпізнавання аварії мережі: <b>&lt; " + String(m_config.grid_v_threshold, 1) + " В</b> (2 цикли по " + String(m_config.eval_interval_s) + " с)\n"
               "  • ⚖️ <b>Балансування АКБ:</b> " + balSafe + "\n"
               "  • 🌙 <b>Нічний заряд:</b> " + m_engine.getNightChargeStatusText() + "\n\n"
               "📝 <b>Остання зафіксована подія:</b>\n"
               "<code>" + m_engine.getLastEventTime() + " | " + actSafe + "</code>\n\n"
               "🕹 <b>Команди керування з чату:</b>\n"
               "• /on або кнопка <b>🟢 SoftON</b> — Увімкнути інвертор\n"
               "• /off або кнопка <b>🛑 SoftOFF</b> — Вимкнути (Байпас)\n"
               "• /charge100 / /cancel100 — Примусовий заряд до 100% (балансування) / скасувати\n"
               "• /night_on / /night_off — Увімк./вимк. нічний заряд (двозонний)\n"
               "• <code>/night_soc 95</code> — Цільовий SOC нічного заряду (50–100%)\n"
               "• <code>/night_smart on</code> / <code>off</code> — «Розумний старт» перед ранком\n"
               "• <code>/night_window 23 7</code> — Години нічного вікна (старт кінець)\n"
               "• /auto_on / /auto_off — Увімкнути / призупинити автоматику\n"
               "• <code>/ac_curr 30</code> — Встановити струм заряду від мережі (А)\n"
               "• <code>/soc_off 95</code> — Встановити поріг SoftOFF (%)\n"
               "• <code>/soc_on 75</code> — Встановити поріг старту зарядки (%)";
    }

    String buildHelpCard() const {
        return "👋 <b>SandiSolar 6.5 Pro — ESP32-S3 Standalone Bot</b>\n\n"
               "Я працюю безпосередньо на мікроконтролері ESP32-S3 через ізольований порт RS-485 (XY-S485) без зовнішніх серверів чи MQTT.\n\n"
               "<b>Доступні розділи та команди:</b>\n"
               "• <b>/status</b> — Загальний зріз (мережа, АКБ, інвертор, навантаження, сонце, IP)\n"
               "• <b>/battery</b> — Детальна телеметрія акумулятора, BMS та прогноз ETA\n"
               "• <b>/grid</b> — Параметри міської мережі (напруга, частота, потужність)\n"
               "• <b>/solar</b> — Поточна потужність та генерація сонячних панелей\n"
               "• <b>/load</b> — Споживання будинку та навантаження\n"
               "• <b>/temps</b> — Температурна карта компонентів (T1–T4) та вентилятор\n"
               "• <b>/auto</b> — Стан, пороги та журнал автоматики SoftOFF\n"
               "• <b>/on</b> (🟢 SoftON) — Примусово увімкнути генерацію інвертора\n"
               "• <b>/off</b> (🛑 SoftOFF) — Перевести інвертор у SoftOFF (чистий байпас)\n"
               "• <b>/charge100</b> / <b>/cancel100</b> — Зарядити до 100% (балансування) / скасувати\n"
               "• <b>/night_on</b> / <b>/night_off</b> — Увімк./вимк. нічний заряд (двозонний)\n"
               "• <b>/night_soc 95</b> — Цільовий SOC для нічного заряду (50–100%)\n"
               "• <b>/night_smart on|off</b> — Увімк./вимк. «Розумний старт» вночі\n"
               "• <b>/night_window 23 7</b> — Встановити нічне вікно (години)\n"
               "• <b>/auto_on</b> / <b>/auto_off</b> — Увімк./вимк. автоматичне керування\n"
               "• <b>/log</b> — Останні 25 рядків системного логу (інженерна діагностика)\n"
               "• <b>/swap</b> — Поміняти місцями піни RS-485 RX ↔ TX (GPIO 17 ↔ 18)\n"
               "• <b>/raw 3 0 1</b> — Пряме читання регістрів Modbus (FC, адреса, к-сть)\n"
               "• <b>/reboot</b> — Перезавантажити контролер ESP32-S3\n"
               "• <b>/menu</b> — Показати кнопки меню";
    }

    void handleIncomingCommand(const String& chatId, const String& userName, const String& rawText) {
        String text = rawText;
        text.trim();
        String cmd = text;
        cmd.toLowerCase();

        DebugLogger::info("TELEGRAM", "Cmd from @" + userName + " (" + chatId + "): " + text);

        if (cmd == "/start" || cmd == "/help" || cmd == "/menu" || text.indexOf("Меню") >= 0 || text.indexOf("меню") >= 0 || text.indexOf("допомога") >= 0) {
            sendMessage(chatId, buildHelpCard(), true);
        } else if (cmd == "/status" || text.indexOf("Загальний статус") >= 0 || text.indexOf("загальний статус") >= 0 || text == "Статус" || text == "статус") {
            sendMessage(chatId, buildStatusCard(), true);
        } else if (cmd == "/battery" || text.indexOf("Батарея") >= 0 || text.indexOf("батарея") >= 0 || text == "АКБ" || text == "акб" || text.indexOf("акумулятор") >= 0) {
            sendMessage(chatId, buildBatteryCard(), true);
        } else if (cmd == "/grid" || text.indexOf("Мережа") >= 0 || text.indexOf("мережа") >= 0 || text.indexOf("Світло") >= 0 || text.indexOf("світло") >= 0) {
            sendMessage(chatId, buildGridCard(), true);
        } else if (cmd == "/solar" || text.indexOf("Сонце") >= 0 || text.indexOf("сонце") >= 0 || text.indexOf("Панелі") >= 0 || text.indexOf("панелі") >= 0) {
            sendMessage(chatId, buildSolarCard(), true);
        } else if (cmd == "/load" || cmd == "/power" || text.indexOf("Споживання") >= 0 || text.indexOf("споживання") >= 0) {
            sendMessage(chatId, buildLoadCard(), true);
        } else if (cmd == "/temps" || text.indexOf("Температури") >= 0 || text.indexOf("температури") >= 0) {
            sendMessage(chatId, buildTempsCard(), true);
        } else if (cmd == "/auto" || cmd == "/rules" || text.indexOf("Автоматика") >= 0 || text.indexOf("автоматика") >= 0) {
            sendMessage(chatId, buildAutoCard(), true);
        } else if (cmd == "/on" || cmd.indexOf("softon") >= 0) {
            bool ok = m_modbus.setPowerSwitch(true);
            if (ok) m_engine.notifyManualPowerSwitch(true);
            m_engine.addEventLog("tg_cmd_on", String("Команда з Telegram (@") + userName + "): SoftON -> " + (ok ? "OK" : "ERROR"));
            sendMessage(chatId, ok ? "✅ <b>Команду SoftON (reg 0 = 1) успішно виконано!</b>\nІнвертор увімкнено."
                                   : ("❌ <b>Помилка виконання SoftON:</b> " + m_modbus.getTelemetry().last_error), true);
        } else if (cmd == "/off" || cmd.indexOf("softoff") >= 0) {
            bool ok = m_modbus.setPowerSwitch(false);
            if (ok) m_engine.notifyManualPowerSwitch(false);
            m_engine.addEventLog("tg_cmd_off", String("Команда з Telegram (@") + userName + "): SoftOFF -> " + (ok ? "OK" : "ERROR"));
            sendMessage(chatId, ok ? "🛑 <b>Команду SoftOFF (reg 0 = 0) успішно виконано!</b>\nІнвертор переведено в режим очікування / байпас."
                                   : ("❌ <b>Помилка виконання SoftOFF:</b> " + m_modbus.getTelemetry().last_error), true);
        } else if (cmd == "/auto_on") {
            m_engine.setAutomationEnabled(true);
            sendMessage(chatId, "▶️ <b>Автоматичне керування інвертором УВІМКНЕНО!</b>", true);
        } else if (cmd == "/auto_off") {
            m_engine.setAutomationEnabled(false);
            sendMessage(chatId, "⏸ <b>Автоматичне керування ПРИЗУПИНЕНО (режим моніторингу).</b>", true);
        } else if (cmd == "/charge100" || cmd == "/balance" || text.indexOf("Зарядити до 100%") >= 0 || text.indexOf("зарядити до 100%") >= 0) {
            m_engine.startForceFullCharge("manual");
            sendMessage(chatId, "🔋 <b>Запущено примусовий заряд АКБ до 100% (балансування)!</b>\nSoftOFF заблоковано до 100% + витримка " + String(m_config.bal_hold_min) + " хв.\nДля скасування: /cancel100", true);
        } else if (cmd == "/cancel100" || text.indexOf("Скасувати 100%") >= 0 || text.indexOf("скасувати 100%") >= 0) {
            m_engine.cancelForceFullCharge();
            sendMessage(chatId, "✖️ <b>Примусовий заряд до 100% скасовано.</b>\nПовернення до штатної автоматики.", true);
        } else if (cmd == "/night_on" || text.indexOf("Нічний УВІМК") >= 0 || text.indexOf("нічний увімк") >= 0) {
            m_config.nc_enabled = true;
            ConfigManager::save(m_config);
            m_engine.triggerImmediateEval();
            m_engine.addEventLog("tg_night_on", "Нічний заряд УВІМКНЕНО через Telegram (@" + userName + ")");
            char wBuf[24];
            snprintf(wBuf, sizeof(wBuf), "%02u:00 – %02u:00", (unsigned)m_config.nc_start_hour, (unsigned)m_config.nc_end_hour);
            sendMessage(chatId, "🌙 <b>Нічний заряд (двозонний тариф) УВІМКНЕНО!</b>\n\n"
                                "🕒 Вікно: <b>" + String(wBuf) + "</b>\n"
                                "🎯 Цільовий SOC: <b>" + String(m_config.nc_target_soc) + "%</b>\n"
                                "🧠 Розумний старт: <b>" + String(m_config.nc_smart_start ? "Увімкнено" : "Вимкнено") + "</b>\n"
                                "<i>Збережено в NVS.</i>", true);
        } else if (cmd == "/night_off" || text.indexOf("Нічний ВИМК") >= 0 || text.indexOf("нічний вимк") >= 0) {
            m_config.nc_enabled = false;
            ConfigManager::save(m_config);
            m_engine.triggerImmediateEval();
            m_engine.addEventLog("tg_night_off", "Нічний заряд ВИМКНЕНО через Telegram (@" + userName + ")");
            sendMessage(chatId, "🌙 <b>Нічний заряд ВИМКНЕНО.</b>\nПовернення до штатних порогів автоматики (SoftOFF ≥ " + String(m_config.soc_off_threshold) + "%).", true);
        } else if (cmd.startsWith("/night_soc")) {
            String arg = cmd.length() > 10 ? cmd.substring(10) : "";
            arg.trim();
            int val = arg.toInt();
            if (arg.length() > 0 && val >= 50 && val <= 100) {
                m_config.nc_target_soc = val;
                ConfigManager::save(m_config);
                m_engine.triggerImmediateEval();
                m_engine.addEventLog("tg_night_soc", "Ціль нічного заряду змінено через Telegram на " + String(val) + "%");
                sendMessage(chatId, "🌙 <b>Цільовий SOC нічного заряду збережено: " + String(val) + "%</b>", true);
            } else {
                sendMessage(chatId, "⚠️ Вкажіть значення від 50 до 100%, наприклад: <code>/night_soc 95</code>", true);
            }
        } else if (cmd.startsWith("/night_smart")) {
            String arg = cmd.length() > 12 ? cmd.substring(12) : "";
            arg.trim();
            if (arg == "on" || arg == "1" || arg == "true" || text.indexOf("увімк") >= 0) {
                m_config.nc_smart_start = true;
                ConfigManager::save(m_config);
                m_engine.triggerImmediateEval();
                m_engine.addEventLog("tg_night_smart", "Розумний старт нічного заряду УВІМКНЕНО через Telegram");
                sendMessage(chatId, "🧠 <b>«Розумний старт» нічного заряду: УВІМКНЕНО</b>\nЗаряд стартуватиме з розрахунком закінчити перед ранком.", true);
            } else if (arg == "off" || arg == "0" || arg == "false" || text.indexOf("вимк") >= 0) {
                m_config.nc_smart_start = false;
                ConfigManager::save(m_config);
                m_engine.triggerImmediateEval();
                m_engine.addEventLog("tg_night_smart", "Розумний старт нічного заряду ВИМКНЕНО через Telegram");
                sendMessage(chatId, "🧠 <b>«Розумний старт» нічного заряду: ВИМКНЕНО</b>\nЗаряд стартуватиме одразу на початку нічного вікна.", true);
            } else {
                sendMessage(chatId, "⚠️ Використовуйте: <code>/night_smart on</code> або <code>/night_smart off</code>", true);
            }
        } else if (cmd.startsWith("/night_window")) {
            String arg = cmd.length() > 13 ? cmd.substring(13) : "";
            arg.trim();
            int sh = -1, eh = -1;
            if (sscanf(arg.c_str(), "%d %d", &sh, &eh) == 2 && sh >= 0 && sh <= 23 && eh >= 0 && eh <= 23) {
                m_config.nc_start_hour = (uint8_t)sh;
                m_config.nc_end_hour   = (uint8_t)eh;
                ConfigManager::save(m_config);
                m_engine.triggerImmediateEval();
                char wBuf[24];
                snprintf(wBuf, sizeof(wBuf), "%02d:00 – %02d:00", sh, eh);
                m_engine.addEventLog("tg_night_win", "Нічне вікно змінено через Telegram: " + String(wBuf));
                sendMessage(chatId, "🕒 <b>Нічне тарифне вікно збережено: " + String(wBuf) + "</b>", true);
            } else {
                sendMessage(chatId, "⚠️ Вкажіть годину початку та кінця (0–23), наприклад: <code>/night_window 23 7</code>", true);
            }
        } else if (cmd.startsWith("/ac_curr ")) {
            float val = cmd.substring(9).toFloat();
            if (val >= 0.0f && val <= 100.0f) {
                uint16_t raw = (uint16_t)roundf(val * 10.0f);
                bool ok = m_modbus.writeSingleRegister(189, raw);
                sendMessage(chatId, ok ? ("✅ <b>Струм заряду від мережі (reg 189) встановлено на " + String(val, 1) + " А!</b>")
                                       : "❌ Помилка запису регістра 189", true);
            } else {
                sendMessage(chatId, "⚠️ Вкажіть струм від 0 до 100 А, наприклад: <code>/ac_curr 30</code>", true);
            }
        } else if (cmd.startsWith("/max_curr ")) {
            float val = cmd.substring(10).toFloat();
            if (val >= 10.0f && val <= 120.0f) {
                uint16_t raw = (uint16_t)roundf(val * 100.0f);
                bool ok = m_modbus.writeSingleRegister(129, raw);
                sendMessage(chatId, ok ? ("✅ <b>Макс. сумарний струм заряду (reg 129) встановлено на " + String(val, 1) + " А!</b>")
                                       : "❌ Помилка запису регістра 129", true);
            } else {
                sendMessage(chatId, "⚠️ Вкажіть струм від 10 до 120 А, наприклад: <code>/max_curr 60</code>", true);
            }
        } else if (cmd.startsWith("/soc_off ")) {
            int val = cmd.substring(9).toInt();
            if (val >= 50 && val <= 100) {
                m_config.soc_off_threshold = val;
                ConfigManager::save(m_config);
                m_engine.addEventLog("tg_cfg", "Змінено поріг SoftOFF через Telegram на " + String(val) + "%");
                sendMessage(chatId, "✅ <b>Поріг вимкнення інвертора (SoftOFF) збережено: " + String(val) + "%</b>", true);
            } else {
                sendMessage(chatId, "⚠️ Вкажіть значення від 50 до 100%, наприклад: <code>/soc_off 95</code>", true);
            }
        } else if (cmd.startsWith("/soc_on ")) {
            int val = cmd.substring(8).toInt();
            if (val >= 20 && val <= 95) {
                m_config.soc_on_threshold = val;
                ConfigManager::save(m_config);
                m_engine.addEventLog("tg_cfg", "Змінено поріг старту зарядки через Telegram на " + String(val) + "%");
                sendMessage(chatId, "✅ <b>Поріг увімкнення зарядки від мережі збережено: " + String(val) + "%</b>", true);
            } else {
                sendMessage(chatId, "⚠️ Вкажіть значення від 20 до 95%, наприклад: <code>/soc_on 75</code>", true);
            }
        } else if (cmd == "/log" || cmd == "log" || cmd.startsWith("/log ") || cmd.startsWith("log ")) {
            String logs = DebugLogger::toPlainText(25);
            logs.replace("<", "&lt;");
            logs.replace(">", "&gt;");
            sendMessage(chatId, "📋 <b>Системний лог (останні 25 записів):</b>\n<pre>" + logs + "</pre>", true);
        } else if (cmd == "/swap" || cmd == "swap" || cmd == "/swap_pins") {
            m_modbus.swapRxTxPins(true);
            bool ok = m_modbus.pollAll(true);
            sendMessage(chatId, "🔄 <b>Піни RS-485 поміняно місцями:</b>\n"
                                "• RX = <code>GPIO " + String(m_modbus.getRxPin()) + "</code>\n"
                                "• TX = <code>GPIO " + String(m_modbus.getTxPin()) + "</code>\n"
                                "• Статус: " + (ok ? "✅ <b>RS485 ONLINE!</b>" : ("❌ " + m_modbus.getTelemetry().last_error)), true);
        } else if (cmd == "/trace_on" || cmd == "trace_on" || cmd == "trace on") {
            DebugLogger::setTraceModbus(true);
            sendMessage(chatId, "🟢 <b>HEX-трасування пакетів RS-485 увімкнено.</b> Надішліть /log через кілька секунд для перегляду.", true);
        } else if (cmd == "/trace_off" || cmd == "trace_off" || cmd == "trace off" || cmd.startsWith("/trace_on /trace_off")) {
            DebugLogger::setTraceModbus(false);
            sendMessage(chatId, "⚪ <b>HEX-трасування пакетів RS-485 вимкнено.</b>", true);
        } else if (cmd.startsWith("/raw ") || cmd.startsWith("raw ") || cmd.startsWith("/mb ") || cmd.startsWith("mb ")) {
            int sp = text.indexOf(' ');
            String args = (sp >= 0) ? text.substring(sp + 1) : "";
            args.trim();
            int s1 = args.indexOf(' ');
            int s2 = args.indexOf(' ', s1 + 1);
            if (s1 < 0) {
                sendMessage(chatId, "⚠️ Формат: <code>/raw &lt;fc 3|4&gt; &lt;addr&gt; [cnt=1]</code> (напр. <code>/raw 3 0 1</code>)", true);
            } else {
                uint8_t fc = (uint8_t)args.substring(0, s1).toInt();
                uint16_t addr = (s2 < 0) ? (uint16_t)args.substring(s1 + 1).toInt() : (uint16_t)args.substring(s1 + 1, s2).toInt();
                uint16_t cnt = (s2 < 0) ? 1 : (uint16_t)constrain(args.substring(s2 + 1).toInt(), 1, 20);
                if (fc != 3 && fc != 4) fc = 3;
                uint16_t regs[20];
                bool ok = m_modbus.readRegisters(fc, addr, cnt, regs);
                if (!ok) {
                    sendMessage(chatId, "❌ Помилка Modbus FC=0x0" + String(fc) + " addr=" + String(addr) + ": " + m_modbus.getTelemetry().last_error, true);
                } else {
                    String out = "✅ <b>Modbus FC=0x0" + String(fc) + " (addr=" + String(addr) + ", cnt=" + String(cnt) + "):</b>\n<pre>";
                    for (uint16_t i = 0; i < cnt; ++i) {
                        char buf[48];
                        snprintf(buf, sizeof(buf), "Reg %3u: %5u (0x%04X)\n", (unsigned)(addr + i), (unsigned)regs[i], (unsigned)regs[i]);
                        out += buf;
                    }
                    out += "</pre>";
                    sendMessage(chatId, out, true);
                }
            }
        } else if (cmd == "/reboot" || cmd == "reboot") {
            m_pendingReboot = true;
            sendMessage(chatId, "🔄 <b>Перезавантаження ESP32-S3...</b>", true);
        } else {
            sendMessage(chatId, "❓ Команда <code>" + text + "</code> не розпізнана.\nСкористайтеся кнопками меню внизу або надішліть /help.", true);
        }
    }

    void acknowledgeUpdates() {
        if (m_lastUpdateId <= 0 || m_config.tg_bot_token.length() == 0) return;
        if (m_tlsMutex && xSemaphoreTake(m_tlsMutex, pdMS_TO_TICKS(5000)) != pdTRUE) return;
        if (ESP.getFreeHeap() >= 45000) {
            WiFiClientSecure client;
            client.setInsecure();
            client.setTimeout(5);
            HTTPClient http;
            http.setTimeout(5000);
            String url = "https://api.telegram.org/bot" + m_config.tg_bot_token +
                         "/getUpdates?offset=" + String(m_lastUpdateId + 1) + "&limit=1&timeout=0";
            if (http.begin(client, url)) {
                http.GET();
                http.end();
            }
            client.stop();
        }
        if (m_tlsMutex) xSemaphoreGive(m_tlsMutex);
    }

    void pollUpdates() {
        if (!m_config.tg_enabled || m_config.tg_bot_token.length() == 0) return;
        if (WiFi.status() != WL_CONNECTED) return;
        if (ESP.getFreeHeap() < 45000) {
            return; // Guard against OOM crash during concurrent Web/Tailscale activity
        }

        // On first poll after boot, flush any pre-boot queued commands (offset=-1)
        // to prevent re-executing stale /reboot or control commands after a restart.
        String url;
        if (!m_bootSynced) {
            url = "https://api.telegram.org/bot" + m_config.tg_bot_token +
                  "/getUpdates?offset=-1&limit=1&timeout=0";
        } else {
            url = "https://api.telegram.org/bot" + m_config.tg_bot_token +
                  "/getUpdates?offset=" + String(m_lastUpdateId + 1) + "&limit=5&timeout=1";
        }

        // Scope WiFiClientSecure + HTTPClient under m_tlsMutex so ~45KB mbedTLS RAM is completely freed
        // BEFORE calling sendMessage() / acknowledgeUpdates() (avoids dual-TLS OOM HTTP -1!).
        int code = -1;
        String body;
        if (m_tlsMutex && xSemaphoreTake(m_tlsMutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
            return;
        }
        if (ESP.getFreeHeap() >= 45000) {
            WiFiClientSecure client;
            client.setInsecure();
            client.setTimeout(8);

            HTTPClient http;
            http.setTimeout(8000);

            if (http.begin(client, url)) {
                code = http.GET();
                if (code == 200) {
                    body = http.getString();
                }
                http.end();
            }
            client.stop();
        }
        if (m_tlsMutex) xSemaphoreGive(m_tlsMutex);

        if (code == 200) {
            m_backoffUntilMs = 0;
            JsonDocument doc;
            DeserializationError err = deserializeJson(doc, body);
            body = ""; // Free JSON response string before opening reply TLS
            if (!err && doc["ok"].as<bool>()) {
                JsonArray arr = doc["result"].as<JsonArray>();
                if (!m_bootSynced) {
                    for (JsonObject upd : arr) {
                        int64_t updId = upd["update_id"].as<int64_t>();
                        if (updId > m_lastUpdateId) m_lastUpdateId = updId;
                    }
                    m_bootSynced = true;
                    if (m_lastUpdateId > 0) {
                        acknowledgeUpdates();
                    }
                    DebugLogger::info("TELEGRAM", "Boot sync complete (flushed old queue up to update_id=" + String((long)m_lastUpdateId) + ")");
                    return;
                }
                for (JsonObject upd : arr) {
                    int64_t updId = upd["update_id"].as<int64_t>();
                    if (updId > m_lastUpdateId) {
                        m_lastUpdateId = updId;
                    }
                    if (upd["message"].is<JsonObject>()) {
                        JsonObject msg = upd["message"].as<JsonObject>();
                        String chatId = String(msg["chat"]["id"].as<int64_t>());
                        String user = msg["from"]["username"].is<const char*>()
                                      ? String(msg["from"]["username"].as<const char*>())
                                      : String(msg["from"]["first_name"] | "User");
                        String text = String(msg["text"] | "");
                        if (text.length() == 0) continue;

                        if (!isChatAuthorized(chatId)) {
                            DebugLogger::warn("TELEGRAM", "⛔ Unauthorized Chat ID " + chatId + " (@" + user + "): " + text);
                            sendMessage(chatId, "⛔ <b>Доступ заборонено!</b>\nВаш Chat ID: <code>" + chatId + "</code> не внесено у білий список контролера.", false);
                            continue;
                        }
                        handleIncomingCommand(chatId, user, text);
                    }
                }
            }
        } else if (code == 401 || code == 404) {
            m_backoffUntilMs = millis() + 60000UL;
            DebugLogger::warn("TELEGRAM", "Invalid Bot Token (HTTP " + String(code) + ") — pausing Telegram polling for 60s");
        } else if (code <= 0) {
            m_backoffUntilMs = millis() + 15000UL;
        }

        if (m_pendingReboot) {
            m_pendingReboot = false;
            acknowledgeUpdates();
            vTaskDelay(pdMS_TO_TICKS(800));
            ESP.restart();
        }
    }

    void workerLoop() {
        vTaskDelay(pdMS_TO_TICKS(4000));
        while (true) {
            if (WiFi.status() == WL_CONNECTED && m_config.tg_enabled && m_config.tg_bot_token.length() > 0) {
                // Reset backoff immediately if user updated the token
                if (m_lastToken != m_config.tg_bot_token) {
                    m_lastToken = m_config.tg_bot_token;
                    m_backoffUntilMs = 0;
                    m_bootSynced = false;
                }

                bool inBackoff = (m_backoffUntilMs != 0 && (int32_t)(millis() - m_backoffUntilMs) < 0);
                if (!inBackoff) {
                    // 1. Flush outgoing alerts queued by AutomationEngine (max 3 per pass to prevent bursts)
                    String outMsg;
                    int sentCount = 0;
                    while (sentCount < 3 && m_engine.popTelegramMessage(outMsg)) {
                        if (!sendMessage(m_config.tg_chat_id, outMsg, true)) {
                            break; // Stop draining on error/backoff to avoid TLS storm
                        }
                        sentCount++;
                        vTaskDelay(pdMS_TO_TICKS(600));
                    }

                    // 2. Poll incoming interactive bot commands (every 7s to keep Core 0 & Heap responsive)
                    inBackoff = (m_backoffUntilMs != 0 && (int32_t)(millis() - m_backoffUntilMs) < 0);
                    if (!inBackoff && (millis() - m_lastPollMs >= 7000)) {
                        m_lastPollMs = millis();
                        pollUpdates();
                    }
                }
            }
            vTaskDelay(pdMS_TO_TICKS(500));
        }
    }

    SandisolarModbus& m_modbus;
    AutomationEngine& m_engine;
    AppConfig&        m_config;
    TaskHandle_t      m_taskHandle = nullptr;
    SemaphoreHandle_t m_tlsMutex = nullptr;
    int64_t           m_lastUpdateId = 0;
    uint32_t          m_lastPollMs = 0;
    uint32_t          m_backoffUntilMs = 0;
    String            m_lastToken = "";
    String            m_vpnIp = "";
    bool              m_bootSynced = false;
    bool              m_pendingReboot = false;
};
