#include "idf_sms.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <string>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "idf_config.h"
#include "idf_inbox.h"
#include "idf_log.h"
#include "idf_modem2.h"
#include "idf_push.h"
#include "pdulib.h"

static const char* TAG = "idf_sms2";
static PDU s_pdu2(1024);
static bool s_sms2_started = false;
static std::string s_last_caller2;
static int64_t s_last_call_us2 = 0;

struct OutSms2Job {
    char phone[40];
    char text[280];
};
static QueueHandle_t s_out2_queue = nullptr;

struct DedupItem2 {
    std::string key;
    int64_t ts_us = 0;
};
static constexpr size_t DEDUP2_CAP = 16;
static DedupItem2 s_dedup2[DEDUP2_CAP];
static size_t s_dedup2_pos = 0;

static bool has_duplicate_sms2(const std::string& sender, const std::string& text)
{
    int64_t now_us = esp_timer_get_time();
    std::string key = sender + "\x1f" + text;
    for (size_t i = 0; i < DEDUP2_CAP; ++i) {
        if (!s_dedup2[i].key.empty() &&
            (now_us - s_dedup2[i].ts_us) < 120LL * 1000LL * 1000LL &&
            s_dedup2[i].key == key) {
            return true;
        }
    }
    return false;
}

static void record_duplicate_sms2(const std::string& sender, const std::string& text)
{
    s_dedup2[s_dedup2_pos].key = sender + "\x1f" + text;
    s_dedup2[s_dedup2_pos].ts_us = esp_timer_get_time();
    s_dedup2_pos = (s_dedup2_pos + 1) % DEDUP2_CAP;
}

static bool is_blacklisted_sender(const std::string& raw_sender)
{
    IdfConfig cfg = idf_config_get();
    if (cfg.numberBlackList.empty() || raw_sender.empty()) return false;
    size_t pos = 0;
    while (pos < cfg.numberBlackList.size()) {
        size_t sep = cfg.numberBlackList.find_first_of(",;\r\n", pos);
        std::string item = (sep == std::string::npos) ? cfg.numberBlackList.substr(pos) : cfg.numberBlackList.substr(pos, sep - pos);
        while (!item.empty() && isspace(static_cast<unsigned char>(item.front()))) item.erase(item.begin());
        while (!item.empty() && isspace(static_cast<unsigned char>(item.back()))) item.pop_back();
        if (!item.empty() && raw_sender.find(item) != std::string::npos) {
            return true;
        }
        if (sep == std::string::npos) break;
        pos = sep + 1;
    }
    return false;
}

static std::string format_now_ts()
{
    time_t now = time(nullptr);
    struct tm tm_info;
    if (now > 1700000000 && localtime_r(&now, &tm_info)) {
        char buf[32];
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm_info);
        return std::string(buf);
    }
    return "未同步时间";
}

static bool is_hex_pdu_line(const std::string& line)
{
    if (line.size() < 20 || (line.size() % 2) != 0) return false;
    for (char c : line) {
        if (!isxdigit(static_cast<unsigned char>(c))) return false;
    }
    return true;
}

