#pragma once

#include <stdint.h>

#include <string>

#include "esp_err.h"
#include "idf_config.h"
#include "idf_modem.h"

// 第二路 4G 模组 (SIM1, 默认 UART0: TX=GPIO6, RX=GPIO7) 接口
bool idf_modem2_enabled(void);
esp_err_t idf_modem2_start(const IdfConfig& config);
IdfModemStatus idf_modem2_get_status(void);
esp_err_t idf_modem2_send_at(const std::string& cmd, uint32_t timeout_ms, std::string& response);
esp_err_t idf_modem2_send_at_until(const std::string& cmd, const char* expected_prefix, uint32_t timeout_ms, std::string& response);
esp_err_t idf_modem2_send_pdu(const std::string& cmgs_cmd, const char* pdu, uint32_t timeout_ms, std::string& response);
bool idf_modem2_take_urc(std::string& out);
bool idf_modem2_wait_event(uint32_t timeout_ms);
void idf_modem2_signal_event(void);
esp_err_t idf_modem2_set_call_forward(int reason, bool enable, const std::string& number, std::string& response);
esp_err_t idf_modem2_query_call_forward(int reason, std::string& response);
void idf_modem2_set_sim_identity_hook(void (*hook)(void));
esp_err_t idf_modem2_reset_uicc(void);
void idf_modem2_begin_esim_operation(void);
void idf_modem2_end_esim_operation(void);
esp_err_t idf_modem2_apply_settings(const IdfConfig& cfg);
bool idf_modem2_sms_health_check(std::string& summary);
void idf_modem2_power_off_for_restart(void);
esp_err_t idf_modem2_request_reset(bool hard_reset);
