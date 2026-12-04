#include "idf_modem2.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "idf_log.h"
#include "sdkconfig.h"

#if defined(CONFIG_SMS_MODEM2_ENABLE) && CONFIG_SMS_MODEM2_ENABLE

#ifndef CONFIG_SMS_MODEM2_UART_TXD
#define CONFIG_SMS_MODEM2_UART_TXD 6
#endif
#ifndef CONFIG_SMS_MODEM2_UART_RXD
#define CONFIG_SMS_MODEM2_UART_RXD 7
#endif
#ifndef CONFIG_SMS_MODEM2_EN_PIN
#define CONFIG_SMS_MODEM2_EN_PIN 10
#endif

static const char* TAG = "idf_modem2";
static constexpr uart_port_t MODEM2_UART = UART_NUM_0;
static constexpr gpio_num_t MODEM2_TXD = static_cast<gpio_num_t>(CONFIG_SMS_MODEM2_UART_TXD);
static constexpr gpio_num_t MODEM2_RXD = static_cast<gpio_num_t>(CONFIG_SMS_MODEM2_UART_RXD);
static constexpr gpio_num_t MODEM2_EN = static_cast<gpio_num_t>(CONFIG_SMS_MODEM2_EN_PIN);
static constexpr int MODEM2_BAUD = 115200;
static constexpr int MODEM2_RX_BUF = 4096;
static constexpr size_t MODEM2_URC_MAX = 8192;
static constexpr size_t MODEM2_RESP_MAX = 8192;

static SemaphoreHandle_t s_m2_at_mutex = nullptr;
static SemaphoreHandle_t s_m2_status_mutex = nullptr;
static SemaphoreHandle_t s_m2_urc_mutex = nullptr;
static SemaphoreHandle_t s_m2_event_sem = nullptr;

static IdfModemStatus s_m2_status;
static std::string s_m2_urc_buf;
static std::string s_m2_line_carry;
static bool s_m2_wait_cmt_pdu = false;
static bool s_m2_started = false;
static bool s_m2_inited_modem = false;
static int s_m2_at_fail_count = 0;
static int64_t s_m2_last_recovery_us = 0;
static int s_m2_esim_depth = 0;
static void (*s_m2_identity_hook)(void) = nullptr;
static int s_m2_last_tx_bytes = 0;
static int s_m2_last_rx_bytes = 0;

