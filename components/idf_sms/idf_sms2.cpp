#include "idf_sms.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <atomic>
#include <string>
#include <vector>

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
#include "idf_util.h"
#include "pdulib.h"

static const char* TAG = "idf_sms2";
static PDU s_pdu2(1024);
static bool s_sms2_started = false;
static std::string s_last_caller2;
static int64_t s_last_call_us2 = 0;
static int64_t s_call2_started_us = 0;
static int64_t s_call2_last_urc_us = 0;
static bool s_call2_notified = false;
static bool s_call2_saw_ring = false;
static std::string s_call2_number;
static constexpr int64_t CALL2_GAP_US = 25LL * 1000LL * 1000LL;
static constexpr int64_t CALL2_CLCC_DELAY_US = 800LL * 1000LL;

struct OutSms2Job {
    char phone[40];
    char text[320];
};
static QueueHandle_t s_out2_queue = nullptr;

struct DedupItem2 {
    std::string key;
    int64_t ts_us = 0;
};
static constexpr size_t DEDUP2_CAP = 24;
static DedupItem2 s_dedup2[DEDUP2_CAP];
static size_t s_dedup2_pos = 0;

struct Concat2Part {
    bool valid = false;
    std::string text;
    std::string pdu_ts;
};
static constexpr size_t CONCAT2_SLOTS = 4;
static constexpr size_t CONCAT2_PARTS = 8;
static constexpr int64_t CONCAT2_TIMEOUT_US = 120LL * 1000LL * 1000LL;
struct Concat2Slot {
    bool active = false;
    int ref = 0;
    int total = 0;
    int received = 0;
    std::string sender;
    std::string pdu_ts;
    int64_t last_us = 0;
    Concat2Part parts[CONCAT2_PARTS];
};
static Concat2Slot s_concat2[CONCAT2_SLOTS];

struct Concat2Done {
    bool used = false;
    int ref = 0;
    int total = 0;
    std::string sender;
    std::string part_text[CONCAT2_PARTS];
    std::string part_ts[CONCAT2_PARTS];
    int64_t done_us = 0;
};
static Concat2Done s_concat2_done[4];
static size_t s_concat2_done_next = 0;

static bool concat2_recently_done(int ref, const std::string& sender, int total,
                                  int part, const std::string& text, const std::string& pdu_ts)
{
    int64_t now_us = esp_timer_get_time();
    for (const auto& d : s_concat2_done) {
        if (!d.used || (now_us - d.done_us) > 600LL * 1000LL * 1000LL) continue;
        if (d.ref == ref && d.total == total && d.sender == sender &&
            d.part_text[part - 1] == text && d.part_ts[part - 1] == pdu_ts) {
            return true;
        }
    }
    return false;
}

static void record_concat2_done(const Concat2Slot& s)
{
    Concat2Done& d = s_concat2_done[s_concat2_done_next];
    s_concat2_done_next = (s_concat2_done_next + 1) % 4;
    d.used = true;
    d.ref = s.ref;
    d.total = s.total;
    d.sender = s.sender;
    d.done_us = esp_timer_get_time();
    for (size_t i = 0; i < CONCAT2_PARTS; ++i) {
        d.part_text[i] = s.parts[i].valid ? s.parts[i].text : "";
        d.part_ts[i] = s.parts[i].valid ? s.parts[i].pdu_ts : "";
    }
}

static bool has_duplicate_sms2(const std::string& sender, const std::string& pdu_ts, const std::string& text)
{
    int64_t now_us = esp_timer_get_time();
    std::string key = sender + "\x1f" + pdu_ts + "\x1f" + text;
    for (size_t i = 0; i < DEDUP2_CAP; ++i) {
        if (!s_dedup2[i].key.empty() &&
            (now_us - s_dedup2[i].ts_us) < 600LL * 1000LL * 1000LL &&
            s_dedup2[i].key == key) {
            return true;
        }
    }
    return false;
}

