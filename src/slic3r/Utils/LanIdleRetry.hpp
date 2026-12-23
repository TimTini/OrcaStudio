#pragma once
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <nlohmann/json.hpp>

namespace Slic3r {
// One pending local job, like BBLPrinterAgent's last request. Never infer failure
// from silence, a timeout, a retained percentage, or IDLE alone.
class LanIdleRetry {
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    using Json = nlohmann::json;
    enum Phase { off, awaiting, accepted, local, idle, queued, uploading };
    Phase phase = off;
    std::mutex mutex;
    std::uint64_t generation = 0;
    std::string device, digest, file, name, seq;
    Time ack{}, since{}, probe{}, confirmed{}, limit{};
    unsigned probes = 0, attempts = 0;
    std::string acceptance;
    bool in_transfer = false;
    Time last_probe{};
    bool sent = false;
    static bool zero(const Json& x) { return x == 0 || x == "0"; }
    static bool unsafe(const Json& p) {
        for (auto key : {"print_error","mc_print_error_code","queue_number","queue_total","queue_sts","mc_print_line_number","fail_reason"})
            if (p.contains(key) && !zero(p[key])) return true;
        if (p.contains("hms")) {
            if (!p["hms"].is_array()) return true;
            for (const auto& h : p["hms"])
                if (!h.contains("attr") || h["attr"] != 83887104 || !h.contains("code") || h["code"] != 65604)
                    return true;
        }
        return false;
    }
    void invalidate() { phase = off; in_transfer = false; ++generation; }
public:
    static constexpr unsigned max_resends = 10;
    static constexpr unsigned watch_minutes = 15;
    // Losing the LAN session invalidates evidence collected before the disconnect.
    void disconnected() {
        std::lock_guard<std::mutex> lock(mutex);
        if (phase != off) invalidate();
    }
    void stop(std::uint64_t ticket = 0) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!ticket || ticket == generation) invalidate();
    }
    std::uint64_t arm(const std::string& id, const std::string& md5, Time now = Clock::now()) {
        std::lock_guard<std::mutex> lock(mutex);
        device = id; digest = md5; sent = false;
        file.clear(); name.clear(); seq.clear();
        acceptance.clear();
        in_transfer = false;
        attempts = probes = 0;
        last_probe = probe = confirmed = limit = Time{};
        phase = id.empty() || md5.size()!=32 ? off : awaiting;
        since = now;
        return ++generation;
    }
    void complete(std::uint64_t ticket, bool success, Time now = Clock::now()) {
        std::lock_guard<std::mutex> lock(mutex);
        if (ticket != generation) return;
        sent = success;
        if (!sent) invalidate();
        else limit = now + std::chrono::minutes(watch_minutes);
    }
    void retry_complete(std::uint64_t ticket, bool success, Time now = Clock::now()) {
        std::lock_guard<std::mutex> lock(mutex);
        if (ticket != generation || !in_transfer) return;
        in_transfer = false;
        if (!success || attempts >= max_resends) invalidate();
        else {
            sent = true;
            // The transport may return before the printer ACK. Never invent one.
            if (phase == uploading) since = now;
        }
    }
    bool poll(const std::string& id, Time now = Clock::now()) {
        using namespace std::chrono;
        std::lock_guard<std::mutex> lock(mutex);
        if (phase == off) return false;
        if (device != id) { invalidate(); return false; }
        if (in_transfer || phase == queued) return false;
        if (limit != Time{} && now >= limit) { invalidate(); return false; }
        if (now - since > seconds(90)) { invalidate(); return false; }
        if (!sent || phase != idle || now-ack < seconds(attempts ? 35 : 20) || now-since < seconds(5)) return false;
        if (probes >= 3 || (probes && now-last_probe < seconds(5))) return false;
        ++probes;
        last_probe = probe = now;
        return true;
    }
    std::uint64_t observe(const std::string& id, const Json& p, Time now = Clock::now()) {
        using namespace std::chrono;
        std::lock_guard<std::mutex> lock(mutex);
        if (phase == off || id != device) return 0;
        auto cancel = [&]() -> std::uint64_t { invalidate(); return 0; };
        if ((!in_transfer && ((limit != Time{} && now >= limit) || now-since > seconds(90))) || !p.is_object()) return cancel();
        try {
            const auto cmd = p.value("command", "");
            if (cmd=="stop" || cmd=="pause" || cmd=="resume" || cmd=="gcode_file") return cancel();
            if (cmd=="project_file") {
                auto hash = p.value("md5", "");
                for (char& c : hash) if (c >= 'a' && c <= 'f') c -= 'a'-'A';
                if (hash!=digest || p.value("result","")!="success" ||
                    (!p.contains("use_ams") || (p["use_ams"]!=true && p["use_ams"]!=1)) || p.value("file","").empty() || p.value("subtask_name","").empty())
                    return cancel();
                const auto number = p.value("sequence_id", Json{});
                const auto next = number.is_string() ? number.get<std::string>() : number.is_number_integer() ? number.dump() : std::string{};
                if (phase==uploading) {
                    if (p.at("file")!=file || p.at("subtask_name")!=name) return cancel();
                    // A delayed copy of the previous ACK cannot authorize another round.
                    if (attempts >= max_resends || acceptance.empty() || next.empty() || next==acceptance) return 0;
                    if (next.size()<acceptance.size() || (next.size()==acceptance.size() && next<acceptance)) return cancel();
                    probes = 0;
                    confirmed = probe = last_probe = Time{};
                } else if (phase!=awaiting) return cancel();
                acceptance = next.size()<=20 && next.find_first_not_of("0123456789")==std::string::npos && !next.empty() && next.front()!='0' ? next : "";
                if (attempts && acceptance.empty()) return cancel();
                file=p.at("file"); name=p.at("subtask_name"); phase=accepted; ack=since=now;
                return 0;
            }
            if (cmd!="push_status") return 0;
            if (phase==awaiting) return 0;
            if (unsafe(p) || p.value("gcode_state","IDLE")!="IDLE" ||
                p.value("gcode_file",file)!=file || p.value("subtask_name",name)!=name) return cancel();
            for (auto key : {"task_id", "subtask_id"})
                if (p.contains(key) && !zero(p[key])) return cancel();
            if (p.contains("mc_print_stage") && p["mc_print_stage"]!="1" && p["mc_print_stage"]!=1) return cancel();
            const auto type=p.value("print_type","");
            if (phase==uploading && (type.empty() || type=="local" || type=="idle")) return 0;
            if (type=="local") {
                if (phase>=idle) return cancel();
                // A delta may omit an unchanged filename. It can trigger probes only.
                // Both full replies below still have to identify the accepted file.
                if (p.contains("gcode_file") || p.value("msg",-1)==1) phase=local;
            } else if (type=="idle" && phase==local) {
                phase=idle; since=now;
            } else if (!type.empty() && type!="idle") return cancel();
            if (p.contains("stg_cur") && p["stg_cur"]!=255 && p["stg_cur"]!="255") {
                if (phase==queued || (p["stg_cur"]!=77 && p["stg_cur"]!="77")) return cancel();
                confirmed=probe=Time{};
                return 0;
            }
            if (phase!=idle || probe==Time{} || now-probe>seconds(4) || p.value("msg",-1)!=0) return 0;
            if (type!="idle" || p.at("gcode_state")!="IDLE" || p.at("gcode_file")!=file ||
                p.at("subtask_name")!=name || !zero(p.at("queue_total")) || !zero(p.at("queue_number")) ||
                !zero(p.at("print_error")) || !zero(p.at("mc_print_line_number")) || !p.contains("stg_cur") ||
                !zero(p.at("queue_sts")) || !zero(p.at("task_id")) || !zero(p.at("subtask_id")) ||
                (p.at("mc_print_stage")!="1" && p.at("mc_print_stage")!=1)) return cancel();
            const auto& sequence=p.at("sequence_id");
            const auto s=sequence.is_number_integer() ? sequence.dump() : sequence.get<std::string>();
            if (s.empty() || s.front()=='0' || s.size()>20 || s.find_first_not_of("0123456789")!=std::string::npos) return cancel();
            if (s.size()<seq.size() || (s.size()==seq.size() && s<=seq)) return 0;
            probe=Time{};
            if (confirmed==Time{} || now-confirmed>seconds(15)) {
                seq=s; confirmed=since=now; return 0;
            }
            if (now-confirmed<seconds(5)) return 0;
            if (attempts) ++generation; // Reject any ticket from the preceding round.
            seq=s; phase=queued; since=now;
            return generation;
        } catch (const Json::exception&) { return cancel(); }
    }
    bool claim(std::uint64_t ticket, const std::string& id, const std::string& md5, Time now = Clock::now()) {
        std::lock_guard<std::mutex> lock(mutex);
        if (phase!=queued || generation!=ticket || id!=device || md5!=digest) return false;
        if (now-since>=std::chrono::seconds(8)) { invalidate(); return false; }
        if (limit != Time{} && now >= limit) { invalidate(); return false; }
        if (attempts >= max_resends || in_transfer) return false;
        ++attempts;
        sent = false;
        in_transfer = true;
        phase=uploading;
        return true;
    }
    enum class Step { waiting, checking, queued_retry, resending, stopped };
    struct Progress { Step step; unsigned attempt; };
    Progress progress(const std::string& id) {
        std::lock_guard<std::mutex> lock(mutex);
        if (id!=device) return {Step::waiting, 0};
        if (phase==off) return {Step::stopped, attempts};
        if (in_transfer) return {Step::resending, attempts};
        if (phase==queued) return {Step::queued_retry, attempts+1};
        if (phase==idle && probes) return {Step::checking, attempts+1};
        return {Step::waiting, attempts};
    }
    bool uploading_now(std::uint64_t ticket) {
        std::lock_guard<std::mutex> lock(mutex);
        return in_transfer && generation==ticket;
    }
    bool armed_for(const std::string& id, const std::string& md5) {
        std::lock_guard<std::mutex> lock(mutex);
        if (phase==off || device!=id) return false;
        if (!md5.empty() && digest!=md5) return false;
        return true;
    }
};
inline LanIdleRetry& lan_idle_retry();
// Upload success and the printer status may arrive in either order.
class PrintStartWatch;
inline PrintStartWatch& print_start_watch();
class PrintStartWatch {
    using Clock = std::chrono::steady_clock;
    std::mutex mutex;
    std::string device, name, file, expected_hash;
    Clock::time_point deadline{};
    long token = 0;
    bool sent = false, running = false;
    bool started = false, awaiting_retry_ack = false;
    std::string last_ack;
    Clock::time_point idle_report{};
public:
    long begin(const std::string& id, const std::string& job) {
        std::lock_guard<std::mutex> lock(mutex);
        device=id; name=job; file.clear(); expected_hash.clear();
        sent=running=started=awaiting_retry_ack=false;
        last_ack.clear();
        idle_report={};
        deadline=Clock::now()+std::chrono::minutes(10);
        token = token==2147483647L ? 1 : token+1;
        return token;
    }
    void stop() {
        std::lock_guard<std::mutex> lock(mutex);
        device.clear();
        sent=false;
        token = token==2147483647L ? 1 : token+1;
    }
    void lost_connection() {
        std::lock_guard<std::mutex> lock(mutex);
        device.clear();
    }
    void expect_hash(long key, const std::string& hash) {
        std::lock_guard<std::mutex> lock(mutex);
        if (token==key) expected_hash=hash;
    }
    enum class Status { sending, waiting, unconfirmed };
    Status status(const std::string& id, Clock::time_point now = Clock::now()) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!sent) return Status::sending;
        if (device.empty() || device!=id || now>=deadline) return Status::unconfirmed;
        return Status::waiting;
    }
    void require_new_ack(const std::string& id) {
        std::lock_guard<std::mutex> lock(mutex);
        if (device == id) {
            idle_report={};
            awaiting_retry_ack=true;
        }
    }
    // A BMCU fallback after LAN retries needs its own fresh, matching status.
    long fallback_token(const std::string& id, const std::string& hash, Clock::time_point now = Clock::now()) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!sent || started || awaiting_retry_ack || device.empty() || device != id || hash.empty() || hash != expected_hash ||
            file.empty() || name.empty() || now >= deadline || idle_report == Clock::time_point{} ||
            now < idle_report || now - idle_report > std::chrono::seconds(6)) return 0;
        return token;
    }
    void delivered(long key) {
        bool longer = false;
        if (this==&print_start_watch()) {
            std::string id, md5;
            long current = 0;
            {
                std::lock_guard<std::mutex> lock(mutex);
                id = device;
                md5 = expected_hash;
                current = token;
            }
            if (current==key && key!=0)
                longer = lan_idle_retry().armed_for(id, md5);
        }
        std::lock_guard<std::mutex> lock(mutex);
        if (token==key && key!=0) {
            sent=true;
            deadline=Clock::now()+std::chrono::minutes(longer ? LanIdleRetry::watch_minutes : 5);
        }
    }
    void observe(const std::string& id, const nlohmann::json& p) {
        std::lock_guard<std::mutex> lock(mutex);
        if (device.empty() || id!=device) return;
        try {
            auto cmd=p.value("command","");
            if (cmd=="project_file") {
                auto hash=p.value("md5","");
                for (char& c : hash) if (c >= 'a' && c <= 'f') c -= 'a'-'A';
                if (!expected_hash.empty() && hash!=expected_hash) { device.clear(); return; }
                auto path=p.value("file","");
                auto job=p.value("subtask_name","");
                if (p.value("result","")!="success" || job.empty() || path.empty() ||
                    (!file.empty() && (file!=path || name!=job))) { device.clear(); return; }
                const auto seq = p.value("sequence_id", nlohmann::json{});
                const auto next = seq.is_string() ? seq.get<std::string>() : seq.is_number_integer() ? seq.dump() : std::string{};
                if (!next.empty() && next.size()<=20 && next.front()!='0' && next.find_first_not_of("0123456789")==std::string::npos &&
                    (next.size()>last_ack.size() || (next.size()==last_ack.size() && next>last_ack))) {
                    if (!last_ack.empty()) awaiting_retry_ack=false;
                    last_ack=next;
                }
                file=path; name=job; running=false;
                idle_report={};
            } else if (cmd=="stop" || cmd=="gcode_file") device.clear();
            else if (cmd=="push_status") {
                auto state=p.value("gcode_state","");
                if (state=="RUNNING" || state=="PAUSE" || state=="PREPARE") started=true;
                idle_report={};
                if (file.empty()) {
                    // Without an ACK require a fresh, named pre-print status before RUNNING.
                    if (!expected_hash.empty() || (state!="PREPARE" && state!="IDLE") ||
                        p.value("subtask_name","")!=name || p.value("gcode_file","").empty()) return;
                    file=p.at("gcode_file");
                }
                if (p.value("gcode_file",file)!=file || p.value("subtask_name",name)!=name) {
                    device.clear();
                    return;
                }
                if (state=="FAILED" || state=="FINISH" || state=="CANCELED") device.clear();
                if (!state.empty()) running=state=="RUNNING";
                auto zero = [&](const char *key) {
                    return p.contains(key) && (p[key]==0 || p[key]=="0");
                };
                if (!started && state=="IDLE" && p.value("msg",-1)==0 && p.value("print_type","")=="idle" &&
                    p.value("gcode_file","")==file && p.value("subtask_name","")==name &&
                    zero("queue_number") && zero("queue_total") && zero("queue_sts") &&
                    zero("mc_print_line_number") && zero("task_id") && zero("subtask_id"))
                    idle_report=Clock::now();
            }
        } catch (const nlohmann::json::exception&) { device.clear(); }
    }
    bool take(const std::string& id, const std::string& job, const std::string& path) {
        std::lock_guard<std::mutex> lock(mutex);
        if (device.empty() || !sent || !running || device!=id) return false;
        if (Clock::now()>=deadline) { device.clear(); return false; }
        if (name.empty() || name!=job || file.empty() || file!=path) return false;
        device.clear();
        return true;
    }
};
inline PrintStartWatch& print_start_watch() { static PrintStartWatch watch; return watch; }
inline LanIdleRetry& lan_idle_retry() { static LanIdleRetry instance; return instance; }
}
