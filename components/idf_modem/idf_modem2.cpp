#include "idf_modem2.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static const char* TAG = "idf_modem2";
static constexpr uart_port_t MODEM2_UART = UART_NUM_0;
static constexpr gpio_num_t MODEM2_TXD = static_cast<gpio_num_t>(CONFIG_SMS_MODEM2_UART_TXD);
static constexpr gpio_num_t MODEM2_RXD = static_cast<gpio_num_t>(CONFIG_SMS_MODEM2_UART_RXD);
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
    if (line.rfind("+CMTI:", 0) == 0 ||
        line.rfind("+CLIP:", 0) == 0 ||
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
    uart_write_bytes(MODEM2_UART, wire.data(), wire.size());

    int64_t deadline = esp_timer_get_time() + static_cast<int64_t>(timeout_ms) * 1000LL;
    uint8_t buf[128];
    std::string line;
    while (esp_timer_get_time() < deadline) {
        int n = uart_read_bytes(MODEM2_UART, buf, sizeof(buf), pdMS_TO_TICKS(20));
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

static void m2_init_modem_locked()
{
    std::string resp;
    if (m2_send_at_locked("AT", 400, resp) != ESP_OK) {
        if (m2_send_at_locked("AT", 400, resp) != ESP_OK) return;
    }

    bool ok = true;
    m2_send_at_locked("ATE0", 400, resp);
    if (m2_send_at_locked("AT+CLIP=1", 400, resp) != ESP_OK) ok = false;
    if (m2_send_at_locked("AT+CMGF=0", 400, resp) != ESP_OK) ok = false;
    if (m2_send_at_locked("AT+CNMI=2,2,0,0,0", 400, resp) != ESP_OK) ok = false;

    std::string imei;
    if (m2_send_at_locked("AT+CGSN=1", 500, resp) == ESP_OK) {
        size_t pos = resp.find("+CGSN:");
        if (pos != std::string::npos) {
            std::string sub = resp.substr(pos + 6);
            size_t eol = sub.find_first_of("\r\n");
            if (eol != std::string::npos) sub.resize(eol);
            for (char c : sub) {
                if (isdigit(static_cast<unsigned char>(c))) imei += c;
            }
        }
    }

    if (xSemaphoreTake(s_m2_status_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_m2_status.started = true;
        s_m2_status.atReady = true;
        s_m2_status.phase = ok ? "ready" : "init_retry";
        if (!imei.empty()) s_m2_status.imei = imei;
        xSemaphoreGive(s_m2_status_mutex);
    }
    s_m2_inited_modem = ok;
}

static void m2_poll_status_locked()
{
    std::string resp;
    if (m2_send_at_locked("AT", 300, resp) != ESP_OK) {
        if (xSemaphoreTake(s_m2_status_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            s_m2_status.atReady = false;
            s_m2_status.modemReady = false;
            s_m2_status.operatorName.clear();
            s_m2_status.csq = 99;
            s_m2_status.phase = "offline";
            xSemaphoreGive(s_m2_status_mutex);
        }
        s_m2_inited_modem = false;
        return;
    }

    if (!s_m2_inited_modem) {
        m2_init_modem_locked();
    }

    std::string sim_state = "unknown";
    m2_send_at_locked("AT+CPIN?", 400, resp);
    if (resp.find("READY") != std::string::npos) sim_state = "ready";
    else if (resp.find("ERROR: 10") != std::string::npos || resp.find("NOT INSERTED") != std::string::npos) sim_state = "absent";
    else if (resp.find("PIN") != std::string::npos) sim_state = "pin";

    int csq = 99;
    if (m2_send_at_locked("AT+CSQ", 400, resp) == ESP_OK) {
        size_t p = resp.find("+CSQ:");
        if (p != std::string::npos) csq = atoi(resp.c_str() + p + 5);
    }

    int cereg = 0;
    if (m2_send_at_locked("AT+CEREG?", 400, resp) == ESP_OK) {
        size_t p = resp.find("+CEREG:");
        if (p != std::string::npos) {
            size_t comma = resp.find(',', p);
            if (comma != std::string::npos) cereg = atoi(resp.c_str() + comma + 1);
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
        s_m2_status.ceregStat = cereg;
        s_m2_status.modemReady = (sim_state == "ready" && (cereg == 1 || cereg == 5));
        s_m2_status.phase = s_m2_status.modemReady ? "ready" : "searching";
        s_m2_status.operatorName = (sim_state == "ready") ? op : "";
        xSemaphoreGive(s_m2_status_mutex);
    }
}

static void modem2_task(void* arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1500));

    int64_t last_poll_us = 0;
    while (true) {
        if (xSemaphoreTake(s_m2_at_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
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
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    ESP_ERROR_CHECK(uart_param_config(MODEM2_UART, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(MODEM2_UART, MODEM2_TXD, MODEM2_RXD, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));

    if (xTaskCreate(modem2_task, "idf_modem2", 4096, nullptr, 5, nullptr) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_m2_started = true;
    ESP_LOGI(TAG, "Modem2 (SIM1) started on UART0 TX=GPIO%d RX=GPIO%d",
             CONFIG_SMS_MODEM2_UART_TXD, CONFIG_SMS_MODEM2_UART_RXD);
    idf_logf("副模组 (SIM1) 已启动: UART0 TX=%d RX=%d",
             CONFIG_SMS_MODEM2_UART_TXD, CONFIG_SMS_MODEM2_UART_RXD);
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

#else

bool idf_modem2_enabled(void) { return false; }
esp_err_t idf_modem2_start(const IdfConfig&) { return ESP_OK; }
IdfModemStatus idf_modem2_get_status(void) { return IdfModemStatus{}; }
esp_err_t idf_modem2_send_at(const std::string&, uint32_t, std::string& response) { response = "disabled"; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t idf_modem2_send_pdu(const std::string&, const char*, uint32_t, std::string& response) { response = "disabled"; return ESP_ERR_NOT_SUPPORTED; }
bool idf_modem2_take_urc(std::string& out) { out.clear(); return false; }
bool idf_modem2_wait_event(uint32_t timeout_ms) { vTaskDelay(pdMS_TO_TICKS(timeout_ms)); return false; }
void idf_modem2_signal_event(void) {}
esp_err_t idf_modem2_set_call_forward(int, bool, const std::string&, std::string& response) { response = "disabled"; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t idf_modem2_query_call_forward(int, std::string& response) { response = "disabled"; return ESP_ERR_NOT_SUPPORTED; }

#endif