static void record_duplicate_sms2(const std::string& sender, const std::string& pdu_ts, const std::string& text)
{
    s_dedup2[s_dedup2_pos].key = sender + "\x1f" + pdu_ts + "\x1f" + text;
    s_dedup2[s_dedup2_pos].ts_us = esp_timer_get_time();
    s_dedup2_pos = (s_dedup2_pos + 1) % DEDUP2_CAP;
}

static std::string canonical_phone2(const std::string& raw)
{
    std::string num = idf_util_trim_copy(raw);
    bool explicit_cn_prefix = (num.rfind("+86", 0) == 0 || num.rfind("0086", 0) == 0);
    if (num.rfind("0086", 0) == 0) num.erase(0, 2);
    std::string out;
    out.reserve(num.size());
    for (unsigned char ch : num) {
        if (isdigit(ch)) out += static_cast<char>(ch);
    }
    if (out.rfind("86", 0) == 0 && out.size() > 2 && (explicit_cn_prefix || out.size() == 13)) {
        return out.substr(2);
    }
    return out;
}

static bool is_blacklisted_sender(const std::string& raw_sender)
{
    IdfSmsProcessView cfg = idf_config_get_sms_process_view();
    if (cfg.numberBlackList.empty() || raw_sender.empty()) return false;
    std::string target = canonical_phone2(raw_sender);
    if (target.empty()) return false;
    size_t pos = 0;
    while (pos < cfg.numberBlackList.size()) {
        size_t sep = cfg.numberBlackList.find_first_of(",;\r\n", pos);
        std::string item = (sep == std::string::npos) ? cfg.numberBlackList.substr(pos) : cfg.numberBlackList.substr(pos, sep - pos);
        std::string norm = canonical_phone2(item);
        if (!norm.empty() && norm == target) {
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
    if (now > 1700000000) {
        std::string s = idf_util_format_epoch_local(static_cast<uint32_t>(now), idf_config_get_tz_offset());
        if (!s.empty()) return s;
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

static std::string mask_phone_for_log(const std::string& s)
{
    if (s.size() >= 8) return s.substr(0, 3) + "****" + s.substr(s.size() - 4);
    if (s.size() >= 7) return s.substr(0, 2) + "***" + s.substr(s.size() - 2);
    if (s.size() >= 4) return s.substr(0, 1) + "***" + s.substr(s.size() - 1);
    return "***";
}

static bool deliver_sim1_sms(const std::string& raw_sender, const std::string& pdu_ts, const std::string& text)
{
    if (has_duplicate_sms2(raw_sender, pdu_ts, text)) {
        return true;
    }

    IdfConfigStatusView cfg = idf_config_get_status_view();
    std::string m2_auto_phone = idf_modem2_get_status().phone;
    std::string sim1_num = m2_auto_phone.empty() ? cfg.sim1Phone : m2_auto_phone;
    std::string sim1_tag = sim1_num.empty() ? "[SIM1] " : ("[SIM1·" + sim1_num + "] ");
    std::string tagged_sender = sim1_tag + raw_sender;
    std::string ts = format_now_ts();
    if (is_blacklisted_sender(raw_sender)) {
        uint32_t id = idf_inbox_add(tagged_sender.c_str(), text.c_str(), ts.c_str());
        if (id > 0) idf_inbox_set_status(id, IDF_INBOX_DROPPED);
        record_duplicate_sms2(raw_sender, pdu_ts, text);
        idf_logf("[SIM1] 短信来自 %s 命中黑名单，已忽略转发", mask_phone_for_log(raw_sender).c_str());
        return true;
    }

    uint32_t id = idf_inbox_add(tagged_sender.c_str(), text.c_str(), ts.c_str());
    if (id == 0) {
        idf_log_line("[SIM1] 短信写入收件箱失败，暂不删除模组缓存");
        return false;
    }
    record_duplicate_sms2(raw_sender, pdu_ts, text);

    if (!idf_push_enqueue_forward(tagged_sender.c_str(), text.c_str(), ts.c_str(), id)) {
        idf_logf("[SIM1] 转发队列已满，短信 id=%lu 保持待转发状态", static_cast<unsigned long>(id));
    } else {
        idf_logf("[SIM1] 收到新短信 (id=%lu) 来自 %s，已入队转发", static_cast<unsigned long>(id), mask_phone_for_log(raw_sender).c_str());
    }
    return true;
}

static void clear_concat2_slot(Concat2Slot& s)
{
    s.active = false;
    s.ref = 0;
    s.total = 0;
    s.received = 0;
    s.sender.clear();
    s.pdu_ts.clear();
    s.last_us = 0;
    for (auto& p : s.parts) {
        p.valid = false;
        p.text.clear();
        p.pdu_ts.clear();
    }
}

static bool flush_concat2_slot(Concat2Slot& s)
{
    if (!s.active || s.received == 0) {
        clear_concat2_slot(s);
        return true;
    }
    std::string merged;
    bool has_missing = false;
    for (int i = 0; i < s.total && i < static_cast<int>(CONCAT2_PARTS); ++i) {
        if (s.parts[i].valid) merged += s.parts[i].text;
        else { merged += "[缺失分段]"; has_missing = true; }
    }
    bool ok = deliver_sim1_sms(s.sender, s.pdu_ts, merged);
    if (ok) {
        if (!has_missing) record_concat2_done(s);
        clear_concat2_slot(s);
    }
    return ok;
}

static void flush_expired_concat2()
{
    int64_t now_us = esp_timer_get_time();
    for (auto& s : s_concat2) {
        if (s.active && (now_us - s.last_us) >= CONCAT2_TIMEOUT_US) {
            idf_logf("[SIM1] 长短信等待分段超时 (%d/%d)，按现状合并转发", s.received, s.total);
            flush_concat2_slot(s);
        }
    }
}

static bool handle_pdu_line(const std::string& pdu_hex)
{
    PduMeta meta;
    eDecodeStatus st = s_pdu2.decodePDUEx(pdu_hex.c_str(), &meta);
    if (st == DECODE_NON_TEXT) {
        idf_log_line("[SIM1] 跳过非文本/彩信控制短信并清理缓存");
        return true;
    }
    if (st != DECODE_OK) {
        ESP_LOGW(TAG, "SIM1 PDU decode skipped/failed (status=%d)", static_cast<int>(st));
        return false;
    }

    const char* raw_sender_c = s_pdu2.getSender();
    const char* raw_text_c = s_pdu2.getText();
    const char* raw_ts_c = s_pdu2.getTimeStamp();
    std::string raw_sender = raw_sender_c ? raw_sender_c : "未知号码";
    std::string text = raw_text_c ? raw_text_c : "";
    std::string pdu_ts = raw_ts_c ? raw_ts_c : "";

    int* concat = s_pdu2.getConcatInfo();
    if (concat && concat[2] > 1 && concat[2] <= static_cast<int>(CONCAT2_PARTS) &&
        concat[1] >= 1 && concat[1] <= concat[2]) {
        int ref = concat[0];
        int part = concat[1];
        int total = concat[2];
        if (concat2_recently_done(ref, raw_sender, total, part, text, pdu_ts)) {
            return true;
        }
        int64_t now_us = esp_timer_get_time();

        Concat2Slot* target = nullptr;
        for (auto& s : s_concat2) {
            if (s.active && s.ref == ref && s.total == total && s.sender == raw_sender) {
                target = &s;
                break;
            }
        }
        if (!target) {
            for (auto& s : s_concat2) {
                if (!s.active) { target = &s; break; }
            }
        }
        if (!target) {
            target = &s_concat2[0];
            for (size_t i = 1; i < CONCAT2_SLOTS; ++i) {
                if (s_concat2[i].last_us < target->last_us) target = &s_concat2[i];
            }
            if (!flush_concat2_slot(*target)) {
                return false;
            }
        }
        if (!target->active) {
            target->active = true;
            target->ref = ref;
            target->total = total;
            target->received = 0;
            target->sender = raw_sender;
            target->pdu_ts = pdu_ts;
        }
        target->last_us = now_us;
        if (!target->parts[part - 1].valid) {
            target->parts[part - 1].valid = true;
            target->parts[part - 1].text = text;
            target->parts[part - 1].pdu_ts = pdu_ts;
            ++target->received;
        }
        if (target->received >= target->total) {
            return flush_concat2_slot(*target);
        }
        return false;
    }

    return deliver_sim1_sms(raw_sender, pdu_ts, text);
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

static std::string parse_sim1_quoted_number(const std::string& line)
{
    size_t q1 = line.find('"');
    if (q1 == std::string::npos) return {};
    size_t q2 = line.find('"', q1 + 1);
    if (q2 == std::string::npos || q2 <= q1 + 1) return {};
    return line.substr(q1 + 1, q2 - q1 - 1);
}

static std::string query_sim1_clcc_number()
{
    std::string resp;
    if (idf_modem2_send_at("AT+CLCC", 1500, resp) != ESP_OK) return {};
    size_t pos = 0;
    while (pos < resp.size()) {
        size_t eol = resp.find('\n', pos);
        if (eol == std::string::npos) eol = resp.size();
        std::string line = resp.substr(pos, eol - pos);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        size_t lead = 0;
        while (lead < line.size() && line[lead] == ' ') ++lead;
        if (lead > 0) line.erase(0, lead);
        int direction = -1;
        int state = -1;
        if (sscanf(line.c_str(), "+CLCC: %*d,%d,%d", &direction, &state) == 2 &&
            direction == 1 && (state == 4 || state == 5)) {
            return parse_sim1_quoted_number(line);
        }
        pos = eol + 1;
    }
    return {};
}

static void notify_sim1_call(const std::string& number)
{
    if (!idf_config_call_notify_enabled()) return;
    if (!number.empty() && is_blacklisted_sender(number)) {
        idf_logf("[SIM1] 来电 %s 命中黑名单，已忽略提醒", mask_phone_for_log(number).c_str());
        return;
    }
    std::string caller = number.empty() ? std::string("未知号码") : number;
    int64_t now_us = esp_timer_get_time();
    if (caller == s_last_caller2 && (now_us - s_last_call_us2) < CALL2_GAP_US) {
        return;
    }
    s_last_caller2 = caller;
    s_last_call_us2 = now_us;

    std::string sender = "[SIM1] 来电:" + caller;
    std::string body = "📞 SIM1 收到来电";
    std::string ts = format_now_ts();
    uint32_t id = idf_inbox_add(sender.c_str(), body.c_str(), ts.c_str());
    idf_push_enqueue_forward(sender.c_str(), body.c_str(), ts.c_str(), id);
    idf_logf("[SIM1] 收到来电提醒 (%s)，已加入转发队列", mask_phone_for_log(caller).c_str());
}

static void handle_sim1_call_urc(const std::string& line)
{
    int64_t now_us = esp_timer_get_time();
    if (s_call2_last_urc_us == 0 || (now_us - s_call2_last_urc_us) > CALL2_GAP_US) {
        s_call2_started_us = now_us;
        s_call2_notified = false;
        s_call2_saw_ring = false;
        s_call2_number.clear();
    }
    s_call2_last_urc_us = now_us;
    if (line.rfind("+CLIP:", 0) == 0) {
        std::string num = parse_sim1_quoted_number(line);
        if (!num.empty()) s_call2_number = num;
        if (!s_call2_notified && !s_call2_number.empty()) {
            s_call2_notified = true;
            notify_sim1_call(s_call2_number);
        }
    } else {
        s_call2_saw_ring = true;
    }
}

static void flush_pending_sim1_call()
{
    if (!s_call2_saw_ring || s_call2_notified) return;
    if (esp_timer_get_time() - s_call2_started_us < CALL2_CLCC_DELAY_US) return;
    s_call2_notified = true;
    s_call2_number = query_sim1_clcc_number();
    notify_sim1_call(s_call2_number);
}

static bool is_valid_phone_number2(const std::string& phone)
{
    if (phone.size() < 3 || phone.size() > 20) return false;
    for (size_t i = 0; i < phone.size(); ++i) {
        char ch = phone[i];
        if (i == 0 && ch == '+') continue;
        if (!isdigit(static_cast<unsigned char>(ch))) return false;
    }
    return true;
}

static bool sms2_text_basic_gsm7(const std::string& text)
{
    for (unsigned char c : text) {
        if (c == '\r' || c == '\n') continue;
        if (c < 0x20 || c >= 0x7F || c == '`') return false;
    }
    return true;
}

static std::vector<std::string> sms2_split_parts(const std::string& text, bool gsm7, size_t per_part)
{
    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t units = 0;
        size_t end = pos;
        while (end < text.size()) {
            unsigned char lead = static_cast<unsigned char>(text[end]);
            size_t clen = (lead >= 0xF0) ? 4 : (lead >= 0xE0) ? 3 : (lead >= 0xC0) ? 2 : 1;
            if (end + clen > text.size()) clen = text.size() - end;
            size_t u = gsm7
                ? ((clen == 1 && strchr("[]{}\\^~|", text[end])) ? 2 : 1)
                : ((clen == 4) ? 2 : 1);
            if (units + u > per_part) break;
            units += u;
            end += clen;
        }
        if (end == pos) break;
        parts.push_back(text.substr(pos, end - pos));
        pos = end;
    }
    return parts;
}

static void process_outgoing_queue2()
{
    if (!s_out2_queue) return;
    OutSms2Job job;
    while (xQueueReceive(s_out2_queue, &job, 0) == pdTRUE) {
        IdfModemStatus st = idf_modem2_get_status();
        std::string text(job.text);
        bool ok = false;
        size_t sent_parts = 0;
        size_t total_parts = 0;
        if (st.atReady && st.simState == "ready" && st.modemReady) {
            std::string mode_resp;
            if (idf_modem2_send_at("AT+CMGF=0", 3000, mode_resp) == ESP_OK) {
                bool gsm7 = sms2_text_basic_gsm7(text);
                std::vector<std::string> parts = sms2_split_parts(text, gsm7, gsm7 ? 160 : 70);
                if (parts.size() > 1) parts = sms2_split_parts(text, gsm7, gsm7 ? 152 : 66);
                total_parts = parts.size();
                uint16_t csms = 0;
                if (parts.size() > 1) {
                    static std::atomic<uint16_t> s_csms2_ref{static_cast<uint16_t>(esp_timer_get_time() & 0x7FFF)};
                    csms = s_csms2_ref.fetch_add(1, std::memory_order_relaxed);
                    if (csms == 0) csms = s_csms2_ref.fetch_add(1, std::memory_order_relaxed);
                }
                ok = !parts.empty();
                for (size_t i = 0; i < parts.size(); ++i) {
                    s_pdu2.setSCAnumber();
                    int pdu_len = s_pdu2.encodePDU(job.phone, parts[i].c_str(), csms,
                                                 csms ? static_cast<uint8_t>(parts.size()) : 0,
                                                 csms ? static_cast<uint8_t>(i + 1) : 0);
                    if (pdu_len <= 0) {
                        ok = false;
                        break;
                    }
                    std::string pdu_copy(s_pdu2.getSMS(), strlen(s_pdu2.getSMS()));
                    char cmgs[32];
                    snprintf(cmgs, sizeof(cmgs), "AT+CMGS=%d", pdu_len);
                    std::string resp;
                    if (idf_modem2_send_pdu(cmgs, pdu_copy.c_str(), 25000, resp) != ESP_OK) {
                        ok = false;
                        break;
                    }
                    ++sent_parts;
                    if (i + 1 < parts.size()) vTaskDelay(pdMS_TO_TICKS(300));
                }
            }
        }
        idf_sent_add((std::string("[SIM1] ") + job.phone).c_str(), job.text, ok);
        if (total_parts > 1) {
            idf_logf("[SIM1] 长短信发送%s (%u/%u 段)", ok ? "成功" : "失败",
                     static_cast<unsigned>(sent_parts), static_cast<unsigned>(total_parts));
        } else {
            idf_logf("[SIM1] 发短信%s", ok ? "成功" : "失败");
        }
    }
}

static void sms2_task(void* arg)
{
    (void)arg;
    bool expect_cmt_pdu = false;
    int64_t last_sweep_us = 0;

    while (true) {
        idf_modem2_wait_event((s_call2_saw_ring && !s_call2_notified) ? 250 : 1000);
        process_outgoing_queue2();
        flush_expired_concat2();
        flush_pending_sim1_call();

        std::string urc;
        if (idf_modem2_take_urc(urc)) {
            size_t pos = 0;
            while (pos < urc.size()) {
                size_t eol = urc.find('\n', pos);
                std::string line = (eol == std::string::npos) ? urc.substr(pos) : urc.substr(pos, eol - pos);
                while (!line.empty() && line.back() == '\r') line.pop_back();

                if (line.rfind("+CMT:", 0) == 0) {
                    expect_cmt_pdu = true;
                } else if (expect_cmt_pdu) {
                    expect_cmt_pdu = false;
                    if (is_hex_pdu_line(line)) {
                        handle_pdu_line(line);
                        // Phase 2+ 直推短信确认：通知模组已收妥，保证后续长短信分段可靠直推
                        std::string ack_resp;
                        idf_modem2_send_at("AT+CNMA=0", 1500, ack_resp);
                    }
                } else if (line.rfind("+CMTI:", 0) == 0) {
                    size_t comma = line.find(',');
                    if (comma != std::string::npos) {
                        int idx = atoi(line.c_str() + comma + 1);
                        if (idx > 0) read_sim1_sms_index(idx);
                    }
                } else if (line == "RING" || line.rfind("+CRING:", 0) == 0 || line.rfind("+CLIP:", 0) == 0) {
                    handle_sim1_call_urc(line);
                }

                if (eol == std::string::npos) break;
                pos = eol + 1;
            }
        }
        flush_pending_sim1_call();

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
    if (xTaskCreate(sms2_task, "idf_sms2", 8192, nullptr, 4, nullptr) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_sms2_started = true;
    ESP_LOGI(TAG, "SIM1 SMS task started");
    return ESP_OK;
}

esp_err_t idf_sms2_enqueue_outgoing(const std::string& phone_raw, const std::string& text_raw, std::string& message)
{
    if (!idf_modem2_enabled() || !s_out2_queue) {
        message = "副模组未启用";
        return ESP_ERR_NOT_SUPPORTED;
    }
    std::string phone = idf_util_trim_copy(phone_raw);
    std::string text = idf_util_trim_copy(text_raw);
    if (!is_valid_phone_number2(phone)) {
        message = "错误：目标号码非法（3-20 位数字，可带 + 前缀）";
        return ESP_ERR_INVALID_ARG;
    }
    if (text.empty()) {
        message = "错误：请输入短信内容";
        return ESP_ERR_INVALID_ARG;
    }
    if (text.size() > 300 || text.size() >= sizeof(OutSms2Job::text)) {
        message = "错误：短信内容超过 300 字符";
        return ESP_ERR_INVALID_SIZE;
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