static bool handle_pdu_line(const std::string& pdu_hex)
{
    PduMeta meta;
    eDecodeStatus st = s_pdu2.decodePDUEx(pdu_hex.c_str(), &meta);
    if (st != DECODE_OK) {
        ESP_LOGW(TAG, "SIM1 PDU decode skipped/failed (status=%d)", static_cast<int>(st));
        return false;
    }

    const char* raw_sender_c = s_pdu2.getSender();
    const char* raw_text_c = s_pdu2.getText();
    std::string raw_sender = raw_sender_c ? raw_sender_c : "未知号码";
    std::string text = raw_text_c ? raw_text_c : "";
    std::string ts = format_now_ts();

    if (has_duplicate_sms2(raw_sender, text)) {
        return true;
    }

    IdfConfig cfg = idf_config_get();
    std::string sim1_tag = cfg.sim1Phone.empty() ? "[SIM1] " : ("[SIM1·" + cfg.sim1Phone + "] ");
    std::string tagged_sender = sim1_tag + raw_sender;
    if (is_blacklisted_sender(raw_sender)) {
        uint32_t id = idf_inbox_add(tagged_sender.c_str(), text.c_str(), ts.c_str());
        if (id > 0) idf_inbox_set_status(id, IDF_INBOX_DROPPED);
        record_duplicate_sms2(raw_sender, text);
        idf_log_line("SIM1 短信命中黑名单，已忽略转发");
        return true;
    }

    uint32_t id = idf_inbox_add(tagged_sender.c_str(), text.c_str(), ts.c_str());
    if (id == 0) {
        idf_log_line("SIM1 短信写入收件箱失败，暂不删除模组缓存");
        return false;
    }
    record_duplicate_sms2(raw_sender, text);

    if (!idf_push_enqueue_forward(tagged_sender.c_str(), text.c_str(), ts.c_str(), id)) {
        idf_inbox_set_status(id, IDF_INBOX_FAILED);
    }
    idf_logf("SIM1 收到新短信 (id=%lu)", static_cast<unsigned long>(id));
    return true;
}

static void read_sim1_sms_index(int index)
{
    std::string resp;
    char cmd[32];
    snprintf(cmd, sizeof(cmd), "AT+CMGR=%d", index);
    if (idf_modem2_send_at(cmd, 2000, resp) != ESP_OK) return;

    size_t pos = 0;
    bool handled = false;
    while (pos < resp.size()) {
        size_t eol = resp.find('\n', pos);
        std::string line = (eol == std::string::npos) ? resp.substr(pos) : resp.substr(pos, eol - pos);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (is_hex_pdu_line(line)) {
            handled = handle_pdu_line(line);
            break;
        }
        if (eol == std::string::npos) break;
        pos = eol + 1;
    }

    if (handled) {
        snprintf(cmd, sizeof(cmd), "AT+CMGD=%d", index);
        idf_modem2_send_at(cmd, 1000, resp);
    }
}

static void sweep_sim1_stored()
{
    IdfModemStatus st = idf_modem2_get_status();
    if (!st.atReady || st.simState != "ready") return;

    std::string resp;
    // 使用 CMGL=4 补收全部已存短信（含此前失败变已读的），依赖去重与处理后立即删除防重复
    if (idf_modem2_send_at("AT+CMGL=4", 3000, resp) != ESP_OK) return;

    size_t pos = 0;
    while (true) {
        size_t p = resp.find("+CMGL:", pos);
        if (p == std::string::npos) break;
        int idx = atoi(resp.c_str() + p + 6);
        if (idx > 0) {
            read_sim1_sms_index(idx);
        }
        pos = p + 6;
    }
}

static void handle_sim1_call(const std::string& line)
{
    size_t q1 = line.find('"');
    size_t q2 = (q1 != std::string::npos) ? line.find('"', q1 + 1) : std::string::npos;
    std::string caller = (q1 != std::string::npos && q2 != std::string::npos && q2 > q1 + 1)
                             ? line.substr(q1 + 1, q2 - q1 - 1)
                             : "未知号码";
    int64_t now_us = esp_timer_get_time();
    if (caller == s_last_caller2 && (now_us - s_last_call_us2) < 25LL * 1000LL * 1000LL) {
        return;
    }
    s_last_caller2 = caller;
    s_last_call_us2 = now_us;

    std::string sender = "[SIM1] 来电:" + caller;
    std::string body = "📞 SIM1 收到来电";
    std::string ts = format_now_ts();
    uint32_t id = idf_inbox_add(sender.c_str(), body.c_str(), ts.c_str());
    idf_push_enqueue_forward(sender.c_str(), body.c_str(), ts.c_str(), id);
    idf_log_line("SIM1 收到来电提醒，已加入转发队列");
}