static void m2_append_urc(const std::string& line)
{
    if (!s_m2_urc_mutex || line.empty()) return;
    if (xSemaphoreTake(s_m2_urc_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (s_m2_urc_buf.size() + line.size() + 1 > MODEM2_URC_MAX) {
            // 丢弃最旧的一半，避免清空全部待处理事件
            size_t cut = s_m2_urc_buf.find('\n', s_m2_urc_buf.size() / 2);
            if (cut != std::string::npos) s_m2_urc_buf.erase(0, cut + 1);
            else s_m2_urc_buf.clear();
        }
        s_m2_urc_buf += line;
        s_m2_urc_buf += '\n';
        xSemaphoreGive(s_m2_urc_mutex);
        idf_modem2_signal_event();
    }
}

static bool m2_is_hex_pdu(const std::string& s)
{
    if (s.size() < 20 || (s.size() % 2) != 0) return false;
    for (char c : s) {
        if (!isxdigit(static_cast<unsigned char>(c))) return false;
    }
    return true;
}

// 返回 true 表示该行属于异步 URC 已被分流，不应混入同步 AT 响应
static bool m2_try_route_urc_line(const std::string& line)
{
    if (line.empty()) return false;
    if (s_m2_wait_cmt_pdu) {
        s_m2_wait_cmt_pdu = false;
        if (m2_is_hex_pdu(line)) {
            m2_append_urc(line);
            return true;
        }
        // 非 PDU 行（例如同步 AT 的 OK/ERROR），继续交还调用方处理
    }
    if (line.rfind("+CMT:", 0) == 0) {
        s_m2_wait_cmt_pdu = true;
        m2_append_urc(line);
        return true;
    }
    // +CLIP: 仅当含引号(真实来电主叫号码)时作为 URC 分流，避免误截 AT+CLIP? 查询应答 "+CLIP: 1,2"
    bool is_clip_urc = (line.rfind("+CLIP:", 0) == 0 && line.find('"') != std::string::npos);
    bool is_ring_urc = (line == "RING" || line.rfind("+CRING:", 0) == 0);
    if (line.rfind("+CMTI:", 0) == 0 ||
        is_clip_urc ||
        is_ring_urc ||
        line.rfind("+MATREADY", 0) == 0) {
        if (line.rfind("+MATREADY", 0) == 0) {
            s_m2_inited_modem = false;
        }
        m2_append_urc(line);
        return true;
    }
    return false;
}

static void m2_drain_uart_urc()
{
    uint8_t buf[128];
    while (true) {
        int n = uart_read_bytes(MODEM2_UART, buf, sizeof(buf), 0);
        if (n <= 0) break;
        for (int i = 0; i < n; ++i) {
            char c = static_cast<char>(buf[i]);
            if (c == '\n') {
                while (!s_m2_line_carry.empty() && s_m2_line_carry.back() == '\r') {
                    s_m2_line_carry.pop_back();
                }
                m2_try_route_urc_line(s_m2_line_carry);
                s_m2_line_carry.clear();
            } else if (c != '\r') {
                if (s_m2_line_carry.size() < 1024) {
                    s_m2_line_carry += c;
                } else {
                    s_m2_line_carry.clear();
                }
            }
        }
    }
}

static esp_err_t m2_send_at_locked(const std::string& cmd, uint32_t timeout_ms, std::string& response)
{
    response.clear();
    m2_drain_uart_urc();

    std::string wire = cmd + "\r\n";
    s_m2_last_tx_bytes = uart_write_bytes(MODEM2_UART, wire.data(), wire.size());
    s_m2_last_rx_bytes = 0;

    int64_t deadline = esp_timer_get_time() + static_cast<int64_t>(timeout_ms) * 1000LL;
    uint8_t buf[128];
    std::string line;
    while (esp_timer_get_time() < deadline) {
        int n = uart_read_bytes(MODEM2_UART, buf, sizeof(buf), pdMS_TO_TICKS(20));
        if (n <= 0) continue;
        s_m2_last_rx_bytes += n;
        for (int i = 0; i < n; ++i) {
            char c = static_cast<char>(buf[i]);
            if (c == '\n') {
                while (!line.empty() && line.back() == '\r') line.pop_back();
                if (!m2_try_route_urc_line(line)) {
                    if (response.size() + line.size() + 2 <= MODEM2_RESP_MAX) {
                        response += line;
                        response += "\r\n";
                    }
                    if (line == "OK") {
                        return ESP_OK;
                    }
                    if (line == "ERROR" ||
                        line.rfind("+CME ERROR:", 0) == 0 ||
                        line.rfind("+CMS ERROR:", 0) == 0) {
                        return ESP_FAIL;
                    }
                }
                line.clear();
            } else if (c != '\r') {
                if (line.size() < 1024) line += c;
            }
        }
    }
    return ESP_ERR_TIMEOUT;
}

static std::string m2_extract_digits_after(const std::string& resp, const char* prefix, size_t min_len, size_t max_len)
{
    size_t pos = resp.find(prefix);
    if (pos == std::string::npos) return {};
    std::string sub = resp.substr(pos + strlen(prefix));
    size_t eol = sub.find_first_of("\r\n");
    if (eol != std::string::npos) sub.resize(eol);
    std::string out;
    for (char c : sub) {
        if (isdigit(static_cast<unsigned char>(c)) || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f')) {
            out += static_cast<char>(toupper(static_cast<unsigned char>(c)));
        }
    }
    if (out.size() < min_len || out.size() > max_len) return {};
    return out;
}

static std::string m2_plmn_friendly(const std::string& op, const std::string& iccid)
{
    if (op == "46000" || op == "46002" || op == "46004" || op == "46007" || op == "46008") return "中国移动 (" + op + ")";
    if (op == "46001" || op == "46006" || op == "46009") return "中国联通 (" + op + ")";
    if (op == "46003" || op == "46005" || op == "46011") return "中国电信 (" + op + ")";
    if (op == "46015") return "中国广电 (" + op + ")";
    if (op == "46020") return "中国铁通 (" + op + ")";
    if (!op.empty()) {
        bool digits = (op.size() == 5 || op.size() == 6);
        for (char c : op) if (!isdigit(static_cast<unsigned char>(c))) { digits = false; break; }
        return digits ? ("PLMN " + op) : op;
    }
    if (iccid.size() >= 6) {
        std::string p = iccid.substr(0, 6);
        if (p == "898600" || p == "898602" || p == "898604" || p == "898607" || p == "898608") return "中国移动";
        if (p == "898601" || p == "898606" || p == "898609") return "中国联通";
        if (p == "898603" || p == "898605" || p == "898611") return "中国电信";
        if (p == "898615") return "中国广电";
    }
    return {};
}

static bool m2_is_valid_apn(const std::string& apn)
{
    for (unsigned char c : apn) {
        if (!(isalnum(c) || c == '.' || c == '-' || c == '_')) return false;
    }
    return true;
}

static bool m2_is_valid_plmn(const std::string& plmn)
{
    if (plmn.size() != 5 && plmn.size() != 6) return false;
    for (unsigned char c : plmn) {
        if (!isdigit(c)) return false;
    }
    return true;
}

static bool s_m2_pdp_deact_confirmed = false;
static bool s_m2_pdp_act_confirmed = false;
static int s_m2_pdp_deact_attempts = 0;
static bool s_m2_settings_applied = false;
static int s_m2_cereg0_count = 0;
static int s_m2_cereg3_count = 0;

static esp_err_t m2_apply_settings_locked(bool data_enabled, bool roaming_enabled,
                                          const std::string& apn, const std::string& operator_plmn,
                                          bool explicit_save)
{
    std::string resp;
    esp_err_t res = ESP_OK;
    if (!apn.empty()) {
        if (!m2_is_valid_apn(apn)) {
            res = ESP_ERR_INVALID_ARG;
        } else {
            std::string cmd = "AT+CGDCONT=1,\"IP\",\"" + apn + "\"";
            if (m2_send_at_locked(cmd, 1500, resp) != ESP_OK) res = ESP_FAIL;
        }
    }
    if (!operator_plmn.empty()) {
        if (!m2_is_valid_plmn(operator_plmn)) {
            res = ESP_ERR_INVALID_ARG;
        } else {
            std::string cmd = "AT+COPS=1,2,\"" + operator_plmn + "\"";
            if (m2_send_at_locked(cmd, 5000, resp) != ESP_OK) res = ESP_FAIL;
        }
    } else if (explicit_save) {
        // 仅在用户显式保存“留空自动选网”时下发 AT+COPS=0；启动阶段不下发，避免打断漫游 eSIM 正常附着
        if (m2_send_at_locked("AT+COPS=0", 3000, resp) != ESP_OK) res = ESP_FAIL;
    }
    int cereg = 0;
    bool cereg_valid = false;
    if (m2_send_at_locked("AT+CEREG?", 400, resp) == ESP_OK) {
        size_t p = resp.find("+CEREG:");
        if (p != std::string::npos) {
            size_t comma = resp.find(',', p);
            if (comma != std::string::npos) {
                const char* cur = resp.c_str() + comma + 1;
                while (*cur == ' ') ++cur;
                char* end = nullptr;
                long v = strtol(cur, &end, 10);
                if (end != cur) {
                    cereg = static_cast<int>(v);
                    cereg_valid = true;
                }
            }
        }
    }
    bool registered = cereg_valid && (cereg == 1 || cereg == 5);
    bool allow_data = data_enabled &&
                      (roaming_enabled || (cereg_valid && cereg == 1));
    s_m2_pdp_deact_attempts = 0;
    if (registered) {
        if (allow_data) {
            esp_err_t cgact_err = m2_send_at_locked("AT+CGACT=1,1", 4000, resp);
            if (cgact_err != ESP_OK) {
                res = ESP_FAIL;
            }
            s_m2_pdp_deact_confirmed = false;
            s_m2_pdp_act_confirmed = (cgact_err == ESP_OK);
        } else {
            // ML307 纯 4G 模组不可拆断默认 EPS 承载 CID 1，否则会触发 LTE 去附着(CEREG=0)
            s_m2_pdp_act_confirmed = false;
            s_m2_pdp_deact_confirmed = true;
        }
    } else {
        s_m2_pdp_act_confirmed = false;
        s_m2_pdp_deact_confirmed = false;
    }
    idf_logf("[SIM1] 蜂窝设置已应用(%s): reg=%d data=%s roaming=%s apn=%s",
             res == ESP_OK ? "成功" : esp_err_to_name(res),
             cereg,
             allow_data ? "on" : "off",
             roaming_enabled ? "on" : "off",
             apn.empty() ? "auto" : apn.c_str());
    return res;
}

static std::string m2_read_iccid_locked()
{
    std::string resp;
    std::string cur_iccid;
    if (m2_send_at_locked("AT+MCCID", 500, resp) == ESP_OK) cur_iccid = m2_extract_digits_after(resp, "+MCCID:", 18, 22);
    if (cur_iccid.empty() && m2_send_at_locked("AT+ICCID", 500, resp) == ESP_OK) cur_iccid = m2_extract_digits_after(resp, "+ICCID:", 18, 22);
    if (cur_iccid.empty() && m2_send_at_locked("AT+CCID", 500, resp) == ESP_OK) cur_iccid = m2_extract_digits_after(resp, "+CCID:", 18, 22);
    return cur_iccid;
}

static std::string m2_parse_cpin_response(const std::string& resp)
{
    auto trim = [](const std::string& s) -> std::string {
        size_t a = 0;
        while (a < s.size() && isspace(static_cast<unsigned char>(s[a]))) ++a;
        size_t b = s.size();
        while (b > a && isspace(static_cast<unsigned char>(s[b - 1]))) --b;
        return s.substr(a, b - a);
    };
    size_t pos = 0;
    bool saw_cpin = false;
    while (pos < resp.size()) {
        size_t end = resp.find('\n', pos);
        if (end == std::string::npos) end = resp.size();
        std::string line = trim(resp.substr(pos, end - pos));
        pos = end + 1;
        if (line.empty()) continue;

        std::string upper = line;
        for (char& ch : upper) ch = static_cast<char>(toupper(static_cast<unsigned char>(ch)));

        if (upper.rfind("+CME ERROR:", 0) == 0) {
            std::string err_part = trim(upper.substr(11));
            char* num_end = nullptr;
            long code = strtol(err_part.c_str(), &num_end, 10);
            if (num_end != err_part.c_str() && trim(num_end).empty()) {
                if (code == 10) return "absent";
                if (code == 14) return "busy";
            } else if (err_part == "SIM NOT INSERTED") {
                return "absent";
            } else if (err_part == "SIM BUSY") {
                return "busy";
            }
            return "unknown";
        }
        if (upper.rfind("+CPIN:", 0) == 0) {
            saw_cpin = true;
            std::string state = trim(upper.substr(6));
            if (state == "READY") return "ready";
            if (state == "SIM PIN") return "pin";
            if (state == "SIM PUK") return "puk";
            return "other";
        }
    }
    return saw_cpin ? "other" : "unknown";
}

static bool m2_parse_cereg_stat(const std::string& resp, int& stat)
{
    size_t p = resp.find("+CEREG:");
    if (p == std::string::npos) return false;
    int n = -1;
    int s = -1;
    if (sscanf(resp.c_str() + p, "+CEREG: %d,%d", &n, &s) == 2) {
        stat = s;
        return true;
    }
    if (sscanf(resp.c_str() + p, "+CEREG: %d", &s) == 1) {
        stat = s;
        return true;
    }
    return false;
}

static void m2_init_modem_locked()
{
    std::string resp;
    if (m2_send_at_locked("AT", 400, resp) != ESP_OK) {
        if (m2_send_at_locked("AT", 400, resp) != ESP_OK) return;
    }

    bool ok = true;
    m2_send_at_locked("ATE0", 400, resp);
    m2_send_at_locked("AT+CMEE=1", 400, resp);
    if (m2_send_at_locked("AT+CFUN?", 1000, resp) == ESP_OK) {
        size_t p = resp.find("+CFUN:");
        if (p != std::string::npos) {
            const char* cur = resp.c_str() + p + 6;
            while (*cur == ' ') ++cur;
            char* end = nullptr;
            long mode = strtol(cur, &end, 10);
            if (end != cur && mode != 1) {
                idf_logf("[SIM1] 检测到模组处于 CFUN=%ld，自动恢复全功能射频(AT+CFUN=1)", mode);
                if (m2_send_at_locked("AT+CFUN=1", 8000, resp) == ESP_OK) {
                    vTaskDelay(pdMS_TO_TICKS(1500));
                }
            }
        }
    }
    if (m2_send_at_locked("AT+CLIP=1", 400, resp) != ESP_OK) ok = false;
    m2_send_at_locked("AT+CSMS=1", 500, resp);
    if (m2_send_at_locked("AT+CMGF=0", 400, resp) != ESP_OK) ok = false;
    if (m2_send_at_locked("AT+CPMS=\"ME\",\"ME\",\"ME\"", 500, resp) != ESP_OK) ok = false;
    if (m2_send_at_locked("AT+CNMI=2,2,0,0,0", 400, resp) != ESP_OK) ok = false;
    m2_send_at_locked(idf_config_net_led_enabled() ? "AT+MLED=0,1" : "AT+MLED=0,0", 400, resp);

    std::string imei;
    if (m2_send_at_locked("AT+CGSN=1", 500, resp) == ESP_OK) {
        imei = m2_extract_digits_after(resp, "+CGSN:", 14, 17);
    }

    if (xSemaphoreTake(s_m2_status_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_m2_status.started = true;
        s_m2_status.atReady = true;
        s_m2_status.phase = ok ? "ready" : "init_retry";
        if (!imei.empty()) s_m2_status.imei = imei;
        xSemaphoreGive(s_m2_status_mutex);
    }
    s_m2_inited_modem = ok;
    if (ok) {
        // 在应用已存 APN/运营商/数据开关前先核对 ICCID；若此时卡尚未就绪读不到 ICCID，
        // 推迟到 poll 阶段读到 ICCID 并完成换卡检测后再应用，避免把旧卡配置下发给新插的 SIM1
        std::string init_iccid = m2_read_iccid_locked();
        if (!init_iccid.empty()) {
            idf_config_sync_slot_iccid(1, init_iccid);
            IdfConfigStatusView startup_cfg = idf_config_get_status_view();
            m2_apply_settings_locked(startup_cfg.sim1DataEnabled, startup_cfg.sim1RoamingEnabled,
                                     startup_cfg.sim1Apn, startup_cfg.sim1OperatorPlmn, false);
            s_m2_settings_applied = true;
        } else {
            s_m2_settings_applied = false;
        }
        idf_log_line("[SIM1] 模组 AT 及短信存储/PDU 接收已就绪");
    }
}

static void m2_poll_status_locked()
{
    std::string resp;
    if (m2_send_at_locked("AT", 300, resp) != ESP_OK) {
        ++s_m2_at_fail_count;
        if (s_m2_at_fail_count == 3) {
            idf_logf("[SIM1] AT 连续无响应，尝试清空串口缓冲重同步 (tx=%d rx=%d)",
                     s_m2_last_tx_bytes, s_m2_last_rx_bytes);
            uart_flush_input(MODEM2_UART);
            s_m2_line_carry.clear();
            m2_send_at_locked("AT", 400, resp);
        } else if (s_m2_at_fail_count >= 6) {
            int64_t now_us = esp_timer_get_time();
            if (s_m2_last_recovery_us == 0 || (now_us - s_m2_last_recovery_us) >= 60LL * 1000LL * 1000LL) {
                s_m2_last_recovery_us = now_us;
                idf_log_line("[SIM1] AT 长时间无响应，尝试 CFUN=0/1 软复位自愈");
                esp_err_t e1 = m2_send_at_locked("AT+CFUN=0", 3000, resp);
                vTaskDelay(pdMS_TO_TICKS(1000));
                esp_err_t e2 = m2_send_at_locked("AT+CFUN=1", 5000, resp);
                if (e1 == ESP_OK && e2 == ESP_OK) {
                    s_m2_at_fail_count = 0;
                    idf_log_line("[SIM1] CFUN=0/1 自愈指令已响应，等待重新初始化");
                } else {
#if CONFIG_SMS_MODEM2_EN_PIN >= 0
                    // ML307A 硬件设计手册 V1.1.0 §3.9.1：开机脉冲为拉低 PWR_ON/OFF 2s~3.5s 后释放
                    idf_logf("[SIM1] CFUN 自愈无响应，发送 2.5s PWR_ON/OFF 开机脉冲 (GPIO%d)", CONFIG_SMS_MODEM2_EN_PIN);
                    gpio_set_level(MODEM2_EN, 1);
                    vTaskDelay(pdMS_TO_TICKS(2500));
                    gpio_set_level(MODEM2_EN, 0);
                    vTaskDelay(pdMS_TO_TICKS(3000));
                    s_m2_at_fail_count = 0;
#else
                    idf_log_line("[SIM1] CFUN 自愈无响应(未配置独立EN复位脚)，请断电重启恢复");
#endif
                }
            }
        }
        if (xSemaphoreTake(s_m2_status_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            s_m2_status.atReady = false;
            s_m2_status.modemReady = false;
            s_m2_status.operatorName.clear();
            s_m2_status.csq = 99;
            s_m2_status.phase = (s_m2_at_fail_count >= 6) ? "unrecoverable" : "offline";
            xSemaphoreGive(s_m2_status_mutex);
        }
        s_m2_inited_modem = false;
        s_m2_settings_applied = false;
        return;
    }
    s_m2_at_fail_count = 0;

    if (!s_m2_inited_modem) {
        m2_init_modem_locked();
    }

    m2_send_at_locked("AT+CPIN?", 1500, resp);
    std::string sim_state = m2_parse_cpin_response(resp);

    int csq = 99;
    if (m2_send_at_locked("AT+CSQ", 400, resp) == ESP_OK) {
        size_t p = resp.find("+CSQ:");
        if (p != std::string::npos) {
            csq = atoi(resp.c_str() + p + 5);
        }
    }

    int rsrp = 999, rsrq = 999, sinr = 999;
    bool got_muestats = false;
    if (m2_send_at_locked("AT+MUESTATS=\"cell\"", 600, resp) == ESP_OK) {
        size_t search_pos = 0;
        while (search_pos < resp.size()) {
            size_t lp = resp.find("+MUESTATS:", search_pos);
            if (lp == std::string::npos) break;
            size_t le = resp.find('\n', lp);
            std::string line = resp.substr(lp, le == std::string::npos ? std::string::npos : le - lp);
            search_pos = (le == std::string::npos) ? resp.size() : le + 1;
            if (line.find("scell") == std::string::npos) continue;
            std::string parts[12];
            int cnt = 0;
            size_t pos = 0;
            while (pos <= line.size() && cnt < 12) {
                size_t cm = line.find(',', pos);
                if (cm == std::string::npos) cm = line.size();
                parts[cnt++] = line.substr(pos, cm - pos);
                if (cm == line.size()) break;
                pos = cm + 1;
            }
            if (cnt > 10) {
                auto parse_tenths = [](std::string tok, int& out) -> bool {
                    while (!tok.empty() && (tok.back() == '\r' || tok.back() == ' ')) tok.pop_back();
                    size_t start = 0;
                    while (start < tok.size() && tok[start] == ' ') ++start;
                    if (start >= tok.size()) return false;
                    char* end = nullptr;
                    long v = strtol(tok.c_str() + start, &end, 10);
                    if (end == tok.c_str() + start || *end != '\0' || v <= -32768) return false;
                    out = static_cast<int>(v / 10);
                    return true;
                };
                if (parse_tenths(parts[7], rsrp)) got_muestats = true;
                if (parse_tenths(parts[8], rsrq)) got_muestats = true;
                if (parse_tenths(parts[10], sinr)) got_muestats = true;
            }
            if (got_muestats) break;
        }
    }
    if (!got_muestats && m2_send_at_locked("AT+CESQ", 500, resp) == ESP_OK) {
        size_t p = resp.find("+CESQ:");
        if (p != std::string::npos) {
            long vals[6] = {};
            int cnt = 0;
            const char* cur = resp.c_str() + p + 6;
            while (*cur && cnt < 6) {
                while (*cur == ' ' || *cur == ',') ++cur;
                if (!isdigit(static_cast<unsigned char>(*cur)) && *cur != '-') break;
                vals[cnt++] = strtol(cur, const_cast<char**>(&cur), 10);
            }
            if (cnt >= 6) {
                if (vals[4] >= 0 && vals[4] <= 34) rsrq = static_cast<int>(vals[4] / 2 - 20);
                if (vals[5] >= 0 && vals[5] <= 97) rsrp = static_cast<int>(vals[5] - 141);
            }
        }
    }

    int cereg = 0;
    bool cereg_valid = false;
    if (m2_send_at_locked("AT+CEREG?", 400, resp) == ESP_OK) {
        size_t p = resp.find("+CEREG:");
        if (p != std::string::npos) {
            size_t comma = resp.find(',', p);
            if (comma != std::string::npos) {
                const char* cur = resp.c_str() + comma + 1;
                while (*cur == ' ') ++cur;
                char* end = nullptr;
                long v = strtol(cur, &end, 10);
                if (end != cur) {
                    cereg = static_cast<int>(v);
                    cereg_valid = true;
                }
            }
        }
    }

    int prev_cereg = 0;
    std::string prev_iccid;
    std::string prev_imsi;
    std::string prev_phone;
    if (xSemaphoreTake(s_m2_status_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        prev_cereg = s_m2_status.ceregStat;
        prev_iccid = s_m2_status.iccid;
        prev_imsi = s_m2_status.imsi;
        prev_phone = s_m2_status.phone;
        xSemaphoreGive(s_m2_status_mutex);
    }

    std::string iccid = prev_iccid;
    std::string imsi = prev_imsi;
    std::string phone = prev_phone;
    bool sim_changed = false;
    bool iccid_verified = false;
    if (sim_state == "absent") {
        if (!iccid.empty()) {
            sim_changed = true;
            // 热拔卡后标记需重配短信栈，下次插卡就绪时自动重发 CSMS/CMGF/CPMS/CNMI
            s_m2_inited_modem = false;
            idf_log_line("[SIM1] 检测到 SIM 卡移除");
        }
        iccid.clear();
        imsi.clear();
        phone.clear();
        s_m2_settings_applied = false;
    } else if (sim_state == "ready") {
        std::string cur_iccid = m2_read_iccid_locked();
        if (!cur_iccid.empty()) {
            iccid_verified = true;
            if (idf_config_sync_slot_iccid(1, cur_iccid)) {
                s_m2_pdp_deact_confirmed = false;
                s_m2_pdp_act_confirmed = false;
                s_m2_pdp_deact_attempts = 0;
                s_m2_settings_applied = false;
            }
            if (cur_iccid != prev_iccid) {
                sim_changed = true;
                imsi.clear();
                phone.clear();
                s_m2_cereg0_count = 0;
                s_m2_cereg3_count = 0;
                if (!prev_iccid.empty()) {
                    // 热插拔/切卡时软重启模组以彻底清零旧卡 PLMN/承载状态，并在重启后重跑完整短信栈初始化
                    idf_log_line("[SIM1] 检测到热插拔/切卡，执行模组软重启以重新搜网并初始化短信栈");
                    if (m2_send_at_locked("AT+CFUN=1,1", 3000, resp) == ESP_OK) {
                        s_m2_inited_modem = false;
                        s_m2_settings_applied = false;
                        if (xSemaphoreTake(s_m2_status_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                            s_m2_status.iccid = cur_iccid;
                            s_m2_status.imsi.clear();
                            s_m2_status.phone.clear();
                            s_m2_status.operatorName.clear();
                            s_m2_status.modemReady = false;
                            s_m2_status.ceregStat = 0;
                            s_m2_status.phase = "rebooting";
                            xSemaphoreGive(s_m2_status_mutex);
                        }
                        vTaskDelay(pdMS_TO_TICKS(3000));
                        return;
                    } else {
                        m2_send_at_locked("AT+CSMS=1", 500, resp);
                        m2_send_at_locked("AT+CMGF=0", 400, resp);
                        m2_send_at_locked("AT+CPMS=\"ME\",\"ME\",\"ME\"", 500, resp);
                        m2_send_at_locked("AT+CNMI=2,2,0,0,0", 400, resp);
                        m2_send_at_locked("AT+CFUN=0", 3000, resp);
                        vTaskDelay(pdMS_TO_TICKS(1000));
                        m2_send_at_locked("AT+CFUN=1", 8000, resp);
                        m2_send_at_locked("AT+COPS=0", 5000, resp);
                    }
                }
            }
            iccid = cur_iccid;
        }
        if (imsi.empty() && m2_send_at_locked("AT+CIMI", 500, resp) == ESP_OK) {
            for (char c : resp) {
                if (isdigit(static_cast<unsigned char>(c))) imsi += c;
            }
            if (imsi.size() < 14 || imsi.size() > 16) imsi.clear();
        }
        if (phone.empty() && m2_send_at_locked("AT+CNUM", 500, resp) == ESP_OK) {
            size_t cp = resp.find("+CNUM:");
            if (cp != std::string::npos) {
                size_t comma = resp.find(',', cp);
                size_t q1 = (comma != std::string::npos) ? resp.find('"', comma) : std::string::npos;
                size_t q2 = (q1 != std::string::npos) ? resp.find('"', q1 + 1) : std::string::npos;
                if (q1 != std::string::npos && q2 != std::string::npos && q2 > q1 + 1) {
                    std::string cand = resp.substr(q1 + 1, q2 - q1 - 1);
                    bool valid = (cand.size() >= 3 && cand.size() <= 24);
                    for (char ch : cand) {
                        if (!(isdigit(static_cast<unsigned char>(ch)) || ch == '+')) { valid = false; break; }
                    }
                    if (valid) phone = cand;
                }
            }
        }
    }

    if (sim_state == "ready" && (iccid_verified || !iccid.empty())) {
        IdfConfigStatusView cur_cfg = idf_config_get_status_view();
        if (!s_m2_settings_applied) {
            m2_apply_settings_locked(cur_cfg.sim1DataEnabled, cur_cfg.sim1RoamingEnabled,
                                     cur_cfg.sim1Apn, cur_cfg.sim1OperatorPlmn, false);
            s_m2_settings_applied = true;
        } else {
            bool registered = cereg_valid && (cereg == 1 || cereg == 5);
            bool allow_data = cur_cfg.sim1DataEnabled &&
                              (cur_cfg.sim1RoamingEnabled || (cereg_valid && cereg == 1));
            if (cereg != prev_cereg) {
                s_m2_pdp_deact_attempts = 0;
            }
            if (registered) {
                s_m2_cereg0_count = 0;
                s_m2_cereg3_count = 0;
                if (!allow_data) {
                    s_m2_pdp_act_confirmed = false;
                    s_m2_pdp_deact_confirmed = true;
                } else {
                    s_m2_pdp_deact_confirmed = false;
                    s_m2_pdp_deact_attempts = 0;
                    if (!s_m2_pdp_act_confirmed || cereg != prev_cereg) {
                        s_m2_pdp_act_confirmed = (m2_send_at_locked("AT+CGACT=1,1", 4000, resp) == ESP_OK);
                    }
                }
            } else if (cereg_valid && cereg == 0) {
                s_m2_cereg3_count = 0;
                ++s_m2_cereg0_count;
                if (s_m2_cereg0_count == 2 || s_m2_cereg0_count == 12) {
                    std::string cfun_resp;
                    if (m2_send_at_locked("AT+CFUN?", 1000, cfun_resp) == ESP_OK) {
                        size_t fp = cfun_resp.find("+CFUN:");
                        if (fp != std::string::npos) {
                            const char* cur = cfun_resp.c_str() + fp + 6;
                            while (*cur == ' ') ++cur;
                            char* end = nullptr;
                            long mode = strtol(cur, &end, 10);
                            if (end != cur && mode == 0) {
                                idf_log_line("[SIM1] 后台轮询发现模组处于 CFUN=0，自动恢复全功能射频(AT+CFUN=1)");
                                m2_send_at_locked("AT+CFUN=1", 8000, cfun_resp);
                            }
                        }
                    }
                }
            } else if (cereg_valid && cereg == 3) {
                s_m2_cereg0_count = 0;
                ++s_m2_cereg3_count;
                if (s_m2_cereg3_count == 3 || s_m2_cereg3_count == 18) {
                    idf_log_line("[SIM1] 持续注册被拒(cereg=3)，执行射频重搜(CFUN=0->1 / COPS=0)");
                    std::string r_resp;
                    m2_send_at_locked("AT+CFUN=0", 3000, r_resp);
                    vTaskDelay(pdMS_TO_TICKS(1000));
                    m2_send_at_locked("AT+CFUN=1", 8000, r_resp);
                    m2_send_at_locked("AT+COPS=0", 5000, r_resp);
                }
            } else {
                s_m2_cereg0_count = 0;
                s_m2_cereg3_count = 0;
            }
        }
    }

    std::string op;
    if (sim_state == "ready" && m2_send_at_locked("AT+COPS?", 500, resp) == ESP_OK) {
        size_t q1 = resp.find('"');
        size_t q2 = (q1 != std::string::npos) ? resp.find('"', q1 + 1) : std::string::npos;
        if (q1 != std::string::npos && q2 != std::string::npos && q2 > q1 + 1) {
            op = resp.substr(q1 + 1, q2 - q1 - 1);
        }
    }

    if (xSemaphoreTake(s_m2_status_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_m2_status.started = true;
        s_m2_status.atReady = true;
        s_m2_status.simState = sim_state;
        s_m2_status.csq = csq;
        s_m2_status.rsrp = rsrp;
        s_m2_status.rsrq = rsrq;
        s_m2_status.sinr = sinr;
        s_m2_status.ceregStat = cereg;
        s_m2_status.iccid = iccid;
        s_m2_status.imsi = imsi;
        s_m2_status.phone = phone;
        s_m2_status.modemReady = (sim_state == "ready" && (cereg == 1 || cereg == 5));
        s_m2_status.phase = s_m2_status.modemReady ? "ready" : (sim_state == "absent" ? "no_sim" : "registering");
        std::string op_display = (sim_state == "ready") ? m2_plmn_friendly(op, iccid) : "";
        s_m2_status.operatorName = op_display;
        xSemaphoreGive(s_m2_status_mutex);
    }
    if (sim_changed && s_m2_identity_hook) {
        s_m2_identity_hook();
    }
}

static std::atomic<int> s_m2_reset_request{0};  // 1=软重启(AT+CFUN=1,1), 2=硬重启(无AT时EN脉冲)

static void m2_handle_reset_request_locked(int req)
{
    if (xSemaphoreTake(s_m2_status_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_m2_status.phase = "powering";
        s_m2_status.atReady = false;
        s_m2_status.modemReady = false;
        s_m2_status.iccid.clear();
        s_m2_status.imsi.clear();
        s_m2_status.operatorName.clear();
        xSemaphoreGive(s_m2_status_mutex);
    }
    s_m2_inited_modem = false;
    s_m2_settings_applied = false;
    std::string resp;
    if (req == 2) {
        idf_log_line("[SIM1] 执行模组硬重启");
        if (m2_send_at_locked("AT", 700, resp) == ESP_OK) {
            m2_send_at_locked("AT+CFUN=1,1", 5000, resp);
            vTaskDelay(pdMS_TO_TICKS(3000));
        } else {
#if CONFIG_SMS_MODEM2_EN_PIN >= 0
            idf_logf("[SIM1] AT 无响应，发送 2.5s PWR_ON/OFF 开机脉冲 (GPIO%d)", CONFIG_SMS_MODEM2_EN_PIN);
            gpio_set_level(MODEM2_EN, 1);
            vTaskDelay(pdMS_TO_TICKS(2500));
            gpio_set_level(MODEM2_EN, 0);
            vTaskDelay(pdMS_TO_TICKS(3000));
#endif
        }
    } else {
        idf_log_line("[SIM1] 执行模组软重启");
        m2_send_at_locked("AT+CFUN=1,1", 5000, resp);
        vTaskDelay(pdMS_TO_TICKS(3000));
    }
}

static void modem2_task(void* arg)
{
    (void)arg;
    // 错峰启动：等待主模组 (SIM2) 完成附着或进入稳态（最多 15 秒），避免双 4G 同时冷启动/硬重启拉低电源轨
    for (int i = 0; i < 60; ++i) {
        IdfModemStatus m1 = idf_modem_get_status();
        if (m1.modemReady || m1.phase == "ready" || m1.phase == "no_sim" ||
            m1.phase == "pin" || m1.phase == "puk" || m1.phase == "offline") {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    vTaskDelay(pdMS_TO_TICKS(500));

#if CONFIG_SMS_MODEM2_EN_PIN >= 0
    // 启动先探测 AT：仅在模组处于关机态(无响应)时发送一次 2.5s PWR_ON/OFF 开机脉冲并立即松开
    if (xSemaphoreTake(s_m2_at_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
        std::string probe_resp;
        bool awake = (m2_send_at_locked("AT", 400, probe_resp) == ESP_OK) ||
                     (m2_send_at_locked("AT", 400, probe_resp) == ESP_OK);
        if (!awake) {
            idf_logf("[SIM1] 启动 AT 无响应，发送 2.5s PWR_ON/OFF 开机脉冲 (GPIO%d)", CONFIG_SMS_MODEM2_EN_PIN);
            gpio_set_level(MODEM2_EN, 1);
            vTaskDelay(pdMS_TO_TICKS(2500));
            gpio_set_level(MODEM2_EN, 0);
            vTaskDelay(pdMS_TO_TICKS(3000));
        }
        xSemaphoreGive(s_m2_at_mutex);
    }
#endif

    int64_t last_poll_us = 0;
    while (true) {
        if (s_m2_esim_depth == 0 && xSemaphoreTake(s_m2_at_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            int rst_req = s_m2_reset_request.exchange(0, std::memory_order_relaxed);
            if (rst_req != 0) {
                m2_handle_reset_request_locked(rst_req);
                last_poll_us = 0;
            }
            m2_drain_uart_urc();
            int64_t now_us = esp_timer_get_time();
            if (last_poll_us == 0 || (now_us - last_poll_us) >= 15LL * 1000LL * 1000LL) {
                last_poll_us = now_us;
                m2_poll_status_locked();
            }
            xSemaphoreGive(s_m2_at_mutex);
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

bool idf_modem2_enabled(void)
{
    return true;
}

esp_err_t idf_modem2_start(const IdfConfig& config)
{
    (void)config;
    if (s_m2_started) return ESP_OK;

    s_m2_at_mutex = xSemaphoreCreateMutex();
    s_m2_status_mutex = xSemaphoreCreateMutex();
    s_m2_urc_mutex = xSemaphoreCreateMutex();
    s_m2_event_sem = xSemaphoreCreateBinary();
    if (!s_m2_at_mutex || !s_m2_status_mutex || !s_m2_urc_mutex || !s_m2_event_sem) {
        return ESP_ERR_NO_MEM;
    }

    uart_config_t cfg = {};
    cfg.baud_rate = MODEM2_BAUD;
    cfg.data_bits = UART_DATA_8_BITS;
    cfg.parity = UART_PARITY_DISABLE;
    cfg.stop_bits = UART_STOP_BITS_1;
    cfg.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    cfg.source_clk = UART_SCLK_DEFAULT;

    esp_err_t err = uart_driver_install(MODEM2_UART, MODEM2_RX_BUF, 0, 0, nullptr, 0);
    if (err == ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "UART0 driver already installed (check CONFIG_ESP_CONSOLE_UART_NUM)");
    } else if (err != ESP_OK) {
        return err;
    }
    ESP_ERROR_CHECK(uart_param_config(MODEM2_UART, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(MODEM2_UART, MODEM2_TXD, MODEM2_RXD, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));

#if CONFIG_SMS_MODEM2_EN_PIN >= 0
    // 本板 GPIO10 经 NPN 三极管(Q4)接 SIM1 的 PWR_ON/OFF 按键脚：常态必须为 0(松开按键)
    gpio_set_level(MODEM2_EN, 0);
    gpio_config_t en_io = {};
    en_io.pin_bit_mask = 1ULL << MODEM2_EN;
    en_io.mode = GPIO_MODE_OUTPUT;
    en_io.pull_up_en = GPIO_PULLUP_DISABLE;
    en_io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    en_io.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&en_io);
    gpio_set_level(MODEM2_EN, 0);
#endif

    if (xTaskCreate(modem2_task, "idf_modem2", 6144, nullptr, 5, nullptr) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_m2_started = true;
    ESP_LOGI(TAG, "Modem2 (SIM1) started on UART0 TX=GPIO%d RX=GPIO%d EN=GPIO%d",
             CONFIG_SMS_MODEM2_UART_TXD, CONFIG_SMS_MODEM2_UART_RXD, CONFIG_SMS_MODEM2_EN_PIN);
    idf_logf("[SIM1] 副模组已启动: UART0 TX=%d RX=%d EN=%d",
             CONFIG_SMS_MODEM2_UART_TXD, CONFIG_SMS_MODEM2_UART_RXD, CONFIG_SMS_MODEM2_EN_PIN);
    return ESP_OK;
}

IdfModemStatus idf_modem2_get_status(void)
{
    IdfModemStatus out;
    if (!s_m2_status_mutex) return out;
    if (xSemaphoreTake(s_m2_status_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        out = s_m2_status;
        xSemaphoreGive(s_m2_status_mutex);
    }
    return out;
}

esp_err_t idf_modem2_send_at(const std::string& cmd, uint32_t timeout_ms, std::string& response)
{
    if (!s_m2_started || !s_m2_at_mutex) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_m2_at_mutex, pdMS_TO_TICKS(timeout_ms + 1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = m2_send_at_locked(cmd, timeout_ms, response);
    xSemaphoreGive(s_m2_at_mutex);
    return err;
}

esp_err_t idf_modem2_send_at_until(const std::string& cmd, const char* expected_prefix, uint32_t timeout_ms, std::string& response)
{
    response.clear();
    if (!s_m2_started || !s_m2_at_mutex) return ESP_ERR_INVALID_STATE;
    if (!expected_prefix || !*expected_prefix) return idf_modem2_send_at(cmd, timeout_ms, response);
    if (xSemaphoreTake(s_m2_at_mutex, pdMS_TO_TICKS(timeout_ms + 1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    m2_drain_uart_urc();
    std::string wire = cmd + "\r";
    uart_write_bytes(MODEM2_UART, wire.data(), wire.size());

    int64_t deadline = esp_timer_get_time() + static_cast<int64_t>(timeout_ms) * 1000LL;
    uint8_t buf[128];
    std::string line;
    esp_err_t res = ESP_ERR_TIMEOUT;
    while (esp_timer_get_time() < deadline) {
        int n = uart_read_bytes(MODEM2_UART, buf, sizeof(buf), pdMS_TO_TICKS(50));
        if (n <= 0) continue;
        for (int i = 0; i < n; ++i) {
            char c = static_cast<char>(buf[i]);
            if (c == '\n') {
                while (!line.empty() && line.back() == '\r') line.pop_back();
                if (!m2_try_route_urc_line(line)) {
                    if (response.size() + line.size() + 2 <= MODEM2_RESP_MAX) {
                        response += line;
                        response += "\r\n";
                    }
                    if (line.rfind(expected_prefix, 0) == 0) {
                        res = ESP_OK;
                        break;
                    }
                    if (line == "ERROR" || line.rfind("+CME ERROR:", 0) == 0 || line.rfind("+CMS ERROR:", 0) == 0) {
                        res = ESP_FAIL;
                        break;
                    }
                }
                line.clear();
            } else if (c != '\r') {
                if (line.size() < 1024) line += c;
            }
        }
        if (res != ESP_ERR_TIMEOUT) break;
    }
    xSemaphoreGive(s_m2_at_mutex);
    return res;
}

esp_err_t idf_modem2_send_pdu(const std::string& cmgs_cmd, const char* pdu, uint32_t timeout_ms, std::string& response)
{
    response.clear();
    if (!s_m2_started || !s_m2_at_mutex || !pdu) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_m2_at_mutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    m2_drain_uart_urc();

    std::string wire = cmgs_cmd + "\r";
    uart_write_bytes(MODEM2_UART, wire.data(), wire.size());

    bool got_prompt = false;
    int64_t t_prompt = esp_timer_get_time() + 3000LL * 1000LL;
    uint8_t b = 0;
    while (esp_timer_get_time() < t_prompt) {
        if (uart_read_bytes(MODEM2_UART, &b, 1, pdMS_TO_TICKS(20)) > 0) {
            if (b == '>') { got_prompt = true; break; }
        }
    }
    if (!got_prompt) {
        xSemaphoreGive(s_m2_at_mutex);
        response = "no_prompt";
        return ESP_ERR_TIMEOUT;
    }

    size_t pdu_len = strlen(pdu);
    uart_write_bytes(MODEM2_UART, pdu, pdu_len);
    // pdulib::getSMS() 末尾通常已包含 0x1A，避免重复发送两次 Ctrl+Z
    if (pdu_len == 0 || static_cast<uint8_t>(pdu[pdu_len - 1]) != 0x1A) {
        uint8_t ctrl_z = 0x1A;
        uart_write_bytes(MODEM2_UART, &ctrl_z, 1);
    }

    int64_t deadline = esp_timer_get_time() + static_cast<int64_t>(timeout_ms) * 1000LL;
    uint8_t buf[128];
    std::string line;
    esp_err_t res = ESP_ERR_TIMEOUT;
    while (esp_timer_get_time() < deadline) {
        int n = uart_read_bytes(MODEM2_UART, buf, sizeof(buf), pdMS_TO_TICKS(50));
        if (n <= 0) continue;
        for (int i = 0; i < n; ++i) {
            char c = static_cast<char>(buf[i]);
            if (c == '\n') {
                while (!line.empty() && line.back() == '\r') line.pop_back();
                if (!m2_try_route_urc_line(line)) {
                    if (response.size() + line.size() + 2 <= MODEM2_RESP_MAX) {
                        response += line;
                        response += "\r\n";
                    }
                    if (line == "OK") { res = ESP_OK; break; }
                    if (line == "ERROR" || line.rfind("+CMS ERROR:", 0) == 0 || line.rfind("+CME ERROR:", 0) == 0) {
                        res = ESP_FAIL; break;
                    }
                }
                line.clear();
            } else if (c != '\r') {
                if (line.size() < 1024) line += c;
            }
        }
        if (res != ESP_ERR_TIMEOUT) break;
    }
    xSemaphoreGive(s_m2_at_mutex);
    return res;
}

bool idf_modem2_take_urc(std::string& out)
{
    out.clear();
    if (!s_m2_urc_mutex) return false;
    if (xSemaphoreTake(s_m2_urc_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        out.swap(s_m2_urc_buf);
        xSemaphoreGive(s_m2_urc_mutex);
    }
    return !out.empty();
}

bool idf_modem2_wait_event(uint32_t timeout_ms)
{
    if (!s_m2_event_sem) {
        vTaskDelay(pdMS_TO_TICKS(timeout_ms));
        return false;
    }
    return xSemaphoreTake(s_m2_event_sem, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void idf_modem2_signal_event(void)
{
    if (s_m2_event_sem) xSemaphoreGive(s_m2_event_sem);
}

static bool is_valid_phone_chars(const std::string& num)
{
    if (num.empty() || num.size() > 24) return false;
    for (size_t i = 0; i < num.size(); ++i) {
        char c = num[i];
        if (c == '+' && i == 0) continue;
        if (!isdigit(static_cast<unsigned char>(c))) return false;
    }
    return true;
}

esp_err_t idf_modem2_set_call_forward(int reason, bool enable, const std::string& number, std::string& response)
{
    if (reason != 0 && reason != 1 && reason != 2 && reason != 3) {
        response = "invalid_reason";
        return ESP_ERR_INVALID_ARG;
    }
    if (enable && !is_valid_phone_chars(number)) {
        response = "invalid_number";
        return ESP_ERR_INVALID_ARG;
    }
    char buf[64];
    if (enable) {
        snprintf(buf, sizeof(buf), "AT+CCFC=%d,3,\"%s\"", reason, number.c_str());
    } else {
        snprintf(buf, sizeof(buf), "AT+CCFC=%d,4", reason);
    }
    return idf_modem2_send_at(buf, 8000, response);
}

esp_err_t idf_modem2_query_call_forward(int reason, std::string& response)
{
    if (reason != 0 && reason != 1 && reason != 2 && reason != 3) {
        response = "invalid_reason";
        return ESP_ERR_INVALID_ARG;
    }
    char buf[32];
    snprintf(buf, sizeof(buf), "AT+CCFC=%d,2", reason);
    return idf_modem2_send_at(buf, 8000, response);
}

void idf_modem2_set_sim_identity_hook(void (*hook)(void))
{
    s_m2_identity_hook = hook;
}

void idf_modem2_begin_esim_operation(void)
{
    ++s_m2_esim_depth;
}

void idf_modem2_end_esim_operation(void)
{
    if (s_m2_esim_depth > 0) --s_m2_esim_depth;
}

esp_err_t idf_modem2_reset_uicc(void)
{
    if (!s_m2_started || !s_m2_at_mutex) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_m2_at_mutex, pdMS_TO_TICKS(10000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    std::string resp;
    esp_err_t e1 = m2_send_at_locked("AT+CFUN=0", 5000, resp);
    vTaskDelay(pdMS_TO_TICKS(1200));
    esp_err_t e2 = m2_send_at_locked("AT+CFUN=1", 8000, resp);
    s_m2_inited_modem = false;
    s_m2_pdp_deact_confirmed = false;
    s_m2_pdp_act_confirmed = false;
    if (xSemaphoreTake(s_m2_status_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_m2_status.iccid.clear();
        s_m2_status.imsi.clear();
        s_m2_status.phone.clear();
        s_m2_status.operatorName.clear();
        s_m2_status.simState = "unknown";
        s_m2_status.modemReady = false;
        s_m2_status.phase = "resetting";
        xSemaphoreGive(s_m2_status_mutex);
    }
    xSemaphoreGive(s_m2_at_mutex);
    if (e1 != ESP_OK || e2 != ESP_OK) return ESP_FAIL;

    // 等待 SIM1 重新就绪并重放短信接收配置（最多 25 秒）
    bool ready = false;
    for (int i = 0; i < 25; ++i) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (xSemaphoreTake(s_m2_at_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
            if (m2_send_at_locked("AT+CPIN?", 500, resp) == ESP_OK && resp.find("READY") != std::string::npos) {
                m2_init_modem_locked();
                m2_poll_status_locked();
                ready = true;
            }
            xSemaphoreGive(s_m2_at_mutex);
        }
        if (ready) break;
    }
    return ready ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t idf_modem2_apply_settings(const IdfConfig& cfg)
{
    if (!s_m2_started || !s_m2_at_mutex) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_m2_at_mutex, pdMS_TO_TICKS(5000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    esp_err_t res = m2_apply_settings_locked(cfg.sim1DataEnabled, cfg.sim1RoamingEnabled,
                                             cfg.sim1Apn, cfg.sim1OperatorPlmn, true);
    s_m2_settings_applied = true;
    xSemaphoreGive(s_m2_at_mutex);
    return res;
}

bool idf_modem2_sms_health_check(std::string& summary)
{
    summary.clear();
    if (!s_m2_started || !s_m2_at_mutex) {
        summary = "SIM1 模组未启动";
        return false;
    }
    if (xSemaphoreTake(s_m2_at_mutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
        summary = "SIM1 AT 通道忙";
        return false;
    }
    std::string resp;
    bool ok = true;
    if (m2_send_at_locked("AT", 500, resp) != ESP_OK) {
        ok = false;
        summary = "SIM1 AT 无响应";
    } else {
        m2_send_at_locked("AT+CPIN?", 1500, resp);
        std::string sim_state = m2_parse_cpin_response(resp);
        if (sim_state == "absent") {
            summary = "SIM1 未插卡（已跳过体检）";
            idf_log_line("每日短信体检跳过：SIM1 未插卡（absent）");
        } else if (sim_state != "ready") {
            ok = false;
            summary = "SIM1 SIM 卡未就绪 (" + sim_state + ")";
        } else {
            auto check_cfg = [&](bool& cmgf_ok, bool& cnmi_ok, bool& cpms_ok, bool& reg_ok) {
                cmgf_ok = m2_send_at_locked("AT+CMGF?", 500, resp) == ESP_OK &&
                          resp.find("+CMGF: 0") != std::string::npos;
                cnmi_ok = m2_send_at_locked("AT+CNMI?", 500, resp) == ESP_OK &&
                          resp.find("+CNMI: 2,2") != std::string::npos;
                cpms_ok = m2_send_at_locked("AT+CPMS?", 500, resp) == ESP_OK &&
                          resp.find("\"ME\"") != std::string::npos;
                int stat = -1;
                reg_ok = m2_send_at_locked("AT+CEREG?", 1000, resp) == ESP_OK &&
                         m2_parse_cereg_stat(resp, stat) && (stat == 1 || stat == 5);
            };
            bool cmgf_ok = false, cnmi_ok = false, cpms_ok = false, reg_ok = false;
            check_cfg(cmgf_ok, cnmi_ok, cpms_ok, reg_ok);
            bool fixed = false;
            if (!cmgf_ok || !cnmi_ok || !cpms_ok) {
                if (!cmgf_ok) m2_send_at_locked("AT+CMGF=0", 500, resp);
                if (!cnmi_ok) m2_send_at_locked("AT+CNMI=2,2,0,0,0", 500, resp);
                if (!cpms_ok) m2_send_at_locked("AT+CPMS=\"ME\",\"ME\",\"ME\"", 500, resp);
                fixed = true;
                check_cfg(cmgf_ok, cnmi_ok, cpms_ok, reg_ok);
            }
            ok = reg_ok && cmgf_ok && cnmi_ok && cpms_ok;
            char state[160];
            snprintf(state, sizeof(state),
                     "注册=%s，PDU=%s，CNMI=%s，存储=%s",
                     reg_ok ? "正常" : "异常", cmgf_ok ? "正常" : "异常",
                     cnmi_ok ? "正常" : "异常", cpms_ok ? "正常" : "异常");
            if (ok) {
                summary = fixed ? (std::string("SIM1 发现异常并已重配恢复：") + state)
                                : (std::string("SIM1 正常：") + state);
            } else {
                summary = std::string("SIM1 异常：") + state;
            }
        }
    }
    xSemaphoreGive(s_m2_at_mutex);
    return ok;
}

void idf_modem2_power_off_for_restart(void)
{
    if (s_m2_started && s_m2_at_mutex && xSemaphoreTake(s_m2_at_mutex, pdMS_TO_TICKS(1500)) == pdTRUE) {
        std::string resp;
        m2_send_at_locked("AT+CFUN=1,1", 1500, resp);
        xSemaphoreGive(s_m2_at_mutex);
    }
#if CONFIG_SMS_MODEM2_EN_PIN >= 0
    gpio_set_level(MODEM2_EN, 0);
#endif
}

esp_err_t idf_modem2_request_reset(bool hard_reset)
{
    if (!s_m2_started) return ESP_ERR_INVALID_STATE;
    s_m2_reset_request.store(hard_reset ? 2 : 1, std::memory_order_relaxed);
    return ESP_OK;
}

#else

bool idf_modem2_enabled(void) { return false; }
esp_err_t idf_modem2_start(const IdfConfig&) { return ESP_OK; }
IdfModemStatus idf_modem2_get_status(void) { return IdfModemStatus{}; }
esp_err_t idf_modem2_send_at(const std::string&, uint32_t, std::string& response) { response = "disabled"; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t idf_modem2_send_at_until(const std::string&, const char*, uint32_t, std::string& response) { response = "disabled"; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t idf_modem2_send_pdu(const std::string&, const char*, uint32_t, std::string& response) { response = "disabled"; return ESP_ERR_NOT_SUPPORTED; }
bool idf_modem2_take_urc(std::string& out) { out.clear(); return false; }
bool idf_modem2_wait_event(uint32_t timeout_ms) { vTaskDelay(pdMS_TO_TICKS(timeout_ms)); return false; }
void idf_modem2_signal_event(void) {}
esp_err_t idf_modem2_set_call_forward(int, bool, const std::string&, std::string& response) { response = "disabled"; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t idf_modem2_query_call_forward(int, std::string& response) { response = "disabled"; return ESP_ERR_NOT_SUPPORTED; }
void idf_modem2_set_sim_identity_hook(void (*)(void)) {}
esp_err_t idf_modem2_reset_uicc(void) { return ESP_ERR_NOT_SUPPORTED; }
void idf_modem2_begin_esim_operation(void) {}
void idf_modem2_end_esim_operation(void) {}
esp_err_t idf_modem2_apply_settings(const IdfConfig&) { return ESP_ERR_NOT_SUPPORTED; }
bool idf_modem2_sms_health_check(std::string& summary) { summary = "disabled"; return true; }
void idf_modem2_power_off_for_restart(void) {}
esp_err_t idf_modem2_request_reset(bool) { return ESP_ERR_NOT_SUPPORTED; }

#endif