static void process_outgoing_queue2()
{
    if (!s_out2_queue) return;
    OutSms2Job job;
    while (xQueueReceive(s_out2_queue, &job, 0) == pdTRUE) {
        IdfModemStatus st = idf_modem2_get_status();
        bool ok = false;
        if (st.atReady && st.simState == "ready") {
            int pdu_len = s_pdu2.encodePDU(job.phone, job.text, 0, 0, 0);
            if (pdu_len > 0) {
                std::string pdu_copy = s_pdu2.getSMS();
                char cmgs[32];
                snprintf(cmgs, sizeof(cmgs), "AT+CMGS=%d", pdu_len);
                std::string resp;
                ok = (idf_modem2_send_pdu(cmgs, pdu_copy.c_str(), 15000, resp) == ESP_OK);
            }
        }
        idf_sent_add((std::string("[SIM1] ") + job.phone).c_str(), job.text, ok);
        idf_logf("SIM1 发短信%s", ok ? "成功" : "失败");
    }
}

static void sms2_task(void* arg)
{
    (void)arg;
    bool expect_cmt_pdu = false;
    int64_t last_sweep_us = 0;

    while (true) {
        idf_modem2_wait_event(1000);
        process_outgoing_queue2();

        std::string urc;
        if (idf_modem2_take_urc(urc)) {
            size_t pos = 0;
            while (pos < urc.size()) {
                size_t eol = urc.find('\n', pos);
                std::string line = (eol == std::string::npos) ? urc.substr(pos) : urc.substr(pos, eol - pos);
                while (!line.empty() && line.back() == '\r') line.pop_back();

                if (expect_cmt_pdu) {
                    expect_cmt_pdu = false;
                    if (is_hex_pdu_line(line)) {
                        handle_pdu_line(line);
                    }
                } else if (line.rfind("+CMT:", 0) == 0) {
                    expect_cmt_pdu = true;
                } else if (line.rfind("+CMTI:", 0) == 0) {
                    size_t comma = line.find(',');
                    if (comma != std::string::npos) {
                        int idx = atoi(line.c_str() + comma + 1);
                        if (idx > 0) read_sim1_sms_index(idx);
                    }
                } else if (line.rfind("+CLIP:", 0) == 0) {
                    handle_sim1_call(line);
                }

                if (eol == std::string::npos) break;
                pos = eol + 1;
            }
        }

        int64_t now_us = esp_timer_get_time();
        if (now_us - last_sweep_us >= 60LL * 1000LL * 1000LL) {
            last_sweep_us = now_us;
            sweep_sim1_stored();
        }
    }
}

esp_err_t idf_sms2_start(void)
{
    if (!idf_modem2_enabled() || s_sms2_started) return ESP_OK;
    s_out2_queue = xQueueCreate(8, sizeof(OutSms2Job));
    if (!s_out2_queue) return ESP_ERR_NO_MEM;
    if (xTaskCreate(sms2_task, "idf_sms2", 6144, nullptr, 4, nullptr) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_sms2_started = true;
    ESP_LOGI(TAG, "SIM1 SMS task started");
    return ESP_OK;
}

esp_err_t idf_sms2_enqueue_outgoing(const std::string& phone, const std::string& text, std::string& message)
{
    if (!idf_modem2_enabled() || !s_out2_queue) {
        message = "副模组未启用";
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (phone.empty() || text.empty() || phone.size() >= sizeof(OutSms2Job::phone) || text.size() >= sizeof(OutSms2Job::text)) {
        message = "号码或内容长度无效";
        return ESP_ERR_INVALID_ARG;
    }
    OutSms2Job job = {};
    strncpy(job.phone, phone.c_str(), sizeof(job.phone) - 1);
    strncpy(job.text, text.c_str(), sizeof(job.text) - 1);
    if (xQueueSend(s_out2_queue, &job, 0) != pdTRUE) {
        message = "SIM1 发送队列已满";
        return ESP_ERR_NO_MEM;
    }
    idf_modem2_signal_event();
    message = "已加入 SIM1 发送队列";
    return ESP_OK;
}
